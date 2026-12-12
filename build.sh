#!/bin/sh
# Cross-compile the Windows version with MinGW-w64 (Linux or MSYS2)
set -e
cd "$(dirname "$0")/src"
x86_64-w64-mingw32-windres icon.rc -O coff -o icon.res
x86_64-w64-mingw32-gcc -std=c99 -O2 -s -static -mwindows -o ../CaptainComic.exe \
    comic.c synth.c win32_main.c icon.res -lwinmm -lgdi32 -luser32 -lm
echo "built CaptainComic.exe"
# FPS test build: add -DFPS_BUILD=1 (frame-rate overlay always on)
