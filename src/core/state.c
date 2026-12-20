#include "core/state.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>

/*
 * 状态机就是这张表：20 条边，一行一条。
 *
 * 表外的一切 (态, 理由) 组合都是 -EPERM —— 不需要额外的"非法"名单，
 * 写不出来的就是不允许的。
 *
 * 和旧的 25 格矩阵比，多出来的是 STARTING→DOWN 和 UP→DOWN 这两条：
 * 旧矩阵只看起点终点，只能说"UP 不能回 DOWN"，因为分不清是"有人要它停"
 * 还是"它自己已经死了"。分得清之后，前者永远走 UP→STOPPING，
 * 后者直接落 DOWN —— 收尾（收尸）在进入这个函数之前就已经发生了。
 */
#define TRANSITIONS(X)                                    \
    X(W_START,         S_DOWN,     S_STARTING)   /* 首次 / 重试后启动 */ \
    X(W_START,         S_FAILED,   S_STARTING)                       \
    X(W_SPAWNED,       S_STARTING, S_UP)                             \
    X(W_SPAWN_FAILED,  S_STARTING, S_FAILED)                         \
    X(W_SPAWN_GAVE_UP, S_STARTING, S_DOWN)       /* 没起来过，别停在 FAILED */ \
    X(W_EXITED,        S_STARTING, S_DOWN)                           \
    X(W_EXITED,        S_UP,       S_DOWN)       /* 进程已死：收尸即收尾 */ \
    X(W_EXITED_RETRY,  S_STARTING, S_DOWN)                           \
    X(W_EXITED_RETRY,  S_UP,       S_DOWN)                           \
    X(W_EXITED_FAILED, S_STARTING, S_FAILED)                         \
    X(W_EXITED_FAILED, S_UP,       S_FAILED)                         \
    X(W_STOP,          S_DOWN,     S_DOWN)       /* 已经是 down：合法空操作 */ \
    X(W_STOP,          S_STARTING, S_STOPPING)                       \
    X(W_STOP,          S_UP,       S_STOPPING)                       \
    X(W_STOP,          S_FAILED,   S_STOPPING)   /* 失败也可能留着活着的子孙 */ \
    X(W_START,         S_STOPPING, S_STOPPING)   /* 停完要起：状态不动，意图记在 desired */ \
    X(W_STOPPED,       S_STOPPING, S_DOWN)                           \
    X(W_STOP_EXPIRED,  S_STOPPING, S_STOPPING)   /* 留在原地补 SIGKILL */ \
    X(W_START_EXPIRED, S_UP,       S_STOPPING)   /* oneshot 跑着=启动没完成：先 SIGINT 收手 */ \
    X(W_START_EXPIRED, S_STARTING, S_STOPPING)   /* scripted 启动脚本超时：同一条路 */ \
    X(W_GAVE_UP,       S_STARTING, S_DOWN)                           \
    X(W_GAVE_UP,       S_UP,       S_DOWN)                           \
    X(W_DEPS_LOST,     S_DOWN,     S_DOWN)       /* 只记原因，不改态 */ \
    X(W_DEPS_LOST,     S_UP,       S_STOPPING)   /* 硬依赖没了：跟着停 */ \
    X(W_DEPS_READY,    S_FAILED,   S_DOWN)                     \
    X(W_READY,         S_DOWN,     S_UP)         /* internal：没有进程，依赖齐了就算起来 */ \
    X(W_READY,         S_STARTING, S_UP)         /* scripted：启动脚本退出 0，这才叫就绪 */ \
    X(W_STOPPED,       S_UP,       S_DOWN)       /* internal 停：没有进程可等，一步到 DOWN */

static const struct trans {
    why_t   why;
    state_t from;
    state_t to;
} tbl[] = {
#define T(w, f, t) { w, f, t },
    TRANSITIONS(T)
#undef T
};

#define TBL_N (sizeof tbl / sizeof tbl[0])

/* 编译期先把维度钉住：加一个状态或理由忘了改表，这里先报 */
STATIC_ASSERT(S__COUNT == 5);
STATIC_ASSERT(W__COUNT == 15);
STATIC_ASSERT(F__COUNT == 6);

const char *state_name(state_t s)
{
    static const char *n[S__COUNT] = {"down", "starting", "up", "stopping", "failed"};
    return (s < S__COUNT) ? n[s] : "?";
}


const char *fail_name(fail_t f)
{
    static const char *n[F__COUNT] = {"none", "exec", "exit", "timeout",
                                      "signaled", "depfail"};
    return (f < F__COUNT) ? n[f] : "?";
}

const char *why_name(why_t w)
{
    static const char *n[W__COUNT] = {
        "start", "spawned", "spawn-failed", "spawn-gave-up",
        "exited", "exited-retry", "exited-failed",
        "stop", "stopped", "stop-expired", "start-expired", "gave-up",
        "deps-lost", "deps-ready", "ready",
    };
    return (w < W__COUNT) ? n[w] : "?";
}

int state_edge_count(void)
{
    return (int)TBL_N;
}

int state_edge(int i, why_t *why, state_t *from, state_t *to)
{
    if (i < 0 || (unsigned)i >= TBL_N) return -ERANGE;
    *why  = tbl[i].why;
    *from = tbl[i].from;
    *to   = tbl[i].to;
    return 0;
}

/* —— 以上是内省，以下是运行时核心 —— */

state_t state_next(state_t from, why_t why)
{
    if (from >= S__COUNT || why >= W__COUNT) return S_SAME;
    for (unsigned i = 0; i < TBL_N; i++)
        if (tbl[i].from == from && tbl[i].why == why)
            return tbl[i].to;
    return S_SAME;
}

/* 非法转换的次数。不是给用户看的指标，是给排查用的证据：正常情况下它
 * 永远是 0，一旦非 0，就说明状态机被一个不该存在的转换推过。 */
static unsigned g_violations;
static state_t   g_last_from;
static why_t     g_last_why;
/* 0 = 不打印。测试默认关：穷举用例会合法地走到这里 60+ 次，
 * 打印会把测试输出淹掉。产品在 svcmgr_run 里打开。 */
static int g_report;

void state_report(int on) { g_report = on; }

unsigned state_violations(void) { return g_violations; }

void state_last_violation(state_t *from, why_t *why)
{
    if (from) *from = g_last_from;
    if (why)  *why  = g_last_why;
}

int state_go(state_t *cur, why_t why)
{
    assert(cur != NULL);
    const state_t from = *cur;
    const state_t to   = state_next(from, why);

    if (to == S_SAME) {
        /* 非法转换。以前这里只有 debug 的 assert 加一句 -EPERM，而调用点
         * 多数写的是 (void)state_go(...) —— 一旦 NDEBUG，这条路径就彻底
         * 静默：状态没动，没人知道发生过什么。PID 1 里静默比崩更坏。
         *
         * 现在的行为是"留证据再崩"：先记账（计数 + 上一对），打一行人能
         * 读的 stderr，然后 assert。assert 自己只会说一句断言文本加源文件
         * 行号，崩了之后没人能从 "transition has no meaning" 反推出是哪个
         * 态、哪条理由 —— 而 PID 1 崩一次就是一次 panic，证据只有这一次
         * 机会。
         *
         * 产品的 assert 不会被 NDEBUG 删掉（meson.build 对 hinit 钉了
         * b_ndebug=false），所以这里不需要"release 下改走返回值"的分支：
         * 非法转换在产品里必然 abort，-EPERM 只对测试可见。 */
        g_violations++;
        g_last_from = from;
        g_last_why  = why;
        if (g_report)
            fprintf(stderr, "hinit: 非法转换 %s --%s--> ?（表里没有这条边）\n",
                    state_name(from), why_name(why));
        assert(!"transition has no meaning in this state");
        return -EPERM;
    }
    *cur = to;      /* 自环也走这条路：值不变，副作用由调用方补 */
    return 0;
}

void state_print_table(void)
{
    printf("transition table (%u edges):\n", (unsigned)TBL_N);
    for (unsigned i = 0; i < TBL_N; i++)
        printf("  %-14s %-9s -> %s\n",
               why_name(tbl[i].why), state_name(tbl[i].from), state_name(tbl[i].to));

    /* 不变量：写成断言，改表时不合规会在这里炸，而不是在运行期某个深夜 */
    for (unsigned i = 0; i < TBL_N; i++) {
        for (unsigned j = i + 1; j < TBL_N; j++)
            assert(!(tbl[i].from == tbl[j].from && tbl[i].why == tbl[j].why)
                   && "duplicate (state, why): 一个理由在同一个态只能有一个落点");
    }

    /* STOPPING 只有一条真出边（->DOWN），以及两个"留在原地"的自环：
     * 宽限期到（补 SIGKILL）、停止途中被要求启动（排队重启）。
     * 三条都不通向 FAILED —— 显式 stop 永不产生 FAILED，这是最不能松的一条。 */
    unsigned to_down = 0, self = 0;
    for (unsigned i = 0; i < TBL_N; i++) {
        if (tbl[i].from != S_STOPPING) continue;
        assert(tbl[i].to != S_FAILED && "STOPPING must never reach FAILED");
        if (tbl[i].to == S_STOPPING) self++;
        else if (tbl[i].to == S_DOWN) to_down++;
        else assert(!"STOPPING can only go DOWN or stay");
    }
    printf("  STOPPING: ->DOWN x%u, self x%u (expect 1 + 2)\n", to_down, self);
    assert(to_down == 1 && "STOPPING 只有一条真出边");
    assert(self == 2 && "两个合法自环：宽限期到 / 停止途中被要求启动");

    /* 可达性：DOWN 出发能到全部 5 个状态 */
    int reach[S__COUNT] = {0};
    state_t q[16]; int h = 0, t = 0;
    q[t++] = S_DOWN; reach[S_DOWN] = 1;
    while (h < t) {
        state_t u = q[h++];
        for (unsigned i = 0; i < TBL_N; i++)
            if (tbl[i].from == u && !reach[tbl[i].to]) {
                reach[tbl[i].to] = 1;
                q[t++] = tbl[i].to;
            }
    }
    for (int i = 0; i < S__COUNT; i++) {
        if (!reach[i]) printf("  UNREACHABLE: %s\n", state_name((state_t)i));
        assert(reach[i] && "state unreachable from DOWN");
    }
}
