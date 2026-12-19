# Sunshine IPP 打印桥协议第一版

## 目标

第一版把控制端的 PDF 打印请求转发给 Mac 主机的本机打印系统。控制端只看到 Sunshine 分配的打印机 ID，主机使用 CUPS 提交 IPP 作业。USB 打印机继续由 CUPS 的 USB 队列接收作业。

协议消息使用 JSON，打印数据按最多 4 MiB 的分块传输。单个 PDF 最大 64 MiB，格式固定为 `application/pdf`。控制通道消息使用 Sunshine 已协商的控制协议加密，HTTPS 接口复用 Sunshine 的客户端证书校验。打印机清单和打印数据只接受当前已配对的控制端。

## 控制通道消息

打印桥使用 Sunshine 扩展控制类型 `0x5505`、`0x5506` 和 `0x5507`。请求和响应先写入普通 `control_header_v2`，再按照当前会话的 `controlProtocolType` 经过 Sunshine 的控制加密封装。客户端发送请求时，`0x5505` 的 JSON 结构如下。

```json
{"version":1,"type":"printer_request","op":"list"}
```

`op` 支持 `list`、`begin`、`status` 和 `cancel`。`begin` 在 `job` 字段中携带完整的 `print_job`，`status` 和 `cancel` 携带 `job_id`。响应类型为 `0x5507`，结构包含 `ok`、`op`、`message`，成功的作业操作还包含 `status`。`list` 成功时直接包含 `printers` 数组。

`0x5506` 的二进制帧使用小端字段，布局为 `SPB1`、`job_id_length:u16`、`offset:u64`、`flags:u8`、`data_length:u32`、`job_id` 和 `data`。`flags` 只允许最低位，最低位表示最后一块。`job_id_length` 最大 128，`data_length` 必须在 1 到 4 MiB 之间。主机按作业身份绑定的会话和严格递增的 `offset` 接收数据。

## 打印机清单

主机发送 `printers` 消息。

```json
{
  "version": 1,
  "type": "printers",
  "transport": "ipp",
  "printers": [
    {
      "id": "printer-<sha256>",
      "name": "Office Printer",
      "transport": "ipp",
      "state": "idle",
      "accepting_jobs": true,
      "formats": ["application/pdf"]
    }
  ]
}
```

`id` 由本机 CUPS 队列名和设备身份稳定计算，控制端保存该 ID 用于后续作业。主机不把 CUPS 的本地设备 URI 暴露给控制端。`state` 可取 `idle`、`printing`、`stopped` 和 `unknown`。第一版只声明 PDF。

## 打印作业

控制端先发送作业元数据。

```json
{
  "version": 1,
  "type": "print_job",
  "transport": "ipp",
  "id": "job-01",
  "printer_id": "printer-<sha256>",
  "document_name": "report.pdf",
  "format": "application/pdf",
  "total_size": 120034
}
```

随后发送数据分块。每个分块携带作业 ID、起始偏移、字节数和是否为最后一块。最后一块必须正好结束于 `total_size`。主机收到完整文件后通过 CUPS `lp` 或等价的 IPP 提交接口提交作业。

```json
{
  "version": 1,
  "type": "print_chunk",
  "job_id": "job-01",
  "offset": 0,
  "length": 120034,
  "last": true
}
```

JSON 只承载分块元数据，实际 PDF 字节由控制通道的二进制帧承载。重传时使用相同的 `offset`，主机拒绝越界、空块、超过 4 MiB 的块和错误的 `last` 标记。

## 主机样板

Sunshine 的 Mac 主机服务直接调用 `/usr/bin/lpstat` 枚举队列，并用参数化的 `/usr/bin/lp` 提交 PDF。`tools/mac-remote-display/printer-bridge.py` 提供独立的 `--list` 和 `--print` 可运行样板，可在没有真实打印机时验证控制端请求。测试通过注入命令执行器验证。

## HTTPS 兼容入口

已配对客户端可以通过 Sunshine HTTPS 服务访问同一主机服务。服务端已经在 TLS 握手阶段校验客户端证书，接口只复用该认证结果，不接受额外的匿名身份字段。

- `GET /printer-bridge/printers` 返回 `printers` 消息。
- `POST /printer-bridge/jobs` 接收 `{"job": <print_job>}` 并创建作业。
- `POST /printer-bridge/jobs/<job_id>/data?offset=<n>&last=0|1` 接收原始 PDF 分块。
- `GET /printer-bridge/jobs/<job_id>` 返回作业状态。
- `DELETE /printer-bridge/jobs/<job_id>` 取消仍在接收中的作业。

HTTPS 请求按已验证的客户端证书绑定作业状态，控制通道请求按配对客户端证书绑定作业状态。作业默认五分钟没有新数据就转为 `expired`，完成提交后临时文件立即删除，服务最多同时保留八个作业状态。

## 生命周期与边界

- 作业必须来自已配对且当前启用的控制会话。
- 打印机 ID 和作业 ID 只作为 opaque token 使用。
- 主机每次提交前重新检查队列仍存在且接受作业。
- 控制端必须按 `status` 响应确认 `completed` 或 `failed`，超时和取消后的作业不能继续写入。
- 主机接口以队列 ID 和 PDF 分块为边界，USB 打印机沿本机 CUPS 队列进入相同流程。
- 第一版控制端适配范围为 Mac 和 Windows，移动端沿后续桥接适配。
