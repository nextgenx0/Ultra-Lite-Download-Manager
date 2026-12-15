// UL Download Manager: one window, one URL, 1-50 parallel HTTP range connections.
// Plain Win32 + WinHTTP, no runtime. Build with build.sh (mingw-w64).
#ifndef UNICODE
#define UNICODE
#endif
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <winioctl.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <objidl.h>
#include <gdiplus.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <wchar.h>
#include <stdio.h>
#include <stdlib.h>

#define APP_NAME L"UL Download Manager"
#define MAX_CONN 50
#define DEF_CONN 20
#define MIN_SEG (256 * 1024)   // never split a file into parts smaller than this
#define MAX_TRIES 8            // per part, reset whenever the part makes progress
#define URL_MAX 4096
#define BUF_SIZE (64 * 1024)

// One part of the file. end is inclusive (-1 = read until the server stops). A connection that reaches its end takes
// over the next part if that part's connection was turned away (see absorb_next), so end can grow and a part can
// become empty.
typedef struct { LONG64 start, pos, end; volatile LONG live, refused; } Seg;

static struct {
  HINTERNET ses;
  HINTERNET probeCon, probeReq;   // the first request, kept open: it becomes connection 1
  WCHAR host[256], path[URL_MAX];
  INTERNET_PORT port;
  BOOL https, ranges, probed;
  LONG64 total;                 // -1 when the server does not say
  int nconn, nseg;
  WCHAR name[MAX_PATH], file[MAX_PATH * 2], err[300];
  volatile LONG stop, errSet;
  volatile LONG64 done;
  volatile LONG64 lastByte;     // GetTickCount64() of the latest write by any connection
  volatile LONG slots;          // parts finished and not yet claimed by a connection the server turned away
  Seg seg[MAX_CONN];
} dl;

// ---------- engine ----------

static void fail(const WCHAR *msg) {
  if (InterlockedCompareExchange(&dl.errSet, 1, 0) == 0) lstrcpynW(dl.err, msg, 300);
  InterlockedExchange(&dl.stop, 1);
}

static void fail_code(DWORD code, DWORD http) {
  WCHAR m[256] = L"";
  if (http) swprintf(m, 256, L"The server replied HTTP %lu.", http);
  else if (!FormatMessageW(FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                           GetModuleHandleW(L"winhttp.dll"), code, 0, m, 256, NULL))
    swprintf(m, 256, L"Network error %lu.", code);
  for (WCHAR *e = m + wcslen(m); e > m && (e[-1] == L'\r' || e[-1] == L'\n'); ) *--e = 0;
  fail(m);
}

static BOOL crack(const WCHAR *u) {
  WCHAR host[256], path[URL_MAX], extra[URL_MAX];
  URL_COMPONENTS c = {sizeof c};
  c.lpszHostName = host;  c.dwHostNameLength = 256;
  c.lpszUrlPath = path;   c.dwUrlPathLength = URL_MAX;
  c.lpszExtraInfo = extra; c.dwExtraInfoLength = URL_MAX;
  if (!WinHttpCrackUrl(u, 0, 0, &c) || !host[0]) return FALSE;
  if (c.nScheme != INTERNET_SCHEME_HTTP && c.nScheme != INTERNET_SCHEME_HTTPS) return FALSE;
  WCHAR *hash = wcschr(extra, L'#');
  if (hash) *hash = 0;
  wcscpy(dl.host, host);
  dl.port = c.nPort;
  dl.https = c.nScheme == INTERNET_SCHEME_HTTPS;
  swprintf(dl.path, URL_MAX, L"%ls%ls", path[0] ? path : L"/", extra);
  return TRUE;
}

// from < 0: no Range header. to < 0: open-ended range.
static HINTERNET open_req(HINTERNET con, LONG64 from, LONG64 to, DWORD *status) {
  HINTERNET r = WinHttpOpenRequest(con, L"GET", dl.path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                   dl.https ? WINHTTP_FLAG_SECURE : 0);
  if (!r) return NULL;
  if (from >= 0) {
    WCHAR h[80];
    if (to >= 0) swprintf(h, 80, L"Range: bytes=%lld-%lld", from, to);
    else swprintf(h, 80, L"Range: bytes=%lld-", from);
    WinHttpAddRequestHeaders(r, h, (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);
  }
  DWORD sz = sizeof *status;
  if (WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
      WinHttpReceiveResponse(r, NULL) &&
      WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                          status, &sz, WINHTTP_NO_HEADER_INDEX))
    return r;
  DWORD e = GetLastError();
  WinHttpCloseHandle(r);
  SetLastError(e);
  return NULL;
}

// Percent-decode as UTF-8 into out (MAX_PATH).
static void url_decode(const WCHAR *s, size_t n, WCHAR *out) {
  char b[MAX_PATH * 4]; int k = 0;
  for (size_t i = 0; i < n && k < (int)sizeof b - 4; i++) {
    if (s[i] == L'%' && i + 2 < n && iswxdigit(s[i + 1]) && iswxdigit(s[i + 2])) {
      WCHAR hx[3] = {s[i + 1], s[i + 2], 0};
      b[k++] = (char)wcstol(hx, NULL, 16); i += 2;
    } else if (s[i] < 0x80) b[k++] = (char)s[i];
    else k += WideCharToMultiByte(CP_UTF8, 0, &s[i], 1, b + k, 4, NULL, NULL);
  }
  int w = MultiByteToWideChar(CP_UTF8, 0, b, k, out, MAX_PATH - 1);
  out[w] = 0;
}

static void pick_name(HINTERNET r) {
  WCHAR cd[1024]; DWORD sz = sizeof cd, n;
  dl.name[0] = 0;
  if (WinHttpQueryHeaders(r, WINHTTP_QUERY_CUSTOM, L"Content-Disposition", cd, &sz,
                          WINHTTP_NO_HEADER_INDEX)) {
    WCHAR *p = wcsstr(cd, L"filename*="), *q;
    if (p && (q = wcsstr(p, L"''"))) {
      q += 2; n = (DWORD)wcscspn(q, L"; \t");
      url_decode(q, n, dl.name);
    } else if ((p = wcsstr(cd, L"filename="))) {
      p += 9;
      if (*p == L'"') { p++; n = (DWORD)wcscspn(p, L"\""); } else n = (DWORD)wcscspn(p, L"; \t");
      lstrcpynW(dl.name, p, n + 1 < MAX_PATH ? n + 1 : MAX_PATH);
    }
  }
  if (!dl.name[0]) {
    size_t q = wcscspn(dl.path, L"?");
    size_t s = q;
    while (s > 0 && dl.path[s - 1] != L'/') s--;
    url_decode(dl.path + s, q - s, dl.name);
  }
  for (WCHAR *c = dl.name; *c; c++)
    if (*c < 32 || wcschr(L"<>:\"/\\|?*", *c)) *c = L'_';
  for (size_t l = wcslen(dl.name); l && (dl.name[l - 1] == L'.' || dl.name[l - 1] == L' '); ) dl.name[--l] = 0;
  if (!dl.name[0]) wcscpy(dl.name, L"download");
}

static void probe_release(void) {
  HINTERNET r = InterlockedExchangePointer((PVOID *)&dl.probeReq, NULL);
  HINTERNET c = InterlockedExchangePointer((PVOID *)&dl.probeCon, NULL);
  if (r) WinHttpCloseHandle(r);
  if (c) WinHttpCloseHandle(c);
}

// Ask for the whole file as a range: a 206 reply gives the size and shows that parts work. The reply's body is not
// thrown away: the request stays open and the first connection reads part 1 from it, without asking again.
static DWORD WINAPI probe_thread(void *hwnd) {
  DWORD status = 0;
  dl.probed = FALSE;
  probe_release();
  HINTERNET con = WinHttpConnect(dl.ses, dl.host, dl.port, 0);
  HINTERNET r = con ? open_req(con, 0, -1, &status) : NULL;
  if (!r) fail_code(GetLastError(), 0);
  else if (status != 200 && status != 206) fail_code(0, status);
  else {
    WCHAR buf[URL_MAX]; DWORD sz = sizeof buf;
    if (WinHttpQueryOption(r, WINHTTP_OPTION_URL, buf, &sz)) crack(buf);   // follow redirects once, not per part
    dl.total = -1; dl.ranges = FALSE;
    sz = sizeof buf;
    if (status == 206) {
      if (WinHttpQueryHeaders(r, WINHTTP_QUERY_CONTENT_RANGE, WINHTTP_HEADER_NAME_BY_INDEX, buf, &sz,
                              WINHTTP_NO_HEADER_INDEX)) {
        WCHAR *s = wcschr(buf, L'/');
        if (s && s[1] != L'*') { dl.total = _wcstoi64(s + 1, NULL, 10); dl.ranges = dl.total > 0; }
      }
    } else if (WinHttpQueryHeaders(r, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, buf, &sz,
                                   WINHTTP_NO_HEADER_INDEX))
      dl.total = _wcstoi64(buf, NULL, 10);
    pick_name(r);
    dl.probed = TRUE;
    if (status == (dl.ranges ? 206u : 200u)) { dl.probeReq = r; dl.probeCon = con; r = con = NULL; }
  }
  if (r) WinHttpCloseHandle(r);
  if (con) WinHttpCloseHandle(con);
  if (hwnd) PostMessageW(hwnd, WM_APP + 1, 0, 0);
  return 0;
}

static void nap(DWORD ms) { for (DWORD t = 0; t < ms && !dl.stop; t += 100) Sleep(100); }

#ifdef LITEDL_TEST   // test build: LITEDL_LOG=1 prints per-connection events
#define LOG(...) do { if (getenv("LITEDL_LOG")) { fprintf(stderr, "%6llu ", GetTickCount64() % 1000000); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)
#else
#define LOG(...) do { } while (0)
#endif

static CRITICAL_SECTION g_seglock;   // guards part boundaries (start/end/live) across connections

static BOOL part_done(const Seg *s) { return s->end >= 0 && s->pos > s->end; }

// With the lock held, when a connection reaches the end of its part: if the next part has not started because the
// server turned its connection away, keep streaming into it. The request
// was open-ended, so this needs no new request, which matters on servers that limit how often a client may ask.
static void absorb_next(Seg *s) {
  for (Seg *n = s + 1; n < dl.seg + dl.nseg; n++) {
    if (n->end < n->start) continue;   // already taken over by this connection
    if (n->refused && !n->live && n->pos == n->start) { LOG("part %d takes over part %d", (int)(s - dl.seg), (int)(n - dl.seg)); s->end = n->end; n->end = n->start - 1; }
    else LOG("part %d stops: part %d is %s", (int)(s - dl.seg), (int)(n - dl.seg), n->live ? "live" : part_done(n) ? "done" : n->refused ? "partly done" : "still connecting");
    return;
  }
}

static DWORD WINAPI seg_thread(void *p) {
  Seg *s = p;
  int tries = 0;
  HINTERNET first = NULL, firstCon = NULL;
  BYTE *buf = HeapAlloc(GetProcessHeap(), 0, BUF_SIZE);
  HANDLE f = CreateFileW(dl.file, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         OPEN_EXISTING, 0, NULL);
  HINTERNET con = WinHttpConnect(dl.ses, dl.host, dl.port, 0);
  if (!buf || f == INVALID_HANDLE_VALUE || !con) { fail(L"Could not open the file or connection."); goto out; }
  DWORD want = dl.ranges ? 206 : 200;
  if (s == dl.seg) {   // part 1 starts on the still-open first request
    first = InterlockedExchangePointer((PVOID *)&dl.probeReq, NULL);
    firstCon = InterlockedExchangePointer((PVOID *)&dl.probeCon, NULL);
  }
  for (;;) {
    EnterCriticalSection(&g_seglock);
    BOOL finished = part_done(s);
    LeaveCriticalSection(&g_seglock);
    if (finished || dl.stop) break;
    DWORD status = 0, err = 0, http = 0, wait = 0;
    BOOL moved = FALSE;
    HINTERNET r;
    if (first) { r = first; first = NULL; status = want; }
    else r = open_req(con, dl.ranges ? s->pos : -1, -1, &status);
    if (!r) err = GetLastError();
    else if (status != want) {
      http = status;
      if (status == 429 || status == 503) {   // busy: the server may say how long to wait
        DWORD sz = sizeof wait;
        if (!WinHttpQueryHeaders(r, WINHTTP_QUERY_RETRY_AFTER | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                 &wait, &sz, WINHTTP_NO_HEADER_INDEX))
          wait = 0;
      }
    } else {
      EnterCriticalSection(&g_seglock);
      finished = part_done(s);   // taken over by the previous connection while this one was connecting
      if (!finished) { s->live = 1; s->refused = 0; }
      LeaveCriticalSection(&g_seglock);
      for (DWORD got; !finished && !dl.stop; ) {
        if (!WinHttpReadData(r, buf, BUF_SIZE, &got)) { err = GetLastError(); break; }
        if (!got) { if (s->end < 0) s->end = s->pos - 1; break; }       // end of an unsized body = done
        EnterCriticalSection(&g_seglock);
        if (s->end >= 0 && s->pos + got >= s->end + 1 && dl.ranges) absorb_next(s);   // reached (or passed) the end
        if (s->end >= 0 && s->pos + got > s->end + 1) got = (DWORD)(s->end + 1 - s->pos);
        LeaveCriticalSection(&g_seglock);
        OVERLAPPED o = {0};
        o.Offset = (DWORD)s->pos; o.OffsetHigh = (DWORD)(s->pos >> 32);
        DWORD w;
        if (!WriteFile(f, buf, got, &w, &o) || w != got) { fail(L"Could not write to the file. Is the disk full?"); break; }
        s->pos += got; moved = TRUE;
        InterlockedExchangeAdd64(&dl.done, got);
        InterlockedExchange64(&dl.lastByte, (LONG64)GetTickCount64());
        if (part_done(s)) break;
      }
      EnterCriticalSection(&g_seglock);
      s->live = 0;
      LeaveCriticalSection(&g_seglock);
    }
    if (r) WinHttpCloseHandle(r);
    LOG("part %d attempt: status %lu err %lu moved %d pos %lld end %lld", (int)(s - dl.seg), status, err, moved, s->pos, s->end);
    if (part_done(s)) { InterlockedIncrement(&dl.slots); break; }
    if (!moved) {   // no data this attempt: let the previous connection take this part over
      EnterCriticalSection(&g_seglock);
      s->refused = 1;
      LeaveCriticalSection(&g_seglock);
    }
    if (dl.stop) break;
    if (moved) tries = 0;
    // A server that limits connections answers 429/503 to the extra ones. Wait while the rest of the file is still
    // arriving (the previous connection may take this part over); give up after a minute with no data at all.
    if ((http == 429 || http == 503) && dl.ranges) {
      if (GetTickCount64() - (ULONGLONG)dl.lastByte > 60000) { fail_code(0, http); break; }
      if (wait) nap(wait > 30 ? 30000 : wait * 1000);
      else {   // retry when another part finishes and frees a slot, one waiting connection per slot (or after 30 s)
        ULONGLONG until = GetTickCount64() + 30000;
        while (!dl.stop && !part_done(s) && GetTickCount64() < until) {
          LONG v = dl.slots;
          if (v > 0 && InterlockedCompareExchange(&dl.slots, v - 1, v) == v) break;
          Sleep(50);
        }
      }
      continue;
    }
    // Without ranges a dropped connection cannot resume part-way.
    if (++tries > MAX_TRIES || (!dl.ranges && s->pos > 0)) {
      if (err || http) fail_code(err, http); else fail(L"The server closed the connection early.");
      break;
    }
    nap(500 * (tries < 10 ? tries : 10));
  }
out:
  if (first) WinHttpCloseHandle(first);
  if (firstCon) WinHttpCloseHandle(firstCon);
  if (con) WinHttpCloseHandle(con);
  if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
  HeapFree(GetProcessHeap(), 0, buf);
  return 0;
}

static DWORD WINAPI run_thread(void *hwnd) {
  HANDLE th[MAX_CONN];
  int started = 0, n = 1;
  HANDLE f = CreateFileW(dl.file, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (f == INVALID_HANDLE_VALUE) { fail(L"Could not create the file."); goto done; }
  if (dl.ranges) {
    LONG64 most = dl.total / MIN_SEG;
    n = most < 1 ? 1 : (most < dl.nconn ? (int)most : dl.nconn);
    DWORD br;   // sparse: writing far into the file must not wait for Windows to zero-fill the gap
    DeviceIoControl(f, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &br, NULL);
    LARGE_INTEGER li; li.QuadPart = dl.total;
    if (!SetFilePointerEx(f, li, NULL, FILE_BEGIN) || !SetEndOfFile(f)) {
      CloseHandle(f); fail(L"Not enough space for the file."); goto done;
    }
    LONG64 per = dl.total / n;
    for (int i = 0; i < n; i++) {
      dl.seg[i].start = dl.seg[i].pos = i * per;
      dl.seg[i].end = (i == n - 1 ? dl.total : (i + 1) * per) - 1;
      dl.seg[i].live = dl.seg[i].refused = 0;
    }
  } else {
    dl.seg[0].start = dl.seg[0].pos = 0;
    dl.seg[0].end = dl.total > 0 ? dl.total - 1 : -1;
    dl.seg[0].live = dl.seg[0].refused = 0;
  }
  CloseHandle(f);
  dl.nseg = n;
  dl.lastByte = (LONG64)GetTickCount64();
  for (; started < n; started++) {
    th[started] = CreateThread(NULL, 128 * 1024, seg_thread, &dl.seg[started], STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!th[started]) { fail(L"Could not start a connection thread."); break; }
  }
  if (started) WaitForMultipleObjects(started, th, TRUE, INFINITE);
  probe_release();
  for (int i = 0; i < started; i++) CloseHandle(th[i]);
  if (!dl.stop && dl.total >= 0 && dl.done != dl.total) fail(L"The download ended before the whole file arrived.");
done:
  probe_release();
  if (dl.stop) DeleteFileW(dl.file);
  if (hwnd) PostMessageW(hwnd, WM_APP + 2, 0, 0);
  return 0;
}

static BOOL engine_init(void) {
  InitializeCriticalSection(&g_seglock);
  dl.ses = WinHttpOpen(L"ULDownloadManager/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                       WINHTTP_NO_PROXY_BYPASS, 0);
  if (!dl.ses)   // before Windows 8.1
    dl.ses = WinHttpOpen(L"ULDownloadManager/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                         WINHTTP_NO_PROXY_BYPASS, 0);
  if (!dl.ses) return FALSE;
  WinHttpSetTimeouts(dl.ses, 0, 15000, 15000, 30000);
  DWORD v = MAX_CONN + 2;
  WinHttpSetOption(dl.ses, WINHTTP_OPTION_MAX_CONNS_PER_SERVER, &v, sizeof v);
  WinHttpSetOption(dl.ses, WINHTTP_OPTION_MAX_CONNS_PER_1_0_SERVER, &v, sizeof v);
  v = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | 0x2000 /* TLS 1.3 */;
  if (!WinHttpSetOption(dl.ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &v, sizeof v)) {
    v = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
    WinHttpSetOption(dl.ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &v, sizeof v);
  }
  return TRUE;
}

static void engine_reset(void) {
  dl.stop = dl.errSet = dl.slots = 0; dl.err[0] = 0; dl.file[0] = 0; dl.done = 0; dl.nseg = 0;
}

#ifdef LITEDL_TEST
// Test build: litedl-test.exe URL OUTFILE CONNECTIONS -> prints "OK bytes conns" or "FAIL message".
int wmain(int argc, WCHAR **argv) {
  if (argc < 4 || !engine_init()) return 2;
  engine_reset();
  if (!crack(argv[1])) { wprintf(L"FAIL bad url\n"); return 1; }
  probe_thread(NULL);
  if (!dl.probed) { wprintf(L"FAIL %ls\n", dl.err); return 1; }
  wcscpy(dl.file, argv[2]);
  dl.nconn = _wtoi(argv[3]);
  ULONGLONG t0 = GetTickCount64();
  run_thread(NULL);
  ULONGLONG ms = GetTickCount64() - t0;
  if (dl.stop) { wprintf(L"FAIL %ls\n", dl.err); return 1; }
  char name[MAX_PATH * 4];   // UTF-8, so the test script can compare non-ASCII names
  WideCharToMultiByte(CP_UTF8, 0, dl.name, -1, name, sizeof name, NULL, NULL);
  printf("OK %lld %d %s %llu ms\n", dl.done, dl.nseg, name, ms);
  return 0;
}
#else

// ---------- window ----------
// Look: header with logo, content on rounded cards, footer with a state dot and the version. Colours come from the
// app icon (navy, royal blue, arrow green) and follow the Windows light/dark setting; high contrast uses system colours.

enum { ID_LURL = 100, ID_URL, ID_LCONN, ID_CONN, ID_MINUS, ID_PLUS, ID_GO, ID_PROG, ID_NAME, ID_PCT, ID_DETAIL,
       ID_STATE, ID_RANGE };
enum { IDLE, PROBING, RUNNING };
enum { F_CAPTION, F_BODY, F_STRONG, F_TITLE, F_ICON, F_COUNT };
enum { DOT_IDLE, DOT_BUSY, DOT_OK, DOT_FAIL };
#define VERSION_TEXT L"v1.1.0"
#define NOCOL 0xFFFFFFFFu
#define HEX(v) RGB(((v) >> 16) & 0xFF, ((v) >> 8) & 0xFF, (v) & 0xFF)

typedef struct {
  COLORREF bg, surface, field, hover, border, control_border, text, text2, focus, green, green_end, on_green,
           bar, bar_end, track, success, danger, disabled;
  BOOL dark, hc;
} Palette;

// Window geometry in DIPs.
#define M 24
#define HEADER_H 80
#define CARD1_Y 80
#define CARD1_H 148
#define CARD2_Y 244
#define CARD2_H 124
#define FOOT_Y 384
#define CLIENT_H 428
#define PAD 20

static HWND g_wnd, g_url, g_conn, g_minus, g_plus, g_go, g_prog, g_name, g_pct, g_detail, g_footer;
static HFONT g_fonts[F_COUNT];
static HBRUSH g_brBg, g_brSurface, g_brField;
static Palette P;
static UINT g_dpi = 96;
static int g_state = IDLE, g_dot = DOT_IDLE;
static BOOL g_fail, g_variable, g_motion = TRUE;
static const WCHAR *g_iconFace;
static HANDLE g_worker;
static WCHAR g_dir[MAX_PATH];
static LONG64 g_lastDone;
static DWORD g_lastTick, g_startTick;
static double g_speed, g_shown, g_target, g_phase;   // progress 0..1 drawn / real; marquee phase
static BOOL g_marquee;
static ULONG_PTR g_gdip;
static GpBitmap *g_logo;
typedef BOOL(WINAPI *AllowDarkFn)(HWND, BOOL);
static AllowDarkFn g_allowDark;

static int S(int v) { return MulDiv(v, g_dpi, 96); }

// ---- palette and fonts ----

static BOOL system_dark(void) {
  DWORD light = 1, sz = sizeof light;
  return RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      L"AppsUseLightTheme", RRF_RT_REG_DWORD, NULL, &light, &sz) == ERROR_SUCCESS && light == 0;
}

static void load_palette(void) {
  HIGHCONTRASTW hc = {sizeof hc};
  if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof hc, &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON)) {
    COLORREF w = GetSysColor(COLOR_WINDOW), t = GetSysColor(COLOR_WINDOWTEXT), h = GetSysColor(COLOR_HIGHLIGHT),
             ht = GetSysColor(COLOR_HIGHLIGHTTEXT), g = GetSysColor(COLOR_GRAYTEXT);
    Palette p = {w, w, w, w, t, t, t, t, h, h, h, ht, h, h, t, t, t, g, FALSE, TRUE};
    P = p;
  } else if (system_dark()) {
    // Navy from the icon; text pairs >= 4.5:1, control borders and the progress fill >= 3:1.
    Palette p = {HEX(0x061230), HEX(0x0D1D4A), HEX(0x061230), HEX(0x16295E), HEX(0x1E3470), HEX(0x5872B0),
                 HEX(0xEEF3FF), HEX(0xA3B3D6), HEX(0x4FA3FF), HEX(0x3BD11F), HEX(0x7BEA16), HEX(0x031027),
                 HEX(0x3BD11F), HEX(0x8CF01A), HEX(0x1E3470), HEX(0x4ADE80), HEX(0xF87171), HEX(0x7F8DB8), TRUE, FALSE};
    P = p;
  } else {
    Palette p = {HEX(0xF3F6FC), HEX(0xFFFFFF), HEX(0xF3F6FC), HEX(0xE6EEFF), HEX(0xDDE4F1), HEX(0x8792B0),
                 HEX(0x0A1638), HEX(0x55607F), HEX(0x0A5AD8), HEX(0x2FC01A), HEX(0x5AD82A), HEX(0x031027),
                 HEX(0x1C8F0E), HEX(0x26A614), HEX(0xE6ECF6), HEX(0x15803D), HEX(0xB91C1C), HEX(0x9AA3BD), FALSE, FALSE};
    P = p;
  }
  if (g_brBg) { DeleteObject(g_brBg); DeleteObject(g_brSurface); DeleteObject(g_brField); }
  g_brBg = CreateSolidBrush(P.bg);
  g_brSurface = CreateSolidBrush(P.surface);
  g_brField = CreateSolidBrush(P.field);
  BOOL anim = TRUE;
  SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0);
  g_motion = anim;
}

static int CALLBACK font_found(const LOGFONTW *lf, const TEXTMETRICW *tm, DWORD type, LPARAM found) {
  *(BOOL *)found = TRUE;
  return 0;
}

static BOOL has_font(const WCHAR *face) {
  LOGFONTW lf = {0};
  lf.lfCharSet = DEFAULT_CHARSET;
  lstrcpynW(lf.lfFaceName, face, LF_FACESIZE);
  BOOL found = FALSE;
  HDC dc = GetDC(NULL);
  EnumFontFamiliesExW(dc, &lf, font_found, (LPARAM)&found, 0);
  ReleaseDC(NULL, dc);
  return found;
}

static void make_fonts(void) {
  // Fluent type ramp (px at 100 %): caption 12, body 14, subtitle 20.
  static const struct { int px, weight; const WCHAR *var, *plain; } spec[F_COUNT] = {
    {12, FW_NORMAL, L"Segoe UI Variable Small", L"Segoe UI"},
    {14, FW_NORMAL, L"Segoe UI Variable Text", L"Segoe UI"},
    {14, FW_SEMIBOLD, L"Segoe UI Variable Text", L"Segoe UI"},
    {20, FW_SEMIBOLD, L"Segoe UI Variable Display", L"Segoe UI"},
    {16, FW_NORMAL, NULL, NULL},
  };
  for (int i = 0; i < F_COUNT; i++) {
    if (g_fonts[i]) DeleteObject(g_fonts[i]);
    LOGFONTW lf = {0};
    lf.lfHeight = -S(spec[i].px);
    lf.lfWeight = spec[i].weight;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    const WCHAR *face = i == F_ICON ? (g_iconFace ? g_iconFace : L"Segoe UI") : g_variable ? spec[i].var : spec[i].plain;
    lstrcpynW(lf.lfFaceName, face, LF_FACESIZE);
    g_fonts[i] = CreateFontIndirectW(&lf);
  }
}

// ---- GDI+ shapes (antialiased) ----

static ARGB argb(COLORREF c) { return 0xFF000000u | (GetRValue(c) << 16) | (GetGValue(c) << 8) | GetBValue(c); }

static GpGraphics *gfx(HDC dc) {
  GpGraphics *g = NULL;
  GdipCreateFromHDC(dc, &g);
  GdipSetSmoothingMode(g, SmoothingModeAntiAlias);
  GdipSetPixelOffsetMode(g, PixelOffsetModeHalf);
  return g;
}

static GpPath *round_path(float x, float y, float w, float h, float r) {
  GpPath *p = NULL;
  GdipCreatePath(FillModeAlternate, &p);
  float d = r * 2;
  if (d > w) d = w;
  if (d > h) d = h;
  if (d <= 0.5f) { GdipAddPathRectangle(p, x, y, w, h); return p; }
  GdipAddPathArc(p, x, y, d, d, 180, 90);
  GdipAddPathArc(p, x + w - d, y, d, d, 270, 90);
  GdipAddPathArc(p, x + w - d, y + h - d, d, d, 0, 90);
  GdipAddPathArc(p, x, y + h - d, d, d, 90, 90);
  GdipClosePathFigure(p);
  return p;
}

// fill and border may be NOCOL; fill2 != NOCOL makes a left-to-right gradient.
static void shape(HDC dc, RECT r, int rad, COLORREF fill, COLORREF fill2, COLORREF border, int bw) {
  if (fill != NOCOL && border != NOCOL) {   // border as an outer fill, body inset: no strokes at bitmap edges
    shape(dc, r, rad, border, NOCOL, NOCOL, 0);
    InflateRect(&r, -bw, -bw);
    shape(dc, r, rad - bw > 0 ? rad - bw : 0, fill, fill2, NOCOL, 0);
    return;
  }
  GpGraphics *g = gfx(dc);
  float in = border != NOCOL ? bw / 2.0f : 0;
  GpPath *p = round_path(r.left + in, r.top + in, r.right - r.left - in * 2, r.bottom - r.top - in * 2, rad - in / 2);
  if (fill != NOCOL) {
    GpBrush *b = NULL;
    if (fill2 != NOCOL) {
      GpPointF a = {(float)r.left - 1, 0}, z = {(float)r.right + 1, 0};
      GdipCreateLineBrush(&a, &z, argb(fill), argb(fill2), WrapModeTile, (GpLineGradient **)&b);
    } else GdipCreateSolidFill(argb(fill), (GpSolidFill **)&b);
    GdipFillPath(g, b, p);
    GdipDeleteBrush(b);
  }
  if (border != NOCOL) {
    GpPen *pen = NULL;
    GdipCreatePen1(argb(border), (float)bw, UnitPixel, &pen);
    GdipDrawPath(g, pen, p);
    GdipDeletePen(pen);
  }
  GdipDeletePath(p);
  GdipDeleteGraphics(g);
}

static void draw_logo(HDC dc, RECT r) {
  if (!g_logo) return;
  GpGraphics *g = gfx(dc);
  GdipSetInterpolationMode(g, InterpolationModeHighQualityBicubic);
  GdipDrawImageRectI(g, (GpImage *)g_logo, r.left, r.top, r.right - r.left, r.bottom - r.top);
  GdipDeleteGraphics(g);
}

static void load_logo(HINSTANCE hi) {
  HRSRC res = FindResourceW(hi, MAKEINTRESOURCEW(2), (LPCWSTR)RT_RCDATA);
  HGLOBAL mem = res ? LoadResource(hi, res) : NULL;
  const BYTE *data = mem ? LockResource(mem) : NULL;
  IStream *st = data ? SHCreateMemStream(data, SizeofResource(hi, res)) : NULL;
  if (!st) return;
  if (GdipCreateBitmapFromStream(st, &g_logo) != Ok) g_logo = NULL;
  st->lpVtbl->Release(st);
}

// Memory DC so painting never flickers.
typedef struct { HDC target, dc; HBITMAP bmp, old; RECT rc; } Canvas;

static HDC canvas_begin(Canvas *c, HDC target, RECT rc) {
  c->target = target; c->rc = rc;
  c->dc = CreateCompatibleDC(target);
  c->bmp = CreateCompatibleBitmap(target, rc.right - rc.left > 0 ? rc.right - rc.left : 1,
                                  rc.bottom - rc.top > 0 ? rc.bottom - rc.top : 1);
  c->old = SelectObject(c->dc, c->bmp);
  SetBkMode(c->dc, TRANSPARENT);
  return c->dc;
}

static void canvas_end(Canvas *c) {
  BitBlt(c->target, c->rc.left, c->rc.top, c->rc.right - c->rc.left, c->rc.bottom - c->rc.top, c->dc, 0, 0, SRCCOPY);
  SelectObject(c->dc, c->old);
  DeleteObject(c->bmp);
  DeleteDC(c->dc);
}

static void text_at(HDC dc, const WCHAR *s, RECT r, int font, COLORREF col, UINT flags) {
  HGDIOBJ old = SelectObject(dc, g_fonts[font]);
  SetTextColor(dc, col);
  DrawTextW(dc, s, -1, &r, flags | DT_NOPREFIX);
  SelectObject(dc, old);
}

// ---- layout ----

static RECT card1(void) { RECT c; GetClientRect(g_wnd, &c); RECT r = {S(M), S(CARD1_Y), c.right - S(M), S(CARD1_Y + CARD1_H)}; return r; }
static RECT card2(void) { RECT c; GetClientRect(g_wnd, &c); RECT r = {S(M), S(CARD2_Y), c.right - S(M), S(CARD2_Y + CARD2_H)}; return r; }
static RECT url_field(void) { RECT k = card1(); RECT r = {k.left + S(PAD), k.top + S(44), k.right - S(PAD), k.top + S(80)}; return r; }
static RECT conn_field(void) {
  RECT k = card1();
  int x = k.left + S(PAD) + S(96), y = k.top + S(96);
  RECT r = {x, y, x + S(124), y + S(36)};
  return r;
}

static int line_h(int font) {
  HDC dc = GetDC(g_wnd);
  HGDIOBJ old = SelectObject(dc, g_fonts[font]);
  TEXTMETRICW tm;
  GetTextMetricsW(dc, &tm);
  SelectObject(dc, old);
  ReleaseDC(g_wnd, dc);
  return tm.tmHeight;
}

static void place(HWND h, RECT r) { MoveWindow(h, r.left, r.top, r.right - r.left, r.bottom - r.top, TRUE); }

static void layout(void) {
  RECT k1 = card1(), k2 = card2(), uf = url_field(), cf = conn_field(), c;
  GetClientRect(g_wnd, &c);
  int eh = line_h(F_BODY) + S(2);
  place(GetDlgItem(g_wnd, ID_LURL), (RECT){k1.left + S(PAD), k1.top + S(18), k1.right - S(PAD), k1.top + S(38)});
  place(g_url, (RECT){uf.left + S(12), (uf.top + uf.bottom - eh) / 2, uf.right - S(12), (uf.top + uf.bottom + eh) / 2});
  place(GetDlgItem(g_wnd, ID_LCONN), (RECT){k1.left + S(PAD), cf.top, cf.left - S(8), cf.bottom});
  place(g_minus, (RECT){cf.left + S(3), cf.top + S(3), cf.left + S(35), cf.bottom - S(3)});
  place(g_plus, (RECT){cf.right - S(35), cf.top + S(3), cf.right - S(3), cf.bottom - S(3)});
  place(g_conn, (RECT){cf.left + S(38), (cf.top + cf.bottom - eh) / 2, cf.right - S(38), (cf.top + cf.bottom + eh) / 2});
  place(GetDlgItem(g_wnd, ID_RANGE), (RECT){cf.right + S(10), cf.top, cf.right + S(90), cf.bottom});
  place(g_go, (RECT){k1.right - S(PAD) - S(148), cf.top, k1.right - S(PAD), cf.bottom});
  place(g_name, (RECT){k2.left + S(PAD), k2.top + S(16), k2.right - S(PAD) - S(70), k2.top + S(40)});
  place(g_pct, (RECT){k2.right - S(PAD) - S(70), k2.top + S(16), k2.right - S(PAD), k2.top + S(40)});
  place(g_prog, (RECT){k2.left + S(PAD), k2.top + S(50), k2.right - S(PAD), k2.top + S(58)});
  place(g_detail, (RECT){k2.left + S(PAD), k2.top + S(68), k2.right - S(PAD), k2.bottom - S(12)});
  place(g_footer, (RECT){S(M) + S(16), S(FOOT_Y), c.right - S(M) - S(80), S(CLIENT_H)});
  InvalidateRect(g_wnd, NULL, FALSE);
}

// ---- painting ----

static void paint(HDC target) {
  RECT c;
  GetClientRect(g_wnd, &c);
  Canvas cv;
  HDC dc = canvas_begin(&cv, target, c);
  FillRect(dc, &c, g_brBg);
  // Header: logo, name, tagline.
  int logo = S(40), top = S(20);
  draw_logo(dc, (RECT){S(M), top, S(M) + logo, top + logo});
  text_at(dc, APP_NAME, (RECT){S(M) + logo + S(12), top - S(3), c.right, top + S(24)}, F_TITLE, P.text, DT_SINGLELINE);
  text_at(dc, L"Fast downloads over up to 50 connections", (RECT){S(M) + logo + S(12), top + S(23), c.right, top + logo + S(4)},
          F_CAPTION, P.text2, DT_SINGLELINE);
  // Cards.
  shape(dc, card1(), S(8), P.surface, NOCOL, P.border, 1);
  shape(dc, card2(), S(8), P.surface, NOCOL, P.border, 1);
  // Input fields: a 2 px accent border while focused.
  HWND f = GetFocus();
  BOOL urlFocus = f == g_url, connFocus = f == g_conn;
  shape(dc, url_field(), S(4), P.field, NOCOL, urlFocus ? P.focus : P.control_border, urlFocus ? S(2) : 1);
  BOOL connOn = IsWindowEnabled(g_conn);
  shape(dc, conn_field(), S(4), P.field, NOCOL, connFocus ? P.focus : connOn ? P.control_border : P.border,
        connFocus ? S(2) : 1);
  // Footer: state dot and version.
  COLORREF dot = g_dot == DOT_OK ? P.success : g_dot == DOT_FAIL ? P.danger : g_dot == DOT_BUSY ? P.focus : P.text2;
  int mid = (S(FOOT_Y) + S(CLIENT_H)) / 2, rad = S(4);
  shape(dc, (RECT){S(M), mid - rad, S(M) + rad * 2, mid + rad}, rad, dot, NOCOL, NOCOL, 0);
  text_at(dc, VERSION_TEXT, (RECT){S(M), S(FOOT_Y), c.right - S(M), S(CLIENT_H)}, F_CAPTION, P.text2,
          DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
  canvas_end(&cv);
}

static void paint_progress(HWND h, HDC target) {
  RECT rc;
  GetClientRect(h, &rc);
  Canvas cv;
  HDC dc = canvas_begin(&cv, target, rc);
  FillRect(dc, &rc, g_brSurface);
  int rad = (rc.bottom - rc.top) / 2, w = rc.right - rc.left;
  shape(dc, rc, rad, P.track, NOCOL, NOCOL, 0);
  RECT fill = rc;
  if (g_marquee) {   // unknown length: a sliding segment, or a still one when animations are off
    int seg = w * 3 / 10, x = g_motion ? (int)((w + seg) * g_phase) - seg : (w - seg) / 2;
    fill.left = x < 0 ? 0 : x;
    fill.right = x + seg > w ? w : x + seg;
  } else fill.right = rc.left + (int)(w * g_shown + 0.5);
  if (fill.right - fill.left >= 1) {
    if (fill.right - fill.left < rad * 2 && !g_marquee) fill.right = fill.left + rad * 2;
    if (g_fail) shape(dc, fill, rad, P.danger, NOCOL, NOCOL, 0);
    else shape(dc, fill, rad, P.bar, P.hc ? NOCOL : P.bar_end, NOCOL, 0);
  }
  canvas_end(&cv);
}

// ---- owner-drawn buttons ----

static LRESULT CALLBACK hover_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref) {
  switch (msg) {
  case WM_MOUSEMOVE:
    if (!GetPropW(h, L"hot")) {
      SetPropW(h, L"hot", (HANDLE)1);
      TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE, h, 0};
      TrackMouseEvent(&t);
      InvalidateRect(h, NULL, FALSE);
    }
    break;
  case WM_MOUSELEAVE: RemovePropW(h, L"hot"); InvalidateRect(h, NULL, FALSE); break;
  case WM_ERASEBKGND: return 1;
  case WM_NCDESTROY: RemovePropW(h, L"hot"); RemoveWindowSubclass(h, hover_proc, id); break;
  }
  return DefSubclassProc(h, msg, wp, lp);
}

static void draw_button(const DRAWITEMSTRUCT *it) {
  Canvas cv;
  HDC dc = canvas_begin(&cv, it->hDC, it->rcItem);
  RECT rc = {0, 0, it->rcItem.right - it->rcItem.left, it->rcItem.bottom - it->rcItem.top};
  BOOL disabled = it->itemState & ODS_DISABLED, pressed = it->itemState & ODS_SELECTED;
  BOOL hot = GetPropW(it->hwndItem, L"hot") != NULL;
  BOOL focus = (it->itemState & ODS_FOCUS) && !(it->itemState & ODS_NOFOCUSRECT);
  UINT accel = (it->itemState & ODS_NOACCEL) ? DT_HIDEPREFIX : 0;
  if (it->CtlID == ID_GO) {
    FillRect(dc, &rc, g_brSurface);
    BOOL primary = g_state == IDLE;
    COLORREF text = disabled ? P.disabled : P.text;
    if (disabled) shape(dc, rc, S(4), P.surface, NOCOL, P.border, 1);
    else if (primary && P.hc) { shape(dc, rc, S(4), P.green, NOCOL, NOCOL, 0); text = P.on_green; }
    else if (primary) {   // brand green, darker when pressed, lighter on hover; navy text stays above 4.5:1
      COLORREF a = P.green, b = P.green_end;
      if (pressed) { a = HEX(0x2AA816); b = HEX(0x45C21A); }
      else if (hot) { a = P.green_end; b = P.green_end; }
      shape(dc, rc, S(4), a, b, NOCOL, 0);
      text = P.on_green;
    } else shape(dc, rc, S(4), pressed ? P.border : hot ? P.hover : P.surface, NOCOL, P.control_border, 1);
    if (focus) {
      RECT ring = rc;
      InflateRect(&ring, -S(1), -S(1));
      shape(dc, ring, S(4), NOCOL, NOCOL, primary && !P.hc ? P.on_green : P.focus, S(2));
    }
    WCHAR label[32];
    GetWindowTextW(it->hwndItem, label, 32);
    const WCHAR *glyph = primary ? L"" : L"";   // Download / Cancel in Segoe Fluent Icons / MDL2
    HDC m = dc;
    SIZE ts, gs = {0, 0};
    SelectObject(m, g_fonts[F_STRONG]);
    WCHAR plain[32]; int k = 0;
    for (WCHAR *s = label; *s && k < 31; s++) if (*s != L'&') plain[k++] = *s;
    plain[k] = 0;
    GetTextExtentPoint32W(m, plain, k, &ts);
    int gap = 0;
    if (g_iconFace) { SelectObject(m, g_fonts[F_ICON]); GetTextExtentPoint32W(m, glyph, 1, &gs); gap = S(8); }
    int x = (rc.right - gs.cx - gap - ts.cx) / 2;
    if (g_iconFace)
      text_at(dc, glyph, (RECT){x, 0, x + gs.cx, rc.bottom}, F_ICON, text, DT_SINGLELINE | DT_VCENTER);
    HGDIOBJ old = SelectObject(dc, g_fonts[F_STRONG]);
    SetTextColor(dc, text);
    RECT tr = {x + gs.cx + gap, 0, rc.right, rc.bottom};
    DrawTextW(dc, label, -1, &tr, DT_SINGLELINE | DT_VCENTER | accel);
    SelectObject(dc, old);
  } else {   // − and + inside the connections field
    FillRect(dc, &rc, g_brField);
    if (!disabled && (pressed || hot)) shape(dc, rc, S(3), pressed ? P.border : P.hover, NOCOL, NOCOL, 0);
    COLORREF col = disabled ? P.disabled : P.text;
    int cx = rc.right / 2, cy = rc.bottom / 2, arm = S(5), t = S(2) > 1 ? S(2) : 1;
    // Drawn bars rather than glyphs, so they sit exactly centred at every scale.
    shape(dc, (RECT){cx - arm, cy - t / 2, cx + arm, cy - t / 2 + t}, 0, col, NOCOL, NOCOL, 0);
    if (it->CtlID == ID_PLUS) shape(dc, (RECT){cx - t / 2, cy - arm, cx - t / 2 + t, cy + arm}, 0, col, NOCOL, NOCOL, 0);
  }
  canvas_end(&cv);
}

// ---- text fields ----

static void step(int d) {
  BOOL ok;
  int n = (int)GetDlgItemInt(g_wnd, ID_CONN, &ok, FALSE) + d;
  if (!ok) n = DEF_CONN;
  if (n < 1) n = 1;
  if (n > MAX_CONN) n = MAX_CONN;
  SetDlgItemInt(g_wnd, ID_CONN, n, FALSE);
  EnableWindow(g_minus, n > 1 && g_state == IDLE);
  EnableWindow(g_plus, n < MAX_CONN && g_state == IDLE);
}

static LRESULT CALLBACK conn_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref) {
  if (msg == WM_KEYDOWN && (wp == VK_UP || wp == VK_DOWN)) { step(wp == VK_UP ? 1 : -1); return 0; }
  if (msg == WM_KEYDOWN && (wp == VK_PRIOR || wp == VK_NEXT)) { step(wp == VK_PRIOR ? 5 : -5); return 0; }
  if (msg == WM_MOUSEWHEEL && IsWindowEnabled(h)) { step(GET_WHEEL_DELTA_WPARAM(wp) > 0 ? 1 : -1); return 0; }
  if (msg == WM_NCDESTROY) RemoveWindowSubclass(h, conn_proc, id);
  return DefSubclassProc(h, msg, wp, lp);
}

static LRESULT CALLBACK url_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref) {
  LRESULT r = DefSubclassProc(h, msg, wp, lp);
  if (msg == WM_PAINT && GetWindowTextLengthW(h) == 0) {   // placeholder in the palette's secondary colour
    HDC dc = GetDC(h);
    RECT rc;
    GetClientRect(h, &rc);
    rc.left += LOWORD(SendMessageW(h, EM_GETMARGINS, 0, 0));
    SetBkMode(dc, TRANSPARENT);
    text_at(dc, L"Paste a link, e.g. https://example.com/file.zip", rc, F_BODY, P.text2, DT_SINGLELINE | DT_VCENTER);
    ReleaseDC(h, dc);
  }
  if (msg == WM_NCDESTROY) RemoveWindowSubclass(h, url_proc, id);
  return r;
}

static void theme_children(void) {
  // Dark context menus and caret for the edit boxes (uxtheme, Windows 10 1903+), as File Explorer does.
  BOOL dark = P.dark && !P.hc;
  HWND eds[] = {g_url, g_conn};
  for (int i = 0; i < 2; i++) {
    if (g_allowDark) g_allowDark(eds[i], dark);
    SetWindowTheme(eds[i], dark ? L"DarkMode_CFD" : NULL, NULL);
  }
}

static void apply_window(void) {
  BOOL dark = P.dark && !P.hc;
  if (g_allowDark) g_allowDark(g_wnd, dark);
  if (FAILED(DwmSetWindowAttribute(g_wnd, 20, &dark, sizeof dark))) DwmSetWindowAttribute(g_wnd, 19, &dark, sizeof dark);
  DWORD corner = 2, caption = P.hc ? 0xFFFFFFFF : P.bg, ctext = P.hc ? 0xFFFFFFFF : P.text;
  DwmSetWindowAttribute(g_wnd, 33, &corner, sizeof corner);    // rounded corners
  DwmSetWindowAttribute(g_wnd, 35, &caption, sizeof caption);  // Windows 11: title bar matches the window
  DwmSetWindowAttribute(g_wnd, 36, &ctext, sizeof ctext);
  theme_children();
}

static void init_dark_mode(void) {
  typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW *);
  RtlGetVersionFn ver = (RtlGetVersionFn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
  OSVERSIONINFOW vi = {sizeof vi};
  if (!ver || ver(&vi) != 0 || vi.dwBuildNumber < 18362) return;
  HMODULE ux = LoadLibraryExW(L"uxtheme.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!ux) return;
  typedef int(WINAPI * SetModeFn)(int);
  SetModeFn mode = (SetModeFn)(void *)GetProcAddress(ux, MAKEINTRESOURCEA(135));
  g_allowDark = (AllowDarkFn)(void *)GetProcAddress(ux, MAKEINTRESOURCEA(133));
  if (!mode || !g_allowDark) { g_allowDark = NULL; return; }
  mode(1);   // follow the Windows app theme
}

// ---- state ----

static void fmt_size(double b, WCHAR *out) {
  const WCHAR *u[] = {L"bytes", L"KB", L"MB", L"GB", L"TB"};
  int i = 0;
  while (b >= 1024 && i < 4) { b /= 1024; i++; }
  swprintf(out, 32, i ? L"%.1f %ls" : L"%.0f %ls", b, u[i]);
}

static void fmt_time(double s, WCHAR *out) {
  long t = (long)(s + 0.5);
  if (t < 60) swprintf(out, 32, L"%ld s", t);
  else if (t < 3600) swprintf(out, 32, L"%ld min %ld s", t / 60, t % 60);
  else swprintf(out, 32, L"%ld h %ld min", t / 3600, t % 3600 / 60);
}

static void set_state(int dot, const WCHAR *footer) {
  g_dot = dot;
  SetWindowTextW(g_footer, footer);
  RECT c;
  GetClientRect(g_wnd, &c);
  RECT foot = {0, S(FOOT_Y), c.right, c.bottom};
  InvalidateRect(g_wnd, &foot, FALSE);
}

static void set_progress(double v, BOOL marquee) {
  g_target = v < 0 ? 0 : v > 1 ? 1 : v;
  if (!g_motion || g_target < g_shown) g_shown = g_target;
  g_marquee = marquee;
  SendMessageW(g_prog, PBM_SETPOS, (WPARAM)(g_target * 1000), 0);   // value for screen readers
  InvalidateRect(g_prog, NULL, FALSE);
}

static void set_busy(int state) {
  g_state = state;
  BOOL idle = state == IDLE;
  SendMessageW(g_url, EM_SETREADONLY, !idle, 0);
  EnableWindow(g_conn, idle);
  step(0);
  SetWindowTextW(g_go, idle ? L"&Download" : L"&Cancel");
  EnableWindow(g_go, TRUE);
  InvalidateRect(g_go, NULL, FALSE);
  if (idle) {
    SetWindowTextW(g_wnd, APP_NAME);
    KillTimer(g_wnd, 2);
    g_shown = g_target;   // land exactly on the final value
    InvalidateRect(g_prog, NULL, FALSE);
  } else SetTimer(g_wnd, 2, 30, NULL);   // progress easing and the sliding segment
  InvalidateRect(g_wnd, NULL, FALSE);
}

static void start(void) {
  WCHAR url[URL_MAX];
  GetWindowTextW(g_url, url, URL_MAX);
  WCHAR *u = url;
  while (*u == L' ' || *u == L'\t') u++;
  for (size_t l = wcslen(u); l && (u[l - 1] == L' ' || u[l - 1] == L'\t'); ) u[--l] = 0;
  g_fail = FALSE;
  if (!*u) { SetWindowTextW(g_detail, L"Paste a link to a file first."); SetFocus(g_url); return; }
  WCHAR full[URL_MAX + 8];
  swprintf(full, URL_MAX + 8, wcsstr(u, L"://") ? L"%ls" : L"https://%ls", u);
  engine_reset();
  if (!crack(full)) {
    SetWindowTextW(g_detail, L"That is not a valid http:// or https:// link.");
    set_state(DOT_FAIL, L"Check the link");
    SetFocus(g_url);
    return;
  }
  step(0);
  dl.nconn = (int)GetDlgItemInt(g_wnd, ID_CONN, NULL, FALSE);
  WCHAR msg[300];
  swprintf(msg, 300, L"Connecting to %ls…", dl.host);
  SetWindowTextW(g_name, msg);
  SetWindowTextW(g_pct, L"");
  SetWindowTextW(g_detail, L"Asking the server for the file’s size and name.");
  set_state(DOT_BUSY, L"Connecting");
  g_shown = 0;
  set_progress(0, TRUE);
  set_busy(PROBING);
  g_worker = CreateThread(NULL, 0, probe_thread, g_wnd, 0, NULL);
}

static void finish(void) {
  WCHAR msg[MAX_PATH * 2 + 200], a[32], b[32], c[32];
  KillTimer(g_wnd, 1);
  if (dl.errSet) {
    g_fail = TRUE;
    set_progress(1, FALSE);
    g_shown = 1;
    SetWindowTextW(g_pct, L"");
    SetWindowTextW(g_detail, dl.err);
    set_state(DOT_FAIL, L"Download failed");
  } else if (dl.stop) {
    set_progress(0, FALSE);
    SetWindowTextW(g_pct, L"");
    SetWindowTextW(g_detail, dl.file[0] ? L"The partial file was deleted." : L"Nothing was saved.");
    set_state(DOT_IDLE, L"Cancelled");
  } else {
    double secs = (GetTickCount() - g_startTick) / 1000.0;
    if (secs < 0.1) secs = 0.1;
    fmt_size((double)dl.done, a); fmt_time(secs, b); fmt_size(dl.done / secs, c);
    swprintf(msg, MAX_PATH * 2 + 200, L"%ls in %ls at %ls/s\nSaved to %ls", a, b, c, dl.file);
    set_progress(1, FALSE);
    SetWindowTextW(g_pct, L"100%");
    SetWindowTextW(g_detail, msg);
    set_state(DOT_OK, L"Download complete");
    if (GetForegroundWindow() != g_wnd) FlashWindow(g_wnd, TRUE);
  }
  if (!dl.file[0]) SetWindowTextW(g_name, dl.errSet ? L"Could not reach the file" : L"No download yet");
  if (g_worker) { CloseHandle(g_worker); g_worker = NULL; }
  set_busy(IDLE);
}

static void probed(void) {
  if (g_worker) { CloseHandle(g_worker); g_worker = NULL; }
  if (!dl.probed || dl.stop) { finish(); return; }
  WCHAR path[MAX_PATH * 2];
  swprintf(path, MAX_PATH * 2, L"%ls\\%ls", g_dir, dl.name);
  OPENFILENAMEW of = {sizeof of};
  of.hwndOwner = g_wnd;
  of.lpstrFilter = L"All files\0*.*\0";
  of.lpstrFile = path;
  of.nMaxFile = MAX_PATH * 2;
  of.lpstrTitle = L"Save download as";
  of.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
  if (!GetSaveFileNameW(&of)) {
    probe_release();
    set_progress(0, FALSE);
    SetWindowTextW(g_name, L"No download yet");
    SetWindowTextW(g_detail, L"Paste a link above, choose how many connections, then press Download.");
    set_state(DOT_IDLE, L"Ready");
    set_busy(IDLE);
    return;
  }
  wcscpy(dl.file, path);
  lstrcpynW(g_dir, path, of.nFileOffset ? of.nFileOffset : 1);   // remember the folder for next time
  SetWindowTextW(g_name, path + of.nFileOffset);
  SetWindowTextW(g_detail, L"Starting…");
  set_progress(0, dl.total < 0);
  g_lastDone = 0; g_speed = 0;
  g_startTick = g_lastTick = GetTickCount();
  set_state(DOT_BUSY, L"Downloading");
  set_busy(RUNNING);
  SetTimer(g_wnd, 1, 500, NULL);
  g_worker = CreateThread(NULL, 0, run_thread, g_wnd, 0, NULL);
}

static void tick(void) {
  DWORD now = GetTickCount();
  LONG64 done = dl.done;
  double inst = (done - g_lastDone) * 1000.0 / (now - g_lastTick ? now - g_lastTick : 1);
  g_speed = g_speed ? 0.7 * g_speed + 0.3 * inst : inst;
  g_lastDone = done; g_lastTick = now;
  int active = 0;
  for (int i = 0; i < dl.nseg; i++)
    if (dl.seg[i].live) active++;
  WCHAR msg[300], a[32], b[32], c[32], t[48] = L"", title[MAX_PATH + 64], pct[8];
  fmt_size((double)done, a); fmt_size(g_speed, c);
  if (dl.total > 0) {
    int per = (int)(done * 100 / dl.total);
    set_progress((double)done / dl.total, FALSE);
    fmt_size((double)dl.total, b);
    if (g_speed > 1) { fmt_time((dl.total - done) / g_speed, t); wcscat(t, L" left"); }
    swprintf(msg, 300, L"%ls of %ls  ·  %ls/s  ·  %d connection%ls  ·  %ls", a, b, c, active,
             active == 1 ? L"" : L"s", t[0] ? t : L"working out time left");
    swprintf(pct, 8, L"%d%%", per);
    SetWindowTextW(g_pct, pct);
    swprintf(title, MAX_PATH + 64, L"%d%% – %ls – " APP_NAME, per, dl.name);
    SetWindowTextW(g_wnd, title);
  } else
    swprintf(msg, 300, L"%ls  ·  %ls/s  ·  size not given by the server", a, c);
  if (!dl.ranges && dl.nconn > 1) wcscat(msg, L"\nThis server does not allow split downloads, so 1 connection is used.");
  SetWindowTextW(g_detail, msg);
}

static void animate(void) {
  BOOL dirty = FALSE;
  if (g_marquee && g_motion) { g_phase += 0.012; if (g_phase > 1) g_phase = 0; dirty = TRUE; }
  if (g_shown < g_target) {
    g_shown += (g_target - g_shown) * 0.25 + 0.001;
    if (g_shown > g_target) g_shown = g_target;
    dirty = TRUE;
  }
  if (dirty) InvalidateRect(g_prog, NULL, FALSE);
}

static void cancel(void) {
  if (g_state == IDLE) return;
  InterlockedExchange(&dl.stop, 1);
  SetWindowTextW(g_detail, L"Stopping the connections…");
  set_state(DOT_BUSY, L"Cancelling");
  EnableWindow(g_go, FALSE);
}

static LRESULT CALLBACK prog_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref) {
  if (msg == WM_PAINT) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    paint_progress(h, dc);
    EndPaint(h, &ps);
    return 0;
  }
  if (msg == WM_ERASEBKGND) return 1;
  if (msg == WM_NCDESTROY) RemoveWindowSubclass(h, prog_proc, id);
  return DefSubclassProc(h, msg, wp, lp);
}

static void retheme(void) {
  load_palette();
  apply_window();
  RedrawWindow(g_wnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_FRAME);
}

static void set_fonts(void) {
  make_fonts();
  for (HWND c = GetWindow(g_wnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
    int id = GetDlgCtrlID(c);
    int f = id == ID_LURL || id == ID_NAME || id == ID_PCT || id == ID_GO ? F_STRONG : id == ID_RANGE ? F_CAPTION : F_BODY;
    SendMessageW(c, WM_SETFONT, (WPARAM)g_fonts[f], TRUE);
  }
  SendMessageW(g_url, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, 0);
}

static HWND child(const WCHAR *cls, const WCHAR *text, DWORD style, int id, HINSTANCE hi) {
  return CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, g_wnd, (HMENU)(INT_PTR)id, hi, NULL);
}

static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
  case WM_CREATE: {
    g_wnd = h;
    g_dpi = GetDpiForWindow(h);
    HINSTANCE hi = ((CREATESTRUCTW *)lp)->hInstance;
    // Creation order is the tab and screen-reader order; each label names the field after it.
    child(L"STATIC", L"Download &URL", 0, ID_LURL, hi);
    g_url = child(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, ID_URL, hi);
    SendMessageW(g_url, EM_SETLIMITTEXT, URL_MAX - 9, 0);
    SetWindowSubclass(g_url, url_proc, 1, 0);
    child(L"STATIC", L"&Connections", SS_CENTERIMAGE, ID_LCONN, hi);
    g_minus = child(L"BUTTON", L"Fewer connections", BS_OWNERDRAW, ID_MINUS, hi);
    g_conn = child(L"EDIT", L"20", WS_TABSTOP | ES_NUMBER | ES_CENTER, ID_CONN, hi);
    SendMessageW(g_conn, EM_SETLIMITTEXT, 2, 0);
    SetWindowSubclass(g_conn, conn_proc, 1, 0);
    g_plus = child(L"BUTTON", L"More connections", BS_OWNERDRAW, ID_PLUS, hi);
    child(L"STATIC", L"1 to 50", SS_CENTERIMAGE, ID_RANGE, hi);
    g_go = child(L"BUTTON", L"&Download", WS_TABSTOP | BS_OWNERDRAW, ID_GO, hi);
    HWND btns[] = {g_minus, g_plus, g_go};
    for (int i = 0; i < 3; i++) SetWindowSubclass(btns[i], hover_proc, 1, 0);
    g_name = child(L"STATIC", L"No download yet", SS_NOPREFIX | SS_ENDELLIPSIS, ID_NAME, hi);
    g_pct = child(L"STATIC", L"", SS_RIGHT, ID_PCT, hi);
    g_prog = child(PROGRESS_CLASSW, L"Progress", 0, ID_PROG, hi);
    SendMessageW(g_prog, PBM_SETRANGE32, 0, 1000);
    SetWindowSubclass(g_prog, prog_proc, 1, 0);
    g_detail = child(L"STATIC", L"Paste a link above, choose how many connections, then press Download.", SS_NOPREFIX,
                     ID_DETAIL, hi);
      g_footer = child(L"STATIC", L"Ready", SS_NOPREFIX | SS_CENTERIMAGE, ID_STATE, hi);
    set_fonts();
    apply_window();
    return 0;
  }
  case WM_SIZE: layout(); return 0;
  case WM_GETMINMAXINFO: {
    MINMAXINFO *mm = (MINMAXINFO *)lp;
    RECT r = {0, 0, S(500), S(CLIENT_H)};
    AdjustWindowRectExForDpi(&r, GetWindowLongW(h, GWL_STYLE), FALSE, 0, g_dpi);
    mm->ptMinTrackSize.x = r.right - r.left;
    mm->ptMinTrackSize.y = mm->ptMaxTrackSize.y = r.bottom - r.top;   // only the width is resizable
    return 0;
  }
  case WM_DPICHANGED: {
    g_dpi = HIWORD(wp);
    RECT *r = (RECT *)lp;
    set_fonts();
    SetWindowPos(h, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
    layout();
    return 0;
  }
  case WM_SETTINGCHANGE:
    if (lp && !lstrcmpiW((const WCHAR *)lp, L"ImmersiveColorSet")) retheme();
    return 0;
  case WM_SYSCOLORCHANGE: retheme(); return 0;
  case WM_ERASEBKGND: return 1;
  case WM_PAINT: {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    paint(dc);
    EndPaint(h, &ps);
    return 0;
  }
  case WM_CTLCOLORSTATIC: {   // labels sit on cards or the footer; read-only/disabled edits on their field
    HWND c = (HWND)lp;
    HDC dc = (HDC)wp;
    int id = GetDlgCtrlID(c);
    COLORREF col = P.text, bk = P.surface;
    HBRUSH br = g_brSurface;
    if (c == g_url || c == g_conn) { bk = P.field; br = g_brField; col = c == g_conn ? P.disabled : P.text2; }
    else if (id == ID_STATE) { bk = P.bg; br = g_brBg; col = P.text2; }
    else if (id == ID_DETAIL) col = g_fail ? P.danger : P.text2;
    else if (id == ID_RANGE) col = P.text2;
    else if (id == ID_NAME && g_state == IDLE && g_dot == DOT_IDLE && !dl.file[0]) col = P.text2;
    SetTextColor(dc, col);
    SetBkColor(dc, bk);
    return (LRESULT)br;
  }
  case WM_CTLCOLOREDIT:
    SetTextColor((HDC)wp, P.text);
    SetBkColor((HDC)wp, P.field);
    return (LRESULT)g_brField;
  case WM_DRAWITEM: draw_button((const DRAWITEMSTRUCT *)lp); return TRUE;
  case DM_GETDEFID:   // Enter in a text box starts a download, but never cancels one
    return g_state == IDLE ? MAKELRESULT(ID_GO, DC_HASDEFID) : 0;
  case WM_COMMAND:
    switch (LOWORD(wp)) {
    case ID_GO: if (g_state == IDLE) start(); else cancel(); break;
    case ID_MINUS: step(-1); break;
    case ID_PLUS: step(1); break;
    case IDCANCEL: cancel(); break;
    case ID_URL:
    case ID_CONN:
      if (HIWORD(wp) == EN_SETFOCUS || HIWORD(wp) == EN_KILLFOCUS) {
        if (LOWORD(wp) == ID_CONN && HIWORD(wp) == EN_KILLFOCUS) step(0);
        RECT f = LOWORD(wp) == ID_URL ? url_field() : conn_field();
        InflateRect(&f, S(2), S(2));
        InvalidateRect(h, &f, FALSE);
      }
      break;
    }
    return 0;
  case WM_TIMER:
    if (wp == 1) tick(); else animate();
    return 0;
  case WM_APP + 1: probed(); return 0;
  case WM_APP + 2: finish(); return 0;
  case WM_CLOSE:
    if (g_state != IDLE &&
        MessageBoxW(h, L"A download is in progress. Stop it and close?", APP_NAME,
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
      return 0;
    DestroyWindow(h);
    return 0;
  case WM_DESTROY: PostQuitMessage(0); return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE prev, PWSTR cmd, int show) {
  SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
  CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  INITCOMMONCONTROLSEX icc = {sizeof icc, ICC_STANDARD_CLASSES | ICC_PROGRESS_CLASS};
  InitCommonControlsEx(&icc);
  GdiplusStartupInput gin = {1, NULL, FALSE, FALSE};
  GdiplusStartup(&g_gdip, &gin, NULL);
  if (!engine_init()) { MessageBoxW(NULL, L"Windows networking (WinHTTP) is not available.", APP_NAME, MB_ICONERROR); return 1; }
  PWSTR dl_dir;
  if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Downloads, 0, NULL, &dl_dir))) {
    lstrcpynW(g_dir, dl_dir, MAX_PATH);
    CoTaskMemFree(dl_dir);
  }
  init_dark_mode();
  g_variable = has_font(L"Segoe UI Variable Text");
  g_iconFace = has_font(L"Segoe Fluent Icons") ? L"Segoe Fluent Icons" : has_font(L"Segoe MDL2 Assets") ? L"Segoe MDL2 Assets" : NULL;
  load_palette();
  load_logo(hi);
  WNDCLASSEXW wc = {sizeof wc};
  wc.lpfnWndProc = wndproc;
  wc.hInstance = hi;
  wc.hIcon = LoadIconW(hi, MAKEINTRESOURCEW(1));
  wc.hIconSm = (HICON)LoadImageW(hi, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                 GetSystemMetrics(SM_CYSMICON), 0);
  wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
  wc.lpszClassName = L"ULDownloadManager";
  RegisterClassExW(&wc);
  DWORD style = (WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX) | WS_CLIPCHILDREN;
  HWND h = CreateWindowExW(0, wc.lpszClassName, APP_NAME, style, CW_USEDEFAULT, CW_USEDEFAULT, 100, 100,
                           NULL, NULL, hi, NULL);
  if (!h) return 1;
  RECT r = {0, 0, S(600), S(CLIENT_H)};
  AdjustWindowRectExForDpi(&r, style, FALSE, 0, g_dpi);
  SetWindowPos(h, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
  ShowWindow(h, show);
  SetFocus(g_url);
  MSG m;
  while (GetMessageW(&m, NULL, 0, 0) > 0)
    if (!IsDialogMessageW(h, &m)) { TranslateMessage(&m); DispatchMessageW(&m); }
  if (g_state == RUNNING && g_worker) {   // closed mid-download: stop, and let the worker delete the partial file
    InterlockedExchange(&dl.stop, 1);
    if (WaitForSingleObject(g_worker, 3000) != WAIT_OBJECT_0) DeleteFileW(dl.file);
  }
  if (g_logo) GdipDisposeImage((GpImage *)g_logo);
  GdiplusShutdown(g_gdip);
  return 0;
}
#endif
