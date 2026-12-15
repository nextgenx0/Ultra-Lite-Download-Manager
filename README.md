<div align="center">

<img src="logo.png" width="112" alt="UL Download Manager logo">

# UL Download Manager

**An ultra-lite download manager for Windows that splits a file across up to 50 connections.**

One 260 KB `.exe`. No installer, no runtime, no dependencies, no telemetry.

[![Platform](https://img.shields.io/badge/platform-Windows%2010%20%7C%2011-0A5AD8)](#requirements)
[![Size](https://img.shields.io/badge/exe-260%20KB-3BD11F)](#download)
[![Language](https://img.shields.io/badge/written%20in-C%20%2B%20Win32-061230)](#how-it-works)
[![Dependencies](https://img.shields.io/badge/dependencies-none-3BD11F)](#how-it-works)
[![License](https://img.shields.io/badge/license-MIT-0A5AD8)](LICENSE)

<img src="docs/screenshots/hero.png" alt="UL Download Manager in light and dark mode" width="100%">

</div>

---

## Why

Plenty of servers cap the speed of each connection, not the total. A normal browser download uses one connection, so it
gets one share. UL Download Manager asks for the file in parts, all at the same time, and writes each part straight into
its place in the file. On a capped server that turns 32 seconds into under 2.

## 1 connection vs 20

The same 20 MB file from a server that limits every connection to about 0.6 MB/s, in the real app:

<table>
<tr>
<th width="50%">1 connection</th>
<th width="50%">20 connections</th>
</tr>
<tr>
<td><img src="docs/screenshots/one-connection.png" alt="1 connection: about 0.6 MB/s, about half a minute left"></td>
<td><img src="docs/screenshots/twenty-connections.png" alt="20 connections: over 10 MB/s, about a second left"></td>
</tr>
</table>

### Measured

| Test | 1 connection | 20 connections | Speed-up |
| --- | ---: | ---: | ---: |
| 20 MB, server caps each connection at ~0.6 MB/s | 32.1 s (0.62 MB/s) | **1.7 s (11.8 MB/s)** | **18.9×** |
| 100 MB public test file ([thinkbroadband](https://www.thinkbroadband.com/download), UK), average of 3 runs | 1.03 s (97 MB/s) | **0.66 s (152 MB/s)** | **1.6×** |

```mermaid
xychart-beta
    title "20 MB from a per-connection-capped server (seconds, lower is better)"
    x-axis ["1 connection", "20 connections"]
    y-axis "seconds" 0 --> 35
    bar [32.1, 1.7]
```

<sub>Measured 2026-12-15 with the download engine's test build (`build/litedl-test.exe`) on a datacenter server with a
very fast link, which is why a single connection already does well on the public file. Runs alternated 1 and 20
connections. Every download was checked byte for byte. Your numbers depend on your line and the server; the gain is
largest on slow or capped servers and smallest when one connection already fills your line. Script:
[`test/bench.sh`](test/bench.sh).</sub>

## Features

- **1 to 50 connections**, 20 by default. Small files use fewer, as no part is smaller than 256 KB.
- **Picks the file name** from the server (`Content-Disposition`, including UTF-8 names such as `résumé.pdf`) or the
  link, then shows the normal Windows *Save as* dialog, starting in your Downloads folder.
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

<details>
<summary><b>More screenshots</b></summary>

| | |
| --- | --- |
| ![Ready, light](docs/screenshots/light-idle.png) | ![Done, light](docs/screenshots/light-done.png) |
| ![Downloading at 150 % scale](docs/screenshots/light-downloading-150.png) | ![Failed, dark](docs/screenshots/dark-error.png) |

</details>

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
                ┌───────────── probe: GET bytes=0-0 ─────────────┐
 link ──► WinHTTP                                                 ▼
                206 + Content-Range: size known, parts allowed    200: one connection
                         │
                         ▼
     pre-sized sparse file ◄── part 1 ── connection 1   (Range: bytes=0-1048575)
                           ◄── part 2 ── connection 2   (Range: bytes=1048576-…)
                           ◄── …
                           ◄── part N ── connection N   each part writes at its own offset,
                                                        resumes from its last byte if dropped
```

- Plain **C and the Win32 API**: one source file, [`litedl.c`](litedl.c), about 1,200 lines.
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
| Redirect | followed |
| `404` | reported as "The server replied HTTP 404."; no file left behind |
| UTF-8 file name in `Content-Disposition` | `résumé.pdf` |

`test/gui_shots.sh` drives the real window under Wine at 100 % and 150 % scale, in light and dark, and takes the
screenshots in this README.

## Be polite

More connections are not free for the server. Some servers limit or temporarily block clients that open many at once;
if downloads start failing, use fewer. 4 to 8 is often plenty, and 1 is right for servers that ask for it.

## License

[MIT](LICENSE)
