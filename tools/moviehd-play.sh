#!/bin/sh
# Play any video on a PS2 in HD with examples/moviehd: ffmpeg turns it into
# what the IPU decodes (MPEG-2 I pictures, MPEG audio layer II, in a program
# stream) and the PS2 reads it from host: while ffmpeg is still writing.
#
#   tools/moviehd-play.sh [options] <video>
#
#   -m mode     1080i (default: 60 fields of 1920 x 540 a second), 1080i50
#               (50 fields), 1080p24, 1080p25, 1080p30 (whole pictures)
#   -h address  the PS2 (default: $PS2_IP, else $PS2HOSTNAME)
#   -s seconds  start this far into the video
#   -t seconds  play this long (default: all of it)
#   -b Mbit/s   the most the video may take a second (default 50: the network
#               keeps up to about 6.5 MB/s; above that pictures come late)
#   -q n        the best quality asked for, ffmpeg's qscale (default 6; lower
#               is better and larger)
#   -f top0|top1  which field number of the screen is the top field (1080i)
#   -o dir      where the converted file is written (default: a new directory
#               in $TMPDIR, removed afterwards)
#   -k          keep the converted file
#
# The PS2 must run mx OS (the kernel) and be free: ready or in its shell.
# The picture is scaled to fit 1920 x 1080 with black bars. ffmpeg writes
# ahead of the PS2; when it is not clearly faster than the film (a heavy
# source), the whole file is converted first. Ctrl-C stops both and resets
# the PS2 to its shell.
set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
PS2MAX=${PS2MAX:-$(cd "$here/../.." && pwd)}
ELF=${MOVIEHD_ELF:-$PS2MAX/build/libs/maxsdk/examples/moviehd.elf}
PS2CLIENT=${PS2CLIENT:-$PS2MAX/tools/ps2client/bin/ps2client}

mode=1080i addr=${PS2_IP:-${PS2HOSTNAME:-}} ss="" t="" rate=50 q=6 field="" out="" keep=0
while getopts m:h:s:t:b:q:f:o:k opt; do
  case $opt in
  m) mode=$OPTARG ;; h) addr=$OPTARG ;; s) ss=$OPTARG ;; t) t=$OPTARG ;;
  b) rate=$OPTARG ;; q) q=$OPTARG ;; f) field=$OPTARG ;; o) out=$OPTARG ;; k) keep=1 ;;
  *) sed -n '2,/^set -eu/p' "$0" | sed '$d; s/^# \{0,1\}//'; exit 64 ;;
  esac
done
shift $((OPTIND - 1))
[ $# -eq 1 ] || { echo "usage: $0 [options] <video> (-? for the options)" >&2; exit 64; }
src=$1
[ -f "$src" ] || { echo "$0: $src: no such file" >&2; exit 66; }
[ -n "$addr" ] || { echo "$0: no PS2 address: -h <address> or PS2_IP" >&2; exit 64; }
[ -f "$ELF" ] || { echo "$0: $ELF missing: make -C libs/maxsdk examples" >&2; exit 69; }

fit="scale=1920:1080:force_original_aspect_ratio=decrease,pad=1920:1080:(ow-iw)/2:(oh-ih)/2,setsar=1"
fields="interlace=scan=tff:lowpass=complex,separatefields"
case $mode in
1080i) vf="fps=60,$fit,$fields" r=60 ;;
1080i50) vf="fps=50,$fit,$fields" r=50 ;;
1080p24 | 1080p25 | 1080p30) r=${mode#1080p} vf="fps=$r,$fit" ;;
*) echo "$0: mode $mode: 1080i, 1080i50, 1080p24, 1080p25 or 1080p30" >&2; exit 64 ;;
esac

# the PS2: mx OS, and nothing running
st=$(timeout 3 "$PS2CLIENT" -h "$addr" -t 1 status 2>/dev/null || true)
case $st in
"") echo "$0: the PS2 at $addr does not answer" >&2; exit 69 ;;
*link=standalone*) echo "$0: the PS2 at $addr runs the standalone mxlink; moviehd needs mx OS" >&2; exit 69 ;;
state=ready* | state=menu* | state=free*) ;;
*) echo "$0: the PS2 at $addr is busy: $st" >&2; exit 75 ;;
esac

if [ -n "$out" ]; then mkdir -p "$out"; else out=$(mktemp -d "${TMPDIR:-/tmp}/moviehd.XXXXXX"); fi
out=$(cd "$out" && pwd)
movie=$out/movie.mpg progress=$out/progress.txt
rm -f "$movie" "$progress"
cp "$ELF" "$out/moviehd.elf"

ff=""
cleanup() {
  [ -n "$ff" ] && kill "$ff" 2>/dev/null || true
  [ "$keep" = 1 ] && echo "kept: $movie" || rm -rf "$out"
}
stopped() {
  echo "stopped: the PS2 goes back to its shell" >&2
  "$PS2CLIENT" -h "$addr" reset >/dev/null 2>&1 || true
  exit 130
}
trap cleanup EXIT
trap stopped INT TERM

# ffmpeg in the background: I pictures only, the rate held to -b
ffmpeg -nostdin -v error -y ${ss:+-ss "$ss"} ${t:+-t "$t"} -i "$src" \
  -map 0:v:0 -map '0:a:0?' -vf "$vf" -r "$r" \
  -c:v mpeg2video -g 1 -bf 0 -qmin "$q" -b:v "$((rate * 4 / 5))M" -maxrate "${rate}M" -bufsize 6M \
  -c:a mp2 -ar 48000 -ac 2 -b:a 192k \
  -f vob -muxrate 100000000 -progress "$progress" "$movie" 2>&1 | grep -v "packet too large" >&2 &
ff=$!

# a head start of 10 s of film; then stream if ffmpeg is at least 1.5 times
# as fast as the film, else wait for all of it
film_s() { sed -n 's/^out_time_us=\([0-9][0-9]*\)$/\1/p' "$progress" 2>/dev/null | awk '{v = $1} END {print int(v / 1000000)}'; }
done_() { grep -q '^progress=end' "$progress" 2>/dev/null || ! kill -0 "$ff" 2>/dev/null; }
t0=$(date +%s)
while ! done_ && [ "$(film_s)" -lt 10 ]; do sleep 0.2; done
if ! done_; then
  wall=$(($(date +%s) - t0 + 1))
  if [ $(( $(film_s) * 2 )) -lt $((wall * 3)) ]; then
    echo "ffmpeg makes $(film_s) s of film in $wall s: too slow to stream, converting all of it first" >&2
    while ! done_; do sleep 0.5; done
  fi
fi
[ -s "$movie" ] || { echo "$0: ffmpeg made nothing" >&2; exit 70; }
done_ || echo "streaming: ffmpeg has $(film_s) s of film written and goes on" >&2

echo "playing on $addr ($mode): $movie" >&2
cd "$out"
set +e
"$PS2CLIENT" -h "$addr" -e @@PS2TEST_END@@ execee host:moviehd.elf host:movie.mpg "$mode" $field 2>&1 |
  grep -v '^mxkernel\|^freepad\|^maxsdk:'
wait "$ff" 2>/dev/null
exit 0
