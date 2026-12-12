---
name: us
description: Use the `us` CLI to manage cloud-backed userland VM instances: authenticate, list and inspect instances, start/restart/stop them, run commands, read logs, follow files, and upload/download/delete files in data volumes. Use whenever the user asks to operate an instance or volume through `us`, or when automation needs stable JSON output from `us`.
---

# us — 客户实例与数据卷操作

`us` 是客户侧命令。客户通过它访问云 API，不需要知道 supervisor 地址、token 文件、data-root 或 release 树位置。

## 前置

- 发布包的 `tools/` 目录应在 `PATH` 中；如果不能，用 `python tools/us.py ...` 代替下面的 `us ...`。
- 默认云 API：`http://127.0.0.1:8800`，默认 token：`sk-test`。平台若给了其它地址，用 `US_API_URL` 覆盖。
- 若本地部署尚未启动 adapter：确认 supervisor 已在 `127.0.0.1:7911` 运行，然后执行：

```powershell
python tools/us_adapter.py
```

- 登录态默认已可用；显式登录：

```powershell
us auth sk-test
us auth --logout                           # 清除本地缓存 token
```

## 基本操作

```powershell
us --help                                  # 查看公开命令
us health                                  # 服务健康
us list                                    # 列出实例
us inspect demo                            # 实例详情（常用字段）
us inspect demo name uuid actual           # 只看指定字段
us start demo                              # 创建并启动名为 demo 的实例
us start demo --data demo-data             # 指定数据卷名
us restart demo                            # 重启 stopped/crashed/failed 实例
us stop demo                               # 停止实例
us exec demo "uname -a"                    # 在实例里执行一条命令
us logs demo -n 50                         # 最近 50 行实例日志
us cat demo                                # 读数据卷 run.sh（默认）
us cat demo run.log                        # 读数据卷里的指定文件
us tail demo run.log -n 40                 # 尾部日志
us tail demo run.log -f                    # 持续跟随（Ctrl+C 结束）
```

实例引用只接受名字或 uuid。端口只是观察信息，不能作为实例引用。

## 数据卷

数据卷文件通过 `us` 访问，不要直接编辑宿主目录。

```powershell
us volume ls demo-data                     # 列卷内文件
us volume get demo-data run.sh             # 输出到 stdout（二进制会写原始字节）
us volume get demo-data app.bin -o app.bin # 下载到本地文件
us volume put demo-data ./app.py app.py    # 上传单个文件
us volume delete demo-data app.py          # 删除卷内单个文件
```

上传后要在 guest 里运行可执行文件时，先 `chmod +x`：

```powershell
us exec demo "chmod +x /persist/app.py && /persist/app.py"
```

## 自动化输出

所有命令都支持 `--json`：

```powershell
us --json list
us --json inspect demo
us --json exec demo "uname -a"
```

成功信封固定为：

```json
{
  "ok": true,
  "command": "list",
  "data": {},
  "error": null,
  "request_id": "..."
}
```

失败信封固定为：

```json
{
  "ok": false,
  "command": "inspect",
  "data": null,
  "error": {
    "code": "INSTANCE_NOT_FOUND",
    "message": "实例不存在",
    "hint": "先运行 us list"
  },
  "request_id": "..."
}
```

`request_id` 贯穿 CLI、云 API 和 adapter；报问题时把它一起给出。

## 退出码

| 退出码 | 含义 | 常见处理 |
|---|---|---|
| 0 | 成功 | 继续 |
| 2 | 参数或配置错误 | 看 `us --help` |
| 3 | 登录态失效 | 重新 `us auth <TOKEN>` |
| 4 | 权限不足 | 找平台开通权限 |
| 5 | 实例/卷状态不满足 | `us list` 或 `us volume ls` 后重试 |
| 6 | 服务暂时异常 | 检查 adapter / supervisor 后重试 |
| 7 | 云 API 其他错误 | 带 `request_id` 报平台 |

`us exec` 的远端命令退出码在 `data.exit`；`us` 自己的退出码只表示请求是否成功。

## 典型自助流程

1. `us health` 确认服务可用。
2. `us start demo --data demo-data` 起实例。
3. `us volume put demo-data ./payload.json payload.json` 上传文件。
4. `us exec demo "ls -l /persist && cat /persist/payload.json"` 验证文件。
5. `us logs demo -n 100` 或 `us tail demo run.log -f` 看运行日志。
6. 结束后 `us stop demo`；需要彻底删除时按平台流程处理数据卷。

## 不要做

- 不要直接读写 `<data-root>/volumes/...`。
- 不要按端口选实例；名字或 uuid 才是引用。
- 不要把内部 `tools/supervisor/us.py`、`doctor`、token 文件或 release 树路径写进客户脚本。
- 不要在客户自动化里解析人类可读输出，统一用 `--json`。
