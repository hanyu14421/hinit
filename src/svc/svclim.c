#include "svc/svclim.h"
#include "svc/svcdef.h"
#include "core/prim.h"
#include "svc/svclex.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* 一个 rlimit 值：十进制或 unlimited。 */
static int rlim_value(const char *t, const char *key, const char *which,
                      const char *fname, int lineno, char *err, size_t errlen,
                      long *out)
{
    if (!strcmp(t, "unlimited")) { *out = -2; return 0; }
    /* errno 必须先清：strtol 只在出错时设置它，不清的话读到的就是
     * 上一次调用留下的值 —— 一个合法数字被上一个错误株连成 ERANGE。 */
    errno = 0;
    char *e = NULL;
    const long x = strtol(t, &e, 10);
    /* 三种读歪，三种都得拒：
     *   x < 0      —— 负数不是 rlimit，-1/-2 是我们自己的哨兵；
     *   *e != 0    —— 尾巴上有垃圾（"100M" 不是 100 兆，是错）；
     *   ERANGE     —— 溢出。strtol 溢出返回 LONG_MAX，而 LONG_MAX 是个
     *                 正数，只判 x < 0 会把它当"有效的巨大上限"收下 ——
     *                 用户想限住资源，结果拿到一个限不住的数。
     * 也不能只判 e == t：strtol 读不出东西返回 0，而 rlimit 0 是
     * "一个字节都不许分配"，一个写错的配置会变成最严的那档。 */
    if (errno == ERANGE || !e || *e != '\0' || x < 0) {
        perr(err, errlen, fname, lineno, "%s 的 %s 非法 '%s'", key, which, t);
        return -EINVAL;
    }
    *out = x;
    return 0;
}

int svc_parse_rlim(const char *v, const char *key, long rl[2],
                   const char *fname, int lineno, char *err, size_t errlen)
{
    char soft[32];
    const char *hard = NULL;
    const char *colon = strchr(v, ':');
    const size_t slen = colon ? (size_t)(colon - v) : strlen(v);
    if (slen == 0 || slen >= sizeof soft) {
        perr(err, errlen, fname, lineno, "%s 格式：soft[:hard]", key);
        return -EINVAL;
    }
    memcpy(soft, v, slen);
    soft[slen] = '\0';
    /* "100:" 的尾巴是空的。不报错的话它会被当成"只写了 soft 的 100"，
     * 也就是把一个人写漏的 hard 悄悄补成和 soft 一样 —— 配置读起来
     * 像是设了上限，实际上那个上限是猜出来的。 */
    if (colon && !colon[1]) {
        perr(err, errlen, fname, lineno, "%s 的 ':' 后面没有值", key);
        return -EINVAL;
    }
    if (colon) hard = colon + 1;

    long a2;
    if (rlim_value(soft, key, "soft", fname, lineno, err, errlen, &a2) < 0)
        return -EINVAL;
    long b2 = a2;
    if (hard && rlim_value(hard, key, "hard", fname, lineno, err, errlen, &b2) < 0)
        return -EINVAL;
    /* hard 是上限，不能比 soft 小。unlimited 参与比较时不算数：
     * soft=unlimited 而 hard=1024 是合法的写法，反过来才错。 */
    if (b2 != -2 && a2 != -2 && b2 < a2) {
        perr(err, errlen, fname, lineno, "%s 的 hard 小于 soft", key);
        return -EINVAL;
    }
    rl[0] = a2;
    rl[1] = b2;
    return 0;
}

int svc_parse_ioprio(const char *v, const char *key, int *out,
                     const char *fname, int lineno, char *err, size_t errlen)
{
    int cls = -1, dat = 0;
    if (!strcmp(v, "none"))                   cls = 0;
    else if (!strcmp(v, "idle"))              cls = HINIT_IOPRIO_CLASS_IDLE;
    else if (!strncmp(v, "realtime:", 9))     cls = HINIT_IOPRIO_CLASS_RT;
    else if (!strncmp(v, "best-effort:", 12)) cls = HINIT_IOPRIO_CLASS_BE;
    if (cls < 0) {
        perr(err, errlen, fname, lineno,
             "%s 只接受 none|idle|realtime:PRIO|best-effort:PRIO，得到 '%s'", key, v);
        return -EINVAL;
    }

    const char *pp = strchr(v, ':');
    if (pp) {
        char *e4 = NULL;
        const long dv = strtol(pp + 1, &e4, 10);
        if (!e4 || *e4 != '\0' || dv < 0 || dv > 7) {
            perr(err, errlen, fname, lineno, "%s 的 PRIO 要 0..7，得到 '%s'", key, pp + 1);
            return -EINVAL;
        }
        dat = (int)dv;
    }
    *out = (cls == 0) ? 0 : HINIT_IOPRIO_PRIO_VALUE(cls, dat);
    return 0;
}

/* dinit 的 options 是"加法"的（manpage: options 属 set additively），
 * 多行写下来是累加，所以这里只置位、不清零。 */
int svc_apply_options(struct service *s, const char *v, const char *fname, int lineno,
                      char *err, size_t errlen)
{
    char buf[256];
    if (strlen(v) >= sizeof buf) {
        perr(err, errlen, fname, lineno, "options 太长（上限 %zu）", sizeof buf - 1);
        return -EINVAL;
    }
    memcpy(buf, v, strlen(v) + 1);

    char *save = NULL;
    int nseen = 0;
    for (char *w = strtok_r(buf, " \t", &save); w; w = strtok_r(NULL, " \t", &save)) {
        nseen++;
        if (!strcmp(w, "no-new-privs"))              s->no_new_privs = 1;
        else if (!strcmp(w, "signal-process-only"))  s->sig_proc_only = 1;
        else if (!strcmp(w, "skippable"))            s->skippable     = 1;
        else if (!strcmp(w, "start-interruptible"))  s->start_intr    = 1;
        else {
            /* 不认识的（含 hinit 明确拒绝的 always-chain / kill-all-on-stop /
             * pass-cs-fd / runs-on-console / starts-on-console / shares-console /
             * starts-log / starts-rwfs / unmask-intr）在这里就停,不要放过。 */
            perr(err, errlen, fname, lineno,
                 "options 里的 '%s' hinit 不实现（理由见 docs/dinit-compat.md）", w);
            return -EINVAL;
        }
    }
    if (nseen == 0) {
        perr(err, errlen, fname, lineno, "options 是空的");
        return -EINVAL;
    }
    return 0;
}
