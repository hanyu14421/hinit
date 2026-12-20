#include "core/capiab.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

/* 内核 UAPI 里 capset 的那两个结构，自己写而不是 include
 * <linux/capability.h>：Chimera Linux 的 musl 环境不装 linux UAPI 头，
 * 而这里只需要三个常量和一个结构 —— 都是内核 ABI 的固定值，写死比依赖
 * 一个可选的头文件可靠。名字故意不带 __user_ 前缀，免得和 glibc 的
 * <sys/capability.h> 撞上。 */
struct cap_hdr {
    uint32_t version;
    int32_t  pid;
};
struct cap_data {
    uint32_t effective;
    uint32_t permitted;
    uint32_t inheritable;
};
#define CAP_VERSION_3 0x20080522u

/* 这几个 prctl 在 musl 的 <sys/prctl.h> 里不一定有；glibc 有，所以要
 * #ifndef 保护，两边的值都是同一个 ABI。 */
#ifndef PR_CAPBSET_DROP
#define PR_CAPBSET_DROP 24
#endif
#ifndef PR_CAP_AMBIENT
#define PR_CAP_AMBIENT 47
#endif
#define CAP_AMBIENT_IS_SET   1
#define CAP_AMBIENT_RAISE    2
#define CAP_AMBIENT_CLEAR_ALL 4

/* 位号 → 名字。下标就是位号，顺序不能乱（内核定义的）。
 * 表尾之后的部分（新内核新加的 cap）认不出来时明确报"内核不认识这个名字"，
 * 而不是猜一个位号 —— 猜错等于给了一个不想给的权限。 */
static const char *const CAP_NAME[] = {
    "chown",
    "dac_override",
    "dac_read_search",
    "fowner",
    "fsetid",
    "kill",
    "setgid",
    "setuid",
    "setpcap",
    "linux_immutable",
    "net_bind_service",
    "net_broadcast",
    "net_admin",
    "net_raw",
    "ipc_lock",
    "ipc_owner",
    "sys_module",
    "sys_rawio",
    "sys_chroot",
    "sys_ptrace",
    "sys_pacct",
    "sys_admin",
    "sys_boot",
    "sys_nice",
    "sys_resource",
    "sys_time",
    "sys_tty_config",
    "mknod",
    "lease",
    "audit_write",
    "audit_control",
    "setfcap",
    "mac_override",
    "mac_admin",
    "syslog",
    "wake_alarm",
    "block_suspend",
    "audit_read",
    "perfmon",
    "bpf",
    "checkpoint_restore",
};

#define CAP_N (int)(sizeof CAP_NAME / sizeof CAP_NAME[0])

/* 大小写不敏感的比较，但只在 ASCII 范围内 —— 能力名全是 ASCII。 */
static int eq_ci(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return 0;
    }
    return *a == '\0' && *b == '\0';
}

int caps_bit(const char *name)
{
    /* 前缀可选：dinit 文档写的是 CAP_NET_BIND_SERVICE，libcap 两种都吃。
     * 只吃一种会让抄来的配置莫名其妙报"不认识"。 */
    const char *p = name;
    if ((p[0] == 'c' || p[0] == 'C') && (p[1] == 'a' || p[1] == 'A') &&
        (p[2] == 'p' || p[2] == 'P') && p[3] == '_')
        p += 4;
    for (int i = 0; i < CAP_N; i++)
        if (eq_ci(p, CAP_NAME[i])) return i;
    return -1;
}

static int name_of(char *buf, size_t len, int bit)
{
    if (bit < 0 || bit >= CAP_N) return -1;
    snprintf(buf, len, "CAP_%s", CAP_NAME[bit]);
    for (char *q = buf; *q; q++)
        if (*q >= 'a' && *q <= 'z') *q = (char)(*q - 'a' + 'A');
    return 0;
}

/* 当前内核认到第几位。CAP_LAST_CAP 读不到时（老内核没有这个文件）退到表尾：
 * 表里的项都是真有的能力，用它当上界只会漏掉更新内核新加的那些。 */
static int last_cap(void)
{
    FILE *f = fopen("/proc/sys/kernel/cap_last_cap", "re");
    if (!f) return CAP_N - 1;
    int n = -1;
    if (fscanf(f, "%d", &n) != 1) n = CAP_N - 1;
    fclose(f);
    if (n < 0) n = CAP_N - 1;
    if (n > 63) n = 63;
    return n;
}

int caps_parse(const char *text, caps_iab_t *iab, int plus, char *err, size_t errlen)
{
    if (!plus) {
        iab->inh = iab->amb = iab->blk = 0;
    }
    iab->set = 1;

    const int last = last_cap();
    const char *p = text;

    while (*p) {
        while (*p == ',' || *p == ' ' || *p == '\t') p++;
        if (!*p) break;

        const char *start = p;
        while (*p && *p != ',' && *p != ' ' && *p != '\t') p++;
        const size_t n = (size_t)(p - start);

        char tok[64];
        if (n >= sizeof tok) {
            snprintf(err, errlen, "capabilities: 这一项太长：'%.20s…'", start);
            return -EINVAL;
        }
        memcpy(tok, start, n);
        tok[n] = '\0';

        /* 前缀决定去哪一族。`^` 同时进 I 和 A 是 dinit 文档明确举的写法：
         * "给一个非特权进程某个能力"，光进 A 不行 —— ambient 的抬升要求
         * 该位同时在 permitted 和 inheritable 里。 */
        uint64_t *dst_i = &iab->inh, *dst_a = NULL, *dst_b = NULL;
        const char *nm = tok;
        switch (tok[0]) {
        case '^': dst_a = &iab->amb; nm = tok + 1; break;
        case '%': dst_a = &iab->amb; dst_i = NULL; nm = tok + 1; break;
        case '!': dst_i = NULL; dst_b = &iab->blk; nm = tok + 1; break;
        default: break;
        }
        if (!*nm) {
            snprintf(err, errlen, "capabilities: '%s' 只有前缀没有能力名", tok);
            return -EINVAL;
        }

        if (eq_ci(nm, "all")) {
            /* `all` 展开成"当前全部"。写 !all 是把整族砍掉，写 ^all 是
             * 全给 —— 后者在 init 自己的权限范围内是合法的，不额外拦。 */
            const uint64_t all = (last >= 63) ? ~0ULL : ((1ULL << (last + 1)) - 1);
            if (dst_i) *dst_i |= all;
            if (dst_a) *dst_a |= all;
            if (dst_b) *dst_b |= all;
            continue;
        }

        const int bit = caps_bit(nm);
        if (bit < 0) {
            char up[64] = "";
            (void)name_of(up, sizeof up, last);
            snprintf(err, errlen,
                     "capabilities: 不认识 '%s'（本内核最大到 %d / %s）", nm, last, up);
            return -EINVAL;
        }
        if (bit > last) {
            snprintf(err, errlen,
                     "capabilities: '%s' 是位 %d，但本内核只到 %d —— "
                     "配了也设不上，现在报错比将来 EPERM 好查", nm, bit, last);
            return -EINVAL;
        }
        const uint64_t m = 1ULL << bit;
        if (dst_i) *dst_i |= m;
        if (dst_a) *dst_a |= m;
        if (dst_b) *dst_b |= m;
    }

    /* 同一个位既抬 ambient 又砍 bounding 是自相矛盾的：bounding 里没有的
     * 能力永远抬不起来（PR_CAP_AMBIENT_RAISE 会 EPERM）。这种配置要么是
     * 抄错了，要么是想要两件互相抵消的事 —— 直接拒，不猜。 */
    if (iab->amb & iab->blk) {
        const uint64_t bad = iab->amb & iab->blk;
        char nm[64] = "";
        for (int i = 0; i < 64; i++)
            if (bad & (1ULL << i)) { (void)name_of(nm, sizeof nm, i); break; }
        snprintf(err, errlen,
                 "capabilities: %s 同时出现在 ambient 和 blocked 里 —— "
                 "砍掉 bounding 之后这个能力永远抬不起来", nm);
        return -EINVAL;
    }
    return 0;
}

static int set_inheritable(uint64_t inh)
{
    struct cap_hdr hdr = { CAP_VERSION_3, 0 };
    struct cap_data d[2];
    if (syscall(SYS_capget, &hdr, d) < 0) return errno;
    /* permitted 和 effective 原样写回：capset 不能新增 permitted，写回原值
     * 等于不动；而 inheritable 只能是 permitted 的子集，所以这里不会 EPERM。 */
    d[0].inheritable = (uint32_t)inh;
    d[1].inheritable = (uint32_t)(inh >> 32);
    if (syscall(SYS_capset, &hdr, d) < 0) return errno;
    return 0;
}

int caps_apply(const caps_iab_t *iab)
{
    if (!iab->set) return 0;

    /* 顺序是有讲究的，capabilities(7) 写得很清楚：
     *
     *   1. 先砍 bounding。它是"exec 时 permitted 能拿到哪些位"的上界，
     *      砍晚了，中间那几步还会看见本来要砍掉的能力。
     *   2. 再设 inheritable。capset 一次只认 I 和 P，P 不能增，所以安全。
     *   3. 最后抬 ambient。它要求该位同时在 permitted 和 inheritable 里，
     *      所以必须排在 2 之后 —— 反过来做会拿到一堆 EPERM，而每一项
     *      都是"本来能成"的。 */
    for (int c = 0; c <= 63; c++) {
        if (!(iab->blk & (1ULL << c))) continue;
        if (prctl(PR_CAPBSET_DROP, c, 0, 0, 0) < 0) return errno;
    }

    const int ie = set_inheritable(iab->inh);
    if (ie) return ie;

    /* 先清空再抬：ambient 是跨 exec 保留的，父进程若已经有某位，
     * 不清的话会留下配置里没写的能力 —— 这不是"多给一点"，是给了
     * 一个没人声明过的东西。 */
    if (prctl(PR_CAP_AMBIENT, CAP_AMBIENT_CLEAR_ALL, 0, 0, 0) < 0) {
        /* 老内核（< 4.3）没有 ambient：只要没要求抬，就不算错。 */
        if (iab->amb == 0 && errno == EINVAL) return 0;
        if (errno != EINVAL) return errno;
    }
    for (int c = 0; c <= 63; c++) {
        if (!(iab->amb & (1ULL << c))) continue;
        if (prctl(PR_CAP_AMBIENT, CAP_AMBIENT_RAISE, c, 0, 0) < 0) return errno;
    }
    return 0;
}

/* ---- securebits ---- */

/* 内核的 SECBIT_* 位。musl 的头里没有这些，值来自 <linux/securebits.h>，
 * 是 ABI 常量。 */
#define SB_NOROOT                   (1u << 0)
#define SB_NOROOT_LOCKED            (1u << 1)
#define SB_NO_SETUID_FIXUP          (1u << 2)
#define SB_NO_SETUID_FIXUP_LOCKED   (1u << 3)
#define SB_KEEP_CAPS                (1u << 4)
#define SB_KEEP_CAPS_LOCKED         (1u << 5)

#ifndef PR_SET_SECUREBITS
#define PR_SET_SECUREBITS 28
#endif

/* dinit 只认这三族。别的位（NO_CAP_AMBIENT_RAISE）不开放：那个位和
 * capabilities 的 ambient 抬升直接对冲，两个键一起配就等于在配置里
 * 互相拆台，不如不给。 */
static const struct {
    const char *name;
    unsigned    bit;
    unsigned    lock;
} SB_TAB[] = {
    { "noroot",          SB_NOROOT,          SB_NOROOT_LOCKED },
    { "no-setuid-fixup", SB_NO_SETUID_FIXUP, SB_NO_SETUID_FIXUP_LOCKED },
    { "keep-caps",       SB_KEEP_CAPS,       SB_KEEP_CAPS_LOCKED },
};

int secbits_parse(const char *text, secbits_t *sb, int plus, char *err, size_t errlen)
{
    if (!plus) sb->bits = 0;
    sb->set = 1;

    const char *p = text;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ' ' && *p != '\t' && *p != ',') p++;
        const size_t n = (size_t)(p - start);

        char tok[40];
        if (n >= sizeof tok) {
            snprintf(err, errlen, "securebits: 这一项太长：'%.20s…'", start);
            return -EINVAL;
        }
        memcpy(tok, start, n);
        tok[n] = '\0';

        /* -locked 后缀是分开的一段，不能当成另一种 flag 去查表：
         * 写 noroot-locked 的人要的是"noroot，并且不许再改"。 */
        int want_lock = 0;
        const size_t tl = strlen(tok);
        if (tl > 7 && !strcmp(tok + tl - 7, "-locked")) {
            tok[tl - 7] = '\0';
            want_lock = 1;
        }

        int hit = 0;
        for (size_t i = 0; i < sizeof SB_TAB / sizeof SB_TAB[0]; i++) {
            if (!eq_ci(tok, SB_TAB[i].name)) continue;
            sb->bits |= SB_TAB[i].bit;
            if (want_lock) sb->bits |= SB_TAB[i].lock;
            hit = 1;
            break;
        }
        if (!hit) {
            snprintf(err, errlen,
                     "securebits: 不认识 '%s'（只有 keep-caps / no-setuid-fixup "
                     "/ noroot，各可加 -locked）", tok);
            return -EINVAL;
        }
    }
    return 0;
}

int secbits_apply(const secbits_t *sb)
{
    if (!sb->set || sb->bits == 0) return 0;
    /* 只能加不能减（要减得有 CAP_SETPCAP，而且"减"在配置里没有对应的写法），
     * 所以这里直接把整组位交出去。内核会拒绝提升已经被锁住的位。 */
    if (prctl(PR_SET_SECUREBITS, (unsigned long)sb->bits, 0, 0, 0) < 0)
        return errno;
    return 0;
}
