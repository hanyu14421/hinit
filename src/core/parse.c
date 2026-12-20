#include "core/parse.h"

#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

static int is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static int is_blank(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* 从 p 起读一段十进制数字。成功时 *endp 指向数字之后，*out 为值。
 * 失败：没有数字、溢出、超过 max。 */
static int scan_dec(const char *p, const char **endp, unsigned long max,
                    unsigned long *out)
{
    if (!p || !is_digit(*p)) return -EINVAL;

    errno = 0;
    char *end = NULL;
    const unsigned long v = strtoul(p, &end, 10);
    if (end == p || errno == ERANGE) return -EINVAL;
    if (v > max) return -EINVAL;

    /* strtoul 会吃前导空白和正负号，" 12" / "+12" / "-0" 都能过 ——
     * 这里不允许，因为调用方给的是"一整串必须纯数字"的约定。 */
    for (const char *q = p; q < end; q++)
        if (!is_digit(*q)) return -EINVAL;

    *out = v;
    *endp = end;
    return 0;
}

int parse_uint(const char *s, unsigned long max, unsigned long *out)
{
    if (!s || !out) return -EINVAL;
    const char *end = NULL;
    unsigned long v = 0;
    /* 先落到局部变量：拒绝的时候绝不能留下半个结果。scan_dec 对 "12abc"
     * 已经写出了 12，若这里直接把 out 交出去，调用方一旦漏看返回值就拿到
     * 一个"合法"的 12 —— 那正是这类 bug 的形态。 */
    if (scan_dec(s, &end, max, &v) < 0) return -EINVAL;
    if (*end) return -EINVAL;   /* 整个串都得是数字 */
    *out = v;
    return 0;
}

int parse_pid_field(const char *line, const char *field, long *out)
{
    if (!line || !field || !out) return -EINVAL;

    const size_t n = strlen(field);
    if (strncmp(line, field, n) != 0) return -ENOENT;
    if (line[n] != ':') return -ENOENT;

    const char *p = line + n + 1;
    while (*p == ' ' || *p == '\t') p++;

    const char *end = NULL;
    unsigned long v = 0;
    if (scan_dec(p, &end, (unsigned long)INT_MAX, &v) < 0) return -EINVAL;

    /* 数字之后只允许空白。挡住 "12abc"、"0x10"（strtoul 会读成 0）、
     * "12 34" 这类半截数字。 */
    for (const char *q = end; *q; q++)
        if (!is_blank(*q)) return -EINVAL;

    *out = (long)v;
    return 0;
}
