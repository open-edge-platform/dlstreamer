#!/bin/bash
# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================
# RTSP test source for multi_stream_multi_gpu.py: a 1080p 25 fps video (Pexels 2431853, see README), converted once
# to H.265 and looped by ffmpeg into an RTSP server (mediamtx, downloaded on first use).
#
# Usage: ./prepare_rtsp_source.sh start    publish rtsp://127.0.0.1:8554/stream
#        ./prepare_rtsp_source.sh stop     stop the publisher, and the RTSP server if this script started it
#        ./prepare_rtsp_source.sh status
# Environment: WORK_DIR (./rtsp_source if unset) holds the video, mediamtx and the logs; RTSP_PORT (8554 if unset).
# Needs curl, tar and an ffmpeg with libx265 (all in the DL Streamer image).

set -euo pipefail

WORK_DIR=${WORK_DIR:-$PWD/rtsp_source}
RTSP_PORT=${RTSP_PORT:-8554}
VIDEO_URL=https://videos.pexels.com/video-files/2431853/2431853-hd_1920_1080_25fps.mp4
MTX_VERSION=v1.21.3
MTX_URL=https://github.com/bluenviron/mediamtx/releases/download/$MTX_VERSION/mediamtx_${MTX_VERSION}_linux_amd64.tar.gz
VIDEO=$WORK_DIR/video_h265.mp4
MTX_PID=$WORK_DIR/mediamtx.pid
PUB_PID=$WORK_DIR/publisher.pid

die() {
	echo "ERROR: $*" >&2
	exit 1
}

listening() { (exec 3<>"/dev/tcp/127.0.0.1/$RTSP_PORT") 2>/dev/null; }

alive() { [ -f "$1" ] && kill -0 "$(cat "$1")" 2>/dev/null; }

prepare_video() {
	[ -f "$VIDEO" ] && return
	echo "downloading $VIDEO_URL"
	curl -fsSL --proto '=https' -o "$WORK_DIR/video.mp4" "$VIDEO_URL"
	echo "converting to H.265 (no B-frames, an IDR frame every 2 s, no audio), takes about a minute"
	ffmpeg -nostdin -hide_banner -loglevel error -y -i "$WORK_DIR/video.mp4" -an -c:v libx265 -preset fast \
		-x265-params "bframes=0:keyint=50:open-gop=0:log-level=error" "$WORK_DIR/video_h265.tmp.mp4"
	mv "$WORK_DIR/video_h265.tmp.mp4" "$VIDEO"
	rm "$WORK_DIR/video.mp4"
}

start_server() {
	if listening; then
		alive "$MTX_PID" || echo "an RTSP server already listens on port $RTSP_PORT, publishing to it"
		return
	fi
	if [ ! -x "$WORK_DIR/mediamtx" ]; then
		echo "downloading mediamtx $MTX_VERSION"
		curl -fsSL --proto '=https' "$MTX_URL" | tar -xz -C "$WORK_DIR" mediamtx
	fi
	cat > "$WORK_DIR/mediamtx.yml" <<EOF
logLevel: warn
rtspAddress: :$RTSP_PORT
rtspTransports: [tcp]
rtmp: no
hls: no
webrtc: no
srt: no
moq: no
paths:
  all_others:
EOF
	setsid "$WORK_DIR/mediamtx" "$WORK_DIR/mediamtx.yml" > "$WORK_DIR/mediamtx.log" 2>&1 < /dev/null &
	echo $! > "$MTX_PID"
	for _ in $(seq 1 50); do
		listening && return
		sleep 0.2
	done
	die "mediamtx did not start, see $WORK_DIR/mediamtx.log"
}

start() {
	local url=rtsp://127.0.0.1:$RTSP_PORT/stream
	command -v ffmpeg > /dev/null || die "ffmpeg not found"
	mkdir -p "$WORK_DIR"
	prepare_video
	start_server
	if alive "$PUB_PID"; then
		echo "$url already published"
		return
	fi
	# own session, so stop can end the restart loop and its ffmpeg together
	setsid bash -c 'while :; do
			ffmpeg -nostdin -hide_banner -loglevel warning -re -stream_loop -1 -i "$0" -c copy -f rtsp \
				-rtsp_transport tcp "$1"
			sleep 3
		done' "$VIDEO" "$url" > "$WORK_DIR/publisher.log" 2>&1 < /dev/null &
	echo $! > "$PUB_PID"
	sleep 2
	echo "RTSP source ready: $url (files in $WORK_DIR)"
}

stop() {
	local f pg
	for f in "$PUB_PID" "$MTX_PID"; do
		[ -f "$f" ] || continue
		pg=$(cat "$f")
		rm -f "$f"
		kill -- -"$pg" 2> /dev/null || continue
		for _ in $(seq 1 50); do
			kill -0 -- -"$pg" 2> /dev/null || break
			sleep 0.1
		done
	done
	echo "stopped"
}

status() {
	if alive "$MTX_PID"; then
		echo "mediamtx running, port $RTSP_PORT"
	elif listening; then
		echo "port $RTSP_PORT served by an RTSP server not started by this script"
	else
		echo "nothing listens on port $RTSP_PORT"
	fi
	if alive "$PUB_PID"; then
		echo "publishing rtsp://127.0.0.1:$RTSP_PORT/stream"
	else
		echo "not publishing"
	fi
}

case ${1:-} in
start) start ;;
stop) stop ;;
status) status ;;
*) sed -n '7,14p' "$0" | sed 's/^# \{0,1\}//' && exit 2 ;;
esac
