#!/bin/bash
# Runs the test client against servers that need no DeckLink hardware.
cd "$(dirname "$0")/.." || exit 1
work=$(mktemp -d)
mkdir "$work/a" "$work/b"
failures=0
servers=()

cleanup() {
    kill "${servers[@]}" 2>/dev/null
    wait 2>/dev/null
    rm -rf "$work"
}
trap cleanup EXIT

serve() { # directory, options...
    local directory=$1; shift
    DECKMUX_DIR=$directory build/deckmux serve "$@" 2>>"$work/log" &
    servers+=($!)
    for _ in {1..50}; do
        sleep 0.1
        DECKMUX_DIR=$directory build/deckmux status >/dev/null && return
    done
    echo "server did not start"; cat "$work/log"; exit 1
}

stop() {
    kill "${servers[-1]}"; wait "${servers[-1]}" 2>/dev/null
    unset 'servers[-1]'
}

check() { # description, command...
    local description=$1; shift
    if "$@"; then echo "ok    $description"; else echo "FAIL  $description"; failures=$((failures + 1)); fi
}

client() { # directory, scenario, arguments...
    DECKMUX_DIR=$1 timeout 60 build/deckmux run build/client "${@:2}"
}

serve "$work/a" test
check "video, audio, timecode and VANC" client "$work/a" capture
check "pixel formats" client "$work/a" formats
check "older SDK with custom frame memory" client "$work/a" legacy
check "start, stop and release in any order" client "$work/a" lifecycle
check "device notifications" client "$work/a" discovery

several() {
    local pids=() failed=0
    for _ in 1 2 3 4; do client "$work/a" capture & pids+=($!); done
    for pid in "${pids[@]}"; do wait "$pid" || failed=1; done
    return $failed
}
check "four applications at once" several

# Our own library poses as Blackmagic's driver, and the virtual input of the first
# server as a card. This exercises the code that captures from real hardware.
cp build/libDeckLinkAPI.so "$work/driver.so"
export DECKMUX_DRIVER=$work/driver.so

names() { # directory, expected names
    local actual; actual=$(client "$1" list)
    [ "$actual" = "$2" ] || { echo "got: $actual"; return 1; }
}
check "real devices stay visible, and come first" names "$work/a" $'deckmux test\ndeckmux test'

unset DECKMUX_DRIVER
printf '[input]\ndevice = deckmux test\nname = Shared  # comment\ncopies = 2\n' > "$work/card.conf"
DECKMUX_DRIVER=$work/driver.so DECKMUX_DIR=$work/a build/deckmux serve -d "$work/b" -c "$work/card.conf" 2>>"$work/log" &
servers+=($!)
sleep 2
check "copies of a shared input" names "$work/b" $'Shared 1\nShared 2'
check "capture from a card" client "$work/b" capture
check "FFmpeg's way of opening an input" client "$work/b" ffmpeg "Shared 2"
check "pixel formats from a card" client "$work/b" formats
stop

mkdir "$work/c"
serve "$work/c" test
client "$work/c" restart & pid=$!
sleep 2; stop; sleep 1
serve "$work/c" test
check "server restart" wait $pid
stop

printf '[input]\ndevice = test\nmode = 1080p25, 720p50\n' > "$work/modes.conf"
serve "$work/c" -c "$work/modes.conf"
check "format detection" client "$work/c" detection
DECKMUX_DRIVER=$work/driver.so DECKMUX_DIR=$work/c build/deckmux serve -d "$work/b" "deckmux test" 2>>"$work/log" &
servers+=($!)
sleep 2
check "format detection through a card" client "$work/b" detection

[ $failures = 0 ] || { echo "--- server log"; cat "$work/log"; exit 1; }
