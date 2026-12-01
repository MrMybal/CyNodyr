# Toolchains

CyNodyr needs no toolchain file of its own: it builds with the toolchain that built the CyTransport,
CySkalyr and CySokl installs it links against.

- **Windows / Linux / macOS**: the host compiler (MSVC 19.3x, GCC 11+, Clang 14+), C++20.
- **Android**: the NDK's own `build/cmake/android.toolchain.cmake`, selected by the `android-arm64`
  preset or by `scripts/build_android.py`. `CMAKE_FIND_ROOT_PATH` must list the CyTransport, CySkalyr
  and CySokl installs built for the same ABI (the static CySokl: one copy per process).

Put a project-specific toolchain file here only if a target platform needs one.
