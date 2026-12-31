# Android-only kernel patches

Hacks the Android build needs and the Linux image must not carry: SELinux forced
permissive from the bootloader, PID 1 keeping its old fs_struct, the bootloader's
androidboot.serialno, power key wake reporting for Android, and 0081's check
counting Rust Binder too. The C Binder driver, which 7.4 removed for Rust Binder
only (its mmap refuses libbinder; Google's android-mainline and
android-base.config keep the C one), is in the shared series, 0123 to 0125:
Waydroid needs it too. The Android kernel builds with LLVM=1
(android/kernel/make-config.sh). CI builds Linux from `linux-patches/*.patch` only; apply these on top for an Android kernel
(`git am linux-patches/*.patch linux-patches/android/*.patch`).
