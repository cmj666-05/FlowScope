# FlowScope

[简体中文](README.md) · **English**

FlowScope is a native network traffic monitor for Windows 10 and 11 (x64). Live transfer rates and per-app usage share one screen. When a download spikes, hover over the chart to see which three apps used the most bandwidth at that moment.

![FlowScope’s live dashboard in the glass theme, showing transfer rates and per-app traffic](docs/images/home-glass.png)

*Traffic in this screenshot comes from a local demo feed.*

## Quick start

1. Download `FlowScope-v1.4.2-windows-x64.zip` from this repository’s **Releases**, extract it, and run `FlowScope.exe`.
2. The interface is in Simplified Chinese. On the Live Monitor tab (实时监控), select a source. FlowScope tracks the two sources separately.

| Source | What it measures | Setup |
| --- | --- | --- |
| Windows (Windows 全局) | System-wide TCP and UDP traffic by app, using Event Tracing for Windows (ETW). | Run as administrator. Use Settings to include or exclude loopback traffic. |
| Clash / Mihomo (Clash 代理) | Connections reported by the Clash / Mihomo controller. The proxy counter includes only traffic sent through a proxy. | Start Clash / Mihomo. FlowScope discovers local named pipes automatically. You can also set a named pipe or an HTTP controller endpoint in Settings. |

## Explore your traffic

- **Inspect a spike.** Hover to see the sample time and transfer rates. Click to pin the sample, then click again to return to live data. Per-app samples for roughly the last minute are kept in memory.
- **Find an app.** Search by name or path and choose today, the last 24 hours, 7 days, 30 days, or all retained history. The default ranking uses combined upload and download bytes for that range. The 7- and 30-day ranges include today. The 24-hour window moves forward every minute. For older records created before the upgrade, the window starts at its first full hour.
- **Export history.** The History tab (历史统计) shows daily or hourly data as a list, line chart, or bar chart. CSV and JSON exports respect the same app filter and time selection.
- **Compare with yesterday.** In History, select Today (今天), clear the search, and click Today’s download (今日下载). The comparison covers local midnight through the last completed minute on each day. If either day has a gap, the dashboard shows “insufficient data” (数据不足).
- **Open an app from the tray.** Closing the window sends FlowScope to the tray by default. Right-click and open Today’s usage (今日用量) for the five busiest apps on the current source. Select one for its hourly trend today. You can also quit from the tray menu.

History and settings are stored in `%LOCALAPPDATA%\FlowScope` by default. Hourly history is kept for 90 days by default. The day comparison also keeps per-minute download totals and coverage markers for today and yesterday.

## Build from source

On Windows x64, install MinGW-w64 GCC 15 with C++20 support and add the directory containing `g++.exe` and `windres.exe` to `PATH`. Run this command in PowerShell from the repository root.

```powershell
.\source\build.ps1 -OutDir .\build
```

The script checks traffic attribution, collection, history, updates, and Markdown handling, then builds `build/FlowScope.exe`.

FlowScope uses nlohmann/json v3.12.0 for JSON parsing. [Third-party MIT license](source/vendor/LICENSE.MIT)
