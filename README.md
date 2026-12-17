<h1 align="center">FlowScope</h1>

<p align="center"><strong>极低占用</strong>的 Windows 原生流量监控工具，实时查看网速、应用排行和历史用量。</p>
<p align="center"><strong>简体中文</strong> · <a href="README.en.md">English</a></p>

<p align="center">
  <a href="https://github.com/cmj666-05/FlowScope/releases/latest"><img alt="Release" src="https://img.shields.io/github/v/release/cmj666-05/FlowScope?label=FlowScope&amp;color=18794e"></a>
  <img alt="Windows 10 and 11 x64" src="https://img.shields.io/badge/Windows-10%20%2F%2011%20x64-0078d4">
</p>

<p align="center">
  <a href="https://flow.cmjjj.com/flowscope/FlowScope-v1.5.2.exe">直连下载</a> ·
  <a href="https://github.com/cmj666-05/FlowScope/releases/download/v1.5.2/FlowScope-v1.5.2.exe">GitHub 下载</a> ·
  <a href="docs/CHANGELOG-v1.5.2.md">更新日志</a> ·
  <a href="https://github.com/cmj666-05/FlowScope/issues">问题反馈</a>
</p>

![FlowScope 实时监控首页，玻璃主题下的网速曲线和应用排行](docs/images/home-glass.png)

*截图中的流量来自本地演示数据。*

**适合常驻后台。** FlowScope 采用 C++ 和原生 Win32 界面。最小化或收进托盘后，程序会停止排行和滚动动画，释放绘图缓存，继续按应用统计流量。主窗口底部显示 FlowScope 自身的内存占用。CPU 和 GPU 监控默认关闭，两项都关闭时不启动资源采样线程。

## 快速开始

1. 下载 [FlowScope v1.5.2](https://flow.cmjjj.com/flowscope/FlowScope-v1.5.2.exe)，双击即可运行。可在[更新清单](https://flow.cmjjj.com/flowscope/latest.json)核对版本和 SHA-256。
2. 默认使用 **Windows 全局**，以管理员身份运行即可采集。需要另行统计代理用量时，在「设置 → 采集设置」打开「启用代理流量」。关闭后停止代理探测和记账，保留原有历史及接口配置。
3. 在「设置 → 软件更新」检查版本。下载时自动比较直连和 GitHub 的响应速度。仅当两条线路的版本和 SHA-256 一致时才会切换线路。

| 来源 | 统计范围 | 使用条件 |
| --- | --- | --- |
| Windows 全局 | 通过 Windows 事件跟踪（ETW）按应用统计全机 TCP/UDP 流量 | 以管理员身份运行。设置中可选择是否计入本机回环流量。 |
| 代理流量 | 通用匹配各类代理软件流量（FlClash、Clash Verge、Mihomo Party、Clash Nyanpasu、v2rayN / Xray、sing-box、NekoBox、Shadowsocks、TUN 等）。API 有出站链时排除 DIRECT。缺少出站链、按端口或 TUN 匹配时标注为估算。 | 开启后将接口留空即可自动识别。优先探测 Clash / Mihomo 控制接口（命名管道或本地 HTTP API），未提供控制接口时自动通过共享 ETW 匹配系统代理端口、代理核心监听端口与 Wintun/TUN 虚拟网卡（需管理员权限）。也可在设置中手动指定 `host:port`、`proxy://`、`http://` 或命名管道。 |

## 查看用量

- **回看网速峰值**。悬停查看采样时间、上传和下载速率，单击固定，再次单击回到实时。切换 1、5、30 分钟可分别查看约 1、5、30 秒粒度的速率。秒级记录仅在内存中保留五分钟。
- **查找应用**。按名称或路径搜索，可查看当天、近 24 小时、近 7 天、近 30 天或全部已保留的历史。排行默认按所选范围内的上传和下载合计排序。7 天和 30 天均含当天。近 24 小时的起点逐分钟滚动，升级前的记录从范围内首个完整小时计入。
- **导出历史**。「历史统计」支持按天或小时查看列表、折线图和柱状图。应用筛选与所选时段同样作用于 CSV 和 JSON 导出。
- **和昨天比较**。在「历史统计」选择「今天」并清空搜索，点击「今日下载」即可查看每个应用的下载变化。默认只比较两天都完整采集到的相同分钟。在「历史统计 → 昨日对比」切换「共同覆盖时段」或「要求完整覆盖」。
- **从托盘定位应用**。关闭主窗口默认收进托盘。右键打开「今日用量」可查看当前来源用量最高的五个应用，点选即可打开对应应用今天的小时趋势。右键菜单也可退出程序。

历史和设置默认保存在 `%LOCALAPPDATA%\FlowScope`。小时历史默认保留 90 天。日对比另存今天和昨天的分钟下载量与覆盖标记。

## v1.5.2 正式版

本版新增任务栏窗口、主悬浮窗样式预览和按需开启的 CPU、GPU 监控。双击历史排行中的应用，即可查看所选时段的上传量、下载量和合计。完整变更见[更新日志](docs/CHANGELOG-v1.5.2.md)。

- **实时监控**。点击曲线右上角即可切换 1、5、30 分钟。点击底部的采集状态可查看采样质量和出站来源。单击实时榜中的应用可聚焦曲线，按住 Ctrl 再选一个应用可对比两者的双向合计速率。蓝色代表 A，橙色代表 B。点击标题回到全部应用，双击一行打开该应用的小时历史。
- **排行榜**可拖动表头分隔线调宽，右键表头隐藏列。右键应用可以固定、设置别名、分组及每日用量提醒。同名组允许合并不同安装目录，展开后仍可按路径查阅原始用量。分组填 `-` 可禁用自动归组。共享 WebView 不推定归属。
- **暂停**冻结画面，后台继续记账。在「设置 → 采集设置」或托盘菜单选择「停止采集」才会中断记账。重启程序自动恢复采集。
- **采集详情**可从首页底部状态或「设置 → 采集设置 → 采集详情」打开。按日期记录每种来源的代理出站字节数。含目标地址推断的 API 采样整体归到估算类。缺失出站链的记录无法据此确认实际计费。开启代理流量后，两个来源分别轮询。
- **历史峰值**保存每分钟双向合计速率最高的一次采样和当时的首位应用，保留 30 天，显示速率最高的 500 项。**分钟趋势**保留 7 天。从「历史统计」的应用明细、历史峰值、分钟趋势、昨日对比切换查看。分钟趋势显示区间末日或选中的一天。右键应用也可进入对应分钟趋势。导出仍使用区间汇总。数据通常在 5 秒内写入。
- **代理套餐**默认关闭。在「设置 → 流量套餐」配置额度和校准值，在「通知与提醒」配置用量和速率提醒。填写十进制 GB 额度，选择每月重置日，或设置天数和起算日。校准只影响本期，达到 80%、90%、100% 时通过托盘提醒。日均预测依据过去七天中有记录的自然日。历史不全时可按服务商已用量校准。速率提醒以 MiB/s 为单位，每个来源冷却 5 分钟。
- **设置**按常规设置、外观与显示、应用排行、采集设置、流量套餐、通知与提醒、任务栏与悬浮窗、软件更新分组。支持玻璃主题、紧凑前五项、默认排序、显示列、网速单位、动态托盘、悬浮窗。悬浮窗可拖动、双击回到主窗口、右键关闭，默认全屏时隐藏。任务栏窗口、动态托盘和主悬浮窗均默认关闭。
- **资源记录**。在「设置 → 任务栏与悬浮窗」分别开启 CPU 或 GPU 监控。任务栏窗口和主悬浮窗只显示已开启的项目。「历史统计 → 资源记录」按分钟汇总整机 CPU 和最忙 GPU 引擎的平均占用率与峰值。关闭对应开关后停止采集并隐藏读数，已有记录最多保留 7 天。
- `settings.ini` 中旧版 `ClashSecret` 启动后自动迁移到 `ClashSecretDPAPI`。由当前 Windows 用户保护，其他用户需要重新输入。旧版程序不能读取新密文。请在试用时使用 `--data-dir` 指定独立目录。

## 项目目录

- `source/` 是 Windows 客户端源码和检查脚本，版本号由 `source/version.hpp` 定义。
- `build/FlowScope.exe` 是本地构建输出，`dist/FlowScope.exe` 是本机发布包入口。两个目录均不提交到 Git。
- 直接运行 `dist/FlowScope.exe` 启动正式版。需要隔离设置和历史记录时，可运行 `FlowScope-Isolated.cmd`，数据保存在 `isolated-data/`。
- `server/flowscope_admin.py` 是更新发布服务的源码。服务器的凭据和运行数据独立保存。构建客户端不会部署服务。

## 从源码构建

在 Windows x64 安装支持 C++20 的 MinGW-w64 GCC 15，将 `g++.exe` 和 `windres.exe` 所在目录加入 `PATH`。在仓库根目录打开 PowerShell 并运行：

```powershell
.\source\build.ps1 -OutDir .\build
```

脚本先运行流量归属、采集、历史、更新和 Markdown 五组检查，然后生成 `build/FlowScope.exe`。

正式打包前，先为下一个补丁版本准备 `docs/CHANGELOG-vX.Y.Z.md`。运行 `.\source\package.ps1` 会将版本末位加一，更新中英文下载链接，运行检查并核对 EXE 版本，再将可执行文件写入 `dist/`。普通构建不修改版本号。

JSON 解析使用 nlohmann/json v3.12.0。[第三方 MIT 许可证](source/vendor/LICENSE.MIT)
