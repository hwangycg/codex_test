#!/usr/bin/env bash
set -euo pipefail

# INPUT=${1:-./yt_gd8dgY457jI_640x640.yuv}
# WIDTH=${2:-640}
# HEIGHT=${3:-640}
# FRAMES=${4:-25}
INPUT=${1:-./TestPattern_480x180_422.yuv}
WIDTH=${2:-480}
HEIGHT=${3:-180}
FRAMES=${4:-30}
OUT_DIR="./testcase"
FORMAT=${5:-422}
OUT_PREFIX_NAME=${6:-out}
PFRAMES=${7:-4}
case "$FORMAT" in
  420|420p|yuv420p|422|422p|yuv422p)
    ;;
  *)
    OUT_PREFIX_NAME=$FORMAT
    # FORMAT=420
    ;;
esac
OUT_PREFIX="${OUT_DIR}/${OUT_PREFIX_NAME}"
QPS=(18 20 22 24 26 28 30 32 34 36)
rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"

for QP in "${QPS[@]}"; do
  OUT_H264="${OUT_PREFIX}_${QP}.h264"
  OUT_HEX="${OUT_PREFIX}_${QP}.hex"
  OUT_MP4="${OUT_PREFIX}_${QP}.mp4"
  OUT_YUV="${OUT_PREFIX}_${QP}.yuv"
  rm -f "$OUT_H264" "$OUT_HEX" "$OUT_MP4" "$OUT_YUV"
  if [[ -n "${PFRAMES}" ]]; then
    ./build/lpcodec "$INPUT" "$WIDTH" "$HEIGHT" "$FRAMES" "$QP" "$FORMAT" "$OUT_PREFIX" "$PFRAMES"
  else
    ./build/lpcodec "$INPUT" "$WIDTH" "$HEIGHT" "$FRAMES" "$QP" "$FORMAT" "$OUT_PREFIX"
  fi
  xxd "$OUT_H264" > "$OUT_HEX"
  ffmpeg -y -r 5 -i "$OUT_H264" -c copy "$OUT_MP4"
  PIX_FMT=yuv420p
  case "$FORMAT" in
    422|422p|yuv422p) PIX_FMT=yuv422p ;;
  esac
  ffmpeg -v error -y -i "$OUT_H264" -f rawvideo -pix_fmt "$PIX_FMT" "$OUT_YUV"
done
