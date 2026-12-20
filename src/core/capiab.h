/* capabilities：dinit 的 IAB 三向量。
 *
 * dinit 用 libcap 的 cap_iab_set_proc()，这里不链接 libcap —— 它要的那几步
 * 内核都直接给了（capset / PR_CAPBSET_DROP / PR_CAP_AMBIENT），自己写反而
 * 能把顺序摊开说清楚，也省掉一个构建期依赖。
 *
 * 向量含义（capabilities(7) 的 IAB 记法）：
 *   I  inheritable  —— 能被 exec 继承下去的那一份
 *   A  ambient      —— "默认有效"，exec 后自动进 permitted+effective
 *   B  blocked       —— 从 bounding 里删掉的（不是"允许"，是把整族砍掉）
 */
#ifndef HINIT_CAPS_H
#define HINIT_CAPS_H

#include <stdint.h>
#include <stddef.h>

/* dinit 的 capabilities 值最多三组，每组 64 位。 */
typedef struct {
    uint64_t inh;   /* I */
    uint64_t amb;   /* A */
    uint64_t blk;   /* B */
    int      set;   /* 0 = 没配：一个字都不动 */
} caps_iab_t;

/* 解析一条 capabilities 值。text 是逗号/空白分隔的 IAB 记法：
 *   ^cap  加到 I 和 A（这是"给非特权进程一个能力"的写法）
 *   %cap  只加到 A
 *   !cap  加到 B
 *   cap   只加到 I
 * 名字带不带 CAP_ 前缀都认，大小写不敏感。`all` 表示当前向量全部 64 位。
 * plus 非 0 时按 dinit 的 `+=` 语义并进 iab（而不是覆盖）。
 * 返回 0 成功，负 errno 失败且 err 里带原因。 */
int caps_parse(const char *text, caps_iab_t *iab, int plus, char *err, size_t errlen);

/* 在子进程里落地：砍 bounding、设 inheritable、抬 ambient。返回 0 或 errno。
 * 必须在降权之前调用 —— 三步都要 CAP_SETPCAP。 */
int caps_apply(const caps_iab_t *iab);

/* 名字 → 位号，认不出来返回 -1。测试和报错信息都要用。 */
int caps_bit(const char *name);

/* securebits：capabilities 的配套（dinit 的 `securebits` 键）。
 *
 * 内核不给读回接口，所以这个键没法像 IAB 那样从 /proc 验真值 —— 只能说
 * "设成了什么"。它的效果要通过行为看：noroot 之后 root exec 一个新程序，
 * 新程序不再因为 uid 0 拿到能力（CapEff 是 0）。 */
typedef struct {
    unsigned bits;   /* SECBIT_* 的位或 */
    int      set;
} secbits_t;

/* 空白分隔的 flag 名：keep-caps / no-setuid-fixup / noroot，
 * 每个都可加 -locked 后缀。plus 非 0 时并进已有位（`+=` 语义）。 */
int secbits_parse(const char *text, secbits_t *sb, int plus, char *err, size_t errlen);

/* prctl(PR_SET_SECUREBITS)。非 root 只能设未锁定的那几位 —— 锁定位要
 * CAP_SETPCAP，所以不提前拦，交给内核报 EPERM。 */
int secbits_apply(const secbits_t *sb);

#endif
