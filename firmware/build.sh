#!/bin/bash
# Build the AtomS3 Lite firmware. Needs ESP-IDF 5.5 (tested with 5.5.4) already set up in this shell:
#   . $HOME/esp/esp-idf/export.sh
set -e
cd "$(dirname "$0")"
[ -f main/secret.h ] || { echo "main/secret.h missing: run python3 gen_secret.py first"; exit 1; }
idf.py set-target esp32s3
idf.py build
echo "Image: $(pwd)/build/atom_v8.bin"
