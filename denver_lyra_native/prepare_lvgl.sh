#!/bin/sh
# Fetch and patch the LVGL revision used by the Denver target.
set -eu
cd "$(dirname "$0")"
revision=c016f72d4c125098287be5e83c0f1abed4706ee5
if [ -e lvgl ]; then
    printf '%s\n' 'lvgl already exists. Keep it, or move it aside before fetching a fresh copy.'
    exit 1
fi
staging=$(mktemp -d ./lvgl-fetch.XXXXXX)
trap 'rm -rf "$staging"' EXIT
git -C "$staging" init -q
git -C "$staging" fetch --depth=1 https://github.com/lvgl/lvgl.git "$revision"
git -C "$staging" checkout --detach FETCH_HEAD
git -C "$staging" apply ../lvgl-denver.patch
mv "$staging" lvgl
