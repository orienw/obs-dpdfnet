# SPDX-License-Identifier: GPL-2.0-or-later
#
# Windows release artifact staging: build -> install -> zip.
#
# CI runs this for every push to main and every release tag, after the build
# and tests; the release job in .github/workflows/windows.yml publishes its
# output. Run it locally to check a release build before tagging.
#
#   .\scripts\release-windows.ps1 <build-dir>
#
# The build directory must be configured with cmake/windows and the default
# install destinations, as BUILDING.md describes.

param(
    [Parameter(Mandatory = $true)][string]$BuildDir
)

$ErrorActionPreference = "Stop"

$Cache = Join-Path $BuildDir "CMakeCache.txt"
if (!(Test-Path -LiteralPath $Cache -PathType Leaf)) {
    throw "usage: release-windows.ps1 <build-dir>"
}
$BuildDir = (Resolve-Path -LiteralPath $BuildDir).Path

function Get-Cached {
    param([string]$Name)

    $Pattern = '^{0}:[A-Z]*=(.*)$' -f $Name
    foreach ($Line in Get-Content -LiteralPath $Cache) {
        if ($Line -match $Pattern) { return $Matches[1] }
    }
}

# Other destinations would not install the folder the zip promises, and
# absolute ones would install outside the staging directory.
if ((Get-Cached "DPDFNET_PLUGIN_DESTINATION") -cne "obs-dpdfnet/bin/64bit" -or
    (Get-Cached "DPDFNET_DATA_DESTINATION") -cne "obs-dpdfnet/data") {
    throw "$BuildDir does not use the default install destinations"
}
$ObsSource = Get-Cached "OBS_SOURCE_DIR"
if (!$ObsSource -or !(Test-Path -LiteralPath "$ObsSource\libobs\obs-config.h" -PathType Leaf)) {
    throw "$BuildDir was not configured with cmake/windows"
}

# Bring the build up to date first, so the zip holds the version it is named
# for.
cmake --build $BuildDir --config Release
if ($LASTEXITCODE -ne 0) { throw "The build failed" }
$SourceDir = Get-Cached "CMAKE_HOME_DIRECTORY"
$Version = (Get-Content -Raw -LiteralPath (Join-Path $SourceDir "VERSION")).Trim()
$SourceUrl = cmake "-DSOURCE_DIR=$SourceDir" "-DVERSION=$Version" -P "$PSScriptRoot/release-source.cmake"
if ($LASTEXITCODE -ne 0) { throw "Could not identify the plugin source in $SourceDir" }

# The notes describe what the build used, not what the repository pins.
$ObsConfig = Get-Content -Raw -LiteralPath "$ObsSource\libobs\obs-config.h"
$ObsApi = foreach ($Part in @("MAJOR", "MINOR", "PATCH")) {
    if ($ObsConfig -notmatch ('(?m)^#define LIBOBS_API_{0}_VER (\d+)\s*$' -f $Part)) {
        throw "$ObsSource\libobs\obs-config.h does not state an OBS version"
    }
    $Matches[1]
}
$ObsVersion = $ObsApi -join "."
# OBS compares only major.minor, so the zip runs on this OBS or any later one.
$ObsMajorMinor = "$($ObsApi[0]).$($ObsApi[1])"

# A fresh directory, so nothing from an earlier run can enter the zip.
$Staging = Join-Path ([System.IO.Path]::GetTempPath()) ("obs-dpdfnet-release-" + [guid]::NewGuid().ToString("N"))
try {
    cmake --install $BuildDir --config Release --prefix $Staging
    if ($LASTEXITCODE -ne 0) { throw "The install failed" }

    $Runtime = Join-Path $Staging "obs-dpdfnet\bin\64bit\onnxruntime_dpdfnet.dll"
    if (!(Test-Path -LiteralPath $Runtime -PathType Leaf)) {
        throw "$BuildDir does not bundle ONNX Runtime"
    }
    # The product version starts with the release, such as 1.32.0.
    if ((Get-Item -LiteralPath $Runtime).VersionInfo.ProductVersion -notmatch '^\d+\.\d+\.\d+') {
        throw "$Runtime does not state an ONNX Runtime version"
    }
    $OnnxRuntimeVersion = $Matches[0]
    # The notes below point at these, and the runtime may not ship without them.
    foreach ($Notice in @("ONNXRuntime-LICENSE.txt", "ThirdPartyNotices.txt")) {
        if (!(Test-Path -LiteralPath (Join-Path $Staging "obs-dpdfnet\data\$Notice") -PathType Leaf)) {
            throw "$BuildDir does not bundle ONNX Runtime's $Notice"
        }
    }

    $BinaryLicense = "The plugin source is GPL-2.0-or-later. See data\LICENSE."
    if (Test-Path -LiteralPath (Join-Path $Staging "obs-dpdfnet\data\LICENSES\GPL-3.0.txt") -PathType Leaf) {
        $BinaryLicense = "The combined plugin is distributed under GPLv3. See data\LICENSES\GPL-3.0.txt. Ceva's inference code and weights are Apache-2.0."
    }

    $InstallTxt = @"
obs-dpdfnet $Version - Windows x64
DPDFNet local speech-enhancement audio filter for OBS Studio.

REQUIREMENTS
- OBS Studio $ObsMajorMinor or later (x64), Windows 10/11 64-bit
- OBS audio sample rate: 48 kHz preferred; 44.1 kHz is supported through internal resampling

INSTALL
1. Close OBS Studio.
2. Copy the "obs-dpdfnet" folder from this zip into:
       %ProgramData%\obs-studio\plugins\
   The final path should look like:
       %ProgramData%\obs-studio\plugins\obs-dpdfnet\bin\64bit\obs-dpdfnet.dll
3. Start OBS, then add the filter:
       Audio Mixer -> mic gear -> Filters -> + -> DPDFNet Noise Suppression

NOTES
- This binary is unsigned. Windows SmartScreen or Defender may warn on first run.
- Built against OBS Studio $ObsVersion and ONNX Runtime $OnnxRuntimeVersion.
- Single-channel speech enhancer. Use it on a microphone source, not on desktop
  audio or music. Pick the mic input channel explicitly on stereo sources.

LICENSING
- $BinaryLicense
- Bundled DPDFNet models: Apache-2.0. ONNX Runtime: MIT. KissFFT: BSD-3-Clause.
- See obs-dpdfnet\data\THIRD_PARTY.md for pinned third-party sources. That folder
  also contains LICENSES\, ThirdPartyNotices.txt and ONNXRuntime-LICENSE.txt.

Plugin source: $SourceUrl
"@
    Set-Content -Encoding ASCII -Path (Join-Path $Staging "INSTALL.txt") -Value $InstallTxt

    $Zip = Join-Path $BuildDir "obs-dpdfnet-$Version-windows-x64.zip"
    if (Test-Path -LiteralPath $Zip) { Remove-Item -LiteralPath $Zip -Force }
    Compress-Archive -Path (Join-Path $Staging "obs-dpdfnet"), (Join-Path $Staging "INSTALL.txt") -DestinationPath $Zip
} finally {
    if (Test-Path -LiteralPath $Staging) {
        Remove-Item -LiteralPath $Staging -Recurse -Force
    }
}
Write-Host "Staged $Zip"
