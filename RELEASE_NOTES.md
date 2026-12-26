# VJVision 发布说明 / Release Notes

## v3.0.1 (2026-12-27)

### 🛠 修复

- **ProDJ Link 曲目信息**：Rekordbox 的 dbserver 在就绪前返回 `0xFFFF` 时不再被缓存成端口 `65535`；端口缺失或连接失败会自动重查，曲名、艺人、时长与封面恢复正常。
- **双机同曲 / 快速切歌**：修复 MetadataFinder 与 BeatGridFinder 的递归锁（`resource deadlock would occur`），两台机台载入同一首曲目时第二台不再停在旧曲目；迟到的旧元数据也不会覆盖新曲目。
- **正在播放**：固定按 1→2→3→4 编号顺序，不因播放状态换位；未接入或无曲目的机台不显示。
- **字体**：曲名/艺人/专辑和显示字体改用随包 Glow Sans SC（约 2.1 万汉字，补全“烬”“《》”等字形），拉丁字母和数字使用 Chakra Petch。
- **拍子闪烁**：收到 ProDJ Link 实际拍子包时，可视化改用 CDJ 拍点（对每拍重复包去重）；约 2 秒无拍子包时回退音频节拍。

### 📦 资产（GitHub Release v3.0.1）

| 文件 | 大小 | SHA-256 |
|---|---:|---|
| `VJVision-3.0.1-windows-x64.zip` | 45,334,519 B | `cac9e808738e624f20517df8862e3635bb7bbde73d93511b06e10fe84fe1e4ce` |
| `VJVision-3.0.1-windows-x64-installer.exe` | 35,264,175 B | `5b03853ae8f3e4022bb876695f6e6b6990ee558558e8e347e843049867a7cf61` |
| `VJVision-3.0.1-macOS-arm64.dmg` | 27,629,367 B | `8e20604d350f5c00fb13bb1a6417743498305dfc3716ad24510ec828a3f4d226` |
| `VJVision-3.0.1-macOS-arm64.zip` | 26,880,314 B | `65a910d7f5c0dc90986f4117827368dcbb2d9c14e74544da8bd035421acb2585` |

Windows 推荐使用安装器，macOS 推荐使用 DMG（内含 `Applications` 快捷方式）；两个 ZIP 保留作便携版和自动更新载荷。

## v3.0.0 (2026-12-25)

**从 v2.2.2 升级到 3.0**：控制台重做为 WebView2 无边框档案控制台，视觉输出升级为 WebView2 机能风舞台；保留实时指纹识曲、音乐电池与音频响应可视化，并新增 ProDJ Link 只读状态与 GitHub Releases 自动更新。

### ✨ 新增

- **WebView2 档案控制台**：暗色档案机能风、无边框自绘标题栏、五页（总览 / ProLink / 曲库 / 视觉 / 识别）；UI ↔ C++ 进程内 WebMessage，不开放端口。
- **ProDJ Link Player Status（只读）**：1–6 号机状态、BPM/时间/曲名/艺人/封面；启动后台预热；参考波形匹配用于视觉增益；指纹命中优先于 ProDJ 兜底。
- **机能风可视化**：左右分栏大舞台（圆形封面盘 + 大标题/遥测 + 频谱）；镜像柱 / 环形放射 / 瀑布三种模式；`RULER / MATRIX / RASTER` 节奏纹理；待机/背景媒体/遮罩/LOGO 等视觉设置；`F` 全屏、`Esc` 退出。
- **Hero LCD 57 段屏**：STANDBY ↔ ON AIR ↔ DJ 名波次滚动；固定 20 字符槽位（小标居中锚定：ON AIR 7–12、DJ 名 5–14；大词左缘：STANDBY 0–6、DJ 名 0–9、长名至 19）；DJ 名上限 20；窗口/全屏同字号同槽位，不缩放。
- **GitHub Releases 自动更新**：后台检查 → 自动下载 Windows zip → 校验 SHA-256 → 侧栏 `UPDATE` / 更新弹层 → 用户确认后 helper 安全替换并重启（保留 `data/`、备份旧 exe）；绝不自动重启。v3.0.0 是带更新器的基线版本，后续 `v3.0.1+` 直接受益。
- 其它：声卡稳定端点记忆、控制台真实频谱电平、双语界面、便携 ZIP 与 Inno Setup 安装包。

### 📦 资产（GitHub Release v3.0.0）

| 文件 | 大小 | SHA-256 | 说明 |
|---|---|---|---|
| `VJVision-3.0.0-windows-x64-installer.exe` | 35,261,997 B | `98EB11A407F323252876D16B12BFF9D5ECDDCF888B6547723CC562462D3FF6C8` | Windows 安装包（Inno Setup；`Documents\VJVision_data`；安装版更新走 UAC） |
| `VJVision-3.0.0-windows-x64.zip` | 45,330,137 B | `DB84DD14505E41115DF58DD2D69A46916997EA9A2FEFC0EBBB8406497668C7E5` | Windows 便携 ZIP（解压即用；自动更新直接替换程序目录） |

| `VJVision-3.0.0-macOS-arm64.zip` | 26,877,158 B | `AA73ABD9B6D1A48AFD6199CB08100C5F7A948B423DBEE2DE92479DB87DE1CFF5` | macOS 13+ Apple silicon（arm64）便携 app；ad-hoc 签名未 notarize；自动更新替换 `.app`；`macos/README.md` 为构建/限制说明 |

两个 Windows 资产内的 `VJVision.exe` 相同：`937AA39BE10BA1B7E3C63033A8BD5E0B58A9F56D41B06646AED7EA2A0F3A1963`（含自动更新器）。安装包由 Inno Setup 6 从同一 clean staging 编译；便携 zip 已解包核对（48 程序文件 + 空 `data/`，不含用户设置/日志/缓存）。

### 🖥 系统要求

- **Windows 10 / 11 x64**（WebView2 Runtime；Win11 自带，Win10 缺失时安装 Evergreen Runtime）
- **macOS 13 Ventura+，Apple silicon（arm64）**；仅 arm64，ad-hoc 签名未 notarize（首次右键 → 打开）；系统混音需 BlackHole/Loopback 等虚拟输入设备
- 多核 CPU、4 GB+ 内存（分析大曲库建议 8 GB+）

### 已知说明

- 模拟混音台不提供 ProDJ Link Master：多台在播时按 `onAir/master` 兜底，另一台暂停后自动切换；按实际声音切歌可先索引曲库使用音频指纹。
- CDJ-3000X/3000 新安全固件会弹 “Unencrypted connection” 确认；核对设备名 `VJVision` 后确认即可；每次重启 VJVision 可能再次弹出。本软件不绕过加密/安全机制。
- 自动更新只在用户确认后重启；后台检查/下载需要访问 GitHub；系统代理会被跟随。
- macOS：CoreAudio 输入/虚拟音频设备、ProDJ Link 在 CDJ 加密固件下的限制、Gatekeeper/ad-hoc 注意事项详见 `macos/README.md`；与 Windows 3.0 视觉/更新/20 槽 Hero LCD 等逻辑对齐，平台能力限制如实保留。

## v2.2.2 及更早版本

历史版本说明见对应 GitHub Release；v2.2.2 重点：keylock 变速识别优化、音乐电池 ChargeBarEngine 以 MIT 开源（保留署名）、音频设备记忆、单实例改进。
