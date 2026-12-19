# Mac 远程虚拟屏小工具

给本机 Sunshine 提供一块常驻虚拟屏。Sunshine 启动时默认录主屏，串流中可用 Ctrl+Alt+Shift+F1/F2 按显示器枚举顺序切屏。当前双屏主机 F1 为主屏、F2 为扩展屏。2026-10-07 起在本机使用，2026-11-10 入库。

## 按需虚拟屏（2026-12-03 起）

虚拟屏平时不开。客户端发起连接或恢复连接时，Sunshine 先看有没有在线的屏幕：有实体屏就直接录当前主屏；一块屏都没有（无头）时，Sunshine 用 `launchctl kickstart` 拉起 `local.remotedisplay.owner`，等虚拟屏上线（最多 10 秒）后再检测编码器、开始串流。最后一个串流结束后连续 5 分钟无人连接，Sunshine 停掉该服务，虚拟屏随之消失；之后再连会重新建屏。

- 开关：启动层设置 `SUNSHINE_ON_DEMAND_DISPLAY=1`；空闲时长用 `SUNSHINE_ON_DEMAND_DISPLAY_IDLE_SECONDS` 调整，默认 300。
- `local.remotedisplay.owner` 的开机配置为不自启、不保活，只由 Sunshine 按需拉起。
- 主屏模式不再把开机时的屏幕编号写进 `output_name`，每次串流都录当时的主屏；无头开机时 Sunshine 不等屏幕直接启动。
- 控制壳登录时不再自动弹出控制面板，面板只从菜单打开；Sunshine 尚未就绪时面板自动重试加载。

## 各远程工具的虚拟屏分工（2026-12-03）

- UU：用 UU 自带的虚拟屏。UU 服务端在连接时按“自动创建虚拟屏”设置自建，会话结束时撤掉。
- Sunshine：用本目录的 RemoteDisplay，连接时无屏才由 Sunshine 拉起，断开 5 分钟后关闭（见上节）。
- CrossDesk：其“无屏自动建虚拟屏”会在无头时提前常驻建屏，挡住 UU 自建，已关闭（`~/.cache/CrossDesk/config.ini` 中 `auto_virtual_display = false`）。

## 一键安装包（2026-12-03 起）

`package/build-package.sh <构建目录> <输出目录>` 生成自带依赖的安装包 zip：Sunshine.app（网页设置页重新生成，Qt、OpenSSL、miniupnpc 由 macdeployqt 打入并由内向外重签）、RemoteDisplay 虚拟屏程序、启动层、openssl.cnf、菜单栏控制壳、launchd 模板、`install.sh`、`rollback.sh` 和安装说明。源码有未提交改动时拒绝打包；包内带 VERSION.txt 和 SHA256SUMS.txt。

`install.sh` 先校验文件，再把现有程序、虚拟屏和开机配置备份到 `RemoteDisplay/backups/<时间>`，停服务、安装、加载开机配置；虚拟屏服务只加载不启动，安装前正在用的虚拟屏会重新打开并恢复原分辨率；最后校验 Sunshine.app 签名。用户配置、配对记录和账号在 `~/.config/sunshine`，不动。`rollback.sh [备份目录]` 恢复最近一次（或指定）备份。

## 无头连接

只有 RemoteDisplay 在线时，打开 Moonlight 的“桌面”会按客户端请求切换 Mac 桌面的实际像素尺寸。上一台设备断开后，新设备可以直接恢复桌面。启动或恢复请求未携带尺寸时，Sunshine 在 RTSP 协商完成、开始采集前使用客户端报告的宽高。另一台设备仍在串流时保留当前桌面。外接实体屏后沿用原来的选屏设置。

支持宽 256–7680、高 256–4320 像素。刷新率跟随客户端帧率：客户端要 60 帧以上用 120 Hz，60 帧及以下用 60 Hz，未报帧率时保留当前刷新率（2026-12-03 起）。应用包中的 sunshine-display-mode 向常驻虚拟屏服务申请模式，用独立的 WindowServer 连接选择并核对实际尺寸。旧的 60 Hz 虚拟屏服务可以继续使用。

启动层默认启用无头虚拟桌面分辨率跟随，可用 `SUNSHINE_HEADLESS_ADAPTIVE=0` 暂停。横屏请求可调整虚拟桌面的实际尺寸。Moonlight 发送竖屏请求时保留当前桌面方向。

## 基底启动层

`start-sunshine.py` 是 Sunshine 的 Mac 启动层。它在启动前检查 Sunshine 的 RTSP、设置页和发现端口，发现同一 Sunshine 已经监听时复用现有实例，发现其他程序占用时直接报出占用者。启动锁会随进程进入 Sunshine，防止两个登录项同时拉起实例。

控制壳可以用 `start-sunshine.py --status` 读取机器可读的运行状态。状态接口会同时报告 Sunshine 进程与端口、录屏/辅助功能/麦克风授权、H.264/HEVC/AV1 硬件解码能力，以及当前显示器的像素尺寸和刷新率。它只读系统状态，不触发新的授权弹窗。

Sunshine 配置中的 `port` 决定监听端口。启动层据此检查端口占用。控制壳启动时读取 `start-sunshine.py --web-ui-port`，为面板和配对请求使用同一个本机管理端口。修改基础端口后重启 Sunshine 和控制壳。Moonlight 可用 `主机名:基础端口` 添加主机。

状态探针由应用包内的 `sunshine-status` 提供，直接使用 macOS 的 CoreGraphics、AVFoundation 和 VideoToolbox 查询，便于后续控制面板在连接前判断权限和客户端能力。

## Mac 控制壳第一版

`MacSunshineShell.swift` 是原生菜单栏控制壳。它在窗口中复用 Sunshine 自带的 HTTPS WebUI，因此基地版已有的应用、串流、显示、配对和日志页面继续由 Sunshine 提供，Mac 侧只补菜单栏入口、状态读取、重启和凭据托管。

首次打开时输入一次 Sunshine WebUI 用户名和密码。用户名与密码以 macOS Keychain 项保存，WebView 收到本机 Basic 认证请求时自动应答，不写入 Sunshine 配置、日志或项目文件。WebUI 只允许加载 `localhost` 的 HTTPS 地址，并校验本机 Sunshine 证书。

构建并安装到当前用户的 RemoteDisplay 目录：

```bash
bash tools/mac-remote-display/build-shell.sh
open "$HOME/Library/Application Support/RemoteDisplay/SunshineShell.app"
```

首次凭据验证后启用登录项自启：

```bash
sh tools/mac-remote-display/install-shell.sh
```

本机启动层检测到已安装的控制壳时，由控制壳在菜单栏显示唯一的 Sunshine 图标。菜单提供控制面板、运行状态、启动或重启、停止服务、Virtual HID Broker 授权与下载、捐赠链接和 WebUI 凭据设置。它每 2 秒读取待配对请求，有新设备时弹出 PIN 窗口。`launchd/local.remotedisplay.shell.plist.template` 是登录项自启模板。

启动层测试：

```bash
python3 -m unittest discover -s tools/mac-remote-display/tests -p 'test_start_sunshine.py'
```

## 组成

| 文件 | 作用 |
|---|---|
| `remote-display.m` | 虚拟屏程序。用 CoreGraphics 私有接口建屏，常驻运行；`--list` 列出显示器，`--check` 检查私有接口是否可用，`--set-mode 宽 高` 切换分辨率，`--client` 为客户端模式。开发版支持 `--set-mode 宽 高 [60或120]`，缺省 60 Hz。客户端模式按 SUNSHINE_CLIENT_FPS 选择 60 或 120 Hz，只有 CoreGraphics 读回匹配才报成功。旧的宽高记录按 60 Hz 读取。 |
| `start-sunshine.py` | 启动脚本。默认录每次串流时的主屏，使用主屏原有分辨率和刷新率，并开启按需虚拟屏。传入 `--display virtual` 可沿用原来的虚拟屏启动方式，此时才探测虚拟屏的持久标识。读取 Sunshine 状态文件只为确认账号已设置，不保存、不输出密码。 |
| `launchd/*.template` | 开机启动配置模板，`__HOME__` 替换为用户目录后放入用户的 LaunchAgents。虚拟屏服务模板不自启、不保活。 |

## 构建与安装

```bash
clang -fobjc-arc -O2 -framework Cocoa -framework CoreGraphics -o remote-display remote-display.m
codesign -s - remote-display   # 本机用临时签名
```

运行目录固定为用户目录下 `Library/Application Support/RemoteDisplay/`：程序放 `bin/`，源码放 `src/`，`mode` 文件记录当前分辨率。更新程序前先停掉 `local.remotedisplay.owner`，替换后再启动，否则虚拟屏会被销毁并重建，Sunshine 要跟着重启。

## 限制

- 依赖苹果私有接口，系统升级后可能失效；启动时先跑 `--check`。
- 启动脚本把 Sunshine 的 `output_name` 写死为本次枚举到的设备编号，以虚拟屏启动时，虚拟屏重建后需重启以重新匹配。官方 PR #6023（按显示器 UUID 选录屏）合并后可以去掉这一步。
