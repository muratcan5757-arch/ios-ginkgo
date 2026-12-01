#!/bin/bash
# One continuous S23 camera recording of the Redmi screen (no gaps between segments).
# usage: record-long.sh OUT.mkv [seconds]   (Matroska stays readable while it grows)
out=$1; secs=${2:-300}
for try in 1 2 3 4 5; do
	timeout $((secs + 30)) scrcpy -s RFCW60YPZZK --video-source=camera --camera-id=0 --camera-size=3840x2160 \
		--camera-fps=15 --camera-zoom=2.0 --no-audio --no-playback --no-window --stay-awake \
		--record="$out" --time-limit="$secs" >"$out.log" 2>&1
	[ -s "$out" ] && break
	sleep 1
done
date +%T > "$out.done"
