#!/bin/sh
set -eu
cd "$(dirname "$0")"
lvgl=../denver_lyra_native/lvgl
build=build/portrait-lvgl
cmake -S "$lvgl" -B "$build" -G Ninja \
    -DLV_BUILD_CONF_PATH="$PWD/lv_conf_portrait.h" \
    -DCONFIG_LV_BUILD_EXAMPLES=OFF -DCONFIG_LV_BUILD_DEMOS=OFF -DCONFIG_LV_USE_THORVG_INTERNAL=OFF
cmake --build "$build" --target lvgl
clang++ -std=c++17 -O2 -dynamiclib -DLV_KCONFIG_IGNORE \
    '-DLV_CONF_PATH="lv_conf_portrait.h"' -I . -I "$lvgl" \
    portrait.cpp "$build/lib/liblvgl.a" -o liblyra_portrait.dylib
