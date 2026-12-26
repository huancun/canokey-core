#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Build and run the host test. Needs a host C compiler and openssl; PICO_SDK_PATH
# and BUILD_DIR work as in ../build.sh.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
core=$(cd "$here/../../.." && pwd)
tools="$core/../toolchain"
build=${BUILD_DIR:-$core/build-rp2350/host-test}
export PICO_SDK_PATH=${PICO_SDK_PATH:-$tools/pico-sdk}

args=()
[[ -x $tools/venv/bin/python3 ]] && args+=(-DPython3_EXECUTABLE="$tools/venv/bin/python3")

cmake -S "$here" -B "$build" "${args[@]}" >/dev/null
cmake --build "$build" --parallel "$(nproc)" >"$build/build.log" || { tail -40 "$build/build.log"; exit 1; }
"$build/host-test" "$build"

# The generated attestation certificate must be a well formed, correctly
# self-signed certificate.
openssl x509 -inform der -in "$build/attestation.der" -out "$build/attestation.pem"
openssl verify -partial_chain -check_ss_sig -CAfile "$build/attestation.pem" "$build/attestation.pem"
openssl x509 -in "$build/attestation.pem" -noout -subject -ext basicConstraints
openssl x509 -in "$build/attestation.pem" -noout -pubkey >"$build/attestation.pub"
openssl dgst -sha256 -verify "$build/attestation.pub" -signature "$build/attested.sig" "$build/attested.data"
