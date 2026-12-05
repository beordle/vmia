#!/bin/sh
set -eu

export HOME=/tmp
export PULSE_SERVER=unix:/tmp/.vmia-audio/native
export GST_PLUGIN_SYSTEM_PATH_1_0="$2"
export GST_REGISTRY=/tmp/audio-hotplug-gst-registry.bin
export GST_REGISTRY_FORK=no
mkdir -m 700 /tmp/.vmia-audio
/bin/sh "$1" >/qa/pulse.log 2>&1 &
service=$!
player=
cleanup() {
    [ -z "$player" ] || kill "$player" 2>/dev/null || true
    kill "$service" 2>/dev/null || true
}
trap cleanup EXIT
while [ ! -f /tmp/.vmia-audio/ready ]; do
    kill -0 "$service"
    sleep .2
done

gst-launch-1.0 -q \
    audiotestsrc is-live=true volume=0.01 ! audio/x-raw,format=S16LE,rate=48000,channels=2 ! pulsesink async=false \
    pulsesrc ! audio/x-raw,format=S16LE,rate=48000,channels=1 ! \
    filesink location=/qa/capture.raw async=false sync=false buffer-mode=unbuffered \
    >/qa/gstreamer.log 2>&1 &
player=$!
echo "gst: start pid=$player"

# Take one sample of the PulseAudio stream identities at each host checkpoint.
for phase in before after; do
    IFS= read -r request
    [ "$request" = "$phase" ]
    kill -0 "$player"
    pactl list short sink-inputs >"/qa/$phase-playback"
    pactl list short source-outputs >"/qa/$phase-capture"
    kill -0 "$player"
    echo "gst: $phase pid=$player"
done
