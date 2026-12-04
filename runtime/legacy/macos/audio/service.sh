#!/bin/sh
set -eu

directory=/tmp/.vmia-audio
export PULSE_RUNTIME_PATH="$directory" PULSE_STATE_PATH="$directory"
export PULSE_SERVER="unix:$directory/native"
pulseaudio -n -F /etc/vmia/audio.pa --daemonize=no --use-pid-file=no \
    --exit-idle-time=-1 --disable-shm=yes --high-priority=no --realtime=no &
server=$!
trap 'kill "$server" 2>/dev/null || true' EXIT

# Wait until the server can accept clients. The bridge reads this marker too.
while ! pactl info >/dev/null 2>&1; do
    kill -0 "$server" 2>/dev/null || exit 1
    sleep 0.05
done
refresh_capture() {
    if pactl list short sources | awk '$2 == "vmia_input" && $NF == "RUNNING" { found=1 } END { exit !found }'; then
        touch "$directory/recording"
    else
        rm -f "$directory/recording"
    fi
}

# The source changes state when its first uncorked client starts and when
# its last one goes away. The subscription also ends if the server exits.
pactl subscribe | {
    refresh_capture
    touch "$directory/ready"
    while IFS= read -r event; do
        case "$event" in
            *' on source #'*) refresh_capture ;;
        esac
    done
}
rm -f "$directory/recording" "$directory/ready"
