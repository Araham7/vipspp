# Changelog

All notable changes to vipspp are listed here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project uses
[Semantic Versioning](https://semver.org/) (0.x: the API may still change between minor versions).

## [Unreleased]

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
