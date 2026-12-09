#!/bin/bash
# Back up, erase and flash this firmware on a Waveshare ESP32-S3-ePaper-3.97.
#
#   scripts/flash-waveshare.sh <board-mac> [backup-dir]
#
# - The board must be in download mode (hold BOOT while plugging in USB).
# - The serial port is chosen by the board's USB serial number (its MAC), so other
#   Espressif boards plugged in at the same time are never opened or reset (macOS: ioreg).
# - A full 16 MB backup is written first (it contains the Wi-Fi password in clear text).
# - The flash is erased: coming from CrossPoint, its otadata sits inside this firmware's NVS.
# - To update only the app and keep Wi-Fi and keys, write build/folloup_sticky.bin at 0x20000
#   and build/ota_data_initial.bin at 0xf000 (after an OTA update the board may run from ota_1).
set -euo pipefail
MAC="${1:?usage: $0 <board-mac> [backup-dir]}"
BACKUP_DIR="${2:-$HOME/waveshare-3.97-backup}"
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
IDF_PYTHON="${IDF_PYTHON:-$(ls -d "$HOME"/.espressif/python_env/idf5.5_py*_env/bin/python 2>/dev/null | head -1)}"

MAC_UPPER=$(echo "$MAC" | tr 'a-f' 'A-F')
PORT=$(ioreg -r -c IOUSBHostDevice -l -w0 | awk -v mac="$MAC_UPPER" \
  '$0 ~ "\"USB Serial Number\" = \"" mac "\""{f=1} f && /"IOCalloutDevice" = "\/dev\/cu.usbmodem/{gsub(/.*= "|"$/,""); print; exit}')
[ -n "$PORT" ] || { echo "Board $MAC not found on USB"; exit 1; }
echo "Board $MAC on $PORT"

mkdir -p "$BACKUP_DIR"
BACKUP="$BACKUP_DIR/flash_backup_16MB_$(date +%Y-%m-%d_%H%M).bin"
"$IDF_PYTHON" -m esptool --chip esp32s3 --port "$PORT" --baud 921600 --before no_reset --after no_reset \
  read_flash 0 0x1000000 "$BACKUP"
chmod 600 "$BACKUP"
ls -l "$BACKUP"

"$IDF_PYTHON" -m esptool --chip esp32s3 --port "$PORT" --before no_reset --after no_reset erase_flash
cd "$PROJECT/build"
# flash_args uses ESP-IDF 5.5's esptool syntax. Reset by watchdog: an RTS reset does not
# always leave download mode on this board.
"$IDF_PYTHON" -m esptool --chip esp32s3 --port "$PORT" --baud 921600 --before no_reset \
  --after watchdog_reset write_flash @flash_args
echo "Flashed. If it stays in download mode, replug USB without touching BOOT."
