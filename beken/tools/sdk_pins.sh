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

# What the firmware builds with: fetch_sdk.sh fetches it, build.sh checks it.
AVDK_URL=https://github.com/bekencorp/bk_avdk_smp.git
AVDK_REV=a4a71ea1482d4c42d0e1bfc4f983b30f529b7be4 # tag release/v3.1.1.11
SOL_URL=https://github.com/bekencorp/bk_solution_ai.git
SOL_REV=0aeec6b57ad0fea8defdfaacb2005865f78916a0 # tag release/v3.1.1.11
TC_VER=10.3.1-2.3
TC_NAME=xpack-arm-none-eabi-gcc-$TC_VER
TC_FILE=$TC_NAME-linux-x64.tar.gz
TC_URL=https://github.com/xpack-dev-tools/arm-none-eabi-gcc-xpack/releases/download/v$TC_VER/$TC_FILE
TC_SHA256=559dcf1c2dfddac513110fe23da0ef254032c09967eaa901f075515d51818719
# The patches fetch_sdk.sh applies to the SDK, and each file they change: "patch file SHA-256 once patched" (what
# build.sh builds). sdk_usb_ep0.patch bounds the USB device port's control endpoint; sdk_camera_close.patch keeps the
# DVP camera's work thread off its handle once it has woken the close that frees it; sdk_wifi_sae_only.patch joins a
# station config of WIFI_SECURITY_WPA3_SAE with SAE alone and protected management frames required.
AVDK_PATCHES=(sdk_usb_ep0.patch sdk_camera_close.patch sdk_wifi_sae_only.patch)
AVDK_PATCHED=(
	"sdk_usb_ep0.patch ap/components/bk_usb/CherryUSB/port/beken_musb/usb_dc_beken_musb_mhdrc.c a4972d1f156ae8a62c62da9796c6f733bd93a0a4d6c0bdd6adf8b1568e8aeab5"
	"sdk_camera_close.patch ap/components/bk_dvp/src/bk_dvp.c 6ab8942a7b1b63c45d1307f5416d720a62e701b82c55cf20da6ac981498178b5"
	"sdk_wifi_sae_only.patch cp/components/bk_wifi/src/wifi_v2.c ed690fa08a19341adf912c62aaec8f5b052d20c684e76ffb1e42d0eaf50ceca5"
	"sdk_wifi_sae_only.patch cp/components/wpa_supplicant-2.10/wpa_supplicant/config_none.c 8f37130a4ae6d4b14a32273f9c9985fae74f2e497ac55eae238311fe89df85a5"
)

# The files one of AVDK_PATCHES changes, one per line.
sdk_patch_files() {
	local e p f h
	for e in "${AVDK_PATCHED[@]}"; do
		read -r p f h <<<"$e"
		if [ "$p" = "$1" ]; then
			echo "$f"
		fi
	done
}

# A checkout's tracked files against its pin: "pinned" (as fetched), "patched" (the SDK with every AVDK patch, nothing
# else changed), "partial" (the SDK with some of them whole, every file of the others as fetched, nothing else
# changed) or "changed" (anything else, a patch with some of its files done and others not included).
sdk_tree() {
	local dir=$1 e p q f h ex=() whole=0 done_n todo_n
	if git -C "$dir" --no-optional-locks diff --quiet HEAD; then
		echo pinned
		return
	fi
	if [ "$(basename "$dir")" = bk_avdk_smp ]; then
		for e in "${AVDK_PATCHED[@]}"; do
			read -r p f h <<<"$e"
			ex+=(":(exclude)$f")
		done
		if git -C "$dir" --no-optional-locks diff --quiet HEAD -- . "${ex[@]}"; then
			for p in "${AVDK_PATCHES[@]}"; do
				done_n=0
				todo_n=0
				for e in "${AVDK_PATCHED[@]}"; do
					read -r q f h <<<"$e"
					if [ "$q" != "$p" ]; then
						continue
					elif [ "$(sha256sum <"$dir/$f" 2>/dev/null | cut -c1-64)" = "$h" ]; then
						done_n=$((done_n + 1))
					elif git -C "$dir" --no-optional-locks diff --quiet HEAD -- "$f"; then
						todo_n=$((todo_n + 1))
					else
						echo changed
						return
					fi
				done
				if [ "$done_n" -gt 0 ] && [ "$todo_n" -gt 0 ]; then
					echo changed   # the patch half applied: checked out again, then applied whole
					return
				elif [ "$done_n" -gt 0 ]; then
					whole=$((whole + 1))
				fi
			done
			if [ "$whole" -eq "${#AVDK_PATCHES[@]}" ]; then
				echo patched
				return
			elif [ "$whole" -gt 0 ]; then
				echo partial
				return
			fi
		fi
	fi
	echo changed
}
