#!/bin/bash
# The Android kernel config: this project's Linux config (build-bi) plus AOSP's
# required options (kernel/configs: the newest release with a non-empty
# android-base.config; for AOSP 17 r2 that is still 16's b/android-6.12), LineageOS's mainline fragments and gts7xl-android.config. Usage: make-config.sh <linux src> <build dir> <aosp kernel/configs>
set -euo pipefail
S=$(realpath "$1"); B=$(realpath -m "$2"); K=$(realpath "$3"); HERE=$(dirname "$(realpath "$0")")
mkdir -p "$B"
cp "$S/build-bi/.config" "$B/.config"
cd "$S"
# LineageOS's mainline fragments (android_kernel_mainline_configs, lineage-24.0)
# fill what mainline lacks for Android (legacy iptables, cgroup v1, ...)
L=$HERE/lineage-mainline
# (by kernel version: the release letters wrap, b/ is newer than v/)
BASE=$(ls -d "$K"/[a-z]/android-*/android-base.config | while read -r f; do [ -s "$f" ] && echo "$(basename "$(dirname "$f")") $f"; done | sort -V | tail -n1 | cut -d' ' -f2)
echo "AOSP requirements: ${BASE#$K/}"
scripts/kconfig/merge_config.sh -m -O "$B" "$B/.config" "$L/android-base-pre-common.config" "$L/android-base-pre-arm64.config" \
	"$BASE" "$L/common.config" "$HERE/gts7xl-android.config"
ARCH=arm64 LLVM=1 make -s O="$B" olddefconfig
