/* console 仲裁的纯逻辑测试。
 *
 * 真 console 在这台机器上没有（容器里 /dev/console 通常不存在），所以这里
 * 用 console_reset_for_test 注入 fd，只测"谁能拿到、谁要等"这部分 ——
 * 这部分恰恰是唯一能出错的部分：I/O 是 dup2，内核替我们做。
 *
 * 判据的核心是"独占"两个字：A 占着的时候 B 必须等，且 A 释放后 B 要能
 * 立刻起来。只测"A 能拿到"等于没测。 */
#include "svc/console.h"
#include "svc/svcdef.h"

#include "svc/svccon.h"

#include <stdio.h>
#include <unistd.h>
#include <string.h>

static int fails, checks;

#define OK(c) do {                                        \
    checks++;                                             \
    if (!(c)) {                                           \
        printf("FAIL  %s:%d  %s\n", __FILE__, __LINE__, #c); \
        fails++;                                          \
    }                                                     \
} while (0)

/* name 是指针（指向 cfg 的字符串池），不是数组 —— 所以字面量直接挂着用，
 * 生命周期比 service_t 长。 */
static void boot(service_t *s, const char *name, int mode)
{
    memset(s, 0, sizeof *s);
    s->name = name;
    s->console_mode = mode;
}

int main(void)
{
    service_t a, b, c;

    /* 没有 console：独占型一律起不来，共享型也一样 —— 没有设备就没有
     * "接上去"这回事，让它起来只会得到一个写不出去的进程。 */
    console_reset_for_test(-1);
    boot(&a, "a", CON_RUNS);
    OK(console_ready(&a) == 0);
    boot(&a, "a", CON_SHARES);
    OK(console_ready(&a) == 0);
    boot(&a, "a", CON_NONE);
    OK(console_ready(&a) == 1);      /* 不碰 console 的服务不受影响 */

    /* 有 console：没人持有就随便拿 */
    console_reset_for_test(7);
    boot(&a, "a", CON_RUNS);
    boot(&b, "b", CON_RUNS);
    boot(&c, "c", CON_SHARES);
    OK(console_ready(&a) == 1);

    console_acquire(&a);
    OK(console_owner() && !strcmp(console_owner(), "a"));
    OK(console_ready(&a) == 1);      /* 自己持有，重入是幂等的 */
    OK(console_ready(&b) == 0);      /* 别人要等 */
    OK(console_ready(&c) == 1);      /* 共享型不被挡 */

    /* 释放别人的不算数：A 的收尾可能晚于 B 拿到，那时按名字比对 */
    console_release(&b);
    OK(console_ready(&b) == 0);

    console_release(&a);
    OK(console_owner() == NULL);
    OK(console_ready(&b) == 1);      /* 排队的人下一轮就能起 */

    /* shares 不占位 */
    console_acquire(&c);
    OK(console_owner() == NULL);
    OK(console_ready(&b) == 1);

    /* starts-on-console 和 runs 走同一套独占 */
    boot(&a, "a", CON_STARTS);
    console_acquire(&a);
    OK(console_ready(&b) == 0);
    console_release(&a);
    OK(console_ready(&b) == 1);

    /* 两种"放"是两个契约 —— 这是图上那个缺陷的回归。
     * 原来在"主进程退出"处无条件放，于是 bgprocess 的发射架退了、后台进程
     * 还在 tty 上，console 已经归了别人。 */
    console_reset_for_test(1);
    boot(&a, "runs", CON_RUNS);  console_acquire(&a); a.console_held = 1;
    boot(&b, "starts", CON_STARTS); console_acquire(&b); b.console_held = 1;
    console_reset_for_test(1);
    /* 先让 b 持着，测"启动完成只放 starts 那份" */
    console_acquire(&b);
    console_release_start(&b);
    OK(b.console_held == 0);
    OK(console_ready(&b) == 1);            /* 其他人立刻能起 */
    console_acquire(&a);
    console_release_start(&a);
    OK(a.console_held == 1);               /* runs 的没被放掉 */
    OK(console_ready(&b) == 0);            /* 所以别人还得等 */
    console_release_done(&a);
    OK(a.console_held == 0);
    OK(console_ready(&b) == 1);

    /* 配置期校验：有 console 键而设备打不开，必须在这里就报错。
     * 上一轮的真机现象是服务在表里躺着 down / desired up、日志一行没有 ——
     * 那比拒绝启动更难查。这台机器上没有 /dev/console，所以下面走真路径；
     * 万一哪天有了（真机 CI），跳过，不假装测过。 */
    {
        static config_t cfg;
        char err[256] = "";
        memset(&cfg, 0, sizeof cfg);
        cfg.n = 1;
        service_t *const one = &cfg.svcs[0];
        boot(one, "z", CON_RUNS);
        const int rc = svc_check_console(&cfg, err, sizeof err);
        OK(access("/dev/console", R_OK | W_OK) < 0 ? (rc < 0 && strstr(err, "console")) : 1);
        /* starts-on-console 对 process 型本身就无意义 */
        boot(one, "z", CON_STARTS);
        one->type = ST_PROCESS;
        OK(svc_check_console(&cfg, err, sizeof err) < 0);
        one->type = ST_BGPROCESS;
        OK(access("/dev/console", R_OK | W_OK) < 0
           ? svc_check_console(&cfg, err, sizeof err) < 0
           : svc_check_console(&cfg, err, sizeof err) == 0);
    }

    printf("console: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
