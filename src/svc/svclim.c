#include "svc/svclim.h"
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
    char *e = NULL;
    const long x = strtol(t, &e, 10);
    /* 这里不能只判 x < 0：strtol 读不出东西也返回 0，而 rlimit 0
     * 是"一个字节都不许分配"，一个写错的配置会变成最严的那档。 */
    if (!e || *e != '\0' || x < 0) {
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
    if (colon && colon[1]) hard = colon + 1;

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
