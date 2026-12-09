# 任务：卷级文件 API 与日志流（P0 结构 + P1 流式）

目标与接口冻结见 `docs/design-userland-volume-api.md`。本文只记录执行过程、
命令、观察和恢复点，供会话中断后接着做。

## 起点

- 分支 `android-abi-host`，HEAD `6e88bd0`（上一任务：`us rm --purge` 如实报告）。
- 现状：`/api/instances/{ref}/fs/*` 依赖实例记录；记录一删，卷失联。
- 相关文件：
  - `tools/supervisor/supervisor.py`：`volume_dir`、`volume_path`、`fs_list`、
    `fs_read`、`fs_raw`、`volumes`、`remove_volume`、`prune`、`do_GET`。
  - `tools/supervisor/us.py`：`cmd_volume`、`cmd_cat`、`try_call`/`call`。
  - `tools/supervisor/selftest.py`：`check_volume_browser`、cleanup 段。
- 工作区有他人未提交改动（`include/mingw_compat/sys/stat.h`、`project.mk`、
  `src/win/compat_aliases.c`），不得纳入提交。

## 计划与进度

- [x] P0：抽卷级访问层（`volume_dir_by_name`、`fs_*_at`），实例端点改为别名；
      selftest 全绿。
- [x] P1：`stat`、游标读取（`offset/limit/reset/file_id`）、`tail`（`tail=N`）、
      SSE follow、并发上限。
- [x] P1 CLI：`us volume ls|cat|stat|tail|get`、`us tail <ref>`。
- [x] selftest：卷级列表/读取/路径逃逸、stat、游标越界 reset、tail 尾行、
      SSE follow 追加、删除后 404/gone、实例记录删除后仍可读。
- [x] 文档：skill 两份、`docs/INDEX.md`、`issues/INDEX.md`、`docs/test-timing.md`。
- [x] 测试：`selftest --probe` 与 `--full --probe`，记录耗时。
- [x] 提交（只含本任务文件）。

## 关键决策

- SSE 用 `Connection: close` + 服务端关闭结束，不用 chunked，避免 HTTP/1.1
  keep-alive 下客户端等长度。
- `follow=0` 返回普通 JSON；`follow=1` 才是 SSE，方便脚本与浏览器共用路径。
- 游标是字节偏移；`file_id = dev:ino`（ino 为 0 时退回 `ctime_ns`）。
- `tail=N` 用窗口从尾部增量扩大（64 KiB 起，四倍增长，上限 16 MiB），不整读大文件。
- 读取短开，不跨请求持句柄；这是与 Windows 删除语义共存的前提。
- 实例端点保留旧 `fs/file` 预览语义（`offset` 缺省时），避免破坏现有客户端。
- `-n 0 -f` 从当前 EOF 开始，只显示新追加的行（先 `stat` 取 size）。
- `us tail <ref>` = `inspect` 拿卷名后走卷级实现；记录没了就用
  `us volume tail <卷名>`。

## 恢复点

无未完成步骤。若后续接着做 P2/P3：web DATA 页的“跟随”按钮、`archive`
（只允许 stopped 卷），接口面见设计文档。

## 结果

实现（分支 `android-abi-host`）：

- `tools/supervisor/supervisor.py`
  - `valid_volume_name()`、`file_identity()`、`remove_tree()` 复用；
  - `volume_dir_by_name()`；`fs_list_at/fs_stat_at/fs_read_at/fs_raw_at`、
    `read_chunk_at()`（游标 + reset + file_id）、`tail_lines_at()`（尾部窗口）；
  - 实例 `fs_*` 改为委托；实例 `/fs/file` 支持 `offset/limit`；
  - `GET /api/volumes/{name}/fs|stat|tail`、`/fs/file`、`/fs/raw`；
  - `GET /api/instances/{ref}/tail` 别名；`_tail_stream()`（SSE、心跳、
    `reset`/`gone`、429 并发上限）；`DAEMON_VERSION = 0.3.0`。
- `tools/supervisor/us.py`
  - `_base_url/_error_text/call_raw/sse_events`；
  - `us tail <ref> [path] [-n N] [-f]`；
  - `us volume ls|cat|stat|tail|get|rm`（rm 行为不变）。
- `tools/supervisor/selftest.py`
  - `check_volume_browser` 增加卷级对比、stat、游标读、`us tail`、路径逃逸；
  - cleanup 段增加卷级游标/stat/reset/tail=N/SSE 追加/流中删卷；
  - `read_sse`、`_append_after`、`_delete_volume_after`。

验证：

- `python tools/supervisor/selftest.py --release release.test.windows.x86_64 --probe`
  → PASS，0 failure，**12.3 s**。
- 同上 `--full --probe` → PASS，0 failure，**18.0 s**。
- 私有 daemon 手工探针（`%TEMP%\usvol`，已清理）：
  - 游标读 `offset=6&limit=6` → `line2\n`，越界 `offset=999` → `reset=true`；
  - `tail -n 1`、`volume cat`、`volume get -o` 正常；
  - `tail -f` 追加后打印新行；尾随时 `volume rm --yes` 删除成功，
    tail 收到 `gone` 退出；
  - 实例 `us start --data` 后 `us tail <ref>` 正常；`us rm` 后
    `us volume tail <卷名>` 仍可读；随后 `volume rm --yes` 删除。
- `-n 0 -f`：只输出连接后追加的 `new1`，不回放旧内容；`volume get` 落盘一致。

遗留（未做，属设计中的 P2/P3）：

- web DATA 页“跟随”按钮；`archive` 备份流（一致性只允许 stopped 卷）。
- `cmock/vmrun.py` 的改造在另一个仓库，需另行确认后再改。
- 旧 daemon（0.2.x）没有卷级入口；升级后需重启 daemon。

