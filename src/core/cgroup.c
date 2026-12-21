#include "core/cgroup.h"
#include "core/parse.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/*
 * 只做"关进笼子"，不做配额。
 *
 * 写路径上的错误码全部原样透传（-errno），把"为什么失败"留给调用方决定：
 * 这里分不清"没有 cgroup2 文件系统"和"目录被占"，而调用方分得清 ——
 * 前者该降级继续跑，后者该等。
 */

static int path_of(char *dst, size_t cap, const char *dir, const char *file)
{
    int n = snprintf(dst, cap, "%s/%s", dir, file);
    if (n < 0 || (size_t)n >= cap) return -ENAMETOOLONG;
    return 0;
}

static int write_file(const char *dir, const char *file, const char *val)
{
    char p[CG_PATH_MAX + 32];
    int r = path_of(p, sizeof p, dir, file);
    if (r < 0) return r;

    int fd = open(p, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -errno;

    ssize_t w = write(fd, val, strlen(val));
    const int e = errno;
    close(fd);
    return (w < 0) ? -e : 0;
}

static int read_file(const char *dir, const char *file, char *buf, size_t cap)
{
    char p[CG_PATH_MAX + 32];
    int r = path_of(p, sizeof p, dir, file);
    if (r < 0) return r;

    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -errno;

    ssize_t n = read(fd, buf, cap - 1);
    const int e = errno;
    close(fd);
    if (n < 0) return -e;
    buf[n] = '\0';
    return (int)n;
}

int cgroup_procs_path(char *dst, size_t cap, const char *dir)
{
    return path_of(dst, cap, dir, "cgroup.procs");
}

int cgroup_attach(const char *path, pid_t pid)
{
    char b[24];
    int n = snprintf(b, sizeof b, "%d", (int)pid);
    if (n < 0 || (size_t)n >= sizeof b) return -EINVAL;
    return write_file(path, "cgroup.procs", b);
}

int cgroup_kill(const char *path)
{
    return write_file(path, "cgroup.kill", "1");
}

int cgroup_kill_all(const char *path)
{
    /* 能用就用。cgroup.kill 是原子的：它写进内核的那一刻，笼子里
     * 所有任务都在 kill 名单上，包括正在 fork 的那个。 */
    if (cgroup_kill(path) == 0) return 0;

    /* 退回逐个杀。read_file 的缓冲区装得下约 600 个 pid，超出的部分
     * 下一轮再读 —— 反正每一轮都在减少。 */
    char buf[4096];
    for (int round = 0; round < 16; round++) {
        int n = read_file(path, "cgroup.procs", buf, sizeof buf);
        if (n < 0) return n;
        if (n == 0) return 0;

        int sent = 0;
        char *p = buf, *end = buf + n;
        while (p < end) {
            char *nl = memchr(p, '\n', (size_t)(end - p));
            if (!nl) break;
            *nl = '\0';
            unsigned long v = 0;
            if (parse_uint(p, 0x7fffffffUL, &v) == 0 && v > 0) {
                if (kill((pid_t)v, SIGKILL) == 0) sent++;
            }
            p = nl + 1;
        }
        /* 一个都没发出去：要么全被拒（EPERM），要么刚读完就都退出了。
         * 再转一轮也是同样结果，交给末尾的 count 去报。 */
        if (!sent) break;
    }
    return cgroup_count(path);
}

int cgroup_count(const char *path)
{
    char buf[2048];
    int n = read_file(path, "cgroup.procs", buf, sizeof buf);
    if (n < 0) return n;

    /* 一个 pid 一行。缓冲区可能截断（200+ 进程），但我们只关心 == 0，
     * 截断只会让计数偏小，而偏小的方向恰好不会误判"空"。 */
    int cnt = 0;
    for (int i = 0; i < n; i++)
        if (buf[i] == '\n') cnt++;
    return cnt;
}

int cgroup_remove(const char *path)
{
    if (rmdir(path) < 0) return -errno;
    return 0;
}

int cgroup_probe(void)
{
    static int cached = -1;
    if (cached >= 0) return cached;
    cached = 0;

    /* 不只看目录在不在：/sys/fs/cgroup 可以是 ro 挂载，也可以是空壳。
     * 真建一个再删，是唯一能证明"这里能写"的办法。 */
    char dir[64], procs[128];
    (void)snprintf(dir, sizeof dir, "%s/hinit-probe", CG_ROOT);
    if (mkdir(dir, 0755) < 0 && errno != EEXIST) return 0;
    (void)snprintf(procs, sizeof procs, "%s/cgroup.procs", dir);
    int fd = open(procs, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) { close(fd); cached = 1; }
    (void)rmdir(dir);
    return cached;
}

static char g_base[256];

const char *cgroup_base(void)
{
    return g_base[0] ? g_base : CG_SLICE;
}

int cgroup_set_base(const char *base)
{
    if (!base) { g_base[0] = '\0'; return 0; }
    if (strlen(base) >= sizeof g_base - 1) return -ENAMETOOLONG;
    snprintf(g_base, sizeof g_base, "%s", base);
    return 0;
}

/* 用户实例的 cgroup 根：把自己所在的那个 cgroup 当父目录。
 *
 * /proc/self/cgroup 里 cgroup2 那一行长这样：
 *     0::/user.slice/user-1000.slice/session-2.scope
 * 拼成 /sys/fs/cgroup + 那一段 + /hinit-user。
 *
 * 只认 "0::" 开头的那行 —— v1 的层级表长得完全不一样，认错了会拼出一个
 * 不存在的路径，而那个错误会以 ENOENT 的形式出现在每个服务的启动日志里。
 * 写不进去不算错：调用方会退回进程组。 */
int cgroup_base_from_self(char *out, size_t cap)
{
    FILE *f = fopen("/proc/self/cgroup", "re");
    if (!f) return -errno;

    char line[512];
    const char *rel = NULL;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "0::", 3) == 0) { rel = line + 3; break; }
    }
    fclose(f);
    if (!rel) return -ENOENT;

    size_t l = strcspn(rel, "\n");
    if (l > 0 && rel[l - 1] == '\n') l--;
    /* 根 cgroup：路径是 "/"，拼出来会是 /sys/fs/cgroup//hinit-user */
    const char *tail = (l == 0 || (l == 1 && rel[0] == '/')) ? "" : rel;
    int n = snprintf(out, cap, "%s%.*s/hinit-user", CG_ROOT, (int)l, tail);
    if (n < 0 || (size_t)n >= cap) return -ENAMETOOLONG;
    return 0;
}

static void enable_ctrl(const char *dir)
{
    char p[CG_PATH_MAX + 32];
    if (path_of(p, sizeof p, dir, "cgroup.subtree_control") < 0) return;

    int fd = open(p, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    /* 已经开过的再写一次也是成功的（内核按"设置"处理），失败也不报：
     * 门打不开的后果会在 probe 里如实暴露成"没有 pids.max"。 */
    ssize_t w = write(fd, "+pids +cpu", 10);
    (void)w;
    int e = errno;
    (void)e;
    close(fd);
}

void cgroup_enable_limits(const char *path)
{
    if (!path || !*path) return;

    enable_ctrl(CG_ROOT);          /* root → slice */
    char par[CG_PATH_MAX];
    snprintf(par, sizeof par, "%s", path);
    char *slash = strrchr(par, '/');
    if (slash && slash != par) {
        *slash = '\0';
        enable_ctrl(par);          /* slice → 服务的笼子 */
    }
}

int cgroup_limits_probe(const char *path)
{
    char p[CG_PATH_MAX + 32];
    int mask = 0;

    if (path_of(p, sizeof p, path, "pids.max") == 0 && access(p, W_OK) == 0)
        mask |= 1;
    if (path_of(p, sizeof p, path, "cpu.max") == 0 && access(p, W_OK) == 0)
        mask |= 2;
    return mask;
}

int cgroup_set_pids(const char *path, unsigned long max)
{
    char p[CG_PATH_MAX + 32];
    if (path_of(p, sizeof p, path, "pids.max") < 0) return -ENAMETOOLONG;
    if (access(p, W_OK) < 0) return -ENOTSUP;   /* 内核没编 CONFIG_CGROUP_PIDS */

    char v[32];
    snprintf(v, sizeof v, "%lu", max);
    return write_file(path, "pids.max", v);
}

int cgroup_set_cpu(const char *path, double cores)
{
    char p[CG_PATH_MAX + 32];
    if (path_of(p, sizeof p, path, "cpu.max") < 0) return -ENAMETOOLONG;
    if (access(p, W_OK) < 0) return -ENOTSUP;   /* 内核没编 CONFIG_CFS_BANDWIDTH */

    /* cpu.max 的格式是 "<quota> <period>"，period 默认 100000us。
     * quota 是每 period 能用多少微秒：0.5 核 = 50000/100000。
     * 不写 "max 100000"（不限）—— 那是调用方不该走到这里的值。 */
    if (cores <= 0) return -EINVAL;
    unsigned long quota = (unsigned long)(cores * 100000.0 + 0.5);
    if (quota < 1000) quota = 1000;      /* 内核的下限是 1000us，写更小的会被 EINVAL */
    char v[48];
    snprintf(v, sizeof v, "%lu 100000", quota);
    return write_file(path, "cpu.max", v);
}

int cgroup_open(char *path, size_t cap, const char *name)
{
    if (!path || !name || cap < CG_PATH_MAX) return -EINVAL;

    /* slice 目录：所有服务的父，方便将来整体清理 / 统计 */
    const char *base = cgroup_base();
    if (mkdir(base, 0755) < 0 && errno != EEXIST)
        return -errno;

    int n = snprintf(path, cap, "%s/%s", base, name);
    if (n < 0 || (size_t)n >= cap) return -ENAMETOOLONG;

    if (mkdir(path, 0755) == 0)
        return 0;
    if (errno != EEXIST)
        return -errno;

    /* 目录已存在 = 上次崩溃留下的。必须先清空再复用：
     * 带着旧成员启动，新服务的 pid 会和上辈子的进程躺在同一个 cgroup 里，
     * 那时"停这个服务"会连带杀掉不认识的东西。 */
    int r = cgroup_kill(path);
    if (r < 0 && r != -ENOENT) return r;

    /* kill 是同步投递，进程真正退出还要一会儿。有界等一下 ——
     * 这是启动路径，不是事件循环，阻塞可接受（同 stop_all 的处理）。 */
    for (int i = 0; i < 100; i++) {
        int c = cgroup_count(path);
        if (c == 0) break;
        if (c < 0) return c;
        struct timespec ts = { 0, 10 * 1000000L };
        nanosleep(&ts, NULL);   /* waive:C4 启动清理：有 1s 上限，不在事件循环内 */
    }

    if (rmdir(path) < 0 && errno != ENOENT) return -errno;
    if (mkdir(path, 0755) < 0) return -errno;
    return 0;
}

int cgroup_open_shared(char *path, size_t cap, const char *name)
{
    if (!path || !name || cap < CG_PATH_MAX) return -EINVAL;

    const char *base = cgroup_base();
    if (mkdir(base, 0755) < 0 && errno != EEXIST)
        return -errno;

    const int n = snprintf(path, cap, "%s/%s", base, name);
    if (n < 0 || (size_t)n >= cap) return -ENAMETOOLONG;

    /* 存在就复用，一个人都不动。这里不做 cgroup_open 那套"清空重建"：
     * 共享笼子里的成员不归我们管，替别人杀进程是最坏的一种"顺手"。 */
    if (mkdir(path, 0755) < 0 && errno != EEXIST)
        return -errno;
    return 0;
}
