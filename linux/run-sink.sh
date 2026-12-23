#!/usr/bin/env bash
# Run the Linux test sink, advertised over mDNS so GNOME Network Displays can
# find it. With --play the video is shown live in ffplay.
#
#   linux/run-sink.sh --play            # watch the stream
#   linux/run-sink.sh -o out.h264 -t 20 # record 20 s
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
make -s -C "$here"

# SINK_NAME sets the advertised name; the default does not reveal the hostname.
name="${SINK_NAME:-micesink test}"
python3 -I "$here/publish_mdns.py" --name "$name" &
publisher=$!
trap 'kill $publisher 2>/dev/null || true' EXIT

if [[ "${1:-}" == "--play" ]]; then
    shift
    "$here/build/sinktest" -q -o - "$@" |
        ffplay -hide_banner -loglevel warning -fflags nobuffer -flags low_delay -framedrop \
            -probesize 32 -analyzeduration 0 -window_title "$name" -f h264 -i -
else
    "$here/build/sinktest" "$@"
fi
