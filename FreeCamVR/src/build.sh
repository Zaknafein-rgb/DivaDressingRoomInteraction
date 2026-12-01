#!/bin/sh
# FreeCamVR.dll with MinGW-w64 (posix thread model). D = folder with MinHook and OpenXR-SDK checkouts.
set -e
D=${D:-../deps}
mkdir -p out obj
for f in buffer hook trampoline; do x86_64-w64-mingw32-gcc-posix -O2 -c $D/minhook/src/$f.c -I$D/minhook/include -o obj/$f.o; done
x86_64-w64-mingw32-gcc-posix -O2 -c $D/minhook/src/hde/hde64.c -I$D/minhook/include -o obj/hde64.o
x86_64-w64-mingw32-g++-posix -O2 -std=c++17 -shared -o out/FreeCamVR.dll src/main.cpp obj/*.o \
  -I$D/minhook/include -I$D/OpenXR-SDK/include -static -static-libgcc -static-libstdc++ -lpsapi -lole32 -luuid -s -Wall -Wno-unused-function
