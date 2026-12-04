# ODROID-GO Quran Explorer

A calm, kid-friendly Quran Surah explorer & Mishary Rashid Alafasy audio player for the **Hardkernel ODROID-GO** (ESP32-WROVER).

## Features
- **All 114 Surahs in Mushaf-style Arabic** (with harakat/tashkeel), pre-rendered as 4-bit anti-aliased bitmaps from **Amiri-Bold** (`include/arabic_assets.h`).
- **Large Surah chapter numbers** (`1`–`114`) with Makki/Madani Arabic badges.
- **Hidden-by-default verse count** — press **`B`** to reveal/hide the number of ayahs (`آيَات` / `آيَة`).
- **Mishary Rashid Alafasy recitation playback (`A`)** — plays offline from a FAT32 microSD card (`/surahs/001.mp3` … `/surahs/114.mp3`), falling back to 128 kbps Wi-Fi streaming.
- **On-device Wi-Fi setup (`START`)** — spins up a `Quran-GO-Setup` captive portal (`http://192.168.4.1`) to pick any 2.4 GHz network and save it to NVS flash.
- **Low-glare dark UI & dim default brightness** — speaker amp stays powered off when idle (zero hiss).

## Controls
| Button | Action |
| :--- | :--- |
| **D-Pad Up / Down** | Previous / Next Surah (wraps `1` ↔ `114`) |
| **D-Pad Left / Right** | Jump ±10 Surahs |
| **`A`** | Tap: Play / Pause / Resume Mishary Alafasy · Hold (~0.7s): Stop & restart |
| **`B`** | Show / Hide number of verses (ayahs) |
| **`MENU`** | Instant screen OFF / ON toggle (audio-only mode) |
| **`SELECT`** | Cycle brightness (`OFF` → `DIM` → `LOW` → `MED`) |
| **`VOL`** | Cycle volume (`MUTE` + 5 granular levels `1`–`5`) |
| **`START`** | Open on-device Wi-Fi Setup Portal (`Quran-GO-Setup`) |

## Build & Flash
```bash
uvx --from platformio pio run
uvx esptool --chip esp32 --port /dev/ttyUSB0 --baud 460800 write-flash -z \
  --flash-mode dio --flash-freq 40m --flash-size 16MB \
  0x1000 .pio/build/odroid_esp32/bootloader.bin \
  0x8000 .pio/build/odroid_esp32/partitions.bin \
  0x10000 .pio/build/odroid_esp32/firmware.bin
```

## Offline microSD Audio
Download all 114 Mishary Rashid Alafasy MP3s and copy the `surahs/` folder to the root of a FAT32 microSD card (≤ 32 GB):
```bash
./scripts/download_alafasy.sh /path/to/sdcard/surahs
```
