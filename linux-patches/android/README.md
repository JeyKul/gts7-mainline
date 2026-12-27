# Android-only kernel patches

Hacks the Android build needs and the Linux image must not carry: SELinux forced
permissive from the bootloader, PID 1 keeping its old fs_struct, the bootloader's
androidboot.serialno, and power key wake reporting for Android. Since 7.4 also
the C Binder driver back (upstream removed it for Rust Binder only, whose mmap
refuses libbinder; Google's android-mainline and android-base.config keep it),
binderfs adjusted to 7.4, and 0081's check counting Rust Binder too. The Android
kernel builds with LLVM=1 (android/kernel/make-config.sh). CI builds Linux
from `linux-patches/*.patch` only; apply these on top for an Android kernel
(`git am linux-patches/*.patch linux-patches/android/*.patch`).
