/* hinitctl — hinit 的控制面客户端。
 *
 * 故意不包含任何 hinit 内部头文件：客户端和服务端之间只有 JSON 这一层契约。
 * 共享头文件会让编译器"帮你掩盖"协议不兼容 —— 结构体改了，两边都编译通过，
 * 然后运行期打架。这里链接期也互不相干，只有跑起来才知道对不对。
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_SOCK "/run/hinit.sock"
#define REQ_MAX       256
#define RESP_MAX     8192

static void usage(FILE *f, const char *argv0)
{
    fprintf(f,
        "用法: %s <命令> [参数]\n\n"
        "  status | showshm   列出所有服务\n"
        "  table               打印状态机转移表\n"
        "  reload              重新读配置目录（不重启）\n"
        "  log [-f] [name]     看统一日志；-f 持续跟读（不带名字看全部）\n"
        "  catlog <name>       看某个 log-type=buffer 服务的最近输出\n"
        "  start  <name>       启动服务\n"
        "  stop   <name>       停止服务\n"
        "  trigger <name>      推开 triggered 服务的就绪门（一次，此后一直开着）\n"
        "  reboot              重启\n"
        "  poweroff            关机并断电\n"
        "  halt                停机（不断电）\n\n"
        "socket: $HINIT_SOCK，默认 %s\n", argv0, DEFAULT_SOCK);
}

static int write_all(int fd, const char *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)w;
    }
    return 0;
}

static int talk(const char *path, const char *req, char *resp, size_t cap)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) { perror("socket"); return -1; }

    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof a.sun_path) {
        fprintf(stderr, "hinitctl: socket 路径太长: %s\n", path);
        close(fd);
        return -1;
    }
    memcpy(a.sun_path, path, strlen(path) + 1);

    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        fprintf(stderr, "hinitctl: 连不上 %s: %s\n", path, strerror(errno));
        close(fd);
        return -1;
    }

    if (write_all(fd, req, strlen(req)) < 0) {
        perror("write");
        close(fd);
        return -1;
    }

    size_t got = 0;
    for (;;) {
        ssize_t r = read(fd, resp + got, cap - 1 - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            perror("read");
            close(fd);
            return -1;
        }
        if (r == 0) break;
        got += (size_t)r;
        if (got >= cap - 1) break;
    }
    resp[got] = '\0';
    close(fd);
    return (int)got;
}

int main(int argc, char **argv)
{
    if (argc < 2) { usage(stderr, argv[0]); return 2; }

    /* -u 可以出现在任意位置：hinitctl -u status / hinitctl status -u 都行。
     * 命令一定是第一个不是 -u/--user 的参数。 */
    const char *c = NULL;
    int ci = 0;
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "-u") != 0 && strcmp(argv[i], "--user") != 0) { c = argv[i]; ci = i; break; }
    if (!c) { usage(stderr, argv[0]); return 2; }
    if (!strcmp(c, "-h") || !strcmp(c, "--help")) {
        usage(stdout, argv[0]);
        return 0;
    }

    /* log 不走 socket：它读的就是文件。systemd 那边是 journalctl 连
     * journald，我们这边没有独立进程可分，日志就是 PID 1 写的那个文件。
     * 客户端能读它的唯一理由是两边都该以 root 运行。 */
    if (!strcmp(c, "log")) {
        const char *name = NULL;
        int follow = 0;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "-f") || !strcmp(argv[i], "--follow")) follow = 1;
            else name = argv[i];
        }

        FILE *f = fopen("/run/hinit/log", "r");
        if (!f) {
            fprintf(stderr, "hinitctl: 打不开 /run/hinit/log: %s\n", strerror(errno));
            return 1;
        }
        char line[1024];
        char needle[128] = "";
        /* 匹配 " name["：只按内容 grep 会把"别的服务提到了它"也算进来。 */
        if (name) snprintf(needle, sizeof needle, " %s[", name);

        for (;;) {
            while (fgets(line, sizeof line, f))
                if (!name || strstr(line, needle))
                    fputs(line, stdout);
            fflush(stdout);
            if (!follow) break;
            /* 普通文件没有可 poll 的"有新数据"事件（永远 ready），
             * 所以跟读只能轮询。200ms 是"看着像实时"和"不烧 CPU"之间的取值 ——
             * 这是客户端，不是 PID 1，轮询在这里不是罪。 */
            clearerr(f);
            struct timespec ts = { 0, 200 * 1000 * 1000 };
            nanosleep(&ts, NULL);   /* waive:C4 客户端跟读：普通文件没有可 poll 的"有新行"事件 */
        }
        fclose(f);
        return 0;
    }

    /* -u/--user：连用户实例。路径推导必须和 user.c 一致，
     * 否则"系统实例照常工作、用户实例永远连不上"这种错会很难查。 */
    static char usersock[768];
    int as_user = 0;
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "-u") || !strcmp(argv[i], "--user")) as_user = 1;

    const char *sock = getenv("HINIT_SOCK");
    if (as_user) {
        const char *xdg = getenv("XDG_RUNTIME_DIR");
        const char *home = getenv("HOME");
        if (xdg && *xdg)      snprintf(usersock, sizeof usersock, "%s/hinit.sock", xdg);
        else if (home && *home) snprintf(usersock, sizeof usersock, "%s/.hinit.sock", home);
        else { fprintf(stderr, "hinitctl: --user 需要 XDG_RUNTIME_DIR 或 HOME\n"); return 2; }
        sock = usersock;
    }
    if (!sock || !*sock) sock = DEFAULT_SOCK;

    char req[REQ_MAX];
    if (!strcmp(c, "status") || !strcmp(c, "showshm")) {
        snprintf(req, sizeof req, "{\"cmd\":\"status\"}\n");
    } else if (!strcmp(c, "reload")) {
        snprintf(req, sizeof req, "{\"cmd\":\"reload\"}\n");
    } else if (!strcmp(c, "table")) {
        snprintf(req, sizeof req, "{\"cmd\":\"table\"}\n");
    } else if (!strcmp(c, "start") || !strcmp(c, "stop") ||
               !strcmp(c, "trigger") || !strcmp(c, "catlog")) {
        if (ci + 1 >= argc) {
            fprintf(stderr, "hinitctl: %s 需要服务名\n", c);
            return 2;
        }
        snprintf(req, sizeof req, "{\"cmd\":\"%s\",\"name\":\"%s\"}\n", c, argv[ci + 1]);
    } else if (!strcmp(c, "reboot") || !strcmp(c, "poweroff") || !strcmp(c, "halt")) {
        snprintf(req, sizeof req, "{\"cmd\":\"shutdown\",\"action\":\"%s\"}\n", c);
    } else {
        fprintf(stderr, "hinitctl: 未知命令 '%s'\n\n", c);
        usage(stderr, argv[0]);
        return 2;
    }

    char resp[RESP_MAX];
    if (talk(sock, req, resp, sizeof resp) < 0) return 1;

    /* catlog 回的是一段 JSON，但人要看的是日志本身：取出 log 字段、
     * 还原转义后直接打。仍然按 ok 决定退出码 —— 是错的命令就得让脚本看得见。 */
    if (!strcmp(c, "catlog") && strstr(resp, "\"ok\":true")) {
        if (strstr(resp, "\"truncated\":true"))
            fprintf(stderr, "hinitctl: 只显示最近一段，缓冲里更早的被覆盖了\n");
        const char *p = strstr(resp, "\"log\":\"");
        if (p) {
            for (p += 7; *p && *p != '"'; p++) {
                if (*p != '\\') { putchar(*p); continue; }
                if (!*++p) break;
                switch (*p) {
                case 'n': putchar('\n'); break;
                case 't': putchar('\t'); break;
                case 'r': putchar('\r'); break;
                case 'u': {
                    unsigned v = 0;
                    for (int k = 1; k <= 4 && p[k]; k++) {
                        const char h = p[k];
                        v = v * 16 + (unsigned)(h <= '9' ? h - '0' : (h | 32) - 'a' + 10);
                    }
                    p += 4;
                    putchar((int)(v & 0xff));
                    break;
                }
                default: putchar(*p);   /* \" 和 \\ 落这里 */
                }
            }
        }
        return 0;
    }

    fputs(resp, stdout);
    if (resp[0] && resp[strlen(resp) - 1] != '\n') fputc('\n', stdout);

    /* 退出码给脚本用：服务端说 ok 才算成功。
     * 关机的场景下连接可能先断（服务端 kill(-1) 清子进程），
     * 拿不到响应就是失败 —— 别把"没回话"当成功。 */
    return strstr(resp, "\"ok\":true") ? 0 : 1;
}
