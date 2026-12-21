#ifndef SVCCON_H
#define SVCCON_H
#include "svc/svcdef.h"
#include <stddef.h>

/* console 相关的键：runs-on-console / starts-on-console / shares-console /
 * unmask-intr / starts-rwfs / inittab-id / inittab-line。
 *
 * 为什么单独一个文件：这几个键和"服务是什么"无关，和"系统有没有 console"
 * 有关。它们还要跨键校验（互斥 + 只对某些 type 成立），而那个校验必须在
 * 全部文件读完、type 已知之后才能做 —— 放回解析循环里就会依赖键的顺序。 */

/* 认得的键返回 1（并已写入 s），不是这几个键返回 0，值非法返回 -1
 * （err 已填）。 */
int svc_parse_console_key(const char *k, const char *v, service_t *s,
                          const char *fname, int lineno, char *err, size_t errlen);

/* 全部文件读完之后的跨键校验。 */
int svc_check_console(const config_t *cfg, char *err, size_t errlen);

/* dinit 的 failure-conditions。 */
int svc_parse_fail_cond(const char *v, fail_cond_t *out, const char *fname, int lineno,
                        char *err, size_t errlen);

/* dinit 的 load-options。 */
int svc_parse_load_options(const char *v, service_t *s, const char *fname, int lineno,
                           char *err, size_t errlen);
int svc_prepare_load_env(config_t *cfg, int idx, char *err, size_t errlen);
void svc_append_load_env(const config_t *cfg, int idx, char **e, int *k);

/* dinit 的 `options = a b c`。已实现的照常生效（含 console 那几个）；
 * 不实现的报错，不静默忽略。返回 0 / -EINVAL。 */
int svc_apply_options(service_t *s, const char *v, const char *fname, int lineno,
                      char *err, size_t errlen);

#endif
