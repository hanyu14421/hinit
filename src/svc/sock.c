#include "svc/svcdef.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

/*
 * 激活 socket 的创建与销毁。
 *
 * 这个文件存在的理由和 svcdeps.c 一样：svcdef.c 装不下了，而它面对的问题
 * 是同一层的（"配置说这个服务要一个 socket，怎么做出来"）。
 *
 * 一个关键决定：socket 由 svcmgr 持有，不随服务重启重建。
 * 重建的代价不是一次系统调用，而是**排队中的连接全部丢失** ——
 * 客户端看到的是连上了又被断开，而服务什么都没做错。
 */

/* 这个路径上有没有活着的监听者。
 * 返回 1 有，0 没有（文件残留），负 = 判断不了。
 *
 * 为什么用 connect 而不是"直接 unlink 重建"：unlink 一把下去，
 * 如果那个 socket 是别的进程正在用的，删掉就等于把它的入口拔了 ——
 * 而 hinit 是 init，它删错了没人能纠正它。
 * connect 到没人监听的 unix socket 返回 ECONNREFUSED，这是唯一可靠的"死的"信号。 */
int sock_path_live(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -errno;

    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path, path, strlen(path));

    const int r = connect(fd, (struct sockaddr *)&a, sizeof a);
    const int e = errno;
    close(fd);

    if (r == 0) return 1;
    if (e == ECONNREFUSED) return 0;
    if (e == ENOENT) return 0;
    return -e;
}

int sock_open(service_t *s)
{
    if (!s->sock_path) return 0;
    /* 已经有 fd 就不重建：服务重启时这一个是承重的 */
    if (s->sock_fd >= 0) return 0;

    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    const size_t pl = strlen(s->sock_path);
    if (pl >= sizeof a.sun_path) return -ENAMETOOLONG;
    memcpy(a.sun_path, s->sock_path, pl);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -errno;

    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        const int be = errno;
        if (be == EADDRINUSE) {
            /* 路径上已经有东西。是 socket 且没人听 → 上次的残留，删掉重来；
             * 有人在听 → 那不是我们的，报错；根本不是 socket → 也报错，
             * 绝不替人删一个普通文件。 */
            struct stat st;
            if (lstat(s->sock_path, &st) == 0 && S_ISSOCK(st.st_mode)) {
                const int alive = sock_path_live(s->sock_path);
                if (alive == 1) { close(fd); return -EADDRINUSE; }
                if (alive < 0)  { close(fd); return alive; }
                if (unlink(s->sock_path) < 0) {
                    const int ue = errno;
                    close(fd);
                    return -ue;
                }
                if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
                    const int e2 = errno;
                    close(fd);
                    return -e2;
                }
            } else {
                close(fd);
                return -EEXIST;
            }
        } else {
            close(fd);
            return -be;
        }
    }

    /* backlog 给足：这个 socket 的价值就是"服务没起来时连接也能排队"，
     * 队列太浅的话高峰期客户端直接吃 ECONNREFUSED，等于没有。 */
    if (listen(fd, 128) < 0) {
        const int le = errno;
        close(fd);
        (void)unlink(s->sock_path);
        return -le;
    }

    /* 权限放在 bind 之后：bind 建出来的文件是 0777 & ~umask，
     * 中间那一小段窗口里权限是不确定的。改完再对外的顺序没法完全避免
     * （文件已经存在了），但至少不是在"下一次调度"里才算数。 */
    if (chmod(s->sock_path, (mode_t)s->sock_mode) < 0) {
        const int ce = errno;
        close(fd);
        (void)unlink(s->sock_path);
        return -ce;
    }

    if (s->sock_uid != (uid_t)-1 || s->sock_gid != (gid_t)-1) {
        if (chown(s->sock_path, s->sock_uid, s->sock_gid) < 0) {
            const int oe = errno;
            close(fd);
            (void)unlink(s->sock_path);
            return -oe;
        }
    }

    s->sock_fd    = fd;
    s->sock_owned = 1;      /* bind 成功 = 这个路径归我们，sock_close 才准删 */
    return 0;
}

void sock_close(service_t *s)
{
    if (s->sock_fd >= 0) {
        close(s->sock_fd);
        s->sock_fd = -1;
    }
    /* 删文件只在"这个路径确实是我们建的"时才做。判据不是"配了路径"——
     * 配置写了但 sock_open 失败的话，路径上可能是别人的东西：
     * 别的进程正在监听的 socket（删掉等于拔了它的入口），或者一个普通
     * 文件（比如用户拿它当锁文件）。所以只认 sock_owned。 */
    if (s->sock_owned) {
        (void)unlink(s->sock_path);
        s->sock_owned = 0;
    }
}
