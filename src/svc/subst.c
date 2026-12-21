#include "svc/subst.h"
#include "svc/svclex.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* 环境查找。dinit 的有效环境是"服务 env-file > load-options > dinit 环境"，
 * 前两层在加载期还没生效（env-file 要读文件、load-options 要真实 uid），
 * 所以这里查的是进程环境 —— 与服务启动时拿到的"第三层"一致。
 * 这个顺序上的差别写进 docs，不假装它和 dinit 完全一样。 */
static const char *env_get(const char *name, size_t nlen)
{
    extern char **environ;
    for (char **e = environ; e && *e; e++) {
        if (!strncmp(*e, name, nlen) && (*e)[nlen] == '=')
            return *e + nlen + 1;
    }
    return NULL;
}

static int is_name_start(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static int is_name_char(char c)
{
    return is_name_start(c) || (c >= '0' && c <= '9');
}

/* 追加一个字节。溢出就在原地失败，不写半截值。 */
static int put(char *out, size_t cap, size_t *o, char c)
{
    if (*o + 1 >= cap) return -ENOSPC;
    out[(*o)++] = c;
    return 0;
}

static int put_str(char *out, size_t cap, size_t *o, const char *s)
{
    for (; *s; s++) if (put(out, cap, o, *s) < 0) return -ENOSPC;
    return 0;
}

/* ${...} 里的名字与可选的修饰。返回 0 表示已展开，-1 语法错，-2 溢出。 */
static int expand_braced(const char **pp, char *out, size_t cap, size_t *o,
                         const char *arg)
{
    const char *p = *pp + 2;          /* 跳过 "${" */
    int is_arg = 0;
    size_t nlen = 0;
    const char *name = p;

    if (p[0] == '1' && (p[1] == '}' || p[1] == ':' || p[1] == '-' || p[1] == '+')) {
        is_arg = 1;
        nlen = 1;
        p += 1;
    } else {
        if (!is_name_start(*p)) return -1;
        while (is_name_char(*p)) p++;
        nlen = (size_t)(p - name);
    }

    const char *val = NULL;
    int is_set = 0, non_empty = 0;
    if (is_arg) {
        if (arg && *arg) { val = arg; is_set = 1; non_empty = 1; }
    } else {
        char nm[64];
        if (nlen >= sizeof nm) return -1;
        memcpy(nm, name, nlen);
        nm[nlen] = '\0';
        val = env_get(nm, nlen);
        if (val) { is_set = 1; non_empty = (*val != '\0'); }
    }

    if (*p == '}') {
        *pp = p + 1;
        return (val && put_str(out, cap, o, val) < 0) ? -2 : 0;
    }

    /* ${NAME:-word} 这一族。修饰符是 ':' + '-' / '+' 或单独的 '-' / '+'. */
    int colon = 0;
    if (*p == ':') { colon = 1; p++; }
    if (*p != '-' && *p != '+') return -1;
    const int want_if_plus = (*p == '+');
    p++;

    const char *w = p;
    while (*p && *p != '}') p++;
    if (*p != '}') return -1;
    const size_t wlen = (size_t)(p - w);
    *pp = p + 1;

    /* 四种组合：
     *   :-  未定义或空 → word      :+  已定义且非空 → word
     *   -   未定义     → word      +   已定义       → word */
    int use = 0;
    if (want_if_plus) use = colon ? non_empty : is_set;
    else              use = colon ? !non_empty : !is_set;

    if (use) {
        for (size_t i = 0; i < wlen; i++)
            if (put(out, cap, o, w[i]) < 0) return -2;
    } else if (val) {
        if (put_str(out, cap, o, val) < 0) return -2;
    }
    return 0;
}

int subst_value(const char *in, char *out, size_t cap, const char *arg,
                char *err, size_t errlen, int lineno)
{
    size_t o = 0;
    for (const char *p = in; *p; ) {
        if (*p != '$') {
            if (put(out, cap, &o, *p++) < 0) goto overflow;
            continue;
        }
        if (p[1] == '$') {                       /* $$ → 字面 $ */
            if (put(out, cap, &o, '$') < 0) goto overflow;
            p += 2;
            continue;
        }
        if (p[1] == '/') {
            perr(err, errlen, NULL, lineno,
                 "$/NAME（展开后再分词）还没实现：它要改参数表的形状，"
                 "不是一次文本替换能表达的");
            return -EINVAL;
        }
        if (p[1] == '{') {
            int r = expand_braced(&p, out, cap, &o, arg);
            if (r == -2) goto overflow;
            if (r == -1) {
                perr(err, errlen, NULL, lineno, "坏的 ${...} 写法（从 '%s' 起）", p);
                return -EINVAL;
            }
            continue;
        }
        /* $1：服务参数。数字不能当变量名开头，所以 "$1x" 是"参数 + 字面 x"，
         * 不是"变量 1x"。 */
        if (p[1] == '1') {
            if (arg && put_str(out, cap, &o, arg) < 0) goto overflow;
            p += 2;
            continue;
        }
        if (!is_name_start(p[1])) {              /* 孤儿 $：原样留下 */
            if (put(out, cap, &o, '$') < 0) goto overflow;
            p++;
            continue;
        }
        const char *name = p + 1;
        const char *q = name;
        while (is_name_char(*q)) q++;
        char nm[64];
        const size_t nlen = (size_t)(q - name);
        if (nlen >= sizeof nm) {
            perr(err, errlen, NULL, lineno, "变量名太长（%zu 字符）", nlen);
            return -EINVAL;
        }
        memcpy(nm, name, nlen);
        nm[nlen] = '\0';
        const char *val = env_get(nm, nlen);
        if (val && put_str(out, cap, &o, val) < 0) goto overflow;
        p = q;
    }
    (void)0;
    out[o] = '\0';
    return 0;

overflow:
    perr(err, errlen, NULL, lineno,
         "展开后超过 %zu 字节（CFG_MAX_ARG_LEN）", cap - 1);
    return -ENOSPC;
}

int subst_argv(char storage[][128], char **argv, const char *arg,
               char *err, size_t errlen, int lineno)
{
    /* 就地：一个 token 替换后可能变长（环境变量的值比 $NAME 长），
     * 所以先展开到临时，再考回原槽。超长就报错，不截断 —— 截断的
     * 命令会让服务跑起来但参数是错的，那比起不来难查得多。 */
    for (int i = 0; argv[i]; i++) {
        char tmp[128];
        if (subst_value(argv[i], tmp, sizeof tmp, arg, err, errlen, lineno) < 0)
            return -EINVAL;
        if (tmp[0] == '\0' && argv[i][0] != '\0') {
            /* 整个参数展开成空：dinit 会留下一个零长度参数。照做。 */
        }
        memcpy(storage[i], tmp, strlen(tmp) + 1);
        argv[i] = storage[i];
    }
    return 0;
}
