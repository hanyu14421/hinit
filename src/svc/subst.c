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
                char *err, size_t errlen, int lineno);

static int expand_into(const char *in, char *out, size_t cap, const char *arg,
                       int allow_slash, char *err, size_t errlen, int lineno)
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
            if (!allow_slash) {
                perr(err, errlen, NULL, lineno,
                     "$/NAME 只能用在命令行参数里：它要改参数表的形状，"
                     "单值键（logfile / working-dir 之类）没有「多个参数」可言");
                return -EINVAL;
            }
            /* $/NAME：值和 $NAME 一样，区别在调用方——命令行那边会把
             * 展开结果按空白再分一次词。这里只管把值放进来。 */
            const char *name = p + 2;
            const char *q = name;
            if (!is_name_start(*q)) {
                perr(err, errlen, NULL, lineno, "$/ 后面要跟变量名");
                return -EINVAL;
            }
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
            continue;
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

/* 一次展开后按空白切成词。返回词数，负数 = 出错。
 * dinit 的 $/NAME 就是这个意思：变量值里的空白当分隔符，撑成多个参数。 */
static int split_words(const char *src, const char *arg, char storage[][128],
                       int base, int cap, char *err, size_t errlen, int lineno)
{
    char tmp[1024];
    if (expand_into(src, tmp, sizeof tmp, arg, 1, err, errlen, lineno) < 0) return -EINVAL;

    int n = 0;
    for (const char *p = tmp; *p; ) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        const char *e = p;
        while (*e && *e != ' ' && *e != '\t') e++;
        const size_t len = (size_t)(e - p);
        if (cap > 0) {
            if (base + n >= cap) {
                perr(err, errlen, NULL, lineno,
                     "命令行参数超过 %d 项（$/NAME 展开出来的词也算）", cap);
                return -EINVAL;
            }
            if (len + 1 > sizeof storage[0]) {
                perr(err, errlen, NULL, lineno, "参数超过 %zu 字节", sizeof storage[0] - 1);
                return -EINVAL;
            }
            memcpy(storage[base + n], p, len);
            storage[base + n][len] = '\0';
        }
        n++;
        p = e;
    }
    return n;
}

int subst_argv(char storage[][128], int cap, char **argv, const char *arg,
               char *err, size_t errlen, int lineno)
{
    /* 两遍：先数总词数（$/ 可能把一项撑成好几项，容量要提前判），
     * 再从后往前写。从头写会踩掉还没读到的 argv[i+1] —— storage 和
     * argv 指向的是同一片内存。 */
    int total = 0;
    for (int i = 0; argv[i]; i++) {
        if (strstr(argv[i], "$/")) {
            const int w = split_words(argv[i], arg, storage, 0, 0, err, errlen, lineno);
            if (w < 0) return -EINVAL;
            total += w;
        } else {
            total++;
        }
    }
    if (total > cap) {
        perr(err, errlen, NULL, lineno,
             "命令行参数超过 %d 项（$/NAME 展开出来的词也算）", cap);
        return -EINVAL;
    }

    int nargs = 0;
    while (argv[nargs]) nargs++;

    int pos = total;
    for (int i = nargs - 1; i >= 0; i--) {
        if (strstr(argv[i], "$/")) {
            int w = split_words(argv[i], arg, storage, 0, 0, err, errlen, lineno);
            if (w < 0) return -EINVAL;
            pos -= w;
            if (split_words(argv[i], arg, storage, pos, cap, err, errlen, lineno) != w)
                return -EINVAL;
        } else {
            char tmp[1024];
            if (expand_into(argv[i], tmp, sizeof tmp, arg, 0, err, errlen, lineno) < 0)
                return -EINVAL;
            const size_t len = strlen(tmp);
            if (len + 1 > sizeof storage[0]) {
                perr(err, errlen, NULL, lineno, "参数超过 %zu 字节", sizeof storage[0] - 1);
                return -EINVAL;
            }
            pos -= 1;
            memcpy(storage[pos], tmp, len + 1);
        }
    }
    for (int i = 0; i < total; i++) argv[i] = storage[i];
    argv[total] = NULL;
    return 0;
}

int subst_value(const char *in, char *out, size_t cap, const char *arg,
                char *err, size_t errlen, int lineno)
{
    return expand_into(in, out, cap, arg, 0, err, errlen, lineno);
}
