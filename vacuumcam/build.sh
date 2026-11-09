#!/bin/sh
# Build vacuumcam for the robot (aarch64, glibc >= 2.17), using Zig 0.13 as the cross compiler.
#
# No robot or vendor files needed: vacuumcam uses two libraries that ship with the robot's
# firmware (libvencoder.so, libMemAdapter.so). The linker only needs to know that they exist
# and which functions they export, so we link against tiny stub libraries with the same names
# and function names. The binary just records "needs libvencoder.so" etc., and on the robot
# the dynamic loader finds the real libraries in /usr/lib. (The real libraries use no symbol
# versioning, so stubs give an equivalent binary.)
#
# usage: ./build.sh            (or ZIG=/path/to/zig ./build.sh)
set -e
ZIG="${ZIG:-zig}"
TARGET=aarch64-linux-gnu.2.17
mkdir -p stubs

# The CedarC encoder functions vacuumcam.c calls; the signatures don't matter for linking.
for f in VideoEncCreate VideoEncDestroy VideoEncInit VideoEncSetParameter VideoEncGetParameter \
         AllocInputBuffer GetOneAllocInputBuffer FlushCacheAllocInputBuffer ReturnOneAllocInputBuffer \
         AddOneInputBuffer AlreadyUsedInputBuffer VideoEncodeOneFrame GetOneBitstreamFrame FreeOneBitStreamFrame; do
    echo "void $f(void) {}"
done > stubs/vencoder.c
echo "void MemAdapterGetOpsS(void) {}" > stubs/MemAdapter.c

"$ZIG" cc -target $TARGET -shared -Wl,-soname,libvencoder.so -o stubs/libvencoder.so stubs/vencoder.c
"$ZIG" cc -target $TARGET -shared -Wl,-soname,libMemAdapter.so -o stubs/libMemAdapter.so stubs/MemAdapter.c

"$ZIG" cc -target $TARGET -O2 -Wall -o vacuumcam vacuumcam.c -Lstubs -lvencoder -lMemAdapter
echo "built ./vacuumcam -> copy to /data/dreame-maploader-web-ui/vacuumcam/vacuumcam on the robot"
