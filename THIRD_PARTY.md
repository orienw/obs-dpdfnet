# Third Party Components

This repository contains plugin source code plus DPDFNet model artifacts. Build
helper scripts download additional dependencies into the ignored `third_party/`
directory.

## Bundled Artifacts

- DPDFNet ONNX models derived from `Ceva-IP/DPDFNet`, Apache-2.0.
  - Modified by obs-dpdfnet to retain frequency-major features between recurrent blocks and declare the four-hop model delay. The trained weights are preserved.
  - Source: `https://huggingface.co/Ceva-IP/DPDFNet`
  - Bundled files:
    - `models/dpdfnet8_48khz_hr.onnx`
    - `models/dpdfnet2_48khz_hr.onnx`
  - Source revision, sizes, and SHA-256 hashes are recorded in
    `models/manifest.json`.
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

- OBS Studio development headers and runtime APIs, GPL-2.0-or-later.
  - Source: `https://github.com/obsproject/obs-studio`
  - License text: `LICENSE`
- ONNX Runtime, MIT.
  - Source: `https://github.com/microsoft/onnxruntime`
  - License text: `LICENSES/MIT-ONNXRuntime.txt`
- KissFFT, BSD-3-Clause.
  - Source: `https://github.com/mborgerding/kissfft`
  - License texts: `LICENSES/BSD-3-Clause-KissFFT.txt` and
    `LICENSES/BSD-3-Clause.txt`
- SIMDe headers, MIT.
  - Source: `https://github.com/simd-everywhere/simde`
  - License text: `LICENSES/MIT-SIMDe.txt`

The direct MSVC build copies ONNX Runtime as `onnxruntime_dpdfnet.dll` to avoid
colliding with older `onnxruntime.dll` copies that may be present elsewhere on a
Windows system.

Every install that bundles ONNX Runtime also carries its `LICENSE`, as
`ONNXRuntime-LICENSE.txt`, and its `ThirdPartyNotices.txt` in the plugin's data
folder: the Windows installer and release zip require both, and a CMake install
copies them from the ONNX Runtime package and warns if they are missing.
