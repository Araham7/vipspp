# vipspp

[![CI](https://img.shields.io/github/actions/workflow/status/Araham7/vipspp/ci.yml?branch=main&label=CI)](https://github.com/Araham7/vipspp/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

**The [sharp](https://sharp.pixelplumbing.com/) of C++.** Resize, crop and convert images
(JPEG, PNG, WebP, AVIF, GIF, TIFF), add watermarks, text and effects in one line of C++20, powered by [libvips](https://www.libvips.org/), one of
the fastest image libraries there is.

```cpp
#include <vipspp/vipspp.hpp>

std::string avatar = vipspp::Image::load(bytes)
                         .resize(200, 200)              // crop to fill 200x200
                         .webp({.quality = 80})
                         .toBuffer();
```

vipspp is a thin, friendly layer over libvips' official C++ binding (`vips-cpp`): the heavy lifting
is libvips; vipspp adds sharp-style names and safe defaults for code that handles images from the
internet. It is part of the [Express++](https://github.com/Araham7/expresspp) family and powers the
URL transforms of [imagepp](https://github.com/Araham7/imagepp), but has no dependency on either.

## Install

```bash
# Ubuntu 24.04 / Debian 12
sudo apt install libvips-dev
# optional, for AVIF output: an AV1 encoder plugin for libheif
sudo apt install libheif-plugin-aomenc

git clone https://github.com/Araham7/vipspp && cd vipspp
cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure
sudo cmake --install build
```

In your project:

```cmake
find_package(vipspp CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE vipspp::vipspp)
```

## Usage

```cpp
using namespace vipspp;

// what is it? (reads the header only)
Info i = metadata(bytes);        // i.format "jpeg", i.width, i.height, i.hasAlpha, i.orientation, i.pages

// resize: 0 = from the aspect ratio
Image::load(bytes).resize(800, 0).jpeg({.quality = 82, .progressive = true}).toBuffer();
Image::load(bytes).resize(300, 300, {.fit = Fit::Inside}).png().toBuffer();
Image::load(bytes).resize(128, 128, {.position = Position::Attention}).avif().toBuffer();  // smart crop
Image::load(bytes).resize(1000, 0, {.withoutEnlargement = true}).toBuffer();             // never upscale

// rotate / mirror
Image::load(bytes).rotate(90).flop().toBuffer();

// pick the format at runtime
auto fmt = formatFromString("webp");                // std::optional<Format>
Image::load(bytes).toFormat(*fmt, 75).toBuffer();
mimeType(Format::Avif);                             // "image/avif"
supports(Format::Avif);                             // can this libvips write AVIF?
```

### Resize modes

| `Fit`              | Result for a 400x300 photo into 100x100 | Cloudinary |
|--------------------|-----------------------------------------|------------|
| `Cover` (default)  | 100x100, cropped to fill                | `c_fill`   |
| `Inside`           | 100x75, nothing cropped                 | `c_fit`    |
| `Fill`             | 100x100, stretched                      | `c_scale`  |
| `Contain`          | 100x100, fitted inside + padded with `background` | `c_pad` |
| `Contain` + `blurredBackground = true` | 100x100, padded with a blurred copy of the photo | `c_pad,b_blurred` |
| `Limit`            | 100x75; a 50x40 image stays 50x40 (only shrinks) | `c_limit` |
| `MinimumFit`       | 400x300 stays; a 50x40 image becomes 100x80 (only enlarges) | `c_mfit` |
| `LimitFill`        | like `Cover`, but never enlarges | `c_lfill` |

`Position` picks what survives a `Cover` crop: `Centre` (default), `Attention` (faces / skin,
saturated colour, edges: libvips' smart crop), `Entropy` (the busiest area), or an edge / corner:
`North`, `NorthEast`, `East`, ... `NorthWest`. `focus = Focus{x, y}` (0..1) crops around any point,
e.g. a face found by your own detector.

### Avatars and effects (0.2.0)

```cpp
// round avatar with an orange ring
auto png = vipspp::Image::load(bytes).resize(160, 160).round(vipspp::RoundMax)
               .border(6, *vipspp::parseColor("ff8c00")).png().toBuffer();
// letters on a coloured square
auto av = vipspp::Image::initials("AA", 160, {63, 81, 181}, {255, 255, 255}).webp().toBuffer();
```

| Method | What it does |
|--------|--------------|
| `round(radius)` / `round(RoundMax)` | rounded corners / circle, antialiased; adds transparency |
| `border(width, color)` | frame that follows the rounding |
| `crop(left, top, w, h)` | cut out a rectangle (clamped) |
| `blur(sigma)` · `grayscale()` | effects |
| `background(color)` | colour for transparent areas in JPEG output (default white) |
| `Image::create(w, h, color)` | a plain image |
| `Image::initials(text, size, bg, fg)` | text avatar (Pango; UTF-8, markup escaped) |
| `analysisPixels(bytes, maxSide)` | small upright greyscale pixels for your own analysis (face detection ...) |
| `parseColor("ff0000")` | `fff`, `ff0000`, `#ff000080`, `rgb:...`, `white`, `transparent`, ... |

## Watermarks (0.3.0)

A watermark is **only added when you call `watermark()`**: nothing is ever put on an image by default,
and every part of it (logo or text, corner, size, opacity, tiling, angle, colour) is your choice.
Sizes are percentages of the image width, so the watermark looks the same on a thumbnail and on the
full-size photo.

```cpp
using namespace vipspp;
auto logo = Image::load(logoPngBytes);                     // a transparent PNG works best

// logo in the bottom-right corner, 20 % of the width, half transparent (the defaults)
Image::load(photo).watermark(logo).jpeg().toBuffer();

// a line of text instead, top-left, white with a soft shadow
Image::load(photo).watermark("© Araham", {.gravity = Gravity::NorthWest, .sizePercent = 30}).toBuffer();

// repeated diagonally over the whole photo (hard to crop away), very light
Image::load(photo).watermark(logo, {.sizePercent = 15, .opacity = 0.2, .tile = true, .angle = -30}).toBuffer();

// big red "SAMPLE" in the middle
Image::load(photo).watermark("SAMPLE", {.gravity = Gravity::Centre, .sizePercent = 80, .opacity = 0.35,
                                        .color = {255, 0, 0, 255}}).toBuffer();

// no watermark: just don't call it
Image::load(photo).resize(800, 0).toBuffer();
```

| `WatermarkOptions` | Default | Meaning |
|--------------------|---------|---------|
| `gravity` | `SouthEast` | `Centre`, `North`, `NorthEast`, `East`, `SouthEast`, `South`, `SouthWest`, `West`, `NorthWest` |
| `sizePercent` | 20 | watermark width, % of the image width (1–100) |
| `marginPercent` | 3 | gap to the edges, % of the image width |
| `opacity` | 0.5 | 0 (invisible) – 1 (solid) |
| `tile` / `spacingPercent` | false / 50 | repeat over the whole image, gap in % of the watermark width |
| `angle` | 0 | degrees clockwise (e.g. -30 for diagonal tiles) |
| `blend` | `Over` | `Over`, `Multiply`, `Screen` |
| `font`, `color`, `shadow`, `shadowColor` | `"sans bold"`, white, on | text watermarks only |

For full control use the building blocks: `overlay(image, OverlayOptions)` (gravity, x/y offset in
pixels, opacity, blend mode, tiling, `widthPercent`) and `text(string, TextOptions)` (font, size,
colour, opacity, gravity, offset, `widthPercent` auto-size, outline, shadow; the text is escaped, so
`<` and `&` are shown as is unless you set `markup = true`). Animated images get it on every frame.

## Everything else new in 0.3.0

| Method | What it does | Cloudinary |
|--------|--------------|------------|
| `blurMasked(sigma, mask, feather)` | blur the background, keep the masked subject sharp | `e_bgblur` (your mask) |
| `Mask::ellipse(cx, cy, rx, ry)` · `Mask::rect(...)` · `Mask::fromGray(pixels)` · `invert()` | masks in fractions of the image, or from your own detector | |
| `sharpen(sigma, amount)` | unsharp mask | `e_sharpen` |
| `brightness(-100..100)` · `contrast(-100..100)` · `saturation(-100..100)` | tone and colour | `e_brightness` ... |
| `hue(0..360)` · `gamma(0.1..10)` · `negate()` · `sepia()` · `tint(color, 0..100)` | colour effects | `e_hue`, `e_sepia`, `e_tint` |
| `autoContrast()` · `vignette(0..100)` · `median(3..15)` | correction, darker corners, noise removal | `e_auto_contrast`, `e_vignette` |
| `pixelate(block)` · `pixelate(block, mask)` | blocks everywhere, or only where the mask is (faces) | `e_pixelate`, `e_pixelate_faces` |
| `rotate(degrees, background)` | any angle; `rotate(90)` still turns exactly | `a_` |
| `trim(threshold, background?)` | cut away a plain or transparent border | `e_trim` |
| `extend(top, right, bottom, left, color)` | add padding | |
| `gif(GifOptions)` · `tiff(TiffOptions)` | more outputs | `f_gif` |
| `Image::loadFile(path)` · `toFile(path)` | read from / write to disk (format from the extension) | |
| `LoadOptions::allPages` | animated GIF / WebP: process every frame, output stays animated | |
| `LoadOptions::timeoutMs` · `toBuffer(Deadline::in(500ms))` | give up on slow work: `Error("vipspp: timed out")` | |
| `keepMetadata(MetadataKeep{.icc, .exif, .xmp, .copyright})` | keep only what you choose | |
| `parseColor("rgb(255 0 0 / 50%)")` | also `rgba()`, `hsl()`, `hsla()` and all CSS colour names | |

Images are values: `Image b = a;` gives an independent copy, and `width()`, `height()` and
`toBuffer()` don't change the image, so a shared `const Image` can be encoded from several threads.

### Formats

| Method     | Options                                            |
|------------|----------------------------------------------------|
| `jpeg()`   | `quality` 1–100 (80), `progressive`                |
| `png()`    | `compression` 0–9 (6), always lossless             |
| `webp()`   | `quality` (80), `lossless`, `effort` 0–6 (4)       |
| `avif()`   | `quality` (50), `lossless`, `effort` 0–9 (4)       |
| `gif()`    | `colours` 2–256, `dither` 0–1, `effort` 1–10, `interlace`; animated with `allPages` |
| `tiff()`   | `compression` `None` / `Lzw` / `Deflate` / `Jpeg`, `quality` |

Without a format call the output matches the input (GIF → PNG, or GIF with `allPages`; HEIC → AVIF).
`toFile("out.webp")` picks the format from the extension unless you chose one.

## Pages, frames and PDFs (0.4.0)

```cpp
auto info = vipspp::metadata(gifBytes);           // info.pages, info.delays (ms per frame), info.loop
vipspp::Image::load(gifBytes, {.page = 2}).png();   // the third frame as a still
vipspp::Image::load(gifBytes, {.allPages = true}).resize(200, 0).webp();  // still animated

vipspp::configure({.allowPdf = true});              // once: switches on ONLY the PDF loader
auto pdf = vipspp::Image::load(pdfBytes, {.page = 1, .dpi = 150, .allowPdf = true});  // page 2 at 150 dpi
```

| Option | Meaning |
|---|---|
| `LoadOptions::page` | 0-based frame / page to load (with `allPages`: that one and every later one) |
| `LoadOptions::dpi` | PDF resolution, 1..1200 (0 = 72: one pixel per point) |
| `LoadOptions::allowPdf` | this load may read a PDF (also needs `configure({.allowPdf = true})`) |
| `Config::allowPdf` | unblock libvips' PDF loader (poppler) for the process; other untrusted loaders stay blocked |
| `Info::delays`, `Info::loop` | frame delays in ms and loop count of an animation |

PDFs come from a big, complex parser (poppler): only switch them on when you need them, keep the pixel
limit and a timeout (`LoadOptions::timeoutMs`), and let only trusted users upload them if you can.

## Safe defaults for web servers

- **EXIF orientation applied**: phone photos come out the right way up (`LoadOptions::autoOrient`).
- **Metadata removed**: EXIF (camera, **GPS location**), XMP and IPTC are not copied to the output.
  Colours are converted to sRGB first so they still look right. `keepMetadata()` turns this off.
- **Decompression bombs refused**: images over `LoadOptions::maxPixels` (16383 x 16383 by default,
  all frames counted for animations) are rejected from their header, before anything is decoded.
  `maxPixels = 0` is an error; `unlimited = true` switches the check off for trusted files.
- **Time limits**: `LoadOptions::timeoutMs` or `toBuffer(Deadline)` stop a slow job.
- **Untrusted loaders blocked**: libvips' loaders that are not meant for internet input (ImageMagick,
  MATLAB, ...) are switched off.
- **No operation cache**: memory use stays predictable under load (`vipspp::configure` to change).
- **One worker thread per image operation** (`configure({.concurrency = N})` or `$VIPS_CONCURRENCY` to change): an unfixed libvips can abort the process on some corrupt images when it uses several threads per image (a libvips threadpool race, see CHANGELOG 0.4.1). Run many images in parallel instead, or use the fixed libvips: [Multi-threaded libvips](#multi-threaded-libvips-050).
- **Shrink-on-load**: when `resize()` comes first, JPEG and WebP are decoded directly at a smaller
  size (JPEG down to 1/8), so a big phone photo turned into a thumbnail costs a fraction of a full decode.

Errors throw `vipspp::Error`.

### Threads

All calls block (CPU work). libvips can spread one image over several cores, but vipspp keeps it to
one thread per image by default (see [Multi-threaded libvips](#multi-threaded-libvips-050)). In an event-loop server
(Drogon, Express++) run them off the loop, for example with `express::offload`:

```cpp
auto out = co_await express::offload([bytes] {
    return vipspp::Image::load(bytes).resize(200, 200).webp().toBuffer();
});
```

Use one `Image` per thread; different threads can process different images at the same time, and
`const` calls (`toBuffer()`, `width()`) on one image are safe from several threads. CI runs the tests
under AddressSanitizer + UBSan, an 8-thread test under ThreadSanitizer, and a libFuzzer target
(`-DVIPSPP_BUILD_FUZZERS=ON`, clang) for 60 seconds on every push.

## Multi-threaded libvips (0.5.0)

> **To use more than one libvips thread per image safely, you must use the fixed libvips from
> https://github.com/Araham7/libvips/tree/fix-threadpool-stop-race** (build it with
> `scripts/build-fixed-libvips.sh`, below). The libvips from `apt`, Homebrew or the libvips releases
> does not have the fix yet. With it, keep the default of 1 thread.

**Why.** Every libvips release up to at least 8.19 has a race in its threadpool: when one worker thread
fails on a corrupt image, the main thread sets the pool's `stop` flag without the lock, while another
worker that has already passed its own check asserts that `stop` is false. On builds with asserts
(Ubuntu 24.04's 8.15.1 package, any debug build) this **aborts the whole process**; on newer release
builds the assert is compiled out but the race is still there. It needs two or more threads per
image, so vipspp 0.4.1 made 1 thread the default. The fix (set `stop` under the lock, about 10 lines in
`libvips/iofuncs/threadpool.c`) is reported upstream as
[libvips/libvips#5430](https://github.com/libvips/libvips/issues/5430) with the pull request
[libvips/libvips#5431](https://github.com/libvips/libvips/pull/5431). Until it is merged and released,
the fork is the only libvips with it. **When a libvips release has the fix, the fork is not needed any
more**: this section will then say from which version.

```mermaid
flowchart TD
    A[Your libvips] --> B{Built from Araham7/libvips<br/>fix-threadpool-stop-race?}
    B -- "no (apt, brew, libvips release)" --> C["keep the default: 1 thread per image<br/>libvipsThreadpoolFixed() == false"]
    B -- yes --> D["configure({.concurrency = N}) or -1 = all cores<br/>libvipsThreadpoolFixed() == true"]
    C --> E[a corrupt upload throws vipspp::Error]
    D --> E
    C -. "concurrency > 1 here" .-> F[a corrupt upload can abort the process]
```

**Build the fixed libvips** (Ubuntu 24.04; other systems: the same `-dev` packages under their names):

```bash
sudo apt install build-essential cmake pkg-config git meson ninja-build \
  libglib2.0-dev libexpat1-dev libarchive-dev libcgif-dev libexif-dev libfftw3-dev libfontconfig1-dev \
  libhwy-dev libimagequant-dev libjpeg-turbo8-dev libjxl-dev liblcms2-dev libopenjp2-7-dev libpango1.0-dev \
  libpoppler-glib-dev librsvg2-dev libspng-dev libtiff-dev libwebp-dev zlib1g-dev libde265-dev libaom-dev

git clone https://github.com/Araham7/vipspp && cd vipspp
sudo scripts/build-fixed-libvips.sh /usr/local     # libheif 1.23.7 + libvips 8.19.1 with the fix
cmake -S . -B build && cmake --build build -j       # prints "vipspp: libvips 8.19.1, threadpool fix: ON"
ctest --test-dir build --output-on-failure          # also runs vipspp_multithread_test
sudo cmake --install build
```

The script fetches the fork at a pinned commit (`LIBVIPS_REF` to change it), stops if the fix is not in
that source, and marks the libvips it installs (`threadpool_fix=1` in `vips.pc`). vipspp's CMake reads
that mark, so `vipspp::libvipsThreadpoolFixed()` is `true` only on that libvips
(`-DVIPSPP_LIBVIPS_THREADPOOL_FIX=ON` says so by hand). It also builds libheif 1.23.7, because libvips
8.18.6+ treats HEIC / AVIF input as untrusted with an older libheif (Ubuntu 24.04 has 1.17.6), and vipspp
blocks untrusted loaders: without it HEIC and AVIF uploads would stop working. With a prefix other than
`/usr/local`, point `PKG_CONFIG_PATH` and `LD_LIBRARY_PATH` at it. If vipspp is later run with another
`libvips.so` than the one it was built on, `libvipsThreadpoolFixed()` can be wrong.

**Use it:**

```cpp
if (vipspp::libvipsThreadpoolFixed())
    vipspp::configure({.concurrency = -1});  // one libvips thread per CPU core; or a number
std::printf("%d libvips threads per image\n", vipspp::concurrency());
```

| | |
|---|---|
| `Config::concurrency` | `0` = keep the default (1, or `$VIPS_CONCURRENCY`), `N` = N threads, `-1` = one per CPU core |
| `vipspp::concurrency()` | threads libvips uses per image right now |
| `vipspp::libvipsThreadpoolFixed()` | vipspp was built on the fixed libvips |

More threads per image make **one big image** faster; a server that already runs many images at once
(one per request) gains less. Measured numbers: CHANGELOG 0.5.0.

**Threads for one image (0.6.0):** `threads(n)` sets the libvips threads for one `toBuffer()`, without
touching the global setting. A server can share its cores out: all of them for one request alone, 1 each
when it is busy (imagepp 0.28.0 does this: cores / renders running).

```cpp
int n = std::max(1, cores / rendersRunningNow);
auto webp = vipspp::Image::load(bytes).resize(400, 300).webp().threads(n).toBuffer();
```

## More accurate pictures (0.7.0, faster in 0.7.1)

Two options, both off by default, so the fast path stays as it is:

| Option | What it does | Cost |
|---|---|---|
| `ResizeOptions::linear` | scales in linear light: averages light, not sRGB numbers, so small bright details and fine patterns keep their brightness | slower; 0.7.1 decodes a JPEG at 1/2, 1/4 or 1/8 where 2x of scaling is left and uses 16-bit linear values, same accuracy, ~1.2x to 2x faster than 0.7.0 |
| `WebpOptions::smartSubsample` | sharp RGB -> YUV (libwebp sharp_yuv): truer colours at coloured edges and in small text | ~5% bigger files, ~25% slower encode |

```cpp
auto webp = vipspp::Image::load(bytes)
                .resize(400, 300, {.linear = true})
                .webp({.quality = 80, .smartSubsample = true})
                .toBuffer();
```

Together (imagepp's `fl_accurate`), against a linear-light reference at q 80: SSIM 0.960 and colour
error 3.17 dE; Thumbor 0.946 / 3.94, imaginary 0.944 / 3.97, imgproxy 0.935 / 4.21. The 16-bit fast
path covers 8-bit sRGB or grey JPEGs without an ICC profile; other pictures and attention / entropy
crops use libvips' own `thumbnail(linear)`.

Since 0.6.1 a fill crop keeps the exact aspect ratio (one scale for both sides) and gives the same
pixels as libvips' `thumbnail(crop=centre)`.

## Command-line example

```bash
./build/vipspp-resize photo.jpg avatar.webp 200 200             # cover
./build/vipspp-resize photo.jpg small.jpg 800 0 inside
./build/vipspp-resize photo.jpg face.avif 256 256 attention
```

## Contributing

Issues and pull requests are welcome: see [CONTRIBUTING.md](CONTRIBUTING.md). Changes are listed in
[CHANGELOG.md](CHANGELOG.md).

## License

[MIT](LICENSE) © 2026 Araham Abeddin. libvips itself is LGPL-2.1: linking to it dynamically (the
default with `libvips-dev`) is fine for open-source and commercial software alike.
