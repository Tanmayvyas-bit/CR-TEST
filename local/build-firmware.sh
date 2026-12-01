#!/usr/bin/env bash
#
# Build the DTMS firmware with arduino-cli.
#
# The server URL and device key are passed as compiler defines rather
# than edited into the source, so the same tree builds for your bench,
# a tunnel, or production without a diff.
#
#   ./build-firmware.sh --install                 one-time dependency setup
#   ./build-firmware.sh                           build for localhost
#   ./build-firmware.sh --server http://192.168.1.50:5000
#   ./build-firmware.sh --server https://chetrika-rayz.onrender.com
#   ./build-firmware.sh --upload /dev/ttyUSB0
#   ./build-firmware.sh --monitor /dev/ttyUSB0    serial console only
#
set -euo pipefail

cd "$(dirname "$0")"

SKETCH="../firmware/dtms"
BUILD_DIR="../build"

# min_spiffs gives two 1.9 MB app partitions. Two app slots are required:
# OTA writes into the inactive one, and the rollback in ota.h restores the
# previous one when a new image fails its boot probation.
FQBN="esp32:esp32:esp32:PartitionScheme=min_spiffs,CPUFreq=240,FlashMode=qio,FlashFreq=80"

SERVER="http://localhost:5000"
API_KEY="cms-device-key-default"
PORT=""
DO_INSTALL=0
DO_UPLOAD=0
DO_MONITOR=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --install) DO_INSTALL=1; shift ;;
    --server)  SERVER="$2"; shift 2 ;;
    --api-key) API_KEY="$2"; shift 2 ;;
    --upload)  DO_UPLOAD=1; PORT="$2"; shift 2 ;;
    --monitor) DO_MONITOR=1; PORT="$2"; shift 2 ;;
    --fqbn)    FQBN="$2"; shift 2 ;;
    -h|--help)
      sed -n '2,18p' "$0" | sed 's/^# \{0,1\}//'
      exit 0 ;;
    *) echo "unknown option: $1"; exit 1 ;;
  esac
done

if ! command -v arduino-cli >/dev/null 2>&1; then
  cat <<'EOF'
arduino-cli is not installed.

  Linux / macOS:
    curl -fsSL https://raw.githubusercontent.com/arduino/arduino-cli/master/install.sh | sh
    sudo mv bin/arduino-cli /usr/local/bin/

  Windows (PowerShell):
    winget install ArduinoSA.CLI

  macOS (Homebrew):
    brew install arduino-cli

Then run:  ./build-firmware.sh --install
EOF
  exit 1
fi

if [[ "$DO_MONITOR" == 1 ]]; then
  echo "serial console on $PORT at 115200 — type 'h' for the device console, Ctrl-C to exit"
  exec arduino-cli monitor -p "$PORT" --config baudrate=115200
fi

if [[ "$DO_INSTALL" == 1 ]]; then
  echo "--- installing dependencies ---"
  arduino-cli config init --overwrite >/dev/null 2>&1 || true
  arduino-cli config add board_manager.additional_urls \
    https://raw.githubusercontent.com/espressif/arduino-esp32/gh-pages/package_esp32_index.json
  arduino-cli core update-index
  arduino-cli core install esp32:esp32
  arduino-cli lib install "PZEM004Tv30"
  arduino-cli lib install "LiquidCrystal I2C"
  echo
  echo "done. Now:  ./build-firmware.sh"
  exit 0
fi

# A define whose value is a string literal needs the quotes to survive the
# shell, so they are escaped into the -D argument itself.
DEFINES="-DAPI_SERVER=\"\\\"${SERVER}\\\"\" -DDEVICE_API_KEY=\"\\\"${API_KEY}\\\"\""

echo "--- building ---"
echo "sketch : $SKETCH"
echo "board  : $FQBN"
echo "server : $SERVER"
echo "api key: $API_KEY"
echo

mkdir -p "$BUILD_DIR"

# shellcheck disable=SC2086
arduino-cli compile \
  --fqbn "$FQBN" \
  --build-property "compiler.cpp.extra_flags=$DEFINES" \
  --output-dir "$BUILD_DIR" \
  --warnings default \
  "$SKETCH"

BIN="$BUILD_DIR/dtms.ino.bin"
if [[ -f "$BIN" ]]; then
  SIZE=$(wc -c <"$BIN" | tr -d ' ')
  echo
  echo "built  : $BIN"
  echo "size   : $SIZE bytes ($((SIZE / 1024)) KB)"
  if command -v sha256sum >/dev/null 2>&1; then
    echo "sha256 : $(sha256sum "$BIN" | cut -d' ' -f1)"
  elif command -v shasum >/dev/null 2>&1; then
    echo "sha256 : $(shasum -a 256 "$BIN" | cut -d' ' -f1)"
  fi
fi

if [[ "$DO_UPLOAD" == 1 ]]; then
  echo
  echo "--- uploading to $PORT ---"
  arduino-cli upload -p "$PORT" --fqbn "$FQBN" --input-dir "$BUILD_DIR" "$SKETCH"
  echo
  echo "flashed. Watch it with:  ./build-firmware.sh --monitor $PORT"
fi
