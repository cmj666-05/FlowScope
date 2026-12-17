# FlowScope

[简体中文](README.md) · **English**

FlowScope is a native network traffic monitor for Windows 10 and 11 (x64). Live transfer rates and per-app usage share one screen. When a download spikes, hover over the chart to see which three apps used the most bandwidth at that moment.

![FlowScope’s live dashboard in the glass theme, showing transfer rates and per-app traffic](docs/images/home-glass.png)

*Traffic in this screenshot comes from a local demo feed.*

## Quick start

1. Download [FlowScope v1.5.0](https://flow.cmjjj.com/flowscope/FlowScope-v1.5.0.exe) and double-click it to run. The [update manifest](https://flow.cmjjj.com/flowscope/latest.json) lists the version and SHA-256 digest.
2. The interface is in Simplified Chinese. On the Live Monitor tab (实时监控), select a source. FlowScope tracks the two sources separately.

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

FlowScope uses nlohmann/json v3.12.0 for JSON parsing. [Third-party MIT license](source/vendor/LICENSE.MIT)

## [Stable release v1.5.0](docs/CHANGELOG-v1.5.0.md)

Switch between 1, 5, or 30 minutes in the live graph and click the status line for collection details. History has separate views for application usage, peaks, minute trends and yesterday’s comparison. Export uses the interval summary. Settings groups appearance, rankings, collection, quotas, alerts, tray features and software updates in the sidebar. Click a row to focus its graph, Ctrl-click another for a combined-rate comparison, or double-click for hourly history. Right-click a heading to hide columns, drag a divider to resize, or right-click an app to pin it, set a label, group, or daily alert. Pausing the display keeps accounting active. Stop collection under Settings → Collection or in the tray menu.

Minute totals are retained for 7 days and the fastest combined sample per minute for 30 days. Plans support a monthly reset or a fixed number of days, current-cycle corrections, 80/90/100 percent alerts and an estimated remaining duration. The dual-speed icon and floating window are opt-in. The settings file migrates the proxy secret to current-user Windows DPAPI on startup. Use a separate `--data-dir` for trial runs. The previous release cannot read the new secret format.
