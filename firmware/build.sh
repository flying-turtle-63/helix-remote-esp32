#!/bin/bash
export IDF_PATH=$HOME/.platformio/packages/framework-espidf
export IDF_TOOLS_PATH=$HOME/.platformio
PY=$HOME/.platformio/penv/.espidf-5.5.4/bin
export PATH=$PY:$HOME/.platformio/packages/toolchain-xtensa-esp-elf/bin:$HOME/.platformio/packages/tool-cmake/bin:$HOME/.platformio/packages/tool-ninja:$PATH
export IDF_PYTHON_ENV_PATH=$HOME/.platformio/penv/.espidf-5.5.4
cd "$(dirname "$0")"
python $IDF_PATH/tools/idf.py --no-ccache -DIDF_TARGET=esp32s3 set-target esp32s3 2>&1 | tail -5
python $IDF_PATH/tools/idf.py --no-ccache build 2>&1 | tail -40
