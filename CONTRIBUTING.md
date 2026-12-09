# Contributing to vipspp

Thanks for helping! Bug reports, ideas and pull requests are welcome.

## Reporting a bug

Open an issue with the code you ran, the image if you can share it (or how to make one), what you
expected and what happened, plus your OS and libvips version (`vips --version`).

A way to crash vipspp or make it use unbounded memory with a crafted image is a **security problem**:
please report it privately through the email on the maintainer's GitHub profile, not as a public issue.

## Development

```bash
sudo apt install build-essential cmake pkg-config libvips-dev libheif-plugin-aomenc
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug && cmake --build build -j
ctest --test-dir build --output-on-failure
```

Test images live in `tests/fixtures`; `tests/fixtures/make_fixtures.py` (Pillow) re-creates them.

## Pull requests

1. Branch from `main`, keep one topic per PR.
2. Add tests for new behaviour; `ctest` must pass with no new compiler warnings.
3. Keep the sharp-style API: chainable methods, option structs with sensible defaults.
4. Safe by default: anything that reads untrusted images must keep the pixel limit, metadata
   stripping and blocked loaders working.
5. Update `README.md` and add a line under `[Unreleased]` in `CHANGELOG.md`.
6. Commit messages like `feat: add blur()`, `fix: keep alpha in AVIF`, `docs: ...`.

## Code style

C++20, 4-space indentation, lines up to ~120 characters, everything in `namespace vipspp`.
libvips exceptions never leak out: wrap calls so they become `vipspp::Error`.

## License

By contributing you agree that your contributions are licensed under the [MIT License](LICENSE).
