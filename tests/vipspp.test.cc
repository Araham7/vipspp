// vipspp tests. Fixtures in tests/fixtures are made by tests/fixtures/make_fixtures.py (Pillow).
#include <vipspp/vipspp.hpp>

#include <cstdio>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>

static int gFailed = 0, gPassed = 0;

static void check(bool cond, const std::string &name) {
    if (cond) {
        gPassed++;
    } else {
        gFailed++;
        std::fprintf(stderr, "FAIL: %s\n", name.c_str());
    }
}

static bool throws(const std::function<void()> &fn) {
    try {
        fn();
    } catch (const vipspp::Error &) {
        return true;
    }
    return false;
}

static std::string fixture(const std::string &name) {
    std::ifstream in(std::string(VIPSPP_FIXTURES) + "/" + name, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static bool startsWith(const std::string &s, std::string_view prefix) { return s.compare(0, prefix.size(), prefix) == 0; }
static bool isJpeg(const std::string &b) { return startsWith(b, "\xFF\xD8\xFF"); }
static bool isPng(const std::string &b) { return startsWith(b, "\x89PNG\r\n\x1a\n"); }
static bool isWebp(const std::string &b) { return b.size() > 12 && startsWith(b, "RIFF") && b.compare(8, 4, "WEBP") == 0; }
static bool isAvif(const std::string &b) { return b.size() > 12 && b.compare(4, 8, "ftypavif") == 0; }

// size of an encoded result, read back through vipspp
static std::pair<int, int> dims(const std::string &bytes) {
    auto i = vipspp::metadata(bytes);
    return {i.width, i.height};
}
static std::string str(std::pair<int, int> d) { return std::to_string(d.first) + "x" + std::to_string(d.second); }

int main() {
    using namespace vipspp;
    std::printf("libvips %s, AVIF %s\n", libvipsVersion().c_str(), supports(Format::Avif) ? "yes" : "no");
    const std::string land = fixture("landscape.jpg");  // 400x300
    check(!land.empty(), "fixtures readable");

    // ---- metadata
    auto i = metadata(land);
    check(i.format == "jpeg" && i.width == 400 && i.height == 300 && !i.hasAlpha && i.orientation == 1, "metadata of a JPEG");
    auto e = metadata(fixture("exif6.jpg"));
    check(e.orientation == 6 && e.width == 200 && e.height == 300, "metadata applies EXIF orientation to width/height");
    auto a = metadata(fixture("alpha.png"));
    check(a.format == "png" && a.hasAlpha && a.width == 64, "metadata of a PNG with alpha");
    check(metadata(fixture("photo.webp")).format == "webp", "metadata of a WebP");
    auto g = metadata(fixture("anim.gif"));
    check(g.format == "gif" && g.pages == 2, "animated GIF: 2 pages");
    check(throws([&] { metadata(fixture("garbage.bin")); }), "garbage -> Error");
    check(throws([] { metadata(""); }), "empty input -> Error");

    // ---- resize modes (400x300 source)
    auto out = [&](int w, int h, ResizeOptions o = {}) { return dims(Image::load(land).resize(w, h, o).toBuffer()); };
    check(out(100, 100) == std::make_pair(100, 100), "cover 100x100 -> exactly 100x100: " + str(out(100, 100)));
    check(out(100, 100, {.fit = Fit::Inside}) == std::make_pair(100, 75), "inside 100x100 -> 100x75");
    check(out(100, 50, {.fit = Fit::Fill}) == std::make_pair(100, 50), "fill 100x50 -> stretched 100x50");
    check(out(200, 0) == std::make_pair(200, 150), "width only -> height from aspect ratio");
    check(out(0, 60) == std::make_pair(80, 60), "height only -> width from aspect ratio");
    check(out(1000, 0, {.withoutEnlargement = true}) == std::make_pair(400, 300), "withoutEnlargement keeps 400x300");
    check(out(800, 0) == std::make_pair(800, 600), "upscaling allowed by default");
    check(out(120, 120, {.position = Position::Attention}) == std::make_pair(120, 120), "attention crop size");
    check(out(120, 120, {.position = Position::Entropy}) == std::make_pair(120, 120), "entropy crop size");
    check(throws([&] { Image::load(land).resize(0, 0); }), "resize(0, 0) -> Error");
    check(throws([&] { Image::load(land).resize(-5, 10); }), "negative size -> Error");

    // ---- orientation
    std::string ex6 = fixture("exif6.jpg");  // stored 300x200, displayed 200x300
    check(dims(Image::load(ex6).toBuffer()) == std::make_pair(200, 300), "no resize: EXIF rotation applied");
    check(dims(Image::load(ex6).resize(100, 0).toBuffer()) == std::make_pair(100, 150), "resize after EXIF rotation");
    check(dims(Image::load(ex6, {.autoOrient = false}).toBuffer()) == std::make_pair(300, 200), "autoOrient=false keeps stored size");
    check(metadata(Image::load(ex6).toBuffer()).orientation == 1, "output is upright (orientation 1)");

    // ---- rotate / flip
    check(dims(Image::load(land).rotate(90).toBuffer()) == std::make_pair(300, 400), "rotate 90 swaps sides");
    check(dims(Image::load(land).rotate(180).toBuffer()) == std::make_pair(400, 300), "rotate 180 keeps sides");
    check(dims(Image::load(land).rotate(-90).toBuffer()) == std::make_pair(300, 400), "rotate -90 = 270");
    check(dims(Image::load(land).flip().flop().toBuffer()) == std::make_pair(400, 300), "flip / flop keep size");
    check(throws([&] { Image::load(land).rotate(45); }), "rotate 45 -> Error");
    check(dims(Image::load(land).rotate(90).resize(100, 0).toBuffer()) == std::make_pair(100, 133), "resize after rotate");

    // ---- formats
    check(isJpeg(Image::load(land).toBuffer()), "JPEG in -> JPEG out by default");
    check(isPng(Image::load(fixture("alpha.png")).toBuffer()), "PNG in -> PNG out by default");
    check(isWebp(Image::load(fixture("photo.webp")).toBuffer()), "WebP in -> WebP out by default");
    check(isPng(Image::load(fixture("anim.gif")).toBuffer()), "GIF in -> PNG out (first frame)");
    check(isWebp(Image::load(land).webp().toBuffer()), "toBuffer WebP");
    check(isPng(Image::load(land).png().toBuffer()), "toBuffer PNG");
    check(isWebp(Image::load(land).webp({.lossless = true}).toBuffer()), "lossless WebP");
    check(isJpeg(Image::load(land).jpeg({.progressive = true}).toBuffer()), "progressive JPEG");
    check(isJpeg(Image::load(fixture("alpha.png")).jpeg().toBuffer()), "PNG with alpha -> JPEG (flattened)");
    check(metadata(Image::load(fixture("alpha.png")).webp().toBuffer()).hasAlpha, "alpha kept in WebP");
    check(isJpeg(Image::load(fixture("cmyk.jpg")).toBuffer()), "CMYK JPEG -> converts");
    check(!metadata(Image::load(fixture("grey16.png")).jpeg().toBuffer()).format.empty(), "16-bit PNG -> JPEG");
    if (supports(Format::Avif)) {
        std::string av = Image::load(land).resize(64, 64).avif().toBuffer();
        check(isAvif(av), "toBuffer AVIF");
        check(dims(av) == std::make_pair(64, 64), "AVIF keeps size");
        check(metadata(av).format == "heif", "AVIF reads back as heif");
    } else {
        check(throws([&] { Image::load(land).avif(); }), "no AVIF encoder -> Error");
    }
    auto img = Image::load(land);
    img.toFormat(Format::Webp, 60);
    check(img.outputFormat() == Format::Webp, "toFormat sets outputFormat");

    // ---- quality
    std::string q10 = Image::load(land).jpeg({.quality = 10}).toBuffer();
    std::string q95 = Image::load(land).jpeg({.quality = 95}).toBuffer();
    check(q10.size() < q95.size(), "quality 10 smaller than 95 (" + std::to_string(q10.size()) + " < " + std::to_string(q95.size()) + ")");
    check(throws([&] { Image::load(land).jpeg({.quality = 0}); }), "quality 0 -> Error");
    check(throws([&] { Image::load(land).webp({.quality = 101}); }), "quality 101 -> Error");
    check(throws([&] { Image::load(land).png({.compression = 10}); }), "png compression 10 -> Error");

    // ---- metadata stripping
    auto hasExif = [](const std::string &b) { return b.find("Exif") != std::string::npos; };
    check(hasExif(ex6), "fixture has EXIF");
    check(!hasExif(Image::load(ex6).toBuffer()), "EXIF removed by default");
    check(hasExif(Image::load(ex6).keepMetadata().toBuffer()), "keepMetadata keeps EXIF");
    // text comments / XMP: libvips 8.15's PNG writer keeps comments even with keep=NONE
    for (const char *src : {"comment.png", "comment.jpg"}) {
        std::string in = fixture(src);
        check(in.find("SECRET-NOTE") != std::string::npos, std::string(src) + " has a secret note");
        for (Format f : {Format::Png, Format::Jpeg, Format::Webp}) {
            std::string out = Image::load(in).toFormat(f).toBuffer();
            check(out.find("SECRET-NOTE") == std::string::npos,
                  std::string(src) + " -> " + toString(f) + ": comments and XMP removed");
        }
    }

    // ---- safety
    check(throws([&] { Image::load(fixture("bomb.png")); }), "20000x20000 PNG refused before decoding");
    check(!throws([&] { Image::load(fixture("bomb.png"), {.maxPixels = 0}).width(); }), "maxPixels=0 disables the check (header only)");
    check(throws([&] { Image::load(fixture("garbage.bin")); }), "load garbage -> Error");
    check(throws([&] { Image::load(land.substr(0, 200)).toBuffer(); }), "truncated JPEG -> Error on encode");

    // ---- Image reuse
    auto im2 = Image::load(land);
    im2.resize(50, 50);
    check(im2.width() == 50 && im2.height() == 50, "width()/height() of the pipeline");
    check(dims(im2.toBuffer()) == dims(im2.toBuffer()), "toBuffer can be called twice");

    std::printf("%d passed, %d failed\n", gPassed, gFailed);
    return gFailed == 0 ? 0 : 1;
}
