#!/bin/bash
# Builds ULDownloadManager.exe (GUI) and litedl-test.exe (engine-only test runner) with mingw-w64. Static, no DLLs to ship.
set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")"
mkdir -p dist build
CC=x86_64-w64-mingw32-gcc
FLAGS="-municode -Os -s -std=c11 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Werror -static -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00"
LIBS="-lgdiplus -lshlwapi -ldwmapi -luxtheme -lwinhttp -lcomctl32 -lcomdlg32 -lshell32 -lole32 -luuid -luser32 -lgdi32"
x86_64-w64-mingw32-windres litedl.rc -O coff -o build/res.o
$CC $FLAGS -mwindows litedl.c build/res.o -o dist/ULDownloadManager.exe $LIBS
$CC $FLAGS -DLITEDL_TEST litedl.c -o build/litedl-test.exe $LIBS
ls -l dist/ULDownloadManager.exe
