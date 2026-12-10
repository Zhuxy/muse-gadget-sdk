#!/usr/bin/env bash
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

# Host checks for components/mg_wifi: the record store, backoff, checks and the HTTP pieces of the Muse API client
# (core/, no SDK needed), the patched SDK's SAE-only station config (test_sae_only.c), then the VM session against a
# fake VM and the token refresh (run_link.sh).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=../../../tools/host_deps.sh
. "$here/../../../tools/host_deps.sh"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
host_san
cc -std=c99 -O1 -g -Wall -Wextra -Werror $SAN -I"$here/../core" \
	"$here/test_core.c" "$here/../core/mg_wifi_core.c" -o "$out/t"
"$out/t" >"$out/log"
cc -std=c99 -O1 -g -Wall -Wextra -Werror $SAN -I"$here/../core" \
	"$here/test_https.c" "$here/../core/mg_https_core.c" -o "$out/h"
"$out/h"
cat "$out/log"
echo "PASS mg_wifi core"
# The SDK's own station config builder and supplicant rewrites, as tools/sdk_wifi_sae_only.patch leaves them
sdk=${BEKEN_SDK_ROOT:-$HOME/beken-sdk}/bk_avdk_smp
# shellcheck source=../../../tools/sdk_pins.sh
if [ -d "$sdk/.git" ] && [ "$(. "$here/../../../tools/sdk_pins.sh" && sdk_tree "$sdk")" = patched ]; then
	python3 "$here/sdk_sae_only.py" "$sdk" "$out/sdk_sae_only.c"
	# shellcheck disable=SC2086
	cc -std=gnu99 -O1 -g -Wall -Wextra -Werror $SAN -I"$out" -I"$sdk/cp/components/wpa_supplicant-2.10/src/common" \
		"$here/test_sae_only.c" -o "$out/sae"
	"$out/sae"
else
	echo "SKIP the SDK's SAE-only station config: no Beken SDK with its patches at $sdk (tools/fetch_sdk.sh)"
fi
"$here/run_link.sh"
