#include "pid1/procparse.h"

#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

static int is_blank(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

int proc_parse_pid_line(const char *line, const char *field, long *out)
{
    if (!line || !field || !out) return -EINVAL;

    const size_t n = strlen(field);
    if (strncmp(line, field, n) != 0) return -ENOENT;
    if (line[n] != ':') return -ENOENT;

    const char *p = line + n + 1;
    while (*p == ' ' || *p == '\t') p++;

    /* 必须至少有一位数字。这一步把 "abc"、""、"-1"、"+1"、"0x10" 全部
     * 挡在外面 —— strtol 对它们要么返回 0、要么返回一个看似合法的值，
     * 而 "TracerPid: abc" 被读成 0 就等于放行，那是 fail-open。 */
    if (*p < '0' || *p > '9') return -EINVAL;

    errno = 0;
    char *end = NULL;
    const long v = strtol(p, &end, 10);
    if (end == p || errno == ERANGE) return -EINVAL;   /* 溢出 */

    /* 数字之后只允许空白。挡住 "12abc"、"0x10"（strtol 会读成 0）、
     * "12 34" 这类半截数字。 */
    for (const char *q = end; *q; q++)
        if (!is_blank(*q)) return -EINVAL;

    if (v < 0 || v > INT_MAX) return -EINVAL;

    *out = v;
    return 0;
}
