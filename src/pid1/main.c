#include "pid1/init.h"
#include "svc/svcdef.h"
#include "pid1/svcmgr.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* 入口只有一件事：判断"我是不是 PID 1"。
 * 是 → 走 init 宿主（永不返回）；否 → 走纯服务管理器（demo / 测试 / 将来当库用）。 */
int main(int argc, char **argv)
{
    /* --user 是显式的，不靠 getpid() 猜：同一个二进制既能当 PID 1，
     * 也能在用户会话里当普通进程（dinit 的 -u 同理）。 */
    if (argc > 1 && (!strcmp(argv[1], "--user") || strcmp(argv[1], "-u") == 0))
        return user_main();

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
