#!/usr/bin/env bash
set -euo pipefail
mkdir -p build
SRC="lpcodec.cpp"
OUT="build/lpcodec"

CXX="${CXX:-g++}"
CXXFLAGS=(
  -std=c++17
  -O2
  -Wall -Wextra
  -I. 
)

if [[ ! -f "$SRC" ]]; then
  echo "找不到檔案: $SRC" >&2
  exit 1
fi

echo "[build] $CXX ${CXXFLAGS[*]} -o $OUT $SRC"
"$CXX" "${CXXFLAGS[@]}" -o "$OUT" "$SRC"
echo "[ok] 產生 ./$OUT"