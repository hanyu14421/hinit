/* prim_spawn_at 的"零值"回归。
 *
 * 起因：给 spawn_opts_t 加了 rl_soft/ioprio/log_uid 之后，prim_spawn_at
 * 那份自己列的初始化没跟上，新字段落到 0。rlimit 的 0 不是"没配"，
 * 是"一个字节都不许分配" —— stop-command 里起来的 sh 当场死，
 * init 只看到"停止脚本退得很快"。症状和原因隔了三个模块。
 *
 * 判据取 data 段而不是 core：core 的默认值随环境变（容器里常常本来就是 0），
 * 拿它当基准会得到一个"永远通过"的假测试。data 的默认是无限，
 * 被写成 0 立刻就能看出来。 */
#include "core/prim.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fails, checks;

/* 起一个 /bin/sh -c，把标准输出读进 out。o 为 NULL 时走旧接口
 * prim_spawn_at —— 那正是出 bug 的那条路。 */
static int run_sh(const char *cmd, const spawn_opts_t *o, char *out, size_t cap)
{
    char *argv[] = { (char *)"/bin/sh", (char *)"-c", (char *)cmd, NULL };
    int rd = -1;
    pid_t p = 0;
    const int r = o ? prim_spawn_opts(argv, NULL, o, &rd, &p)
                    : prim_spawn_at(argv, NULL, NULL, NULL, PRIM_OUT_PIPE, &rd, &p);
    if (r < 0) return -1;

    /* 读端是非阻塞的（主循环靠 epoll 等它），这里用 poll 顶着 ——
     * 直接 read 第一次就是 EAGAIN，看起来像"子进程什么都没输出"。 */
    size_t n = 0;
    for (;;) {
        struct pollfd pfd = { .fd = rd, .events = POLLIN };
        if (poll(&pfd, 1, 3000) <= 0) break;
        char b[256];
        const ssize_t got = read(rd, b, sizeof b);
        if (got < 0) { if (errno == EAGAIN) continue; break; }
        if (got == 0) break;
        if (n + (size_t)got < cap) { memcpy(out + n, b, (size_t)got); n += (size_t)got; }
    }
    out[n] = '\0';
    close(rd);
    (void)waitpid(p, NULL, 0);
    return 0;
}

static void want(const char *cmd, const spawn_opts_t *o, const char *want_str)
{
    char buf[256] = "";
    checks++;
    if (run_sh(cmd, o, buf, sizeof buf) < 0) {
        printf("FAIL  spawn 失败: %s\n", cmd);
        fails++;
        return;
    }
    buf[strcspn(buf, "\n")] = '\0';      /* 省得每个期望值都得带换行 */
    if (strcmp(buf, want_str) != 0) {
        printf("FAIL  %s 期望 '%s'，得到 '%s'\n", cmd, want_str, buf);
        fails++;
    }
}

int main(void)
{
    /* 不配任何 rlimit 时，data 段必须是无限。旧接口把没列的字段清成 0 时，
     * 这里读出来是 "0" —— 也就是子进程连一页都 malloc 不出来。 */
    want("ulimit -d", NULL, "unlimited");

    /* 显式配了要真的配上：解析对了不等于落地了。 */
    spawn_opts_t o = spawn_opts_blank();
    o.out_mode = PRIM_OUT_PIPE;       /* blank 里是 NONE，不重定向就读不到 */
    o.rl_soft[1] = 67108864;          /* 64 MiB */
    o.rl_hard[1] = 67108864;
    want("ulimit -d", &o, "65536");   /* ulimit 按 KB 报 */

    /* core = 0 是合法配置（禁 core dump），不能因为"看起来像没配"被跳过。 */
    spawn_opts_t z = spawn_opts_blank();
    z.out_mode = PRIM_OUT_PIPE;
    z.rl_soft[0] = 0;
    z.rl_hard[0] = 0;
    want("ulimit -c", &z, "0");

    /* 僵尸不算活着。kill(pid,0) 对僵尸照样成功，而僵尸已经跑完了 ——
     * 不排掉它，pid-file 里那个 pid 死了但没人收尸时，服务会永远停在 UP。
     * 反过来也要钉住：真活着的必须判成活着，否则一个"永远返回 0"的实现
     * 也能让上面那条过。 */
    checks++;
    if (prim_pid_alive(getpid()) != 1) {
        printf("FAIL  自己这个活进程被判成了死的\n");
        fails++;
    }

    const pid_t zv = fork();
    if (zv == 0) _exit(0);
    if (zv < 0) {
        printf("FAIL  fork 失败，僵尸判据没测到\n");
        fails++;
    } else {
        /* 等它真的进 Z 状态再判。直接判测的是"刚 fork 的进程"，
         * 而且收尸之后 pid 就消失了，测不出僵尸这一档。 */
        int is_z = 0;
        for (int i = 0; i < 200 && !is_z; i++) {
            char path[32];
            char b[256];
            const int m = snprintf(path, sizeof path, "/proc/%d/stat", (int)zv);
            if (m > 0 && (size_t)m < sizeof path &&
                prim_read_file(path, b, sizeof b) > 0) {
                const char *rp = strrchr(b, ')');
                if (rp && rp[1] == ' ') is_z = (rp[2] == 'Z');
            }
            if (!is_z) {
                struct timespec ts = { .tv_sec = 0, .tv_nsec = 5000000 };
                (void)nanosleep(&ts, NULL);
            }
        }
        checks++;
        if (!is_z) {
            printf("FAIL  子进程没在 1 秒内变成僵尸，这条判据没测到\n");
            fails++;
        } else if (prim_pid_alive(zv)) {
            printf("FAIL  僵尸被判成了活着\n");
            fails++;
        }
        (void)waitpid(zv, NULL, 0);
    }

    printf("spawn: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
