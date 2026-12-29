# Building and Development

This guide covers building `obs-dpdfnet` from source, running tests and benchmarks, and using custom ONNX models.

CI requests pinned ONNX Runtime binaries from Microsoft's GitHub releases, falls back to npmmirror if the download fails, and verifies the same SHA-256 before extraction. The [ONNX Runtime 1.32.0 source archive](https://github.com/orienw/obs-dpdfnet/releases/download/third-party-sources/onnxruntime-1.32.0-fab30a46.tar.gz) matches the bundled runtime. All pinned third-party sources are listed in [THIRD_PARTY.md](THIRD_PARTY.md).

To package a release, configure the build from a Git checkout. The packaging scripts use its tag or commit for the plugin source link in `INSTALL.txt`.

## Optional Ceva inference

The Linux and macOS examples below enable Ceva with `-DDPDFNET_ENABLE_CEVA=ON`. Omit the option for an ONNX Runtime-only build. On Linux x86-64, Linux AArch64, and Apple silicon macOS, CMake downloads and verifies the pinned source archive and both weight files, then links the backend into the plugin.

The [preserved Ceva source archive](https://github.com/orienw/obs-dpdfnet/releases/download/third-party-sources/ceva-dpdfnet-8f26a6e.tar.gz) contains the C code and weights from [ceva-ip/DPDFNet at 8f26a6e](https://github.com/ceva-ip/DPDFNet/tree/8f26a6edbd0199778c19af83ac91672b4ed48ed6). Extract it with `tar -xzf ceva-dpdfnet-8f26a6e.tar.gz`. Pass `-DFETCHCONTENT_SOURCE_DIR_CEVA_UPSTREAM=` with the full path to the extracted directory containing `optimized_inference/`, here or in the Windows DLL build below.

ARM64 builds use the SIMDe headers required by libobs. The ARM integer kernels use native NEON dot products. Linux checks for the dot product extension at runtime. All Apple silicon Macs support it.

On Windows and Linux x64, Ceva requires AVX2 and FMA. CMake checks the toolchain separately for AVX-VNNI, AVX-512 VNNI and AVX-512F. Ceva selects each optimization at model creation when both the build and CPU support it. AVX-512 VNNI packs the 64 × 192 GRU weights in groups of 16 outputs and runs the 64 × 64 pointwise convolutions across 16 frequency bins at a time. The other integer projections can still use AVX-VNNI. AVX-512F handles the GRU gates and layer normalization, preserving the order of the double-precision sums. Both bundled models keep AVX2 fallbacks.

On Windows x64, build the C DLL with [LLVM-MinGW](https://github.com/mstorsjo/llvm-mingw), CMake and Ninja. Put LLVM-MinGW's `bin` on PATH first. The plugin itself builds with MSVC.

```powershell
cmake -S cmake/ceva -B build/ceva -G Ninja -DCMAKE_C_COMPILER=x86_64-w64-mingw32-clang -DCMAKE_BUILD_TYPE=Release
cmake --build build/ceva
cmake --install build/ceva --prefix "$PWD/build/ceva-sdk"
```

Then configure the plugin with `-DDPDFNET_ENABLE_CEVA=ON` and `"-DDPDFNET_CEVA_SDK=$PWD\build\ceva-sdk"`. The DLL contains both models' weights and installs alongside the plugin.

The Windows x64 and Apple silicon release workflows include Ceva. **Faster processing** starts on and selects Ceva W7A8. Turning it off selects ONNX Runtime FP32. Custom models, builds without Ceva, and CPUs without the required instructions use FP32 and do not show the setting. **Show details** names the backend and lists the CPU optimizations selected by Ceva. Compare `dpdfnet-processor-benchmark --ceva8 48000` with the same command using the bundled DPDFNet8 ONNX path. Use `--ceva2` for DPDFNet2. Distribution terms for native-enabled builds are in [THIRD_PARTY.md](THIRD_PARTY.md).

## CMake builds

**Requirements:**
- CMake 3.24+
- C++17 compiler
- OBS Studio 30+ development files with `libobsConfig.cmake`
- An ONNX Runtime package
- KissFFT is fetched automatically at configure time unless `DPDFNET_FETCH_KISSFFT=OFF`.

Restart OBS after installing.

### Windows (x64)

Requires Visual Studio with the C++ tools and the ONNX Runtime `win-x64` package. [scripts/dependency-versions.ps1](scripts/dependency-versions.ps1) has the pinned version and its SHA-256.

OBS does not publish development files for Windows, so `cmake/windows` stands in for its CMake package by reading headers from an OBS source tree and making an import library from an installed OBS. Check out the OBS source tree for the oldest OBS the plugin should load into. The installed OBS can be that version or a later one.

```powershell
cmake -S . -B build -A x64 `
  "-Dlibobs_DIR=$PWD\cmake\windows" `
  "-DOBS_SOURCE_DIR=C:\path\to\obs-studio" `
  "-DOBS_INSTALL_DIR=C:\Program Files\obs-studio" `
  "-DONNXRUNTIME_ROOT=C:\path\to\onnxruntime"
cmake --build build --config Release
cmake --install build --config Release --prefix "$env:ProgramData\obs-studio\plugins"
```

The default install layout targets OBS 32. For a direct install on OBS 33 or later, configure with `-DDPDFNET_PLUGIN_DESTINATION=obs-dpdfnet` to place the DLLs next to `data`.

To build both Windows release downloads, keep the default destinations and run `.\scripts\release-windows.ps1 build` with [Inno Setup 7](https://jrsoftware.org/inno-setup/) on PATH, or pass `-Iscc` with the path to `ISCC.exe`. CI pins the x64 compiler to 7.1.1. The ZIP keeps the OBS 32 layout. The installer reads the registered `obs64.exe` version and selects the matching layout at install time.

To add an installer to an existing release, run the Windows workflow on `main` while `VERSION` matches that release. Supply the published Windows ZIP's SHA-256 as `published_zip_sha256`. The workflow checks the download, packages its original files, and tests the installed files against that ZIP. It leaves the release unchanged.

### Linux

Requires the ONNX Runtime `linux-x64` or `linux-aarch64` package and, for OBS 32 or later, SIMDe headers (`simde` on Arch, `libsimde-dev` on Debian and Ubuntu). [scripts/dependency-versions.ps1](scripts/dependency-versions.ps1) has the ONNX Runtime version. These steps are for OBS from a distro package or your own build. The Flatpak does not load plugins from these folders.

Install `patchelf` first so the bundled ONNX Runtime gets a private soname (see [ONNX Runtime library naming](#onnx-runtime-library-naming)). Point `libobs_DIR` at an OBS build tree if your distro package does not ship CMake files.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -Dlibobs_DIR=/usr/lib/cmake/libobs \
  -DONNXRUNTIME_ROOT="/path/to/onnxruntime" \
  -DDPDFNET_ENABLE_CEVA=ON \
  -DDPDFNET_PLUGIN_DESTINATION=bin/64bit \
  -DDPDFNET_DATA_DESTINATION=data
cmake --build build
cmake --install build --prefix ~/.config/obs-studio/plugins/obs-dpdfnet
```

This is the layout for OBS 32 and earlier. OBS 33 still loads it but treats it as legacy. For OBS 33 or later, configure with `-DDPDFNET_PLUGIN_DESTINATION=obs-dpdfnet -DDPDFNET_DATA_DESTINATION=obs-dpdfnet/data` instead and install with `--prefix ~/.local/share/obs-studio/plugins`. Keep only one of the two copies.

### macOS (Apple silicon)

Requires SIMDe headers (`brew install simde`) and the ONNX Runtime `osx-arm64` package.

OBS does not publish development files for macOS, so `cmake/macos` stands in for its CMake package by reading headers from an OBS source tree and linking `libobs` from `OBS.app`. Check out the OBS source tree matching that app version; the resulting plugin loads into that OBS version and later ones.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=14.0 \
  -DDPDFNET_ENABLE_CEVA=ON \
  -Dlibobs_DIR="$PWD/cmake/macos" \
  -DOBS_SOURCE_DIR="/path/to/obs-studio" \
  -DOBS_APP=/Applications/OBS.app \
  -DONNXRUNTIME_ROOT="/path/to/onnxruntime"
cmake --build build
cmake --install build --prefix ~/Library/Application\ Support/obs-studio/plugins
```

### CMake options

| Option | Default | Description |
| --- | --- | --- |
| `DPDFNET_FETCH_KISSFFT` | `ON` | Fetch KissFFT at configure time. |
| `DPDFNET_ENABLE_CEVA` | `OFF` | Include Ceva W7A8 on Linux x86-64 or AArch64, Windows x64, or Apple silicon macOS. The filter uses it by default when available. |
| `DPDFNET_PLUGIN_DESTINATION` | `obs-plugins/64bit` (`obs-dpdfnet/bin/64bit` on Windows, `obs-dpdfnet.plugin/Contents/MacOS` on macOS) | Install destination for the plugin binary. |
| `DPDFNET_DATA_DESTINATION` | `data/obs-plugins/obs-dpdfnet` (`obs-dpdfnet/data` on Windows, `obs-dpdfnet.plugin/Contents/Resources` on macOS) | Install destination for plugin data files. |
| `DPDFNET_COPY_RUNTIME_DEPENDENCIES` | `ON` | Copy ONNX Runtime shared libraries next to built targets. |
| `DPDFNET_INSTALL_RUNTIME_DEPENDENCIES` | `ON` | Install ONNX Runtime shared libraries alongside the plugin. |
| `DPDFNET_BUILD_TESTS` | `OFF` | Register processor, model contract, libobs lifecycle, and installed-plugin tests with CTest. |
| `DPDFNET_BUILD_MODEL_SMOKE` | `OFF` | Build the standalone model smoke tool. |
| `DPDFNET_BUILD_STREAM_DUMP` | `OFF` | Build the standalone stream parity dumper. |
| `DPDFNET_BUILD_PROCESSOR_BENCHMARK` | `OFF` | Build the processor timing benchmark. |
| `DPDFNET_BUILD_QUALITY_BENCHMARK` | `OFF` | Build the local perceptual quality benchmark. |
| `DPDFNET_WARNINGS_AS_ERRORS` | `OFF` | Treat compiler warnings in this project's own code as errors (matches CI). |

### ONNX Runtime library naming

By default, ONNX Runtime is copied next to built targets and installed with the plugin. The plugin's copy gets a private name so it cannot clash with another OBS plugin's ONNX Runtime.

- **Linux and macOS:** The build renames the library to `libonnxruntime_dpdfnet` (via `patchelf` on Linux, `install_name_tool` + ad-hoc `codesign` on macOS).
- **Windows:** The build copies the library to `onnxruntime_dpdfnet.dll` and links the plugin through an import library made for that name.

## Tests and benchmarks

### Automated tests

Configure with `-DDPDFNET_BUILD_TESTS=ON`, build, and run `ctest --test-dir build`. On Windows add `-C Release`.

The test suite covers both bundled models, malformed model contracts, variable packet sizes, resampling, bypass transitions, timestamp jumps, failure circuit breakers, realtime overload pause/retry, filter lifecycle against real `libobs`, and loading the installed plugin from the build tree the way OBS does.

For a processor change, build just its test executable. From the repository root you can select cases by a case-sensitive part of their name. A filter that matches nothing fails.

```bash
cmake --build build --target obs-dpdfnet-tests
build/obs-dpdfnet-tests models/dpdfnet8_48khz_hr.onnx models/dpdfnet2_48khz_hr.onnx \
  tests/fixtures/model-contract "packet size transitions"
```

Run `ctest --test-dir build -R '^processor$' --output-on-failure` for all processor cases. On headless Linux the full suite needs an X display for libobs (`xvfb-run -a ctest --test-dir build --output-on-failure`) and unprivileged user namespaces for the offline telemetry test.

### Processor timing benchmark

Configure with `-DDPDFNET_BUILD_PROCESSOR_BENCHMARK=ON`. `dpdfnet-processor-benchmark` takes a bundled model's path and the OBS sample rate and reports how long each 10 ms packet took on ONNX Runtime FP32. Pass `--ceva8` or `--ceva2` in place of the path to measure Ceva W7A8. On Windows include the OBS runtime's `bin/64bit` directory on `PATH`.

```bash
build/dpdfnet-processor-benchmark models/dpdfnet8_48khz_hr.onnx 48000
build/dpdfnet-processor-benchmark --ceva8 48000
```

Live callback timing is available directly in the filter's diagnostics panel.

### Perceptual quality benchmark

Automated tests catch numerical and stream regressions, not perceived audio quality. To evaluate quality, configure with `-DDPDFNET_BUILD_QUALITY_BENCHMARK=ON` and run `dpdfnet-quality-benchmark` on mono 48 kHz clean-speech and noise WAV files. The arguments are the model, the clean WAV, the noise WAV, the SNR in dB, and the output directory.

```bash
build/dpdfnet-quality-benchmark models/dpdfnet8_48khz_hr.onnx clean.wav fan.wav 10 results/fp32
build/dpdfnet-quality-benchmark --ceva8 clean.wav fan.wav 10 results/ceva
```

It writes listening WAVs to the output directory and prints SI-SDR, noise attenuation, level, and clipping. Compare against a baseline from the same corpus and listen before trusting a number.

`--ceva8` and `--ceva2` measure Ceva W7A8 in place of ONNX Runtime FP32. The report names the backend, and the tool exits with 77 where Ceva is unavailable. On Windows include the OBS runtime's `bin/64bit` directory on `PATH`.

## Models

[models/](models/) contains the bundled FP32 models derived from Ceva's 48 kHz ONNX exports. The plugin keeps frequency bins and channels in one layout across adjacent DPRNN blocks. The trained weights are preserved. [models/manifest.json](models/manifest.json) identifies the Hugging Face revision, upstream file and digest (`upstreamSha256`), and bundled digest (`sha256`).

- `dpdfnet8_48khz_hr.onnx` is the default. It offers the best quality and uses more CPU.
- `dpdfnet2_48khz_hr.onnx` uses less CPU.

To reproduce a bundled model, install `onnx==1.21.0` in a Python environment and pass the pinned upstream file to the converter:

```bash
python scripts/optimize-model.py upstream/dpdfnet8_48khz_hr.onnx models/dpdfnet8_48khz_hr.onnx
```

Release builds compare the original and bundled models on a pinned Ceva noisy-speech recording, check audio and recurrent-state snapshots byte for byte, and report median and p99 processor timing. To run the same check locally, build the stream dump and processor benchmark and run `python tests/compare-bundled-models.py <binary-directory> <work-directory> --regenerate`. On Windows include the OBS runtime's `bin/64bit` directory on `PATH`.

### Custom models

A custom ONNX model must:

- Expose the DPDFNet two-input, two-output `float32` tensor contract.
- Declare integer `output_delay_hops` metadata from `0` to `16` (the model's spectral output delay, excluding STFT buffering and resampling).
- Use an `n_fft` with no prime factor above 5, such as 960 or 1024. Other sizes make the FFT allocate memory on the audio thread.

Models that violate the contract, or whose warm-up output on silence is non-finite or far too loud, are rejected, and the currently active model remains loaded.
