# 设计：卷级文件 API 与日志流（volume API）

**不是现状。** 本文冻结于 2026-12-09 的决策：把 `<data-root>/volumes/` 当作一等
资源，提供与实例解耦的文件读取和日志流。当前实现进度见
`docs/task-volume-api.md`；现状以 `docs/arch-userland.md` / 代码为准。

## 目标

- 外部工具（CI、`cmock/vmrun.py` 之类）**永远不直接打开宿主卷内文件**。
- VM 活着时既能走 guest 程序，也能走 API；guest 程序或实例记录没了，仍能走 API。
- 日志是流式资源，按游标增量读取，不依赖对宿主文件的长期持有。

## 不变量

1. 卷的标识是 `volumes/` 下的目录名；实例只是当前的挂载者。
2. 宿主路径是实现细节，API 只返回相对路径与文件名，绝不返回宿主绝对路径。
3. guest 是唯一写者。API 只读 + 生命周期操作，不提供写文件。
4. 任何一次 API 读取都**短开文件**（open→seek→read→close），不跨请求持句柄。
   Windows 上 `FILE_SHARE_DELETE` 缺失会让一个读句柄阻塞 purge，短开从根上避免。
5. 删除始终显式：`DELETE /api/volumes/{name}?yes=1`，默认干跑；被实例引用或
   被存活 daemon 持锁时 409；删不掉时返回 `blocked`，不谎报成功。

## API

实例作用域 `/api/instances/{ref}/...` 保留为便利入口，内部解析为卷名后复用同一
实现；卷级入口在实例记录不存在时仍然可用。

| 方法 | 路径 | 语义 |
|---|---|---|
| GET | `/api/volumes` | 列表：name、bytes、attached port、locked |
| GET | `/api/volumes/{name}/fs?path=` | 列目录 |
| GET | `/api/volumes/{name}/stat?path=` | `type/size/mtime/file_id`；`file_id` 用于游标校验 |
| GET | `/api/volumes/{name}/fs/file?path=&offset=&limit=` | 读；无 `offset` 时是旧版预览（前 64 KiB），有 `offset` 时按游标 |
| GET | `/api/volumes/{name}/fs/raw?path=` | 整文件下载（`fs/file?raw=1` 等价；有大小上限） |
| GET | `/api/volumes/{name}/tail?path=&offset=&tail=&limit=&follow=&timeout=&file_id=` | 日志流：`follow=0` 返回一段 JSON，`follow=1` 返回 SSE |
| DELETE | `/api/volumes/{name}?yes=1` | 删除无主卷（已有） |

默认 `path`：`/tail` 用 `run.log`，其余为空（目录根或必填）。

### 游标读取

`file?path=&offset=&limit=`：

```json
{"path":"run.log","offset":1024,"next":2048,"size":4096,
 "file_id":"3f2a-1b4c","reset":false,"text":"...","binary":false}
```

- `offset` 为字节偏移，允许负数（从尾部数）；`limit` 默认 64 KiB，上限 1 MiB。
- `size < offset`，或调用方传入的 `file_id` 与当前文件不一致（轮转/替换）→
  `reset: true`，`offset` 归 0 重新读。
- `tail=N`：从文件尾取最后 N 行，返回起始 `offset`，供后续 follow 继续。

### 日志流（SSE）

`GET /api/volumes/{name}/tail?path=run.log&follow=1&timeout=20`

```text
event: data
id: 2048
data: {"path":"run.log","offset":1024,"next":2048,"size":2048,
       "file_id":"3f2a-1b4c","reset":false,"text":"..."}

event: reset
data: {"offset":0,"next":0,...,"reset":true}

event: gone
data: {"reason":"no volume named ..."}

: ping
```

- `id` 就是 `next` 偏移；客户端重连时用 `?offset=`（或 `Last-Event-ID`）。
- 服务端每 200–500 ms 短开读一次；无数据时每 10 s 发一次 `: ping` 心跳。
- 服务端在 `timeout`（默认 20 s，上限 30 s）后主动结束；客户端带上次偏移重连，
  因此调用方看到的是连续流。
- 卷或文件消失 → `event: gone` 后结束；客户端退出并报告。
- 并发流上限 16（每进程），超出 429。

## 生命周期

| 状态 | 读/流 | 删除 |
|---|---|---|
| VM 活着、记录在 | 可用，读 guest 正在追加的内容 | 409；先 `us rm`（内部先 stop） |
| VM 停了、记录在 | 可用，语义相同 | `us rm` / `--purge` |
| 记录没了、卷还在 | 可用（卷级入口） | `us volume rm` |
| 卷已删 | 404；进行中的流收到 `gone` | — |

删除与流互不阻塞：流是短开的，删除不会因 tailer 失败；tailer 下一次轮询拿到
`gone` 自然结束。

## 安全

- 路径校验复用 `volume_path`：只接受 `/persist` 内相对路径，拒绝绝对路径、
  `..`、盘符、symlink 逃逸。
- token 与现有 API 相同（`Authorization: Bearer`）。浏览器 `EventSource` 不能带头；
  当前实现**没有**接受 `?token=`，Web 的“跟随”按钮属 P2，届时再按 WS 的写法加
  查询串鉴权，并在文档里提醒 URL 不进访问日志。
- 读取大小、并发、超时都有上限；不提供正则搜索等 CPU 放大面。

## 非目标

- 不提供写文件、删除单文件、重命名等 guest 数据修改能力。
- 不做 `grep`/全文索引；客户端流式过滤。
- 不做边写边打包的一致性快照（后续若要 `archive`，只允许 stopped 卷）。

## 迁移

1. 卷访问层从"port→data"改为"name→目录"，实例端点成为别名。
2. `us volume ls|cat|stat|tail|get` 与 `us tail <ref>`；`us cat <ref>` 保持。
3. 文档与 skill 明确：**禁止直接打开 `<data-root>/volumes/…`**，一律走 API/CLI。
4. 外部工具把 `open(run.log)` 改为 `us volume tail … -f` 或 HTTP。

## 验收

- 卷级与实例级读结果一致；实例记录删除后卷级仍可读。
- `tail -f` 能跨重启追加（`O_APPEND`）、轮转后收到 `reset`。
- tail 活跃时 `us volume rm` 不被阻塞；删除后流收到 `gone`。
- 路径逃逸 400、卷不存在 404、并发超限 429。
- client 不接触宿主路径（响应中无盘符/用户名）。
