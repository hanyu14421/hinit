#ifndef SVCLIM_H
#define SVCLIM_H
#include <stddef.h>


/* 资源的两个数值族：rlimit 和 ioprio。搬出来不是因为它们复杂，
 * 而是因为它们和"服务是什么"无关 —— svcdef.c 已经卡在行数上限，
 * 这里是纯值解析，放一起反而更像一件事。
 *
 * 两族共用一条规矩：负数是哨兵，0 是合法配置。
 *   rlimit：-1 = 没配，-2 = unlimited（rlim_t 里就是 RLIM_INFINITY）
 *   ioprio：-1 = 没配，0  = none 类
 * 用 0 表示"没配"会让"我要这样"和"我不管"变成同一件事。 */

/* soft[:hard]，只写一个则两者相同。 */
int svc_parse_rlim(const char *v, const char *key, long rl[2],
                   const char *fname, int lineno, char *err, size_t errlen);

/* none | idle | realtime:PRIO | best-effort:PRIO，PRIO 0..7。
 * 结果编码成 dinit/内核那套 class<<13|data。 */
int svc_parse_ioprio(const char *v, const char *key, int *out,
                     const char *fname, int lineno, char *err, size_t errlen);

#endif
