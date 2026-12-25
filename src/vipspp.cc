#include "vipspp/vipspp.hpp"

#include <vips/vips8>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#define VIPSPP_VIPS_AT_LEAST(maj, min) \
    (VIPS_MAJOR_VERSION > (maj) || (VIPS_MAJOR_VERSION == (maj) && VIPS_MINOR_VERSION >= (min)))

namespace vipspp {

using vips::VImage;
using Clock = std::chrono::steady_clock;

namespace {

std::once_flag gInitOnce;

void init() {
    std::call_once(gInitOnce, [] {
        if (vips_init("vipspp") != 0) throw Error("vipspp: libvips failed to initialise: " + std::string(vips_error_buffer()));
#if VIPSPP_VIPS_AT_LEAST(8, 13)
        vips_block_untrusted_set(TRUE);  // no ImageMagick / MATLAB / ... loaders for data from the internet
#endif
        vips_cache_set_max(0);  // servers: predictable memory, every request does its own work
        // One worker thread per image operation unless VIPS_CONCURRENCY or configure() says otherwise.
        // An unfixed libvips (8.15 .. 8.19 at least, libvips/libvips#5430) can abort the whole process with
        //   threadpool.c: vips_worker_allocate: assertion failed: (!pool->stop)
        // when one worker fails on a corrupt image while another is starting its next work unit: the
        // pool's "stop" flag is set by the main thread without the allocate lock. With a single worker
        // that race cannot happen. Servers get their parallelism from many requests at once instead.
        // The default stays 1 even with the fixed libvips (libvipsThreadpoolFixed()): the caller
        // decides, with configure({.concurrency = N}).
        if (!g_getenv("VIPS_CONCURRENCY")) vips_concurrency_set(1);
    });
}

// run a libvips call, turning its exceptions into vipspp::Error
template <class F>
auto guarded(const char *what, F &&fn) -> decltype(fn()) {
    try {
        return fn();
    } catch (const vips::VError &e) {
        std::string msg = e.what();
        while (!msg.empty() && (msg.back() == '\n' || msg.back() == ' ')) msg.pop_back();
        throw Error(std::string("vipspp: ") + what + ": " + msg);
    }
}

struct BlobDeleter {
    void operator()(VipsBlob *b) const {
        if (b) vips_area_unref(VIPS_AREA(b));
    }
};
using BlobPtr = std::shared_ptr<VipsBlob>;

BlobPtr copyToBlob(std::string_view bytes) {
    return BlobPtr(vips_blob_copy(bytes.data(), bytes.size()), BlobDeleter{});
}

std::string takeBlob(VipsBlob *blob) {
    size_t len = 0;
    const void *data = vips_blob_get(blob, &len);
    std::string out(static_cast<const char *>(data), len);
    vips_area_unref(VIPS_AREA(blob));
    return out;
}

// "jpegload_buffer" -> "jpeg"
std::string loaderToFormat(const std::string &loader) {
    auto pos = loader.find("load");
    std::string f = pos == std::string::npos ? loader : loader.substr(0, pos);
    return f.empty() ? "unknown" : f;
}

int orientationOf(const VImage &img) {
    if (img.get_typeof(VIPS_META_ORIENTATION) == 0) return 1;
    int o = img.get_int(VIPS_META_ORIENTATION);
    return o >= 1 && o <= 8 ? o : 1;
}

bool swapsAxes(int orientation) { return orientation >= 5 && orientation <= 8; }

int pagesIn(const VImage &img) {
    return img.get_typeof(VIPS_META_N_PAGES) ? std::max(1, img.get_int(VIPS_META_N_PAGES)) : 1;
}

bool isPdf(const void *data, size_t len) {
    return len >= 5 && std::memcmp(data, "%PDF-", 5) == 0;
}

// the loader options a LoadOptions asks for, as libvips' option string ("page=2,dpi=150")
std::string loaderOptionString(const LoadOptions &o, bool pdf, bool withN) {
    std::string out;
    auto add = [&](const std::string &kv) { out += (out.empty() ? "" : ",") + kv; };
    if (withN && o.allPages) add("n=-1");
    if (o.page > 0) add("page=" + std::to_string(o.page));
    if (pdf && o.dpi > 0) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "dpi=%g", o.dpi);
        add(buf);
    }
    return out;
}

void checkLoadOptions(const LoadOptions &o) {
    if (o.page < 0 || o.page > 100000) throw Error("vipspp: LoadOptions::page must be 0..100000");
    if (o.dpi != 0 && !(o.dpi >= 1 && o.dpi <= 1200)) throw Error("vipspp: LoadOptions::dpi must be 1..1200 (or 0)");
}

// header only; `data` must stay alive while the image is used
VImage headerFromBuffer(const void *data, size_t len, const LoadOptions &o) {
    init();
    checkLoadOptions(o);
    if (len == 0) throw Error("vipspp: empty input");
    bool pdf = isPdf(data, len);
    if (pdf && !o.allowPdf) throw Error("vipspp: PDF input is not allowed (LoadOptions::allowPdf)");
    const char *loader = vips_foreign_find_load_buffer(data, len);
    if (!loader) {
        vips_error_clear();
        if (pdf) throw Error("vipspp: PDF support is switched off (configure({.allowPdf = true}))");
        throw Error("vipspp: unsupported or corrupt image data");
    }
    pdf = pdf || std::string(loader).rfind("pdfload", 0) == 0;
    if (pdf && !o.allowPdf) throw Error("vipspp: PDF input is not allowed (LoadOptions::allowPdf)");
    return guarded("cannot read image", [&] {
        return VImage::new_from_buffer(data, len, loaderOptionString(o, pdf, true).c_str());
    });
}

VImage loadHeader(const BlobPtr &blob, const LoadOptions &o = {}) {
    size_t len = 0;
    const void *data = vips_blob_get(blob.get(), &len);
    return headerFromBuffer(data, len, o);
}

Info infoOf(const VImage &img) {
    Info i;
    i.format = img.get_typeof("vips-loader") ? loaderToFormat(img.get_string("vips-loader")) : "unknown";
    i.orientation = orientationOf(img);
    i.pages = pagesIn(img);
    int pageHeight = img.get_typeof(VIPS_META_PAGE_HEIGHT) ? img.get_int(VIPS_META_PAGE_HEIGHT) : img.height();
    if (pageHeight <= 0 || pageHeight > img.height()) pageHeight = img.height();
    i.width = swapsAxes(i.orientation) ? pageHeight : img.width();
    i.height = swapsAxes(i.orientation) ? img.width() : pageHeight;
    i.hasAlpha = img.has_alpha();
    if (i.pages > 1 && img.get_typeof("delay")) {
        try {
            i.delays = img.get_array_int("delay");
        } catch (const vips::VError &) {
            vips_error_clear();
        }
    }
    if (img.get_typeof("loop")) i.loop = img.get_int("loop");
    return i;
}

void checkRange(double v, double lo, double hi, const std::string &name) {
    if (!(v >= lo && v <= hi)) {
        auto num = [](double d) {
            char buf[32];
            std::snprintf(buf, sizeof buf, "%g", d);
            return std::string(buf);
        };
        throw Error("vipspp: " + name + " must be " + num(lo) + ".." + num(hi));
    }
}

void checkPixelLimit(const VImage &img, const LoadOptions &o, std::uint64_t frames) {
    if (o.unlimited) return;
    if (o.maxPixels == 0)
        throw Error("vipspp: LoadOptions::maxPixels must be > 0 (set unlimited = true to switch the limit off)");
    std::uint64_t pixels = std::uint64_t(img.width()) * std::uint64_t(img.height());
    if (frames > 1 && img.get_typeof(VIPS_META_PAGE_HEIGHT) == 0) pixels *= frames;
    if (pixels > o.maxPixels)
        throw Error("vipspp: image is " + std::to_string(img.width()) + "x" + std::to_string(img.height()) +
                    (frames > 1 ? " (" + std::to_string(frames) + " frames)" : std::string()) +
                    " pixels, more than the limit of " + std::to_string(o.maxPixels));
}

// metadata fields that leave with the pixels unless kept
VImage withoutPrivateFields(VImage img, const MetadataKeep &keep) {
    gchar **fields = vips_image_get_fields(img.get_image());
    std::vector<std::string> drop;
    auto starts = [](const std::string &s, const char *p) { return s.rfind(p, 0) == 0; };
    for (gchar **f = fields; f && *f; f++) {
        std::string n(*f);
        bool exifField = starts(n, "exif-");
        bool copyrightField = n == "exif-ifd0-Copyright" || n == "exif-ifd0-Artist";
        bool d = false;
        if (exifField) d = !keep.exif && !(keep.copyright && (copyrightField || n == "exif-data"));
        else if (starts(n, "xmp")) d = !keep.xmp;
        else if (n == VIPS_META_ICC_NAME) d = !keep.icc;
        // comments, IPTC, Photoshop blocks and JPEG thumbnails never survive (only with keepMetadata(true))
        else if (starts(n, "png-comment") || starts(n, "iptc") || starts(n, "gif-comment") || starts(n, "jpeg-thumbnail") ||
                 starts(n, "photoshop") || starts(n, "heif-comment") || starts(n, "jpeg-comment"))
            d = true;
        if (d) drop.push_back(n);
    }
    g_strfreev(fields);
    if (drop.empty()) return img;
    img = img.copy();  // a new header: the source image (maybe shared) keeps its fields
    for (const auto &name : drop) img.remove(name.c_str());
    return img;
}

// 8-bit sRGB with 3 bands, or 4 with alpha: what the drawing operations below expect
VImage toRgb(VImage img) {
    if (img.interpretation() != VIPS_INTERPRETATION_sRGB || img.format() != VIPS_FORMAT_UCHAR)
        img = img.colourspace(VIPS_INTERPRETATION_sRGB);
    if (img.format() != VIPS_FORMAT_UCHAR) img = img.cast(VIPS_FORMAT_UCHAR);
    if (img.bands() == 2) img = img.colourspace(VIPS_INTERPRETATION_sRGB);  // grey + alpha
    if (img.bands() == 1) img = VImage::bandjoin(std::vector<VImage>{img, img, img});
    if (img.bands() > 4) img = img.extract_band(0, VImage::option()->set("n", 4));
    return img.copy(VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB));
}

VImage withAlpha(const VImage &img) { return img.has_alpha() ? img : img.bandjoin_const({255}); }

VImage srgb(const VImage &img) {
    return img.cast(VIPS_FORMAT_UCHAR).copy(VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB));
}

std::vector<double> rgba(Color c) { return {double(c.r), double(c.g), double(c.b), double(c.a)}; }

// constant image, 4 bands sRGB
VImage solid(int w, int h, Color c) {
    return VImage::black(w, h).new_from_image(rgba(c)).copy(VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB)).cast(VIPS_FORMAT_UCHAR);
}

// apply `f` to the colour bands only; alpha passes through. Works in 8-bit sRGB.
template <class F>
VImage onColour(const VImage &in, F &&f) {
    VImage img = toRgb(in);
    if (!img.has_alpha()) return srgb(f(img));
    VImage colours = img.extract_band(0, VImage::option()->set("n", 3));
    return srgb(f(colours)).bandjoin(img[3]);
}

// run `f` on every frame of an animation (a tall strip of `pages` frames) and stack the results
template <class F>
VImage mapPages(const VImage &img, int pages, F &&f) {
    if (pages <= 1) return f(img);
    int ph = img.height() / pages;
    std::vector<VImage> frames;
    frames.reserve(pages);
    for (int i = 0; i < pages; i++) {
        // one frame is a single page: drop the strip's page-height / n-pages, or libvips 8.18+ (whose
        // thumbnail_image() reads them) crops it as if it still held every frame ("bad extract area")
        VImage frame = img.extract_area(0, i * ph, img.width(), ph).copy();
        frame.remove(VIPS_META_PAGE_HEIGHT);
        frame.remove(VIPS_META_N_PAGES);
        frames.push_back(f(frame));
    }
    for (auto &fr : frames)
        if (fr.width() != frames[0].width() || fr.height() != frames[0].height())
            fr = fr.thumbnail_image(frames[0].width(), VImage::option()->set("height", frames[0].height())->set("size", VIPS_SIZE_FORCE));
    VImage out = VImage::arrayjoin(frames, VImage::option()->set("across", 1)).copy();
    out.set(VIPS_META_PAGE_HEIGHT, frames[0].height());
    out.set(VIPS_META_N_PAGES, pages);
    return out;
}

// antialiased 0..255 mask of a rounded rectangle (radius < 0: ellipse) of w x h
VImage shapeMask(int w, int h, int radius) {
    int ss = (std::int64_t(w) * h <= 1000000) ? 4 : (std::int64_t(w) * h <= 4000000 ? 2 : 1);  // supersampling
    double W = w * ss, H = h * ss;
    VImage xy = VImage::xyz(int(W), int(H)) + 0.5;  // pixel centres
    VImage x = xy[0], y = xy[1];
    VImage inside;
    if (radius < 0) {
        double rx = W / 2, ry = H / 2;
        VImage d = ((x - rx) / rx).pow(2) + ((y - ry) / ry).pow(2);
        inside = d <= 1.0;
    } else {
        double r = std::min<double>(radius * ss, std::min(W, H) / 2);
        VImage dx = ((x - W / 2).abs() - (W / 2 - r));
        VImage dy = ((y - H / 2).abs() - (H / 2 - r));
        dx = (dx > 0).ifthenelse(dx, 0);
        dy = (dy > 0).ifthenelse(dy, 0);
        inside = (dx.pow(2) + dy.pow(2)) <= r * r;
    }
    VImage m = inside.cast(VIPS_FORMAT_UCHAR);  // 255 / 0
    if (ss > 1) m = m.shrink(ss, ss).cast(VIPS_FORMAT_UCHAR);
    return m.copy(VImage::option()->set("interpretation", VIPS_INTERPRETATION_B_W));
}

// image * mask (alpha), keeping any existing transparency
VImage applyMask(VImage img, const VImage &mask) {
    img = withAlpha(toRgb(img));
    VImage alpha = img[img.bands() - 1];
    VImage colours = img.extract_band(0, VImage::option()->set("n", img.bands() - 1));
    VImage a = (alpha * mask / 255.0).cast(VIPS_FORMAT_UCHAR);
    return colours.bandjoin(a).copy(VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB));
}

// Pango markup is parsed by vips_text: escape the user's text
std::string escapeMarkup(std::string_view t) {
    std::string out;
    for (char c : t) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: out += c;
        }
    }
    return out;
}

// number of UTF-8 code points; -1 for invalid UTF-8
int utf8Length(std::string_view s) {
    int n = 0;
    for (std::size_t i = 0; i < s.size();) {
        unsigned char c = s[i];
        int len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (len == 0 || i + len > s.size()) return -1;
        for (int k = 1; k < len; k++)
            if ((static_cast<unsigned char>(s[i + k]) >> 6) != 2) return -1;
        i += len;
        n++;
    }
    return n;
}

// a mask struct -> one-band 8-bit image stretched to w x h
VImage maskImage(const Mask &m, int w, int h) {
    if (m.width < 1 || m.height < 1 || m.width > 16383 || m.height > 16383)
        throw Error("vipspp: mask: width and height must be 1..16383");
    if (m.pixels.size() != std::size_t(m.width) * std::size_t(m.height))
        throw Error("vipspp: mask: pixels must hold width * height bytes");
    // a copy of the pixels: `m` may be gone before the image is written (copy_memory() would not copy
    // here: the image is already in memory, so it would keep pointing at m.pixels)
    VImage img = VImage::new_from_memory_copy(const_cast<std::uint8_t *>(m.pixels.data()), m.pixels.size(), m.width, m.height, 1,
                                              VIPS_FORMAT_UCHAR);
    if (img.width() != w || img.height() != h)
        img = img.resize(double(w) / img.width(), VImage::option()->set("vscale", double(h) / img.height())->set("kernel", VIPS_KERNEL_LINEAR));
    if (img.width() != w || img.height() != h)  // rounding
        img = img.embed(0, 0, w, h, VImage::option()->set("extend", VIPS_EXTEND_COPY));
    return img.cast(VIPS_FORMAT_UCHAR);
}

// --------------------------------------------------------------- layers

int anchor(int canvas, int size, int offset, int side /* -1 start, 0 centre, 1 end */) {
    if (side < 0) return offset;
    if (side > 0) return canvas - size - offset;
    return (canvas - size) / 2 + offset;
}

std::pair<int, int> sidesOf(Gravity g) {
    switch (g) {
        case Gravity::Centre: return {0, 0};
        case Gravity::North: return {0, -1};
        case Gravity::NorthEast: return {1, -1};
        case Gravity::East: return {1, 0};
        case Gravity::SouthEast: return {1, 1};
        case Gravity::South: return {0, 1};
        case Gravity::SouthWest: return {-1, 1};
        case Gravity::West: return {-1, 0};
        case Gravity::NorthWest: return {-1, -1};
    }
    return {0, 0};
}

VipsBlendMode blendOf(BlendMode b) {
    switch (b) {
        case BlendMode::Multiply: return VIPS_BLEND_MODE_MULTIPLY;
        case BlendMode::Screen: return VIPS_BLEND_MODE_SCREEN;
        case BlendMode::Over: break;
    }
    return VIPS_BLEND_MODE_OVER;
}

void checkOverlay(const OverlayOptions &o) {
    checkRange(o.opacity, 0, 1, "overlay opacity");
    checkRange(o.widthPercent, 0, 1000, "overlay widthPercent");
    checkRange(o.tileSpacing, 0, 4096, "overlay tileSpacing");
    checkRange(o.x, -VIPS_MAX_COORD, VIPS_MAX_COORD, "overlay x");
    checkRange(o.y, -VIPS_MAX_COORD, VIPS_MAX_COORD, "overlay y");
}

// put `top` (any image) on `base`; size, opacity, position and tiling from `o`
VImage compose(const VImage &baseIn, VImage top, const OverlayOptions &o) {
    VImage base = toRgb(baseIn);
    bool opaque = !base.has_alpha();
    base = withAlpha(base);
    int W = base.width(), H = base.height();
    top = withAlpha(toRgb(top));
    if (o.widthPercent > 0) {
        int tw = std::max(1, int(std::lround(W * o.widthPercent / 100.0)));
        top = top.resize(double(tw) / top.width(), VImage::option()->set("kernel", VIPS_KERNEL_LANCZOS3));
    }
    if (o.opacity < 1) {
        VImage colours = top.extract_band(0, VImage::option()->set("n", 3));
        top = colours.bandjoin((top[3] * o.opacity).cast(VIPS_FORMAT_UCHAR));
    }
    top = srgb(top);
    int tw = top.width(), th = top.height();
    VImage layer;
    int x = 0, y = 0;
    if (o.tile) {
        int cw = tw + o.tileSpacing, ch = th + o.tileSpacing;
        VImage cell = o.tileSpacing ? top.embed(0, 0, cw, ch, VImage::option()->set("extend", VIPS_EXTEND_BLACK)) : top;
        int across = W / cw + 2, down = H / ch + 2;
        VImage sheet = cell.replicate(across, down);
        int sx = ((-o.x) % cw + cw) % cw, sy = ((-o.y) % ch + ch) % ch;
        layer = srgb(sheet.extract_area(sx, sy, W, H));
    } else {
        auto [hs, vs] = sidesOf(o.gravity);
        x = anchor(W, tw, o.x, hs);
        y = anchor(H, th, o.y, vs);
        // the part of `top` that lands on the image
        int l = std::max(0, x), t = std::max(0, y), r = std::min(W, x + tw), b = std::min(H, y + th);
        if (r <= l || b <= t) return opaque ? srgb(base.extract_band(0, VImage::option()->set("n", 3))) : base;
        layer = top.extract_area(l - x, t - y, r - l, b - t);
        x = l;
        y = t;
    }
    VImage out = srgb(base.composite2(layer, blendOf(o.blend), VImage::option()->set("x", x)->set("y", y)));
    if (opaque) out = out.extract_band(0, VImage::option()->set("n", 3));
    return out;
}

// RGBA layer: `colour` where the 0..255 mask is set
VImage colourLayer(const VImage &mask, Color c) {
    VImage rgb = solid(mask.width(), mask.height(), Color{c.r, c.g, c.b, 255}).extract_band(0, VImage::option()->set("n", 3));
    return srgb(rgb.bandjoin((mask * (c.a / 255.0)).cast(VIPS_FORMAT_UCHAR)));
}

bool safeFont(const std::string &f) {
    if (f.empty() || f.size() > 100) return false;
    for (unsigned char c : f)
        if (!(std::isalnum(c) || c == ' ' || c == '-' || c == '_' || c == ',' || c == '.')) return false;
    return true;
}

// text (shadow, outline and letters) as an RGBA image; `fitWidth` > 0 picks the size
VImage textLayer(std::string_view text, const TextOptions &o, int fitWidth, int fitHeight) {
    if (text.empty()) throw Error("vipspp: text: the text is empty");
    if (text.size() > 2000) throw Error("vipspp: text: at most 2000 bytes");
    if (utf8Length(text) < 0) throw Error("vipspp: text: not valid UTF-8");
    if (!safeFont(o.font)) throw Error("vipspp: text: font must be 1..100 letters, digits, spaces or - _ , .");
    checkRange(o.size, 4, 1000, "text size");
    checkRange(o.opacity, 0, 1, "text opacity");
    checkRange(o.outline, 0, 20, "text outline");
    checkRange(o.shadowOffset, 0, 50, "text shadowOffset");
    checkRange(o.widthPercent, 0, 100, "text widthPercent");
    std::string markup = o.markup ? std::string(text) : escapeMarkup(text);
    auto draw = [&](int size) {
        return VImage::text(markup.c_str(), VImage::option()->set("font", (o.font + " " + std::to_string(size)).c_str())->set("dpi", 72));
    };
    VImage mask = draw(o.size);
    if (fitWidth > 0 && mask.width() > 0) {
        // one line, as wide as asked (bigger or smaller): draw again at the right size, then fine-tune
        double scale = double(fitWidth) / mask.width();
        if (fitHeight > 0) scale = std::min(scale, double(fitHeight) / mask.height());
        int size = std::clamp(int(std::lround(o.size * scale)), 4, 1000);
        if (size != o.size) mask = draw(size);
        double fine = double(fitWidth) / mask.width();
        if (fitHeight > 0) fine = std::min(fine, double(fitHeight) / mask.height());
        if (std::abs(fine - 1) > 0.01) mask = mask.resize(fine);
    }
    int blur = o.shadow ? 2 : 0;
    int pad = o.outline + (o.shadow ? o.shadowOffset + 3 * blur + 1 : 0);
    if (pad > 0) mask = mask.embed(pad, pad, mask.width() + 2 * pad, mask.height() + 2 * pad);
    mask = mask.cast(VIPS_FORMAT_UCHAR);
    std::vector<VImage> layers;
    layers.push_back(solid(mask.width(), mask.height(), Color{0, 0, 0, 0}));
    if (o.shadow) {
        VImage s = mask;
        if (o.outline > 0) s = s.rank(2 * o.outline + 1, 2 * o.outline + 1, (2 * o.outline + 1) * (2 * o.outline + 1) - 1);
        s = s.embed(o.shadowOffset, o.shadowOffset, s.width(), s.height());
        if (blur) s = s.gaussblur(blur);
        layers.push_back(colourLayer(s.cast(VIPS_FORMAT_UCHAR), o.shadowColor));
    }
    if (o.outline > 0) {
        int k = 2 * o.outline + 1;
        layers.push_back(colourLayer(mask.rank(k, k, k * k - 1), o.outlineColor));
    }
    layers.push_back(colourLayer(mask, o.color));
    std::vector<int> modes(layers.size() - 1, VIPS_BLEND_MODE_OVER);
    VImage out = srgb(VImage::composite(layers, modes));
    if (o.opacity < 1) out = srgb(out.extract_band(0, VImage::option()->set("n", 3)).bandjoin(out[3] * o.opacity));
    return out;
}

VImage rotateAny(const VImage &in, double degrees, Color bg) {
    VImage img = toRgb(in);
    if (bg.a < 255) img = withAlpha(img);
    std::vector<double> b = rgba(bg);
    if (img.bands() == 3) b.pop_back();
    return srgb(img.rotate(degrees, VImage::option()->set("background", b)));
}

}  // namespace

// ---------------------------------------------------------------- colours

namespace {
struct NamedColor {
    const char *name;
    Color c;
};
const NamedColor kCssColors[] = {
#include "css_colors.inc"
};

std::string lowerTrim(std::string_view t) {
    while (!t.empty() && std::isspace(static_cast<unsigned char>(t.front()))) t.remove_prefix(1);
    while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back()))) t.remove_suffix(1);
    std::string s(t);
    for (auto &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// "12", "12.5", "50%"; percent -> scaled by `full`; deg suffix allowed when `angle`
std::optional<double> number(std::string s, double full, bool angle = false) {
    s = lowerTrim(s);
    bool pct = !s.empty() && s.back() == '%';
    if (pct) s.pop_back();
    if (angle && s.size() > 3 && s.compare(s.size() - 3, 3, "deg") == 0) s.resize(s.size() - 3);
    if (s.empty() || s.size() > 32) return std::nullopt;
    char *end = nullptr;
    double v = std::strtod(s.c_str(), &end);
    if (end != s.c_str() + s.size() || !std::isfinite(v)) return std::nullopt;
    return pct ? v / 100.0 * full : v;
}

std::uint8_t clampByte(double v) { return static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0, 255.0))); }

// "rgb(1, 2, 3)", "rgba(1 2 3 / 50%)", "hsl(120deg 100% 50%)"
std::optional<Color> functional(const std::string &s) {
    auto open = s.find('('), close = s.rfind(')');
    if (open == std::string::npos || close != s.size() - 1) return std::nullopt;
    std::string fn = s.substr(0, open);
    if (fn != "rgb" && fn != "rgba" && fn != "hsl" && fn != "hsla") return std::nullopt;
    std::string body = s.substr(open + 1, close - open - 1);
    for (auto &c : body)
        if (c == ',' || c == '/') c = ' ';
    std::vector<std::string> parts;
    std::size_t i = 0;
    while (i < body.size()) {
        while (i < body.size() && body[i] == ' ') i++;
        std::size_t j = i;
        while (j < body.size() && body[j] != ' ') j++;
        if (j > i) parts.push_back(body.substr(i, j - i));
        i = j;
    }
    if (parts.size() != 3 && parts.size() != 4) return std::nullopt;
    double alpha = 1;
    if (parts.size() == 4) {
        auto a = number(parts[3], 1);
        if (!a) return std::nullopt;
        alpha = std::clamp(*a, 0.0, 1.0);
    }
    if (fn[0] == 'r') {
        double v[3];
        for (int k = 0; k < 3; k++) {
            auto n = number(parts[k], 255);
            if (!n) return std::nullopt;
            v[k] = *n;
        }
        return Color{clampByte(v[0]), clampByte(v[1]), clampByte(v[2]), clampByte(alpha * 255)};
    }
    auto h = number(parts[0], 360, true), sat = number(parts[1], 1), lig = number(parts[2], 1);
    if (!h || !sat || !lig || parts[1].back() != '%' || parts[2].back() != '%') return std::nullopt;
    double hh = std::fmod(std::fmod(*h, 360) + 360, 360) / 360, S = std::clamp(*sat, 0.0, 1.0), L = std::clamp(*lig, 0.0, 1.0);
    auto f = [&](double n) {
        double k = std::fmod(n + hh * 12, 12);
        double a = S * std::min(L, 1 - L);
        return L - a * std::max(-1.0, std::min({k - 3, 9 - k, 1.0}));
    };
    return Color{clampByte(f(0) * 255), clampByte(f(8) * 255), clampByte(f(4) * 255), clampByte(alpha * 255)};
}
}  // namespace

std::optional<Color> parseColor(std::string_view text) {
    if (text.size() > 100) return std::nullopt;
    std::string s = lowerTrim(text);
    if (s.find('(') != std::string::npos) return functional(s);
    for (const auto &n : kCssColors)
        if (s == n.name) return n.c;
    std::string_view t = s;
    if (t.rfind("rgb:", 0) == 0) t.remove_prefix(4);
    if (!t.empty() && t[0] == '#') t.remove_prefix(1);
    auto hex = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        return -1;
    };
    for (char ch : t)
        if (hex(ch) < 0) return std::nullopt;
    auto byte = [&](std::size_t i) { return static_cast<std::uint8_t>(hex(t[i]) * 16 + hex(t[i + 1])); };
    auto nib = [&](std::size_t i) { return static_cast<std::uint8_t>(hex(t[i]) * 17); };
    if (t.size() == 3) return Color{nib(0), nib(1), nib(2), 255};
    if (t.size() == 4) return Color{nib(0), nib(1), nib(2), nib(3)};
    if (t.size() == 6) return Color{byte(0), byte(2), byte(4), 255};
    if (t.size() == 8) return Color{byte(0), byte(2), byte(4), byte(6)};
    return std::nullopt;
}

// ---------------------------------------------------------------- formats

std::string toString(Format f) {
    switch (f) {
        case Format::Jpeg: return "jpeg";
        case Format::Png: return "png";
        case Format::Webp: return "webp";
        case Format::Avif: return "avif";
        case Format::Gif: return "gif";
        case Format::Tiff: return "tiff";
    }
    return "jpeg";
}

std::optional<Format> formatFromString(std::string_view n) {
    if (n == "jpeg" || n == "jpg") return Format::Jpeg;
    if (n == "png") return Format::Png;
    if (n == "webp") return Format::Webp;
    if (n == "avif") return Format::Avif;
    if (n == "gif") return Format::Gif;
    if (n == "tiff" || n == "tif") return Format::Tiff;
    return std::nullopt;
}

std::string mimeType(Format f) { return "image/" + toString(f); }

std::string extension(Format f) { return f == Format::Jpeg ? "jpg" : toString(f); }

bool supports(Format f) {
    init();
    static std::once_flag once;
    static bool avif = false;
    switch (f) {
        case Format::Jpeg: return vips_type_find("VipsOperation", "jpegsave_buffer") != 0;
        case Format::Png: return vips_type_find("VipsOperation", "pngsave_buffer") != 0;
        case Format::Webp: return vips_type_find("VipsOperation", "webpsave_buffer") != 0;
        case Format::Gif: return vips_type_find("VipsOperation", "gifsave_buffer") != 0;
        case Format::Tiff: return vips_type_find("VipsOperation", "tiffsave_buffer") != 0;
        case Format::Avif:
            // the saver can exist without an AV1 encoder plugin: try a tiny real encode once
            std::call_once(once, [] {
                if (vips_type_find("VipsOperation", "heifsave_buffer") == 0) return;
                try {
                    VImage px = VImage::black(8, 8, VImage::option()->set("bands", 3));
                    VipsBlob *b = px.heifsave_buffer(VImage::option()->set(
                        "compression", static_cast<int>(VIPS_FOREIGN_HEIF_COMPRESSION_AV1)));
                    vips_area_unref(VIPS_AREA(b));
                    avif = true;
                } catch (const vips::VError &) {
                    vips_error_clear();
                }
            });
            return avif;
    }
    return false;
}

Info metadata(std::string_view bytes) { return metadata(bytes, LoadOptions{}); }

Info metadata(std::string_view bytes, const LoadOptions &o) {
    // header only: libvips reads straight from `bytes` (no copy), and we are done before returning
    LoadOptions one = o;
    one.allPages = false;  // the size of one page
    return infoOf(headerFromBuffer(bytes.data(), bytes.size(), one));
}

GrayPixels analysisPixels(std::string_view bytes, int maxSide, const LoadOptions &o) {
    if (maxSide < 8 || maxSide > 4096) throw Error("vipspp: analysisPixels: maxSide must be 8..4096");
    auto blob = copyToBlob(bytes);
    LoadOptions one = o;
    one.allPages = false;
    VImage header = loadHeader(blob, one);
    Info info = infoOf(header);
    checkPixelLimit(header, o, 1);
    std::string optionString = loaderOptionString(one, info.format == "pdf", false);
    return guarded("cannot analyse", [&] {
        auto op = VImage::option()->set("height", maxSide)->set("no_rotate", !o.autoOrient);
        if (!optionString.empty()) op->set("option_string", optionString.c_str());
        VImage small = VImage::thumbnail_buffer(blob.get(), maxSide, op);
        if (small.has_alpha()) small = small.flatten(VImage::option()->set("background", std::vector<double>{255, 255, 255}));
        small = small.colourspace(VIPS_INTERPRETATION_B_W);
        if (small.bands() > 1) small = small[0];
        small = small.cast(VIPS_FORMAT_UCHAR);
        GrayPixels g;
        g.width = small.width();
        g.height = small.height();
        g.sourceWidth = o.autoOrient ? info.width : header.width();
        g.sourceHeight = o.autoOrient ? info.height : header.height();
        size_t len = 0;
        void *mem = small.write_to_memory(&len);
        g.pixels.assign(static_cast<std::uint8_t *>(mem), static_cast<std::uint8_t *>(mem) + len);
        g_free(mem);
        return g;
    });
}

// ---------------------------------------------------------------- masks

Mask Mask::fromGray(const GrayPixels &g) {
    Mask m;
    m.width = g.width;
    m.height = g.height;
    m.pixels = g.pixels;
    if (m.pixels.size() != std::size_t(m.width) * std::size_t(m.height) || m.width < 1 || m.height < 1)
        throw Error("vipspp: Mask::fromGray: pixels must hold width * height bytes");
    return m;
}

namespace {
constexpr int kMaskSize = 512;

Mask render(const VImage &img) {
    Mask m;
    m.width = img.width();
    m.height = img.height();
    size_t len = 0;
    void *mem = img.cast(VIPS_FORMAT_UCHAR).write_to_memory(&len);
    m.pixels.assign(static_cast<std::uint8_t *>(mem), static_cast<std::uint8_t *>(mem) + len);
    g_free(mem);
    return m;
}
}  // namespace

Mask Mask::ellipse(double cx, double cy, double rx, double ry) {
    checkRange(cx, -10, 10, "Mask::ellipse cx");
    checkRange(cy, -10, 10, "Mask::ellipse cy");
    checkRange(rx, 0.001, 10, "Mask::ellipse rx");
    checkRange(ry, 0.001, 10, "Mask::ellipse ry");
    init();
    return guarded("cannot draw a mask", [&] {
        double S = kMaskSize;
        VImage xy = (VImage::xyz(kMaskSize, kMaskSize) + 0.5) / S;
        VImage d = ((xy[0] - cx) / rx).pow(2) + ((xy[1] - cy) / ry).pow(2);
        // 1 pixel of antialiasing at the edge
        double soft = 2.0 / (S * std::min(rx, ry));
        VImage v = ((1.0 - d) / soft + 0.5) * 255;
        return render((v > 255).ifthenelse(255, (v < 0).ifthenelse(0, v)));
    });
}

Mask Mask::rect(double left, double top, double width, double height) {
    checkRange(left, -10, 10, "Mask::rect left");
    checkRange(top, -10, 10, "Mask::rect top");
    checkRange(width, 0, 10, "Mask::rect width");
    checkRange(height, 0, 10, "Mask::rect height");
    Mask m;
    m.width = m.height = kMaskSize;
    m.pixels.assign(std::size_t(kMaskSize) * kMaskSize, 0);
    int x0 = std::clamp(int(std::lround(left * kMaskSize)), 0, kMaskSize), y0 = std::clamp(int(std::lround(top * kMaskSize)), 0, kMaskSize);
    int x1 = std::clamp(int(std::lround((left + width) * kMaskSize)), 0, kMaskSize),
        y1 = std::clamp(int(std::lround((top + height) * kMaskSize)), 0, kMaskSize);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) m.pixels[std::size_t(y) * kMaskSize + x] = 255;
    return m;
}

Mask &Mask::invert() {
    for (auto &p : pixels) p = static_cast<std::uint8_t>(255 - p);
    return *this;
}

// ---------------------------------------------------------------- Image

struct Output {
    Format format = Format::Jpeg;
    int quality = 0;  // 0 = default of the format
    bool progressive = false;
    bool lossless = false;
    int effort = -1;  // -1 = default
    bool smartSubsample = false;  // WebP
    int compression = 6;
    int colours = 256;  // GIF
    double dither = 1.0;
    bool interlace = false;
    TiffCompression tiff = TiffCompression::Lzw;
    int threads = 0;  // threads(): libvips threads for this toBuffer(), 0 = global
};

struct Image::State {
    std::string loadOptions;  // page / dpi for shrink-on-load (libvips option string)
    // what other images' pixels (overlay / watermark logos) are read from: kept alive as long as this
    // pipeline. Declared first: destroyed after everything that reads from it.
    std::vector<std::shared_ptr<const void>> deps;
    BlobPtr source;                    // destroyed after the images that read from it
    std::optional<vips::VSource> file; // loadFile(): read from disk as needed
    VImage img;                        // the pipeline so far (lazy: nothing decoded until toBuffer)
    bool pristine = true;              // nothing done yet: resize() can use shrink-on-load
    bool autoOrient = true;
    bool keepAll = false;              // keepMetadata(true)
    MetadataKeep keep{};
    Output out;
    bool formatChosen = false;         // jpeg() / png() / ... called
    Color background{255, 255, 255, 255};  // where transparency can't be kept (JPEG)
    int roundRadius = 0;                   // last round(): border() follows it (0 = square)
    int pages = 1;                         // frames in `img` (a strip, see mapPages)
    std::optional<Clock::time_point> deadline;  // LoadOptions::timeoutMs

    // the image with the EXIF orientation applied; does not change the state
    VImage settled() const {
        if (!pristine || !autoOrient) return img;
        return guarded("cannot rotate", [&] { return mapPages(img, pages, [](const VImage &p) { return p.autorot(); }); });
    }
    // apply the EXIF orientation once, before any operation that isn't a resize
    void settle() {
        if (!pristine) return;
        img = settled();
        pristine = false;
    }
    int frameHeight() const { return img.height() / std::max(1, pages); }
    // settle, then run `f` on every frame
    template <class F>
    void apply(const char *what, F &&f) {
        settle();
        img = guarded(what, [&] { return mapPages(img, pages, f); });
    }
};

Image::Image(const Image &other) : s_(std::make_shared<State>(*other.s_)) {}

Image &Image::operator=(const Image &other) {
    if (this != &other) s_ = std::make_shared<State>(*other.s_);
    return *this;
}

Image::~Image() = default;

namespace {
void startImage(Image::State &s, const LoadOptions &o) {
    s.autoOrient = o.autoOrient;
    s.pages = 1;
    if (o.allPages) {
        // frames actually loaded (from `page` on): the strip's height / one frame's height
        int ph = s.img.get_typeof(VIPS_META_PAGE_HEIGHT) ? s.img.get_int(VIPS_META_PAGE_HEIGHT) : s.img.height();
        if (ph > 0 && ph <= s.img.height()) s.pages = s.img.height() / ph;
    }
    if (s.pages > 1 && s.img.height() % s.pages != 0) s.pages = 1;  // odd frame sizes: first frame only
    checkPixelLimit(s.img, o, std::uint64_t(s.pages));
    if (o.timeoutMs < 0) throw Error("vipspp: LoadOptions::timeoutMs must be >= 0");
    if (o.timeoutMs > 0) s.deadline = Clock::now() + std::chrono::milliseconds(o.timeoutMs);
    // default output: same as the input where we can write it
    std::string f = infoOf(s.img).format;
    bool animated = s.pages > 1;
    s.out.format = f == "gif"     ? (animated && supports(Format::Gif) ? Format::Gif : Format::Png)
                   : f == "png"   ? Format::Png
                   : f == "webp"  ? Format::Webp
                   : f == "heif"  ? (supports(Format::Avif) ? Format::Avif : Format::Jpeg)
                                  : Format::Jpeg;
}
}  // namespace

Image Image::load(std::string_view bytes, const LoadOptions &o) {
    auto s = std::make_shared<State>();
    s->source = copyToBlob(bytes);
    s->img = loadHeader(s->source, o);
    s->loadOptions = loaderOptionString(o, infoOf(s->img).format == "pdf", false);
    startImage(*s, o);
    return Image(s);
}

Image Image::loadFile(const std::string &path, const LoadOptions &o) {
    init();
    if (path.empty() || path.find('\0') != std::string::npos) throw Error("vipspp: loadFile: bad path");
    checkLoadOptions(o);
    auto s = std::make_shared<State>();
    bool pdf = false;
    s->img = guarded("cannot read file", [&] {
        // a source reads the file by name only: no "[option]" parsing in the path, loader from the content
        vips::VSource src = vips::VSource::new_from_file(path.c_str());
        const char *loader = vips_foreign_find_load_source(src.get_source());
        if (!loader) {
            vips_error_clear();
            throw Error("vipspp: unsupported or corrupt image file (or a loader that is switched off)");
        }
        pdf = std::string(loader).rfind("pdfload", 0) == 0;
        if (pdf && !o.allowPdf) throw Error("vipspp: PDF input is not allowed (LoadOptions::allowPdf)");
        VImage img = VImage::new_from_source(src, loaderOptionString(o, pdf, true).c_str());
        s->file = src;
        return img;
    });
    s->loadOptions = loaderOptionString(o, pdf, false);
    startImage(*s, o);
    return Image(s);
}

namespace {
// 0.7.1 linear-light fast path: an 8-bit sRGB or grey JPEG without an ICC profile (anything else goes
// through libvips' own thumbnail(linear))
bool linearFastPathFits(const VImage &img) {
    std::string loader = img.get_typeof("vips-loader") ? img.get_string("vips-loader") : "";
    if (loader.rfind("jpegload", 0) != 0) return false;
    if (img.format() != VIPS_FORMAT_UCHAR || (img.bands() != 3 && img.bands() != 1)) return false;
    if (img.get_typeof(VIPS_META_ICC_NAME)) return false;
    auto in = img.interpretation();
    return in == VIPS_INTERPRETATION_sRGB || in == VIPS_INTERPRETATION_B_W;
}
// sRGB 8-bit -> linear 16-bit and back, as lookup tables (made once)
const VImage &toLinearLut() {
    static const VImage lut = [] {
        std::uint16_t t[256];
        for (int i = 0; i < 256; i++) {
            double a = i / 255.0;
            t[i] = static_cast<std::uint16_t>(std::lround((a <= 0.04045 ? a / 12.92 : std::pow((a + 0.055) / 1.055, 2.4)) * 65535.0));
        }
        return VImage::new_from_memory_copy(t, sizeof t, 256, 1, 1, VIPS_FORMAT_USHORT);
    }();
    return lut;
}
const VImage &fromLinearLut() {
    static const VImage lut = [] {
        std::vector<std::uint8_t> t(65536);
        for (int i = 0; i < 65536; i++) {
            double a = i / 65535.0;
            t[i] = static_cast<std::uint8_t>(std::clamp(std::lround((a <= 0.0031308 ? a * 12.92 : 1.055 * std::pow(a, 1 / 2.4) - 0.055) * 255.0), 0L, 255L));
        }
        return VImage::new_from_memory_copy(t.data(), t.size(), 65536, 1, 1, VIPS_FORMAT_UCHAR);
    }();
    return lut;
}
VImage linearResize(const VImage &in, int tw, int th) {
    auto interp = in.interpretation();
    VImage lin = in.maplut(toLinearLut()).copy(VImage::option()->set("interpretation", VIPS_INTERPRETATION_MULTIBAND));
    VImage r = lin.resize(double(tw) / lin.width(), VImage::option()
                                                        ->set("vscale", double(th) / lin.height())
                                                        ->set("kernel", VIPS_KERNEL_LANCZOS3));
    if (r.width() != tw || r.height() != th)  // rounding: never off by more than a pixel
        r = r.embed(0, 0, std::max(tw, r.width()), std::max(th, r.height()), VImage::option()->set("extend", VIPS_EXTEND_COPY))
                .extract_area(0, 0, tw, th);
    return r.maplut(fromLinearLut()).copy(VImage::option()->set("interpretation", interp));
}
}  // namespace

namespace {
std::optional<Focus> focusOf(Position p) {
    switch (p) {
        case Position::North: return Focus{0.5, 0};
        case Position::NorthEast: return Focus{1, 0};
        case Position::East: return Focus{1, 0.5};
        case Position::SouthEast: return Focus{1, 1};
        case Position::South: return Focus{0.5, 1};
        case Position::SouthWest: return Focus{0, 1};
        case Position::West: return Focus{0, 0.5};
        case Position::NorthWest: return Focus{0, 0};
        // 0.6.0: the centre too. libvips' thumbnail(crop=centre) first makes the whole scaled image in
        // memory (vips_image_copy_memory) and only then cuts the box out; scaling to cover and cutting
        // first makes only the pixels that are kept (resize() then keeps just the box in memory).
        case Position::Centre: return Focus{0.5, 0.5};
        default: return std::nullopt;  // attention / entropy need the whole picture
    }
}
}  // namespace

Image &Image::resize(int width, int height, const ResizeOptions &in) {
    if (width < 0 || height < 0) throw Error("vipspp: resize: width and height must not be negative");
    if (width == 0 && height == 0) throw Error("vipspp: resize: give a width, a height or both");
    if (width > VIPS_MAX_COORD || height > VIPS_MAX_COORD) throw Error("vipspp: resize: size too large");
    bool both = width > 0 && height > 0;
    ResizeOptions o = in;
    if (o.fit == Fit::Limit) {
        o.fit = Fit::Inside;
        o.withoutEnlargement = true;
    } else if (o.fit == Fit::LimitFill) {
        o.fit = Fit::Cover;
        o.withoutEnlargement = true;
    } else if (o.fit == Fit::MinimumFit) {
        return resizeBox(width, height, ResizeOptions{.fit = Fit::Inside, .linear = o.linear}, true);
    }

    if (both && o.fit == Fit::Contain) {
        resizeBox(width, height, ResizeOptions{.fit = Fit::Inside, .withoutEnlargement = o.withoutEnlargement, .linear = o.linear});
        s_->img = guarded("cannot pad", [&] {
            return mapPages(s_->img, s_->pages, [&](const VImage &frame) -> VImage {
                VImage img = toRgb(frame);
                if (o.blurredBackground) img = img.copy_memory();  // read twice: front and blurred back
                if (img.width() > width || img.height() > height) return img;  // can't happen, but never crash
                int x = (width - img.width()) / 2, y = (height - img.height()) / 2;
                if (o.blurredBackground) {
                    // the same picture, enlarged to cover the box and blurred, behind it
                    VImage back = img.thumbnail_image(width, VImage::option()->set("height", height)->set("crop", VIPS_INTERESTING_CENTRE));
                    if (back.width() < width || back.height() < height)
                        back = back.resize(std::max(double(width) / back.width(), double(height) / back.height()) * 1.01)
                                   .extract_area(0, 0, width, height);
                    double sigma = std::max(2.0, std::max(width, height) / 30.0);
                    back = srgb(back.gaussblur(sigma));
                    OverlayOptions centre;
                    return compose(back, img, centre);
                }
                if (o.background.a < 255) img = withAlpha(img);
                std::vector<double> bg = rgba(o.background);
                if (img.bands() == 3) bg.pop_back();
                return img.embed(x, y, width, height,
                                 VImage::option()->set("extend", static_cast<int>(VIPS_EXTEND_BACKGROUND))->set("background", bg));
            });
        });
        return *this;
    }

    auto focus = o.focus ? o.focus : focusOf(o.position);
    if (both && o.fit == Fit::Cover && focus) {
        // scale so the image covers the box, then cut the box out around the focus point
        int W, H;
        if (s_->pristine) {
            Info i = infoOf(s_->img);
            W = s_->autoOrient ? i.width : s_->img.width();
            H = s_->autoOrient ? i.height : s_->frameHeight();
        } else {
            W = s_->img.width();
            H = s_->frameHeight();
        }
        double scale = std::max(double(width) / W, double(height) / H);
        if (o.withoutEnlargement) scale = std::min(scale, 1.0);
        // 0.6.1: one scale for both sides. Before, fill (force) to ceil(W * scale) x ceil(H * scale) stretched the
        // picture by up to a pixel on one side (e.g. 1000x872 -> 345x300 for a 300x300 box, 0.3% wider);
        // fitting the side that decides the scale and letting the other follow keeps the aspect ratio,
        // the same as libvips' thumbnail(crop=centre).
        if (scale == 1.0) s_->settle();
        else if (double(width) / W >= double(height) / H) resizeBox(width, 0, ResizeOptions{.fit = Fit::Inside, .linear = o.linear});
        else resizeBox(0, height, ResizeOptions{.fit = Fit::Inside, .linear = o.linear});
        int tw = s_->img.width();
        int th = s_->frameHeight();
        int cw = std::min(width, tw), ch = std::min(height, th);
        double fx = std::clamp(focus->x, 0.0, 1.0), fy = std::clamp(focus->y, 0.0, 1.0);
        int left = std::clamp(int(std::lround(fx * tw - cw / 2.0)), 0, tw - cw);
        int top = std::clamp(int(std::lround(fy * th - ch / 2.0)), 0, th - ch);
        if (!o.focus && o.position == Position::Centre) {
            // the same box as libvips' crop=centre (and vipspp before 0.6.0): an odd margin puts the extra pixel on the right / bottom
            left = (tw - cw) / 2;
            top = (th - ch) / 2;
        }
        s_->apply("cannot crop", [&](const VImage &p) { return p.extract_area(left, top, cw, ch); });
        if (!o.focus && o.position == Position::Centre) {
            // as before, the centre crop is kept in memory, so the Image can still be written twice or
            // from several threads at once (the shared-image use in tests/thread.test.cc). Only the box
            // is kept now, made with threads() threads.
            s_->img = guarded("cannot crop", [&] {
                VImage in = s_->img;
                if (s_->out.threads > 0) {
                    in = in.copy();
                    in.set("concurrency", s_->out.threads);
                }
                return in.copy_memory();
            });
        }
        return *this;
    }
    return resizeBox(width, height, o);
}

Image &Image::resizeBox(int width, int height, const ResizeOptions &o, bool enlargeOnly) {
    if (width < 0 || height < 0) throw Error("vipspp: resize: width and height must not be negative");
    if (width == 0 && height == 0) throw Error("vipspp: resize: give a width, a height or both");
    if (width > VIPS_MAX_COORD || height > VIPS_MAX_COORD) throw Error("vipspp: resize: size too large");

    bool both = width > 0 && height > 0;
    VipsSize size = enlargeOnly ? VIPS_SIZE_UP : o.withoutEnlargement ? VIPS_SIZE_DOWN : VIPS_SIZE_BOTH;
    if (both && o.fit == Fit::Fill) size = VIPS_SIZE_FORCE;
    VipsInteresting crop = VIPS_INTERESTING_NONE;
    bool cropping = both && o.fit == Fit::Cover;
    if (cropping)
        crop = o.position == Position::Attention ? VIPS_INTERESTING_ATTENTION
               : o.position == Position::Entropy ? VIPS_INTERESTING_ENTROPY
                                                 : VIPS_INTERESTING_CENTRE;
    int w = width > 0 ? width : VIPS_MAX_COORD;
    auto opts = [&] {
        auto op = VImage::option();
        op->set("height", height > 0 ? height : VIPS_MAX_COORD)->set("size", static_cast<int>(size));
        if (cropping) op->set("crop", static_cast<int>(crop));
        if (o.linear) op->set("linear", true);
        return op;
    };

    if (o.linear && !cropping && size != VIPS_SIZE_UP && s_->pristine && s_->pages == 1 && s_->loadOptions.empty() &&
        linearFastPathFits(s_->img)) {
        // 0.7.1: libvips' thumbnail(linear) decodes the whole JPEG and turns all of it into float linear
        // light, which is where most of its time went. Here: decode at 1/2, 1/4 or 1/8 (in the DCT),
        // leaving at least 2x for the linear-light scale, then scale 16-bit linear values (a lookup table
        // each way) with the same Lanczos3 resize. In our test as accurate (SSIM 0.9591 vs 0.9596 against
        // a linear-light reference) and ~1.2x to 2x faster.
        Info i = infoOf(s_->img);
        int W = s_->autoOrient ? i.width : s_->img.width(), H = s_->autoOrient ? i.height : s_->img.height();
        int tw, th;
        if (size == VIPS_SIZE_FORCE) {
            tw = width, th = height;
        } else {
            double sc = !both ? (width > 0 ? double(width) / W : double(height) / H)
                              : std::min(double(width) / W, double(height) / H);
            bool byWidth = width > 0 && (!both || double(width) / W <= double(height) / H);
            tw = byWidth ? width : std::max(1, int(std::lround(W * sc)));
            th = byWidth ? std::max(1, int(std::lround(H * sc))) : height;
            if (size == VIPS_SIZE_DOWN && sc >= 1.0) tw = W, th = H;
        }
        if (tw == W && th == H) {
            s_->settle();
            return *this;
        }
        double f = std::min(double(W) / tw, double(H) / th);
        int shrink = f >= 16 ? 8 : f >= 8 ? 4 : f >= 4 ? 2 : 1;
        s_->pristine = false;
        s_->img = guarded("cannot resize", [&] {
            VImage in = s_->img;
            if (shrink > 1) {
                std::string opt = "shrink=" + std::to_string(shrink);
                in = s_->file ? VImage::new_from_source(*s_->file, opt.c_str())
                              : VImage::new_from_buffer(VIPS_AREA(s_->source.get())->data, VIPS_AREA(s_->source.get())->length, opt.c_str());
            }
            if (s_->autoOrient) in = in.autorot();
            return linearResize(in, tw, th);
        });
        return *this;
    }
    if (s_->pristine && s_->pages == 1) {
        // shrink-on-load: JPEG / WebP decode straight at a smaller size, much faster for big photos
        s_->pristine = false;
        s_->img = guarded("cannot resize", [&] {
            auto op = opts()->set("no_rotate", !s_->autoOrient);
            if (!s_->loadOptions.empty()) op->set("option_string", s_->loadOptions.c_str());
            if (s_->file) return VImage::thumbnail_source(*s_->file, w, op);
            return VImage::thumbnail_buffer(s_->source.get(), w, op);
        });
    } else {
        s_->apply("cannot resize", [&](const VImage &p) { return p.thumbnail_image(w, opts()); });
    }
    return *this;
}

Image &Image::rotate(int degrees) {
    int d = ((degrees % 360) + 360) % 360;
    if (d % 90 != 0) throw Error("vipspp: rotate: only multiples of 90 degrees (use rotate(degrees, background) for others)");
    s_->settle();
    if (d == 0) return *this;
    VipsAngle a = d == 90 ? VIPS_ANGLE_D90 : d == 180 ? VIPS_ANGLE_D180 : VIPS_ANGLE_D270;
    s_->apply("cannot rotate", [&](const VImage &p) { return p.rot(a); });
    return *this;
}

Image &Image::rotate(double degrees, Color bg) {
    checkRange(degrees, -36000, 36000, "rotate angle");
    double d = std::fmod(std::fmod(degrees, 360) + 360, 360);
    if (std::abs(d - std::round(d / 90) * 90) < 1e-9) return rotate(int(std::lround(d)) % 360);
    s_->apply("cannot rotate", [&](const VImage &p) { return rotateAny(p, d, bg); });
    return *this;
}

Image &Image::flip() {
    s_->apply("cannot flip", [](const VImage &p) { return p.flip(VIPS_DIRECTION_VERTICAL); });
    return *this;
}

Image &Image::flop() {
    s_->apply("cannot flop", [](const VImage &p) { return p.flip(VIPS_DIRECTION_HORIZONTAL); });
    return *this;
}

Image &Image::crop(int left, int top, int width, int height) {
    s_->settle();
    int W = s_->img.width(), H = s_->frameHeight();
    left = std::clamp(left, 0, W - 1);
    top = std::clamp(top, 0, H - 1);
    width = std::clamp(width, 1, W - left);
    height = std::clamp(height, 1, H - top);
    s_->apply("cannot crop", [&](const VImage &p) { return p.extract_area(left, top, width, height); });
    return *this;
}

Image &Image::trim(double threshold, std::optional<Color> background) {
    checkRange(threshold, 0, 255, "trim threshold");
    s_->settle();
    // read twice (find the box, then cut): decode once into memory
    s_->img = guarded("cannot trim", [&] { return s_->img.copy_memory(); });
    int W = s_->img.width(), H = s_->frameHeight();
    // the box comes from the first frame, so every frame of an animation is cut the same way
    auto [l, t, w, h] = guarded("cannot trim", [&] {
        VImage first = toRgb(s_->img.extract_area(0, 0, W, H));
        int top = 0, width = 0, height = 0, left = 0;
        if (first.has_alpha() && !background) {
            left = first[3].find_trim(&top, &width, &height,
                                      VImage::option()->set("threshold", threshold)->set("background", std::vector<double>{0}));
        } else {
            VImage rgb = first.has_alpha() ? first.flatten(VImage::option()->set("background", std::vector<double>{255, 255, 255})) : first;
            std::vector<double> bg;
            if (background) bg = {double(background->r), double(background->g), double(background->b)};
            else bg = rgb.getpoint(0, 0);
            bg.resize(3);
            left = rgb.find_trim(&top, &width, &height, VImage::option()->set("threshold", threshold)->set("background", bg));
        }
        return std::array<int, 4>{left, top, width, height};
    });
    if (w <= 0 || h <= 0 || (w == W && h == H)) return *this;  // nothing but background, or nothing to cut
    s_->apply("cannot trim", [&](const VImage &p) { return p.extract_area(l, t, w, h); });
    return *this;
}

Image &Image::extend(int top, int right, int bottom, int left, Color color) {
    for (int v : {top, right, bottom, left}) checkRange(v, 0, 16383, "extend size");
    s_->settle();
    int W = s_->img.width() + left + right, H = s_->frameHeight() + top + bottom;
    if (W > VIPS_MAX_COORD || H > VIPS_MAX_COORD) throw Error("vipspp: extend: result too large");
    s_->apply("cannot extend", [&](const VImage &p) {
        VImage img = toRgb(p);
        if (color.a < 255) img = withAlpha(img);
        std::vector<double> bg = rgba(color);
        if (img.bands() == 3) bg.pop_back();
        return img.embed(left, top, W, H, VImage::option()->set("extend", VIPS_EXTEND_BACKGROUND)->set("background", bg));
    });
    return *this;
}

Image &Image::round(int radius) {
    if (radius == 0) return *this;
    if (radius < RoundMax) throw Error("vipspp: round: radius must be >= 0 or RoundMax");
    s_->apply("cannot round", [&](const VImage &p) { return applyMask(p, shapeMask(p.width(), p.height(), radius)); });
    s_->roundRadius = radius;
    return *this;
}

Image &Image::border(int width, Color color) {
    if (width < 0 || width > 1000) throw Error("vipspp: border: width must be 0..1000");
    if (width == 0) return *this;
    int r = s_->roundRadius;
    s_->apply("cannot add a border", [&](const VImage &p) {
        VImage img = withAlpha(toRgb(p));
        int W = img.width() + 2 * width, H = img.height() + 2 * width;
        VImage canvas = solid(W, H, color);
        if (r != 0) canvas = applyMask(canvas, shapeMask(W, H, r < 0 ? RoundMax : r + width));
        return srgb(canvas.composite2(img, VIPS_BLEND_MODE_OVER, VImage::option()->set("x", width)->set("y", width)));
    });
    if (r > 0) s_->roundRadius = r + width;
    return *this;
}

Image &Image::blur(double sigma) {
    if (!(sigma >= 0.3 && sigma <= 1000)) throw Error("vipspp: blur: sigma must be 0.3..1000");
    s_->apply("cannot blur", [&](const VImage &p) { return p.gaussblur(sigma); });
    return *this;
}

Image &Image::blurMasked(double sigma, const Mask &keepSharp, double feather) {
    checkRange(sigma, 0.3, 1000, "blurMasked sigma");
    checkRange(feather, 0, 1000, "blurMasked feather");
    s_->settle();
    VImage m = maskImage(keepSharp, s_->img.width(), s_->frameHeight());
    if (feather > 0) m = guarded("cannot blur", [&] { return m.gaussblur(feather).cast(VIPS_FORMAT_UCHAR); });
    s_->apply("cannot blur", [&](const VImage &p) {
        VImage sharp = toRgb(p).copy_memory();  // read twice: sharp and blurred
        return srgb(m.ifthenelse(sharp, sharp.gaussblur(sigma), VImage::option()->set("blend", true)));
    });
    return *this;
}

Image &Image::grayscale() {
    s_->apply("cannot make greyscale", [](const VImage &p) { return p.colourspace(VIPS_INTERPRETATION_B_W); });
    return *this;
}

Image &Image::sharpen(double sigma, double amount) {
    checkRange(sigma, 0.3, 10, "sharpen sigma");
    checkRange(amount, 0, 20, "sharpen amount");
    s_->apply("cannot sharpen", [&](const VImage &p) {
        return onColour(p, [&](const VImage &c) {
            return c.sharpen(VImage::option()->set("sigma", sigma)->set("m2", amount)->set("m1", 0.0))
                .colourspace(VIPS_INTERPRETATION_sRGB);
        });
    });
    return *this;
}

Image &Image::brightness(double amount) {
    checkRange(amount, -100, 100, "brightness");
    double f = 1 + amount / 100.0;
    s_->apply("cannot change brightness", [&](const VImage &p) { return onColour(p, [&](const VImage &c) { return c * f; }); });
    return *this;
}

Image &Image::contrast(double amount) {
    checkRange(amount, -100, 100, "contrast");
    double f = amount >= 0 ? 1 + amount / 25.0 : 1 + amount / 100.0;
    s_->apply("cannot change contrast", [&](const VImage &p) {
        return onColour(p, [&](const VImage &c) { return (c - 128.0) * f + 128.0; });
    });
    return *this;
}

namespace {
// work on lightness / chroma / hue
template <class F>
VImage inLch(const VImage &p, F &&f) {
    return onColour(p, [&](const VImage &c) {
        VImage lch = c.colourspace(VIPS_INTERPRETATION_LCH);
        return f(lch).colourspace(VIPS_INTERPRETATION_sRGB);
    });
}
}  // namespace

Image &Image::saturation(double amount) {
    checkRange(amount, -100, 100, "saturation");
    double f = 1 + amount / 100.0;
    s_->apply("cannot change saturation", [&](const VImage &p) {
        return inLch(p, [&](const VImage &lch) { return lch.linear({1, f, 1}, {0, 0, 0}); });
    });
    return *this;
}

Image &Image::hue(double degrees) {
    checkRange(degrees, 0, 360, "hue");
    s_->apply("cannot change hue", [&](const VImage &p) {
        return inLch(p, [&](const VImage &lch) {
            VImage h = (lch[2] + degrees);
            h = (h >= 360).ifthenelse(h - 360, h);
            return VImage::bandjoin(std::vector<VImage>{lch[0], lch[1], h}).copy(VImage::option()->set("interpretation", VIPS_INTERPRETATION_LCH));
        });
    });
    return *this;
}

Image &Image::gamma(double g) {
    checkRange(g, 0.1, 10, "gamma");
    s_->apply("cannot change gamma", [&](const VImage &p) {
        return onColour(p, [&](const VImage &c) { return (c / 255.0).pow(1.0 / g) * 255.0; });
    });
    return *this;
}

Image &Image::negate() {
    s_->apply("cannot negate", [](const VImage &p) { return onColour(p, [](const VImage &c) { return 255.0 - c; }); });
    return *this;
}

Image &Image::sepia() {
    s_->apply("cannot make sepia", [](const VImage &p) {
        return onColour(p, [](const VImage &c) {
            VImage m = VImage::new_matrixv(3, 3, 0.393, 0.769, 0.189, 0.349, 0.686, 0.168, 0.272, 0.534, 0.131);
            return c.recomb(m);
        });
    });
    return *this;
}

Image &Image::tint(Color color, double amount) {
    checkRange(amount, 0, 100, "tint amount");
    double a = amount / 100.0;
    s_->apply("cannot tint", [&](const VImage &p) {
        return onColour(p, [&](const VImage &c) {
            VImage grey = c.colourspace(VIPS_INTERPRETATION_B_W).cast(VIPS_FORMAT_FLOAT) / 255.0;
            VImage tinted = VImage::bandjoin(std::vector<VImage>{grey, grey, grey}) * std::vector<double>{double(color.r), double(color.g), double(color.b)};
            return c * (1 - a) + tinted * a;
        });
    });
    return *this;
}

Image &Image::autoContrast() {
    s_->apply("cannot stretch contrast", [](const VImage &p) {
        return onColour(p.copy_memory(), [](const VImage &c) {  // read twice: histogram, then stretch
            VImage grey = c.colourspace(VIPS_INTERPRETATION_B_W).cast(VIPS_FORMAT_UCHAR);
            int lo = grey.percent(1), hi = grey.percent(99);
            if (hi <= lo) return c;
            return (c - double(lo)) * (255.0 / (hi - lo));
        });
    });
    return *this;
}

Image &Image::vignette(double strength) {
    checkRange(strength, 0, 100, "vignette strength");
    double s = strength / 100.0;
    s_->apply("cannot add a vignette", [&](const VImage &p) {
        return onColour(p, [&](const VImage &c) {
            double cx = c.width() / 2.0, cy = c.height() / 2.0;
            VImage xy = VImage::xyz(c.width(), c.height()) + 0.5;
            VImage d = (((xy[0] - cx) / cx).pow(2) + ((xy[1] - cy) / cy).pow(2)) / 2.0;  // 0 centre .. 1 corners
            VImage f = 1.0 - d.pow(1.5) * s;
            return c * f;
        });
    });
    return *this;
}

namespace {
VImage pixelated(const VImage &p, int block) {
    VImage img = toRgb(p);
    int W = img.width(), H = img.height();
    int PW = (W + block - 1) / block * block, PH = (H + block - 1) / block * block;
    VImage padded = img.embed(0, 0, PW, PH, VImage::option()->set("extend", VIPS_EXTEND_COPY));
    return srgb(padded.shrink(block, block).zoom(block, block).extract_area(0, 0, W, H));
}
}  // namespace

Image &Image::pixelate(int blockSize) {
    checkRange(blockSize, 2, 512, "pixelate blockSize");
    s_->apply("cannot pixelate", [&](const VImage &p) { return pixelated(p, blockSize); });
    return *this;
}

Image &Image::pixelate(int blockSize, const Mask &where) {
    checkRange(blockSize, 2, 512, "pixelate blockSize");
    s_->settle();
    VImage m = maskImage(where, s_->img.width(), s_->frameHeight());
    s_->apply("cannot pixelate", [&](const VImage &p) {
        VImage img = toRgb(p).copy_memory();  // read twice
        return srgb(m.ifthenelse(pixelated(img, blockSize), img, VImage::option()->set("blend", true)));
    });
    return *this;
}

Image &Image::median(int size) {
    if (size < 3 || size > 15 || size % 2 == 0) throw Error("vipspp: median: size must be odd, 3..15");
    s_->apply("cannot filter", [&](const VImage &p) { return p.median(size); });
    return *this;
}

Image &Image::background(Color c) {
    s_->background = c;
    return *this;
}

// `top`'s pixels are read lazily from its source: keep that alive while `s` lives (the caller's
// logo Image may be gone long before toBuffer())
static void keepAlive(Image::State &s, const Image::State &top) {
    if (top.source) s.deps.push_back(top.source);
    if (top.file) s.deps.push_back(std::make_shared<const vips::VSource>(*top.file));
    s.deps.insert(s.deps.end(), top.deps.begin(), top.deps.end());
}

Image &Image::overlay(const Image &top, const OverlayOptions &o) {
    checkOverlay(o);
    keepAlive(*s_, *top.s_);
    VImage layer = top.s_->settled();
    if (top.s_->pages > 1) layer = layer.extract_area(0, 0, layer.width(), top.s_->frameHeight());
    // an animation composites the layer once per frame: a sequential (shrink-on-load / resized)
    // layer can't be read more than once, so decode it to memory first
    if (s_->pages > 1) layer = guarded("cannot overlay", [&] { return layer.copy_memory(); });
    s_->apply("cannot overlay", [&](const VImage &p) { return compose(p, layer, o); });
    return *this;
}

Image &Image::text(std::string_view t, const TextOptions &o) {
    checkRange(o.x, -VIPS_MAX_COORD, VIPS_MAX_COORD, "text x");
    checkRange(o.y, -VIPS_MAX_COORD, VIPS_MAX_COORD, "text y");
    s_->settle();
    int W = s_->img.width(), H = s_->frameHeight();
    int fit = o.widthPercent > 0 ? std::max(1, int(std::lround(W * o.widthPercent / 100.0))) : 0;
    VImage layer = guarded("cannot draw text", [&] { return textLayer(t, o, fit, H); });
    OverlayOptions ov;
    ov.gravity = o.gravity;
    ov.x = o.x;
    ov.y = o.y;
    s_->apply("cannot draw text", [&](const VImage &p) { return compose(p, layer, ov); });
    return *this;
}

namespace {
void checkWatermark(const WatermarkOptions &o) {
    checkRange(o.sizePercent, 1, 100, "watermark sizePercent");
    checkRange(o.marginPercent, 0, 50, "watermark marginPercent");
    checkRange(o.opacity, 0, 1, "watermark opacity");
    checkRange(o.angle, -360, 360, "watermark angle");
    checkRange(o.spacingPercent, 0, 500, "watermark spacingPercent");
}

// place an RGBA watermark layer (already sized) on one frame
VImage placeWatermark(const VImage &frame, VImage mark, const WatermarkOptions &o) {
    int W = frame.width();
    if (o.angle != 0 && std::fmod(o.angle, 360) != 0) mark = rotateAny(mark, o.angle, Color{0, 0, 0, 0});
    OverlayOptions ov;
    ov.gravity = o.gravity;
    ov.opacity = o.opacity;
    ov.blend = o.blend;
    int margin = int(std::lround(W * o.marginPercent / 100.0));
    ov.x = ov.y = margin;
    if (o.tile) {
        ov.tile = true;
        ov.tileSpacing = std::min(4096, int(std::lround(mark.width() * o.spacingPercent / 100.0)));
        ov.x = ov.y = 0;
    }
    return compose(frame, mark, ov);
}
}  // namespace

Image &Image::watermark(const Image &logo, const WatermarkOptions &o) {
    checkWatermark(o);
    keepAlive(*s_, *logo.s_);
    s_->settle();
    int W = s_->img.width();
    int mw = std::max(1, int(std::lround(W * o.sizePercent / 100.0)));
    VImage mark = guarded("cannot add a watermark", [&] {
        VImage l = logo.s_->settled();
        if (logo.s_->pages > 1) l = l.extract_area(0, 0, l.width(), logo.s_->frameHeight());
        l = withAlpha(toRgb(l));
        VImage m = srgb(l.resize(double(mw) / l.width(), VImage::option()->set("kernel", VIPS_KERNEL_LANCZOS3)));
        return s_->pages > 1 ? m.copy_memory() : m;  // used once per frame: read it once
    });
    s_->apply("cannot add a watermark", [&](const VImage &p) { return placeWatermark(p, mark, o); });
    return *this;
}

Image &Image::watermark(std::string_view text, const WatermarkOptions &o) {
    checkWatermark(o);
    s_->settle();
    int W = s_->img.width(), H = s_->frameHeight();
    int mw = std::max(1, int(std::lround(W * o.sizePercent / 100.0)));
    TextOptions t;
    t.font = o.font;
    t.color = o.color;
    t.shadow = o.shadow;
    t.shadowColor = o.shadowColor;
    t.shadowOffset = std::max(1, mw / 100);
    t.size = std::clamp(H / 10, 4, 1000);
    VImage mark = guarded("cannot add a watermark", [&] { return textLayer(text, t, mw, std::max(8, H / 2)); });
    s_->apply("cannot add a watermark", [&](const VImage &p) { return placeWatermark(p, mark, o); });
    return *this;
}

Image Image::create(int width, int height, Color color) {
    init();
    if (width < 1 || height < 1 || width > 16383 || height > 16383) throw Error("vipspp: create: size must be 1..16383");
    auto s = std::make_shared<State>();
    s->img = guarded("cannot create", [&] {
        VImage img = solid(width, height, color);
        return color.a == 255 ? img.extract_band(0, VImage::option()->set("n", 3)) : img;
    });
    s->pristine = false;
    s->out.format = Format::Png;
    return Image(s);
}

Image Image::initials(std::string_view letters, int size, Color bg, Color fg) {
    if (size < 16 || size > 4096) throw Error("vipspp: initials: size must be 16..4096");
    int n = utf8Length(letters);
    if (n < 0) throw Error("vipspp: initials: not valid UTF-8");
    if (n > 4) throw Error("vipspp: initials: at most 4 characters");
    Image out = create(size, size, bg);
    if (n == 0) return out;
    out.s_->img = guarded("cannot draw text", [&] {
        VImage canvas = withAlpha(out.s_->img);
        VImage mask = VImage::text(escapeMarkup(letters).c_str(), VImage::option()
                                                                     ->set("font", "sans bold 400")
                                                                     ->set("width", std::max(8, size * 56 / 100))
                                                                     ->set("height", std::max(8, size * 42 / 100)));
        if (mask.width() > size || mask.height() > size) return canvas;
        VImage layer = colourLayer(mask, fg);
        int x = (size - mask.width()) / 2, y = (size - mask.height()) / 2;
        VImage res = srgb(canvas.composite2(layer, VIPS_BLEND_MODE_OVER, VImage::option()->set("x", x)->set("y", y)));
        return bg.a == 255 ? res.extract_band(0, VImage::option()->set("n", 3)) : res;
    });
    return out;
}

Image &Image::jpeg(const JpegOptions &o) {
    checkRange(o.quality, 1, 100, "JPEG quality");
    s_->out = Output{};
    s_->out.format = Format::Jpeg;
    s_->out.quality = o.quality;
    s_->out.progressive = o.progressive;
    s_->formatChosen = true;
    return *this;
}

Image &Image::png(const PngOptions &o) {
    checkRange(o.compression, 0, 9, "PNG compression");
    s_->out = Output{};
    s_->out.format = Format::Png;
    s_->out.compression = o.compression;
    s_->formatChosen = true;
    return *this;
}

Image &Image::webp(const WebpOptions &o) {
    checkRange(o.quality, 1, 100, "WebP quality");
    checkRange(o.effort, 0, 6, "WebP effort");
    s_->out = Output{};
    s_->out.format = Format::Webp;
    s_->out.quality = o.quality;
    s_->out.lossless = o.lossless;
    s_->out.effort = o.effort;
    s_->out.smartSubsample = o.smartSubsample;
    s_->formatChosen = true;
    return *this;
}

Image &Image::avif(const AvifOptions &o) {
    checkRange(o.quality, 1, 100, "AVIF quality");
    checkRange(o.effort, 0, 9, "AVIF effort");
    if (!supports(Format::Avif)) throw Error("vipspp: this libvips cannot write AVIF (needs libheif with an AV1 encoder)");
    s_->out = Output{};
    s_->out.format = Format::Avif;
    s_->out.quality = o.quality;
    s_->out.lossless = o.lossless;
    s_->out.effort = o.effort;
    s_->formatChosen = true;
    return *this;
}

Image &Image::gif(const GifOptions &o) {
    checkRange(o.colours, 2, 256, "GIF colours");
    checkRange(o.dither, 0, 1, "GIF dither");
    checkRange(o.effort, 1, 10, "GIF effort");
    if (!supports(Format::Gif)) throw Error("vipspp: this libvips cannot write GIF (needs cgif)");
    s_->out = Output{};
    s_->out.format = Format::Gif;
    s_->out.colours = o.colours;
    s_->out.dither = o.dither;
    s_->out.effort = o.effort;
    s_->out.interlace = o.interlace;
    s_->formatChosen = true;
    return *this;
}

Image &Image::tiff(const TiffOptions &o) {
    checkRange(o.quality, 1, 100, "TIFF quality");
    if (!supports(Format::Tiff)) throw Error("vipspp: this libvips cannot write TIFF");
    s_->out = Output{};
    s_->out.format = Format::Tiff;
    s_->out.tiff = o.compression;
    s_->out.quality = o.quality;
    s_->formatChosen = true;
    return *this;
}

Image &Image::toFormat(Format f, int quality) {
    switch (f) {
        case Format::Jpeg: return jpeg({.quality = quality ? quality : 80});
        case Format::Png: return png();
        case Format::Webp: return webp({.quality = quality ? quality : 80});
        case Format::Avif: return avif({.quality = quality ? quality : 50});
        case Format::Gif: return gif();
        case Format::Tiff: return tiff({.quality = quality ? quality : 75});
    }
    return *this;
}

Image &Image::threads(int n) {
    checkRange(n, 0, 64, "threads");
    s_->out.threads = n;
    return *this;
}

Image &Image::keepMetadata(bool keep) {
    s_->keepAll = keep;
    s_->keep = MetadataKeep{};
    return *this;
}

Image &Image::keepMetadata(const MetadataKeep &keep) {
    s_->keepAll = false;
    s_->keep = keep;
    return *this;
}

Format Image::outputFormat() const { return s_->out.format; }

int Image::width() const {
    if (s_->pristine && s_->autoOrient && swapsAxes(orientationOf(s_->img))) return s_->frameHeight();
    return s_->img.width();
}

int Image::height() const {
    if (s_->pristine && s_->autoOrient && swapsAxes(orientationOf(s_->img))) return s_->img.width();
    return s_->frameHeight();
}

int Image::pages() const {
    Format f = s_->out.format;
    return f == Format::Webp || f == Format::Gif ? s_->pages : 1;
}

namespace {
struct DeadlineWatch {
    Clock::time_point at;
    bool fired = false;
};

void onEval(VipsImage *image, VipsProgress *, DeadlineWatch *w) {
    if (Clock::now() > w->at) {
        w->fired = true;
        vips_image_set_kill(image, TRUE);
    }
}
}  // namespace

std::string Image::toBuffer() const {
    if (s_->deadline) return toBuffer(Deadline{*s_->deadline});
    return toBuffer(Deadline{Clock::time_point::max()});
}

std::string Image::toBuffer(Deadline deadline) const {
    Clock::time_point at = deadline.at;
    if (s_->deadline) at = std::min(at, *s_->deadline);
    if (Clock::now() > at) throw Error("vipspp: timed out");
    const Output &o = s_->out;
    bool animated = (o.format == Format::Webp || o.format == Format::Gif) && s_->pages > 1;
    MetadataKeep keep = s_->keepAll ? MetadataKeep{true, true, true, true} : s_->keep;
    DeadlineWatch watch{at};
    gulong handler = 0;
    VImage img;

    auto encode = [&] {
        img = s_->settled();
        if (!animated && s_->pages > 1) {
            img = img.extract_area(0, 0, img.width(), s_->frameHeight()).copy();
            img.remove(VIPS_META_PAGE_HEIGHT);
            img.set(VIPS_META_N_PAGES, 1);
        }
        if (!keep.icc && img.get_typeof(VIPS_META_ICC_NAME)) {
            // the profile goes, so bake it in first: convert to sRGB
            try {
                img = img.icc_transform("srgb", VImage::option()->set("embedded", true));
            } catch (const vips::VError &) {
                vips_error_clear();  // no lcms / broken profile: keep the pixels as they are
            }
        }
        VipsInterpretation in = img.interpretation();
        if (in == VIPS_INTERPRETATION_CMYK && o.format != Format::Tiff) img = img.colourspace(VIPS_INTERPRETATION_sRGB);
        bool deep = in == VIPS_INTERPRETATION_RGB16 || in == VIPS_INTERPRETATION_GREY16;
        if (deep && o.format != Format::Png && o.format != Format::Tiff)
            img = img.colourspace(in == VIPS_INTERPRETATION_GREY16 ? VIPS_INTERPRETATION_B_W : VIPS_INTERPRETATION_sRGB);
        if (o.format == Format::Gif) img = withAlpha(toRgb(img));

        if (!s_->keepAll) img = withoutPrivateFields(img, keep);
        // after autorot the pixels are upright: an EXIF that survives must say so
        if (s_->autoOrient && (keep.exif || keep.copyright) && img.get_typeof(VIPS_META_ORIENTATION)) {
            img = img.copy();
            img.set(VIPS_META_ORIENTATION, 1);
        }
        if (o.threads > 0) {  // the threadpool that writes this image reads it (VIPS_META_CONCURRENCY)
            img = img.copy();
            img.set("concurrency", o.threads);  // VIPS_META_CONCURRENCY; older libvips ignore it
        }
        auto opts = VImage::option();
        if (!s_->keepAll) {
#if VIPSPP_VIPS_AT_LEAST(8, 15)
            int k = VIPS_FOREIGN_KEEP_NONE;
            if (keep.exif || keep.copyright) k |= VIPS_FOREIGN_KEEP_EXIF;
            if (keep.xmp) k |= VIPS_FOREIGN_KEEP_XMP;
            if (keep.icc) k |= VIPS_FOREIGN_KEEP_ICC;
            opts->set("keep", k);
#else
            if (!keep.exif && !keep.copyright && !keep.xmp && !keep.icc) opts->set("strip", true);
#endif
        }
        if (o.format == Format::Jpeg && img.has_alpha()) {  // JPEG has no transparency: put it on the background
            const Color &c = s_->background;
            std::vector<double> bg{double(c.r), double(c.g), double(c.b)};
            if (img.bands() == 2) bg = {0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b};  // grey + alpha
            img = img.flatten(VImage::option()->set("background", bg));
        }
        // a private header we can watch (and kill) without touching images shared with other copies
        img = img.copy();
        if (at != Clock::time_point::max()) {
            vips_image_set_progress(img.get_image(), TRUE);
            handler = g_signal_connect(img.get_image(), "eval", G_CALLBACK(onEval), &watch);
        }
        VipsBlob *blob = nullptr;
        switch (o.format) {
            case Format::Jpeg:
                opts->set("Q", o.quality ? o.quality : 80)->set("interlace", o.progressive)->set("optimize_coding", true);
                blob = img.jpegsave_buffer(opts);
                break;
            case Format::Png:
                opts->set("compression", o.compression);
                blob = img.pngsave_buffer(opts);
                break;
            case Format::Webp:
                opts->set("Q", o.quality ? o.quality : 80)->set("lossless", o.lossless)->set("effort", o.effort >= 0 ? o.effort : 4);
                if (o.smartSubsample && !o.lossless) opts->set("smart_subsample", true);
                blob = img.webpsave_buffer(opts);
                break;
            case Format::Avif:
                opts->set("Q", o.quality ? o.quality : 50)
                    ->set("lossless", o.lossless)
                    ->set("effort", o.effort >= 0 ? o.effort : 4)
                    ->set("compression", static_cast<int>(VIPS_FOREIGN_HEIF_COMPRESSION_AV1));
                blob = img.heifsave_buffer(opts);
                break;
            case Format::Gif: {
                int bits = 1;
                while ((1 << bits) < o.colours && bits < 8) bits++;
                opts->set("bitdepth", bits)->set("dither", o.dither)->set("effort", o.effort >= 1 ? o.effort : 7)->set("interlace", o.interlace);
                blob = img.gifsave_buffer(opts);
                break;
            }
            case Format::Tiff: {
                VipsForeignTiffCompression c = o.tiff == TiffCompression::None      ? VIPS_FOREIGN_TIFF_COMPRESSION_NONE
                                               : o.tiff == TiffCompression::Deflate ? VIPS_FOREIGN_TIFF_COMPRESSION_DEFLATE
                                               : o.tiff == TiffCompression::Jpeg    ? VIPS_FOREIGN_TIFF_COMPRESSION_JPEG
                                                                                    : VIPS_FOREIGN_TIFF_COMPRESSION_LZW;
                opts->set("compression", static_cast<int>(c));
                if (o.tiff == TiffCompression::Jpeg) {
                    img = img.has_alpha() ? img.flatten() : img;
                    opts->set("Q", o.quality ? o.quality : 75);
                }
                blob = img.tiffsave_buffer(opts);
                break;
            }
        }
        return takeBlob(blob);
    };

    try {
        std::string out = encode();
        if (handler) g_signal_handler_disconnect(img.get_image(), handler);
        return out;
    } catch (const vips::VError &e) {
        if (handler) g_signal_handler_disconnect(img.get_image(), handler);
        vips_error_clear();
        if (watch.fired || Clock::now() > at) throw Error("vipspp: timed out");
        std::string msg = e.what();
        while (!msg.empty() && (msg.back() == '\n' || msg.back() == ' ')) msg.pop_back();
        throw Error("vipspp: cannot encode: " + msg);
    } catch (...) {
        if (handler) g_signal_handler_disconnect(img.get_image(), handler);
        throw;
    }
}

void Image::toFile(const std::string &path) const {
    if (path.empty() || path.find('\0') != std::string::npos) throw Error("vipspp: toFile: bad path");
    Image copy = *this;
    if (!s_->formatChosen) {
        auto dot = path.rfind('.');
        if (dot != std::string::npos) {
            std::string ext = path.substr(dot + 1);
            for (auto &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (auto f = formatFromString(ext)) copy.toFormat(*f);
        }
    }
    std::string bytes = copy.toBuffer();
    std::FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) throw Error("vipspp: toFile: cannot open " + path);
    bool ok = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    ok = (std::fclose(f) == 0) && ok;
    if (!ok) throw Error("vipspp: toFile: cannot write " + path);
}

// ---------------------------------------------------------------- global

void configure(const Config &c) {
    init();
    if (c.concurrency < -1) throw Error("vipspp: configure: concurrency must be -1 (one per core), 0 (default) or more");
    if (c.concurrency > 0) vips_concurrency_set(c.concurrency);
    if (c.concurrency == -1) vips_concurrency_set(static_cast<int>(std::max(1u, std::thread::hardware_concurrency())));
    vips_cache_set_max(c.cacheMaxOps);
#if VIPSPP_VIPS_AT_LEAST(8, 13)
    // only the PDF loader (and its file / buffer / source variants): every other untrusted one stays blocked
    vips_operation_block_set("VipsForeignLoadPdf", c.allowPdf ? FALSE : TRUE);
#else
    if (c.allowPdf) throw Error("vipspp: allowPdf needs libvips 8.13 or newer");
#endif
}

std::string libvipsVersion() {
    init();
    return vips_version_string();
}

int concurrency() {
    init();
    return vips_concurrency_get();
}

bool libvipsThreadpoolFixed() {
#if defined(VIPSPP_LIBVIPS_THREADPOOL_FIX) && VIPSPP_LIBVIPS_THREADPOOL_FIX
    return true;
#else
    return false;
#endif
}

}  // namespace vipspp
