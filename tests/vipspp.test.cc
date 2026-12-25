// vipspp tests. Fixtures in tests/fixtures are made by tests/fixtures/make_fixtures.py (Pillow).
#include <vipspp/vipspp.hpp>
#include <vips/vips8>

#include <cmath>
#include <cstdio>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <cstdlib>
#include <unistd.h>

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

void newTests();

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
              parseColor("Black") == Color{0, 0, 0, 255} && !parseColor("12345") && !parseColor("zzz"),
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
    // ---- fill crops keep the aspect ratio: the same pixels as libvips' own thumbnail(crop=centre)
    // (before 0.6.1 a 1000x872 picture in a 300x300 box was scaled to 345x300, 0.3% wider, then cut)
    {
        auto band = [](int seed) {
            return vips::VImage::gaussnoise(1000, 872, vips::VImage::option()->set("mean", 128.0)->set("sigma", 60.0)->set("seed", seed));
        };
        auto rgb = band(1).bandjoin(band(2)).bandjoin(band(3)).cast(VIPS_FORMAT_UCHAR).copy(
            vips::VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB));
        VipsBlob *blob = rgb.pngsave_buffer(vips::VImage::option()->set("compression", 1));
        std::string noise(static_cast<const char *>(VIPS_AREA(blob)->data), VIPS_AREA(blob)->length);
        vips_area_unref(VIPS_AREA(blob));
        for (auto [w, h] : {std::pair{300, 300}, std::pair{1200, 800}, std::pair{200, 400}}) {
            std::string out = Image::load(noise).resize(w, h).png().toBuffer();
            auto mine = vips::VImage::new_from_buffer(out.data(), out.size(), "");
            auto ref = vips::VImage::thumbnail_buffer(noise.data(), noise.size(), w,
                                                      vips::VImage::option()->set("height", h)->set("crop", VIPS_INTERESTING_CENTRE));
            bool same = mine.width() == ref.width() && mine.height() == ref.height() &&
                        (mine.cast(VIPS_FORMAT_INT) - ref.cast(VIPS_FORMAT_INT)).abs().max() <= 1;
            check(same, "cover " + std::to_string(w) + "x" + std::to_string(h) + " of 1000x872 = libvips thumbnail crop=centre (one scale)");
        }
    }
    // ---- 0.7.0: linear-light scaling and sharp-YUV WebP
    {
        // a 4x4 white spot on black, scaled 100 -> 10: averaging light keeps it far brighter than
        // averaging sRGB numbers (16% white light is ~110 in sRGB, 16% of 255 is ~41)
        auto dark = vips::VImage::black(100, 100, vips::VImage::option()->set("bands", 3)).cast(VIPS_FORMAT_UCHAR).copy_memory();
        dark.draw_rect({255, 255, 255}, 48, 48, 4, 4, vips::VImage::option()->set("fill", true));
        auto spot = dark.copy(vips::VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB));
        VipsBlob *b = spot.pngsave_buffer();
        std::string png(static_cast<const char *>(VIPS_AREA(b)->data), VIPS_AREA(b)->length);
        vips_area_unref(VIPS_AREA(b));
        auto peak = [&](bool lin) {
            std::string out = Image::load(png).resize(10, 10, {.linear = lin}).png().toBuffer();
            return vips::VImage::new_from_buffer(out.data(), out.size(), "").max();
        };
        double g = peak(false), l = peak(true);
        check(l > g + 30, "linear: a small bright spot stays bright (" + std::to_string(g) + " -> " + std::to_string(l) + ")");
        check(dims(Image::load(land).resize(120, 90, {.linear = true}).toBuffer()) == std::make_pair(120, 90), "linear fill crop: exact box");
        // 0.7.1 fast path (smaller decode + 16-bit linear) = libvips' own thumbnail(linear), within rounding
        for (auto [w, h, fit] : {std::tuple{100, 75, Fit::Inside}, std::tuple{100, 100, Fit::Cover}, std::tuple{50, 0, Fit::Inside}, std::tuple{90, 40, Fit::Fill}}) {
            std::string mine = Image::load(land).resize(w, h, {.fit = fit, .linear = true}).png().toBuffer();
            auto op = vips::VImage::option()->set("linear", true)->set("height", h ? h : VIPS_MAX_COORD);
            if (fit == Fit::Cover) op->set("crop", VIPS_INTERESTING_CENTRE);
            if (fit == Fit::Fill) op->set("size", VIPS_SIZE_FORCE);
            auto ref = vips::VImage::thumbnail_buffer(const_cast<char *>(land.data()), land.size(), w, op);
            auto a = vips::VImage::new_from_buffer(mine.data(), mine.size(), "");
            bool ok = a.width() == ref.width() && a.height() == ref.height();
            double mean = ok ? (a.cast(VIPS_FORMAT_INT) - ref.cast(VIPS_FORMAT_INT)).abs().avg() : 999;
            check(ok && mean < 2.0, "linear fast path ~ libvips thumbnail(linear) " + std::to_string(w) + "x" + std::to_string(h) + ": mean diff " + std::to_string(mean));
        }
        auto plain = Image::load(land).resize(200, 150).webp({.quality = 80}).toBuffer();
        auto sharp = Image::load(land).resize(200, 150).webp({.quality = 80, .smartSubsample = true}).toBuffer();
        check(metadata(sharp).format == "webp" && dims(sharp) == std::make_pair(200, 150) && sharp != plain, "WebP smartSubsample encodes (different bytes)");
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
    check(throws([&] { Image::load(fixture("bomb.png"), {.maxPixels = 0}); }), "maxPixels=0 is an error now");
    check(!throws([&] { Image::load(fixture("bomb.png"), {.unlimited = true}).width(); }), "unlimited switches the limit off (header only)");
    check(throws([&] { Image::load(fixture("garbage.bin")); }), "load garbage -> Error");
    check(throws([&] { Image::load(land.substr(0, 200)).toBuffer(); }), "truncated JPEG -> Error on encode");

    // ---- Image reuse
    auto im2 = Image::load(land);
    im2.resize(50, 50);
    check(im2.width() == 50 && im2.height() == 50, "width()/height() of the pipeline");
    check(dims(im2.toBuffer()) == dims(im2.toBuffer()), "toBuffer can be called twice");

    newTests();
    std::printf("%d passed, %d failed\n", gPassed, gFailed);
    return gFailed == 0 ? 0 : 1;
}

// ======================================================================== 0.3.0
namespace {
using namespace vipspp;
using vips::VImage;

std::string encodePng(const VImage &img) {
    VipsBlob *b = img.pngsave_buffer();
    size_t n;
    const void *d = vips_blob_get(b, &n);
    std::string s(static_cast<const char *>(d), n);
    vips_area_unref(VIPS_AREA(b));
    return s;
}
// 64x48 test card: left half red, right half blue
std::string card() {
    VImage red = VImage::black(32, 48).new_from_image({255, 0, 0});
    VImage blue = VImage::black(32, 48).new_from_image({0, 0, 255});
    return encodePng(red.join(blue, VIPS_DIRECTION_HORIZONTAL).cast(VIPS_FORMAT_UCHAR).copy(VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB)));
}
std::string greyPng() { return encodePng((VImage::xyz(64, 48)[0] * 4).cast(VIPS_FORMAT_UCHAR).copy(VImage::option()->set("interpretation", VIPS_INTERPRETATION_B_W))); }
// transparent 32x32 logo: opaque green square in the middle
std::string logoPng() {
    VImage a = VImage::black(32, 32).copy_memory();
    a.draw_rect({255}, 8, 8, 16, 16, VImage::option()->set("fill", true));
    VImage rgb = VImage::black(32, 32).new_from_image({0, 255, 0}).cast(VIPS_FORMAT_UCHAR);
    return encodePng(rgb.bandjoin(a.cast(VIPS_FORMAT_UCHAR)).copy(VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB)));
}
// animated 3-frame strip, 20x10 per frame, each frame a different colour
std::string animGif() {
    std::vector<VImage> fr;
    double c[3][3] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}};
    for (auto &k : c) fr.push_back(VImage::black(20, 10).new_from_image({k[0], k[1], k[2]}).cast(VIPS_FORMAT_UCHAR));
    VImage strip = VImage::arrayjoin(fr, VImage::option()->set("across", 1)).copy(VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB));
    strip.set("page-height", 10);
    strip.set("delay", std::vector<int>{100, 200, 300});
    strip.set("loop", 0);
    VipsBlob *b = strip.gifsave_buffer();
    size_t n;
    const void *d = vips_blob_get(b, &n);
    std::string s(static_cast<const char *>(d), n);
    vips_area_unref(VIPS_AREA(b));
    return s;
}
int pagesOf(const std::string &bytes) {
    auto img = VImage::new_from_buffer(bytes.data(), bytes.size(), "", VImage::option()->set("n", -1));
    return img.get_typeof("n-pages") ? img.get_int("n-pages") : 1;
}
bool hasField(const std::string &bytes, const char *name) {
    auto img = VImage::new_from_buffer(bytes.data(), bytes.size(), "");
    return img.get_typeof(name) != 0;
}
}  // namespace

void newTests() {
    const std::string land = fixture("landscape.jpg");  // 400x300
    const std::string cardPng = card(), logo = logoPng(), anim = animGif(), alpha = fixture("alpha.png");
    const std::string ex6 = fixture("exif6.jpg"), grey = greyPng(), grey16 = fixture("grey16.png");

    // ---- copies are independent
    {
        auto a = Image::load(land);
        Image b = a;
        b.resize(100, 100);
        check(a.width() == 400 && a.height() == 300 && b.width() == 100, "copy: changing b leaves a alone");
        check(dims(a.toBuffer()) == std::make_pair(400, 300), "copy: a still encodes at full size");
        Image c = Image::load(cardPng);
        c = a;
        c.grayscale();
        check(px(a.png().toBuffer(), 10, 10).size() == 3, "assignment copies too");
        Image d = std::move(b);
        check(d.width() == 100 && b.width() == 100 && !b.toBuffer().empty(), "moved-from image is still usable");
    }
    // ---- const functions don't change the image; toBuffer on copies from threads
    {
        auto e = Image::load(ex6);  // EXIF 6: displayed 200x300
        check(e.width() == 200 && e.height() == 300, "width()/height() apply the orientation without settling");
        e.resize(100, 0);
        check(e.width() == 100 && e.height() == 150, "resize after const calls still uses orientation");
        auto base = Image::load(land);
        base.resize(80, 60);
        std::vector<std::string> outs(6);
        std::vector<std::thread> th;
        for (int t = 0; t < 6; t++)
            th.emplace_back([&, t] {
                Image mine = base;
                if (t % 2) mine.webp();
                outs[t] = base.toBuffer();
            });
        for (auto &x : th) x.join();
        bool same = true;
        for (auto &o : outs) same = same && o == outs[0];
        check(same && dims(outs[0]) == std::make_pair(80, 60), "const toBuffer() from several threads");
    }
    // ---- animations
    {
        check(metadata(anim).pages == 3, "animated test GIF has 3 frames");
        auto one = Image::load(anim);
        check(pagesOf(one.webp().toBuffer()) == 1, "default: only the first frame (as before)");
        auto all = Image::load(anim, {.allPages = true});
        check(all.outputFormat() == Format::Gif && all.pages() == 3, "allPages: GIF stays GIF with 3 frames");
        all.resize(10, 10).blur(0.5).watermark("x", {.sizePercent = 50});
        std::string w = Image(all).webp().toBuffer();
        check(pagesOf(w) == 3 && dims(w) == std::make_pair(10, 10), "allPages: resize + effects on every frame, WebP animated");
        auto wi = VImage::new_from_buffer(w.data(), w.size(), "", VImage::option()->set("n", -1));
        check(wi.get_typeof("delay") && wi.get_array_int("delay").size() == 3 && wi.get_array_int("delay")[1] == 200,
              "allPages: frame delays kept");
        std::string g = Image(all).gif().toBuffer();
        check(startsWith(g, "GIF8") && pagesOf(g) == 3, "allPages: GIF output animated");
        auto f1 = Image::load(anim, {.allPages = true}).crop(0, 0, 10, 5).toBuffer();
        check(pagesOf(f1) == 3 && dims(f1) == std::make_pair(10, 5), "allPages: crop per frame");
        auto frame3 = px(Image::load(anim, {.allPages = true}).png().toBuffer(), 5, 5);
        check(near(frame3, {255, 0, 0}), "allPages + PNG: first frame only");
        check(throws([&] { Image::load(anim, {.maxPixels = 400, .allPages = true}); }), "allPages: pixel limit counts every frame");
    }
    // ---- pixel limit
    check(throws([&] { Image::load(land, {.maxPixels = 0}); }), "maxPixels 0 rejected");
    check(throws([&] { analysisPixels(land, 64, {.maxPixels = 0}); }), "analysisPixels: maxPixels 0 rejected");
    // ---- metadata keep
    {
        VImage src = VImage::new_from_buffer(land.data(), land.size(), "").copy();
        // a JPEG with EXIF (GPS + copyright) made in-test
        VipsBlob *b0 = src.jpegsave_buffer();
        size_t n0;
        const void *d0 = vips_blob_get(b0, &n0);
        std::string plain(static_cast<const char *>(d0), n0);
        vips_area_unref(VIPS_AREA(b0));
        VImage withExif = VImage::new_from_buffer(ex6.data(), ex6.size(), "").copy();
        std::string ex = ex6;
        check(!hasField(Image::load(ex).jpeg().toBuffer(), "exif-data"), "default: EXIF removed");
        auto keptAll = Image::load(ex).keepMetadata(true).jpeg().toBuffer();
        check(hasField(keptAll, "exif-data"), "keepMetadata(true): EXIF kept");
        auto keptExif = Image::load(ex).keepMetadata(MetadataKeep{.exif = true}).jpeg().toBuffer();
        check(hasField(keptExif, "exif-data") && !hasField(keptExif, "xmp-data"), "MetadataKeep{exif}: EXIF only");
        auto ke = metadata(keptExif);
        check(ke.orientation == 1 && ke.width == 200 && ke.height == 300, "kept EXIF says upright after auto-orient");
        auto icc = Image::load(fixture("cmyk.jpg")).keepMetadata(MetadataKeep{.icc = true}).jpeg().toBuffer();
        check(!icc.empty(), "MetadataKeep{icc} encodes");
        auto cr = Image::load(ex).keepMetadata(MetadataKeep{.copyright = true}).jpeg().toBuffer();
        auto cri = VImage::new_from_buffer(cr.data(), cr.size(), "");
        check(!cri.get_typeof("exif-ifd0-Make") && !cri.get_typeof("exif-ifd3-GPSLatitude"), "copyright only: camera / GPS tags gone");
        (void)plain;
        (void)withExif;
    }
    // ---- initials
    check(!throws([] { Image::initials("ABCD", 64, {}, {255, 255, 255, 255}); }), "initials: 4 characters ok");
    check(throws([] { Image::initials("ABCDE", 64, {}, {}); }), "initials: 5 characters refused");
    check(!throws([] { Image::initials("अर", 64, {}, {255, 255, 255, 255}); }), "initials: Devanagari ok");
    check(throws([] { Image::initials("\xff\xfe", 64, {}, {}); }), "initials: bad UTF-8 refused");
    // ---- colours
    check(parseColor("rgb(255, 0, 0)") == Color{255, 0, 0, 255} && parseColor("rgba(0,0,255,0.5)") == Color{0, 0, 255, 128} &&
              parseColor("rgb(100% 0% 0% / 50%)") == Color{255, 0, 0, 128} && parseColor("hsl(120, 100%, 50%)") == Color{0, 255, 0, 255} &&
              parseColor("hsla(240deg 100% 50% / 1)") == Color{0, 0, 255, 255} && parseColor(" RebeccaPurple ") == Color{102, 51, 153, 255} &&
              parseColor("aliceblue") == Color{240, 248, 255, 255} && parseColor("hsl(0, 0%, 100%)") == Color{255, 255, 255, 255},
          "parseColor: rgb(), rgba(), hsl(), named");
    check(!parseColor("rgb(1,2)") && !parseColor("hsl(1,2,3)") && !parseColor("rgb(a,b,c)") && !parseColor("notacolour") &&
              !parseColor("rgb(1,2,3"),
          "parseColor: bad functional colours");
    // ---- overlay
    {
        // 0.3.1: the layer's bytes and Image may be gone before toBuffer() (lazy pipelines; the ASan job
        // turns a use-after-free here into a failure)
        auto base = Image::load(cardPng);
        auto marked = Image::load(cardPng);
        {
            std::string tmpLogo = logo;
            base.overlay(Image::load(tmpLogo));
            marked.watermark(Image::load(tmpLogo), {.gravity = Gravity::Centre, .sizePercent = 40, .opacity = 1});
        }
        Image baseCopy = base;
        check(near(px(base.png().toBuffer(), 32, 24), {0, 255, 0}), "overlay: the layer may be destroyed before toBuffer()");
        check(near(px(baseCopy.png().toBuffer(), 32, 24), {0, 255, 0}), "overlay: copies keep the layer alive too");
        check(near(px(marked.png().toBuffer(), 32, 24), {0, 255, 0}), "watermark: the logo may be destroyed before toBuffer()");
    }
    {
        auto top = Image::load(logo);
        auto o = px(Image::load(cardPng).overlay(top).png().toBuffer(), 32, 24);
        check(near(o, {0, 255, 0}), "overlay: centred, opaque part shows");
        auto edge = px(Image::load(cardPng).overlay(top).png().toBuffer(), 18, 10);
        check(near(edge, {255, 0, 0}), "overlay: transparent part of a PNG shows the image");
        auto se = Image::load(cardPng).overlay(top, {.gravity = Gravity::SouthEast}).png().toBuffer();
        check(near(px(se, 47, 31), {0, 255, 0}) && near(px(se, 20, 20), {255, 0, 0}), "overlay: gravity south-east");
        auto half = px(Image::load(cardPng).overlay(top, {.opacity = 0.5}).png().toBuffer(), 32, 24);
        check(half[1] > 100 && half[1] < 160, "overlay: opacity 0.5");
        auto mult = px(Image::load(cardPng).overlay(top, {.gravity = Gravity::West, .blend = BlendMode::Multiply}).png().toBuffer(), 16, 24);
        check(near(mult, {0, 0, 0}), "overlay: multiply (red x green = black)");
        auto tiled = Image::load(cardPng).overlay(top, {.tile = true}).png().toBuffer();
        check(near(px(tiled, 12, 12), {0, 255, 0}) && near(px(tiled, 44, 12), {0, 255, 0}), "overlay: tile repeats");
        auto big = Image::load(cardPng).overlay(top, {.widthPercent = 100}).png().toBuffer();
        check(near(px(big, 32, 24), {0, 255, 0}) && near(px(big, 20, 24), {0, 255, 0}), "overlay: widthPercent scales");
        auto off = Image::load(cardPng).overlay(top, {.gravity = Gravity::NorthWest, .x = -100}).png().toBuffer();
        check(dims(off) == std::make_pair(64, 48), "overlay: completely outside is fine");
        check(throws([&] { Image::load(cardPng).overlay(top, {.opacity = 2}); }), "overlay: bad opacity");
        auto onAlpha = Image::load(alpha).overlay(top).png().toBuffer();
        check(metadata(onAlpha).hasAlpha, "overlay keeps the base's transparency");
        check(!throws([&] { Image::load(grey).overlay(top).jpeg().toBuffer(); }) && !throws([&] { Image::load(grey16).overlay(top).png().toBuffer(); }),
              "overlay on greyscale and 16-bit");
        auto rot = Image::load(ex6).overlay(top, {.gravity = Gravity::NorthWest});
        check(rot.width() == 200 && near(px(rot.png().toBuffer(), 16, 16), {0, 255, 0}), "overlay on a rotated-EXIF photo lands upright");
    }
    // ---- text
    {
        auto t = Image::create(200, 60, {0, 0, 0, 255}).text("Hello", {.size = 40, .color = {255, 255, 255, 255}}).png().toBuffer();
        auto g = vips::VImage::new_from_buffer(t.data(), t.size(), "");
        check(g.max() > 200, "text: white letters drawn");
        auto empty = Image::create(200, 60, {0, 0, 0, 255}).png().toBuffer();
        check(vips::VImage::new_from_buffer(empty.data(), empty.size(), "").max() == 0, "nothing drawn unless asked");
        check(!throws([] { Image::create(100, 50, {}).text("<b>&</b>", {}).toBuffer(); }), "text: markup characters escaped");
        check(!throws([] { Image::create(100, 50, {}).text("<b>bold</b>", {.markup = true}).toBuffer(); }), "text: markup when asked");
        check(throws([] { Image::create(100, 50, {}).text("", {}); }), "text: empty refused");
        check(throws([] { Image::create(100, 50, {}).text("x", {.font = "sans\">"}); }), "text: odd font names refused");
        check(throws([] { Image::create(100, 50, {}).text("x", {.size = 1}); }), "text: size range");
        auto fx = Image::create(300, 100, {0, 0, 0, 255}).text("Shadow", {.size = 30, .gravity = Gravity::SouthEast, .x = 5, .y = 5, .outline = 2, .shadow = true}).toBuffer();
        check(dims(fx) == std::make_pair(300, 100), "text: outline + shadow + gravity");
        auto fit = Image::create(400, 100, {0, 0, 0, 255}).text("Fit me", {.widthPercent = 50});
        check(fit.width() == 400, "text: widthPercent");
        {
            // 0.3.1: short, small text grows to the asked width (it used to only shrink)
            auto grown = Image::create(400, 400, {0, 0, 0, 255}).text("Hi", {.size = 10, .widthPercent = 80}).png().toBuffer();
            auto img = vips::VImage::new_from_buffer(grown.data(), grown.size(), "")[0];
            int left = 400, right = -1;
            for (int x = 0; x < 400; x += 2)
                for (int y = 0; y < 400; y += 2)
                    if (img.getpoint(x, y)[0] > 128) {
                        left = std::min(left, x);
                        right = std::max(right, x);
                        break;
                    }
            check(right - left > 260 && right - left < 340, "text: widthPercent enlarges short text (" + std::to_string(right - left) + " px)");
        }
    }
    // ---- watermark
    {
        auto plain = Image::load(land).png().toBuffer();
        auto none = Image::load(land).resize(200, 150).png().toBuffer();
        check(dims(none) == std::make_pair(200, 150), "no watermark unless watermark() is called");
        auto logoImg = Image::load(logo);
        auto wl = Image::load(cardPng).watermark(logoImg, {.sizePercent = 50, .marginPercent = 0, .opacity = 1}).png().toBuffer();
        check(near(px(wl, 48, 32), {0, 255, 0}) && near(px(wl, 10, 10), {255, 0, 0}), "watermark: logo in the south-east corner");
        auto wt = Image::load(land).watermark("© Araham").jpeg().toBuffer();
        check(dims(wt) == std::make_pair(400, 300) && wt != Image::load(land).jpeg().toBuffer(), "watermark: text");
        auto tile = Image::load(cardPng).watermark(logoImg, {.sizePercent = 25, .opacity = 1, .tile = true, .angle = -30}).png().toBuffer();
        check(dims(tile) == std::make_pair(64, 48), "watermark: tiled diagonal");
        auto custom = Image::load(land).watermark("SAMPLE", {.gravity = Gravity::Centre, .sizePercent = 80, .opacity = 0.3, .color = {255, 0, 0, 255}});
        check(custom.width() == 400, "watermark: custom style");
        check(throws([&] { Image::load(land).watermark("x", {.sizePercent = 0}); }) && throws([&] { Image::load(land).watermark("x", {.opacity = -1}); }),
              "watermark: bad options");
        check(!throws([&] { Image::load(alpha).watermark(logoImg).png().toBuffer(); }) && !throws([&] { Image::load(grey16).watermark("g").png().toBuffer(); }),
              "watermark on alpha and 16-bit");
        (void)plain;
    }
    // ---- effects
    {
        auto c = [&] { return Image::load(cardPng); };
        check(near(px(c().negate().png().toBuffer(), 5, 5), {0, 255, 255}), "negate");
        check(px(c().brightness(-100).png().toBuffer(), 5, 5)[0] < 5, "brightness -100 = black");
        check(px(c().brightness(-50).png().toBuffer(), 5, 5)[0] < 140, "brightness -50");
        auto flat = px(c().contrast(-100).png().toBuffer(), 5, 5);
        check(near(flat, {128, 128, 128}), "contrast -100 = grey");
        auto desat = px(c().saturation(-100).png().toBuffer(), 5, 5);
        check(std::abs(desat[0] - desat[1]) < 8 && std::abs(desat[1] - desat[2]) < 8, "saturation -100 = grey");
        auto shifted = px(c().hue(120).png().toBuffer(), 5, 5);
        check(shifted[0] < 150 && (shifted[1] > 100 || shifted[2] > 100), "hue turns red to another colour");
        check(px(c().gamma(2).png().toBuffer(), 5, 5)[0] > 250, "gamma keeps full red");
        auto sep = px(Image::create(10, 10, {128, 128, 128, 255}).sepia().png().toBuffer(), 5, 5);
        check(sep[0] > sep[2], "sepia is warm");
        auto ti = px(Image::create(10, 10, {255, 255, 255, 255}).tint({255, 0, 0, 255}, 100).png().toBuffer(), 5, 5);
        check(near(ti, {255, 0, 0}), "tint 100% red");
        auto ac = vips::VImage::new_from_buffer(grey.data(), grey.size(), "");
        auto acOut = Image::load(encodePng((ac * 0.25 + 64).cast(VIPS_FORMAT_UCHAR))).autoContrast().png().toBuffer();
        auto aci = vips::VImage::new_from_buffer(acOut.data(), acOut.size(), "");
        check(aci.max() > 240 && aci.min() < 15, "autoContrast stretches");
        auto vg = Image::create(100, 100, {255, 255, 255, 255}).vignette(80).png().toBuffer();
        check(px(vg, 0, 0)[0] < px(vg, 50, 50)[0] - 50, "vignette darkens corners");
        auto pix = Image::load(land).pixelate(10).png().toBuffer();
        check(px(pix, 1, 1) == px(pix, 8, 8), "pixelate: blocks");
        auto pm = Image::load(land).pixelate(10, Mask::rect(0, 0, 0.5, 1)).png().toBuffer();
        check(px(pm, 1, 1) == px(pm, 8, 8) && dims(pm) == std::make_pair(400, 300), "pixelate with a mask");
        {
            // the Mask may be gone before toBuffer(): the image must keep its own copy (0.3.2 fix)
            Image late = Image::load(land);
            {
                Mask m = Mask::rect(0, 0, 1, 1);
                late.pixelate(10, m);
                std::fill(m.pixels.begin(), m.pixels.end(), 0);  // scribble on it, then let it die
            }
            Image lateBlur = Image::load(land);
            {
                Mask m = Mask::rect(0, 0, 0, 0);  // nothing sharp: blur everything
                lateBlur.blurMasked(20, m);
                std::fill(m.pixels.begin(), m.pixels.end(), 255);
            }
            std::vector<std::uint8_t> filler(4 << 20, 7);  // reuse freed memory
            auto lp = late.png().toBuffer(), lb = lateBlur.png().toBuffer();
            auto full = Image::load(land).pixelate(10).png().toBuffer();
            check(px(lp, 1, 1) == px(full, 1, 1) && px(lp, 205, 155) == px(full, 205, 155) && filler[0] == 7,
                  "pixelate(mask): the mask is copied (changing / freeing it later has no effect)");
            check(px(lb, 200, 150) == px(Image::load(land).blur(20).png().toBuffer(), 200, 150),
                  "blurMasked: the mask is copied");
        }
        check(!throws([&] { c().sharpen().median(3).png().toBuffer(); }), "sharpen + median");
        check(throws([&] { c().median(4); }) && throws([&] { c().brightness(200); }) && throws([&] { c().gamma(0); }) &&
                  throws([&] { c().pixelate(1); }) && throws([&] { c().hue(400); }),
              "effects: bad arguments");
        auto alphaFx = Image::load(alpha).negate().sepia().png().toBuffer();
        check(metadata(alphaFx).hasAlpha, "effects keep transparency");
        check(!throws([&] { Image::load(grey16).brightness(10).contrast(10).saturation(10).png().toBuffer(); }) &&
                  !throws([&] { Image::load(grey).sepia().jpeg().toBuffer(); }),
              "effects on 16-bit and greyscale");
        auto exFx = Image::load(ex6).vignette();
        check(exFx.width() == 200 && exFx.height() == 300, "effects on a rotated-EXIF photo");
    }
    // ---- masked blur
    {
        auto m = Mask::ellipse(0.5, 0.5, 0.25, 0.25);
        check(m.width == 512 && m.pixels[256 * 512 + 256] == 255 && m.pixels[0] == 0, "Mask::ellipse");
        auto r = Mask::rect(0, 0, 0.5, 1);
        check(r.pixels[10 * 512 + 10] == 255 && r.pixels[10 * 512 + 500] == 0, "Mask::rect");
        check(Mask::rect(0, 0, 1, 1).invert().pixels[5] == 0, "Mask::invert");
        auto sharp = Image::load(cardPng).blurMasked(10, Mask::rect(0, 0, 1, 1)).png().toBuffer();
        check(px(sharp, 31, 24) == px(Image::load(cardPng).png().toBuffer(), 31, 24), "blurMasked: subject stays sharp");
        auto blurred = Image::load(cardPng).blurMasked(10, Mask::rect(0, 0, 0, 0)).png().toBuffer();
        check(!near(px(blurred, 31, 24), {255, 0, 0}, 5), "blurMasked: background blurred");
        auto g = analysisPixels(land, 32);
        check(!throws([&] { Image::load(land).blurMasked(5, Mask::fromGray(g), 3).toBuffer(); }), "blurMasked with a mask from pixels");
        check(throws([&] { Image::load(land).blurMasked(5, Mask{2, 2, {1, 2, 3}}); }), "blurMasked: bad mask");
    }
    // ---- geometry
    {
        auto r45 = Image::load(cardPng).rotate(45.0, Color{0, 0, 0, 0});
        check(r45.width() > 64 && r45.height() > 48 && metadata(r45.png().toBuffer()).hasAlpha, "rotate 45 with transparent corners");
        check(Image::load(cardPng).rotate(90.0, Color{}).width() == 48, "rotate(90.0) = the old 90 degree turn");
        check(throws([&] { Image::load(cardPng).rotate(45); }), "rotate(int) still only multiples of 90");
        auto padded = Image::load(cardPng).extend(10, 20, 30, 40, {255, 255, 255, 255});
        check(padded.width() == 124 && padded.height() == 88, "extend");
        auto trimmed = Image::load(padded.png().toBuffer()).trim();
        check(trimmed.width() == 64 && trimmed.height() == 48, "trim removes the white border");
        auto tAlpha = Image::load(Image::load(cardPng).extend(5, 5, 5, 5, {0, 0, 0, 0}).png().toBuffer()).trim();
        check(tAlpha.width() == 64 && tAlpha.height() == 48, "trim transparency");
        check(Image::create(20, 20, {255, 255, 255, 255}).trim().width() == 20, "trim: all background left alone");
        check(throws([&] { Image::load(cardPng).extend(-1, 0, 0, 0, {}); }) && throws([&] { Image::load(cardPng).trim(300); }), "geometry: bad args");
        check(Image::load(land).resize(800, 800, {.fit = Fit::Limit}).width() == 400, "Fit::Limit never enlarges");
        check(Image::load(land).resize(200, 200, {.fit = Fit::Limit}).width() == 200, "Fit::Limit shrinks");
        check(Image::load(land).resize(100, 100, {.fit = Fit::MinimumFit}).width() == 400, "Fit::MinimumFit never shrinks");
        check(Image::load(land).resize(800, 800, {.fit = Fit::MinimumFit}).width() == 800, "Fit::MinimumFit enlarges");
        auto lf = Image::load(land).resize(800, 100, {.fit = Fit::LimitFill});
        check(lf.width() == 400 && lf.height() == 100, "Fit::LimitFill crops without enlarging");
        auto bp = Image::load(land).resize(300, 300, {.fit = Fit::Contain, .blurredBackground = true}).png().toBuffer();
        auto corner = px(bp, 2, 2);
        check(dims(bp) == std::make_pair(300, 300) && !near(corner, {255, 255, 255}, 3), "Contain with a blurred background");
    }
    // ---- outputs and files
    {
        auto gf = Image::load(cardPng).gif({.colours = 16}).toBuffer();
        check(startsWith(gf, "GIF8") && dims(gf) == std::make_pair(64, 48), "gif()");
        auto tf = Image::load(land).tiff().toBuffer();
        check((startsWith(tf, "II*") || startsWith(tf, "MM")) && dims(tf) == std::make_pair(400, 300), "tiff()");
        check(!Image::load(land).tiff({.compression = TiffCompression::Jpeg}).toBuffer().empty(), "tiff with JPEG compression");
        check(formatFromString("tif") == Format::Tiff && mimeType(Format::Gif) == "image/gif" && extension(Format::Tiff) == "tiff", "new formats");
        check(throws([&] { Image::load(land).gif({.colours = 1}); }), "gif: bad colours");
        std::string dir = "/tmp/vipspp-test-" + std::to_string(getpid());
        std::system(("mkdir -p " + dir).c_str());
        Image::load(land).resize(50, 50).toFile(dir + "/a.webp");
        std::ifstream in(dir + "/a.webp", std::ios::binary);
        std::string fileBytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        check(isWebp(fileBytes) && dims(fileBytes) == std::make_pair(50, 50), "toFile picks the format from the extension");
        Image::load(land).png().toFile(dir + "/b.jpg");
        std::ifstream in2(dir + "/b.jpg", std::ios::binary);
        std::string b2((std::istreambuf_iterator<char>(in2)), std::istreambuf_iterator<char>());
        check(isPng(b2), "toFile keeps an explicit format");
        auto lf = Image::loadFile(std::string(VIPSPP_FIXTURES) + "/landscape.jpg");
        check(lf.width() == 400 && dims(lf.resize(100, 0).toBuffer()) == std::make_pair(100, 75), "loadFile + shrink-on-load");
        check(Image::loadFile(std::string(VIPSPP_FIXTURES) + "/exif6.jpg").width() == 200, "loadFile applies orientation");
        check(throws([] { Image::loadFile("/nonexistent/x.jpg"); }), "loadFile: missing file");
        check(throws([] { Image::loadFile(std::string(VIPSPP_FIXTURES) + "/garbage.bin"); }), "loadFile: garbage");
        check(throws([] { Image::loadFile(std::string(VIPSPP_FIXTURES) + "/bomb.png"); }), "loadFile: pixel limit");
        check(throws([] { Image::loadFile(std::string(VIPSPP_FIXTURES) + "/landscape.jpg[shrink=2]"); }), "loadFile: no [options] in paths");
        check(throws([&] { Image::load(land).toFile(""); }), "toFile: bad path");
        std::system(("rm -rf " + dir).c_str());
    }
    // ---- timeouts
    {
        auto slow = Image::create(4000, 4000, {10, 20, 30, 255});
        slow.blur(200);
        bool timedOut = false;
        try {
            slow.toBuffer(Deadline::in(std::chrono::milliseconds(50)));
        } catch (const Error &e) {
            timedOut = std::string(e.what()) == "vipspp: timed out";
        }
        check(timedOut, "toBuffer(Deadline) gives up");
        check(!Image::load(land).toBuffer(Deadline::in(std::chrono::seconds(30))).empty(), "a generous deadline is fine");
        auto lt = Image::load(land, {.timeoutMs = 1});
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        check(throws([&] { lt.toBuffer(); }), "LoadOptions::timeoutMs");
        check(throws([&] { Image::load(land, {.timeoutMs = -1}); }), "timeoutMs must not be negative");
    }
    // ---- 0.4.0: pages, frame delays, PDF
    {
        auto gifBytes = fixture("anim.gif");
        auto gi = metadata(gifBytes);
        check(gi.pages > 1 && gi.delays.size() == std::size_t(gi.pages), "animated GIF: a delay per frame");
        auto f0 = Image::load(gifBytes).png().toBuffer(), f1 = Image::load(gifBytes, {.page = 1}).png().toBuffer();
        check(f0 != f1 && dims(f1) == std::make_pair(gi.width, gi.height), "LoadOptions::page picks a frame");
        check(throws([&] { Image::load(gifBytes, {.page = 999}).toBuffer(); }), "page out of range");
        check(throws([&] { Image::load(gifBytes, {.page = -1}); }), "negative page refused");
        check(throws([&] { Image::load(land, {.dpi = 5000}); }), "dpi range");
        auto anim = Image::load(gifBytes, {.allPages = true, .page = 1});
        check(anim.pages() == gi.pages - 1, "allPages from page 1: the rest of the frames");
        {  // 0.5.0: libvips 8.18+ reads page-height in thumbnail_image(): a frame must not carry the strip's
            auto up = Image::load(gifBytes, {.allPages = true}).resize(64, 64).gif().toBuffer();  // 48x32 -> 64x64 cover
            auto ui = metadata(up, {.allPages = true});
            check(ui.pages == gi.pages && ui.width == 64 && ui.height == 64, "animation enlarged + cropped to fill (cover) per frame");
        }
        {  // a resized (shrink-on-load, read-once) layer on every frame of an animation
            auto logo = Image::load(fixture("alpha.png")).resize(Image::load(fixture("alpha.png")).width() * 3 / 2, 0);
            auto big = Image::load(gifBytes, {.allPages = true}).resize(480, 0).gif().toBuffer();  // tall frames: many tiles
            auto out = Image::load(big, {.allPages = true}).overlay(logo, {.gravity = Gravity::SouthEast}).gif().toBuffer();
            check(metadata(out).pages == gi.pages, "overlay a resized layer on every frame");
            auto wm = Image::load(big, {.allPages = true}).watermark(Image::load(fixture("alpha.png")).resize(Image::load(fixture("alpha.png")).width() * 3 / 2, 0), {.sizePercent = 50}).gif().toBuffer();
            check(metadata(wm).pages == gi.pages, "watermark a resized logo on every frame");
        }

        auto pdf = fixture("pages.pdf");
        check(throws([&] { Image::load(pdf); }), "PDF refused without allowPdf");
        check(throws([&] { metadata(pdf); }), "PDF metadata refused without allowPdf");
        check(throws([&] { Image::load(pdf, {.allowPdf = true}).toBuffer(); }), "PDF refused while the loader is blocked");
        configure({.allowPdf = true});
        auto pi = metadata(pdf, {.allowPdf = true});
        check(pi.format == "pdf" && pi.pages == 2 && pi.width == 300 && pi.height == 200, "PDF metadata: pages + page size");
        auto p2 = metadata(pdf, {.page = 1, .allowPdf = true});
        check(p2.width == 200 && p2.height == 300, "PDF page 2 size");
        check(dims(Image::load(pdf, {.dpi = 144, .allowPdf = true}).png().toBuffer()) == std::make_pair(600, 400), "dpi 144 doubles the size");
        auto page2 = Image::load(pdf, {.page = 1, .allowPdf = true}).resize(100, 0).png().toBuffer();
        check(dims(page2) == std::make_pair(100, 150), "PDF page 2 + shrink-on-load");
        auto px = vips::VImage::new_from_buffer(page2.data(), page2.size(), "").getpoint(50, 75);
        check(px.size() >= 3 && px[2] > 200 && px[0] < 60, "page 2 is the blue one");
        auto red = Image::load(pdf, {.allowPdf = true}).png().toBuffer();
        auto rp = vips::VImage::new_from_buffer(red.data(), red.size(), "").getpoint(150, 100);
        check(rp.size() >= 3 && rp[0] > 200 && rp[2] < 60, "page 1 is the red one");
        auto pg = analysisPixels(pdf, 64, {.page = 1, .allowPdf = true});
        check(pg.sourceWidth == 200 && pg.sourceHeight == 300, "analysisPixels on a PDF page");
        configure({.allowPdf = false});
        check(throws([&] { Image::load(pdf, {.allowPdf = true}).toBuffer(); }), "PDF blocked again");
    }
    // ---- 0.6.0: threads(n) for one toBuffer(): same picture, bad values refused
    {
        auto a = Image::load(land).resize(200, 0).png().threads(1).toBuffer();
        auto b = Image::load(land).resize(200, 0).png().threads(libvipsThreadpoolFixed() ? 4 : 1).toBuffer();
        check(a == b, "threads(n) gives the same PNG bytes");
        check(throws([&] { Image::load(land).threads(-1); }), "threads(-1) -> Error");
        check(throws([&] { Image::load(land).threads(65); }), "threads(65) -> Error");
    }
    // ---- metadata() reads without copying, still safe
    check(metadata(std::string_view(land)).width == 400, "metadata without a copy");
}
