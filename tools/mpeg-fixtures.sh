#!/bin/sh
# The streams of tests/ps2/mpeg.c and what ffmpeg decodes them to (4:2:0
# planes, frame after frame): two frames of Big Buck Bunny, small.
#   tools/mpeg-fixtures.sh <big_buck_bunny_480p_h264.mov> [<big_buck_bunny_1080p_surround.avi>]
# (both from https://download.blender.org/peach/bigbuckbunny_movies/, the
# first in a zip; the second, for the AC-3 5.1 sound, may be left out).
# Run from maxsdk's directory; needs ffmpeg (with libmp3lame) and a C
# compiler for the PC (cc).
#   a: MPEG-2, progressive, the default tables, 64 x 48
#   b: MPEG-2, interlaced (field DCT), alternate scan, the second VLC table,
#      the non-linear quantizer scale, 10-bit DC, its own matrices, 72 x 40
#      (not whole macroblocks)
#   c: MPEG-1, 64 x 48
#   d, e, f: as a, b (field prediction and field DCT), c with P and B pictures
#   mpeg_a.mpg: a in a program stream with LPCM sound; mpeg_a.pcm: its samples
set -e
[ -f "$1" ] || { echo "usage: $0 <big buck bunny movie file>" >&2; exit 2; }
D=tests/ps2/data
# two frames half a second apart
src() { echo "-vf fps=2,scale=$1,setpts=N/25/TB -r 25 -frames:v 2 -an -pix_fmt yuv420p -g 1 -bf 0"; }
M=8,17,18,19,21,23,25,27,17,18,19,21,23,25,27,28,20,21,22,23,24,26,28,30,21,22,23,24,26,28,30,32,22,23,24,26,28,30,32,35,23,24,26,28,30,32,35,38,25,26,28,30,32,35,38,41,27,28,30,32,35,38,41,45
ffmpeg -v error -y -ss 157 -i "$1" $(src 64:48) -c:v mpeg2video -q:v 3 -f mpeg2video $D/mpeg_a.m2v
ffmpeg -v error -y -ss 157 -i "$1" $(src 72:40) -c:v mpeg2video -q:v 4 -flags +ildct+ilme -alternate_scan 1 \
  -intra_vlc 1 -non_linear_quant 1 -qmax 28 -dc 10 -intra_matrix $M -f mpeg2video $D/mpeg_b.m2v
ffmpeg -v error -y -ss 157 -i "$1" $(src 64:48) -c:v mpeg1video -q:v 3 -f mpeg1video $D/mpeg_c.m1v
for f in mpeg_a.m2v mpeg_b.m2v mpeg_c.m1v; do
  ffmpeg -v error -y -i $D/$f -f rawvideo -pix_fmt yuv420p $D/${f%.*}.yuv
done
# with P and B pictures: nine frames that follow each other (I B B P B B P B B
# in the order of display)
mov() { echo "-vf scale=$1 -frames:v 9 -an -pix_fmt yuv420p -g 9 -bf 2"; }
ffmpeg -v error -y -ss 163 -i "$1" $(mov 64:48) -c:v mpeg2video -q:v 3 -f mpeg2video $D/mpeg_d.m2v
ffmpeg -v error -y -ss 163 -i "$1" $(mov 72:40) -c:v mpeg2video -q:v 3 -flags +ildct+ilme \
  -alternate_scan 1 -intra_vlc 1 -f mpeg2video $D/mpeg_e.m2v
ffmpeg -v error -y -ss 163 -i "$1" $(mov 64:48) -c:v mpeg1video -q:v 3 -f mpeg1video $D/mpeg_f.m1v
for f in mpeg_d.m2v mpeg_e.m2v mpeg_f.m1v; do
  ffmpeg -v error -y -i $D/$f -f rawvideo -pix_fmt yuv420p $D/${f%.*}.yuv
done
# a as a program stream with sound beside it (LPCM, a tone), and that sound
ffmpeg -v fatal -y -i $D/mpeg_a.m2v -f lavfi -i sine=frequency=440:sample_rate=48000 -t 0.08 \
  -c:v copy -c:a pcm_s16be -ac 2 -f vob $D/mpeg_a.mpg
ffmpeg -v error -y -i $D/mpeg_a.mpg -vn -f s16be $D/mpeg_a.pcm
# sound: MPEG audio layer II, 0.2 s of the film's, and ffmpeg's samples of it
ffmpeg -v error -y -ss 163 -t 0.2 -i "$1" -vn -c:a mp2 -b:a 192k -ar 48000 -ac 2 -f mp2 $D/mp2_stereo.mp2
ffmpeg -v error -y -ss 163 -t 0.2 -i "$1" -vn -c:a mp2 -b:a 96k -ar 44100 -ac 1 -f mp2 $D/mp2_mono.mp2
for f in mp2_stereo mp2_mono; do
  ffmpeg -v error -y -i $D/$f.mp2 -f s16le $D/$f.pcm
done
# MPEG audio layer III, 0.3 s: MPEG-1 joint stereo (mid/side) and MPEG-2 at
# 22.05 kHz mono; LAME's frames begin in the ones before them (the reservoir)
ffmpeg -v error -y -ss 163 -t 0.3 -i "$1" -vn -c:a libmp3lame -b:a 128k -ar 44100 -ac 2 -write_xing 0 -f mp3 $D/mp3_js.mp3
ffmpeg -v error -y -ss 163 -t 0.3 -i "$1" -vn -c:a libmp3lame -b:a 32k -ar 22050 -ac 1 -write_xing 0 -f mp3 $D/mp3_lsf.mp3
for f in mp3_js mp3_lsf; do
  ffmpeg -v error -y -c:a mp3float -i $D/$f.mp3 -f s16le $D/$f.pcm
done
# AC-3, with the dither flags cleared (tools/ac3-nodither.c: so that the
# samples do not depend on a decoder's noise), and ffmpeg's samples of it:
# stereo from ffmpeg's encoder at 44.1 kHz (coupling, rematrixing), 0.4 s
T=$(mktemp -d)
trap 'rm -rf $T' EXIT
cc -O2 -Iee/include -o $T/ac3-nodither tools/ac3-nodither.c
ffmpeg -v error -y -ss 163 -t 0.4 -i "$1" -vn -c:a ac3 -b:a 96k -ar 44100 -ac 2 -f ac3 $T/st.ac3
$T/ac3-nodither $T/st.ac3 $D/ac3_st.ac3
ffmpeg -v error -y -i $D/ac3_st.ac3 -f s16le $D/ac3_st.pcm
# 5.1 at 448 kbit/s (Dolby's encoder: frames of 1792 bytes; short blocks in
# frame 672), 12 frames, mixed to two as A/52 7.8 (the centre and the
# surrounds at -3 dB, the LFE out). ffmpeg starts at frame 636: it gets the
# first frame with short and long blocks side by side wrong (639).
if [ -f "$2" ]; then
  ffmpeg -v error -y -i "$2" -map 0:a -c copy -f ac3 $T/all.ac3
  dd if=$T/all.ac3 of=$T/51.ac3 bs=1792 skip=636 count=42 2>/dev/null
  $T/ac3-nodither $T/51.ac3 $T/51nd.ac3
  dd if=$T/51nd.ac3 of=$D/ac3_51.ac3 bs=1792 skip=30 2>/dev/null
  ffmpeg -v error -y -i $T/51nd.ac3 -af 'pan=stereo|c0=0.41421356*c0+0.29289322*c2+0.29289322*c4|c1=0.41421356*c1+0.29289322*c2+0.29289322*c5' \
    -f s16le $T/51.pcm
  tail -c $((12 * 1536 * 4)) $T/51.pcm > $D/ac3_51.pcm
fi
ls -l $D
