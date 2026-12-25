# Changelog

All notable changes to vipspp are listed here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project uses
[Semantic Versioning](https://semver.org/) (0.x: the API may still change between minor versions).

## [Unreleased]

## [0.7.1] - 2026-12-25 — faster linear-light scaling

### Changed
- `ResizeOptions::linear` on an 8-bit sRGB or grey JPEG without an ICC profile (most photos): the
  JPEG is decoded at 1/2, 1/4 or 1/8 where at least 2x of scaling is left for the linear-light step,
  and the linear values are kept as 16-bit numbers (a lookup table each way) instead of floats, with
  the same Lanczos3 resize. Against a linear-light reference it stays as accurate (SSIM 0.9591 vs
  0.9596, 16 crops) and it is about 1.2x to 2x faster. Cover crops with attention / entropy and any
  other picture keep libvips' own `thumbnail(linear)`.

## [0.7.0] - 2026-12-25 — more accurate pictures, when asked for

### Added
- `ResizeOptions::linear`: scale in linear light (libvips `thumbnail(linear)`). It averages light, not
  sRGB numbers, so small bright details and fine patterns keep their brightness and the result is
  closer to the real scene. Slower (about 1.5x on a 1920x1280 JPEG to 800x600), as the JPEG / WebP
  can't be shrunk while it is decoded. Works with every fit and crop.
- `WebpOptions::smartSubsample`: sharp RGB -> YUV conversion (libvips `smart_subsample`, libwebp
  sharp_yuv): truer colours at coloured edges and in small text (about 12% less colour error at the
  same file size in our test), about 5% bigger files and about 25% slower to encode.
- Both are off by default, so the fast path stays as it was.

## [0.6.1] - 2026-12-25 — fill crops keep the aspect ratio

### Fixed
- `resize(w, h)` with `Fit::Cover` and a position or focus point (and, since 0.6.0, the default
  `Position::Centre`) scaled the picture to `ceil(W * scale) x ceil(H * scale)` with a forced
  (stretching) resize, so one side came out up to a pixel too long: a 1000x872 picture in a 300x300 box
  became 345x300 (0.3% wider) before the box was cut. It now fits the side that decides the scale and
  lets the other follow, so both sides use one scale, as libvips' own `thumbnail(crop=centre)` does.
- The centre box is placed as libvips (and vipspp before 0.6.0) places it: with an odd margin the extra
  pixel goes to the right / bottom. A centre fill crop now gives the same pixels as
  `vips_thumbnail(crop=centre)` again (new test).

## [0.6.0] - 2026-12-25 — libvips threads for one image

### Added
- `Image::threads(n)`: libvips threads for this image's `toBuffer()` only (1..64; 0 = the global
  `concurrency()`; anything else throws `vipspp::Error`). It sets libvips' `concurrency` hint
  (`VIPS_META_CONCURRENCY`) on the image that is written, so the global setting stays as it is. A server
  can give an image all its cores when it is alone and 1 thread when many renders run at once, so
  the threads never fight over the cores. Several threads still need the fixed libvips
  (`libvipsThreadpoolFixed()`). Older libvips ignore the hint (the global setting is used).

### Changed
- `resize(w, h)` with `Fit::Cover` and the default `Position::Centre` scales the image to cover the box
  and cuts the box out first, as the other positions already did, and keeps only the box in memory.
  libvips' `thumbnail(crop=centre)` made the whole scaled image in memory and then cut it: for a box
  with another shape than the photo (1400x150 from 1920x1280) that was up to 6x the pixels. Same size and
  centre (the cut may sit one pixel off where the overhang is odd); the Image can still be written twice
  and from several threads at once. imagepp's cache-miss test (fill crops of random sizes): see imagepp
  0.28.0.

## [0.5.0] - 2026-12-25 — Several libvips threads per image, on the fixed libvips

The libvips threadpool race behind 0.4.1 is fixed in https://github.com/Araham7/libvips/tree/fix-threadpool-stop-race
(reported upstream as libvips/libvips#5430, pull request #5431, not merged yet). On that libvips,
vipspp can safely run several libvips threads per image. **The default stays 1 thread**, on every
libvips: you switch it on.

### Added
- `scripts/build-fixed-libvips.sh [PREFIX]`: builds libheif 1.23.7 and the fixed libvips (fork commit
  `08f17c3` = libvips master `e5f525e`, 8.19.1, + the fix) and installs them. It stops if the fix is not
  in the source, and marks the libvips it installs (`threadpool_fix=1` in `vips.pc`). `LIBVIPS_REF`,
  `LIBVIPS_BUILDTYPE` (`debug` keeps libvips' asserts), `LIBHEIF=0` (use the system libheif).
  libheif: libvips 8.18.6+ treats HEIC / AVIF input as untrusted with libheif older than 1.23.2, and
  vipspp blocks untrusted loaders, so with Ubuntu's libheif 1.17.6 HEIC and AVIF would not load.
- `vipspp::libvipsThreadpoolFixed()`: true when vipspp was built on that libvips (CMake reads the
  mark; `-DVIPSPP_LIBVIPS_THREADPOOL_FIX=ON` says so by hand).
- `vipspp::concurrency()`: libvips threads per image right now.
- `Config::concurrency = -1`: one libvips thread per CPU core. Values below -1 throw `vipspp::Error`.
- README "Multi-threaded libvips": why the fork is needed, how to build it, a Mermaid diagram.

### Fixed
- Animations enlarged and cropped to fill (e.g. a 48x32 GIF to `resize(64, 64)`) failed on libvips
  8.18+ with "smartcrop: bad extract area": each frame still carried the whole strip's `page-height`
  and `n-pages`, which newer `thumbnail_image()` reads. Frames are now plain single images while they
  are worked on. (Ubuntu's 8.15.1 was not affected.) Regression test.

### Tests
- `vipspp_multithread_test` (`-DVIPSPP_TEST_MULTITHREAD=ON`, on by default on the fixed libvips):
  8 libvips threads per image, the fuzzer's corrupt GIF loaded 2,400 times from 8 application threads
  (`VIPSPP_MT_ROUNDS`), normal renders must match the 1-thread result, `-1` and bad values checked.
  Measured on a 4-core machine, debug builds of libvips (asserts on), 20 runs each:
  libvips master `e5f525e` without the fix: 2 of 20 runs aborted with `(!pool->stop)`;
  the fork with the fix: 0 of 20.
- CI job "Multi-threaded on the fixed libvips": builds libheif + the fork as a debug build (cached), then
  every test plus the multi-threaded one. The other jobs stay on Ubuntu's libvips 8.15.1 with 1 thread.

### Measured (4 cores, release build of the fork)
- One 6000x4000 JPEG to a 1600x1200 sharpened WebP: 415 ms with 1 thread, 335 ms with 2, 316 ms with 4.
- In imagepp (see its README): one render at a time 42 → 29-31 ms; at full load the same ~80 renders/s.

## [0.4.1] - 2026-12-15

### Fixed
- A corrupt image could abort the whole process (not throw) with
  `VIPS:ERROR:threadpool.c:296:vips_worker_allocate: assertion failed: (!pool->stop)`. Found by the CI
  fuzzer (it failed now and then since 0.3.0) and reproduced locally: with 8 worker threads per image a
  fuzzed GIF hit it within minutes; with 1 worker, 20 000 runs and a 6-minute fuzz run never did.
  Cause: a race inside libvips' threadpool (present in 8.15.1 and still in libvips master as of
  2026-12): when one worker fails on bad data, the main thread sets the pool's `stop` flag without the
  allocate lock while another worker, already past its own check, asserts that `stop` is false. It is
  not a vipspp bug and cannot be caught (`g_assert` aborts).
  Workaround: vipspp now runs **1 worker thread per image operation** by default (`vips_concurrency_set(1)`
  at start-up, unless `$VIPS_CONCURRENCY` is set or `configure({.concurrency = N})` is called). With one
  worker the race cannot happen. Servers get their parallelism from many requests at once (imagepp's
  TRANSFORM_CONCURRENCY), so throughput is unchanged; one large image alone takes a little longer
  (measured on a 2-core runner: 2352x1568 JPEG → 800 px WebP + a blur, 163 ms with 1 thread, 186 ms
  with 2 — no loss there).
- `Config::concurrency`: 0 now means "keep the vipspp default (1)"; it used to mean "number of cores".
  Raise it only for trusted input.

### Tests
- `tests/fixtures/fuzz-threadpool-race.gif` (the fuzzer's input) is replayed 1200 times from 8
  application threads in `vipspp_thread_test` (also under ThreadSanitizer in CI): it must only ever
  throw `vipspp::Error`. The fuzz job keeps uploading any crash input as a CI artifact.

## [0.4.0] - 2026-12-15

### Added
- `LoadOptions::page` (0-based): load one frame of an animated GIF / WebP or one page of a PDF; with
  `allPages`, that page and every later one. Shrink-on-load keeps working for the chosen page.
- PDF input (libvips' poppler loader), off by default and switched on in two places: the process with
  `configure({.allowPdf = true})` (unblocks only the PDF loader; every other "untrusted" loader stays
  blocked) and each load with `LoadOptions::allowPdf`. `LoadOptions::dpi` (1..1200, default 72) sets
  the page resolution. `Info::format` is `"pdf"`, `Info::pages` the page count, width / height the page
  size at the requested dpi.
- `metadata(bytes, LoadOptions)` (page, dpi, allowPdf); `analysisPixels` honours `page` and PDFs.
- `Info::delays` (milliseconds per frame) and `Info::loop` for animations.

### Fixed
- `pages()` with `allPages` counts the frames actually loaded (from `page` on), not the file's total.
- `overlay()` / `watermark(logo)` on an animation: a resized (read-once) layer is decoded to memory
  first, since it is composited once per frame ("out of order read" before).

## [0.3.2] - 2026-12-15

### Fixed
- `pixelate(block, mask)` and `blurMasked(sigma, mask)` read the Mask's pixels lazily: when the Mask
  was destroyed (or changed) before `toBuffer()`, the result used freed memory, giving partly
  pixelated / blurred results (heap use-after-free, found while adding face pixelation to imagepp).
  `copy_memory()` doesn't copy an image that is already in memory; the mask is now copied with
  `new_from_memory_copy`. Regression test.

## [0.3.1] - 2026-12-13

### Fixed
- `overlay()` and `watermark(logo)` read the layer lazily from the layer Image's bytes; when that
  Image was destroyed before `toBuffer()` (e.g. `img.watermark(Image::load(bytes))`) the result was
  corrupt or the read failed (heap use-after-free, found while adding URL watermarks to imagepp).
  The base image now keeps the layer's source alive, copies included. Regression test runs under ASan.
- `TextOptions::widthPercent` (and text watermarks' `sizePercent`) only ever shrank the text: short
  text stayed small. The text is now drawn at the size that makes it that wide (one line), within
  the image height.

## [0.3.0] - 2026-12-13

### Added
- **Watermarks**, only when asked: `watermark(logo, WatermarkOptions)` and `watermark(text, ...)`
  (corner, size and margin in % of the width, opacity, tiling, angle, blend, font, colour, shadow).
- `overlay(image, OverlayOptions)` (9 gravities, x/y offset, opacity, Over / Multiply / Screen,
  tiling, `widthPercent`) and `text(string, TextOptions)` (font, size or `widthPercent`, colour,
  opacity, gravity, offset, outline, shadow; escaped unless `markup = true`).
- `blurMasked()` with `Mask` (`ellipse`, `rect`, `fromGray`, `invert`).
- Effects: `sharpen`, `brightness`, `contrast`, `saturation`, `hue`, `gamma`, `negate`, `sepia`,
  `tint`, `autoContrast`, `vignette`, `pixelate` (whole image or masked), `median`.
- Geometry: `rotate(degrees, background)` for any angle, `trim()`, `extend()`, `Fit::Limit`,
  `Fit::MinimumFit`, `Fit::LimitFill`, `ResizeOptions::blurredBackground` for `Contain`.
- Output: `gif()`, `tiff()`, `toFile()`; input: `Image::loadFile()` (streams from disk).
- `LoadOptions::allPages`: every frame of an animated GIF / WebP is processed and WebP / GIF output
  stays animated (delays and loop kept). `Image::pages()`.
- `LoadOptions::timeoutMs`, `Deadline`, `toBuffer(Deadline)`: slow work stops with
  `Error("vipspp: timed out")`.
- `MetadataKeep` and `keepMetadata(MetadataKeep)`: keep the ICC profile, EXIF, XMP or only the
  copyright; kept EXIF reports the image upright after auto-orientation.
- `parseColor`: `rgb()`, `rgba()`, `hsl()`, `hsla()`, all CSS named colours, any case.
- Tests: 209 checks (alpha, greyscale, 16-bit and rotated-EXIF inputs), an 8-thread x 200 test
  under ThreadSanitizer, ASan + UBSan, and a libFuzzer target in CI.

### Changed (behaviour)
- `Image b = a;` now makes an **independent copy** (before, both shared one pipeline).
- `width()`, `height()` and `toBuffer()` no longer change the image; they are safe to call on one
  image from several threads.
- `LoadOptions::maxPixels = 0` is now an **error** (it silently switched the limit off); use
  `LoadOptions::unlimited = true`.
- `Format` gained `Gif` and `Tiff`; `formatFromString("gif" / "tif" / "tiff")` now returns them.
- With `allPages`, an animated GIF is written as GIF by default (before: PNG of the first frame).
- `parseColor` ignores case and spaces ("Black" was refused).
- `Image::initials` takes 1–4 characters (Unicode code points); longer text is refused (the docs
  said 2 letters while the code took 64 bytes).
- `metadata()` reads the header straight from your bytes (no copy).

### Not done
- Subject segmentation (finding the person for a background blur): the caller supplies the mask,
  e.g. from imagepp's own detector; vipspp stays free of ML / OpenCV.

## [0.2.0] - 2026-12-09

### Added
- `Fit::Contain` (pad to the box with `ResizeOptions::background`), edge / corner positions
  (`North` ... `NorthWest`) and `ResizeOptions::focus` for `Cover` crops around any point.
- `round()` (radius or `RoundMax`, antialiased), `border()` (follows the rounding), `crop()`,
  `blur()`, `grayscale()`, `background()` for JPEG flattening.
- `Image::create()`, `Image::initials()` (text avatars, markup escaped), `analysisPixels()`,
  `Color` + `parseColor()`.
- 26 more tests (92).

## [0.1.1] - 2026-12-09

### Fixed
- Text comments and XMP no longer leak into outputs: libvips 8.15's PNG writer copied
  `png-comment-*` fields even with `keep=NONE`. All private fields (comments, EXIF, XMP, IPTC,
  Photoshop, thumbnails) are now removed before saving unless `keepMetadata()` is used.

### Added
- Test fixtures `comment.png` / `comment.jpg` and tests for every output format.

## [0.1.0] - 2026-12-09

### Added
- `Image::load` with `LoadOptions` (`maxPixels`, `autoOrient`), `metadata()` (header only).
- `resize(width, height, {fit, position, withoutEnlargement})`: `Cover`, `Inside`, `Fill`;
  `Centre`, `Attention`, `Entropy` crops; shrink-on-load when resize comes first.
- `rotate`, `flip`, `flop`.
- Output: `jpeg`, `png`, `webp`, `avif`, `toFormat`; `supports(Format)`; `mimeType`, `extension`,
  `formatFromString`, `toString`.
- Metadata removed by default (after converting to sRGB), `keepMetadata()`.
- Untrusted libvips loaders blocked, operation cache off; `configure()` for concurrency and cache.
- CMake package `vipspp::vipspp`, example `vipspp-resize`, 58 tests.

[Unreleased]: https://github.com/Araham7/vipspp/compare/v0.1.0...HEAD
[0.1.0]: https://github.com/Araham7/vipspp/releases/tag/v0.1.0
