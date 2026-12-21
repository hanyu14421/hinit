#include "svc/svcid.h"
#include "core/parse.h"
#include "core/prim.h"

#include <errno.h>
#include <limits.h>
#ifdef HINIT_USE_NSS
#include <grp.h>
#include <pwd.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* run-as 的身份解析后端。顺序是「先本地文件，未命中再问 libc」：
 *
 *   先读 /etc/passwd、/etc/group —— PID 1 启动路径上绝大多数名字（root、
 *   nobody、各发行版的固定服务账号）都在这里。本地命中就不碰任何 socket，
 *   也不进 NSS 调度。
 *
 *   本地没有才问 libc（HINIT_USE_NSS）：
 *     glibc 动态 —— NSS，LDAP / sssd / winbind 的 libnss_*.so.2。
 *     musl       —— 内建的 nscd 协议客户端（/var/run/nscd/socket）。这是普通
 *                   代码不是 dlopen，静态链接也带；socket 不存在时 musl 自己
 *                   模拟「未找到」并保持 errno，不挂死也不阻塞。实测见
 *                   docs/identity.md。
 *
 *   静态 glibc 不定义宏，所以只有文件一条路。不是调不了 —— glibc 2.34 起
 *   files / dns 已编进 libc，静态调 getpwnam_r 实测能跑出正确结果
 *   （docs/identity.md）。边界在外部后端：ldap / sss / winbind 仍要运行时
 *   dlopen libnss_*.so.2，initramfs 里没有。这不影响正确性，只影响
 *   「能不能看到目录服务里的用户」。
 *
 * 把本地查询放在前面是为了 PID 1：一个坏掉的 nscd / LDAP 服务端能让阻塞在
 * 查询上的进程停住，而 init 停住就是整机停住。这样只有配置里真写了本地没有
 * 的用户名时才会碰到外部服务，而那种情况在改动前是直接报错。
 *
 * 两条路径的对外行为必须一致：数字 uid 直接接受、找不到就报错、
 * 只写用户时取主组（libc 用 pw_gid，本地读第 4 个字段）。 */
int  lookup_user(const char *name, uid_t *uid, gid_t *gid)
{
    if (!name || !*name || !uid || !gid) return -EINVAL;
    char buf[65536];
    const int n = prim_read_file("/etc/passwd", buf, sizeof buf);
    if (n > 0) {
        for (char *p = buf; p && *p; ) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            char *next = nl ? nl + 1 : NULL;

            char *f[7];
            int nf = 0;
            f[nf++] = p;
            for (char *q = p; *q && nf < 7; q++)
                if (*q == ':') { *q = '\0'; f[nf++] = q + 1; }

            if (nf >= 4 && !strcmp(f[0], name)) {
                unsigned long u = 0, g = 0;   /* 失败即报错：裸 strtoul 读不出东西给 0，0 是 root */
                if (parse_uint(f[2], 0xfffffffeUL, &u) < 0 ||
                    parse_uint(f[3], 0xfffffffeUL, &g) < 0) return -EINVAL;
                *uid = (uid_t)u; *gid = (gid_t)g;
                return 0;
            }
            p = next;
        }
    }
#ifdef HINIT_USE_NSS
    /* 本地没有这个用户。文件读不到（容器里没挂 /etc/passwd）也走这条 ——
     * 那时只有 NSS / nscd 能给出答案。 */
    struct passwd pw, *res = NULL;
    char pbuf[4096];
    if (getpwnam_r(name, &pw, pbuf, sizeof pbuf, &res) == 0 && res) {
        *uid = pw.pw_uid;
        *gid = pw.pw_gid;
        return 0;
    }
#endif
    return -ENOENT;
}
int  lookup_group(const char *name, gid_t *gid)
{
    if (!name || !*name || !gid) return -EINVAL;
    char buf[65536];
    const int n = prim_read_file("/etc/group", buf, sizeof buf);
    if (n > 0) {
        for (char *p = buf; p && *p; ) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            char *next = nl ? nl + 1 : NULL;

            char *f[4];
            int nf = 0;
            f[nf++] = p;
            for (char *q = p; *q && nf < 4; q++)
                if (*q == ':') { *q = '\0'; f[nf++] = q + 1; }

            if (nf >= 3 && !strcmp(f[0], name)) {
                unsigned long g = 0;   /* 解析失败必须报错，0 是 root 组 */
                if (parse_uint(f[2], 0xfffffffeUL, &g) < 0) return -EINVAL;
                *gid = (gid_t)g;
                return 0;
            }
            p = next;
        }
    }
#ifdef HINIT_USE_NSS
    struct group gr, *gres = NULL;
    char gbuf[4096];
    if (getgrnam_r(name, &gr, gbuf, sizeof gbuf, &gres) == 0 && gres) {
        *gid = gr.gr_gid;
        return 0;
    }
#endif
    return -ENOENT;
}
/* socket-uid / socket-gid 的解析：数字直接用，名字查库。
 * 数字不查 —— 一个还没创建的用户 id 也可以预先 chown，
 * 这在装包时（用户由 postinst 建）是必需的。 */
int  svc_lookup_id(const char *v, int is_uid, uid_t *uid, gid_t *gid)
{
    if (!v || !*v) return -EINVAL;

    unsigned long n = 0;
    if (parse_uint(v, 0xfffffffeUL, &n) == 0) {
        if (is_uid) *uid = (uid_t)n; else *gid = (gid_t)n;
        return 0;   /* 数字 uid 拿不到主组，交给调用方决定（socket-gid 缺省 -1） */
    }
    if (is_uid) {
        uid_t u = 0; gid_t g = (gid_t)-1;
        if (lookup_user(v, &u, &g) < 0) return -ENOENT;
        *uid = u;
        if (gid && *gid == (gid_t)-1) *gid = g;
        return 0;
    }
    return lookup_group(v, gid);
}


/* 走的是哪条后端。启动时打一行 —— 和 cgroup 降级同一个原则：
 * "用了哪条路"必须能读出来，不能靠猜你这次编的是静态还是动态。 */
const char *svc_id_backend(void)
{
#ifdef HINIT_USE_NSS
#ifdef HINIT_LIBC_GLIBC
    return "file+nss";    /* 先文件，未命中问 glibc NSS（libnss_*.so.2） */
#else
    return "file+nscd";   /* 先文件，未命中问 musl 内建的 nscd 客户端 */
#endif
#else
    return "file";        /* 静态 glibc：不定义宏，只有文件这一条 */
#endif
}


/* uid → passwd 条目里的名字 / 家目录 / 登录 shell。
 * export-passwd-vars 要的是"服务运行身份"的那一套变量，所以这里按
 * run-as 的 uid 反查。找不到就是找不到，不回落到 root 的常识值 ——
 * 一个配了 run-as=alice 的服务拿到 USER=root，比加载失败难查得多。 */
/* 截断拷贝。不用 snprintf("%s")：f[] 指向 64K 的 passwd 缓冲，gcc 有理由
 * 认为它可能超出目标容量（-Wformat-truncation=2 会直接判死）。 */
static void cp_trunc(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    for (; i + 1 < cap && src[i]; i++) dst[i] = src[i];
    dst[i] = '\0';
}

int lookup_uid_info(uid_t uid, char *name, size_t nlen,
                    char *home, size_t hlen, char *shell, size_t slen)
{
    char buf[65536];
    const int n = prim_read_file("/etc/passwd", buf, sizeof buf);
    if (n > 0) {
        for (char *p = buf; p && *p; ) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            char *next = nl ? nl + 1 : NULL;

            char *f[7];
            int nf = 0;
            f[nf++] = p;
            for (char *q = p; *q && nf < 7; q++)
                if (*q == ':') { *q = '\0'; f[nf++] = q + 1; }

            unsigned long u = 0;
            if (nf >= 7 && parse_uint(f[2], 0xfffffffeUL, &u) == 0 && (uid_t)u == uid) {
                cp_trunc(name,  nlen,  f[0]);
                cp_trunc(home,  hlen,  f[5]);
                cp_trunc(shell, slen,  f[6]);
                return 0;
            }
            p = next;
        }
    }
#ifdef HINIT_USE_NSS
    /* 本地没有这个 uid —— 目录服务里的账号。和 lookup_user 同一个原则：
     * 本地优先，未命中才碰外部后端。 */
    struct passwd pw, *res = NULL;
    char nbuf[4096];
    if (getpwuid_r(uid, &pw, nbuf, sizeof nbuf, &res) == 0 && res) {
        cp_trunc(name,  nlen,  pw.pw_name);
        cp_trunc(home,  hlen,  pw.pw_dir ? pw.pw_dir : "/");
        cp_trunc(shell, slen,  pw.pw_shell ? pw.pw_shell : "/bin/sh");
        return 0;
    }
#endif
    return -ENOENT;
}
