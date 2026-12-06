#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# macOS release artifact staging: build -> install -> zip.
#
# CI runs this for every push to main and every release tag, after the build
# and tests; the release job in .github/workflows/windows.yml publishes its
# output. Run it locally to check a release build before tagging.
#
#   ./scripts/release-macos.sh <build-dir>
#
# The build directory must be configured with cmake/macos and the default
# install destinations, as the README describes.

set -euo pipefail

if [ $# -ne 1 ] || [ ! -f "$1/CMakeCache.txt" ]; then
  echo "usage: release-macos.sh <build-dir>" >&2
  exit 2
fi
build_dir="$1"

cached() {
  sed -n "s/^$1:[A-Z]*=//p" "$build_dir/CMakeCache.txt"
}

# Other destinations would not install the bundle the zip promises, and
# absolute ones would install outside the staging directory.
if [ "$(cached DPDFNET_PLUGIN_DESTINATION)" != obs-dpdfnet.plugin/Contents/MacOS ] ||
   [ "$(cached DPDFNET_DATA_DESTINATION)" != obs-dpdfnet.plugin/Contents/Resources ]; then
  echo "$build_dir does not use the default install destinations" >&2
  exit 1
fi
obs_config="$(cached OBS_SOURCE_DIR)/libobs/obs-config.h"
if [ ! -f "$obs_config" ]; then
  echo "$build_dir was not configured with cmake/macos" >&2
  exit 1
fi

# Bring the build up to date first, so the zip holds the version it is named
# for.
cmake --build "$build_dir"
source_dir="$(cached CMAKE_HOME_DIRECTORY)"
version="$(tr -d '[:space:]' < "$source_dir/VERSION")"
source_url="$(cmake "-DSOURCE_DIR=$source_dir" "-DVERSION=$version" -P "$(dirname "$0")/release-source.cmake")"

# The notes describe what the build used, not what the repository pins.
obs_api() {
  sed -n "s/^#define LIBOBS_API_$1_VER \\([0-9]*\\)\$/\\1/p" "$obs_config"
}
obs_version="$(obs_api MAJOR).$(obs_api MINOR).$(obs_api PATCH)"
if [[ ! "$obs_version" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
  echo "$obs_config does not state an OBS version" >&2
  exit 1
fi
# OBS compares only major.minor, so the zip runs on this OBS or any later one.
obs_major_minor="${obs_version%.*}"

# A fresh directory, so nothing from an earlier run can enter the zip.
staging="$(mktemp -d)"
trap 'rm -rf "$staging"' EXIT
cmake --install "$build_dir" --prefix "$staging"

runtime="$staging/obs-dpdfnet.plugin/Contents/Frameworks/libonnxruntime_dpdfnet.dylib"
if [ ! -f "$runtime" ]; then
  echo "$build_dir does not bundle ONNX Runtime" >&2
  exit 1
fi
# The library lists itself first.
versions="$(otool -L "$runtime" |
  sed -n 's/.*current version \([0-9.]*\)).*/\1/p')"
onnxruntime_version="${versions%%$'\n'*}"
if [ -z "$onnxruntime_version" ]; then
  echo "$runtime does not state an ONNX Runtime version" >&2
  exit 1
fi

resources="$staging/obs-dpdfnet.plugin/Contents/Resources"
# The notes below point at these, and the runtime may not ship without them.
for notice in ONNXRuntime-LICENSE.txt ThirdPartyNotices.txt; do
  if [ ! -f "$resources/$notice" ]; then
    echo "$build_dir does not bundle ONNX Runtime's $notice" >&2
    exit 1
  fi
done
binary_license="The plugin source is GPL-2.0-or-later. See Contents/Resources/LICENSE."
if [ -f "$resources/LICENSES/GPL-3.0.txt" ]; then
  binary_license="The combined plugin is distributed under GPLv3. See Contents/Resources/LICENSES/GPL-3.0.txt.
- Ceva's inference code and weights are Apache-2.0."
fi

cat > "$staging/INSTALL.txt" <<END_OF_TEXT
obs-dpdfnet $version - macOS, Apple silicon
DPDFNet local speech-enhancement audio filter for OBS Studio.

REQUIREMENTS
- A Mac with Apple silicon, macOS 14 or later
- OBS Studio $obs_major_minor or later
- OBS audio sample rate: 48 kHz preferred; 44.1 kHz is supported through internal resampling

INSTALL
1. Quit OBS Studio.
2. OBS does not create its plugins folder. In Terminal, create it and open
   it in Finder:
       mkdir -p ~/Library/Application\ Support/obs-studio/plugins
       open ~/Library/Application\ Support/obs-studio/plugins
3. Drag "obs-dpdfnet.plugin" from this zip into that folder.
4. This build is not notarized, so macOS blocks it until you clear the
   download flag. In Terminal:
       xattr -dr com.apple.quarantine ~/Library/Application\ Support/obs-studio/plugins/obs-dpdfnet.plugin
5. Start OBS, then add the filter:
       Audio Mixer -> mic gear -> Filters -> + -> DPDFNet Noise Suppression

NOTES
- Built against OBS Studio $obs_version and ONNX Runtime $onnxruntime_version.
- Single-channel speech enhancer. Use it on a microphone source, not on desktop
  audio or music. Pick the mic input channel explicitly on stereo sources.

LICENSING
- $binary_license
- Bundled DPDFNet models: Apache-2.0. ONNX Runtime: MIT. KissFFT: BSD-3-Clause.
- See obs-dpdfnet.plugin/Contents/Resources/THIRD_PARTY.md for pinned third-party
  sources. That folder also contains LICENSES/, ThirdPartyNotices.txt and
  ONNXRuntime-LICENSE.txt.

Plugin source: $source_url
END_OF_TEXT

zip="$build_dir/obs-dpdfnet-$version-macos-arm64.zip"
rm -f "$zip"
ditto -c -k --norsrc --noextattr "$staging" "$zip"
echo "Staged $zip"
