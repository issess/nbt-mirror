#!/usr/bin/env bash
# Builds the app and runs its checks. Usage: scripts/build.sh [gradle tasks...]
# Default: unit tests, lint and the debug APK.
#
# If ../dongle/build/nbtmirrord exists, the unit tests also run the client
# against the real dongle daemon.
set -euo pipefail

cd "$(dirname "$0")/.."

export ANDROID_HOME="${ANDROID_HOME:-$HOME/android-sdk}"
if [ -z "${JAVA_HOME:-}" ]; then
    JAVA_HOME="$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")"
    export JAVA_HOME
fi
if [ ! -f local.properties ]; then
    echo "sdk.dir=$ANDROID_HOME" > local.properties
fi

args=()
# AGP downloads an x86_64 aapt2. On other hosts use the distribution's own.
if [ "$(uname -m)" != "x86_64" ] && command -v aapt2 >/dev/null; then
    args+=("-Pandroid.aapt2FromMavenOverride=$(command -v aapt2)")
fi

daemon="$(pwd)/../dongle/build/nbtmirrord"
if [ -z "${NBTMIRRORD_BIN:-}" ] && [ -x "$daemon" ]; then
    export NBTMIRRORD_BIN="$daemon"
fi

if [ "$#" -eq 0 ]; then
    set -- testDebugUnitTest lintDebug assembleDebug
fi
./gradlew --console=plain "${args[@]}" "$@"

apk=app/build/outputs/apk/debug/app-debug.apk
if [ -f "$apk" ]; then
    echo "APK: $(pwd)/$apk"
fi
