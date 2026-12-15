#!/bin/bash
# Runs build/litedl-test.exe under the unpacked Wine against server.py and checks every output byte.
set -uo pipefail
cd "$(dirname "$(readlink -f "$0")")"
R=${WINE_ROOT:-/usr}; L=$R/lib/x86_64-linux-gnu   # WINE_ROOT: the usr folder of a Wine install
T=$(mktemp -d); trap 'WINEPREFIX=$T/p $R/lib/wine/wineserver64 -k 2>/dev/null; kill $SP 2>/dev/null; rm -rf $T' EXIT
export WINEPREFIX=$T/p WINEARCH=win64 WINEDEBUG=-all WINESERVER=$R/lib/wine/wineserver64 WINEDLLPATH=$L/wine
export WINEDLLOVERRIDES="mscoree,mshtml=;winemenubuilder.exe="
wine() { LD_LIBRARY_PATH=$L "$R/lib/wine/wine64" "$@" </dev/null 2>&1 | cat; }
PORT=18$((RANDOM % 900 + 100))
python3 server.py $PORT $T/ref.bin & SP=$!
wine wineboot -i >/dev/null 2>&1
[ -f $R/x86_64-w64-mingw32/lib/zlib1.dll ] && cp $R/x86_64-w64-mingw32/lib/zlib1.dll $T/p/drive_c/windows/system32/   # some Wine builds need it
sleep 1
pass=0; fail=0
check() {  # name path conns expect(OK|FAIL) [expected-peak-min]
  curl -s localhost:$PORT/reset >/dev/null
  out=$(wine ../build/litedl-test.exe "http://127.0.0.1:$PORT$2" "Z:$T/out.bin" $3 | tr -d '\r')
  peak=$(curl -s localhost:$PORT/stats); ok=1
  [[ $out == $4* ]] || ok=0
  if [[ $4 == OK ]]; then cmp -s $T/out.bin $T/ref.bin || ok=0; fi
  if [[ $4 == FAIL ]]; then [ ! -e $T/out.bin ] || ok=0; fi    # failed downloads leave no file
  [ -n "${5:-}" ] && [ "$peak" -lt "$5" ] && ok=0
  if ((ok)); then pass=$((pass+1)); echo "PASS $1: $out (peak $peak)"; else fail=$((fail+1)); echo "FAIL $1: $out (peak $peak)"; fi
  rm -f $T/out.bin
}
check "20 connections"        /file.bin     20 OK
check "20 really in parallel" /slow.bin     20 OK 20
check "50 really in parallel" /slow.bin     50 OK 50
check "1 connection"          /file.bin     1  OK
check "no range support"      /norange.bin  20 OK
check "no length (unsized)"   /chunked.bin  20 OK
check "drops mid-part, resumes" /flaky.bin  20 OK
check "server caps at 4 (503s)" /limited.bin 20 OK
check "server allows 1, says 429" /busy.bin 20 OK
check "5 requests, then 1 per 10 s (429)" /ratelimit.bin 20 OK
check "redirect"              /redir        8  OK
check "404 reported"          /404          20 "FAIL The server replied HTTP 404"
out=$(wine ../build/litedl-test.exe "http://127.0.0.1:$PORT/cd/x" "Z:$T/out.bin" 4 | tr -d '\r')
if [[ $out == *" résumé.pdf "* ]]; then pass=$((pass+1)); echo "PASS filename header: $out"; else fail=$((fail+1)); echo "FAIL filename header: $out"; fi
echo "$pass passed, $fail failed"; exit $((fail > 0))
