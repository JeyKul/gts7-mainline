#!/bin/bash
# This project's TWRP for the Tab S7+ Wi-Fi: TWRP 3.7.1's ramdisk on the mainline kernel.
# Run once on a PC when the recovery changes; not part of CI.
# Usage: tools/build-twrp.sh <base TWRP recovery.img> <work dir> [version]
# The base is a TWRP 3.7.1 build for gts7xlwifi (v2 boot image); only its ramdisk is
# used, without the Qualcomm/Samsung decryption blobs. Kernel: Linux $KERNEL_TAG +
# linux-patches/ + linux-patches/android/ (C Binder, serial number, ...), the Android
# kernel config turned into the recovery one by twrp-linux/mainline/kernel-config.sh.
# Env: LINUX_REF=<local Linux clone with the tag> (else kernel.org), KERNEL_TAG, AVB_KEY,
# NETSURF_PKG (twrp-linux/netsurf/build.sh; without it there is no browser).
# Writes <work dir>/release: twrp-gts7xlwifi-<version>.img, .tar.md5 (Odin/odin4 AP slot),
# SHA256SUMS and NOTICE.txt.
set -euo pipefail
BASE=$(realpath "$1"); W=$(realpath -m "$2"); V=${3:-3.7.1-gts7-1}
REPO=$(realpath "$(dirname "$0")/..")
KERNEL_TAG=${KERNEL_TAG:-v7.4-rc5}
ALPINE=https://dl-cdn.alpinelinux.org/alpine/v3.22
CC=${CC:-aarch64-linux-gnu-gcc}
mkdir -p "$W"
K=(make -s -C "$W/linux" O=build ARCH=arm64 LLVM=1 CROSS_COMPILE=aarch64-linux-gnu-)

# Kernel
if [ ! -d "$W/linux/.git" ]; then
	if [ -n "${LINUX_REF:-}" ]; then
		git clone -q --shared --no-checkout "$LINUX_REF" "$W/linux"
		git -C "$W/linux" checkout -q -b twrp "$KERNEL_TAG"
	else
		git clone -q --depth 1 --branch "$KERNEL_TAG" https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git "$W/linux"
	fi
	git -C "$W/linux" -c user.name=build -c user.email=build@invalid am -q "$REPO"/linux-patches/*.patch "$REPO"/linux-patches/android/*.patch
fi
cp "$REPO/android/kernel/gts7xl-android_defconfig" "$W/linux/arch/arm64/configs/"
"${K[@]}" gts7xl-android_defconfig
LLVM=1 "$REPO/twrp-linux/mainline/kernel-config.sh" "$W/linux" "$W/linux/build"
"${K[@]}" -j"$(nproc)" Image.gz qcom/sm8250-samsung-gts7xlwifi.dtb
KB=$W/linux/build/arch/arm64/boot

# cryptsetup, btrfs, Wi-Fi tools and busybox from Alpine (what stage 1 uses)
A=$W/alpine; rm -rf "$A"; mkdir -p "$A/dl"
F=$(curl -fsSL "$ALPINE/releases/aarch64/latest-releases.yaml" | grep -oE 'alpine-minirootfs-[0-9.]+-aarch64\.tar\.gz' | head -1)
curl -fsSL -o "$A/dl/$F" "$ALPINE/releases/aarch64/$F"
(cd "$A/dl" && curl -fsSL "$ALPINE/releases/aarch64/$F.sha256" | sha256sum -c - >/dev/null)
mkdir -p "$A/root"; tar -xzf "$A/dl/$F" -C "$A/root" --no-same-owner --exclude='dev/*'
curl -fsSL "$ALPINE/main/aarch64/APKINDEX.tar.gz" | tar -xz -C "$A/dl" APKINDEX
python3 -I - "$A/dl/APKINDEX" > "$A/dl/pkgs" <<'P'
import re,sys
pk={};prov={};cur={}
for l in open(sys.argv[1],errors='ignore'):
    l=l.rstrip('\n')
    if not l:
        if 'P' in cur:
            pk[cur['P']]=cur
            for x in cur.get('p','').split(): prov.setdefault(re.split('[=<>~]',x)[0],cur['P'])
        cur={};continue
    if l[1:2]==':': cur[l[0]]=l[2:]
seen=[]
def add(n):
    n=prov.get(n,n)
    if n in seen or n not in pk: return
    seen.append(n)
    for d in pk[n].get('D','').split():
        if not d.startswith('!'): add(re.split('[=<>~]',d)[0])
for w in ('wpa_supplicant','iw','btrfs-progs','cryptsetup'): add(w)
for n in seen: print(f"{n}-{pk[n]['V']}.apk")
P
while read -r p; do
	curl -fsSL -o "$A/dl/$p" "$ALPINE/main/aarch64/$p"
	tar -xzf "$A/dl/$p" -C "$A/root" --no-same-owner --exclude='.SIGN*' --exclude='.PKGINFO' \
		--exclude='.pre-*' --exclude='.post-*' --exclude='.trigger' 2>/dev/null
done < "$A/dl/pkgs"

# TWRP's images are signed with AOSP's public test key (external/avb)
if [ -z "${AVB_KEY:-}" ]; then
	AVB_KEY=$W/testkey_rsa4096.pem
	curl -fsSL "https://android.googlesource.com/platform/external/avb/+/refs/heads/main/test/data/testkey_rsa4096.pem?format=TEXT" | base64 -d > "$AVB_KEY"
fi
"$CC" -static -O2 -o "$W/usbroute" "$REPO/tools/usbroute.c"

R=$W/release; rm -rf "$R"; mkdir -p "$R"
IMG=twrp-gts7xlwifi-$V.img
AVB_KEY=$AVB_KEY MAINLINE_DTB=$KB/dts/qcom/sm8250-samsung-gts7xlwifi.dtb STRIP_BLOBS=1 USBROUTE=$W/usbroute \
	"$REPO/twrp-linux/build.sh" "$BASE" "$KB/Image.gz" "$A/root" "$R/$IMG"

# Odin format: a tar of recovery.img with the tar's md5 appended
cp "$R/$IMG" "$W/recovery.img"
tar -H ustar --owner=0 --group=0 --numeric-owner -C "$W" -cf "$R/twrp-gts7xlwifi-$V.tar" recovery.img
(cd "$R" && md5sum -t "twrp-gts7xlwifi-$V.tar" >> "twrp-gts7xlwifi-$V.tar" && mv "twrp-gts7xlwifi-$V.tar" "twrp-gts7xlwifi-$V.tar.md5")
rm "$W/recovery.img"
KV=$(grep -a -m1 -oE 'Linux version [^ ]+' "$KB/Image")
KC=$(git -C "$W/linux" rev-parse --short HEAD)
sed -e "s|@VERSION@|$V|; s|@KERNEL@|${KV#Linux version } ($KERNEL_TAG + linux-patches, $KC)|" "$REPO/twrp-linux/NOTICE.txt" > "$R/NOTICE.txt"
(cd "$R" && sha256sum "$IMG" "twrp-gts7xlwifi-$V.tar.md5" NOTICE.txt > SHA256SUMS)
ls -l "$R"
