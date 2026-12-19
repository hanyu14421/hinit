#!/usr/bin/env python3
"""对状态机转移表做定点变异，要求 test_state 每次都变红。

一个变异没被抓到 = 有条边被走到了但答案没被检查。
一个变异编译不过 = 这张变异清单已经和源码对不上了。
两种情况都算失败。

用法: python3 tools/mutate-state.py [build-dir]
"""

import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "src" / "core" / "state.c"
BUILD = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "build"

# 每条变异 = 一处精确替换。选的是"少了这条检查就没人发现"的边：
# 去掉一条合法边、加一条非法边、把一条边的目标态改错。
MUTATIONS = [
    (
        "去掉 W_STOPPED: STOPPING -> DOWN",
        "    X(W_STOPPED,       S_STOPPING, S_DOWN)",
        "",
    ),
    (
        "去掉 W_READY: DOWN -> UP",
        "    X(W_READY,         S_DOWN,     S_UP)",
        "",
    ),
    (
        "W_READY 从 STARTING 到 UP 改成到 DOWN",
        "    X(W_READY,         S_STARTING, S_UP)",
        "    X(W_READY,         S_STARTING, S_DOWN)",
    ),
    (
        "凭空加一条非法边 W_STOPPED: DOWN -> UP",
        "    X(W_STOPPED,       S_UP,       S_DOWN)",
        "    X(W_STOPPED,       S_UP,       S_DOWN)        \\\n"
        "    X(W_STOPPED,       S_DOWN,     S_UP)",
    ),
    (
        "W_DEPS_LOST 从 UP 到 STOPPING 改成到 DOWN",
        "    X(W_DEPS_LOST,     S_UP,       S_STOPPING)",
        "    X(W_DEPS_LOST,     S_UP,       S_DOWN)",
    ),
]


def run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True)


def main():
    orig = SRC.read_text()
    build = run(["ninja", "-C", str(BUILD), "test_state"])
    if build.returncode != 0:
        print("基线构建失败，变异无从判断：")
        print(build.stdout[-2000:])
        print(build.stderr[-2000:])
        return 2

    base = run([str(BUILD / "test_state")])
    if base.returncode != 0:
        print("基线测试本来就是红的，先修它")
        return 2

    survivors = 0
    stale = 0
    try:
        for name, old, new in MUTATIONS:
            if orig.count(old) != 1:
                print(f"STALE   {name}: 源码里找不到唯一的锚点")
                stale += 1
                continue

            SRC.write_text(orig.replace(old, new, 1))
            b = run(["ninja", "-C", str(BUILD), "test_state"])
            if b.returncode != 0:
                print(f"STALE   {name}: 变异后编译不过（清单已过期）")
                stale += 1
                continue

            t = run([str(BUILD / "test_state")])
            if t.returncode == 0:
                print(f"SURVIVED {name}: 测试还是绿的，这条边没人检查")
                survivors += 1
            else:
                print(f"caught   {name}")
    finally:
        SRC.write_text(orig)
        run(["ninja", "-C", str(BUILD), "test_state"])

    print(f"\n{len(MUTATIONS)} 条变异，{survivors} 条漏网，{stale} 条过期")
    return 1 if (survivors or stale) else 0


if __name__ == "__main__":
    sys.exit(main())
