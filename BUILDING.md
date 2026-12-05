# Building and Development

This guide covers building `obs-dpdfnet` from source, running tests and benchmarks, and using custom ONNX models.

CI and the Windows scripts download pinned ONNX Runtime archives from Microsoft's GitHub releases. If the download fails, they try npmmirror and verify the archive against the same SHA-256 before extracting it.

## Windows (PowerShell scripts)

From PowerShell in the repository root:

```powershell
.\scripts\build-windows-msvc.ps1
.\scripts\test-windows.ps1
.\scripts\install-windows.ps1 -BuildDir .\build\msvc
```

The scripts download build inputs into `third_party/`, build into `build/`, and install into `%ProgramData%\obs-studio\plugins\obs-dpdfnet`. Restart OBS afterwards.

## Optional Ceva inference

The Linux and macOS examples below enable Ceva with `-DDPDFNET_ENABLE_CEVA=ON`. Omit the option for an ONNX Runtime-only build. On Linux x86-64, Linux AArch64, and Apple silicon macOS, CMake downloads and verifies the pinned source archive and both weight files, then links the backend into the plugin. Releases that include Ceva carry the same archive as `obs-dpdfnet-<version>-ceva-source.tar.gz`. To build from a copy, extract it and pass `-DFETCHCONTENT_SOURCE_DIR_CEVA_UPSTREAM=` with the full path of the `DPDFNet-<commit>` directory it contains, here or to the Windows DLL build below. ARM64 builds use the SIMDe headers required by libobs. The ARM integer kernels use native NEON dot products. Linux checks for the dot product extension at runtime. All Apple silicon Macs support it. On x64 the runtime checks for AVX2 and FMA.

On Windows x64, build the C DLL with [LLVM-MinGW](https://github.com/mstorsjo/llvm-mingw), CMake and Ninja. Put LLVM-MinGW's `bin` on PATH first. The plugin itself still builds with MSVC.

```powershell
cmake -S cmake/ceva -B build/ceva -G Ninja -DCMAKE_C_COMPILER=x86_64-w64-mingw32-clang -DCMAKE_BUILD_TYPE=Release
cmake --build build/ceva
cmake --install build/ceva --prefix "$PWD/build/ceva-sdk"
.\scripts\build-windows-msvc.ps1 -CevaSdk "$PWD/build/ceva-sdk"
```

For a Windows CMake plugin build, pass `-DDPDFNET_ENABLE_CEVA=ON` and `-DDPDFNET_CEVA_SDK=<installed SDK>`. The DLL contains both models' weights. The Windows installer copies it alongside the plugin when the plugin imports it. Use the same `-CevaSdk` option when staging a native-enabled Windows release, including with `-SkipBuild`.

The Windows x64 and Apple silicon release workflows include Ceva. **Faster processing** starts on and selects Ceva W7A8. Turning it off selects ONNX Runtime FP32. Custom models, builds without Ceva, and CPUs without the required instructions use FP32 and do not show the setting. **Show details** names the backend in use. Compare `dpdfnet-processor-benchmark --ceva8 48000` with the same command using the bundled DPDFNet8 ONNX path. Use `--ceva2` for DPDFNet2. Distribution terms for native-enabled builds are in [THIRD_PARTY.md](THIRD_PARTY.md).

## Manual CMake builds

Use CMake directly for Linux, macOS, custom OBS builds, or contributor workflows.

**Requirements:**
- CMake 3.24+
- C++17 compiler
- OBS Studio 30+ development files with `libobsConfig.cmake`
- An ONNX Runtime package
- KissFFT is fetched automatically at configure time unless `DPDFNET_FETCH_KISSFFT=OFF`.

Restart OBS after installing.

### Windows

Extract ONNX Runtime's `onnxruntime-win-x64-<version>.zip` so that `third_party\onnxruntime\include` exists. [scripts/dependency-versions.ps1](scripts/dependency-versions.ps1) has the pinned version and its SHA-256.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 `
  -Dlibobs_DIR="C:\path\to\obs-studio\build_x64\libobs" `
  -DONNXRUNTIME_ROOT="$PWD\third_party\onnxruntime"
cmake --build build --config Release
.\scripts\install-windows.ps1 -BuildDir .\build
```

### Linux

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
| `DPDFNET_PLUGIN_DESTINATION` | `obs-plugins/64bit` (`obs-dpdfnet.plugin/Contents/MacOS` on macOS) | Install destination for the plugin binary. |
| `DPDFNET_DATA_DESTINATION` | `data/obs-plugins/obs-dpdfnet` (`obs-dpdfnet.plugin/Contents/Resources` on macOS) | Install destination for plugin data files. |
| `DPDFNET_COPY_RUNTIME_DEPENDENCIES` | `ON` | Copy ONNX Runtime shared libraries next to built targets. |
| `DPDFNET_INSTALL_RUNTIME_DEPENDENCIES` | `ON` | Install ONNX Runtime shared libraries alongside the plugin. |
| `DPDFNET_BUILD_TESTS` | `OFF` | Register processor, model contract, libobs lifecycle, and installed-plugin tests with CTest. |
| `DPDFNET_BUILD_MODEL_SMOKE` | `OFF` | Build the standalone model smoke tool. |
| `DPDFNET_BUILD_STREAM_DUMP` | `OFF` | Build the standalone stream parity dumper. |
| `DPDFNET_BUILD_PROCESSOR_BENCHMARK` | `OFF` | Build the processor timing benchmark. |
| `DPDFNET_BUILD_QUALITY_BENCHMARK` | `OFF` | Build the local perceptual quality benchmark. |
| `DPDFNET_WARNINGS_AS_ERRORS` | `OFF` | Treat compiler warnings in this project's own code as errors (matches CI). |

### ONNX Runtime library naming

By default, ONNX Runtime is copied next to built targets and installed with the plugin.

- **Linux and macOS:** The build renames the bundled library to `libonnxruntime_dpdfnet` (via `patchelf` on Linux, `install_name_tool` + ad-hoc `codesign` on macOS) so it cannot clash with another OBS plugin's ONNX Runtime.
- **Windows:** A raw CMake install keeps the stock `onnxruntime.dll` name, which can clash with other plugins. When sharing Windows builds, use the PowerShell scripts, which rename it.

## Tests and benchmarks

### Automated tests

- **Linux and macOS:** Configure with `-DDPDFNET_BUILD_TESTS=ON`, build, and run `ctest --test-dir build`.
- **Windows:** Requires Python 3 for WAV input validation. Run:

  ```powershell
  .\scripts\build-windows-msvc.ps1
  .\scripts\test-windows.ps1
  ```

The test suite covers both bundled models, malformed model contracts, variable packet sizes, resampling, bypass transitions, timestamp jumps, failure circuit breakers, realtime overload pause/retry, filter lifecycle against real `libobs`, and loading the installed plugin from the build tree the way OBS does.

### Processor timing benchmark

The Windows script measures both models at 44.1, 48, and 96 kHz and writes the report to `build\processor-benchmark.txt`. Native-enabled builds include timings for both ONNX Runtime FP32 and Ceva W7A8 on supported CPUs.

```powershell
.\scripts\benchmark-windows.ps1
```

Live callback timing is available directly in the filter's diagnostics panel.

### Perceptual quality benchmark

Automated tests catch numerical and stream regressions, not perceived audio quality. To evaluate quality, build from a clean committed tree, place mono 48 kHz clean-speech and noise WAV files under `build\quality-corpus\`, and run:

```powershell
.\scripts\quality-benchmark-windows.ps1 `
  -CaseName re20-fan-01 `
  -CleanWav .\build\quality-corpus\clean.wav `
  -NoiseWav .\build\quality-corpus\fan.wav
```

Results are written per case under `build\quality-results\`, including listening WAVs and a report of SI-SDR, noise attenuation, level, clipping, and provenance. Existing results are preserved unless you pass `-Overwrite`. Compare against a baseline from the same corpus and listen before trusting a number.

The script measures ONNX Runtime FP32. To compare it with Ceva, run `dpdfnet-quality-benchmark` from the build output directory on the same files, with an output directory for each. The arguments are the model, the clean WAV, the noise WAV, the SNR in dB, and the output directory. Use `--ceva2` for DPDFNet2. The report names the backend, and the tool exits with 77 where Ceva is unavailable. On Windows include the OBS runtime's `bin/64bit` directory on `PATH`.

```powershell
.\build\msvc\Release\dpdfnet-quality-benchmark.exe .\models\dpdfnet8_48khz_hr.onnx clean.wav fan.wav 10 results\fp32
.\build\msvc\Release\dpdfnet-quality-benchmark.exe --ceva8 clean.wav fan.wav 10 results\ceva
```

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
