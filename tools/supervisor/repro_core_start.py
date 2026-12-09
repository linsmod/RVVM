#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
复现 RVVM supervisor 的 core 启动失败问题（core exited before sshd was ready）。

背景
----
现象：`us start <name>` 第一次常常成功，stop 之后再 start 反复失败，
报 "core exited before sshd was ready"。手动用相同参数 Popen 同一个
rvvm_ash_x86_64.exe 却能在 6~9 秒后正常 ready。

本脚本把之前的临时诊断（diag_core.py / diag2~4.py）整合成一个可重复
运行的实验，产出结构化证据，用来区分三种可能：

  1. core 自身起不来           -> 手动对照组也失败
  2. supervisor 判定过早       -> 手动组成功、supervisor 组在 1s 判 dead
  3. 时序/状态残留（stop 后）  -> 第 1 轮成功、后续轮失败

用法
----
  python tools/supervisor/repro_core_start.py                       # 全套：3 轮 supervisor + 1 组手动对照
  python tools/supervisor/repro_core_start.py --cycles 1 --no-manual
  python tools/supervisor/repro_core_start.py --mode manual         # 只跑手动对照
  python tools/supervisor/repro_core_start.py --restart-daemon      # 先重启 daemon 再跑（复现"首次成功"）
  python tools/supervisor/repro_core_start.py --out report.txt      # 指定报告路径

说明
----
* 所有实例名带时间戳后缀，不碰你已有的实例；结束默认删除本次创建的实例。
* 只读 daemon 日志，不修改 supervisor.py（诊断补丁已全部还原）。
* 手动对照组的参数是照抄 supervisor 的 start 路径：DETACHED_PROCESS |
  CREATE_NEW_PROCESS_GROUP + stdin=DEVNULL + --run-dir/--data-dir + 同名环境变量。
"""

import argparse
import ctypes
import json
import os
import pathlib
import shutil
import socket
import subprocess
import sys
import time
import urllib.error
import urllib.request

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parent.parent
DEFAULT_RELEASE = REPO / "release.test.windows.x86_64"
DEFAULT_BIND = "127.0.0.1:7911"
DETACHED_PROCESS = 0x00000008
CREATE_NEW_PROCESS_GROUP = 0x00000200
STILL_ACTIVE = 259


def now():
    return time.strftime("%H:%M:%S")


def ts():
    return time.strftime("%m%d-%H%M%S")


def log(msg):
    print("[%s] %s" % (now(), msg), flush=True)


def pid_alive(pid):
    if not pid or pid <= 0:
        return False
    if os.name == "nt":
        k32 = ctypes.windll.kernel32
        h = k32.OpenProcess(0x1000, False, pid)
        if not h:
            return False
        try:
            code = ctypes.c_ulong()
            if not k32.GetExitCodeProcess(h, ctypes.byref(code)):
                return False
            return code.value == STILL_ACTIVE
        finally:
            k32.CloseHandle(h)
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


def tcp_open(port, timeout=0.3):
    s = socket.socket()
    s.settimeout(timeout)
    try:
        s.connect(("127.0.0.1", int(port)))
        return True
    except (OSError, ValueError):
        return False
    finally:
        s.close()


class Repro:
    def __init__(self, args):
        self.args = args
        self.release = pathlib.Path(args.release)
        self.base_url = "http://%s" % args.bind
        token_file = pathlib.Path(args.token_file) if args.token_file else \
            self.release / "runtime" / "supervisor" / "token"
        self.token = token_file.read_text(encoding="utf-8").strip() if token_file.exists() else ""
        self.daemon_log = pathlib.Path(args.daemon_log) if args.daemon_log else \
            REPO / ("_repro_daemon-%s.log" % ts())
        self.created = []          # 本次创建的实例 uuid/name，结束时清理
        self.failed_kept = []      # --until-fail 抓到的失败现场，保留不删
        self.lines = []            # 报告正文

    # ---------- 输出 ----------
    def say(self, msg=""):
        self.lines.append(msg)
        print(msg, flush=True)

    # ---------- daemon API ----------
    def api(self, method, path, body=None):
        url = self.base_url + path
        data = json.dumps(body).encode("utf-8") if body is not None else None
        req = urllib.request.Request(url, data=data, method=method)
        req.add_header("Authorization", "Bearer " + self.token)
        if data:
            req.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(req, timeout=20) as r:
                return r.status, json.loads(r.read().decode("utf-8", "replace"))
        except urllib.error.HTTPError as e:
            return e.code, e.read().decode("utf-8", "replace")
        except Exception as e:
            return 0, {"error": str(e)}

    def health(self):
        code, data = self.api("GET", "/api/health")
        return code == 200, data

    def ensure_daemon(self):
        ok, _ = self.health()
        if ok and not self.args.restart_daemon:
            log("复用已有 daemon: %s" % self.base_url)
            if not self.args.daemon_log:
                # 复用时日志仍写在启动那个 daemon 时用的文件里，自动找最新的
                candidates = sorted(REPO.glob("_repro_daemon-*.log"),
                                    key=lambda p: p.stat().st_mtime, reverse=True)
                if candidates:
                    self.daemon_log = candidates[0]
                    log("复用 daemon 日志: %s" % self.daemon_log)
            return True
        if ok:
            pid = self.daemon_pid()
            if pid:
                subprocess.run(["taskkill", "/F", "/PID", str(pid)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                time.sleep(1)
        log("启动 daemon，日志 -> %s" % self.daemon_log)
        py = sys.executable
        sup = HERE / "supervisor.py"
        self.daemon_log.parent.mkdir(parents=True, exist_ok=True)
        f = open(str(self.daemon_log), "wb")
        try:
            subprocess.Popen([py, str(sup), "--bind", self.args.bind],
                             cwd=str(REPO), stdout=f, stderr=f,
                             stdin=subprocess.DEVNULL,
                             creationflags=DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP)
        finally:
            f.close()
        for _ in range(20):
            time.sleep(0.5)
            if self.health()[0]:
                log("daemon 就绪")
                return True
        log("daemon 启动失败")
        return False

    def daemon_pid(self):
        port = int(self.args.bind.rsplit(":", 1)[1])
        try:
            out = subprocess.check_output(
                ["netstat", "-ano"], stderr=subprocess.DEVNULL
            ).decode("utf-8", "replace")
            for line in out.splitlines():
                if (":%d " % port) in line and "LISTENING" in line:
                    return int(line.split()[-1])
        except Exception:
            pass
        return None

    # ---------- 证据采集 ----------
    def log_offset(self):
        try:
            return self.daemon_log.stat().st_size if self.daemon_log.exists() else 0
        except OSError:
            return 0

    def log_delta(self, offset):
        try:
            with open(str(self.daemon_log), "rb") as f:
                f.seek(offset)
                raw = f.read()
        except OSError:
            return []
        text = raw.decode("utf-8", "replace")
        keys = ("start", "failed", "running", "dead", "ready", "exited", "ssh answers")
        return [ln.strip() for ln in text.splitlines()
                if ln.strip() and any(k in ln.lower() for k in keys)]

    def core_snapshot(self):
        d = self.release / "runtime" / "cores"
        snap = {}
        if not d.is_dir():
            return snap
        for p in d.glob("*.core"):
            fields = {}
            try:
                for line in p.read_text(encoding="utf-8", errors="replace").splitlines():
                    if "=" in line:
                        k, v = line.split("=", 1)
                        fields[k.strip()] = v.strip()
            except OSError:
                pass
            try:
                pid = int(fields.get("pid", "0"))
            except ValueError:
                pid = 0
            snap[int(p.stem)] = {"pid": pid, "alive": pid_alive(pid)}
        return snap

    def instance_log(self, uuid, n=12):
        code, data = self.api("GET", "/api/instances/%s/log?tail=%d" % (uuid, n))
        if code == 200 and isinstance(data, dict):
            rows = data.get("log") or []
            return [str(r) for r in rows][-n:]
        return ["(HTTP %s: %s)" % (code, str(data)[:160])]

    def inspect(self, uuid):
        code, data = self.api("GET", "/api/instances/%s/inspect" % uuid)
        return data if code == 200 else {"error": str(data)[:200]}

    # ---------- supervisor 复现 ----------
    def core_file_log(self, port):
        """core 的 RVVM_LOG_FILE 落盘位置；API 的 log 有时为空，这里兜底。"""
        p = self.release / "runtime" / "supervisor" / ("%s.log" % port)
        if not p.exists():
            return []
        try:
            raw = p.read_text(encoding="utf-8", errors="replace")
        except OSError:
            return []
        return [ln for ln in raw.splitlines() if ln.strip()][-12:]

    def supervisor_cycle(self, i):
        name = "%s-%s-%d" % (self.args.name_prefix, ts(), i)
        data_name = "%s-%s-%d" % (self.args.data_prefix, ts(), i) \
            if self.args.data_prefix else None
        label = "%s (data=%s)" % (name, data_name or "-")
        log("--- supervisor 轮次 %d: %s ---" % (i, label))
        off = self.log_offset()
        t0 = time.time()
        body = {"name": name}
        if data_name:
            body["data"] = data_name
        code, data = self.api("POST", "/api/instances", body)
        elapsed = time.time() - t0
        uuid = data.get("uuid") if isinstance(data, dict) else None
        if uuid:
            self.created.append(uuid)
        actual = data.get("actual") if isinstance(data, dict) else "?"
        port = data.get("port") if isinstance(data, dict) else "?"
        pid = data.get("pid") if isinstance(data, dict) else None

        # 等状态稳定（start 是同步的，这里只是补采最终状态）
        time.sleep(1)
        ins = self.inspect(uuid) if uuid else {}
        delta = self.log_delta(off)
        snap = self.core_snapshot()
        inst_log = self.instance_log(uuid) if uuid else []

        verdict = "RUNNING" if actual == "running" else "FAILED"
        self.say("")
        self.say("=== supervisor 轮次 %d: %s ===" % (i, label))
        self.say("  结果       : %s  (API HTTP %s, 耗时 %.1fs)" % (verdict, code, elapsed))
        self.say("  uuid/port  : %s / %s   pid=%s" % (uuid, port, pid))
        self.say("  actual/desired: %s / %s   tcp=%s" %
                 (ins.get("actual"), ins.get("desired"), ins.get("tcp")))
        self.say("  data dir   : %s" % (ins.get("data") or "-"))
        self.say("  core 注册表: %s" % (snap if snap else "(空)"))
        self.say("  daemon 日志:")
        for ln in delta[-8:]:
            self.say("    " + ln)
        self.say("  实例日志:")
        for ln in inst_log[-6:]:
            self.say("    " + ln)
        if not inst_log:
            file_log = self.core_file_log(port)
            self.say("  core 日志文件 (%s.log):" % port)
            for ln in file_log[-8:]:
                self.say("    " + ln)
            if not file_log:
                self.say("    (空)")

        # 清理：失败现场按 --until-fail 保留，否则停止本轮从头开始
        keep = self.args.until_fail and verdict != "RUNNING"
        if uuid and keep:
            if uuid in self.created:
                self.created.remove(uuid)
            self.failed_kept.append((name, uuid, port))
            log("  失败现场保留: %s (uuid=%s, port=%s)" % (name, uuid, port))
        elif uuid:
            c, _ = self.api("DELETE", "/api/instances/%s" % uuid)
            log("  停止 %s -> HTTP %s" % (name[:12], c))
            time.sleep(1.5)
        return verdict

    # ---------- 手动对照组 ----------
    def manual_trial(self):
        log("--- 手动 Popen 对照组（完全复刻 supervisor 的启动方式）---")
        rel = self.release
        ash = rel / "rvvm_ash_x86_64.exe"
        if not ash.exists():
            self.say("手动对照跳过：找不到 %s" % ash)
            return "SKIP"
        port = 18200 + int(time.time()) % 300
        root = rel / "runtime" / "roots" / ("repro-%d" % port)
        rundir = rel / "runtime" / "run" / ("repro-%d" % port)
        shutil.rmtree(str(root), ignore_errors=True)
        shutil.rmtree(str(rundir), ignore_errors=True)
        root.mkdir(parents=True, exist_ok=True)
        rundir.mkdir(parents=True, exist_ok=True)

        # auth.pub：从任一已有实例的 run 目录借一个（supervisor 也会写）
        auth = None
        for p in (rel / "runtime" / "run").glob("*/auth.pub"):
            auth = p
            break
        if auth:
            shutil.copy(str(auth), str(rundir / "auth.pub"))

        logp = rel / "runtime" / "supervisor" / ("repro-%d.log" % port)
        env = dict(os.environ)
        env["RVVM_LOG_FILE"] = str(logp)
        env["RVVM_HOSTNAME"] = "repro-manual"
        argv = [str(ash), "--serve", "--port", str(port), "--rootfs", str(root),
                "--run-dir", str(rundir)]
        if self.args.manual_data:
            argv += ["--data-dir", self.args.manual_data]
        f = open(str(logp), "wb")
        try:
            p = subprocess.Popen(argv, cwd=str(rel), env=env, stdout=f, stderr=f,
                                 stdin=subprocess.DEVNULL,
                                 creationflags=DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP)
        finally:
            f.close()

        t0 = time.time()
        ready_at = None
        timeline = []
        for i in range(int(self.args.manual_seconds * 4)):
            time.sleep(0.25)
            elapsed = time.time() - t0
            alive = pid_alive(p.pid)
            opened = tcp_open(port)
            markers = [x.name for x in rundir.glob("*ready*")]
            if i % 4 == 0 or opened:
                timeline.append("t=%.2fs alive=%s tcp=%s ready_marker=%s"
                                % (elapsed, alive, opened, markers))
            if opened and ready_at is None:
                ready_at = elapsed
                break
            if not alive:
                break
        if p.poll() is None:
            p.kill()
            p.wait()
        # 对照组写的 .core 注册表会污染 core_snapshot，抓完就删
        core_reg = rel / "runtime" / "cores" / ("%d.core" % port)
        if core_reg.exists():
            try:
                core_reg.unlink()
            except OSError:
                pass
        corelog = logp.read_text(encoding="utf-8", errors="replace")[:400] \
            if logp.exists() else "(空)"

        self.say("")
        self.say("=== 手动 Popen 对照组 ===")
        self.say("  参数     : %s" % " ".join(argv[1:]))
        self.say("  pid      : %s   端口: %d" % (p.pid, port))
        for ln in timeline:
            self.say("  " + ln)
        self.say("  ready 耗时: %s" % ("%.2fs" % ready_at if ready_at else "未就绪"))
        self.say("  core 日志: %s" % corelog.replace("\n", " | ")[:300])
        return "READY" if ready_at else "NO-READY"

    # ---------- 清理 ----------
    def cleanup(self):
        if self.args.keep:
            log("保留本次实例: %s" % ", ".join(self.created))
            return
        for uuid in self.created:
            self.api("DELETE", "/api/instances/%s" % uuid)
        if self.created:
            log("已清理 %d 个本次实例" % len(self.created))

    # ---------- 主流程 ----------
    def run(self):
        self.say("RVVM supervisor core 启动问题复现报告")
        self.say("时间: %s   release: %s   daemon: %s" %
                 (time.strftime("%Y-%m-%d %H:%M:%S"), self.release, self.base_url))
        self.say("token: %s" % ("已读取" if self.token else "未找到"))
        self.say("")

        if not self.ensure_daemon():
            self.say("daemon 不可用，终止")
            return 2

        results = []
        if self.args.mode in ("all", "supervisor"):
            for i in range(1, self.args.cycles + 1):
                try:
                    verdict = self.supervisor_cycle(i)
                except Exception as e:
                    log("轮次 %d 异常: %s" % (i, e))
                    self.say("轮次 %d 异常: %s" % (i, e))
                    verdict = "ERROR"
                results.append(verdict)
                if self.args.until_fail and verdict != "RUNNING":
                    self.say("  --until-fail: 第 %d 轮抓到失败，停止复现。" % i)
                    break

        manual = "SKIP"
        if self.args.mode in ("all", "manual") and not self.args.no_manual:
            try:
                manual = self.manual_trial()
            except Exception as e:
                log("手动对照异常: %s" % e)
                self.say("手动对照异常: %s" % e)

        self.say("")
        self.say("=== 判定 ===")
        self.say("  supervisor: %s" % " -> ".join(results) if results else "(未运行)")
        self.say("  手动对照  : %s" % manual)
        if self.failed_kept:
            self.say("  保留的失败现场:")
            for name, uuid, port in self.failed_kept:
                self.say("    %s uuid=%s port=%s" % (name, uuid, port))
            self.say("    ssh: -p <port> root@127.0.0.1 (key: runtime/supervisor/id_ed25519)")
        if results and manual == "READY":
            first_ok = results[0] == "RUNNING"
            later_bad = any(r != "RUNNING" for r in results[1:])
            if later_bad and first_ok:
                self.say("  => core 自身可启动；失败集中在 stop 后的后续 start，"
                         "指向状态残留或 supervisor 的 ready 判定。")
            elif all(r != "RUNNING" for r in results):
                self.say("  => core 自身可启动，但 supervisor 每次都失败，"
                         "指向 supervisor 启动/判定逻辑。")
            else:
                self.say("  => 本次未稳定复现，建议增加 --cycles 重试。")
        elif manual == "NO-READY":
            self.say("  => 手动也起不来，问题在 core / bundle，不在 supervisor。")

        self.cleanup()

        out = pathlib.Path(self.args.out)
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text("\n".join(self.lines) + "\n", encoding="utf-8")
        log("报告已写入 %s" % out)
        return 0


def main():
    ap = argparse.ArgumentParser(description="复现 RVVM supervisor core 启动失败")
    ap.add_argument("--repo", default=str(REPO), help="RVVM 仓库根目录")
    ap.add_argument("--release", default=str(DEFAULT_RELEASE), help="release 树路径")
    ap.add_argument("--bind", default=DEFAULT_BIND, help="daemon 地址 host:port")
    ap.add_argument("--token-file", default=None, help="supervisor token 路径")
    ap.add_argument("--daemon-log", default=None, help="daemon 日志路径（默认临时文件）")
    ap.add_argument("--mode", choices=("all", "supervisor", "manual"), default="all")
    ap.add_argument("--cycles", type=int, default=3, help="start/stop 轮次数")
    ap.add_argument("--name-prefix", default="repro")
    ap.add_argument("--data-prefix", default="repro-data")
    ap.add_argument("--manual-data", default=None, help="手动对照组的 --data-dir（可选）")
    ap.add_argument("--manual-seconds", type=int, default=16, help="手动对照观察秒数")
    ap.add_argument("--no-manual", action="store_true", help="跳过手动对照")
    ap.add_argument("--restart-daemon", action="store_true", help="先重启 daemon")
    ap.add_argument("--keep", action="store_true", help="保留本次创建的实例")
    ap.add_argument("--until-fail", action="store_true",
                    help="循环到首次失败即停，并保留失败现场供 ssh 检查")
    ap.add_argument("--out", default=str(REPO / ("_repro_report-%s.txt" % ts())),
                    help="报告输出路径")
    args = ap.parse_args()
    sys.exit(Repro(args).run())


if __name__ == "__main__":
    main()
