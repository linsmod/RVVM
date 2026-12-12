# todo: us client CLI

## 目标态

`us` 是云服务面向客户的 client CLI。客户通过登录态使用 `us` 管理实例、执行命令、读取日志和操作数据卷。命令名、参数风格、JSON 输出习惯沿用现有客户共识。

客户调用链固定为：

```text
客户登录
  -> us CLI
  -> 云 API
  -> 平台 adapter
  -> supervisor
  -> VM / 卷
```

平台配置承载 supervisor 地址、服务凭据、data-root、release 树位置。客户输入承载实例名或 uuid、命令、路径、日志行数、跟随标志、本地上传文件等业务参数。

本地 daemon 启动、凭据迁移、selftest、原始 doctor 诊断由独立 内部工具 承载，并采用独立命令和文档入口。

## 能力边界

`us` 对外承载以下客户能力：
- 交互式登录：`us auth` input or paste sk-xxxx
- 非交互式: `us auth <TOKEN>`
- 实例发现：`us list`
- 实例详情：`us inspect <ref> [FIELD ...]` if no filed specified, returns useful common parts.
- 实例生命周期：`us start NAME`、`us restart <ref>`、`us stop <ref>`
- 命令执行：`us exec <ref> <command...>`
- 日志查看：`us logs <ref> [-n N]`、`us tail <ref> <path> [-n N] [-f]`
- 数据文件：`us cat`、`us volume ls/get/put/delete`
- 服务健康：`us health`

实例引用采用名字或 uuid。端口承载观察与诊断信息，寻址统一使用名字或 uuid。
登录凭据在客户端，是否接受sk-test作为token，过期时间，是否login时自动刷新等由服务端的设置决定。
公开帮助中展示的参数围绕业务语义：实例、命令、路径、文件、日志行数、输出格式、等待方式。凭据路径、data-root、supervisor 地址、release 树路径归入平台配置和 内部工具 文档。

## 输出契约

客户交互输出保持简洁可读。自动化场景使用 `--json`。

`--json` 输出固定包含：

```json
{
  "ok": true,
  "command": "inspect",
  "data": {},
  "error": null,
  "request_id": "..."
}
```

错误输出固定包含：

```json
{
  "ok": false,
  "command": "exec",
  "data": null,
  "error": {
    "code": "INSTANCE_NOT_READY",
    "message": "实例尚未就绪",
    "hint": "稍后重试或查看实例日志"
  },
  "request_id": "..."
}
```

退出码固定为：

| 退出码 | 含义 |
|---|---|
| `0` | 命令成功 |
| `2` | 客户参数错误 |
| `3` | 登录态失效 |
| `4` | 权限不足 |
| `5` | 实例状态不满足命令要求 |
| `6` | 服务暂时异常 |
| `7` | 云 API 返回其他错误 |

## 错误映射

| 场景 | CLI 错误码 |
|---|---|
| 用户会话过期 | `AUTH_EXPIRED` |
| 权限不足 | `PERMISSION_DENIED` |
| 实例名或 uuid 解析失败 | `INSTANCE_NOT_FOUND` |
| 实例未就绪 | `INSTANCE_NOT_READY` |
| 卷文件不存在 | `VOLUME_FILE_NOT_FOUND` |
| 云后端访问 supervisor 失败 | `SERVICE_UNAVAILABLE` |
| supervisor token 轮换或配置异常 | `SERVICE_UNAVAILABLE` |

客户可见消息描述操作结果与下一步动作。平台诊断细节进入云后端日志和 内部工具 诊断入口。

## 优先级

### P0：客户调用面

- 固定 `us --help` 的公开命令集合与参数集合。
- `us` 默认使用云登录态调用云 API。
- 云 API adapter 将 `us` 命令映射到现有 supervisor 操作。
- 建立统一退出码和错误码。
- 更新客户 Skill，使用 `us` 命令描述部署、调试、日志、数据文件操作。

### P1：契约稳定性

- 为所有命令补齐 `--json`。
- 固定 `inspect/start/restart/stop/exec/logs/tail/volume` 的返回结构。
- 加入 `request_id`，串联客户请求、云 API 日志、supervisor 操作日志。
- 对 `rm --purge`、`volume delete`、`volume put` 加入客户权限与审计约束。
- 为常用命令增加超时、等待和取消语义。

### P2：文档与自动化

- 客户文档统一采用 `us` 语法。
- 自动化脚本统一采用 `us ... --json`。
- 发给客户的 Skill 引导统一通过 `us` 完成实例操作。
- 内部工具 文档独立维护本地管理命令、凭据配置、daemon 启动、selftest 与原始 doctor 输出。

## 依赖

- 云 API 提供稳定的用户认证入口。
- 云后端具备 tenant/project 到 supervisor 实例的映射能力。
- 云后端 adapter 覆盖现有 `us` 命令集合。
- 客户 CLI 具备登录态缓存、刷新和退出登录能力。
- 云 API 日志支持 `request_id` 贯穿。

## 验收标准

- 客户安装 `us` 并完成登录后，可以执行 `us list`、`us inspect <ref>`、`us exec <ref> "uname -a"`。
- `us --help` 中展示的命令和参数均属于客户业务语义。
- 凭据、data-root、supervisor 地址、release 树位置集中在平台配置和 内部工具 文档。
- supervisor token 轮换后，客户 CLI 使用体验保持一致。
- 每条 `us` 命令都有稳定退出码，`--json` 输出包含 `ok`、`command`、`data`、`error`、`request_id`。
- 权限、审计、错误映射在云 API 层完成。
- 客户 Skill 中的部署、日志、实例操作全部通过 `us` 命令表达。
