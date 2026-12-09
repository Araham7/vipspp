# vipspp

[![CI](https://img.shields.io/github/actions/workflow/status/Araham7/vipspp/ci.yml?branch=main&label=CI)](https://github.com/Araham7/vipspp/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

**The [sharp](https://sharp.pixelplumbing.com/) of C++.** Resize, crop and convert images
(JPEG, PNG, WebP, AVIF) in one line of C++20, powered by [libvips](https://www.libvips.org/), one of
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

### Formats

| Method     | Options                                            |
|------------|----------------------------------------------------|
| `jpeg()`   | `quality` 1–100 (80), `progressive`                |
| `png()`    | `compression` 0–9 (6), always lossless             |
| `webp()`   | `quality` (80), `lossless`, `effort` 0–6 (4)       |
| `avif()`   | `quality` (50), `lossless`, `effort` 0–9 (4)       |

Without a format call the output matches the input (GIF → PNG, HEIC → AVIF).

## Safe defaults for web servers

- **EXIF orientation applied**: phone photos come out the right way up (`LoadOptions::autoOrient`).
- **Metadata removed**: EXIF (camera, **GPS location**), XMP and IPTC are not copied to the output.
  Colours are converted to sRGB first so they still look right. `keepMetadata()` turns this off.
- **Decompression bombs refused**: images over `LoadOptions::maxPixels` (16383 x 16383 by default)
  are rejected from their header, before anything is decoded.
- **Untrusted loaders blocked**: libvips' loaders that are not meant for internet input (ImageMagick,
  MATLAB, ...) are switched off.
- **No operation cache**: memory use stays predictable under load (`vipspp::configure` to change).
- **Shrink-on-load**: when `resize()` comes first, JPEG and WebP are decoded directly at a smaller
  size (JPEG down to 1/8), so a big phone photo turned into a thumbnail costs a fraction of a full decode.

Errors throw `vipspp::Error`.

### Threads

All calls block (CPU work); libvips itself spreads one image over all cores. In an event-loop server
(Drogon, Express++) run them off the loop, for example with `express::offload`:

```cpp
auto out = co_await express::offload([bytes] {
    return vipspp::Image::load(bytes).resize(200, 200).webp().toBuffer();
});
```

Use one `Image` per thread; different threads can process different images at the same time.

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
