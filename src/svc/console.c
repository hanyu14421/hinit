#include "svc/console.h"

#include <fcntl.h>
#include <string.h>
#include <unistd.h>

/* 单例。dinit 也是单例：一个 console，一个持有者。 */
static int         c_fd = -1;
static const char *c_owner = NULL;

void console_init(void)
{
    if (c_fd >= 0) return;
    /* O_NOCTTY 是承重的：以 PID 1 身份打开一个 tty 并让它成为控制终端，
     * 之后这个 tty 上拔线（SIGHUP）会打到 init 自己 —— init 被自己的
     * console 挂断信号打死，整机就停了。dinit 同样是 NOCTTY 打开的。
     *
     * O_NONBLOCK 也对：console 是一个可能没人读的 tty，打开时不带它，
     * 某些驱动会在 open 里等 carrier。 */
    c_fd = open("/dev/console", O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (c_fd < 0) return;
    /* 非阻塞是给 open 用的，读写要回阻塞：服务在 console 上等输入
     * 是正常行为，非阻塞会让 read 立刻 EAGAIN，getty 直接空转。 */
    (void)fcntl(c_fd, F_SETFL, 0);
}

void console_reset_for_test(int fd)
{
    c_fd = fd;
    c_owner = NULL;
}

int console_fd(void) { return c_fd; }

const char *console_owner(void) { return c_owner; }

int console_ready(const service_t *s)
{
    switch (s->console_mode) {
    case CON_RUNS:
    case CON_STARTS:
        /* 独占型：已经有人在用就等。不是失败，是排队 —— settle 掉了的
         * 服务才会走到这里，它只是"现在还不能起"。 */
        if (c_fd < 0) return 0;
        return c_owner == NULL || !strcmp(c_owner, s->name);
    case CON_SHARES:
        /* 共享型不被挡，也不挡人。文档原话：它既不会延迟别人的启动，
         * 也不会因为别人正占用而被延迟。 */
        return c_fd >= 0;
    default:
        return 1;
    }
}

void console_acquire(service_t *s)
{
    if (s->console_mode == CON_RUNS || s->console_mode == CON_STARTS) {
        c_owner = s->name;
        /* 拿到手了，下次再排队还得能说一声 */
        s->console_warned = 0;
    }
}

void console_release(const service_t *s)
{
    /* 只放自己那份。名字比对不是防御性编程 —— 服务 A 的 console 已经被
     * 转移给 B（A 先停、B 后起）时，A 的收尾还会走到这里一次。 */
    if (c_owner && !strcmp(c_owner, s->name)) c_owner = NULL;
}

void console_release_start(service_t *s)
{
    /* 启动完成只放 starts 那份。scripts 的启动脚本退出、bgprocess 的主进程
     * 退出，都是"服务刚开始"而不是"服务结束"。 */
    if (s->console_held && s->console_mode == CON_STARTS) {
        console_release(s);
        s->console_held = 0;
    }
}

void console_release_done(service_t *s)
{
    /* 服务结束：两种模式都还回去，否则排队的服务会一直等一个死掉的持有者。 */
    if (s->console_held) {
        console_release(s);
        s->console_held = 0;
    }
}
