# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
"""app.watchdog_heartbeat —— GUI 事件循环期间不得产生误报挂死转储。

背景（2026-11-13 实测）：`bin/Release/crash/` 里 82 个 `dva-hang-*.dmp` 全部
落在会话启动后恰好 5 秒（= stale_ms），主线程栈都在 `QDialog::exec` 等用户点
登录。根因是宿主只在启动/退出的阶段边界打心跳，`app.exec()` 期间一次都不打。

本判据启动**真实的 dva.exe**（DVA_TEST_AUTOLOGIN=1，窗口停留 --hold-ms），
把转储隔离到临时目录，然后判：

  1. 崩溃钩子与 watchdog 真的装上并跑过，且 hold_ms 确实超过宿主打印的
     stale_ms —— 否则「没有 dump」只是没观测到 / 没等到超时；
  2. 进程干净退出；
  3. 目录里没有任何 `dva-hang-*.dmp`。

修复前 --hold-ms 9000 > stale_ms 5000 必然红，修复后必绿。只检查「文件数没变」
不行：watchdog 旧命名按 pid，pid 复用会覆盖同名文件，差集会假绿；所以这里用
独立目录 + 正向证据（心跳文件出现过）。
"""

import argparse
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def hang_dumps(crash_dir):
    return sorted(p.name for p in crash_dir.glob("dva-hang-*.dmp"))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--dva", required=True)
    parser.add_argument("--plugins", required=True)
    parser.add_argument("--hold-ms", type=int, default=9000)
    parser.add_argument("--timeout", type=float, default=45.0)
    args = parser.parse_args()

    exe = Path(args.dva).resolve()
    cwd = exe.parent
    with tempfile.TemporaryDirectory(prefix="dva-heartbeat-") as tmp:
        crash_dir = Path(tmp) / "crash"
        log_path = Path(tmp) / "dva.stdout.txt"
        env = os.environ.copy()
        env["DVA_TEST_AUTOLOGIN"] = "1"
        env["DVA_TEST_HOLD_MS"] = str(args.hold_ms)
        env["DVA_CRASH_DIR"] = str(crash_dir)

        with open(str(log_path), "w", encoding="utf-8", errors="replace") as log:
            proc = subprocess.Popen(
                [str(exe), args.plugins],
                cwd=str(cwd), env=env, stdout=log, stderr=subprocess.STDOUT,
            )
            heartbeat = crash_dir / "watchdog.heartbeat"
            heartbeat_seen = False
            deadline = time.monotonic() + args.timeout
            while proc.poll() is None and time.monotonic() < deadline:
                if heartbeat.exists():
                    heartbeat_seen = True
                time.sleep(0.1)
            timed_out = proc.poll() is None
            if timed_out:
                proc.kill()
            proc.wait(timeout=10)

        output = log_path.read_text(encoding="utf-8", errors="replace")

        def fail(reason):
            print("FAIL: " + reason)
            print("crash dir: " + str(crash_dir))
            print(output[-3000:])
            return 1

        if timed_out:
            return fail("dva.exe did not exit within %.0f s" % args.timeout)
        if proc.returncode != 0:
            return fail("dva.exe rc=%d" % proc.returncode)
        if not crash_dir.is_dir() or not (crash_dir / "crash-tail.jsonl").exists():
            return fail("crash handler was not installed; nothing was observed")
        if not heartbeat_seen:
            return fail("watchdog never started; absence of dumps proves nothing")
        started = re.search(
            r"watchdog: monitor started \(stale_ms=(\d+), cooldown_ms=(\d+)\)", output
        )
        if started is None:
            return fail("monitor startup line missing; cannot verify the threshold was crossed")
        stale_ms = int(started.group(1))
        if args.hold_ms <= stale_ms:
            return fail(
                "hold_ms=%d never exceeds stale_ms=%d; no dump would prove nothing"
                % (args.hold_ms, stale_ms)
            )

        dumps = hang_dumps(crash_dir)
        if dumps:
            return fail(
                "%d false-positive hang dump(s) while the GUI event loop was alive: %s"
                % (len(dumps), ", ".join(dumps))
            )
        print(
            "PASS: GUI stayed alive %d ms with a live watchdog; no dva-hang-*.dmp"
            % args.hold_ms
        )
        return 0


if __name__ == "__main__":
    sys.exit(main())
