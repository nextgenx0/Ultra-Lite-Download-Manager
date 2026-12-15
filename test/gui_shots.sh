#!/bin/bash
# Drives ULDownloadManager.exe under Wine + Xvfb and saves screenshots to test/shots/ at 96 and 144 DPI.
# Every download is a real public speed-test file (DEMO_URL); nothing is local.
set -uo pipefail
cd "$(dirname "$(readlink -f "$0")")"
R=${WINE_ROOT:-/usr}; L=$R/lib/x86_64-linux-gnu   # WINE_ROOT: the usr folder of a Wine install
T=$(mktemp -d); mkdir -p shots
for n in $(seq 90 120); do [ -e /tmp/.X11-unix/X$n ] || break; done
Xvfb :$n -screen 0 1100x700x24 2>/dev/null & XP=$!
trap 'WINEPREFIX=$T/p $R/lib/wine/wineserver64 -k 2>/dev/null; kill $XP 2>/dev/null; rm -rf $T' EXIT
mkdir -p $T/home; export HOME=$T/home   # keep Wine's Downloads folder out of the real home
export DISPLAY=:$n WINEPREFIX=$T/p WINEARCH=win64 WINEDEBUG=-all WINESERVER=$R/lib/wine/wineserver64 WINEDLLPATH=$L/wine
export WINEDLLOVERRIDES="mscoree,mshtml=;winemenubuilder.exe="
wine() { LD_LIBRARY_PATH=$L "$R/lib/wine/wine64" "$@" </dev/null 2>&1 | cat; }
URL=${DEMO_URL:-https://syd-au-ping.vultr.com/vultr.com.100MB.bin}; NAME=${URL##*/}
MISSING=${URL%/*}/no-such-file.bin   # a real 404 from the same server
wine wineboot -i >/dev/null 2>&1
[ -f $R/x86_64-w64-mingw32/lib/zlib1.dll ] && cp $R/x86_64-w64-mingw32/lib/zlib1.dll $T/p/drive_c/windows/system32/   # some Wine builds need it
D="wine ../build/drive.exe"
shot() { sleep "${2:-1.5}"; import -window root -crop ${CROP} shots/$1.png; echo "shot $1: $($D text | tr '\n' ' ')"; }
for run in ${RUNS:-96:1 144:1 96:0}; do   # dpi:light (1) or dark (0)
  dpi=${run%:*}; light=${run#*:}; [ $dpi = 96 ] && CROP=640x480+0+0 || CROP=960x720+0+0
  wine reg add "HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize" /v AppsUseLightTheme /t REG_DWORD /d $light /f >/dev/null
  wine reg add "HKCU\\Control Panel\\Desktop" /v LogPixels /t REG_DWORD /d $dpi /f >/dev/null
  $R/lib/wine/wineserver64 -w 2>/dev/null; sleep 1
  rm -f $T/home/Downloads/$NAME $T/p/drive_c/users/*/Downloads/$NAME
  (LD_LIBRARY_PATH=$L "$R/lib/wine/wine64" ../dist/ULDownloadManager.exe </dev/null >/dev/null 2>&1 &)
  sleep 4   # let the app start Wine's services first, so a query never ends up holding them
  for i in $(seq 60); do $D text | grep -q "Paste a link" && break; sleep 0.5; done
  shot $dpi-$light-1-idle 1
  $D fill "$URL" 20; $D click
  shot $dpi-$light-2-save 2
  $D save
  for i in $(seq 100); do $D text | grep -q "MB/s" && break; sleep 0.2; done
  shot $dpi-$light-3-downloading 3
  for i in $(seq 300); do $D text | grep -q " at .*/s" && break; sleep 1; done
  shot $dpi-$light-4-done 0.5
  echo "saved $(stat -c %s $T/p/drive_c/users/*/Downloads/$NAME) bytes"
  $D fill "$MISSING" 20; $D click
  shot $dpi-$light-5-error 2
  $D fill "notaurl ::" 20; $D click
  shot $dpi-$light-6-badurl 1
  if [ $dpi = 96 ]; then   # the same file with 1 connection, then 20 (README example)
    rm -f $T/home/Downloads/$NAME $T/p/drive_c/users/*/Downloads/$NAME
    $D fill "$URL" 1; $D click; sleep 1; $D save
    for i in $(seq 100); do $D text | grep -q "1 connection " && break; sleep 0.2; done
    shot $dpi-$light-7-one-connection 8
    $D click; sleep 3
    $D fill "$URL" 20; $D click; sleep 1; $D save
    for i in $(seq 100); do $D text | grep -q "MB/s" && break; sleep 0.2; done
    shot $dpi-$light-8-twenty-connections 3
    for i in $(seq 300); do $D text | grep -q " at .*/s" && break; sleep 1; done
    shot $dpi-$light-9-twenty-done 0.5
  fi
  $D close; sleep 1
done
