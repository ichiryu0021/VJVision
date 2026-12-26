<div align="center">

# VJVision 3.0

**实时音频识别 + 音频响应可视化，专为 DJ 现场设计**

*Real-time audio recognition and audio-reactive visualizer for DJ live sets.*

[![Release](https://img.shields.io/github/v/release/ichiryu0021/VJVision?logo=github&label=Release)](https://github.com/ichiryu0021/VJVision/releases/latest)
[![License](https://img.shields.io/github/license/ichiryu0021/VJVision?logo=opensourceinitiative&label=License)](LICENSE)
[![Language](https://img.shields.io/github/languages/top/ichiryu0021/VJVision?logo=c%2B%2B&label=C%2B%2B)](https://github.com/ichiryu0021/VJVision)

[**下载最新版 Releases**](https://github.com/ichiryu0021/VJVision/releases/latest)

</div>

---

## 简介 / Introduction

VJVision 监听 DJ 台输出音频，实时识别正在播放的曲目，并渲染随音乐律动的频谱与可视化舞台。3.0 使用 **WebView2 档案控制台 + WebView2 视觉输出**：指纹识曲、音乐电池（ChargeBar）、ProDJ Link 只读播放状态、通力 57 段 Hero LCD 与 GitHub Releases 自动更新。

## 功能 / Features

- **自动曲目识别**：声学指纹（STFT → 峰值 → 哈希 → SQLite 索引），指纹命中优先于 ProDJ Link 兜底；支持 keylock 变速场景。
- **音乐电池（ChargeBar）**：漏桶决策状态机（槽位 / 充电 / 漏电 / 锚定），控制台实时显示当前/候选曲目 0–10 确认进度；首曲跨时间复核防误报，混音重叠期保持稳定。
- **WebView2 档案控制台**：暗色档案机能风、无边框自绘标题栏、五页（总览 / ProLink / 曲库 / 视觉 / 识别）；UI ↔ C++ 走进程内 WebMessage，不开放本地端口。
- **ProDJ Link 只读状态**：1–6 号机在线、播放/暂停、On Air、MASTER、BPM、时间、曲名/艺人/封面；启动后台预热；参考波形匹配用于视觉增益；CDJ 曲目兜底（指纹优先）。
- **可视化舞台**：左右分栏大舞台（圆形封面盘 + 大标题/遥测 + 频谱）；镜像柱 / 环形放射 / 瀑布三种频谱模式；`RULER / MATRIX / RASTER` 节奏纹理；待机/背景媒体/遮罩/LOGO 设置。
- **Hero LCD 57 段屏**：STANDBY ↔ ON AIR ↔ DJ 名波次滚动；固定 20 字符槽位——小标锚定中心向左右扩（ON AIR 占 7–12 槽、DJ 名 5–14 槽随长度居中）；大词锚定左缘向右扩（STANDBY 0–6、DJ 名 0–9、长名至 19）；DJ 名最多 20 字符；窗口/全屏使用同一局部字号与槽位，不随全屏缩放。
- **GitHub Releases 自动更新**：启动后后台检查最新稳定版 → 自动下载 Windows x64 zip 并校验字节数 + SHA-256 → 侧栏 `UPDATE` 状态与更新弹层 → 用户二次确认后才 helper 替换并重启；保留 `data/`，备份旧 exe；便携版直接替换，安装版走 UAC；绝不自动重启。
- **稳定音频链路**：WASAPI 按稳定端点 ID 记忆设备；控制台真实频谱电平；待机/播放识别与搓碟保持逻辑。
- **macOS 原生版（Apple silicon）**：Swift/AppKit + 系统 WKWebView 控制台与视觉、CoreAudio 输入、beatlink-cpp macOS 源码构建；与 Windows 同版本、同视觉与自动更新逻辑。
- **中英双语**；**便携部署**（exe + Qt 运行库 + `data/`，解压即用）。

## 下载 / Download

前往 [GitHub Releases](https://github.com/ichiryu0021/VJVision/releases/latest) 获取最新版：

| 资产 | 说明 |
|---|---|
| `VJVision-<version>-windows-x64-installer.exe` | Windows 安装包（Inno Setup；数据位于 `Documents\VJVision_data`；安装版自动更新走 UAC） |
| `VJVision-<version>-macOS-arm64.dmg` | macOS 13+（Apple silicon / arm64）安装映像：打开后把 `VJVision.app` 拖入 Applications；ad-hoc 签名未 notarize（首次右键 → 打开） |
| `VJVision-<version>-windows-x64.zip` | Windows 便携 / 自动更新 ZIP：解压即用，`data/` 与 exe 同目录 |
| `VJVision-<version>-macOS-arm64.zip` | macOS 自动更新 ZIP：解压后 `VJVision.app` 即可运行；自动更新替换 `.app` 并备份旧版 |

- **Windows 10 / 11 x64**：需 WebView2 Runtime（Win11 自带；Win10 缺失时安装 Evergreen Runtime），4 GB+ 内存（分析大曲库建议 8 GB+）。
- **macOS 13 Ventura 或更新，Apple silicon（arm64）**：系统 `WKWebView`/AppKit，无 Qt/FFmpeg 依赖；首次使用麦克风/本地网络/输入设备时按系统提示授权；系统混音需选择 BlackHole / Loopback 等虚拟输入设备。

## 首次使用 / First Launch

1. 解压/安装后启动 `VJVision.exe`，打开「档案控制台」。
2. 「曲库档案」选择音乐目录 →「开始分析」，生成 `VJVision.db` 指纹库（也可跳过，进入纯频谱/待机模式）。
3. 「视觉终端」选择音频设备（系统回环或外部声卡输入/虚拟音频设备）、背景与遮罩等；「启动可视化」打开视觉窗口，`F` 切换全屏、`Esc` 退出。
4. 「ProLink」开启 ProDJ Link 只读监测（与 CDJ/XDJ 同局域网）。
5. 「识别监测」查看音乐电池、输入电平与事件日志。

## 数据目录 / Data Folder

便携版数据在 exe 同级 `data/`；安装版在 `Documents\VJVision_data`（由 `installed.flag` 判定）。主要文件：

- `VJVision.db`：音频指纹库（执行曲库分析后生成）
- `VJVision_prefs.json`：音频设备/语言/视觉/自动更新前的偏好等设置
- `covers/`、`link-cache/`：封面缓存
- `webview2/`、`webview2-viz/`：WebView2 用户数据
- `console.log`：控制台桥诊断日志（含 `[link]`、`[update]` 等事件）
- `update-cache/`：自动更新下载缓存与 helper 日志（更新成功后 zip 被清理）

## 自动更新 / Auto Update

- 控制台启动后约 1.8 秒后台检查 `https://api.github.com/repos/ichiryu0021/VJVision/releases`（忽略 draft/prerelease，按语义版本比较）；有新版本自动后台下载 Windows x64 zip，校验字节数与 GitHub asset `sha256` digest 后进入 `READY`。
- 左侧 `UPDATE` 行显示状态（`CHECK / OK / vX.Y.Z ↓ / xx% / READY / RETRY`）；点击打开更新弹层，可手动检查、查看版本/进度/发布说明/资产/SHA-256、打开发布页。
- 点击「重启并更新 →」并二次确认后：helper 等待旧进程退出 → 解压并替换程序目录（**不碰 `data/`**，旧 exe 备份为 `VJVision.previous.exe`）→ 自动重启。演出中不会自动重启。
- **macOS 版**同样检查 GitHub Releases、自动下载并 SHA-256 校验 `VJVision-<version>-macOS-arm64.zip`（忽略 Windows 资产）；确认后 helper 备份旧 `VJVision.app`、替换并重新打开；用户数据在 `~/Library/Application Support/VJVision`，不受更新影响。
- 发布约定：修改 `CMakeLists.txt` 的 `project(VJVision VERSION x.y.z)` → 打 tag `vX.Y.Z` → 在 GitHub Release 上传 `VJVision-X.Y.Z-windows-x64.zip`（zip 根或唯一顶层目录含 `VJVision.exe`）；GitHub 会自动生成资产 digest。每个新版本请保持 zip 命名与版本一致。

## 从源码构建 / Build from Source

通常无需编译，直接使用 Releases。构建 Windows 版需要：MSVC v143（VS 2022）、Qt 6.8+ `win64_msvc2022_64`（Core/Gui/Network）、CMake 3.21+、WebView2 静态 loader 与已 vendored 的 `third_party/`。

```powershell
cmake -S . -B build -DCMAKE_PREFIX_PATH="<Qt6>/msvc2022_64"
cmake --build build --config Release --parallel 2
# 产物 build/Release/VJVision.exe；运行需旁边有 Qt6 运行库与 WebView2 Runtime
```

macOS 版（arm64，macOS 13+）需要 Xcode 15+ / Command Line Tools；不需要 Qt/CMake：

```bash
bash macos/build_macos.sh --clean   # → dist/VJVision.app + dist/VJVision-3.0.1-macOS-arm64.zip
```

构建/运行/测试细节见 `macos/README.md`。

## 已知说明 / Notes

- **模拟混音台无 ProDJ Link Master**：多台在播时兜底按 `onAir/master` 打分；另一台暂停/停止后自动切换。需要按实际声音切歌，请先索引曲库使用音频指纹（可后续扩展音频波形比对）。
- **CDJ “Unencrypted connection” 提示**：CDJ-3000X/3000 新安全固件会检测未加密第三方 PRO DJ LINK 设备并弹出确认；核对设备名 `VJVision` 后确认即可，通常不影响功能。不同固件版本行为可能变化；本软件不绕过加密/安全机制。
- 自动更新需要访问 `api.github.com` / `github.com`；如网络需要代理，请开启 Windows 系统代理（macOS 版走系统网络设置）。
- **macOS 平台差异**：仅 Apple silicon arm64；ad-hoc 签名、未 notarize；CoreAudio 需输入/虚拟音频设备（构建主机没有实体输入时仅注入验证）；CDJ 安全固件可能使 macOS 侧 ProDJ Link 状态无法取得（不绕过加密，属外部固件限制）；真实窗口拖拽/缩放手感与系统权限依机器而异。

## 许可证 / License

- VJVision 自有代码：MIT（见 `LICENSE`）。
- **Music Battery (ChargeBar) engine** by ichiryu, from VJVision (https://github.com/ichiryu0021/VJVision), MIT License — 复用/改写 `src/engine/charge_engine.*` 时须保留文件头版权与署名。
- `third_party/beatlink`（beat-link-cpp）：EPL-2.0，独立 vendored 模块，许可/补丁说明见其目录；其它第三方许可随各自目录保留。
