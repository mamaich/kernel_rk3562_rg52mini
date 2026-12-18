#!/bin/bash
set -e
cd "$(dirname "$0")"  # (NDK r27c path below: adjust)
B=/home/mamaich/rg52/ndk/android-ndk-r27c/toolchains/llvm/prebuilt/linux-x86_64/bin
$B/clang --target=armv7a-linux-androideabi30 -c guest.S -o guest.o
$B/llvm-objcopy -O binary --only-section=.text guest.o guest.bin
python3 - <<PY
d = open("guest.bin", "rb").read()
with open("guest.h", "w") as f:
    f.write("static const unsigned char guest_bin[] = {%s};\n" % ",".join(str(b) for b in d))
    f.write("static const unsigned guest_bin_len = %d;\n" % len(d))
PY
$B/clang --target=aarch64-linux-android30 -O2 -Wall -o nce-test nce-test.c nce-enter.S -lm
ls -la nce-test guest.bin
