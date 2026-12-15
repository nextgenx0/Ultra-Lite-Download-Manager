#!/bin/bash
# 1 vs 20 connections on public 100 MB speed-test files.
# Runs alternate (1, 20, 1, 20, ...) so changing network conditions hit both sides. Prints one line per run.
set -uo pipefail
cd "$(dirname "$(readlink -f "$0")")"
R=${WINE_ROOT:-/usr}; L=$R/lib/x86_64-linux-gnu   # WINE_ROOT: the usr folder of a Wine install
T=$(mktemp -d); trap 'WINEPREFIX=$T/p $R/lib/wine/wineserver64 -k 2>/dev/null; rm -rf $T' EXIT
export WINEPREFIX=$T/p WINEARCH=win64 WINEDEBUG=-all WINESERVER=$R/lib/wine/wineserver64 WINEDLLPATH=$L/wine HOME=$T
export WINEDLLOVERRIDES="mscoree,mshtml=;winemenubuilder.exe="
wine() { LD_LIBRARY_PATH=$L "$R/lib/wine/wine64" "$@" </dev/null 2>&1 | cat; }
wine wineboot -i >/dev/null 2>&1
[ -f $R/x86_64-w64-mingw32/lib/zlib1.dll ] && cp $R/x86_64-w64-mingw32/lib/zlib1.dll $T/p/drive_c/windows/system32/   # some Wine builds need it
run() { for i in 1 2; do for n in 1 20; do
  out=$(wine ../build/litedl-test.exe "$2" "Z:$T/out.bin" $n | tr -d '\r'); rm -f $T/out.bin
  echo "$1 conns=$n $out"; done; done; }
# Public 100 MB speed-test files, near to far from the test machine. Runs alternate 1 and 20 connections.
run "Helsinki (Hetzner)"      https://hel1-speed.hetzner.com/100MB.bin
run "London (thinkbroadband)" http://ipv4.download.thinkbroadband.com/100MB.zip
run "Sydney (Vultr)"          https://syd-au-ping.vultr.com/vultr.com.100MB.bin
run "Singapore (Vultr)"       https://sgp-ping.vultr.com/vultr.com.100MB.bin
run "Tokyo (Vultr)"           https://hnd-jp-ping.vultr.com/vultr.com.100MB.bin
