#ifndef SVC_SUBST_H
#define SVC_SUBST_H
#include <stddef.h>

/* dinit 的变量替换（manpage VARIABLE SUBSTITUTION）。
 *
 * 认：
 *   $$            → $
 *   $NAME         → 环境变量，未定义为空
 *   ${NAME}       → 同上
 *   ${NAME:-w}    → 未定义或空时用 w
 *   ${NAME-w}     → 未定义时用 w
 *   ${NAME:+w}    → 已定义且非空时用 w
 *   ${NAME+w}     → 已定义时用 w
 *   $1 / ${1}     → 服务参数（服务名 base@arg 的 arg），没有则按未定义
 *
 * 不认（明确报错，不静默）：$/NAME —— 那是"展开后再分词"，要改 argv 的
 * 形状，属于另一层。
 *
 * 变量名字符：字母或下划线开头，之后字母/数字/下划线。未定义的变量展开成
 * 空串（dinit 口径），不是报错 —— 一份配置能不能加载，不该取决于运行环境
 * 里恰好有没有某个变量。 */
int subst_value(const char *in, char *out, size_t cap, const char *arg,
                char *err, size_t errlen, int lineno);

/* 对一个命令行参数表就地替换（dinit：先分词、后替换，所以含空格的变量值
 * 不会把参数撑成两个）。storage 是 argv 指向的那片槽。 */
int subst_argv(char storage[][128], char **argv, const char *arg,
               char *err, size_t errlen, int lineno);

#endif
