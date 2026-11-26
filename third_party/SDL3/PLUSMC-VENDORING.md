# Vendored SDL3

- **Upstream:** https://github.com/libsdl-org/SDL
- **Version:** `release-3.4.20` (source tarball, no patches applied)
- **Licence:** zlib — see `LICENSE.txt` in this directory.
- **Why here:** Phase 14B's native client needs a window, input and an audio
  device. The owner chose vendoring over a system package so the client builds
  the same way on macOS, Linux and Windows without a machine-specific install.
- **Trimmed from the tarball:** `test/`, `examples/`, `docs/`, `visualtest/`,
  `Xcode/`, `VisualC/`, `android-project/`, `.github/` and
  `build-scripts/renaming_symbols`. Nothing in `include/`, `src/`, `cmake/` or
  the top-level `CMakeLists.txt` was modified, so a future upgrade is a
  re-extract of the same release.

The build is wired in the top-level `CMakeLists.txt`: static only, no SDL tests,
examples or install rules, and `-DPLUSMC_CLIENT_WINDOW=OFF` still builds the
headless client without SDL.
