#!/bin/bash
# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# Host tests of the portable audio core: push-to-talk, the stored clip, the AEC's gate, the "can't reach
# Muse" rules and the turn's face timer (with mgcommands.h's assistant states). Plain C, no SDK. Both
# variants of the push-to-talk core: the release build's (no stored clip) and the bench build's
# (AITOY_CLIP=1, with the clip's tests).
#   components/aitoy_audio/test/run_host.sh [cc flags...]
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
build() {
    local name=$1
    shift
    ${CC:-cc} -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter "$@" \
        -I"$here/include" -I"$here/core" -I"$here/../../../protocols" \
        "$here/test/host_test.c" "$here/core/aitoy_ptt.c" "$here/core/aitoy_dsp.c" \
        -lm -o "$out/$name"
}
build host_test_release -DAITOY_CLIP=0 "$@"
build host_test_bench -DAITOY_CLIP=1 "$here/core/aitoy_clip.c" "$@"
echo "release build:"
"$out/host_test_release"
echo "bench build:"
"$out/host_test_bench"
