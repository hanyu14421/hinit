#ifndef SVCLASS_H
#define SVCLASS_H
#include "svc/svcdef.h"
#include <stddef.h>

/* 词法层。全部是纯函数，不碰文件和服务。
 * 前缀 lex_ 是为了和"配置语义"一眼分开：看到 lex_ 就知道这里不会改 service_t。 */

int   lex_is_ws(char c);
char *lex_lead(char *s);              /* 跳前导空白，返回新起点 */
void  lex_rtrim(char *s);             /* 去尾部空白，原地改 */

/* 十进制无符号；空串、非数字、溢出都返回 -1。 */
int   lex_u64(const char *s, unsigned long long *out);

/* 时间长度 → 毫秒。裸数字是毫秒，认 ms / s / m 后缀。
 * dinit 的 stop-timeout 是秒，迁移时写 10s，别写 10。 */
int   lex_ms(const char *s, unsigned long long *out);

/* 空格分词 + 引号分组。argv 以 NULL 结尾。
 * what 只用来拼错误信息（"command 为空" / "env 为空"）。 */
int   lex_split(const char *v, char storage[][CFG_MAX_ARG_LEN], char **argv,
                const char *what, char *err, size_t errlen, int lineno);

/* 行尾注释：引号外的 '#' 起到行尾都丢掉，只有前面是行首或空白才算。 */
void  lex_strip_comment(char *line);

#endif
