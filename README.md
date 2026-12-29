# obs-dpdfnet

An OBS Studio audio filter that removes background noise from your microphone using [DPDFNet](https://github.com/Ceva-IP/DPDFNet), a neural speech-enhancement model. It runs locally on your CPU, turns off telemetry, and is tuned for a close dynamic microphone at 48 kHz.

| Platform | Availability | Requirements |
| --- | --- | --- |
| Windows (x64) | [Installer and ZIP](https://github.com/orienw/obs-dpdfnet/releases) | Windows 10/11 64-bit, OBS Studio 32.0+ |
| macOS (Apple silicon) | [Release zip](https://github.com/orienw/obs-dpdfnet/releases) | macOS 14+, OBS Studio 32.0+ |
| Linux | [Build from source](BUILDING.md#linux) | OBS Studio 30+ |

<a id="install-a-release-build"></a>
## Install

Download the Windows installer or the ZIP for your system from [GitHub Releases](https://github.com/orienw/obs-dpdfnet/releases).

### Windows

> The installer and plugin are unsigned. SmartScreen or Defender may show a warning.

1. Close OBS and run `obs-dpdfnet-<version>-windows-x64-setup.exe`.
2. Approve the administrator prompt and click **Install**. Setup detects your OBS version and installs the filter for all users.
3. Start OBS.

Run the latest installer again to update the filter or after switching between OBS 32 and 33. To uninstall, find **DPDFNet Noise Suppression for OBS Studio** in Windows Settings under **Apps**.

<details>
<summary>Manual ZIP install, including portable OBS</summary>

Close OBS and extract the ZIP.

- For **OBS 33 or later**, move all four DLLs from `obs-dpdfnet\bin\64bit` into `obs-dpdfnet`, next to `data`. Copy the `obs-dpdfnet` folder into `%ProgramData%\obs-studio\plugins\`. For portable OBS, copy it into `plugins\` in the OBS folder instead.
- For **OBS 32**, copy the extracted `obs-dpdfnet` folder unchanged into `%ProgramData%\obs-studio\plugins\`.
- For **portable OBS 32**, copy the DLLs from `obs-dpdfnet\bin\64bit` into `obs-plugins\64bit\` in the OBS folder and the contents of `obs-dpdfnet\data` into `data\obs-plugins\obs-dpdfnet\`.

Start OBS after copying the files.

</details>

### macOS

> The plugin is not notarized, so macOS blocks it until you clear the quarantine flag in step 4.

1. Quit OBS.
2. Create the OBS plugins folder (OBS does not create it automatically) and open it in Finder:

   ```bash
   mkdir -p ~/Library/Application\ Support/obs-studio/plugins
   open ~/Library/Application\ Support/obs-studio/plugins
   ```

3. Extract the zip and drag `obs-dpdfnet.plugin` into that folder.
4. Remove the macOS quarantine attribute:

   ```bash
   xattr -dr com.apple.quarantine ~/Library/Application\ Support/obs-studio/plugins/obs-dpdfnet.plugin
   ```

5. Start OBS. If OBS reports that `obs-dpdfnet` failed to load, run step 4 again and restart OBS.

### Add the filter in OBS

Go to **Audio Mixer → mic gear → Filters → `+` → DPDFNet Noise Suppression**.

- Use the filter on a **microphone**, not desktop audio or music.
- Set OBS to **48 kHz** in **Settings → Audio** (bundled models run natively at 48 kHz; other sample rates are resampled).

<details>
<summary>Verify download checksum (SHA-256)</summary>

Compare the output for your download with its SHA-256 on the release page.

**Windows (PowerShell):**

```powershell
Get-FileHash .\obs-dpdfnet-<version>-windows-x64-setup.exe -Algorithm SHA256
Get-FileHash .\obs-dpdfnet-<version>-windows-x64.zip -Algorithm SHA256
```

**macOS (Terminal):**

```bash
shasum -a 256 obs-dpdfnet-<version>-macos-arm64.zip
```

</details>

## Settings

| Setting | Description |
| --- | --- |
| **Model** | `DPDFNet8` (default) sounds best. `DPDFNet2` uses less CPU. To load your own ONNX file, see [Custom models](BUILDING.md#custom-models). |
| **Faster processing** | On by default. Uses less CPU, but can sound slightly different. Appears for the bundled models on Apple silicon, on x64 CPUs with AVX2 and FMA, and on Linux ARM64 CPUs with dot product instructions. |
| **Input channel** | Channel your microphone is on, usually `Input 1 / left`. `Mix all channels` averages them. Enhanced voice is sent to every output channel except LFE. |
| **Suppression limit** | Maximum noise removed. Start at 24–30 dB and raise only if room noise is still obvious while you speak. 40 dB is aggressive; 60 dB is a diagnostic extreme. |
| **Mix** | Blend of enhanced and original audio (`100%` = enhanced only). |
| **Output gain** | Gain after the blend. Start at `0 dB`; positive values can clip. |
| **Bypass** | Use this for live comparisons. It keeps the model running and the original audio in sync. Disabling the filter in OBS stops its CPU use, but doing so during a stream or recording can move your mic about 50 ms ahead of video until you turn it back on. |
| **Reset processing** | Restarts processing if paused or turned off, and clears model state, fault counters, and timing. |

## Behavior and diagnostics

- **50 ms latency:** With the bundled models, the filter delays audio by 50 ms (40 ms model + 10 ms STFT overlap). Original audio in the mix, bypass, and timestamps stay aligned so OBS keeps audio in sync with video. Audio monitoring hears the delay. Adding the filter or turning it back on while OBS is running cuts the mic for up to 150 ms while OBS lines it up with video.
- **CPU overload fallback:** If your CPU cannot keep up in real time, the filter smoothly fades out suppression (100 ms out, 200 ms back in) while keeping audio passing at the same delay. It reports the pause in `Status` and retries automatically (after 10 s, 30 s, then every 60 s). If pauses recur, turn on **Faster processing** if it is off, switch to `DPDFNet2`, or reduce system load.
- **Processing failures:** If the model fails or its output is far louder than its input, the filter plays the original audio in order, including the samples already buffered, and tries again. Three failures on the same model without ten clean seconds between them disable processing until you press `Reset processing`. A failure in a model fading out does not count against its replacement.
- **Input problems:** Oversized packets pass through unprocessed without skipping buffered audio. The filter replaces individual non-finite samples with silence before processing.
- **Telemetry:** ONNX Runtime, the library that runs the model, can send usage data to Microsoft. The filter turns this off. If you set `ORT_DISABLE_TELEMETRY` yourself, the filter keeps your setting.
- **Status line:** Shows what the filter is doing and what listeners hear. Pauses and recovery update automatically; press `Refresh` to update processing load and diagnostics.

<details>
<summary>Diagnostics details (<code>Show details</code>)</summary>

Enabling **Show details** in the **Diagnostics** group displays processing measurements for the current run (not end-to-end microphone latency):

- **Model info** shows the active model, inference backend, sample rates, and frame and hop sizes.
- **CPU optimizations** lists the instructions Ceva uses with **Faster processing** on. On x64, AVX-VNNI and AVX-512 VNNI speed up integer dot products, and AVX-512F speeds up GRU gates and layer normalization. The filter selects each automatically when available.
- **Delay:** Model + STFT delay (excludes resampling and OBS buffering).
- **Callback timing:** Slowest callback and missed deadlines. Resets on model, format, resampler, or reset changes; excludes passthrough.
- **Fault counters:** Oversized packets, buffer-capacity hits, and timestamp jumps (kept until reset or model change). A timestamp jump is audio arriving ≥70 ms from where the previous packet ended (past OBS's timestamp-smoothing threshold), causing the filter to drop buffered audio and restart.

</details>

## Building from source

See [BUILDING.md](BUILDING.md) for CMake builds on Windows, Linux, and macOS, CMake options, tests, benchmarks, and custom ONNX model requirements.

## License

The plugin source is GPL-2.0-or-later. Distributions that include Ceva's Apache-2.0 inference backend use GPLv3 for the combined plugin. The bundled models and other dependencies keep their upstream licenses. For the exact third-party sources used in release builds, see [THIRD_PARTY.md](THIRD_PARTY.md). See also the [model manifest](models/manifest.json), [LICENSE](LICENSE), and [LICENSES/](LICENSES/).
