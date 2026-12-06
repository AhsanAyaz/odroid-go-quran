#!/usr/bin/env bash
# Download all 114 Surahs recited by Mishary Rashid Alafasy (128 kbps MP3)
# Usage: ./download_alafasy.sh /path/to/sd_card/surahs
#   (defaults to ./surahs in the current directory)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEST="${1:-${SCRIPT_DIR}/../surahs}"
mkdir -p "$DEST"

echo "Downloading Mishary Rashid Alafasy (114 Surahs) to: $DEST"
for i in $(seq 1 114); do
    padded=$(printf "%03d" "$i")
    out="$DEST/${padded}.mp3"
    if [[ -f "$out" && -s "$out" ]]; then
        echo "[$padded/114] already exists, skipping"
        continue
    fi
    echo "[$padded/114] downloading..."
    curl -fSL --retry 3 "https://cdn.islamic.network/quran/audio-surah/128/ar.alafasy/${i}.mp3" -o "$out"
done

echo "Done! Copy the 'surahs' folder to the root of a FAT32 microSD card (/surahs/001.mp3 .. 114.mp3)."
