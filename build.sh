#!/bin/sh
set -e
x86_64-w64-mingw32-windres app.rc -O coff -o /tmp/app.res
x86_64-w64-mingw32-g++ -std=c++17 -Os -s -static -municode -mwindows -Wall croplite.cpp /tmp/app.res -o /tmp/CropLite.exe \
  -ldwmapi -lshell32 -lcomctl32 -lcomdlg32 -lgdi32 -ladvapi32
