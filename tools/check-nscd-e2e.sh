#!/bin/sh
# SPDX-License-Identifier: LGPL-2.1-or-later
#
# 端到端验：hinit 的 run-as 后端在 musl 上，经由 nscd 协议从外部服务端拿到
# /etc/passwd 里没有的用户。
#
# 为什么单独一个脚本：tests/test_svcid.c 自己写着「真的去问 NSS / nscd 那条
# 路要一个能应答的外部后端，单元测试里不搭」，所以它只断言后端名。这一条补
# 的就是那个缺口，需要 sd-nssd 和 musl 编译器，属可选验证。
#
# 用法：
#   SD_NSSD=/path/to/sd-nssd sh tools/check-nscd-e2e.sh
#
# 编译器二选一：
#   MUSL_CC      能产出 musl 二进制的编译器，默认 musl-gcc
#   CHROOT_ROOT  一个装了 gcc 与 musl-dev 的 Alpine 根；给了就在其中编译并运行，
#                不碰宿主机的 /etc/passwd 和 /run
#
# 条件不具备时退出 77，meson 记为 SKIP，与树里其它条件式检查一致。

set -u

SD_NSSD=${SD_NSSD:-}
MUSL_CC=${MUSL_CC:-musl-gcc}
CHROOT_ROOT=${CHROOT_ROOT:-}

skip() { echo "SKIP: $*"; exit 77; }
fail() { echo "FAIL: $*"; exit 1; }

[ -n "$SD_NSSD" ] || skip "没有设 SD_NSSD"
[ -x "$SD_NSSD" ] || skip "SD_NSSD 不可执行：$SD_NSSD"

if [ -n "$CHROOT_ROOT" ]; then
        [ -x "$CHROOT_ROOT/usr/bin/gcc" ] || skip "$CHROOT_ROOT 里没有 gcc"
        [ -d "$CHROOT_ROOT/lib" ] || skip "$CHROOT_ROOT 不像一个根"
elif ! command -v "$MUSL_CC" >/dev/null 2>&1; then
        skip "既没有 CHROOT_ROOT 也没有 $MUSL_CC"
fi

top=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d) || fail "mktemp 失败"
DPID=
cleanup() {
        [ -n "$DPID" ] && { kill "$DPID" 2>/dev/null; wait "$DPID" 2>/dev/null; }
        [ -n "${W:-}" ] && rm -rf "$W"
        rm -rf "$T"
}
trap cleanup EXIT INT TERM

# ---- 假身份库：只有 fakeuser / fakegroup，故意没有 root ---------------------
mkdir -p "$T/root/etc"
printf 'fakeuser:x:7101:7101::/home/fakeuser:/bin/fakesh\n' > "$T/root/etc/passwd"
printf 'fakegroup:x:7101:\n' > "$T/root/etc/group"

# ---- 驱动程序：只用 hinit 自己的 lookup -------------------------------------
cat > "$T/drv.c" <<'EOF'
#include "svc/svcid.h"

#include <stdio.h>

int main(void)
{
        uid_t uid = 0;
        gid_t gid = 0;
        int r;

        r = lookup_user("fakeuser", &uid, &gid);
        printf("fakeuser %d %u %u\n", r, (unsigned)uid, (unsigned)gid);

        r = lookup_user("nosuchuser", &uid, &gid);
        printf("nosuchuser %d\n", r);

        r = lookup_group("fakegroup", &gid);
        printf("fakegroup %d %u\n", r, (unsigned)gid);

        return 0;
}
EOF

SRCS='src/svc/svcid.c src/core/prim.c src/core/parse.c src/core/capiab.c'
NSSDEFS='-DHINIT_USE_NSS=1 -DHINIT_USE_NSS_GROUPS=1 -D_GNU_SOURCE -O1'

# ---- 起服务端 ---------------------------------------------------------------
"$SD_NSSD" --root="$T/root" --socket="$T/sd-nss.sock" \
           --nscd-socket="$T/nc.sock" --foreground >"$T/daemon.log" 2>&1 &
DPID=$!

n=0
while [ ! -S "$T/nc.sock" ]; do
        n=$((n + 1))
        [ "$n" -gt 50 ] && { cat "$T/daemon.log"; fail "服务端没起来（$T/daemon.log）"; }
        sleep 0.2
done

# ---- 编译并运行 -------------------------------------------------------------
if [ -n "$CHROOT_ROOT" ]; then
        R=$CHROOT_ROOT
        W=$R/tmp/nscd-e2e.$$
        mkdir -p "$W" || fail "建不了 $W"
        cp -r "$top/src" "$W/src" || fail "拷源码失败"
        cp "$T/drv.c" "$W/drv.c" || fail "拷驱动失败"
        # 根内路径与宿主路径一一对应：$W 在 chroot 里就是 /tmp/nscd-e2e.$$
        inner=/tmp/nscd-e2e.$$
        out=$(unshare -Urm sh -c "
                mount --bind /dev $R/dev 2>/dev/null
                mount -t proc none $R/proc 2>/dev/null
                : > $R/var/run/nscd/socket
                mount --bind $T/nc.sock $R/var/run/nscd/socket || exit 5
                chroot $R /usr/bin/gcc $NSSDEFS -I$inner/src \
                        -o $inner/t $inner/drv.c \
                        $(for s in $SRCS; do printf '%s ' "$inner/$s"; done) || exit 6
                chroot $R $inner/t
        " 2>&1)
        rc=$?
        [ "$rc" -eq 5 ] && fail "socket 挂不进 chroot"
        [ "$rc" -eq 6 ] && { echo "$out"; fail "编译失败"; }
        [ "$rc" -ne 0 ] && { echo "$out"; fail "运行失败（rc=$rc）"; }
else
        ( cd "$top" && $MUSL_CC -static $NSSDEFS -Isrc -o "$T/t" "$T/drv.c" $SRCS ) \
                || fail "编译失败"
        # 静态二进制没有动态链接器，所以能在空命名空间里跑；/run 换成 tmpfs，
        # 再把 socket 挂到 musl 写死的那个路径上。
        out=$(unshare -Urm sh -c "
                mount -t tmpfs none /run || exit 5
                mkdir -p /run/nscd || exit 5
                mount --bind $T/nc.sock /run/nscd/socket || exit 5
                $T/t
        " 2>&1)
        [ $? -ne 0 ] && { echo "$out"; fail "client 侧失败（命名空间里 mount 或运行）"; }
fi

# ---- 断言 -------------------------------------------------------------------
echo "$out"

printf '%s\n' "$out" | grep -qx 'fakeuser 0 7101 7101' \
        || fail "lookup_user(fakeuser) 没有经由 nscd 拿到 7101"
printf '%s\n' "$out" | grep -qx 'fakegroup 0 7101' \
        || fail "lookup_group(fakegroup) 没有经由 nscd 拿到 7101"
printf '%s\n' "$out" | grep -qx 'nosuchuser -2' \
        || fail "不存在的用户没有返回 -2"

# ---- 反向：拿掉服务端必须查不到 ---------------------------------------------
kill "$DPID" 2>/dev/null
wait "$DPID" 2>/dev/null
DPID=
rm -f "$T/nc.sock"

if [ -n "$CHROOT_ROOT" ]; then
        R=$CHROOT_ROOT
        inner=/tmp/nscd-e2e.$$
        neg=$(unshare -Urm sh -c "
                mount --bind /dev $R/dev 2>/dev/null
                mount -t proc none $R/proc 2>/dev/null
                : > $R/var/run/nscd/socket
                chroot $R $inner/t
        " 2>&1)
else
        neg=$(unshare -Urm sh -c "
                mount -t tmpfs none /run || exit 5
                mkdir -p /run/nscd || exit 5
                $T/t
        " 2>&1)
fi

printf '%s\n' "$neg" | grep -qx 'fakeuser -2 .*' \
        || printf '%s\n' "$neg" | grep -q '^fakeuser -2' \
        || { echo "$neg"; fail "服务端不在时 fakeuser 仍然查得到，判据不成立"; }

echo "PASS: 有服务端拿到 7101，没有服务端回落 -2"
