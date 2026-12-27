#!/bin/sh
set -eu

case "${1:-}" in
    official)
        build=official-1.5.1
        api=88.2
        sdk_url=https://update.flipperzero.one/builds/firmware/1.5.1/flipper-z-f7-sdk-1.5.1.zip
        ;;
    momentum)
        build=momentum-mntm-011
        api=86.0
        sdk_url=https://github.com/Next-Flip/Momentum-Firmware/releases/download/mntm-011/flipper-z-f7-sdk-mntm-011.zip
        ;;
    *)
        printf 'Usage: %s official|momentum\n' "$0" >&2
        exit 2
        ;;
esac

cd "$(dirname "$0")/.."
export UFBT_HOME="$PWD/.ufbt/$build"
export FBT_TOOLCHAIN_PATH="$PWD/.ufbt"

ufbt=ufbt
if [ -x .venv/bin/ufbt ]; then
    ufbt=.venv/bin/ufbt
fi

sdk_symbols="$UFBT_HOME/current/sdk_headers/f7_sdk/targets/f7/api_symbols.csv"
if ! grep -Fxq "Version,+,$api,," "$sdk_symbols" 2>/dev/null; then
    "$ufbt" update --hw-target f7 --url="$sdk_url"
fi
if ! grep -Fxq "Version,+,$api,," "$sdk_symbols"; then
    printf 'Expected SDK API %s for %s\n' "$api" "$build" >&2
    exit 1
fi

"$ufbt" build
output="dist/$build/microsnander.fap"
mkdir -p "$(dirname "$output")"
cp "$UFBT_HOME/build/microsnander.fap" "$output"
printf '%s\n' "$output"
