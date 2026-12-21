/* 独立 oracle：手写期望的 (态, 理由) -> 态，与 state.c 的表是两份表达。
 * 编译带 -DNDEBUG，测的是"拒绝但不改变"这一层（release 真正保留的那层）。
 *
 * 有了理由之后，"UP 能不能到 DOWN"不再是 yes/no —— 它取决于为什么。
 * 这就是这份测试和旧 25 格版本最大的区别：旧版只能断言"UP->DOWN 非法"，
 * 而那条断言本身是错的（进程自己死了就必须能落 DOWN），只是当时表达不出来。 */
#include "core/state.h"
#include <stdio.h>
#include <errno.h>

static int fails = 0, checks = 0;

#define GO(from_, why_, want_to_) do {                                        \
    state_t s_ = (from_); int r_ = state_go(&s_, (why_));                     \
    checks++;                                                                 \
    if ((want_to_) == S_SAME) {                                               \
        if (r_ != -EPERM || s_ != (from_)) {                                  \
            printf("FAIL  %-9s + %-13s : 期望无意义，得到 r=%d state=%s\n",     \
                   state_name(from_), why_name(why_), r_, state_name(s_));    \
            fails++; }                                                        \
    } else {                                                                  \
        if (r_ != 0 || s_ != (want_to_)) {                                    \
            printf("FAIL  %-9s + %-13s : 期望 %s，得到 r=%d state=%s\n",        \
                   state_name(from_), why_name(why_), state_name(want_to_),   \
                   r_, state_name(s_));                                       \
            fails++; }                                                        \
    }                                                                         \
} while (0)

/* 全表逐条 + 几条最该被拒的（边数从 state_edge_count() 取，不写死） */
static void test_edges(void)
{
    /* ---- 启动 ---- */
    GO(S_DOWN,   W_START, S_STARTING);
    GO(S_UP,     W_START, S_SAME);        /* 已经在跑 */
    GO(S_FAILED, W_START, S_STARTING);
    GO(S_STARTING, W_START, S_SAME);      /* 已经在起了 */
    GO(S_UP,     W_START, S_SAME);

    GO(S_STARTING, W_SPAWNED, S_UP);
    GO(S_DOWN,     W_SPAWNED, S_SAME);
    GO(S_UP,       W_SPAWNED, S_SAME);    /* 一个进程只能被起一次 */

    GO(S_STARTING, W_SPAWN_FAILED,  S_FAILED);
    GO(S_STARTING, W_SPAWN_GAVE_UP, S_DOWN);

    /* ---- 自己退出：这是旧矩阵唯一表达不出来的地方 ---- */
    GO(S_UP,       W_EXITED, S_DOWN);     /* 进程已死，收尸即收尾 */
    GO(S_STARTING, W_EXITED, S_DOWN);
    GO(S_UP,       W_EXITED_RETRY,  S_DOWN);
    GO(S_UP,       W_EXITED_FAILED, S_FAILED);
    GO(S_STARTING, W_EXITED_FAILED, S_FAILED);
    GO(S_DOWN,     W_EXITED, S_SAME);     /* 已经 DOWN 了，没有"退出"这回事 */
    GO(S_STOPPING, W_EXITED, S_SAME);     /* 停止中的退出走 W_STOPPED */

    /* ---- oneshot 启动超时：跑着的时候是 UP，但那个 UP 是"没起完" ---- */
    /* 启动超时先收手（SIGINT）再落 DOWN，不是直接判失败 */
    GO(S_UP,       W_START_EXPIRED, S_STOPPING);
    GO(S_STARTING, W_START_EXPIRED, S_STOPPING);
    GO(S_DOWN,     W_START_EXPIRED, S_SAME);
    GO(S_STOPPING, W_START_EXPIRED, S_SAME);
    GO(S_FAILED,   W_START_EXPIRED, S_SAME);

    GO(S_UP,     W_GAVE_UP, S_DOWN);
    GO(S_STARTING, W_GAVE_UP, S_DOWN);

    /* ---- 外部要求停止 ---- */
    GO(S_UP,       W_STOP, S_STOPPING);   /* 有进程，必须走 STOPPING */
    GO(S_STARTING, W_STOP, S_STOPPING);
    GO(S_FAILED,   W_STOP, S_STOPPING);   /* 可能还留着活着的子孙，统一走停止 */
    GO(S_DOWN,     W_STOP, S_DOWN);       /* 幂等空操作 */
    GO(S_STOPPING, W_STOP, S_SAME);       /* 已经在停了 */
    GO(S_STOPPING, W_START, S_STOPPING);  /* 停完要起：自环，意图记在 desired */

    GO(S_STOPPING, W_STOPPED, S_DOWN);
    /* internal 停：UP 直接落 DOWN，因为没有进程可等。
     * 这条是 W_STOPPED 唯一的例外，靠类型分派而不是靠表里区分 —— 表只认 (态, 理由)。 */
    GO(S_UP,       W_STOPPED, S_DOWN);
    GO(S_DOWN,     W_STOPPED, S_SAME);

    /* 宽限期到：留在 STOPPING，动作是补 SIGKILL */
    GO(S_STOPPING, W_STOP_EXPIRED, S_STOPPING);
    GO(S_UP,       W_STOP_EXPIRED, S_SAME);

    /* ---- 依赖 ---- */
    GO(S_DOWN,   W_DEPS_LOST,  S_DOWN);   /* 自环：只记原因 */
    GO(S_UP,     W_DEPS_LOST,  S_STOPPING); /* 硬依赖没了：跟着停 */
    GO(S_FAILED, W_DEPS_READY, S_DOWN);
    GO(S_DOWN,   W_DEPS_READY, S_SAME);

    /* ---- internal / scripted：两种"就绪" ---- */
    GO(S_DOWN,   W_READY, S_UP);          /* internal：依赖齐了就绪，不经过 STARTING */
    GO(S_STARTING, W_READY, S_UP);        /* scripted：启动脚本跑完了才叫就绪 */
    GO(S_UP,     W_READY, S_SAME);        /* 已经在 */
    GO(S_STOPPING, W_READY, S_SAME);
}

/* 语义级断言：比逐条边更能表达"为什么这条边不许存在" */
static void test_semantics(void)
{
    /* 1. 显式 stop 永不产生 FAILED —— 整个设计最不能松的一条。
     *    凡是 STOPPING 出发的边，落点都不能是 FAILED。 */
    for (int w = 0; w < W__COUNT; w++) {
        state_t to = state_next(S_STOPPING, (why_t)w);
        checks++;
        if (to == S_FAILED) {
            printf("FAIL  STOPPING + %s 落到了 FAILED\n", why_name((why_t)w));
            fails++;
        }
    }

    /* 2. UP->DOWN 只在"进程已经死了"时成立，外部要求停止永远不直接落 */
    checks++;
    if (state_next(S_UP, W_STOP) == S_DOWN) {
        printf("FAIL  UP + stop 直接落 DOWN：跳过了收尾动作\n");
        fails++;
    }
    checks++;
    if (state_next(S_UP, W_EXITED) != S_DOWN) {
        printf("FAIL  UP + exited 不落 DOWN：进程已经没了，状态还停在 UP\n");
        fails++;
    }

    /* 2b. internal 的 UP->DOWN 只能经 W_STOPPED，不能经 W_STOP：
     *     W_STOP 的语义是"发信号等宽限"，internal 没有信号可发。 */
    checks++;
    if (state_next(S_UP, W_STOPPED) != S_DOWN) {
        printf("FAIL  UP + stopped 不落 DOWN：internal 停不下来\n");
        fails++;
    }

    /* 3. 每个 (态, 理由) 最多一个落点：state_next 是函数，不是关系 */
    for (int f = 0; f < S__COUNT; f++)
        for (int w = 0; w < W__COUNT; w++) {
            state_t a = state_next((state_t)f, (why_t)w);
            state_t b = state_next((state_t)f, (why_t)w);
            checks++;
            if (a != b) { printf("FAIL  state_next 不是纯函数\n"); fails++; }
        }

    /* 4. 每个状态都至少有一条出边（否则进去就出不来） */
    for (int f = 0; f < S__COUNT; f++) {
        int out = 0;
        for (int w = 0; w < W__COUNT; w++)
            if (state_next((state_t)f, (why_t)w) != S_SAME) out++;
        checks++;
        if (out == 0) { printf("FAIL  %s 是死状态\n", state_name((state_t)f)); fails++; }
    }

    /* 5. 可达性：DOWN 出发能到全部 5 个状态 */
    int reach[S__COUNT] = {0};
    state_t q[16]; int h = 0, t = 0;
    q[t++] = S_DOWN; reach[S_DOWN] = 1;
    while (h < t) {
        state_t u = q[h++];
        for (int w = 0; w < W__COUNT; w++) {
            state_t to = state_next(u, (why_t)w);
            if (to != S_SAME && !reach[to]) { reach[to] = 1; q[t++] = to; }
        }
    }
    for (int i = 0; i < S__COUNT; i++) {
        checks++;
        if (!reach[i]) { printf("FAIL  %s 从 DOWN 不可达\n", state_name((state_t)i)); fails++; }
    }

    /* 6. 幂等：重复同一理由不该把状态带偏（W_STOP 在 DOWN 上就是自环） */
    state_t s = S_DOWN;
    checks++;
    if (state_go(&s, W_STOP) != 0 || s != S_DOWN) {
        printf("FAIL  stop 一个已 down 的服务不该改变状态\n");
        fails++;
    }
}

/* 穷举 S__COUNT × W__COUNT 个组合（不写死数字：加了状态或理由，这里不该过期）。这份期望表是手写的第二表达 ——
 * test_edges() 测的是"人记得的边"，这里测的是"剩下的组合必须全部被拒"。
 * 表里加了边而测试忘了加，穷举会在这里期望 S_SAME 却拿到别的落点。 */
static void test_exhaustive(void)
{
    static const struct { state_t from; why_t why; state_t to; } want[] = {
        { S_DOWN,     W_START,         S_STARTING },
        { S_FAILED,   W_START,         S_STARTING },
        { S_STOPPING, W_START,         S_STOPPING },

        { S_STARTING, W_SPAWNED,       S_UP },
        { S_STARTING, W_SPAWN_FAILED,  S_FAILED },
        { S_STARTING, W_SPAWN_GAVE_UP, S_DOWN },

        { S_STARTING, W_EXITED,        S_DOWN },
        { S_UP,       W_EXITED,        S_DOWN },

        { S_STARTING, W_EXITED_RETRY,  S_DOWN },
        { S_UP,       W_EXITED_RETRY,  S_DOWN },

        { S_STARTING, W_EXITED_FAILED, S_FAILED },
        { S_UP,       W_EXITED_FAILED, S_FAILED },

        { S_DOWN,     W_STOP,          S_DOWN },
        { S_STARTING, W_STOP,          S_STOPPING },
        { S_UP,       W_STOP,          S_STOPPING },
        { S_FAILED,   W_STOP,          S_STOPPING },

        { S_STOPPING, W_STOPPED,       S_DOWN },
        { S_STOPPING, W_STOP_EXPIRED,  S_STOPPING },

        { S_UP,       W_START_EXPIRED, S_STOPPING },
        { S_STARTING, W_START_EXPIRED, S_STOPPING },

        { S_STARTING, W_GAVE_UP,       S_DOWN },
        { S_UP,       W_GAVE_UP,       S_DOWN },

        { S_DOWN,     W_DEPS_LOST,     S_DOWN },
        { S_UP,       W_DEPS_LOST,     S_STOPPING },
        { S_FAILED,   W_DEPS_READY,    S_DOWN },

        /* internal */
        { S_DOWN,     W_READY,         S_UP },
        { S_STARTING, W_READY,         S_UP },
        { S_UP,       W_STOPPED,       S_DOWN },
    };
    const unsigned nwant = (unsigned)(sizeof want / sizeof want[0]);

    /* 手写表条数必须等于真表条数：加边忘改这里会先在这里炸，
     * 而不是留一条"表里有、测试不知道"的边。 */
    checks++;
    if ((int)nwant != state_edge_count()) {
        printf("FAIL  手写期望 %u 条，状态机 %d 条 —— 表改了，测试没跟上\n",
               nwant, state_edge_count());
        fails++;
    }

    for (int f = 0; f < S__COUNT; f++) {
        for (int w = 0; w < W__COUNT; w++) {
            state_t exp = S_SAME;
            for (unsigned k = 0; k < nwant; k++)
                if (want[k].from == (state_t)f && want[k].why == (why_t)w) {
                    exp = want[k].to;
                    break;
                }
            GO((state_t)f, (why_t)w, exp);
        }
    }
}

/* 遍历接口不能和查表接口撒谎：state_edge(i) 说的一条边，
 * state_next 必须给出同一个落点。 */
static void test_edge_api(void)
{
    checks++;
    if (state_edge_count() <= 0) { printf("FAIL  edge_count 非法\n"); fails++; }

    for (int i = 0; i < state_edge_count(); i++) {
        why_t w; state_t f, t;
        checks++;
        if (state_edge(i, &w, &f, &t) != 0 || state_next(f, w) != t) {
            printf("FAIL  edge(%d) 与 state_next 不一致\n", i);
            fails++;
        }
    }

    /* 非法转换必须留痕。S_UP 下没有 W_START 这条边，而调用点大量写成
     * (void)state_go(...)，返回值被丢掉 —— 如果 state_go 自己也不记，
     * NDEBUG 之后就完全静默了。这里同时验三件事：拒绝、状态没动、计数 +1。 */
    {
        const unsigned before = state_violations();
        state_t st = S_UP;
        checks++;
        if (state_go(&st, W_START) != -EPERM) { printf("FAIL  S_UP+W_START 应 -EPERM\n"); fails++; }
        checks++;
        if (st != S_UP) { printf("FAIL  非法转换不得改状态\n"); fails++; }
        checks++;
        if (state_violations() != before + 1) { printf("FAIL  非法转换未计数\n"); fails++; }
    }

    why_t w; state_t f, t;
    checks++;
    if (state_edge(-1, &w, &f, &t) != -ERANGE) { printf("FAIL  edge(-1) 应 -ERANGE\n"); fails++; }
    checks++;
    if (state_edge(state_edge_count(), &w, &f, &t) != -ERANGE) {
        printf("FAIL  edge(n) 应 -ERANGE\n"); fails++;
    }
}

int main(void)
{
    test_edges();
    test_exhaustive();
    test_edge_api();
    test_semantics();
    state_print_table();
    printf("\n%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
