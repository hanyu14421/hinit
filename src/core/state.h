#ifndef STATE_H
#define STATE_H
#include "core/ext.h"
#include <stdint.h>
#include <stdbool.h>

/* 五态：唯一维度。desired / deps_ok / backoff_ok 都是外部条件，不进表。 */
typedef enum {
    S_DOWN = 0,
    S_STARTING,
    S_UP,
    S_STOPPING,
    S_FAILED,
    S__COUNT
} state_t;

typedef enum { D_DOWN = 0, D_UP, D__COUNT } desired_t;

/* FAILED 的载荷，不是它的来源。只在 current == S_FAILED 时有意义。 */
typedef enum {
    F_NONE = 0,
    F_EXEC,      /* exec 失败 */
    F_EXIT,      /* 启动期先退 */
    F_TIMEOUT,   /* 启动超时 */
    F_SIGNALED,  /* 运行期被信号杀 */
    F_DEPFAIL,   /* 依赖失败 */
    F__COUNT
} fail_t;

/*
 * 转移理由。
 *
 * 状态机的维度是 (状态, 理由) -> 状态，不是 (状态, 状态)。
 *
 * 只写"从 A 到 B 合法"等于允许任何代码以任何借口走这条边；写上理由，
 * 才说得清"为什么这条边此刻成立"。25 格矩阵里 UP→DOWN 只有两条 ——
 * 它看不到"进程是自己死了，还是有人在要它停"，于是一律禁止，代码只好
 * 先借道 STOPPING 再落 DOWN。那一步在语义上什么都没发生，是给矩阵看的。
 */
typedef enum {
    W_START = 0,       /* 有人要求启动 */
    W_SPAWNED,         /* exec 成功 */
    W_SPAWN_FAILED,    /* exec 失败，退避重试 */
    W_SPAWN_GAVE_UP,   /* exec 失败，放弃 */
    W_EXITED,          /* 自己退出，不重启 */
    W_EXITED_RETRY,    /* 自己退出，要重启 */
    W_EXITED_FAILED,   /* 异常退出，要重试 */
    W_STOP,            /* 有人要求停止 */
    W_STOPPED,         /* 停止过程中退出 */
    W_STOP_EXPIRED,    /* 停止宽限期到 */
    W_START_EXPIRED,   /* 启动超时（oneshot 卡在"还没退"） */
    W_GAVE_UP,         /* 重启次数用尽 */
    W_DEPS_LOST,       /* 依赖放弃 */
    W_DEPS_READY,      /* 依赖恢复 */
    W_READY,           /* internal：依赖满足即就绪，没有进程要 spawn */
    W__COUNT
} why_t;

const char *state_name(state_t s);

/* 表的遍历接口：给控制面把状态机本身暴露出去用。
 * 状态机不许是"只有作者知道的黑箱"—— 运维调不动的时候，第一件事就是看表。 */
int  state_edge_count(void);
int  state_edge(int i, why_t *why, state_t *from, state_t *to);
const char *fail_name(fail_t f);
const char *why_name(why_t w);

/* (态, 理由) -> 态。S_SAME = 这个理由在这个态没有意义（表外的一切组合）。 */
#define S_SAME ((state_t)255)
state_t state_next(state_t from, why_t why);

/* 唯一写入口。0 = 已生效。
 *
 * 非法的 (当前态, 理由)：先记账（g_violations + 上一对）、打一行 stderr，
 * 然后 assert —— 也就是**产品里必然 abort**。返回值里的 -EPERM 只在定义了
 * NDEBUG 时才到达（assert 被删掉），而 meson.build 对 hinit 钉了
 * b_ndebug=false，所以它只对"拿 -DNDEBUG 穷举表"的测试有意义。
 *
 * 因此调用点应当写 (void)state_go(...)：这里没有可恢复的错误，
 * 写 if (state_go(...) < 0) return -EPERM; 是一段永远不会执行的代码，
 * 却让人以为存在恢复路径。
 *
 * 没有 state_set：状态转移必须给理由。留一个"直接设成某态"的入口，
 * 就等于把表降级成建议 —— 谁都可以绕过它，而绕过的那行代码不会报错。 */
int state_go(state_t *cur, why_t why);

/* 非法转换时是否往 stderr 打一行（带 态/理由）。默认关，产品打开。 */
void state_report(int on);

/* 非法转换累计次数。正常为 0；非 0 说明有代码在走表外的转换。 */
unsigned state_violations(void);

/* 最近一次非法转换的 (态, 理由)。用来让日志说清楚是哪一对出的问题 ——
 * 只报一个数字，排查时还要自己猜。 */
void state_last_violation(state_t *from, why_t *why);

/* 内省：把转移表本身暴露出来。只有 `hinitctl table` 和测试用。
 * 表不该是作者的黑箱 —— 服务卡住时，先确认你脑里的表和进程里的是同一张。 */
int  state_edge_count(void);
int  state_edge(int i, why_t *why, state_t *from, state_t *to);

/* 调试自检：打印转移表 + 不变量 */
void state_print_table(void);

#endif
