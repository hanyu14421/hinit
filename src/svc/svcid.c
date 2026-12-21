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

/* run-as 的身份解析后端，按构建形态分流：
 *
 *   glibc 动态（HINIT_USE_NSS）—— 先走 getpwnam_r，查不到再回落本地文件。
 *     发行版装机之后 LDAP / sssd / winbind 里的用户真有可能要 run-as，
 *     而且动态构建的运行期环境是完整的，NSS 模块加载得起来。
 *     回落是必要的：容器里常常没有 nsswitch.conf，但 /etc/passwd 就在那儿。
 *
 *   静态 / musl —— 只读 /etc/passwd、/etc/group。
 *     静态 glibc 的 NSS 靠运行时 dlopen libnss_files.so，initramfs 里没有
 *     那个 .so，链接期也会警告；musl 本来就没有 NSS 动态模块这套东西。
 *     PID 1 早期启动不该依赖"运行期才加载的插件"。
 *
 * 两条路径的对外行为必须一致：数字 uid 直接接受、找不到就报错、
 * 只写用户时取主组（NSS 用 pw_gid，本地读第 4 个字段）。 */
int  lookup_user(const char *name, uid_t *uid, gid_t *gid)
{
#ifdef HINIT_USE_NSS
    struct passwd pw, *res = NULL;
    char pbuf[4096];
    if (getpwnam_r(name, &pw, pbuf, sizeof pbuf, &res) == 0 && res) {
        *uid = pw.pw_uid;
        *gid = pw.pw_gid;
        return 0;
    }
    /* 落到本地文件：NSS 没配或者模块不在，不代表本地没有这个用户 */
#endif
    char buf[65536];
    const int n = prim_read_file("/etc/passwd", buf, sizeof buf);
    if (n <= 0) return -ENOENT;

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
    return -ENOENT;
}
int  lookup_group(const char *name, gid_t *gid)
{
#ifdef HINIT_USE_NSS
    struct group gr, *gres = NULL;
    char gbuf[4096];
    if (getgrnam_r(name, &gr, gbuf, sizeof gbuf, &gres) == 0 && gres) {
        *gid = gr.gr_gid;
        return 0;
    }
#endif
    char buf[65536];
    const int n = prim_read_file("/etc/group", buf, sizeof buf);
    if (n <= 0) return -ENOENT;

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
    return "nss";
#else
    return "file";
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
#ifdef HINIT_USE_NSS
    struct passwd pw, *res = NULL;
    char nbuf[4096];
    if (getpwuid_r(uid, &pw, nbuf, sizeof nbuf, &res) == 0 && res) {
        cp_trunc(name, nlen, pw.pw_name);
        cp_trunc(home, hlen, pw.pw_dir ? pw.pw_dir : "/");
        cp_trunc(shell, slen, pw.pw_shell ? pw.pw_shell : "/bin/sh");
        return 0;
    }
#endif
    char buf[65536];
    const int n = prim_read_file("/etc/passwd", buf, sizeof buf);
    if (n <= 0) return -ENOENT;

    for (char *p = buf; p && *p; ) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        char *next = nl ? nl + 1 : NULL;

        char *f[7];
        int nf = 0;
        f[nf++] = p;
        for (char *q = p; *q && nf < 7; q++)
            if (*q == ':') { *q = '\0'; f[nf++] = q + 1; }

        /* 第 3 字段是 uid；家目录、shell 是第 6、7 字段 */
        if (nf >= 7) {
            unsigned long u = 0;
            if (parse_uint(f[2], 0xfffffffeUL, &u) < 0) return -EINVAL;
            if ((uid_t)u == uid) {
                cp_trunc(name, nlen, f[0]);
                cp_trunc(home, hlen, f[5]);
                cp_trunc(shell, slen, f[6]);
                return 0;
            }
        }
        p = next;
    }
    return -ENOENT;
}
