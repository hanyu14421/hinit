/* socket 所有权：只有自己 bind 出来的路径才允许删。
 * 和 test_config 分开是因为那边已经到 1300 行上限了，而且这两件事
 * 的依赖面完全不同 —— 这里只碰文件系统和 sock.c，不碰配置解析。 */
#include "svc/svcdef.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static int fails = 0, checks = 0;

#define OK(c) do {                                                          \
    checks++;                                                               \
    if (!(c)) { printf("FAIL  %s:%d  %s\n", __FILE__, __LINE__, #c); fails++; } \
} while (0)

/* socket 的所有权：只有自己 bind 出来的路径才允许删。
 * 这三条钉的是同一个事故：配置了一个被别的东西占着的 socket-listen，
 * hinit 报"失败，服务不启动"，然后在退出时把那个路径删了 ——
 * 别人的 socket 入口、或者用户的普通文件，就这么没了。 */
static void t_sock_own(void)
{
    char dir[] = "/tmp/hinit-sock-XXXXXX";
    if (!mkdtemp(dir)) { printf("SKIP  mkdtemp 失败\n"); return; }

    static service_t s;
    char path[300];
    snprintf(path, sizeof path, "%s/x.sock", dir);

    /* 1) 空路径：bind 成功，所有权建立，close 后路径消失 */
    memset(&s, 0, sizeof s);
    s.sock_fd = -1; s.sock_mode = 0666;
    s.sock_uid = (uid_t)-1; s.sock_gid = (gid_t)-1;
    s.sock_path = path;
    OK(sock_open(&s) == 0);
    OK(s.sock_owned == 1);
    OK(s.sock_fd >= 0);
    struct stat st;
    OK(stat(path, &st) == 0 && S_ISSOCK(st.st_mode));
    sock_close(&s);
    OK(s.sock_owned == 0);
    OK(stat(path, &st) < 0 && errno == ENOENT);    /* 自己的，删掉是对的 */

    /* 2) 别人的 socket 正在监听：开不出来，而且 close 不许碰它 */
    int other = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path, path, strlen(path));
    OK(bind(other, (struct sockaddr *)&a, sizeof a) == 0);
    OK(listen(other, 4) == 0);

    memset(&s, 0, sizeof s);
    s.sock_fd = -1; s.sock_mode = 0666;
    s.sock_uid = (uid_t)-1; s.sock_gid = (gid_t)-1;
    s.sock_path = path;
    OK(sock_open(&s) == -EADDRINUSE);
    OK(s.sock_owned == 0);
    sock_close(&s);
    OK(stat(path, &st) == 0 && S_ISSOCK(st.st_mode));   /* 还在 */
    close(other);
    OK(unlink(path) == 0);

    /* 3) 路径上是普通文件：开不出来，也不许删 */
    FILE *f = fopen(path, "w");
    if (f) { fputs("keep-me", f); fclose(f); }
    memset(&s, 0, sizeof s);
    s.sock_fd = -1; s.sock_mode = 0666;
    s.sock_uid = (uid_t)-1; s.sock_gid = (gid_t)-1;
    s.sock_path = path;
    OK(sock_open(&s) == -EEXIST);
    OK(s.sock_owned == 0);
    sock_close(&s);
    OK(stat(path, &st) == 0 && S_ISREG(st.st_mode));
    char buf[32] = "";
    f = fopen(path, "r");
    if (f) { if (!fgets(buf, sizeof buf, f)) buf[0] = 0; fclose(f); }
    OK(strcmp(buf, "keep-me") == 0);

    char cmd[300];
    snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
    if (system(cmd) != 0) printf("SKIP  清理失败\n");
}


int main(void)
{
    t_sock_own();
    printf("sock: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
