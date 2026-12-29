# Third Party Components

This repository contains plugin source code plus DPDFNet model artifacts. The
other dependencies are downloaded for the build.

## Bundled Artifacts

- DPDFNet ONNX models derived from `Ceva-IP/DPDFNet`, Apache-2.0.
  - Modified by obs-dpdfnet to retain frequency-major features between recurrent blocks and declare the four-hop model delay. The trained weights are preserved.
  - [Upstream ONNX models at e3efebc](https://huggingface.co/Ceva-IP/DPDFNet/tree/e3efebcb54d75b76681ad74f8c65ff8ae175cbfb/onnx).
  - Bundled files:
    - `models/dpdfnet8_48khz_hr.onnx`
    - `models/dpdfnet2_48khz_hr.onnx`
  - Source revision, sizes, and SHA-256 hashes are recorded in
    [models/manifest.json](models/manifest.json).
  - License text: `LICENSES/Apache-2.0.txt`

## Test Data

Not part of the plugin.

- A two-second speech excerpt from `Ceva-IP/DPDFNet_EvalSet`, Apache-2.0, and
  the bundled models' output on it, used by `tools/reference-check.cpp`.
  - Source: `Noisy/arabic_airport_snr0_rt60none_0_mixture_noisy.wav` at
    revision `24866d8ae065f0518aef0f5f0c6200f31166af98` of
    `https://huggingface.co/datasets/Ceva-IP/DPDFNet_EvalSet`, from 45 seconds,
    as 16 kHz 16-bit little-endian PCM.
  - Files: `tests/fixtures/speech-reference/`
  - License text: `LICENSES/Apache-2.0.txt`

## Downloaded Dependencies

- Ceva DPDFNet optimized inference and both W7A8 models, Apache-2.0.
  Native-enabled builds compile the C kernels and embed the matching weights
  from `optimized_inference/`. The [preserved source archive](https://github.com/orienw/obs-dpdfnet/releases/download/third-party-sources/ceva-dpdfnet-8f26a6e.tar.gz)
  contains [ceva-ip/DPDFNet at 8f26a6e](https://github.com/ceva-ip/DPDFNet/tree/8f26a6edbd0199778c19af83ac91672b4ed48ed6).
  The patches in the plugin source tree's `cmake/ceva/` directory move
  recurrent scratch storage into the model context, add the ARM64 port,
  reuse Ceva's four-row activation quantization in the AVX-VNNI kernels,
  and fuse the 64-input GRU projections on x64 and ARM64.
  The Apple silicon and Linux ARM64 port uses SIMDe for floating-point kernels
  and NEON signed dot products for quantized matrices. The x64 builds use
  the C intrinsics on Linux and Windows. The optional AVX-512F GRU gates
  and layer normalization in `cmake/ceva/gates-avx512.c` adapt Ceva's
  `src/common/avx2.c` to process 16 channels at once.
  The Apache license is in `LICENSES/Apache-2.0.txt`.
  Distribute the combined plugin under GPLv3 using the plugin's
  GPL-2.0-or-later grant. Include `LICENSES/GPL-3.0.txt`, the notices, and
  provide the corresponding source, including the pinned Ceva sources,
  weights, patches, and build scripts.
  See [Apache's GPL compatibility guidance](https://www.apache.org/licenses/GPL-compatibility.html).
- OBS Studio development headers and runtime APIs, GPL-2.0-or-later.
  - Release build headers: [OBS Studio 32.0.0](https://github.com/obsproject/obs-studio/tree/32.0.0).
  - License text: `LICENSE`
- ONNX Runtime 1.32.0, MIT.
  - The [preserved source archive](https://github.com/orienw/obs-dpdfnet/releases/download/third-party-sources/onnxruntime-1.32.0-fab30a46.tar.gz)
    mirrors [mlilabs/onnxruntime at fab30a46](https://github.com/mlilabs/onnxruntime/tree/fab30a46491a40f5e4c968b80e8a59acbbb91b53). Microsoft's repository was unavailable.
  - License text: `LICENSES/MIT-ONNXRuntime.txt`
- KissFFT 131.1.0, BSD-3-Clause.
  - [Source at 8f47a67](https://github.com/mborgerding/kissfft/tree/8f47a67f595a6641c566087bf5277034be64f24d).
  - License texts: `LICENSES/BSD-3-Clause-KissFFT.txt` and
    `LICENSES/BSD-3-Clause.txt`
- SIMDe headers, MIT, with [CC0-1.0](https://creativecommons.org/publicdomain/zero/1.0/) support headers.
  - [macOS release source at f3e82621](https://github.com/simd-everywhere/simde/tree/f3e8262173b7089db9a9d57a9ecef8dd07ad9c97).
  - MIT license and copyright notices: `LICENSES/MIT-SIMDe.txt`
- MinGW-w64 runtime, statically linked into the Windows Ceva DLL. Parts of it require their notices with binaries.
  - [Source at 44440ea](https://github.com/mingw-w64/mingw-w64/tree/44440eafbd82db5accf0d0adb7ae07caf405a816), as built into LLVM-MinGW 20261202.
  - License text: `LICENSES/MinGW-w64-runtime.txt`

The Windows plugin uses ONNX Runtime as `onnxruntime_dpdfnet.dll` to avoid
colliding with older `onnxruntime.dll` copies that may be present elsewhere on a
Windows system.

The Windows installer and both release ZIPs include ONNX Runtime's `LICENSE` as `ONNXRuntime-LICENSE.txt`
and its `ThirdPartyNotices.txt` in the plugin's data folder. CMake copies these
files from the ONNX Runtime package and warns if they are missing.
