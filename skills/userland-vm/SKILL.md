---
name: userland-vm
description: Use the `us` CLI to manage cloud-backed userland VM instances, commands, logs and data volumes; also covers internal supervisor tools and ssh for maintainers debugging RVVM userland VMs. Use whenever the user asks to operate an instance/volume through `us`, or to run something inside a real guest.
---

# userland-vm — 客户用 `us`，维护者用内部工具

这是仓库里唯一的 Skill。客户路径只使用 `us`；内部 supervisor daemon、ssh key、doctor、release/data-root 等只在维护/调试章节出现。

一个实例 = 一个名字或 uuid = 一个 `rvvm_ash --serve` core = 一个 Alpine 用户态 VM。端口只是观察信息，不能作为实例引用。

## 客户自助：`us`

### 前置

- 发布包的 `tools/` 目录应在 `PATH` 中；否则用 `python tools/us.py ...` 代替下面的 `us ...`。
- 默认云 API：`http://127.0.0.1:8800`，默认 token：`sk-test`。平台给了其它地址时用 `US_API_URL` 覆盖。
- 整条客户链路默认只用这一个 `sk-test`：adapter 会把它同时作为 supervisor token。旧 daemon 才需要 `--supervisor-token` 或 `US_SUPERVISOR_TOKEN` 单独指定。
- 本地部署直接运行发行目录中的 `StartService.bat`：

```powershell
.\StartService.bat
```

它是 shim，实际逻辑在 `tools/start_service.py`：从自身安装目录定位 release，校验 dist 布局，然后用同一个 `sk-test` 启动 supervisor 和 adapter。

- 登录 / 退出登录：

```powershell
us auth sk-test
us auth --logout
```

### 常用命令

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

`us restart` 可对运行中的实例执行：客户 CLI 在 adapter 层先 stop 再 start，复用原数据卷。

### 数据卷

数据卷文件通过 `us` 访问，不要直接编辑宿主目录。

```powershell
us volume ls demo-data
us volume get demo-data run.sh
us volume get demo-data app.bin -o app.bin
us volume put demo-data ./app.py app.py
us volume delete demo-data app.py
us exec demo "chmod +x /persist/app.py && /persist/app.py"
```

### 自动化输出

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

`request_id` 贯穿 CLI、云 API 和 adapter；报问题时把它一起给出。

退出码固定为：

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

### 典型自助流程

1. `us health` 确认服务可用。
2. `us start demo --data demo-data` 起实例。
3. `us volume put demo-data ./payload.json payload.json` 上传文件。
4. `us exec demo "ls -l /persist && cat /persist/payload.json"` 验证文件。
5. `us logs demo -n 100` 或 `us tail demo run.log -f` 看日志。
6. 结束后 `us stop demo`；需要彻底删除数据卷时按平台流程处理。

### 客户不要做

- 不要直接读写 `<data-root>/volumes/...`。
- 不要按端口选实例；名字或 uuid 才是引用。
- 不要把内部 `tools/supervisor/us.py`、`doctor`、token 文件或 release 树路径写进客户脚本。
- 不要在客户自动化里解析人类可读输出，统一用 `--json`。

## 内部工具：supervisor 与 ssh（维护/调试用）

以下面向维护者。客户脚本不应依赖这些路径或参数。

### 内部前置检查

```powershell
python tools/supervisor/us.py doctor
python tools/supervisor/us.py health
python tools/supervisor/us.py list
```

- token 解析顺序：`--token` > `US_TOKEN` > `US_TOKEN` > `--token-file` > 最新 `release.*/runtime/supervisor/token`。
- daemon 不在：`python tools/supervisor/supervisor.py --bind 127.0.0.1:7911`（前台）。
- daemon 要活在你正在用的会话里：前台、后台任务、托盘都行。
- release 树必须同时有 `rvvm_ash_x86_64.exe` 和 `bundle/{rootfs,system,apps}.tar.gz`。
- ssh 私钥固定在该树下 `<release>/runtime/supervisor/id_ed25519`。

### 内部管理命令

```powershell
python tools/supervisor/us.py list
python tools/supervisor/us.py start probe
python tools/supervisor/us.py inspect probe
python tools/supervisor/us.py exec probe "uname -a"
python tools/supervisor/us.py cat probe
python tools/supervisor/us.py cat probe run.log
python tools/supervisor/us.py tail probe run.log -n 40
python tools/supervisor/us.py tail probe run.log -f
python tools/supervisor/us.py logs probe -n 40
python tools/supervisor/us.py restart probe
python tools/supervisor/us.py stop probe
python tools/supervisor/us.py rm probe
python tools/supervisor/us.py volume ls <卷名>
python tools/supervisor/us.py volume put <卷名> <本地文件> [远端路径]
python tools/supervisor/us.py volume put <卷名> <本地目录> [远端路径] -r
python tools/supervisor/us.py volume delete <卷名> <路径>
python tools/supervisor/us.py volume rm <卷名> --yes
```

- 名字格式 `^[A-Za-z0-9][A-Za-z0-9._-]{0,62}$`，首尾不能是 `.` 或 `-`；它同时是 guest hostname。
- `us start` 失败时退出码 1，并打印原因和下一步。
- 内部 `python tools/supervisor/us.py restart` 仍只用于 stopped/crashed/failed；客户 `us restart` 由 adapter 做 stop+start。
- 数据卷默认保留：`us rm --purge` 连它一起删；`us prune --yes` 批量清理不再被引用的卷。
- `--purge` 只看实际结果：被占用时会列出 blocked 并退出 1。

内部 API 等价入口：`GET /api/health`、`/api/instances`、`POST /api/instances`、`POST /api/instances/<name|uuid>/exec`。卷级入口见 `docs/design-userland-volume-api.md`。所有 API/WS 都要带 token。

### 直接 ssh（不走内部 CLI）

```powershell
$rel = "H:\github_repos\RVVM\release.test.windows.x86_64"
$key = "$rel\runtime\supervisor\id_ed25519"

ssh -i $key -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR `
    -o BatchMode=yes -o ConnectTimeout=10 -p 7920 root@127.0.0.1 "uname -a; echo EXIT=$?"

ssh -tt -i $key -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR `
    -o BatchMode=yes -p 7920 root@127.0.0.1
```

- 需要 pty 才有意义的测试（Ctrl+C、Ctrl+D、`stty`、`vi`、窗口尺寸）必须 `-tt`。
- Windows 用 `UserKnownHostsFile=NUL`，Linux 用 `/dev/null`。
- 裸 `ssh -p <port>` 会 `Permission denied (publickey)`，这是正常鉴权。

### `vm`：像 `bash` 一样用实例（本机已装好）

```powershell
vm
vm -c "uname -m; ls /"
vm --list
vm --name web -c "ls /data/app"
vm --start probe
```

没有 `vm` 的机器上用 `python tools/supervisor/vm.py ...`。

### 测试配方与已知坑

- 跑 guest 程序：`python tools/supervisor/us.py exec probe "/data/app/test_jobctl/bin/test_jobctl.exe"`。
- 交互式终端行为必须 pty；详见 `workflows/wf-build-and-test-win32.md`。
- WebSocket 终端桥：`python tools/supervisor/ws_smoke.py <name|uuid> <token>`，判据 `WS-BRIDGE-OK`。
- guest 内 `mount -t hostfs` 默认 `EPERM`。
- 跑自己编的程序：用 `<release>/guest-sdk/` 生成头文件，动态链接 `.so`，写进 `/persist` 后 `chmod +x` 再执行。
- `/persist/run.sh` 是就绪后的启动钩子，stdout/stderr 追加到 `/persist/run.log`。
- 不要直接打开 `<data-root>/volumes/...`；一律走卷 API / `us tail` / `us volume ...`。
- 任务结束清理自己起的实例；用户实例操作前先问。
- `us start` 报 `(exit code 5)` 是宿主侧终止 core，不是 core 或 bundle 故障。
- 401 unauthorized：daemon 强制 token；用 `--token-file` 或 `US_TOKEN`。
- `df`/`stat -f` 是合成预算，`stat` 的 inode 是 hash 后的 guest 值。
- guest 里 root 无口令、ssh 只监听 127.0.0.1；不要把实例端口暴露出去。

构建、重建 release 树、selftest 与测试基线见 `workflows/wf-build-and-test-win32.md`。
