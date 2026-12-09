// vipspp tests. Fixtures in tests/fixtures are made by tests/fixtures/make_fixtures.py (Pillow).
#include <vipspp/vipspp.hpp>
#include <vips/vips8>

#include <cmath>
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
// pixel (x, y) of an encoded image: {r, g, b[, a]} (or {grey[, a]})
static std::vector<double> px(const std::string &bytes, int x, int y) {
    auto img = vips::VImage::new_from_buffer(bytes.data(), bytes.size(), "");
    return img.getpoint(x, y);
}
static bool near(const std::vector<double> &p, std::initializer_list<double> want, double tol = 12) {
    if (p.size() < want.size()) return false;
    std::size_t i = 0;
    for (double w : want)
        if (std::abs(p[i++] - w) > tol) return false;
    return true;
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

    // ---- 0.2.0: colours
    check(parseColor("fff") == Color{255, 255, 255, 255} && parseColor("#ff000080") == Color{255, 0, 0, 128} &&
              parseColor("rgb:00ff00") == Color{0, 255, 0, 255} && parseColor("transparent") == Color{0, 0, 0, 0} &&
              parseColor("Black").has_value() == false && !parseColor("12345") && !parseColor("zzz"),
          "parseColor");

    // left half red, right half blue, 200x100
    std::string split;
    {
        auto red = vips::VImage::black(100, 100).new_from_image({255, 0, 0});
        auto blue = vips::VImage::black(100, 100).new_from_image({0, 0, 255});
        auto both = red.join(blue, VIPS_DIRECTION_HORIZONTAL).cast(VIPS_FORMAT_UCHAR).copy(
            vips::VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB));
        void *buf = nullptr;
        size_t len = 0;
        both.write_to_buffer(".png", &buf, &len);
        split.assign(static_cast<char *>(buf), len);
        g_free(buf);
    }
    // ---- gravity / focus crops
    auto west = Image::load(split).resize(100, 100, {.position = Position::West}).png().toBuffer();
    check(dims(west) == std::make_pair(100, 100) && near(px(west, 50, 50), {255, 0, 0}), "Position::West keeps the left (red)");
    auto east = Image::load(split).resize(100, 100, {.position = Position::East}).png().toBuffer();
    check(near(px(east, 50, 50), {0, 0, 255}), "Position::East keeps the right (blue)");
    auto focused = Image::load(split).resize(50, 50, {.focus = Focus{0.9, 0.5}}).png().toBuffer();
    check(dims(focused) == std::make_pair(50, 50) && near(px(focused, 25, 25), {0, 0, 255}), "focus point 0.9 -> blue side");
    auto big = Image::load(land).resize(100, 100, {.focus = Focus{0.1, 0.1}}).toBuffer();
    check(dims(big) == std::make_pair(100, 100), "focus crop of a photo is exactly the box");
    check(dims(Image::load(ex6).resize(80, 80, {.position = Position::North}).toBuffer()) == std::make_pair(80, 80),
          "gravity crop respects EXIF orientation");

    // ---- contain (pad)
    auto padded = Image::load(land).resize(200, 200, {.fit = Fit::Contain, .background = {255, 0, 0, 255}}).png().toBuffer();
    check(dims(padded) == std::make_pair(200, 200) && near(px(padded, 100, 2), {255, 0, 0}), "Contain pads with the background");
    auto clear = Image::load(land).resize(200, 200, {.fit = Fit::Contain, .background = {0, 0, 0, 0}}).png().toBuffer();
    check(metadata(clear).hasAlpha && px(clear, 100, 2).at(3) == 0, "Contain with a transparent background");

    // ---- crop
    check(dims(Image::load(land).crop(10, 20, 100, 50).toBuffer()) == std::make_pair(100, 50), "crop");
    check(dims(Image::load(land).crop(350, 250, 500, 500).toBuffer()) == std::make_pair(50, 50), "crop is clamped");

    // ---- round + border
    auto circle = Image::load(land).resize(100, 100).round(RoundMax).png().toBuffer();
    check(metadata(circle).hasAlpha && px(circle, 0, 0).at(3) == 0 && px(circle, 50, 50).at(3) == 255, "round(RoundMax): circle");
    auto edge = px(circle, 50, 0).at(3);
    check(edge > 0 && edge <= 255, "circle edge is antialiased / opaque at the top middle");
    auto rr = Image::load(land).resize(100, 100).round(20).png().toBuffer();
    check(px(rr, 0, 0).at(3) == 0 && px(rr, 50, 0).at(3) == 255 && px(rr, 0, 50).at(3) == 255, "round(20): only corners");
    auto jround = Image::load(land).resize(100, 100).round(RoundMax).background({0, 255, 0, 255}).jpeg().toBuffer();
    check(isJpeg(jround) && near(px(jround, 1, 1), {0, 255, 0}, 30), "JPEG corners take the background colour");
    auto framed = Image::load(land).resize(100, 100).border(10, {255, 0, 0, 255}).png().toBuffer();
    check(dims(framed) == std::make_pair(120, 120) && near(px(framed, 2, 2), {255, 0, 0}), "border");
    auto ring = Image::load(land).resize(100, 100).round(RoundMax).border(10, {255, 0, 0, 255}).png().toBuffer();
    check(dims(ring) == std::make_pair(120, 120) && px(ring, 1, 1).at(3) == 0 && near(px(ring, 60, 3), {255, 0, 0}),
          "border follows a circle");
    check(throws([&] { Image::load(land).border(-1, {}); }) && throws([&] { Image::load(land).round(-5); }), "bad round / border");

    // ---- effects
    auto grey = Image::load(land).grayscale().png().toBuffer();
    auto gp = px(grey, 10, 10);
    check(gp.size() == 1 || (std::abs(gp[0] - gp[1]) < 2 && std::abs(gp[1] - gp[2]) < 2), "grayscale");
    auto blurred = Image::load(split).blur(10).png().toBuffer();
    auto mid = px(blurred, 100, 50);
    check(mid[0] > 60 && mid[2] > 60, "blur mixes red and blue at the seam");
    check(throws([&] { Image::load(land).blur(0); }), "blur(0) -> Error");

    // ---- create / initials
    auto plain = Image::create(30, 20, {10, 20, 30, 255}).toBuffer();
    check(isPng(plain) && dims(plain) == std::make_pair(30, 20) && near(px(plain, 5, 5), {10, 20, 30}, 1), "create");
    auto av = Image::initials("AR", 128, {255, 255, 255, 255}, {0, 0, 0, 255}).toBuffer();
    auto avg = analysisPixels(av, 128);
    int dark = 0;
    for (auto v : avg.pixels) dark += v < 100;
    check(isPng(av) && dims(av) == std::make_pair(128, 128) && dark > 200 && avg.pixels[0] > 240, "initials: dark letters on white");
    check(dims(Image::initials("अ", 64, {0, 0, 0, 255}, {255, 255, 255, 255}).webp().toBuffer()) == std::make_pair(64, 64),
          "initials: non-latin letters");
    check(dims(Image::initials("<&>", 64, {1, 2, 3, 255}, {255, 255, 255, 255}).toBuffer()) == std::make_pair(64, 64),
          "initials: markup characters are escaped");
    check(throws([] { Image::initials("A", 8, {}, {}); }), "initials size limit");

    // ---- analysis pixels
    auto ap = analysisPixels(ex6, 64);
    check(ap.sourceWidth == 200 && ap.sourceHeight == 300 && ap.height == 64 && ap.width <= 64 &&
              ap.pixels.size() == std::size_t(ap.width) * ap.height,
          "analysisPixels: upright, small, greyscale");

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
