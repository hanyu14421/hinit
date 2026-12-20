#include "pid1/init.h"
#include "svc/svcdef.h"
#include "pid1/svcmgr.h"
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

/* 入口只有一件事：判断"我是不是 PID 1"。
 * 是 → 走 init 宿主（永不返回）；否 → 走纯服务管理器（demo / 测试 / 将来当库用）。 */
int main(int argc, char **argv)
{
    /* SIGPIPE 在这里就忽略掉，覆盖全部三条入口（--user / PID 1 / demo）。
     *
     * PID 1 本来就靠内核的 SIGNAL_UNKILLABLE 兜着（kernel/fork.c:2541，
     * sig_task_ignored 直接把 SIG_DFL 的 SIGPIPE 吃掉），不需要这一行。
     * 但 --user 不是 PID 1：stdout/stderr 就是那个终端，终端一关，任何一次
     * fprintf 都是 EPIPE + SIGPIPE 默认动作 = 当场没了，服务一个都没停。
     *
     * 不会污染服务：prim.c 在 exec 之前把 SIGPIPE 在内的六个复位成 SIG_DFL
     * （SIG_IGN 跨 exec 是保留的，不复位就等于把 init 的选择强加给每个服务）。
     * 上面第 6 条集成测试验的就是服务那边确实是默认处置。 */
    (void)signal(SIGPIPE, SIG_IGN);

    /* --user 是显式的，不靠 getpid() 猜：同一个二进制既能当 PID 1，
     * 也能在用户会话里当普通进程（dinit 的 -u 同理）。 */
    const int want_user =
        argc > 1 && (!strcmp(argv[1], "--user") || strcmp(argv[1], "-u") == 0);
    /* --container：有文件系统隔离、但没有 pid namespace 的环境（chroot），
     * 里面不存在 1 号进程，所以 hinit 不可能是 child_reaper。给它一个显式
     * 入口，而不是让它去猜 —— 猜错的代价是 prim_kill(-1) 杀掉宿主全部进程。 */
    const int want_container = argc > 1 && !strcmp(argv[1], "--container");

    /* 这两个入口的身份前提都是"我不是这个 pid namespace 的 child_reaper"。
     * 真 PID 1 传它们，等于用非 init 入口绕开 init 入口的 /proc 检查 ——
     * 那项检查存在的理由，正是"在不可信的 /proc 上别做关机流程"。
     * 明确拒绝，不静默降级成普通服务管理器。 */
    if ((want_user || want_container) && getpid() == 1) {
        fprintf(stderr,
                "[hinit] fatal: getpid()==1 却要求 %s —— PID 1 必须走 init 入口，"
                "不能用非 init 入口绕过 /proc 检查\n",
                want_user ? "--user" : "--container");
        return 2;
    }
    if (want_user) return user_main();
    if (want_container) return container_main();

    /* getpid()==1 却读不出自洽的 /proc：正常的 PID 1 不可能这样。
     * 说明 /proc 被换掉了，这时 namespace、cgroup 全是假信息，宁可不当这个
     * init —— 在假 /proc 上做关机流程，prim_kill(-1) 打中的是谁完全不可知。 */
    if (getpid() == 1 && !proc_is_trustworthy()) {
        fprintf(stderr, "[hinit] fatal: getpid()==1 但 /proc 不可信（%s），拒绝当 PID 1\n",
                proc_untrusted_reason());
        /* 最常见的成因：unshare --pid --fork 进了新 pid namespace，却没带
         * --mount-proc。/proc 还是宿主那一份 —— 里面的 /proc/self 指向宿主
         * 侧的 pid，跟这里的 1 对不上。那种情况下 hinit 看到的每个服务 pid
         * 都是宿主 pid，kill(-1) 打中的也是宿主进程，所以只能拒绝。 */
        fprintf(stderr, "[hinit] hint: 用 unshare --pid 进来的话，检查是否漏了 --mount-proc\n");
        return 1;
    }
    if (getpid() == 1)
        return init_main();

    unsigned demo = 0;
    if (argc > 2 && strcmp(argv[1], "--demo") == 0)
        demo = (unsigned)atoi(argv[2]);

    int n = 0;
    service_t *svcs = services_builtin(&n);

    svcmgr_t m = { .svcs = svcs, .n = n, .demo_sec = demo };
    return svcmgr_run(&m) == SVCMGR_ERROR ? 1 : 0;
}
