// Test-only GUI driver: drive.exe fill URL CONNS | click | save | close | text
#include <windows.h>
#include <stdio.h>
static HWND app(void) { return FindWindowW(L"ULDownloadManager", NULL); }
int wmain(int argc, wchar_t **argv) {
  HWND h = app();
  if (!h) { puts("no window"); return 1; }
  if (!wcscmp(argv[1], L"fill")) {
    SetDlgItemTextW(h, 101, argv[2]);
    SetDlgItemTextW(h, 103, argv[3]);
  } else if (!wcscmp(argv[1], L"click")) {
    PostMessageW(GetDlgItem(h, 106), BM_CLICK, 0, 0);
  } else if (!wcscmp(argv[1], L"save")) {   // accept the Save dialog
    HWND d = NULL;
    for (int i = 0; i < 50 && !(d = FindWindowW(L"#32770", NULL)); i++) Sleep(100);
    if (!d) { puts("no dialog"); return 1; }
    PostMessageW(d, WM_COMMAND, IDOK, 0);
  } else if (!wcscmp(argv[1], L"text")) {
    wchar_t t[600]; char u[1800];
    GetDlgItemTextW(h, 110, t, 600);
    WideCharToMultiByte(CP_UTF8, 0, t, -1, u, sizeof u, NULL, NULL);
    printf("%s\n", u);
  } else if (!wcscmp(argv[1], L"close")) PostMessageW(h, WM_CLOSE, 0, 0);
  return 0;
}
