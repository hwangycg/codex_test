#!/bin/bash

# Usage:
#   ./yt2yuv.sh --fmt 360p --duration 5 https://www.youtube.com/watch?v=影片ID

set -e

# 預設值
FMT="640p"
DURATION="5"
URL="https://www.youtube.com/watch?v=gd8dgY457jI"

# 解析參數
while [[ $# -gt 0 ]]; do
  case "$1" in
    --fmt)
      FMT="$2"
      shift 2
      ;;
    --duration)
      DURATION="$2"
      shift 2
      ;;
    https://*)
      URL="$1"
      shift
      ;;
    *)
      echo "❌ Unknown argument: $1"
      exit 1
      ;;
  esac
done

if [[ -z "$URL" ]]; then
  echo "❌ 請提供 YouTube 影片 URL"

  echo "=============="
  echo "[usage]"
  echo "bash ./yt2yuv.sh --fmt 360p --duration 1 https://www.youtube.com/watch?v=WO2b03Zdu4Q"
  

  exit 1
fi

# 解析解析度
case "$FMT" in
  360p)  WIDTH=640;  HEIGHT=360 ;;
  640p)  WIDTH=640; HEIGHT=640 ;;
  720p)  WIDTH=1280; HEIGHT=720 ;;
  1080p) WIDTH=1920; HEIGHT=1080 ;;
  *)
    echo "❌ 不支援的格式：$FMT"
    exit 1
    ;;
esac

# 根據影片 ID 取出唯一檔名
VIDEO_ID=$(echo "$URL" | grep -oE 'v=([^&]+)' | cut -d= -f2)
if [[ -z "$VIDEO_ID" ]]; then
  echo "❌ 無法從 URL 中提取影片 ID"
  exit 1
fi

BASENAME="yt_${VIDEO_ID}"
MP4_FILE="${BASENAME}.mp4"
YUV_FILE="${BASENAME}_${WIDTH}x${HEIGHT}.yuv"

# 檢查是否已有 MP4 檔
if [[ -f "$MP4_FILE" ]]; then
  echo "📂 已存在：$MP4_FILE，跳過下載"
else
  echo "📥 下載影片：$URL"
  yt-dlp -f 'bestvideo[ext=mp4]+bestaudio[ext=m4a]/mp4' -o "$MP4_FILE" "$URL"
fi

# 轉換選項
FFMPEG_OPTS=()
[[ -n "$DURATION" ]] && FFMPEG_OPTS+=("-t" "$DURATION")

# 轉成 YUV420P raw
echo "🎞️ 轉換為 ${WIDTH}x${HEIGHT} YUV420 raw：$YUV_FILE"
ffmpeg -y -i "$MP4_FILE" \
  -ss 00:00:02 \
  -vf "scale=${WIDTH}:${HEIGHT}" \
  -pix_fmt yuv420p \
  -c:v rawvideo \
  -r 5 \
  -an \
  "${FFMPEG_OPTS[@]}" \
  "$YUV_FILE"

# 顯示完成訊息
echo "✅ 完成！生成的檔案："
echo " - MP4：$MP4_FILE"
echo " - YUV：$YUV_FILE"
