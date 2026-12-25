#pragma once
/* vipspp: sharp-style image processing for C++20, on libvips.

     #include <vipspp/vipspp.hpp>

     std::string out = vipspp::Image::load(bytes)
                           .resize(200, 200)                       // cover: crop to fill the box
                           .webp({.quality = 80})
                           .toBuffer();

     auto info = vipspp::metadata(bytes);                          // format, width, height, alpha ...
     vipspp::Image::load(bytes).resize(800, 0).jpeg().toBuffer();  // width 800, height from aspect ratio
     vipspp::Image::load(bytes).watermark("© Araham").toBuffer();   // only when you ask for it

   Defaults that suit a web server:
     - EXIF orientation is applied (phone photos come out the right way up)
     - metadata (EXIF, GPS, XMP) is removed from the output; colours are converted to sRGB first
     - images bigger than LoadOptions::maxPixels are refused before decoding (decompression bombs)
     - libvips' "untrusted" loaders are blocked; JPEG, PNG, WebP, GIF, HEIC/AVIF, TIFF are fine
     - output format = input format unless you pick one
     - nothing is ever added to an image (no watermark, no text) unless you call that function

   Everything here blocks the calling thread (CPU work). In an Express++ handler run it with
   express::offload(). An Image is a value: copies are independent (`Image b = a;` then changing b
   leaves a alone) and cheap (pixels are shared until written). One Image per thread; const member
   functions (width(), toBuffer() ...) may be called from several threads at once.
   Effects, overlays and text work in 8-bit sRGB. Errors throw vipspp::Error.                         */

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#define VIPSPP_VERSION "0.7.0"

namespace vipspp {

class Error : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
};

enum class Format { Jpeg, Png, Webp, Avif, Gif, Tiff };

// "jpeg" | "png" | "webp" | "avif" | "gif" | "tiff"
std::string toString(Format f);
std::optional<Format> formatFromString(std::string_view name);  // also accepts "jpg", "tif"
std::string mimeType(Format f);                                 // "image/jpeg" ...
std::string extension(Format f);                                // "jpg" ...

// can this build of libvips write `f`? (AVIF needs libheif with an AV1 encoder, GIF needs cgif)
bool supports(Format f);

// an sRGB colour; a = 255 is opaque
struct Color {
    std::uint8_t r = 0, g = 0, b = 0, a = 255;
    bool operator==(const Color &) const = default;
};
// "fff", "ff0000", "#ff000080", "rgb:ff0000", "rgb(255, 0, 0)", "rgba(255,0,0,0.5)", "rgb(100% 0% 0% / 50%)",
// "hsl(120, 100%, 50%)", "hsla(...)", every CSS named colour ("white", "rebeccapurple" ...), "transparent".
// Case and surrounding spaces are ignored. nullopt for anything else.
std::optional<Color> parseColor(std::string_view text);

// how resize() fills a width x height box
enum class Fit {
    Cover,       // keep aspect ratio, crop to fill the box exactly            (Cloudinary c_fill)
    Inside,      // keep aspect ratio, fit inside the box, nothing cropped     (c_fit)
    Fill,        // stretch to exactly width x height, aspect ratio ignored    (c_scale)
    Contain,     // keep aspect ratio, fit inside, then pad to exactly the box with `background`  (c_pad)
    Limit,       // like Inside, but only ever shrinks: small images are left alone              (c_limit)
    MinimumFit,  // like Inside, but only ever enlarges: big images are left alone               (c_mfit)
    LimitFill,   // like Cover, but never enlarges (a small image is only cropped)               (c_lfill)
};

// which part survives a Cover crop
enum class Position {
    Centre,     // middle of the image
    Attention,  // the most "interesting" area: skin tones, saturated colour, edges   (c_thumb)
    Entropy,    // the busiest area
    North, NorthEast, East, SouthEast, South, SouthWest, West, NorthWest,  // keep that edge / corner
};

// where an overlay, text or watermark goes (Cloudinary g_)
enum class Gravity { Centre, North, NorthEast, East, SouthEast, South, SouthWest, West, NorthWest };

// a point in the image as displayed, 0..1 from the left / top: Cover crops around it (e.g. a face)
struct Focus {
    double x = 0.5, y = 0.5;
};

struct ResizeOptions {
    Fit fit = Fit::Cover;
    Position position = Position::Centre;
    bool withoutEnlargement = false;  // never make an image bigger than it is
    std::optional<Focus> focus;       // Cover: crop around this point (overrides position)
    Color background{255, 255, 255, 255};  // Contain: colour of the padding (a = 0: transparent)
    bool blurredBackground = false;   // Contain: pad with a blurred, enlarged copy of the image instead
                                      // of `background` (Cloudinary c_pad,b_blurred)
    bool linear = false;              // 0.7.0: scale in linear light (averages light, not sRGB numbers:
                                      // more accurate, keeps small bright details; slower, as a JPEG / WebP
                                      // can't be shrunk while it is decoded)
};

// round(RoundMax) = ellipse touching the edges (a circle for a square image)
inline constexpr int RoundMax = -1;

// small greyscale copy of an image for analysis (e.g. face detection), see analysisPixels()
struct GrayPixels {
    int width = 0, height = 0;               // of `pixels`
    int sourceWidth = 0, sourceHeight = 0;   // of the image as displayed (orientation applied)
    std::vector<std::uint8_t> pixels;        // width * height bytes, row by row
};

// a greyscale mask for blurMasked() / pixelate(): 0 = background, 255 = subject, values between
// blend. Any size: it is stretched over the whole image. Make one from your own detector's output
// (e.g. a segmentation model) or with the helpers. Coordinates of the helpers are fractions 0..1 of
// the image width / height, so the same mask fits any size.
struct Mask {
    int width = 0, height = 0;
    std::vector<std::uint8_t> pixels;  // width * height bytes, row by row

    static Mask fromGray(const GrayPixels &g);
    // an ellipse centred on (cx, cy) with radii rx, ry - e.g. around a face: 255 inside
    static Mask ellipse(double cx, double cy, double rx, double ry);
    // a rectangle: 255 inside
    static Mask rect(double left, double top, double width, double height);
    Mask &invert();  // 255 - every pixel
};

struct LoadOptions {
    // width x height (x frames when allPages) limit, checked before decoding. Must be > 0.
    std::uint64_t maxPixels = 268402689;  // 16383 x 16383
    bool unlimited = false;               // switch the pixel limit off (trusted input only)
    bool autoOrient = true;               // apply the EXIF orientation
    // animated GIF / WebP: false = only the first frame (as before); true = every frame is processed
    // and webp() / gif() output stays animated (frame delays and loop count kept)
    bool allPages = false;
    // > 0: toBuffer() gives up with Error("vipspp: timed out") this many milliseconds after load()
    int timeoutMs = 0;
    // multi-page input (animated GIF / WebP frames, PDF pages): the first page to load, 0-based.
    // Without allPages only this one page is loaded; with allPages, this page and every later one.
    int page = 0;
    // PDF only: resolution to render the page at, 1..1200 dots per inch (0 = 72, 1 point = 1 pixel)
    double dpi = 0;
    // PDF input is refused unless this is true AND configure({.allowPdf = true}) was called (the
    // PDF loader, poppler, is one of libvips' "untrusted" loaders: switch it on only on purpose)
    bool allowPdf = false;
};

// a point in time after which toBuffer() stops working on an image and throws "timed out"
struct Deadline {
    std::chrono::steady_clock::time_point at;
    static Deadline in(std::chrono::milliseconds ms) { return {std::chrono::steady_clock::now() + ms}; }
};

struct JpegOptions {
    int quality = 80;          // 1..100
    bool progressive = false;  // loads blurry-to-sharp in browsers
};
struct PngOptions {
    int compression = 6;  // 0 (fast, big) .. 9 (slow, small); always lossless
};
struct WebpOptions {
    int quality = 80;  // 1..100 (ignored when lossless)
    bool lossless = false;
    int effort = 4;  // 0 (fast) .. 6 (small)
    bool smartSubsample = false;  // 0.7.0: sharp RGB -> YUV (libwebp sharp_yuv): truer colours, mostly at
                                  // coloured edges and small text; ~5% bigger and ~25% slower to encode
};
struct AvifOptions {
    int quality = 50;  // 1..100; AVIF looks good at lower numbers than JPEG
    bool lossless = false;
    int effort = 4;  // 0 (fast) .. 9 (small)
};
struct GifOptions {
    int colours = 256;     // palette size 2..256
    double dither = 1.0;   // 0 (flat colours) .. 1 (smooth gradients)
    int effort = 7;        // 1 (fast) .. 10 (best palette)
    bool interlace = false;
};
enum class TiffCompression { None, Lzw, Deflate, Jpeg };
struct TiffOptions {
    TiffCompression compression = TiffCompression::Lzw;
    int quality = 75;  // 1..100, only for Jpeg compression
};

// which metadata survives toBuffer(); default: nothing (privacy: no GPS, camera serial numbers ...)
struct MetadataKeep {
    bool icc = false;        // colour profile (otherwise colours are converted to sRGB)
    bool exif = false;       // all EXIF (camera, date, GPS!)
    bool xmp = false;        // XMP
    bool copyright = false;  // only the EXIF Copyright and Artist tags (when exif is false)
};

enum class BlendMode { Over, Multiply, Screen };

// overlay(): put another image on top (Cloudinary l_<image>)
struct OverlayOptions {
    Gravity gravity = Gravity::Centre;
    int x = 0, y = 0;            // pixels away from the gravity edge (Centre: right / down); may be negative
    double opacity = 1.0;        // 0..1, multiplies the overlay's own transparency
    BlendMode blend = BlendMode::Over;
    bool tile = false;           // repeat over the whole image (gravity ignored; x, y shift the pattern)
    int tileSpacing = 0;         // pixels between tiles, 0..4096
    double widthPercent = 0;     // scale the overlay to this % of the image width, 0 = keep its size
};

// text(): write on the image (Cloudinary l_text)
struct TextOptions {
    std::string font = "sans";   // Pango family and style: "sans bold", "serif italic", "DejaVu Sans" ...
    int size = 32;               // font size in pixels, 4..1000
    Color color{255, 255, 255, 255};
    double opacity = 1.0;        // 0..1
    Gravity gravity = Gravity::Centre;
    int x = 0, y = 0;            // pixels away from the gravity edge
    double widthPercent = 0;     // > 0: pick the size so the text is this % of the image width
    int outline = 0;             // outline thickness in pixels, 0..20
    Color outlineColor{0, 0, 0, 255};
    bool shadow = false;         // a soft drop shadow
    Color shadowColor{0, 0, 0, 160};
    int shadowOffset = 2;        // pixels down and right, 0..50
    bool markup = false;         // false: the text is shown as is. true: it is Pango markup (<b>, <span
                                 // foreground="red">) - trusted text only
};

// watermark(): a logo or a line of text, sized relative to the image so it looks the same on
// every size. Only added when you call watermark(); every field can be changed.
struct WatermarkOptions {
    Gravity gravity = Gravity::SouthEast;  // a corner by default
    double sizePercent = 20;               // watermark width = this % of the image width (1..100)
    double marginPercent = 3;              // gap to the edges, % of the image width (0..50)
    double opacity = 0.5;                  // 0..1
    bool tile = false;                     // repeat it over the whole image (harder to crop away)
    double angle = 0;                      // rotate the watermark, degrees clockwise (e.g. -30 with tile)
    double spacingPercent = 50;            // tile: gap between copies, % of the watermark width (0..500)
    BlendMode blend = BlendMode::Over;
    // text watermarks only
    std::string font = "sans bold";
    Color color{255, 255, 255, 255};
    bool shadow = true;                    // readable on light and dark photos
    Color shadowColor{0, 0, 0, 200};
};

struct Info {
    std::string format;    // input format: "jpeg", "png", "webp", "gif", "heif", "tiff", ...
    int width = 0;         // as displayed: EXIF orientation already taken into account
    int height = 0;        // of one frame
    bool hasAlpha = false;
    int orientation = 1;   // EXIF orientation 1..8 (1 = upright)
    int pages = 1;         // frames of an animated GIF / WebP, or pages of a PDF (all processed only with
                           // LoadOptions::allPages)
    std::vector<int> delays;  // animation: delay of each frame in milliseconds (empty for stills)
    int loop = 0;             // animation: how often it plays, 0 = forever
};

// read the header only (no decoding, no copy of `bytes`): fast, safe for big files
Info metadata(std::string_view bytes);
// the same with load options: page (size of that page), dpi and allowPdf for PDFs
Info metadata(std::string_view bytes, const LoadOptions &options);

// decode at most maxSide x maxSide (shrink-on-load), upright, greyscale, 8 bit
GrayPixels analysisPixels(std::string_view bytes, int maxSide, const LoadOptions &options = {});

class Image {
  public:
    // copies `bytes`; throws Error for data libvips can't read or images over maxPixels
    static Image load(std::string_view bytes, const LoadOptions &options = {});
    // reads the file as it is needed (big files are not loaded into memory first); same limits and
    // blocked loaders as load(). The format comes from the content, not the file name.
    static Image loadFile(const std::string &path, const LoadOptions &options = {});

    Image(const Image &other);             // an independent copy
    Image &operator=(const Image &other);  // (moving is copying: a moved-from Image stays usable)
    ~Image();

    // ---- size and shape
    // width or height 0 = work it out from the aspect ratio (not both)
    Image &resize(int width, int height, const ResizeOptions &options = {});
    Image &rotate(int degrees);  // 90, 180 or 270, clockwise
    // any angle, clockwise; the corners are filled with `background` (transparent: a = 0)
    Image &rotate(double degrees, Color background);
    Image &flip();               // upside down (vertical mirror)
    Image &flop();               // left-right mirror
    // cut out a rectangle (of the image as it is now); clamped to the image
    Image &crop(int left, int top, int width, int height);
    // cut away a plain border (Cloudinary e_trim). threshold 0..255 = how different from the
    // background a pixel must be to count as content. background: nullopt = colour of the top-left
    // pixel (transparent images: transparency is trimmed). An image with no content is left alone.
    Image &trim(double threshold = 10, std::optional<Color> background = std::nullopt);
    // add padding (pixels, 0..16383 each)
    Image &extend(int top, int right, int bottom, int left, Color color);

    // ---- look
    // corners: radius in pixels, or RoundMax for an ellipse / circle. Adds transparency;
    // JPEG output fills the corners with background().
    Image &round(int radius);
    // a frame around the image (follows round()); colour may be transparent
    Image &border(int width, Color color);
    Image &blur(double sigma);   // gaussian, sigma 0.3 .. 1000
    // blur only the background: where `keepSharp` is 255 the image stays sharp (Cloudinary e_bgblur
    // with your own mask). feather 0..1000 = sigma of the soft edge in pixels.
    Image &blurMasked(double sigma, const Mask &keepSharp, double feather = 0);
    Image &grayscale();
    Image &sharpen(double sigma = 1.0, double amount = 2.0);  // sigma 0.3..10, amount 0..20
    Image &brightness(double amount);   // -100 (black) .. 0 .. 100 (twice as bright)
    Image &contrast(double amount);     // -100 (flat grey) .. 0 .. 100 (5x)
    Image &saturation(double amount);   // -100 (grey) .. 0 .. 100 (twice as colourful)
    Image &hue(double degrees);         // 0..360: turn the colour wheel
    Image &gamma(double g);             // 0.1..10; > 1 brightens the shadows, < 1 darkens
    Image &negate();                    // photo negative (transparency kept)
    Image &sepia();
    Image &tint(Color color, double amount = 50);  // 0..100 % towards `color`, shading kept
    Image &autoContrast();              // stretch the tones to the full range (e_auto_contrast)
    Image &vignette(double strength = 50);  // 0..100: darker corners
    Image &pixelate(int blockSize);     // 2..512 pixel blocks (e_pixelate)
    Image &pixelate(int blockSize, const Mask &where);  // only where the mask is 255 (e.g. faces)
    Image &median(int size);            // 3..15, odd: noise removal
    // colour used where transparency can't be kept (JPEG) - default white
    Image &background(Color color);

    // ---- layers
    // `top` as it would be written now (its first frame); it is not changed
    Image &overlay(const Image &top, const OverlayOptions &options = {});
    Image &text(std::string_view text, const TextOptions &options = {});
    // a logo (e.g. a transparent PNG) or a line of text, on every frame - only when called
    Image &watermark(const Image &logo, const WatermarkOptions &options = {});
    Image &watermark(std::string_view text, const WatermarkOptions &options = {});

    // a plain width x height image of one colour (output PNG)
    static Image create(int width, int height, Color color);
    // an avatar: 1 to 4 characters (Unicode code points, e.g. "AB" or "अर") centred on a coloured
    // square of `size` pixels (output PNG)
    static Image initials(std::string_view letters, int size, Color background, Color foreground);

    // ---- output
    Image &jpeg(const JpegOptions &o = {});
    Image &png(const PngOptions &o = {});
    Image &webp(const WebpOptions &o = {});  // animated with LoadOptions::allPages
    Image &avif(const AvifOptions &o = {});
    Image &gif(const GifOptions &o = {});    // animated with LoadOptions::allPages
    Image &tiff(const TiffOptions &o = {});
    Image &toFormat(Format f, int quality = 0);  // quality 0 = the format's default

    Image &keepMetadata(bool keep = true);  // default: metadata removed. true = keep everything
    Image &keepMetadata(const MetadataKeep &keep);
    // 0.6.0: libvips threads for this image's toBuffer() only (1..64; 0 = the global concurrency()),
    // and for a centre fill crop (resize) made after it.
    // A busy server gives each image 1 thread, an idle one several, without changing the global
    // setting. Several threads need the fixed libvips (libvipsThreadpoolFixed()), like configure().
    Image &threads(int n);

    Format outputFormat() const;
    int width() const;   // of the image as it would be written now (one frame)
    int height() const;
    int pages() const;   // frames that will be written (1 unless allPages)

    std::string toBuffer() const;                   // encode (LoadOptions::timeoutMs applies)
    std::string toBuffer(Deadline deadline) const;  // encode, give up at `deadline`
    // encode and write to `path`. Without an explicit jpeg() / png() / ... the format comes from the
    // extension (.jpg .png .webp .avif .gif .tif .tiff), else the current output format.
    void toFile(const std::string &path) const;

    struct State;

  private:
    explicit Image(std::shared_ptr<State> s) : s_(std::move(s)) {}
    Image &resizeBox(int width, int height, const ResizeOptions &options, bool enlargeOnly = false);
    std::shared_ptr<State> s_;
};

// optional tuning, call before the first load; safe to skip
struct Config {
    // worker threads per image operation. 0 = keep the vipspp default: 1 (or $VIPS_CONCURRENCY).
    // N > 0 = N threads, -1 = one per CPU core.
    // More than 1 makes one big image faster, but with an unfixed libvips (every release up to at least
    // 8.19, libvips/libvips#5430) a corrupt image can then abort the whole process. Use it with the
    // fixed libvips from https://github.com/Araham7/libvips/tree/fix-threadpool-stop-race
    // (scripts/build-fixed-libvips.sh, see libvipsThreadpoolFixed()) or only for trusted input.
    int concurrency = 0;
    int cacheMaxOps = 0;     // libvips operation cache; 0 = off (predictable memory in servers)
    // switch libvips' PDF loader (poppler) on for the whole process. Only the PDF loader: every other
    // "untrusted" loader stays blocked. Each load must still ask for it with LoadOptions::allowPdf.
    bool allowPdf = false;
};
void configure(const Config &c);

std::string libvipsVersion();  // "8.15.1"

// worker threads libvips uses per image operation right now (1 unless configure() or
// $VIPS_CONCURRENCY changed it)
int concurrency();

// true when vipspp was built against a libvips with the threadpool race fix (libvips/libvips#5430):
// the one that scripts/build-fixed-libvips.sh installs from Araham7/libvips (it checks the fix is in
// the source and marks libvips' pkg-config file), or when built with -DVIPSPP_LIBVIPS_THREADPOOL_FIX=ON.
// Only then is configure({.concurrency > 1}) safe for untrusted images. It describes the libvips seen
// at build time: if a different libvips.so is loaded at run time, it can be wrong.
bool libvipsThreadpoolFixed();

}  // namespace vipspp
