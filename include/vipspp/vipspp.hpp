#pragma once
/* vipspp: sharp-style image processing for C++20, on libvips.

     #include <vipspp/vipspp.hpp>

     std::string out = vipspp::Image::load(bytes)
                           .resize(200, 200)                       // cover: crop to fill the box
                           .webp({.quality = 80})
                           .toBuffer();

     auto info = vipspp::metadata(bytes);                          // format, width, height, alpha ...
     vipspp::Image::load(bytes).resize(800, 0).jpeg().toBuffer();  // width 800, height from aspect ratio

   Defaults that suit a web server:
     - EXIF orientation is applied (phone photos come out the right way up)
     - metadata (EXIF, GPS, XMP) is removed from the output; colours are converted to sRGB first
     - images bigger than LoadOptions::maxPixels are refused before decoding (decompression bombs)
     - libvips' "untrusted" loaders are blocked; JPEG, PNG, WebP, GIF, HEIC/AVIF, TIFF are fine
     - output format = input format unless you pick one

   Everything here blocks the calling thread (CPU work). In an Express++ handler run it with
   express::offload(). Images are safe to use from several threads, one Image per thread.
   Errors throw vipspp::Error.                                                                       */

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#define VIPSPP_VERSION "0.2.0"

namespace vipspp {

class Error : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
};

enum class Format { Jpeg, Png, Webp, Avif };

// "jpeg" | "png" | "webp" | "avif"
std::string toString(Format f);
std::optional<Format> formatFromString(std::string_view name);  // also accepts "jpg"
std::string mimeType(Format f);                                 // "image/jpeg" ...
std::string extension(Format f);                                // "jpg" ...

// can this build of libvips write `f`? (AVIF needs libheif with an AV1 encoder)
bool supports(Format f);

// an sRGB colour; a = 255 is opaque
struct Color {
    std::uint8_t r = 0, g = 0, b = 0, a = 255;
    bool operator==(const Color &) const = default;
};
// "fff", "ff0000", "#ff000080", "rgb:ff0000", "white", "black", "transparent", "red", ...
std::optional<Color> parseColor(std::string_view text);

// how resize() fills a width x height box
enum class Fit {
    Cover,    // keep aspect ratio, crop to fill the box exactly            (Cloudinary c_fill)
    Inside,   // keep aspect ratio, fit inside the box, nothing cropped     (c_fit)
    Fill,     // stretch to exactly width x height, aspect ratio ignored    (c_scale)
    Contain,  // keep aspect ratio, fit inside, then pad to exactly the box with `background`  (c_pad)
};

// which part survives a Cover crop
enum class Position {
    Centre,     // middle of the image
    Attention,  // the most "interesting" area: skin tones, saturated colour, edges   (c_thumb)
    Entropy,    // the busiest area
    North, NorthEast, East, SouthEast, South, SouthWest, West, NorthWest,  // keep that edge / corner
};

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
};

// round(RoundMax) = ellipse touching the edges (a circle for a square image)
inline constexpr int RoundMax = -1;

// small greyscale copy of an image for analysis (e.g. face detection), see analysisPixels()
struct GrayPixels {
    int width = 0, height = 0;               // of `pixels`
    int sourceWidth = 0, sourceHeight = 0;   // of the image as displayed (orientation applied)
    std::vector<std::uint8_t> pixels;        // width * height bytes, row by row
};

struct LoadOptions {
    std::uint64_t maxPixels = 268402689;  // width x height limit (16383 x 16383), checked before decoding
    bool autoOrient = true;               // apply the EXIF orientation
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
};
struct AvifOptions {
    int quality = 50;  // 1..100; AVIF looks good at lower numbers than JPEG
    bool lossless = false;
    int effort = 4;  // 0 (fast) .. 9 (small)
};

struct Info {
    std::string format;    // input format: "jpeg", "png", "webp", "gif", "heif", "tiff", ...
    int width = 0;         // as displayed: EXIF orientation already taken into account
    int height = 0;
    bool hasAlpha = false;
    int orientation = 1;   // EXIF orientation 1..8 (1 = upright)
    int pages = 1;         // frames of an animated GIF / WebP (only the first is processed)
};

// read the header only (no decoding): fast, safe for big files
Info metadata(std::string_view bytes);

// decode at most maxSide x maxSide (shrink-on-load), upright, greyscale, 8 bit
GrayPixels analysisPixels(std::string_view bytes, int maxSide, const LoadOptions &options = {});

class Image {
  public:
    // copies `bytes`; throws Error for data libvips can't read or images over maxPixels
    static Image load(std::string_view bytes, const LoadOptions &options = {});

    // width or height 0 = work it out from the aspect ratio (not both)
    Image &resize(int width, int height, const ResizeOptions &options = {});
    Image &rotate(int degrees);  // 90, 180 or 270, clockwise
    Image &flip();               // upside down (vertical mirror)
    Image &flop();               // left-right mirror
    // cut out a rectangle (of the image as it is now); clamped to the image
    Image &crop(int left, int top, int width, int height);

    // corners: radius in pixels, or RoundMax for an ellipse / circle. Adds transparency;
    // JPEG output fills the corners with background().
    Image &round(int radius);
    // a frame around the image (follows round()); colour may be transparent
    Image &border(int width, Color color);
    Image &blur(double sigma);   // gaussian, sigma 0.3 .. 1000
    Image &grayscale();
    // colour used where transparency can't be kept (JPEG) - default white
    Image &background(Color color);

    // a plain width x height image of one colour (output PNG)
    static Image create(int width, int height, Color color);
    // an avatar: up to 2 letters (UTF-8) centred on a coloured square of `size` pixels (output PNG)
    static Image initials(std::string_view letters, int size, Color background, Color foreground);

    Image &jpeg(const JpegOptions &o = {});
    Image &png(const PngOptions &o = {});
    Image &webp(const WebpOptions &o = {});
    Image &avif(const AvifOptions &o = {});
    Image &toFormat(Format f, int quality = 0);  // quality 0 = the format's default

    Image &keepMetadata(bool keep = true);  // default: metadata removed

    Format outputFormat() const;
    int width() const;   // of the image as it would be written now
    int height() const;

    std::string toBuffer() const;  // encode

    struct State;

  private:
    explicit Image(std::shared_ptr<State> s) : s_(std::move(s)) {}
    Image &resizeBox(int width, int height, const ResizeOptions &options);
    std::shared_ptr<State> s_;
};

// optional tuning, call before the first load; safe to skip
struct Config {
    int concurrency = 0;     // threads per image operation; 0 = libvips default (number of cores)
    int cacheMaxOps = 0;     // libvips operation cache; 0 = off (predictable memory in servers)
};
void configure(const Config &c);

std::string libvipsVersion();  // "8.15.1"

}  // namespace vipspp
