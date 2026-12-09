# fix: `us rm --purge` 静默失败并谎报成功，残留卷无法定向删除

## 现象

2026-12-09 客户日志：`mockserver-live-5839c9a5` 在 `us volumes` 里显示 `idle`，
但实例记录已不存在、`--purge` 看起来没生效。数据库事件里却有：

```
2026-12-09T11:43:18 port=7975 deleted data=purged
```

而 `<data-root>/volumes/mockserver-live-5839c9a5/` 仍然完整存在（19 个文件、27.6 MB）。
占用探测显示 `run.log` 被客户的 `cmock/vmrun.py --logs`（pid 42328）打开着。

`us rm` 之后实例记录已删，`us rm <卷名> --purge` 只会得到
`404 no instance named or uuided ...`，只能 `us prune --yes` 全量清，或者手删目录。

## 根因

1. `Supervisor` 删除卷用的是 `shutil.rmtree(..., ignore_errors=True)`
   （`tools/supervisor/supervisor.py`，原 DELETE 分支）。Windows 上有一个文件被
   其他进程以不带 `FILE_SHARE_DELETE` 的方式打开时（tail 日志、扫描器都会），
   该文件删不掉，目录也随之留下；`ignore_errors=True` 把错误吞掉。
2. 事件与 HTTP 响应不看实际结果：只要请求带了 `purge=1` 就写
   `data=purged`、返回 `"purged": true`。CLI 也按本地 `--purge` 标志打印
   “data purged”，不看服务端字段。
3. `us rm` 只能按实例记录寻址；记录删掉后，残留卷没有任何定向删除入口。

## 修法

- `supervisor.py`
  - 新增 `remove_tree(path)`：用 `onerror` 收集删不掉的条目，返回相对路径名；
    不再静默。
  - `DELETE /api/instances/{ref}?purge=1`：`purged` 改为**实际结果**
    （目录是否真的消失），新增 `blocked`；事件在失败时写
    `data=purge-failed name=<卷> blocked=<n>`。
  - `prune --yes`：同样收集失败项，响应新增 `failed: [{kind,name,blocked}]`。
  - 新增 `Supervisor.remove_volume(name, yes=False)` 与
    `DELETE /api/volumes/{name}?yes=1`：只删 `volumes/` 下、没有实例记录、
    没有被活着的 daemon 持锁的单卷；默认 dry run；属于实例的卷返回 409。
- `us.py`
  - `us rm`：以响应里的 `purged` 为准；purge 未完成时打印残留卷、被占用项和
    下一步命令，并 **exit 1**；未 purge 的提示改为
    `us volume rm <卷> --yes`（原提示 `us rm <ref> --purge` 在记录删除后必 404）。
  - 新增 `us volume rm <name> [--yes]`：默认只报告大小，`--yes` 才删；
    删不掉时列出 blocked 并 exit 1。
  - `us prune`：打印 `failed` 项并 exit 1，不再把“列过的”都算作“删掉的”。
- `selftest.py`：新增“已挂载卷拒删（409）”、`us volume rm` dry run、Windows
  下被占用文件必须出现在 `blocked`、释放后能删除（含 CLI 输出）四项检查。
- 版本号 `0.2.0` → `0.2.1`：行为变了，`us doctor`/`us health` 能区分新旧 daemon。

## 验证

- `python tools/supervisor/selftest.py --release release.test.windows.x86_64 --probe`
  → PASS，0 failure，9.0 s（2026-12-09）。
- 手工端到端（私有 daemon，端口 7999，临时 data root）：
  1. 在卷里放 `run.log`/`keep.txt`，另一个进程只读打开 `run.log`；
  2. `us rm <name> --purge` → exit 1，输出
     `data NOT purged: ... is still in use (run.log)`，目录里只剩 `run.log`；
  3. `us volume rm <卷>` → dry run，打印大小；
  4. `us volume rm <卷> --yes` → `removed volume: ...`，目录消失。
- 对照：无占用时 `us rm --purge` 仍正常删除并把 `purged` 报为 true。

## 遗留

- 正式 daemon 上曾观察到“连未被占用的兄弟文件也没删”（隔离 daemon 上会删掉
  兄弟文件、只留被占用项），该差异未定位；现在无论哪种情况都会如实报告
  `blocked` / `purged=false`，不会再假成功。
- 现有 daemon 是旧进程，需重启后才带上述修复（重启不影响已 detached 的 core）。
