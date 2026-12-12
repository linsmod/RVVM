---
name: userland-vm
description: Use the `us` CLI to manage cloud-backed userland VM instances, run commands, read logs, follow files and transfer data volumes. Use whenever a tenant asks to operate an instance or volume through `us`, or when automation needs stable JSON output from `us`.
---

# userland-vm — 用 `us` 管理实例和数据卷

客户通过 `us` 访问已就绪的服务。服务地址、登录态、平台配置和实例落点由平台提供；本 Skill 只覆盖客户可见的实例、命令、日志和文件操作。

## 前置

- `us` 已在 `PATH` 中；不能直接调用时，用 `python tools/us.py ...` 代替下面的 `us ...`。
- 显式登录 / 退出登录：

```powershell
us auth sk-test
us auth --logout
```

- 不确定服务是否可用时：

```powershell
us health
```

不可用时联系平台管理员，不要在客户脚本里排查平台部署细节。

## 常用命令

```powershell
us --help
us health
us list
us inspect demo
us inspect demo name uuid actual
us start demo
us start demo --data demo-data
us restart demo
us stop demo
us exec demo "uname -a"
us logs demo -n 50
us cat demo
us cat demo run.log
us tail demo run.log -n 40
us tail demo run.log -f
```

实例引用只接受名字或 uuid。端口只是观察信息，不能作为实例引用。

`us restart` 对运行中的实例也有效：会先停止再启动，并复用原数据卷。

## 数据卷

数据卷文件通过 `us` 访问，不要直接编辑文件所在的宿主目录。

```powershell
us volume ls demo-data
us volume get demo-data run.sh
us volume get demo-data app.bin -o app.bin
us volume put demo-data ./app.py app.py
us volume delete demo-data app.py
us exec demo "chmod +x /persist/app.py && /persist/app.py"
```

## 自动化输出

所有命令支持 `--json`：

```powershell
us --json list
us --json inspect demo
us --json exec demo "uname -a"
```

成功信封：

```json
{
  "ok": true,
  "command": "list",
  "data": {},
  "error": null,
  "request_id": "..."
}
```

失败信封：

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

`request_id` 贯穿 CLI、云 API 和服务端；报问题时把它一起给出。

退出码固定为：

| 退出码 | 含义 | 常见处理 |
|---|---|---|
| 0 | 成功 | 继续 |
| 2 | 参数或配置错误 | 看 `us --help` |
| 3 | 登录态失效 | 重新 `us auth <TOKEN>` |
| 4 | 权限不足 | 找平台开通权限 |
| 5 | 实例/卷状态不满足 | `us list` 或 `us volume ls` 后重试 |
| 6 | 服务暂时异常 | 稍后重试或联系平台 |
| 7 | 云 API 其他错误 | 带 `request_id` 报平台 |

`us exec` 的远端命令退出码在 `data.exit`；`us` 自己的退出码只表示请求是否成功。

## 典型自助流程

1. `us health` 确认服务可用。
2. `us start demo --data demo-data` 起实例。
3. `us volume put demo-data ./payload.json payload.json` 上传文件。
4. `us exec demo "ls -l /persist && cat /persist/payload.json"` 验证文件。
5. `us logs demo -n 100` 或 `us tail demo run.log -f` 查看日志。
6. 结束后 `us stop demo`；需要彻底删除数据卷时按平台流程处理。

## 不要做

- 不要直接读写文件所在的宿主目录，一律使用 `us volume ...`。
- 不要按端口选实例；名字或 uuid 才是引用。
- 不要把平台内部路径、服务配置或运维命令写进客户脚本。
- 不要在自动化里解析人类可读输出，统一用 `--json`。
