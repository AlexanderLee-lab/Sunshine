# Sunshine macOS（Apple Silicon 深度适配版）

[English](README-macOS.md) | [简体中文](README-macOS.zh-CN.md)

本仓库基于上游开源项目 [LizardByte/Sunshine](https://github.com/LizardByte/Sunshine)（延续 **GPL-3.0** 开源协议），围绕 **Apple Silicon（M 系列芯片，macOS 27+）无头远程桌面与低延迟串流** 做了大量深度适配与功能扩展。

## v2026.12.31-macos

本版合入上游 2154659d5（v2026.1230.190632）稳定修复，并新增默认关闭的自适应弱网防抖：基于 Moonlight 原生 FEC 状态（`0x5502`）反馈、AIMD 码率退避与恢复、受带宽硬上限约束的动态 FEC、IDR 冷却与延迟刷新、VideoToolbox 动态码率与峰值限制实时更新，以及按会话隔离的带宽 pacing 发包节流。预编译包要求 Apple Silicon 和 macOS 27.0 或更高版本。

## v2026.12.19-macos

本版合入上游 30662b32。VideoToolbox 使用双倍时间线和双帧并行改善 4K60 编码，支持 HDR10，修复音频丢失和屏幕采集启动失败。预编译包要求 Apple Silicon 和 macOS 27.0 或更高版本。

---

## 相对上游的主要适配对比

| 能力项 | 上游官方 Sunshine（macOS） | 本适配版（`mac-sunshine` 分支） |
|---|---|---|
| 无头 Mac（不插显示器） | 需外接 HDMI 欺骗器或额外装第三方虚拟屏软件 | **内置按需虚拟显示器**（`remote-display`）：连入时无实体屏自动建屏，全部断开 5 分钟后自动关闭 |
| 分辨率与高刷新率自适应 | 需手动配置或依赖外部工具 | 自动适配客户端横屏分辨率及 **30 / 60 / 90 / 120 / 144 Hz**；忽略其他远程软件的虚拟屏，防止串流中途被误改竖屏 |
| 连接速度与硬件编码 | 每次连入重跑全套编码器探测；每帧 CPU 锁定像素缓冲 | Apple Silicon 跳过重复探测（首屏连接提速约 0.6–1.0s）；VideoToolbox 硬件直通免每帧 CPU 锁定；截屏与编码色彩矩阵对齐 |
| 菜单栏与控制面板 | 传统托盘 + 浏览器手动输入密码登录 | **原生 Swift 菜单栏控制壳**（`SunshineShell.app`）：钥匙串自动登录控制面板、Moonlight 配对 PIN 弹窗、零后台子进程原生端口探测 |
| 跨端文件复制粘贴 | 仅支持纯文本剪贴板 | **双向文件剪贴板**：加密控制通道 + 配对 HTTPS 1 MB 异步流式下载 + 4 路流水线分片预取 + 多设备连接级证书隔离 |
| 远程打印 | 无 | **内置 Mac IPP/CUPS 打印桥**（`src/printer_bridge.*` 与 `printer-bridge.py`） |
| 安装、升级与回退 | 仅单体 `.app` 或 Homebrew | 自包含 **`.dmg` / `.zip` 一键安装包**，打包全部依赖库（Qt/OpenSSL/miniupnpc）、虚拟屏、控制壳与 `launchd` 配置，支持自动备份与一键回退 |

---

## 核心改动模块一览

1. **按需无头虚拟显示器与防误切保护**（`tools/mac-remote-display/remote-display.m`、`session-mode.m`、`src/display_device.cpp`、`src/platform/macos/display_helpers.mm`）
   - 有实体显示器时默认使用实体主屏；无实体屏时由 Sunshine 按需拉起本机虚拟屏，空闲超时（默认 300 秒，可通过 `SUNSHINE_ON_DEMAND_DISPLAY_IDLE_SECONDS` 调整）自动撤屏。
   - 预设常用 1:1 逻辑/物理分辨率的 60/120 Hz 模式，并在客户端请求 30/90/144 Hz 时动态发布对应刷新率。
   - 使用目录 `vnode` 事件和信号源驱动，切屏响应极快且平时几乎零 CPU 占用。
2. **Apple Silicon 采集与硬件编码管线优化**（`src/platform/macos/display.mm`、`av_img_t.h`、`sc_capture.mm`、`vt_encoder.mm`）
   - `arm64` 架构下跳过重复编码器探测，避免每次重连触发多次 ScreenCaptureKit 跨进程初始化。
   - `VideoToolbox` 硬件编码路径跳过 `CVPixelBufferLockBaseAddress`（软件编码路径仍保持加锁）。
   - ScreenCaptureKit 输出色彩矩阵与编码器对齐，默认标准码控 + 速度优先，低延迟模式丢帧自动回退避免闪屏。
3. **原生菜单栏控制壳**（`tools/mac-remote-display/MacSunshineShell.swift`）
   - 合并托盘图标，提供内嵌 WebUI 控制面板、钥匙串免重复登录、服务启停/重启与 Moonlight 配对 PIN 弹窗。
   - 彻底去除后台 `python3 + lsof` 轮询，改用原生非阻塞本地端口探测与 `cacert.pem` 指纹内存缓存。
4. **双向文件剪贴板与多设备证书隔离**（`src/file_transfer.*`、`src/platform/macos/clipboard_file_offer.*`、`src/nvhttp.cpp`、`src/stream.cpp`）
   - HTTPS 服务端按连接绑定已验证客户端证书，解决多台配对设备并发请求时证书串台问题。
   - 大文件下载采用 1 MB 异步分块流式发送，避免整文件读入内存；远端粘贴采用单工作线程 + 4 路并发分片拉取并自动清理临时目录；超大目录扫描在 10000 项处早退。
   - 协议说明见 [`docs/file-transfer-protocol.md`](docs/file-transfer-protocol.md)。
5. **IPP/CUPS 打印桥**（`src/printer_bridge.*`、`tools/mac-remote-display/printer-bridge.py`）
   - 提供配对 HTTPS 与加密控制通道接口，支持列出本机 CUPS 打印机并接收分片 PDF 提交打印。
   - 协议说明见 [`docs/printer-bridge-protocol.md`](docs/printer-bridge-protocol.md)。

---

## 安装与使用

1. 前往本仓库 **[Releases](https://github.com/AlexanderLee-lab/Sunshine/releases)** 页面下载最新版 **`.dmg`**（推荐普通用户）或 **`.zip`**（适合命令行用户）。
2. **`.dmg` 安装**：双击挂载 `.dmg`，然后直接双击 **`双击安装.command`**，脚本会自动备份旧版、安装 `Sunshine.app`、虚拟屏、控制壳与开机自启配置并启动服务。
   - **`.zip` 安装**：解压后在终端进入目录执行 `./install.sh`。
3. **首次在 Mac 上安装的权限设置**：
   - 因预编译包为自签证书（未经 Apple 付费公证），首次打开如遇系统提示无法验证开发者，请在 **系统设置 → 隐私与安全性** 中点击 **仍要打开**。
   - 按提示为 `Sunshine.app` 开启 **屏幕录制**、**辅助功能** 和 **麦克风** 权限。
   - 从菜单栏图标打开控制面板，设置一次 WebUI 用户名和密码，再用 Moonlight 配对即可。
4. **一键回退**：如升级后想恢复上一版本，双击 `.dmg` 中的 **`双击回退.command`**（或终端运行 `./rollback.sh`）即可还原。

---

## 环境要求与注意事项

- **系统要求**：Apple Silicon（M series）Mac，**macOS 27.0 及以上**。
- **私有接口说明**：虚拟显示器依赖苹果私有 CoreGraphics 接口 `CGVirtualDisplay`，macOS 大版本升级后如遇异常，请先运行 `~/Library/Application Support/RemoteDisplay/bin/remote-display --check` 检查可用性。
- **自行编译打包**：按上游方式完成 macOS CMake 编译后，可运行 `tools/mac-remote-display/package/build-package.sh <cmake-build-dir> <output-dir>` 生成自包含安装包（可通过 `SUNSHINE_BREW_PREFIX`、`QT_DIR`、`SUNSHINE_CODESIGN_IDENTITY` 指定工具链与签名证书）。

---

## 开源协议与欢迎贡献

本仓库遵循与上游 [LizardByte/Sunshine](https://github.com/LizardByte/Sunshine) 一致的 **GNU General Public License v3.0 (GPL-3.0)** 协议。欢迎提 Issue、Code Review 或发起 Pull Request（PR）一起完善 macOS 串流体验！
