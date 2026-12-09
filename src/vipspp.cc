#include "vipspp/vipspp.hpp"

#include <vips/vips8>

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

}  // namespace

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

Image &Image::resize(int width, int height, const ResizeOptions &o) {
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
                    img = img.flatten(VImage::option()->set("background", std::vector<double>{255, 255, 255}));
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
