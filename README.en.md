<h1 align="center">FlowScope</h1>

<p align="center">A native Windows traffic monitor with <strong>very low CPU and memory usage</strong>. Track live speeds, top apps and usage history.</p>
<p align="center"><a href="README.md">简体中文</a> · <strong>English</strong></p>

<p align="center">
  <a href="https://github.com/cmj666-05/FlowScope/releases/latest"><img alt="Release" src="https://img.shields.io/github/v/release/cmj666-05/FlowScope?label=FlowScope&amp;color=18794e"></a>
  <img alt="Windows 10 and 11 x64" src="https://img.shields.io/badge/Windows-10%20%2F%2011%20x64-0078d4">
</p>

<p align="center">
  <a href="https://flow.cmjjj.com/flowscope/FlowScope-v1.5.2.exe">Direct download</a> ·
  <a href="https://github.com/cmj666-05/FlowScope/releases/download/v1.5.2/FlowScope-v1.5.2.exe">GitHub download</a> ·
  <a href="docs/CHANGELOG-v1.5.2.md">Release notes</a> ·
  <a href="https://github.com/cmj666-05/FlowScope/issues">Report an issue</a>
</p>

![FlowScope’s live dashboard in the glass theme, showing transfer rates and per-app traffic](docs/images/home-glass.png)

*Traffic in this screenshot comes from a local demo feed.*

**Built to run in the background.** FlowScope uses C++ and the native Win32 interface. When minimized or sent to the system tray, it stops ranking and scrolling animations and frees graphics buffers while continuing to track traffic by app. The footer shows FlowScope’s own memory usage. CPU and GPU monitoring are off by default. No resource sampling thread starts when both are off.

## Quick start

1. Download [FlowScope v1.5.2](https://flow.cmjjj.com/flowscope/FlowScope-v1.5.2.exe) and double-click it to run. The [update manifest](https://flow.cmjjj.com/flowscope/latest.json) lists the version and SHA-256 digest.
2. Windows global monitoring is selected by default. Run as administrator. To track proxy traffic separately, open Settings → Collection (设置 → 采集设置) and enable 启用代理流量. Turning it off stops proxy detection and accounting while keeping history and connection settings.
3. Open Settings → Software updates (设置 → 软件更新) to check for releases. The updater compares the two download routes when they offer the same version and SHA-256 hash. The first route to return executable data is tried first.

| Source | What it measures | Setup |
| --- | --- | --- |
| Windows (Windows 全局) | System-wide TCP and UDP traffic by app, using Event Tracing for Windows (ETW). | Run as administrator. Use Settings to include or exclude loopback traffic. |
| Proxy Traffic (代理流量) | Universal proxy traffic monitoring across proxy clients (FlClash, Clash Verge, Mihomo Party, Clash Nyanpasu, v2rayN / Xray, sing-box, NekoBox, Shadowsocks, TUN, and custom proxies). Outbound chains distinguish DIRECT connections. Address-based fallback, port and TUN matching are estimates. | Leave blank for auto-detection: probes Clash / Mihomo pipes and local HTTP APIs first, then falls back to shared-ETW matching against Windows System Proxy, running proxy core listeners, and Wintun/TUN adapters (requires administrator). You can also manually specify `host:port`, `proxy://`, `http://`, or a named pipe in Settings. |

## Explore your traffic

- **Inspect a spike.** Hover to see the sample time and transfer rates. Click to pin the sample, then click again to return to live data. Select a 1, 5 or 30 minute view. One-second data stays in memory for up to five minutes.
- **Find an app.** Search by name or path and choose today, the last 24 hours, 7 days, 30 days, or all retained history. The default ranking uses combined upload and download bytes for that range. The 7- and 30-day ranges include today. The 24-hour window moves forward every minute. For older records created before the upgrade, the window starts at its first full hour.
- **Export history.** The History tab (历史统计) shows daily or hourly data as a list, line chart, or bar chart. CSV and JSON exports respect the same app filter and time selection.
- **Compare with yesterday.** In History, select Today (今天), clear the search, and click Today’s download (今日下载). The comparison covers local midnight through the last completed minute on each day. The default compares minutes covered on both days. Select 要求完整覆盖 under 历史统计 → 昨日对比 for strict full coverage.
- **Open an app from the tray.** Closing the window sends FlowScope to the tray by default. Right-click and open Today’s usage (今日用量) for the five busiest apps on the current source. Select one for its hourly trend today. You can also quit from the tray menu.

History and settings are stored in `%LOCALAPPDATA%\FlowScope` by default. Hourly history is kept for 90 days by default. The day comparison also keeps per-minute download totals and coverage markers for today and yesterday.

## Project layout

The Windows client and its checks live in `source/`. The local build goes to `build/FlowScope.exe`. Run `dist/FlowScope.exe` for the stable release. To keep settings and history separate, run `FlowScope-Isolated.cmd` with the packaged executable present. It stores data in `isolated-data/`. The release service lives in `server/flowscope_admin.py`. Credentials and runtime data stay on the server.

## Build from source

On Windows x64, install MinGW-w64 GCC 15 with C++20 support and add the directory containing `g++.exe` and `windres.exe` to `PATH`. Run this command in PowerShell from the repository root.

```powershell
.\source\build.ps1 -OutDir .\build
```

The script checks traffic attribution, collection, history, updates, and Markdown handling, then builds `build/FlowScope.exe`.

To package a release, write the next patch version’s notes in `docs/CHANGELOG-vX.Y.Z.md`, then run `.\source\package.ps1`. It increments the patch version, updates the download links in both READMEs, runs the checks and verifies the EXE version before writing the package to `dist/`. Local builds keep the current version.

FlowScope uses nlohmann/json v3.12.0 for JSON parsing. [Third-party MIT license](source/vendor/LICENSE.MIT)

## [Stable release v1.5.2](docs/CHANGELOG-v1.5.2.md)

Under Settings → Taskbar and floating window, preview the speed displays and turn on CPU and GPU monitoring independently. Resource history shows the per-minute average and peak for system CPU usage and the busiest GPU engine. Disabling a metric hides it and stops collection. Existing records are kept for up to seven days. Double-click an app in history to see uploads and downloads for the selected period.

Switch between 1, 5, or 30 minutes in the live graph and click the status line for collection details. History has separate views for application usage, peaks, minute trends and yesterday’s comparison. Export uses the interval summary. Settings groups appearance, rankings, collection, quotas, alerts, tray features and software updates in the sidebar. Click a row to focus its graph, Ctrl-click another for a combined-rate comparison, or double-click for hourly history. Right-click a heading to hide columns, drag a divider to resize, or right-click an app to pin it, set a label, group, or daily alert. Pausing the display keeps accounting active. Stop collection under Settings → Collection or in the tray menu.

Minute totals are retained for 7 days and the fastest combined sample per minute for 30 days. Plans support a monthly reset or a fixed number of days, current-cycle corrections, 80/90/100 percent alerts and an estimated remaining duration. The taskbar window, tray speed icon and floating window are opt-in. The settings file migrates the proxy secret to current-user Windows DPAPI on startup. Use a separate `--data-dir` for trial runs. Versions before 1.5.0 cannot read the protected secret format.
