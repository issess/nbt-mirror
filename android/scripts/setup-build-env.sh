#!/usr/bin/env bash
# Installs what is needed to build the Android app on a Debian/Ubuntu host:
# JDK 17 and the Android SDK command-line tools, platform and build-tools.
#
# On an aarch64 host the SDK's native tools are x86_64 only. AGP only needs
# one of them (aapt2), so this script also installs the distribution's native
# aapt2; scripts/build.sh then points AGP at it.
set -euo pipefail

SDK="${ANDROID_HOME:-$HOME/android-sdk}"
PLATFORM="${ANDROID_PLATFORM:-android-34}"
BUILD_TOOLS="${ANDROID_BUILD_TOOLS:-34.0.0}"

sudo apt-get update -qq
sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -qq \
    openjdk-17-jdk-headless unzip zip curl

if [ "$(uname -m)" = "aarch64" ]; then
    sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -qq aapt
fi

# Pinned to a release whose sdkmanager is a plain Java launcher. Newer releases
# delegate to a native x86_64 "android" binary that cannot run on aarch64.
CMDLINE_TOOLS_BUILD="${CMDLINE_TOOLS_BUILD:-11076708}"
marker="$SDK/cmdline-tools/latest/.build-$CMDLINE_TOOLS_BUILD"
if [ ! -f "$marker" ]; then
    tmp=$(mktemp -d)
    curl -fsSL -o "$tmp/cmdline-tools.zip" \
        "https://dl.google.com/android/repository/commandlinetools-linux-${CMDLINE_TOOLS_BUILD}_latest.zip"
    mkdir -p "$SDK/cmdline-tools"
    unzip -q "$tmp/cmdline-tools.zip" -d "$tmp"
    rm -rf "$SDK/cmdline-tools/latest"
    mv "$tmp/cmdline-tools" "$SDK/cmdline-tools/latest"
    touch "$marker"
    rm -rf "$tmp"
fi

export JAVA_HOME="${JAVA_HOME:-$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")}"
sdkmanager="$SDK/cmdline-tools/latest/bin/sdkmanager"
yes | "$sdkmanager" --sdk_root="$SDK" --licenses >/dev/null || true
"$sdkmanager" --sdk_root="$SDK" "platform-tools" "platforms;$PLATFORM" "build-tools;$BUILD_TOOLS"

echo "ANDROID_HOME=$SDK"
echo "JAVA_HOME=$JAVA_HOME"
