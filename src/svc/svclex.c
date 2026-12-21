#include "svc/svclex.h"

#include <errno.h>
#include <stdarg.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int lex_is_ws(char c) { return c == ' ' || c == '\t'; }

char *lex_lead(char *s)
{
    while (lex_is_ws(*s)) s++;
    return s;
}

void lex_rtrim(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && lex_is_ws(s[n - 1])) s[--n] = '\0';
}

/* 十进制非负整数，全串必须被消费完。拒绝 "-1" 和 "12abc"。 */
/* 时间长度 → 毫秒。**裸数字是秒**（dinit 的口径），带单位才换。
 *
 * 口径为什么站在 dinit 一边：hinit 的主线是补齐 dinit 兼容面，而 dinit 的
 * start-timeout / stop-timeout / restart-delay / restart-limit-interval
 * 全部是秒（stop 默认 10、start 默认 60、restart-delay 默认 0.2）。
 * 之前按毫秒解释，照 dinit 文档写 `stop-timeout = 10` 得到的是 10 毫秒——
 * 服务还没收到 SIGTERM 结束就被 SIGKILL，日志上只显示"停得很干净"。
 *
 * 认小数：dinit 写 `restart-delay = 0.2`、`start-timeout = 1.5`。
 * 认 ms / s / m 后缀，所以 hinit 自己那些毫秒配置写 `500ms` 就行。
 *
 * 返回向上取整到毫秒：0.0005s 不应该是 0（那等于"不限"）。
 */
int lex_duration(const char *s, unsigned long long *out)
{
    if (*s == '\0' || *s == '-') return -1;
    char *end = NULL;
    errno = 0;
    const double v = strtod(s, &end);
    if (errno || end == s) return -1;

    double mul;
    /* 没后缀和 "s" 是同一件事（秒，dinit 默认），写成一个分支而不是两个
     * 一模一样的 —— 两个一样的分支迟早会被谁改掉一个。 */
    if (*end == '\0' || !strcmp(end, "s"))  mul = 1000.0;
    else if (!strcmp(end, "ms"))             mul = 1.0;
    else if (!strcmp(end, "m"))     mul = 60000.0;
    else return -1;

    const double ms = v * mul;
    if (!(ms >= 0.0) || ms > 3.6e9) return -1;        /* NaN 也走这条 */
    *out = (unsigned long long)(ms + 0.5);
    return 0;
}

int lex_u64(const char *s, unsigned long long *out)
{
    if (*s == '\0' || *s == '-')
        return -1;
    char *end;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno || end == s || *end != '\0')
        return -1;
    *out = v;
    return 0;
}

/* 空格分词，双引号可以包住含空格的参数。
 * 引号内不处理转义 —— 少一种错法比多一种能力值钱。 */
int lex_split(const char *v, char storage[][CFG_MAX_ARG_LEN], char **argv,
                      const char *what, char *err, size_t errlen, int lineno)
{
    int argc = 0;
    const char *p = v;

    for (;;) {
        while (lex_is_ws(*p)) p++;
        if (*p == '\0') break;

        if (argc >= CFG_MAX_ARGS) {
            snprintf(err, errlen, "line %d: %s 超过 %d 个", lineno, what, CFG_MAX_ARGS);
            return -EINVAL;
        }

        char  *d = storage[argc];
        size_t n = 0;

        /* 引号可以出现在 token 中间：MSG="hello world" 是一个参数，
         * a"b c"d 等价于 "ab cd"（shell 语义）。
         * 只有 "未闭合" 一种错法 —— 引号后不再要求空白。 */
        while (*p && !lex_is_ws(*p)) {
            if (*p == '"') {
                p++;
                while (*p && *p != '"') {
                    if (n + 1 >= CFG_MAX_ARG_LEN) {
                        snprintf(err, errlen, "line %d: 第 %d 个参数超过 %d 字节",
                                 lineno, argc + 1, CFG_MAX_ARG_LEN - 1);
                        return -EINVAL;
                    }
                    d[n++] = *p++;
                }
                if (*p != '"') {
                    snprintf(err, errlen, "line %d: 引号未闭合", lineno);
                    return -EINVAL;
                }
                p++;
                continue;
            }
            if (n + 1 >= CFG_MAX_ARG_LEN) {
                snprintf(err, errlen, "line %d: 第 %d 个参数超过 %d 字节",
                         lineno, argc + 1, CFG_MAX_ARG_LEN - 1);
                return -EINVAL;
            }
            d[n++] = *p++;
        }

        d[n] = '\0';
        argv[argc++] = d;
    }

    if (argc == 0) {
        snprintf(err, errlen, "line %d: %s 为空", lineno, what);
        return -EINVAL;
    }
    argv[argc] = NULL;
    return 0;
}

/* 默认环境项。顺序无关，只看 KEY 有没有被配置覆盖。 */

/*
 * 行尾注释：引号外的 '#' 起到行尾都丢掉。
 *
 * 以前只认整行注释，代价是 "command = /bin/true # 别删" 会被静默当成三个参数 ——
 * true 收到 '#' 和 '别删'，不报错，行为不对。这类错误最难查：
 * 配置写错了，日志里却一片正常。
 *
 * 只有 '#' 前面是行首或空白才当注释，于是 /usr/bin/foo#bar 这种名字不受影响；
 * 引号内的 '#' 原样保留。
 */
void lex_strip_comment(char *line)
{
    int inq = 0;
    for (char *q = line; *q; q++) {
        if (*q == '"') {
            inq = !inq;
        } else if (*q == '#' && !inq && (q == line || q[-1] == ' ' || q[-1] == '\t')) {
            *q = '\0';
            return;
        }
    }
}

void perr(char *err, size_t errlen, const char *fname, int lineno,
          const char *fmt, ...)
{
    if (!err || errlen == 0) return;

    const int n = fname ? snprintf(err, errlen, "%s:%d: ", fname, lineno)
                        : snprintf(err, errlen, "line %d: ", lineno);
    if (n < 0 || (size_t)n >= errlen) return;

    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err + n, errlen - (size_t)n, fmt, ap);
    va_end(ap);
}

int svc_bool(const char *v, const char *key, const char *fname, int lineno,
             char *err, size_t errlen)
{
    if (v[0] == '\0' || !strcmp(v, "yes") || !strcmp(v, "true")) return 1;
    if (!strcmp(v, "no") || !strcmp(v, "false")) return 0;
    perr(err, errlen, fname, lineno,
         "%s 是无值键，或写 yes/true/no/false，得到 '%s'", key, v);
    return -EINVAL;
}
