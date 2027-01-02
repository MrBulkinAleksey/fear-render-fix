#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"${DXC:-dxc}" -spirv -T cs_6_5 -E Skin -fvk-u-shift 2 0 -fvk-b-shift 3 0 \
    -Fo "$tmp/skin.spv" external/dx12-render-helper/dxrskin.hlsl
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -Isrc tests/rt_skin_vulkan.cpp -lvulkan -o "$tmp/skin"
"$tmp/skin" "$tmp/skin.spv"
