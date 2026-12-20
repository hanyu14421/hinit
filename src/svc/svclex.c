#include "svc/svclex.h"

#include <errno.h>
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
/* 时间长度：裸数字是毫秒，带单位才换算（ms / s / m）。
 *
 * 为什么要认单位：dinit 的 stop-timeout 是**秒**，restart-delay 是**毫秒** ——
 * 同一个项目的两个时间键单位不同。照 dinit 文档写 `stop-timeout = 10`
 * 迁过来，得到的是 10 毫秒，服务还没收到 SIGTERM 结束就被 SIGKILL 了。
 * 那种事故不会报错，只会表现为"这些服务都停得很干净，但数据总丢一点"。
 *
 * 裸数字保持毫秒：它是 hinit 内部唯一的单位，改成语义会让所有已有配置
 * 静默变成一千倍超时，那比现在更危险。歧义用"必须写单位"来消，不改默认。 */
int lex_ms(const char *s, unsigned long long *out)
{
    if (*s == '\0' || *s == '-') return -1;
    char *end = NULL;
    errno = 0;
    const unsigned long long v = strtoull(s, &end, 10);
    if (errno || end == s) return -1;

    unsigned long long mul;
    if (*end == '\0')              mul = 1;
    else if (!strcmp(end, "ms"))    mul = 1;
    else if (!strcmp(end, "s"))     mul = 1000;
    else if (!strcmp(end, "m"))     mul = 60000;
    else return -1;

    if (v > ULLONG_MAX / mul) return -1;
    *out = v * mul;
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
