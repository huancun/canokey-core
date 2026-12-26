#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# Usage: ./build.sh [board] [extra cmake arguments...]
#
#   PICO_SDK_PATH        Pico SDK 2.x (default: ../../../toolchain/pico-sdk)
#   PICO_TOOLCHAIN_PATH  arm-none-eabi toolchain (default: ../../../toolchain/arm-none-eabi)
#   BUILD_DIR            build directory (default: ../../build-rp2350/<board>)
#   CANOKEY_SIGN=1       sign the firmware; keys are created under ../../../keys
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
core=$(cd "$here/../.." && pwd)
tools="$core/../toolchain"
board=rp2350mini_boya2m
if [[ $# -gt 0 && $1 != -* ]]; then
    board=$1
    shift
fi
if [[ ${CANOKEY_SIGN:-} == 1 ]]; then
    build=${BUILD_DIR:-$core/build-rp2350/$board-signed}
else
    build=${BUILD_DIR:-$core/build-rp2350/$board}
fi

export PICO_SDK_PATH=${PICO_SDK_PATH:-$tools/pico-sdk}
if [[ -z ${PICO_TOOLCHAIN_PATH:-} && -d $tools/arm-none-eabi ]]; then
    export PICO_TOOLCHAIN_PATH=$tools/arm-none-eabi
fi

args=(-DPICO_BOARD="$board" -DCMAKE_BUILD_TYPE=Release)
if [[ ${CANOKEY_SIGN:-} == 1 ]]; then
    keys=${CANOKEY_KEYS:-$core/../keys}
    mkdir -p "$keys"
    if [[ ! -f $keys/boot-sign.pem ]]; then
        openssl ecparam -name secp256k1 -genkey -noout -out "$keys/boot-sign.pem"
        chmod 600 "$keys/boot-sign.pem"
    fi
    if [[ ! -f $keys/storage-key.bin ]]; then
        openssl rand -out "$keys/storage-key.bin" 32
        chmod 600 "$keys/storage-key.bin"
    fi
    python3 "$here/write-storage-otp.py" "$keys/storage-key.bin" "$keys/storage.otp.json"
    args+=(-DCANOKEY_SIGN=ON -DCANOKEY_SIGN_KEY="$keys/boot-sign.pem")
fi
# TF-PSA-Crypto generates sources with Python and needs jinja2 and jsonschema.
[[ -x $tools/venv/bin/python3 ]] && args+=(-DPython3_EXECUTABLE="$tools/venv/bin/python3")
[[ -d $tools/picotool ]] && args+=(-Dpicotool_DIR="$tools/picotool")
command -v ninja >/dev/null && args+=(-G Ninja)

git -C "$core" submodule update --init --recursive

cmake -S "$here" -B "$build" "${args[@]}" "$@"
cmake --build "$build" --parallel "$(nproc)"
echo "Firmware: $build/canokey.uf2"
if [[ ${CANOKEY_SIGN:-} == 1 ]]; then
    echo "Boot key OTP (does not enable secure boot): $build/bootkey.otp.json"
    echo "Secure boot enable, only after the signed firmware boots: $build/secure-boot.otp.json"
    echo "Storage key OTP: $core/../keys/storage.otp.json"
fi
