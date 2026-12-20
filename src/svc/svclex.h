#ifndef SVCLASS_H
#define SVCLASS_H
#include "core/ext.h"
#include "svc/svcdef.h"
#include <stddef.h>

/* 词法层。全部是纯函数，不碰文件和服务。
 * 前缀 lex_ 是为了和"配置语义"一眼分开：看到 lex_ 就知道这里不会改 service_t。 */

int   lex_is_ws(char c);
char *lex_lead(char *s);              /* 跳前导空白，返回新起点 */
void  lex_rtrim(char *s);             /* 去尾部空白，原地改 */

/* 十进制无符号；空串、非数字、溢出都返回 -1。 */
int   lex_u64(const char *s, unsigned long long *out);

/* 时间长度 → 毫秒。裸数字是秒（dinit 口径），认 ms / s / m 后缀和小数。 */
int   lex_duration(const char *s, unsigned long long *out);

/* 空格分词 + 引号分组。argv 以 NULL 结尾。
 * what 只用来拼错误信息（"command 为空" / "env 为空"）。 */
int   lex_split(const char *v, char storage[][CFG_MAX_ARG_LEN], char **argv,
                const char *what, char *err, size_t errlen, int lineno);

/* 行尾注释：引号外的 '#' 起到行尾都丢掉，只有前面是行首或空白才算。 */
void  lex_strip_comment(char *line);

/* 带位置前缀的错误："fname:lineno: ..."，fname 为 NULL 时退化成 "line N:"。
 * 这样同一套解析器既能测（没有文件名）又能报"哪个文件的哪一行" ——
 * include 之后行号只在文件内有效，没有文件名就没法定位。 */
void  perr(char *err, size_t errlen, const char *fname, int lineno,
           const char *fmt, ...) PRINTF_FMT(5, 6);

/* 无值键的取值：裸写 / yes / true 是 1，no / false 是 0，别的报错。
 * 不认识的值当成 0 是最坏的失败形态 —— 一条安全配置看起来生效了，
 * 实际一个字都没做。所以这里只认这五个词，其余 -EINVAL。
 * 返回 1 / 0 / -EINVAL。 */
int svc_bool(const char *v, const char *key, const char *fname, int lineno,
             char *err, size_t errlen);

#endif
