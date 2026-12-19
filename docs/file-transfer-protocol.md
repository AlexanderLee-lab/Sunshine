# Sunshine 文件剪贴板协议

## 当前状态

主机端和配套 Moonlight Qt 客户端已经接入双向文件剪贴板的第一版协议。实现覆盖 macOS 主机、配对控制连接、主机到控制端下载、控制端到主机回传，以及 Mac 主机上的 Finder 文件剪贴板。

控制端需要使用实现了同一协议的 Moonlight 版本。对应的 Moonlight Qt 客户端实现会把远端文件分块落到控制端临时目录，再登记为本地文件剪贴板，Mac 和 Windows 都沿用这个跨平台路径。普通文本剪贴板沿用现有路径。

## 控制消息

文件剪贴板使用 Sunshine 扩展控制包类型 `0x5508`。控制包已经通过现有加密控制通道发送，不新增明文端口。

包内帧头固定为 10 字节。

| 字段 | 长度 | 说明 |
| --- | ---: | --- |
| version | 1 | 当前值为 1 |
| kind | 1 | 4 表示文件 offer，5 表示文件分块请求 |
| token | 4 | 当前文件帧使用 0，保留给后续复合剪贴板帧 |
| length | 4 | 小端序，后续 JSON 的字节数 |

单帧 JSON 上限为 60000 字节。文件内容不放入控制包。

## 文件 offer

文件 offer 使用版本 2 的 JSON。

```json
{
  "version": 2,
  "id": "64 位小写十六进制随机值",
  "type": "files",
  "source": "clipboard",
  "total_size": 1005,
  "expires_in": 3600,
  "files": [
    {"path": "a.txt", "size": 5, "dir": false, "mtime": 1700000000},
    {"path": "dir", "size": 0, "dir": true, "mtime": 1700000000},
    {"path": "dir/b.bin", "size": 1000, "dir": false, "mtime": 1700000000}
  ]
}
```

`path` 是使用 `/` 分隔的相对路径。路径不能包含绝对路径、`..`、反斜杠或空分量。目录的 `size` 必须为零。普通文件大小的总和必须等于 `total_size`。一份 offer 最多包含 10000 个文件或目录，主机最多保留 8 份未过期 offer，默认有效期为 1 小时。

## 主机到控制端

macOS 主机每 300 毫秒检查一次 Finder 剪贴板的 changeCount。发现文件 URL 后，主机读取文件树、记录文件大小和修改时间，把 offer 广播给当前串流会话。控制端收到 offer 后按文件索引和字节范围下载内容，再把完成的临时文件登记到本地文件剪贴板。

主机提供以下配对 HTTPS 路由。

```text
GET /api/v1/file-transfer/<offer-id>/<file-index>
Range: bytes=<offset>-<inclusive-end>
```

文件索引只计算普通文件，目录不占索引。主机在打开文件前重新核对 offer 中的大小和当前文件大小。文件无法读取、大小变化、索引越界或 offer 过期时拒绝下载。指定结束位置的请求最多读取 4 MiB。主机也接受省略结束位置的请求。

## 控制端到主机

控制端复制文件后发送同样的 offer。主机收到 offer 后，在 macOS 临时目录建立私有暂存树，并通过 kind 5 请求控制端逐块回传。

主机发送的分块请求格式如下。

```json
{
  "ticket": "32 位小写十六进制一次性值",
  "id": "offer-id",
  "index": 0,
  "offset": 0,
  "length": 4194304
}
```

控制端把分块 POST 到下面的配对 HTTPS 路由。

```text
POST /api/v1/file-transfer/chunk/<ticket>
X-File-Transfer-Error: optional-error
<body> raw file bytes
```

ticket 只接受一次，并绑定发起请求的串流会话和客户端证书。主机等待单块最多 30 秒。所有分块完成后，主机把暂存树的顶层文件和目录写入 macOS Finder 剪贴板，用户即可在本机 Finder 中粘贴。

## 外网连接

文件下载和分块回传复用 Sunshine 已有的配对 HTTPS 端口、证书校验和现有端口映射。无需为文件功能开放新的公网端口。外网可用性取决于现有 Moonlight 串流已经能从外网建立连接，以及路由器的端口映射或 UPnP 状态。当前实现已完成代码路径，尚未在本机之外的网络做实测。

## 配置和安全

文件剪贴板由配置项 `clipboard_sync` 控制，默认值为 `true`。关闭后不会监听 Finder 文件剪贴板，也不会注册文件传输路由。

- 只有已配对且启用的客户端可以进入串流控制通道和配对 HTTPS 路由。
- offer 和 ticket 使用随机标识，offer 过期后自动清理。
- 主机只读取用户当前复制的文件，不提供任意目录浏览。
- 符号链接、非法路径、重复路径、大小溢出和文件大小变化都会拒绝。
- 暂存根目录保留最近 8 份，超出后删除更旧的暂存树。

## 客户端匹配要求

Moonlight Qt 的配套实现负责以下动作。

- 发送本地 Mac 或 Windows 文件 offer。
- 收到主机 offer 后，在临时目录生成文件，并在 Mac 或 Windows 文件剪贴板登记本地文件 URL。
- 通过配对 HTTPS 分块下载主机文件。
- 收到主机 kind 5 请求后，从本地 offer 读取分块并 POST 回 Sunshine。

只升级 Sunshine 主机而不升级控制端时，普通串流不受影响，文件剪贴板不会形成完整闭环。第一版使用本地临时文件承载剪贴板内容，Windows 原生延迟加载的虚拟 `IDataObject` 仍可在后续版本补上。
