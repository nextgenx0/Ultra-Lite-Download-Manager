<div align="center">

<img src="logo.png" width="112" alt="UL Download Manager logo">

# UL Download Manager

**An ultra-lite download manager for Windows that splits a file across up to 50 connections.**

One 261 KB `.exe`. No installer, no runtime, no dependencies, no telemetry.

[![Platform](https://img.shields.io/badge/platform-Windows%2010%20%7C%2011-0A5AD8)](#requirements)
[![Size](https://img.shields.io/badge/exe-261%20KB-3BD11F)](#download)
[![Language](https://img.shields.io/badge/written%20in-C%20%2B%20Win32-061230)](#how-it-works)
[![Dependencies](https://img.shields.io/badge/dependencies-none-3BD11F)](#how-it-works)
[![License](https://img.shields.io/badge/license-MIT-0A5AD8)](LICENSE)

<img src="docs/screenshots/best.png" alt="UL Download Manager: 100 MB from Tokyo in 8 s at 12.8 MB/s over 20 connections" width="600">

<sub>A real download: 100 MB from a public test server in Tokyo, 20 connections.</sub>

</div>

---

## Why

A single connection to a distant server is slow, however fast your line is: each one is held back by the round trip
and by any per-connection limit on the server. UL Download Manager asks for the file in parts, all at the same time,
and writes each part straight into its place in the file.

## Real results: 1 connection vs 20

The same public 100 MB test files, downloaded with 1 and then 20 connections, twice each:

| Server | 1 connection | 20 connections | Speed-up |
| --- | ---: | ---: | ---: |
| Singapore ([Vultr](https://sgp-ping.vultr.com/)) | 55.5 s (95.7 / 15.4) | **9.1 s** (7.6 / 10.6) | **6.1×** |
| Tokyo ([Vultr](https://hnd-jp-ping.vultr.com/)) | 68.8 s (78.1 / 59.6) | **13.4 s** (11.3 / 15.5) | **5.1×** |
| Sydney ([Vultr](https://syd-au-ping.vultr.com/)) | 23.6 s (10.5 / 36.6) | **12.9 s** (10.4 / 15.4) | **1.8×** |
| Helsinki ([Hetzner](https://hel1-speed.hetzner.com/)) | 2.8 s (2.6 / 3.0) | 2.8 s (2.4 / 3.1) | 1.0× |
| London ([thinkbroadband](https://www.thinkbroadband.com/download)) | 2.6 s (2.6 / 2.5) | 2.7 s (3.0 / 2.5) | 1.0× |

```mermaid
xychart-beta
    title "100 MB from Tokyo and Singapore (average seconds, lower is better)"
    x-axis ["Tokyo, 1", "Tokyo, 20", "Singapore, 1", "Singapore, 20"]
    y-axis "seconds" 0 --> 70
    bar [68.8, 13.4, 55.5, 9.1]
```

<sub>Measured 2026-12-15 from a server in Europe with a fast datacenter link, using the download engine's test build
and [`test/bench.sh`](test/bench.sh). Runs alternated 1 and 20 connections; every download completed in full. Times
vary with the route and the time of day, so both runs are shown. Nearby servers are already fast over one connection
from a datacenter, so 20 make no difference there; far-away servers are where they pay off. Hetzner limits how often a
client may open requests (it answers `429`): UL Download Manager keeps the first request open and lets connections that
got in carry the parts the server refused, so 20 connections are never slower than one there.</sub>

## Features

- **1 to 50 connections**, 20 by default. Small files use fewer, as no part is smaller than 256 KB.
- **Picks the file name** from the server (`Content-Disposition`, including UTF-8 names such as `résumé.pdf`) or the
  link, then shows the normal Windows *Save as* dialog, starting in your Downloads folder.
- **Copes with servers that limit connections.** When a server turns some connections away (`429`, `503`), the
  connections it accepted carry on into those parts on the same stream, with no extra requests.
- **Keeps going when connections drop.** Each part resumes from its last byte, up to 8 tries with back-off, so a flaky
  server or a `503 busy` does not end the download.
- **Works with any server.** If a server cannot send parts, it falls back to one connection and says so. Downloads with
  no stated size work too.
- **Live progress**: percentage, size, speed, active connections and time left; the percentage is in the window title
  and the taskbar button flashes when a download finishes in the background.
- **Never leaves junk behind.** Cancelling, a failed download or closing mid-download deletes the partial file.
- **Follows Windows**: light and dark mode, high contrast with system colours, and sharp at every display scale
  (per-monitor DPI).
- **Keyboard first**: Enter downloads, Esc cancels, Alt+U and Alt+C jump to the fields, Up/Down/Page Up/Page Down or the
  mouse wheel change the connection count.
- **Screen reader friendly**: every control has a name and the progress bar reports its value.


## Download

Get **`ULDownloadManager.exe`** from the [latest release](../../releases/latest) and run it. Nothing is installed and
nothing is written outside the files you save.

> The exe is not code-signed, so Windows SmartScreen may say it "protected your PC" the first time. Choose
> **More info → Run anyway**, or build it yourself from source (below).

### Requirements

Windows 10 (version 1607 or later) or Windows 11, 64-bit.

## How to use

1. Paste a link into **Download URL**.
2. Set **Connections** (or leave it at 20).
3. Press **Download** (or Enter) and choose where to save.

## How it works

```
                ┌─── first request: GET bytes=0- (kept open) ────┐
 link ──► WinHTTP                                                 ▼
                206 + Content-Range: size known, parts allowed    200: one connection
                         │
                         ▼
     pre-sized sparse file ◄── part 1 ── connection 1   (the first request, still streaming)
                           ◄── part 2 ── connection 2   (Range: bytes=5242880-)
                           ◄── …
                           ◄── part N ── connection N   each part writes at its own offset,
                                                        resumes from its last byte if dropped, and
                                                        runs on into the next part if the server
                                                        turned that part's connection away
```

- Plain **C and the Win32 API**: one source file, [`litedl.c`](litedl.c), about 1,300 lines.
- Networking is Windows' own **WinHTTP**: HTTPS, redirects, system proxy settings and TLS 1.2/1.3 come from Windows.
- The file is created at full size as a **sparse file**, so a part far into the file never waits for Windows to fill
  the gap with zeros.
- Each connection runs on its own thread with its own file handle and writes with positional I/O; progress is one
  atomic counter that the window reads twice a second.
- The window is drawn with GDI+ for smooth rounded shapes; colours come from the app icon and switch with the Windows
  theme.
- Statically linked with mingw-w64: the exe only uses DLLs that ship with Windows.

## Build from source

On Linux (or WSL) with mingw-w64:

```sh
sudo apt install mingw-w64          # Debian / Ubuntu
./build.sh                          # → dist/ULDownloadManager.exe and build/litedl-test.exe
```

The build uses `-Wall -Wextra -Werror`. `make_icon.py` (Pillow) regenerates `litedl.ico` from `icon.png`.

## Tests

`test/run_tests.sh` (set `WINE_ROOT` if Wine is not in `/usr`) runs the engine under Wine against a local server ([`test/server.py`](test/server.py)) and checks
every downloaded byte:

| Case | Checks |
| --- | --- |
| 20 and 50 connections | file identical; server saw 20 / 50 requests at the same time |
| 1 connection | file identical |
| Server without range support | falls back to 1 connection |
| No `Content-Length` | reads to the end with 1 connection |
| Connections dropped mid-part | every part resumes; file identical |
| Server refuses more than 4 connections (`503`) | retries until done; file identical |
| Server allows 1 connection at a time (`429`) | completes; file identical |
| Burst of 5 requests, then 1 per 10 s (`429`), like Hetzner | completes; file identical |
| Redirect | followed |
| `404` | reported as "The server replied HTTP 404."; no file left behind |
| UTF-8 file name in `Content-Disposition` | `résumé.pdf` |

`test/gui_shots.sh` drives the real window under Wine at 100 % and 150 % scale, in light and dark, against a real
public test file, and takes the screenshot in this README.

## Be polite

More connections are not free for the server. Some servers limit or temporarily block clients that open many at once;
if downloads start failing, use fewer. 4 to 8 is often plenty, and 1 is right for servers that ask for it.

## License

[MIT](LICENSE)
