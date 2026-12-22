#!/bin/sh
# SPDX-License-Identifier: LGPL-2.1-or-later
#
# 端到端验：hinit 的 run-as 后端在 musl 上，经由 nscd 协议从外部服务端拿到
# /etc/passwd 里没有的用户。
#
# 为什么单独一个脚本：tests/test_svcid.c 自己写着「真的去问 NSS / nscd 那条
# 路要一个能应答的外部后端，单元测试里不搭」，所以它只断言后端名。这一条补
# 的就是那个缺口。
#
# 服务端二选一：
#   SD_NSSD    完整的 sd-nssd（多一个 --root，数据来自它自己的假根）
#   不给       用 tests/fake-nscd.py（只需要 python3）
#
# 运行方式按环境挑，优先级从高到低：
#   CHROOT_ROOT  一个装了 gcc 与 musl-dev 的 Alpine 根，在其中编译并运行
#   root + /run  直接把自己的 socket 放到 musl 写死的 /var/run/nscd/socket
#   MUSL_CC      编静态二进制，在 unshare -Urm 里把 /run 换成 tmpfs
#
# 条件不具备时退出 77，meson 记为 SKIP。

set -u

SD_NSSD=${SD_NSSD:-}
MUSL_CC=${MUSL_CC:-musl-gcc}
CHROOT_ROOT=${CHROOT_ROOT:-}

skip() { echo "SKIP: $*"; exit 77; }
fail() { echo "FAIL: $*"; exit 1; }

top=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d) || fail "mktemp 失败"
DPID=
W=
cleanup() {
        [ -n "$DPID" ] && { kill "$DPID" 2>/dev/null; wait "$DPID" 2>/dev/null; }
        [ -n "${W}" ] && rm -rf "$W"
        rm -rf "$T"
}
trap cleanup EXIT INT TERM

# ---- 选运行方式 -------------------------------------------------------------
# 关键：先确认手上有能产出 musl 二进制的编译器，再谈在哪跑。原来的写法先看
# root 与 /run，结果在任何 root 容器里都会选中 direct，然后拿 musl-gcc 去编，
# 在 alpine 上就是「musl-gcc: not found」——而这本来该是 skip。
if [ -n "$CHROOT_ROOT" ] && [ -x "$CHROOT_ROOT/usr/bin/gcc" ]; then
        MODE=chroot
        R=$CHROOT_ROOT
        SOCK=$T/nc.sock
else
        if ! command -v "$MUSL_CC" >/dev/null 2>&1; then
                # musl 系统上的 cc 本身就产出 musl 二进制，不必非叫 musl-gcc。
                if ls /lib/ld-musl-*.so.1 >/dev/null 2>&1 && command -v cc >/dev/null 2>&1; then
                        MUSL_CC=cc
                else
                        skip "没有 musl 编译器：musl-gcc、musl 系统上的 cc、CHROOT_ROOT 都没有"
                fi
        fi

        # 名字对不算数，得看它真产出什么。
        machine=$("$MUSL_CC" -dumpmachine 2>/dev/null || echo unknown)
        case $machine in
        *musl*) ;;
        *) skip "$MUSL_CC 产出的是 $machine，不是 musl" ;;
        esac

        if [ "$(id -u)" = 0 ] && mkdir -p /var/run/nscd 2>/dev/null; then
                MODE=direct
                SOCK=/var/run/nscd/socket
        else
                MODE=ns
                SOCK=$T/nc.sock
        fi
fi

# ---- 选服务端 ---------------------------------------------------------------
if [ -n "$SD_NSSD" ]; then
        [ -x "$SD_NSSD" ] || skip "SD_NSSD 不可执行：$SD_NSSD"
        SERV=real
elif [ -f "$top/tests/fake-nscd.py" ] && command -v python3 >/dev/null 2>&1; then
        SERV=fake
else
        skip "既没有 SD_NSSD，也没有 python3 跑 tests/fake-nscd.py"
fi

# ---- 假身份库：只有 fakeuser / fakegroup，故意没有 root ---------------------
mkdir -p "$T/root/etc"
printf 'fakeuser:x:7101:7101::/home/fakeuser:/bin/fakesh\n' > "$T/root/etc/passwd"
printf 'fakegroup:x:7101:alice\n' > "$T/root/etc/group"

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

        gid = 0;
        r = lookup_group("fakegroup", &gid);
        printf("fakegroup %d %u\n", r, (unsigned)gid);

        return 0;
}
EOF

# ---- 起服务端 ---------------------------------------------------------------
if [ "$SERV" = real ]; then
        "$SD_NSSD" --root="$T/root" --socket="$T/sd-nss.sock" \
                   --nscd-socket="$SOCK" --foreground >"$T/daemon.log" 2>&1 &
else
        python3 "$top/tests/fake-nscd.py" --socket "$SOCK" \
                --passwd "$T/root/etc/passwd" --group "$T/root/etc/group" \
                >"$T/daemon.log" 2>&1 &
fi
DPID=$!

n=0
while [ ! -S "$SOCK" ]; do
        n=$((n + 1))
        [ "$n" -gt 50 ] && { cat "$T/daemon.log"; fail "服务端没起来（$T/daemon.log）"; }
        sleep 0.2
done

NSSDEFS='-DHINIT_USE_NSS=1 -DHINIT_USE_NSS_GROUPS=1 -D_GNU_SOURCE -O1'
SRCS='src/svc/svcid.c src/core/prim.c src/core/parse.c src/core/capiab.c'

# ---- 编译并运行 -------------------------------------------------------------
case $MODE in
chroot)
        W=$R/tmp/nscd-e2e.$$
        mkdir -p "$W" || fail "建不了 $W"
        cp -r "$top/src" "$W/src" || fail "拷源码失败"
        cp "$T/drv.c" "$W/drv.c" || fail "拷驱动失败"
        inner=/tmp/nscd-e2e.$$
        out=$(unshare -Urm sh -c "
                mount --bind /dev $R/dev 2>/dev/null
                mount -t proc none $R/proc 2>/dev/null
                mkdir -p $R/var/run/nscd; : > $R/var/run/nscd/socket
                mount --bind $SOCK $R/var/run/nscd/socket || exit 5
                chroot $R /usr/bin/gcc $NSSDEFS -I$inner/src \
                        -o $inner/t $inner/drv.c \
                        $(for s in $SRCS; do printf '%s ' "$inner/$s"; done) || exit 6
                chroot $R $inner/t
        " 2>&1)
        rc=$?
        [ "$rc" -eq 5 ] && fail "socket 挂不进 chroot"
        [ "$rc" -eq 6 ] && { echo "$out"; fail "编译失败"; }
        [ "$rc" -ne 0 ] && { echo "$out"; fail "运行失败（rc=$rc）"; }
        ;;
direct)
        ( cd "$top" && $MUSL_CC $NSSDEFS -Isrc -o "$T/t" "$T/drv.c" $SRCS ) \
                || fail "编译失败"
        out=$("$T/t" 2>&1)
        ;;
ns)
        ( cd "$top" && $MUSL_CC -static $NSSDEFS -Isrc -o "$T/t" "$T/drv.c" $SRCS ) \
                || fail "编译失败"
        out=$(unshare -Urm sh -c "
                mount -t tmpfs none /run || exit 5
                mkdir -p /run/nscd || exit 5
                mount --bind $SOCK /run/nscd/socket || exit 5
                $T/t
        " 2>&1)
        [ $? -ne 0 ] && { echo "$out"; fail "client 侧失败"; }
        ;;
esac

echo "$out"

# ---- 正向断言 ---------------------------------------------------------------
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
rm -f "$SOCK"

case $MODE in
chroot)
        neg=$(unshare -Urm sh -c "
                mount --bind /dev $R/dev 2>/dev/null
                mount -t proc none $R/proc 2>/dev/null
                mkdir -p $R/var/run/nscd; : > $R/var/run/nscd/socket
                chroot $R /tmp/nscd-e2e.$$/t
        " 2>&1)
        ;;
direct)
        neg=$("$T/t" 2>&1)
        ;;
ns)
        neg=$(unshare -Urm sh -c "
                mount -t tmpfs none /run || exit 5
                mkdir -p /run/nscd || exit 5
                $T/t
        " 2>&1)
        ;;
esac

printf '%s\n' "$neg" | grep -qx 'fakeuser -2 .*' \
        || printf '%s\n' "$neg" | grep -qx 'fakeuser -2' \
        || { echo "$neg"; fail "服务端不在时 fakeuser 仍然查得到，判据不成立"; }

echo "PASS: 有服务端拿到 7101，没有服务端回落 -2"
