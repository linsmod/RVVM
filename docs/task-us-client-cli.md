# task: us client CLI 契约层

本文件是自包含执行记录，用于中断后恢复。计划层见 `docs/todo-us-client-cli.md`。

## 本轮范围

- 做：客户 CLI、最小本地 adapter、唯一客户 Skill `skills/userland-vm/SKILL.md`、`tools/us` / `tools/us.cmd` wrapper、`us auth --logout`、发布白名单、两套 selftest、索引登记。
- 边界：云 API 默认 `http://127.0.0.1:8800`，cloud token 默认 `sk-test`；adapter 不做 tenant/project，只映射到一个本地 supervisor。
- 不做：多租户服务、登录自动刷新、`rm --purge` 权限约束。
- 不改：`tools/supervisor/us.py`、`tools/supervisor/supervisor.py`、RVVM C 源码。
- 原因：当前只有一两个客户，localhost + 静态 token 足够；客户更新 Skill 后应能自助完成实例、日志和卷操作。

## 关键路径

| 用途 | 路径 |
|---|---|
| 计划 | `docs/todo-us-client-cli.md` |
| 客户 CLI | `tools/us.py` |
| 直接命令入口 | `tools/us`（POSIX）、`tools/us.cmd`（Windows） |
| dist 运行入口 | `StartService.bat`（shim）、`tools/start_service.py`（实际逻辑） |
| 客户 Skill | `skills/userland-vm/SKILL.md`（唯一 Skill，客户路径用 `us`） |
| CLI 契约自测 | `tools/us_selftest.py` |
| 本地云 adapter | `tools/us_adapter.py` |
| adapter 端到端自测 | `tools/us_adapter_selftest.py` |
| 发布白名单 | `tools/publish-TEST.py` |
| 总索引 | `TOC.md` |
| 内部工具 | `tools/supervisor/us.py`（保持原样） |

## 用户可见命令

公开帮助只展示业务语义：

```text
us auth [TOKEN]
us list
us inspect <ref> [FIELD ...]
us start NAME
us restart <ref>
us stop <ref>
us exec <ref> <command...>
us logs <ref> [-n N]
us tail <ref> <path> [-n N] [-f]
us cat <ref> [PATH]
us volume ls <name> [PATH]
us volume get <name> PATH [-o FILE]
us volume put <name> LOCAL [REMOTE]
us volume delete <name> PATH
us health
```

全局 `--json` 用于自动化输出。平台配置（API 地址、凭据缓存）通过环境变量或本地配置文件提供，不进入公开帮助。

## 云 API 契约（mock 按此实现）

所有请求带：

- `Authorization: Bearer <token>`（`auth` 除外）
- `X-Request-ID: <uuid4>`

响应统一为：

```json
{"ok": true, "command": "list", "data": {}, "error": null, "request_id": "..."}
```

错误响应统一为：

```json
{"ok": false, "command": "exec", "data": null,
 "error": {"code": "INSTANCE_NOT_READY", "message": "...", "hint": "..."},
 "request_id": "..."}
```

| CLI 命令 | 云 API |
|---|---|
| `auth` | `POST /v1/auth`，body `{"token":"sk-..."}` |
| `list` | `GET /v1/instances` |
| `inspect` | `GET /v1/instances/<ref>?fields=a,b` |
| `start` | `POST /v1/instances`，body `{"name","data"}` |
| `restart` / `stop` | `POST /v1/instances/<ref>/restart|stop` |
| `exec` | `POST /v1/instances/<ref>/exec`，body `{"cmd"}` |
| `logs` | `GET /v1/instances/<ref>/logs?tail=N` |
| `tail` | `GET /v1/instances/<ref>/tail?path=&n=&offset=&follow=` |
| `cat` | `GET /v1/instances/<ref>/files?path=` |
| `volume ls` | `GET /v1/volumes/<name>/files?path=` |
| `volume get` | `GET /v1/volumes/<name>/files/raw?path=`（原始字节） |
| `volume put` | `PUT /v1/volumes/<name>/files/raw?path=`（原始字节） |
| `volume delete` | `DELETE /v1/volumes/<name>/files?path=` |
| `health` | `GET /v1/health` |

`tail -f` 走 SSE：每条事件输出一条独立的 `--json` 信封；非 `--json` 输出只写文本内容。

## 返回结构

| 命令 | `data` |
|---|---|
| `list` | `{"instances":[...]}` |
| `inspect` | `{"instance":{...}}` |
| `start` / `restart` / `stop` | `{"name","uuid","actual"}` |
| `exec` | `{"stdout","stderr","exit"}` |
| `logs` | `{"lines":[...]}` |
| `tail` | `{"text","next"}`；follow 时逐事件同样结构 |
| `cat` | `{"path","text","truncated","binary"}` |
| `volume ls` | `{"entries":[...]}` |
| `volume get` | `{"path","size","base64"}`（`--json` 时） |
| `volume put` | `{"path","size"}` |
| `volume delete` | `{"path"}` |
| `health` | `{"status",...}` |

`us exec` 的远程命令退出码进入 `data.exit`；CLI 退出码仍按固定表，表示请求本身是否成功。

## 退出码与错误映射

| 退出码 | 含义 |
|---|---|
| 0 | 命令成功 |
| 2 | 客户参数或配置错误 |
| 3 | 登录态失效 |
| 4 | 权限不足 |
| 5 | 实例/卷状态不满足命令要求 |
| 6 | 服务暂时异常 |
| 7 | 云 API 其他错误 |

| 场景 | 错误码 | 退出码 |
|---|---|---|
| 401 或 body.code=`AUTH_EXPIRED` | `AUTH_EXPIRED` | 3 |
| 403 | `PERMISSION_DENIED` | 4 |
| 404 且 ref 是实例 | `INSTANCE_NOT_FOUND` | 5 |
| 404 且 path 是卷文件 | `VOLUME_FILE_NOT_FOUND` | 5 |
| 409 实例未就绪 | `INSTANCE_NOT_READY` | 5 |
| 503 / 504 | `SERVICE_UNAVAILABLE` | 6 |
| 其他云 API 错误 | `CLOUD_API_ERROR` | 7 |
| 本地参数错误 | `BAD_REQUEST` | 2 |

## 登录态

- `US_HOME` 覆盖配置根目录；默认 `~/.us`。
- token 文件：`<US_HOME>/token`，创建时权限 0600（Windows 尽力而为）。
- 配置文件：`<US_HOME>/config.json`，键 `api_url`。
- 默认：`US_API_URL=http://127.0.0.1:8800`；无 token 文件且无 `US_TOKEN` 时默认 `sk-test`（服务端仍可拒绝）。
- adapter 默认把同一个 `sk-test` 作为 supervisor token；旧 daemon 才需要 `--supervisor-token` 或 `US_SUPERVISOR_TOKEN` 覆盖。
- 环境变量：`US_API_URL` 覆盖配置文件；`US_TOKEN` 覆盖 token 文件，用于 CI。
- `us auth` 交互式提示（不回显）；`us auth <TOKEN>` 非交互式；`us auth --logout` 删除本地 token 文件。是否接受 `sk-test` 由服务端决定。

## 验证

```powershell
python tools/us_selftest.py --probe
python tools/us_adapter_selftest.py --probe
python tools/publish-TEST.py --probe
```

自测启动本地 mock 云 API，使用独立临时 `US_HOME`，覆盖：

1. `list/inspect/health` 的 JSON 信封与 `request_id`。
2. `auth sk-test` 写 token；`US_TOKEN=bad` 返回 3 / `AUTH_EXPIRED`。
3. 403 返回 4 / `PERMISSION_DENIED`；503 返回 6 / `SERVICE_UNAVAILABLE`。
4. 参数错误返回 2。
5. `exec` 的远程退出码进 `data.exit`，CLI 退出 0。
6. `volume put/get/delete` 原始字节路径。
7. 非 `--json` 输出不含信封。
8. `us auth --logout` 删除 token 文件。

2026-12-12 实测：`python -m py_compile tools/us.py tools/us_adapter.py tools/us_selftest.py tools/us_adapter_selftest.py tools/publish-TEST.py` 通过；`python tools/us_selftest.py --probe` **PASS: 23 checks (3.33s)**；`python tools/us_adapter_selftest.py --probe` **PASS: 9 checks (2.33s)**；`python tools/publish-TEST.py --probe` **0 failure(s)**（含 `tools/us.py`、`tools/us_adapter.py`、wrapper、唯一 Skill 与直接 `http://<host>/SKILL.md` 发布检查）。无真实云、supervisor 或 guest 依赖。

首次运行曾 5/22 failed：测试顺序把 `list` 放在 `auth` 前，且 mock 的卷 raw 路由层级写错；两处已修后复测全绿。adapter 自测首跑因参数解析未接 `--probe` 失败，已修后复测全绿。

## 恢复点

- 若中断在 CLI 实现：先跑 `./tools/us --help`（POSIX）或 `python tools/us.py --help`，确认公开帮助只含业务参数。
- 若中断在 CLI 契约：先跑 `python tools/us_selftest.py --probe`；失败项按上面 8 条逐个定位。
- 若中断在 adapter：先跑 `python tools/us_adapter_selftest.py --probe`，它验证 CLI → adapter → mock supervisor。
- 若中断在发布：先跑 `python tools/publish-TEST.py --probe`，确认 client CLI、adapter、wrapper、唯一 Skill 和直接 `http://<host>/SKILL.md` 发布都被覆盖。
- 客户 Skill 在 `skills/userland-vm/SKILL.md`；客户路径用 `us ...`，内部 `tools/supervisor/us.py` 只保留给维护/调试章节。

## 未解决 / 下一步

- 端口 `8800` 是本仓库默认值；若部署已有固定端口，用 `US_API_URL` 覆盖，不必改 CLI。
- adapter 目前是单机静态 token，无租户、审计和权限点；一两个客户够用，多客户时需要另做服务端。
- `request_id` 已贯穿 CLI 和 adapter；supervisor 侧只透传 header，尚未做日志检索。
- 尚未在真实 supervisor 上跑 CLI → adapter 全链路；adapter 自测只覆盖 mock supervisor。
- 登录自动刷新、`rm --purge` 权限约束和 `tail -f` 真实 SSE 流仍未完成。
