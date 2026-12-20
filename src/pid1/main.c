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
    if (argc > 1 && (!strcmp(argv[1], "--user") || strcmp(argv[1], "-u") == 0))
        return user_main();

    /* --container：有文件系统隔离、但没有 pid namespace 的环境（chroot），
     * 里面不存在 1 号进程，所以 hinit 不可能是 child_reaper。给它一个显式
     * 入口，而不是让它去猜 —— 猜错的代价是 prim_kill(-1) 杀掉宿主全部进程。 */
    if (argc > 1 && !strcmp(argv[1], "--container"))
        return container_main();

    /* getpid()==1 却读不出自洽的 /proc：正常的 PID 1 不可能这样。
     * 说明 /proc 被换掉了，这时 namespace、cgroup 全是假信息，宁可不当这个
     * init —— 在假 /proc 上做关机流程，prim_kill(-1) 打中的是谁完全不可知。 */
    if (getpid() == 1 && !proc_is_trustworthy()) {
        fprintf(stderr, "[hinit] fatal: getpid()==1 但 /proc 不自洽，拒绝当 PID 1\n");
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
