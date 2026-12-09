#include "vipspp/vipspp.hpp"

#include <vips/vips8>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <vector>

#define VIPSPP_VIPS_AT_LEAST(maj, min) \
    (VIPS_MAJOR_VERSION > (maj) || (VIPS_MAJOR_VERSION == (maj) && VIPS_MINOR_VERSION >= (min)))

namespace vipspp {

using vips::VImage;

namespace {

std::once_flag gInitOnce;

void init() {
    std::call_once(gInitOnce, [] {
        if (vips_init("vipspp") != 0) throw Error("vipspp: libvips failed to initialise: " + std::string(vips_error_buffer()));
#if VIPSPP_VIPS_AT_LEAST(8, 13)
        vips_block_untrusted_set(TRUE);  // no ImageMagick / MATLAB / ... loaders for data from the internet
#endif
        vips_cache_set_max(0);  // servers: predictable memory, every request does its own work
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
    if (f == "jpeg" || f == "png" || f == "webp" || f == "gif" || f == "heif" || f == "tiff" || f == "svg") return f;
    return f.empty() ? "unknown" : f;
}

int orientationOf(const VImage &img) {
    if (img.get_typeof(VIPS_META_ORIENTATION) == 0) return 1;
    int o = img.get_int(VIPS_META_ORIENTATION);
    return o >= 1 && o <= 8 ? o : 1;
}

bool swapsAxes(int orientation) { return orientation >= 5 && orientation <= 8; }

VImage loadHeader(const BlobPtr &blob) {
    init();
    size_t len = 0;
    const void *data = vips_blob_get(blob.get(), &len);
    if (len == 0) throw Error("vipspp: empty input");
    if (!vips_foreign_find_load_buffer(data, len)) {
        vips_error_clear();
        throw Error("vipspp: unsupported or corrupt image data");
    }
    return guarded("cannot read image", [&] { return VImage::new_from_buffer(data, len, ""); });
}

Info infoOf(const VImage &img) {
    Info i;
    i.format = img.get_typeof("vips-loader") ? loaderToFormat(img.get_string("vips-loader")) : "unknown";
    i.orientation = orientationOf(img);
    i.width = swapsAxes(i.orientation) ? img.height() : img.width();
    i.height = swapsAxes(i.orientation) ? img.width() : img.height();
    i.hasAlpha = img.has_alpha();
    i.pages = img.get_typeof(VIPS_META_N_PAGES) ? img.get_int(VIPS_META_N_PAGES) : 1;
    return i;
}

void checkQuality(int q, int lo, int hi, const char *name) {
    if (q < lo || q > hi)
        throw Error("vipspp: " + std::string(name) + " must be " + std::to_string(lo) + ".." + std::to_string(hi));
}

// keep=NONE is not enough everywhere: libvips 8.15's PNG writer still copies text comments
// ("png-comment-N-Comment") into the output. Drop every private field ourselves before saving.
VImage withoutPrivateFields(VImage img) {
    static const char *const prefixes[] = {"png-comment", "exif", "xmp", "iptc", "gif-comment", "jpeg-thumbnail",
                                           "photoshop", "heif-comment"};
    gchar **fields = vips_image_get_fields(img.get_image());
    std::vector<std::string> drop;
    for (gchar **f = fields; f && *f; f++) {
        std::string name(*f);
        for (const char *p : prefixes)
            if (name.rfind(p, 0) == 0) drop.push_back(name);
    }
    g_strfreev(fields);
    if (drop.empty()) return img;
    img = img.copy();  // a new header: the source image (maybe cached / shared) keeps its fields
    for (const auto &name : drop) img.remove(name.c_str());
    return img;
}

// 8-bit sRGB with 3 bands, or 4 with alpha: what the drawing operations below expect
VImage toRgb(VImage img) {
    if (img.interpretation() != VIPS_INTERPRETATION_sRGB || img.format() != VIPS_FORMAT_UCHAR)
        img = img.colourspace(VIPS_INTERPRETATION_sRGB);
    if (img.format() != VIPS_FORMAT_UCHAR) img = img.cast(VIPS_FORMAT_UCHAR);
    if (img.bands() == 2) img = img.colourspace(VIPS_INTERPRETATION_sRGB);  // grey + alpha
    return img;
}

VImage withAlpha(const VImage &img) { return img.has_alpha() ? img : img.bandjoin_const({255}); }

std::vector<double> rgba(Color c) { return {double(c.r), double(c.g), double(c.b), double(c.a)}; }

// constant image, 4 bands sRGB
VImage solid(int w, int h, Color c) {
    return VImage::black(w, h).new_from_image(rgba(c)).copy(VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB)).cast(VIPS_FORMAT_UCHAR);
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

}  // namespace

// ---------------------------------------------------------------- colours

std::optional<Color> parseColor(std::string_view t) {
    if (t.rfind("rgb:", 0) == 0) t.remove_prefix(4);
    if (!t.empty() && t[0] == '#') t.remove_prefix(1);
    static const std::pair<const char *, Color> names[] = {
        {"white", {255, 255, 255, 255}}, {"black", {0, 0, 0, 255}},     {"transparent", {0, 0, 0, 0}},
        {"red", {255, 0, 0, 255}},       {"green", {0, 128, 0, 255}},   {"blue", {0, 0, 255, 255}},
        {"yellow", {255, 255, 0, 255}},  {"orange", {255, 165, 0, 255}}, {"purple", {128, 0, 128, 255}},
        {"pink", {255, 192, 203, 255}},  {"gray", {128, 128, 128, 255}}, {"grey", {128, 128, 128, 255}}};
    for (const auto &[n, c] : names)
        if (t == n) return c;
    auto hex = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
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
    }
    return "jpeg";
}

std::optional<Format> formatFromString(std::string_view n) {
    if (n == "jpeg" || n == "jpg") return Format::Jpeg;
    if (n == "png") return Format::Png;
    if (n == "webp") return Format::Webp;
    if (n == "avif") return Format::Avif;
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

Info metadata(std::string_view bytes) { return infoOf(loadHeader(copyToBlob(bytes))); }

GrayPixels analysisPixels(std::string_view bytes, int maxSide, const LoadOptions &o) {
    if (maxSide < 8 || maxSide > 4096) throw Error("vipspp: analysisPixels: maxSide must be 8..4096");
    auto blob = copyToBlob(bytes);
    VImage header = loadHeader(blob);
    Info info = infoOf(header);
    std::uint64_t pixels = std::uint64_t(header.width()) * std::uint64_t(header.height());
    if (o.maxPixels && pixels > o.maxPixels) throw Error("vipspp: image is larger than the pixel limit");
    return guarded("cannot analyse", [&] {
        VImage small = VImage::thumbnail_buffer(blob.get(), maxSide,
                                                VImage::option()->set("height", maxSide)->set("no_rotate", !o.autoOrient));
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

// ---------------------------------------------------------------- Image

struct Output {
    Format format = Format::Jpeg;
    int quality = 0;  // 0 = default of the format
    bool progressive = false;
    bool lossless = false;
    int effort = -1;  // -1 = default
    int compression = 6;
};

struct Image::State {
    BlobPtr source;      // declared first: destroyed after the images that read from it
    VImage img;          // the pipeline so far (libvips is lazy: nothing decoded until toBuffer)
    bool pristine = true;  // nothing done yet: resize() can use shrink-on-load straight from `source`
    bool autoOrient = true;
    bool keepMetadata = false;
    Output out;
    Color background{255, 255, 255, 255};  // where transparency can't be kept (JPEG)
    int roundRadius = 0;                   // last round(): border() follows it (0 = square)

    // apply the EXIF orientation once, before any operation that isn't a resize
    void settle() {
        if (!pristine) return;
        pristine = false;
        if (autoOrient) img = guarded("cannot rotate", [&] { return img.autorot(); });
    }
};

Image Image::load(std::string_view bytes, const LoadOptions &o) {
    auto s = std::make_shared<State>();
    s->source = copyToBlob(bytes);
    s->img = loadHeader(s->source);
    std::uint64_t pixels = static_cast<std::uint64_t>(s->img.width()) * static_cast<std::uint64_t>(s->img.height());
    if (o.maxPixels && pixels > o.maxPixels)
        throw Error("vipspp: image is " + std::to_string(s->img.width()) + "x" + std::to_string(s->img.height()) +
                    " pixels, more than the limit of " + std::to_string(o.maxPixels));
    s->autoOrient = o.autoOrient;
    // default output: same as the input where we can write it
    std::string f = infoOf(s->img).format;
    s->out.format = f == "png" || f == "gif"  ? Format::Png
                    : f == "webp"             ? Format::Webp
                    : f == "heif"             ? (supports(Format::Avif) ? Format::Avif : Format::Jpeg)
                                              : Format::Jpeg;
    return Image(s);
}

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
        default: return std::nullopt;
    }
}
}  // namespace

Image &Image::resize(int width, int height, const ResizeOptions &o) {
    if (width < 0 || height < 0) throw Error("vipspp: resize: width and height must not be negative");
    if (width == 0 && height == 0) throw Error("vipspp: resize: give a width, a height or both");
    if (width > VIPS_MAX_COORD || height > VIPS_MAX_COORD) throw Error("vipspp: resize: size too large");
    bool both = width > 0 && height > 0;

    if (both && o.fit == Fit::Contain) {
        resizeBox(width, height, ResizeOptions{.fit = Fit::Inside, .withoutEnlargement = o.withoutEnlargement});
        s_->img = guarded("cannot pad", [&] {
            VImage img = toRgb(s_->img);
            if (o.background.a < 255) img = withAlpha(img);
            std::vector<double> bg = rgba(o.background);
            if (img.bands() == 3) bg.pop_back();
            int x = (width - img.width()) / 2, y = (height - img.height()) / 2;
            if (img.width() > width || img.height() > height) return img;  // can't happen, but never crash
            return img.embed(x, y, width, height,
                             VImage::option()->set("extend", static_cast<int>(VIPS_EXTEND_BACKGROUND))->set("background", bg));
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
            H = s_->autoOrient ? i.height : s_->img.height();
        } else {
            W = s_->img.width();
            H = s_->img.height();
        }
        double scale = std::max(double(width) / W, double(height) / H);
        if (o.withoutEnlargement) scale = std::min(scale, 1.0);
        int tw = std::max(1, int(std::ceil(W * scale - 1e-6))), th = std::max(1, int(std::ceil(H * scale - 1e-6)));
        if (tw != W || th != H) resizeBox(tw, th, ResizeOptions{.fit = Fit::Fill});
        else s_->settle();
        tw = s_->img.width();
        th = s_->img.height();
        int cw = std::min(width, tw), ch = std::min(height, th);
        double fx = std::clamp(focus->x, 0.0, 1.0), fy = std::clamp(focus->y, 0.0, 1.0);
        int left = std::clamp(int(std::lround(fx * tw - cw / 2.0)), 0, tw - cw);
        int top = std::clamp(int(std::lround(fy * th - ch / 2.0)), 0, th - ch);
        s_->img = guarded("cannot crop", [&] { return s_->img.extract_area(left, top, cw, ch); });
        return *this;
    }
    return resizeBox(width, height, o);
}

Image &Image::resizeBox(int width, int height, const ResizeOptions &o) {
    if (width < 0 || height < 0) throw Error("vipspp: resize: width and height must not be negative");
    if (width == 0 && height == 0) throw Error("vipspp: resize: give a width, a height or both");
    if (width > VIPS_MAX_COORD || height > VIPS_MAX_COORD) throw Error("vipspp: resize: size too large");

    bool both = width > 0 && height > 0;
    auto opts = VImage::option();
    opts->set("height", height > 0 ? height : VIPS_MAX_COORD);
    VipsSize size = o.withoutEnlargement ? VIPS_SIZE_DOWN : VIPS_SIZE_BOTH;
    if (both && o.fit == Fit::Fill) size = VIPS_SIZE_FORCE;
    opts->set("size", static_cast<int>(size));
    if (both && o.fit == Fit::Cover) {
        VipsInteresting crop = o.position == Position::Attention ? VIPS_INTERESTING_ATTENTION
                               : o.position == Position::Entropy ? VIPS_INTERESTING_ENTROPY
                                                                 : VIPS_INTERESTING_CENTRE;
        opts->set("crop", static_cast<int>(crop));
    }
    int w = width > 0 ? width : VIPS_MAX_COORD;

    if (s_->pristine) {
        // shrink-on-load: JPEG / WebP decode straight at a smaller size, much faster for big photos
        opts->set("no_rotate", !s_->autoOrient);
        s_->pristine = false;
        s_->img = guarded("cannot resize", [&] { return VImage::thumbnail_buffer(s_->source.get(), w, opts); });
    } else {
        s_->img = guarded("cannot resize", [&] { return s_->img.thumbnail_image(w, opts); });
    }
    return *this;
}

Image &Image::rotate(int degrees) {
    int d = ((degrees % 360) + 360) % 360;
    if (d % 90 != 0) throw Error("vipspp: rotate: only multiples of 90 degrees");
    s_->settle();
    if (d == 0) return *this;
    VipsAngle a = d == 90 ? VIPS_ANGLE_D90 : d == 180 ? VIPS_ANGLE_D180 : VIPS_ANGLE_D270;
    s_->img = guarded("cannot rotate", [&] { return s_->img.rot(a); });
    return *this;
}

Image &Image::flip() {
    s_->settle();
    s_->img = guarded("cannot flip", [&] { return s_->img.flip(VIPS_DIRECTION_VERTICAL); });
    return *this;
}

Image &Image::flop() {
    s_->settle();
    s_->img = guarded("cannot flop", [&] { return s_->img.flip(VIPS_DIRECTION_HORIZONTAL); });
    return *this;
}

Image &Image::crop(int left, int top, int width, int height) {
    s_->settle();
    int W = s_->img.width(), H = s_->img.height();
    left = std::clamp(left, 0, W - 1);
    top = std::clamp(top, 0, H - 1);
    width = std::clamp(width, 1, W - left);
    height = std::clamp(height, 1, H - top);
    s_->img = guarded("cannot crop", [&] { return s_->img.extract_area(left, top, width, height); });
    return *this;
}

Image &Image::round(int radius) {
    if (radius == 0) return *this;
    if (radius < RoundMax) throw Error("vipspp: round: radius must be >= 0 or RoundMax");
    s_->settle();
    s_->img = guarded("cannot round", [&] { return applyMask(s_->img, shapeMask(s_->img.width(), s_->img.height(), radius)); });
    s_->roundRadius = radius;
    return *this;
}

Image &Image::border(int width, Color color) {
    if (width < 0 || width > 1000) throw Error("vipspp: border: width must be 0..1000");
    if (width == 0) return *this;
    s_->settle();
    int r = s_->roundRadius;
    s_->img = guarded("cannot add a border", [&] {
        VImage img = withAlpha(toRgb(s_->img));
        int W = img.width() + 2 * width, H = img.height() + 2 * width;
        VImage canvas = solid(W, H, color);
        if (r != 0) canvas = applyMask(canvas, shapeMask(W, H, r < 0 ? RoundMax : r + width));
        return canvas.composite2(img, VIPS_BLEND_MODE_OVER, VImage::option()->set("x", width)->set("y", width))
            .cast(VIPS_FORMAT_UCHAR)
            .copy(VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB));
    });
    if (r > 0) s_->roundRadius = r + width;
    return *this;
}

Image &Image::blur(double sigma) {
    if (!(sigma >= 0.3 && sigma <= 1000)) throw Error("vipspp: blur: sigma must be 0.3..1000");
    s_->settle();
    s_->img = guarded("cannot blur", [&] { return s_->img.gaussblur(sigma); });
    return *this;
}

Image &Image::grayscale() {
    s_->settle();
    s_->img = guarded("cannot make greyscale", [&] { return s_->img.colourspace(VIPS_INTERPRETATION_B_W); });
    return *this;
}

Image &Image::background(Color c) {
    s_->background = c;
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
    Image out = create(size, size, bg);
    if (letters.empty()) return out;
    if (letters.size() > 64) throw Error("vipspp: initials: text too long");
    out.s_->img = guarded("cannot draw text", [&] {
        VImage canvas = withAlpha(out.s_->img);
        VImage mask = VImage::text(escapeMarkup(letters).c_str(), VImage::option()
                                                                     ->set("font", "sans bold 400")
                                                                     ->set("width", std::max(8, size * 56 / 100))
                                                                     ->set("height", std::max(8, size * 42 / 100)));
        if (mask.width() > size || mask.height() > size) return canvas;
        VImage layer = solid(mask.width(), mask.height(), Color{fg.r, fg.g, fg.b, 255}).extract_band(0, VImage::option()->set("n", 3));
        VImage alpha = (mask * (fg.a / 255.0)).cast(VIPS_FORMAT_UCHAR);
        layer = layer.bandjoin(alpha).copy(VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB));
        int x = (size - mask.width()) / 2, y = (size - mask.height()) / 2;
        VImage res = canvas.composite2(layer, VIPS_BLEND_MODE_OVER, VImage::option()->set("x", x)->set("y", y))
                         .cast(VIPS_FORMAT_UCHAR)
                         .copy(VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB));
        return bg.a == 255 ? res.extract_band(0, VImage::option()->set("n", 3)) : res;
    });
    return out;
}

Image &Image::jpeg(const JpegOptions &o) {
    checkQuality(o.quality, 1, 100, "JPEG quality");
    s_->out = Output{};
    s_->out.format = Format::Jpeg;
    s_->out.quality = o.quality;
    s_->out.progressive = o.progressive;
    return *this;
}

Image &Image::png(const PngOptions &o) {
    checkQuality(o.compression, 0, 9, "PNG compression");
    s_->out = Output{};
    s_->out.format = Format::Png;
    s_->out.compression = o.compression;
    return *this;
}

Image &Image::webp(const WebpOptions &o) {
    checkQuality(o.quality, 1, 100, "WebP quality");
    checkQuality(o.effort, 0, 6, "WebP effort");
    s_->out = Output{};
    s_->out.format = Format::Webp;
    s_->out.quality = o.quality;
    s_->out.lossless = o.lossless;
    s_->out.effort = o.effort;
    return *this;
}

Image &Image::avif(const AvifOptions &o) {
    checkQuality(o.quality, 1, 100, "AVIF quality");
    checkQuality(o.effort, 0, 9, "AVIF effort");
    if (!supports(Format::Avif)) throw Error("vipspp: this libvips cannot write AVIF (needs libheif with an AV1 encoder)");
    s_->out = Output{};
    s_->out.format = Format::Avif;
    s_->out.quality = o.quality;
    s_->out.lossless = o.lossless;
    s_->out.effort = o.effort;
    return *this;
}

Image &Image::toFormat(Format f, int quality) {
    switch (f) {
        case Format::Jpeg: return jpeg({.quality = quality ? quality : 80});
        case Format::Png: return png();
        case Format::Webp: return webp({.quality = quality ? quality : 80});
        case Format::Avif: return avif({.quality = quality ? quality : 50});
    }
    return *this;
}

Image &Image::keepMetadata(bool keep) {
    s_->keepMetadata = keep;
    return *this;
}

Format Image::outputFormat() const { return s_->out.format; }

int Image::width() const {
    s_->settle();
    return s_->img.width();
}

int Image::height() const {
    s_->settle();
    return s_->img.height();
}

std::string Image::toBuffer() const {
    s_->settle();
    const Output &o = s_->out;
    VImage img = s_->img;

    return guarded("cannot encode", [&] {
        if (!s_->keepMetadata) {
            // metadata goes, so bake the colour profile in first: convert to sRGB
            if (img.get_typeof(VIPS_META_ICC_NAME)) {
                try {
                    img = img.icc_transform("srgb", VImage::option()->set("embedded", true));
                } catch (const vips::VError &) {
                    vips_error_clear();  // no lcms / broken profile: keep the pixels as they are
                }
            }
        }
        VipsInterpretation in = img.interpretation();
        if (in == VIPS_INTERPRETATION_CMYK) img = img.colourspace(VIPS_INTERPRETATION_sRGB);
        if (o.format != Format::Png && (in == VIPS_INTERPRETATION_RGB16 || in == VIPS_INTERPRETATION_GREY16))
            img = img.colourspace(in == VIPS_INTERPRETATION_GREY16 ? VIPS_INTERPRETATION_B_W : VIPS_INTERPRETATION_sRGB);

        if (!s_->keepMetadata) img = withoutPrivateFields(img);
        auto opts = VImage::option();
        if (!s_->keepMetadata) {
#if VIPSPP_VIPS_AT_LEAST(8, 15)
            opts->set("keep", static_cast<int>(VIPS_FOREIGN_KEEP_NONE));
#else
            opts->set("strip", true);
#endif
        }
        VipsBlob *blob = nullptr;
        switch (o.format) {
            case Format::Jpeg:
                if (img.has_alpha())  // JPEG has no transparency: put it on white
                {
                    const Color &c = s_->background;
                    std::vector<double> bg{double(c.r), double(c.g), double(c.b)};
                    if (img.bands() == 2) bg = {0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b};  // grey + alpha
                    img = img.flatten(VImage::option()->set("background", bg));
                }
                opts->set("Q", o.quality ? o.quality : 80)->set("interlace", o.progressive)->set("optimize_coding", true);
                blob = img.jpegsave_buffer(opts);
                break;
            case Format::Png:
                opts->set("compression", o.compression);
                blob = img.pngsave_buffer(opts);
                break;
            case Format::Webp:
                opts->set("Q", o.quality ? o.quality : 80)->set("lossless", o.lossless)->set("effort", o.effort >= 0 ? o.effort : 4);
                blob = img.webpsave_buffer(opts);
                break;
            case Format::Avif:
                opts->set("Q", o.quality ? o.quality : 50)
                    ->set("lossless", o.lossless)
                    ->set("effort", o.effort >= 0 ? o.effort : 4)
                    ->set("compression", static_cast<int>(VIPS_FOREIGN_HEIF_COMPRESSION_AV1));
                blob = img.heifsave_buffer(opts);
                break;
        }
        return takeBlob(blob);
    });
}

// ---------------------------------------------------------------- global

void configure(const Config &c) {
    init();
    if (c.concurrency > 0) vips_concurrency_set(c.concurrency);
    vips_cache_set_max(c.cacheMaxOps);
}

std::string libvipsVersion() {
    init();
    return vips_version_string();
}

}  // namespace vipspp
