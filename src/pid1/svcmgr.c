#include "pid1/svcmgr.h"
#include "svc/control.h"
#include "core/prim.h"
#include "svc/reload.h"
#include "svc/sched.h"
#include <stdlib.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static uint64_t ms_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void stop_all(service_t *svcs, int n)
{
    for (int i = 0; i < n; i++) {
        const int was = svcs[i].cur;
        (void)pilot_stop(&svcs[i], ms_now());
        /* 关机路径原来全程静默 —— 服务停在 STOPPING 之后没有一行日志，
         * 事后完全看不出"关机时它到底停没停"。这里补一行，只对真正
         * 发了信号的打，没在跑的就不刷屏。 */
        if (was == S_UP || was == S_STARTING)
            svc_log(&svcs[i], "stopping (shutdown, pid=%d)", (int)svcs[i].pid);
    }

    uint64_t kill_at = ms_now() + 2000;
    for (;;) {
        pid_t p; int st;
        while (prim_reap(&p, &st) == 0) {
            service_t *s = svc_find(svcs, n, p);
            if (s) {
                s->pid = 0;
                /* pilot_stop 已经把状态推到 STOPPING；走到这里说明进程死了。
                 * 如果状态不是 STOPPING（迟到/异常的 SIGCHLD），不静默吞 ——
                 * 关机路径上"说不清发生了什么"比少了这一行日志危险。 */
                if (state_go(&s->cur, W_STOPPED) < 0)
                    fprintf(stderr, "[svcmgr] %s: 收尸时状态是 %s，不是 stopping\n",
                            s->name, state_name(s->cur));
                else
                    svc_log(s, "stopped (shutdown)");
            }
            /* 非本表进程（孤儿）在这里丢弃 —— 由上层宿主负责兜底 */
        }

        int alive = 0;
        for (int i = 0; i < n; i++)
            if (svcs[i].pid > 0) alive++;
        if (!alive) return;

        if (ms_now() >= kill_at) {
            for (int i = 0; i < n; i++)
                if (svcs[i].pid > 0) {
                    (void)prim_kill(svcs[i].pid, SIGKILL);
                    svc_log(&svcs[i], "SIGKILL (shutdown grace expired)");
                }
            kill_at = ms_now() + 1000;
        }
        struct timespec ts = { 0, 20 * 1000000 };
        nanosleep(&ts, NULL);   /* waive:C4 同上：开机清理阶段，非事件循环内 */
    }
}

static void write_all(int fd, const char *buf, size_t len)
{
    size_t done = 0;
    while (done < len) {
        ssize_t w = write(fd, buf + done, len - done);
        if (w < 0) {
            if (errno == EINTR) continue;
            /* EAGAIN = 对端不读。放弃这一条响应，而不是为它等 —— 等就是
             * 让一个不肯读的客户端决定 init 什么时候继续干活。 */
            return;
        }
        done += (size_t)w;
    }
}

/* 一条控制连接：解析 → 分派 → 渲染。
 * start/stop 不在这里改结构体，只调 desired_set（唯一写者），
 * 然后立刻协调一轮，让响应里看到的是"已经朝目标态动了"之后的状态。 */
/* ---- 统一日志 ----
 * systemd 里这是 journald：独立进程 + socket + 二进制存储 + 索引。
 * 我们只有一个进程，要的是同一个效果的最小实现 —— 所有服务的输出汇到
 * 一条时间轴上，格式对齐 journald 的 short：
 *
 *     11:45:01 tick[42]: hello
 *
 * 不存二进制：二进制日志的价值全在索引层（按字段查、按时间切片），
 * 而那需要一个独立的存储进程。PID 1 里没有那个东西，硬做出来就是一个
 * 没人会写查询的数据库。文本换来的是 grep。 */
static int logfd = -1;
/* 日志文件路径与已写字节。轮转需要知道路径（open 时才知道），
 * 所以这里存一份 —— 它只被 svcmgr_run 写一次，之后只读。 */
static char   log_path[160];
static size_t log_bytes;
static size_t log_max = 8u * 1024u * 1024u;   /* 默认 8 MiB，HINIT_LOG_MAX 覆盖 */

/* 轮转：log → log.1（覆盖上一个 .1）。
 *
 * 为什么必须有上限：/run 是 tmpfs，占内存。一个刷屏服务（每轮循环打一行）
 * 能在几十分钟里把 /run 吃满，然后整个系统所有需要写 /run 的东西开始失败 ——
 * 包括我们自己的 socket 和这个日志。日志把宿主机拖死，比丢日志糟得多。
 *
 * 为什么是"轮转"不是"截断"：截断会把超限那一刻的现场一起抹掉，
 * 事后完全看不出来发生过什么。留一份 .1，并往新文件头写一行说明。 */
static void log_rotate(void)
{
    if (logfd >= 0) { close(logfd); logfd = -1; }
    if (!log_path[0]) return;

    char old[168];
    int n = snprintf(old, sizeof old, "%s.1", log_path);
    if (n > 0 && (size_t)n < sizeof old) {
        int r2 = unlink(old);           /* 覆盖旧的 .1；不存在也无所谓 */
        (void)r2;
        r2 = rename(log_path, old);
        (void)r2;
    }

    logfd = open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    log_bytes = 0;
    if (logfd < 0) {
        fprintf(stderr, "[svcmgr] 日志轮转后无法重开 %s，输出进 console\n", log_path);
        return;
    }

    /* 新文件第一行必须自己解释自己，否则读日志的人只会看到"从中间开始"。 */
    char note[200];
    int m = snprintf(note, sizeof note,
                     "[svcmgr] 日志超过 %zu 字节，已轮转到 %s.1\n", log_max, log_path);
    if (m > 0) {
        ssize_t w2 = write(logfd, note, (size_t)m);
        (void)w2;
        log_bytes = (size_t)m;
    }
}

static void emit_line(const service_t *s, const char *line, size_t n)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) < 0) ts.tv_sec = 0;
    struct tm tm;
    /* UTC。PID 1 启动早期没有 /etc/localtime，也没必要时区 ——
     * 日志的时间戳只用来对齐事件先后，时区让人自己换算。 */
    if (!gmtime_r(&ts.tv_sec, &tm)) return;

    char head[80];
    int hl = snprintf(head, sizeof head, "%02d:%02d:%02d %s[%d]: ",
                      tm.tm_hour, tm.tm_min, tm.tm_sec, s->name,
                      (int)s->out_owner_pid);
    if (hl < 0) return;
    if ((size_t)hl >= sizeof head) hl = (int)sizeof head - 1;

    if (logfd < 0) {
        /* 没有日志文件就退回 console —— 但必须有 return value 检查，
         * 这个项目的规矩是"忽略返回值"必须显式。 */
        int r2 = dprintf(STDERR_FILENO, "%s%.*s\n", head, (int)n, line);
        (void)r2;
        return;
    }

    struct iovec iov[3] = {
        { head,                    (size_t)hl },
        { (void *)(uintptr_t)line, n          },
        { "\n",                     1          },
    };
    /* 写之前判：写完再判会让单条超大行把文件顶穿上限。 */
    if (log_bytes + (size_t)hl + n + 1 > log_max)
        log_rotate();
    if (logfd < 0) {
        int r2 = dprintf(STDERR_FILENO, "%s%.*s\n", head, (int)n, line);
        (void)r2;
        return;
    }

    /* 单 writev：三次 write 会让并发写的两行在文件里交错成半行。 */
    ssize_t w;
    do {
        w = writev(logfd, iov, 3);
    } while (w < 0 && errno == EINTR);

    if (w >= 0) {
        log_bytes += (size_t)w;
    } else {
        /* 日志盘坏了：关掉它，后面的输出走 console。不能一边报错一边继续
         * 往一个坏 fd 里写 —— 那会把每一条服务输出都变成一次 errno。 */
        const int e = errno;
        close(logfd);
        logfd = -1;
        fprintf(stderr, "[svcmgr] 日志写入失败，后续服务输出进 console: %s\n",
                strerror(e));
    }
}

/* 读一根管道，按行切，凑满一行的才落盘（半行不写，否则重启时日志里
 * 全是半截）。返回时 fd 可能已经被关掉。 */
static void out_drain(service_t *s)
{
    for (;;) {
        if (s->out_len >= sizeof s->out_buf - 1) {   /* 超长行：截断成一行 */
            emit_line(s, s->out_buf, s->out_len);
            s->out_len = 0;
        }

        ssize_t r = read(s->out_r, s->out_buf + s->out_len,
                         sizeof s->out_buf - 1 - s->out_len);
        if (r > 0) {
            s->out_len += (size_t)r;
            for (;;) {
                char *nl = memchr(s->out_buf, '\n', s->out_len);
                if (!nl) break;
                size_t ll = (size_t)(nl - s->out_buf);
                emit_line(s, s->out_buf, ll);
                size_t rest = s->out_len - ll - 1;
                memmove(s->out_buf, nl + 1, rest);
                s->out_len = rest;
            }
            continue;
        }

        if (r == 0) {                    /* EOF：所有写端都关了 */
            if (s->out_len) emit_line(s, s->out_buf, s->out_len);
            close(s->out_r);
            s->out_r = -1;
            s->out_reg = 0;
            s->out_len = 0;
            return;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;

        close(s->out_r);                 /* 读坏了：关掉，别让它一直报 */
        s->out_r = -1;
        s->out_reg = 0;
        return;
    }
}

/* 新起来的服务把读端交上来，这里统一注册。
 * 幂等靠 out_reg：EEXIST 不是错误，但"重复 ADD 同一个 fd"是逻辑错。 */
static void out_register(int ep, service_t *svcs, int n)
{
    for (int i = 0; i < n; i++) {
        service_t *s = &svcs[i];
        if (s->out_r < 0 || s->out_reg) continue;
        struct epoll_event ev = { .events = EPOLLIN, .data.fd = s->out_r };
        if (epoll_ctl(ep, EPOLL_CTL_ADD, s->out_r, &ev) == 0)
            s->out_reg = 1;
        else if (errno != EEXIST) {
            close(s->out_r);
            s->out_r = -1;
        }
    }
}

static service_t *svc_by_out_fd(service_t *svcs, int n, int fd)
{
    for (int i = 0; i < n; i++)
        if (svcs[i].out_r == fd) return &svcs[i];
    return NULL;
}

static void ctl_serve(int cfd, svcmgr_t *m, uint64_t now, svcmgr_exit_t *exit_req)
{
    char req[256];
    ssize_t r;
    do { r = read(cfd, req, sizeof req - 1); } while (r < 0 && errno == EINTR);
    if (r <= 0) {
        /* 连接是非阻塞的，EAGAIN 的意思是"连上了，但一个字都还没发"。
         * 以前这里用的是阻塞 fd：一个只 connect、不说话的对端能把主循环
         * 永久挂在这条 read 上 —— 单线程一停，SIGCHLD、定时器、reconcile
         * 全停，整个 init 冻结。控制协议是一问一答的单行请求，一次 write
         * 就能到齐，所以"没读到"就是"这个对端不值得等"。 */
        return;
    }
    req[r] = '\0';

    char out[4096];
    ctl_req_t q;

    if (control_parse(req, &q) < 0) {
        if (control_render_err("unknown command", out, sizeof out) == 0)
            write_all(cfd, out, strlen(out));
        return;
    }

    if (q.cmd == CTL_CMD_STATUS) {
        if (control_render_status(m->svcs, m->n, out, sizeof out) == 0)
            write_all(cfd, out, strlen(out));
        return;
    }

    if (q.cmd == CTL_CMD_RELOAD) {
        if (!m->cfg) {
            snprintf(out, sizeof out,
                     "{\"ok\":false,\"error\":\"服务表不是从配置目录读来的，无法 reload\"}\n");
        } else {
            char e[220] = "";
            reload_report_t rep;
            if (svc_reload(m->cfg, m->cfg_dir, &rep, e, sizeof e) == 0) {
                if (rep.warn > 0)
                    fprintf(stderr, "[init] warn: %d 条目录依赖找不到，已忽略\n", rep.warn);
                m->svcs = m->cfg->svcs;
                m->n    = m->cfg->n;
                snprintf(out, sizeof out,
                         "{\"ok\":true,\"n\":%d,\"added\":%d,\"changed\":%d,\"removed\":%d}\n",
                         m->n, rep.added, rep.changed, rep.removed);
            if (rep.reclaimed)
                fprintf(stderr, "[svcmgr] reload: 回收 %d 个停干净的槽，剩 %d/%d\n",
                        rep.reclaimed, m->n, CFG_MAX_SERVICES);
            } else {
                snprintf(out, sizeof out, "{\"ok\":false,\"error\":\"%s\"}\n", e);
            }
        }
        write_all(cfd, out, strlen(out));
        return;
    }

    if (q.cmd == CTL_CMD_TABLE) {
        if (control_render_table(out, sizeof out) == 0)
            write_all(cfd, out, strlen(out));
        return;
    }

    if (q.cmd == CTL_CMD_SHUTDOWN && m->is_user) {
        /* 用户实例关不掉机器，也不该装作关了。明确拒绝 ——
         * 一个"看起来成功了但什么都没发生"的关机命令是最糟的答案。 */
        if (control_render_err("user instance cannot shut down the system", out, sizeof out) == 0)
            write_all(cfd, out, strlen(out));
        return;
    }

    if (q.cmd == CTL_CMD_SHUTDOWN) {
        /* 先回话再动手：调用方拿到 ok 才说明命令被接受。
         * 真正的关机在 svcmgr_run 收尾之后由 init 执行。 */
        if (control_render_shutdown(q.action, out, sizeof out) == 0)
            write_all(cfd, out, strlen(out));
        if (strcmp(q.action, "reboot") == 0)        *exit_req = SVCMGR_REBOOT;
        else if (strcmp(q.action, "poweroff") == 0) *exit_req = SVCMGR_POWEROFF;
        else                                        *exit_req = SVCMGR_HALT;
        return;
    }

    if (q.cmd == CTL_CMD_TRIGGER) {
        /* 推开就绪门。"triggered" 是粘性的：推开之后不再关上 ——
         * dinit 的 is_triggered 也一样，停掉再起不用重新 trigger。
         * 非 triggered 服务收到 trigger：明确拒绝，不当成 start 的别名。 */
        service_t *t = svc_find_by_name(m->svcs, m->n, q.name);
        if (!t) {
            if (control_render_err("no such service", out, sizeof out) == 0)
                write_all(cfd, out, strlen(out));
            return;
        }
        if (t->type != ST_TRIGGERED) {
            if (control_render_err("not a triggered service", out, sizeof out) == 0)
                write_all(cfd, out, strlen(out));
            return;
        }
        t->triggered = 1;
        reconcile(m->svcs, m->n, now);
        if (control_render_one(t, out, sizeof out) == 0)
            write_all(cfd, out, strlen(out));
        return;
    }

    const desired_t d = q.cmd == CTL_CMD_START ? D_UP : D_DOWN;
    service_t *s = desired_set(m->svcs, m->n, q.name, d);
    if (!s) {
        if (control_render_err("no such service", out, sizeof out) == 0)
            write_all(cfd, out, strlen(out));
        return;
    }

    reconcile(m->svcs, m->n, now);
    if (control_render_one(s, out, sizeof out) == 0)
        write_all(cfd, out, strlen(out));
}

svcmgr_exit_t svcmgr_run(svcmgr_t *m)
{
    if (!m || !m->svcs || m->n <= 0)
        return SVCMGR_ERROR;

    /* 从这里开始，状态机的非法转换要留一行证据再炸。
     * 测试里不开：穷举用例会合法地走到那条路径上很多次。 */
    state_report(1);

    for (int i = 0; i < m->n; i++) {
        svc_prepare(&m->svcs[i]);
        /* 激活 socket 在这里建：早于第一个服务启动，晚于配置解析。
         * 建不出来就不启动这个服务 —— 配了 socket-listen 却拿不到 fd 3，
         * 服务起来第一件事就是 accept 一个不存在的 fd，报错还离现场很远。
         * 静默降级（"没有 fd 3 也照跑"）比这个糟得多。 */
        if (m->svcs[i].sock_path) {
            const int sr = sock_open(&m->svcs[i]);
            if (sr < 0) {
                svc_log(&m->svcs[i], "socket-listen 失败（%s: %s），服务不启动",
                        m->svcs[i].sock_path, strerror(-sr));
                m->svcs[i].settled  = 1;
                m->svcs[i].desired  = D_DOWN;
            } else {
                svc_log(&m->svcs[i], "socket-listen %s (fd %d, %04o)",
                        m->svcs[i].sock_path, m->svcs[i].sock_fd,
                        m->svcs[i].sock_mode);
            }
        }
    }

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) < 0)
        return SVCMGR_ERROR;

    int sfd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (sfd < 0) return SVCMGR_ERROR;

    int ep = epoll_create1(EPOLL_CLOEXEC);
    if (ep < 0) { close(sfd); return SVCMGR_ERROR; }

    struct epoll_event ev = { .events = EPOLLIN, .data.fd = sfd };
    if (epoll_ctl(ep, EPOLL_CTL_ADD, sfd, &ev) < 0) {
        close(ep); close(sfd);
        return SVCMGR_ERROR;
    }

    /* 统一日志目录 + 文件。失败只留痕：服务照常跑，输出进 console
     * （这也是 C5 的要求 —— 不能安静地丢掉所有输出）。 */
    const char *ldir  = m->log_dir  ? m->log_dir  : HINIT_LOG_DIR;
    const char *lpath = m->log_path ? m->log_path : HINIT_LOG_PATH;
    const char *spath = m->sock_path ? m->sock_path : HINIT_CTL_PATH;

    if (mkdir(ldir, 0700) < 0 && errno != EEXIST)
        fprintf(stderr, "[svcmgr] 无法创建 %s: %s\n", ldir, strerror(errno));
    snprintf(log_path, sizeof log_path, "%s", lpath);
    const char *lmax = getenv("HINIT_LOG_MAX");
    if (lmax && *lmax) {
        char *end = NULL;
        errno = 0;
        unsigned long long v = strtoull(lmax, &end, 10);
        if (!errno && end && !*end && v >= 4096)
            log_max = (size_t)v;        /* 小于 4 KiB 会轮转到无法使用，直接不理 */
    }

    logfd = open(lpath, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (logfd >= 0) {
        struct stat st;
        if (fstat(logfd, &st) == 0 && st.st_size > 0)
            log_bytes = (size_t)st.st_size;   /* 接着上次的账算，不是从 0 起 */
        if (log_bytes >= log_max) log_rotate();
    }
    if (logfd < 0 && errno != EROFS)
        fprintf(stderr, "[svcmgr] 无法打开 %s: %s（服务输出会进 console）\n",
                lpath, strerror(errno));

    /* 控制面：失败不影响服务管理，但必须在日志里留痕（C5） */
    int lfd = control_listen(spath);
    if (lfd < 0) {
        fprintf(stderr, "[svcmgr] 控制面不可用（%s），服务管理照常\n", strerror(-lfd));
    } else {
        struct epoll_event evl = { .events = EPOLLIN, .data.fd = lfd };
        if (epoll_ctl(ep, EPOLL_CTL_ADD, lfd, &evl) < 0) {
            fprintf(stderr, "[svcmgr] 控制面 epoll 注册失败（%s），关闭\n", strerror(errno));
            close(lfd);
            lfd = -1;
        }
    }

    const uint64_t t0 = ms_now();
    uint64_t now = t0;
    svcmgr_exit_t result = SVCMGR_ERROR;
    svcmgr_exit_t exit_req = 0;        /* 0 = 没有人要求退出 */
    int stop = 0;

    reconcile(m->svcs, m->n, now);
    out_register(ep, m->svcs, m->n);

    while (!stop) {
        int timeout = -1;

        uint64_t dl = reconcile_deadline(m->svcs, m->n);
        if (dl) {
            uint64_t d = dl > now ? dl - now : 0;
            timeout = d > 1000 ? 1000 : (int)d;
        }
        if (m->demo_sec) {
            uint64_t total = (uint64_t)m->demo_sec * 1000u;
            uint64_t elapsed = now - t0;
            uint64_t left = elapsed >= total ? 0 : total - elapsed;
            if (left == 0) { result = SVCMGR_DEMO_DONE; break; }
            if (timeout < 0 || (uint64_t)timeout > left) timeout = (int)left;
        }

        struct epoll_event outs[8];
        int k = epoll_wait(ep, outs, 8, timeout);
        now = ms_now();

        if (k < 0) {
            if (errno == EINTR) { reconcile(m->svcs, m->n, now); continue; }
            result = SVCMGR_ERROR;
            break;
        }

        for (int i = 0; i < k; i++) {
            if (lfd >= 0 && outs[i].data.fd == lfd) {
                /* 两个标志都在 accept 处当场兑现：
                 * CLOEXEC —— 服务不能继承控制连接，否则断开后 epoll 里
                 *   留下一条永远 HUP 的死注册；
                 * NONBLOCK —— 一端连上却不发数据，阻塞 read 会把整个 init
                 *   挂在那儿。这不是理论风险，是本地任意同用户进程都能做的事。 */
                int c = accept4(lfd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
                if (c >= 0) {
                    ctl_serve(c, m, now, &exit_req);
                    close(c);
                }
                continue;
            }

            /* 管道优先于信号处理：服务"打印完就退出"时，两个事件同一轮到达，
             * 先收尸会让 out_r 提前失效，最后一行日志就丢了。 */
            if (outs[i].data.fd != sfd) {
                service_t *s = svc_by_out_fd(m->svcs, m->n, outs[i].data.fd);
                if (s) out_drain(s);
                continue;
            }

            struct signalfd_siginfo si;
            while (read(sfd, &si, sizeof si) == (ssize_t)sizeof si) {
                if (si.ssi_signo == SIGCHLD) {
                    pid_t p; int st;
                    while (prim_reap(&p, &st) == 0) {
                        service_t *s = svc_find(m->svcs, m->n, p);
                        if (s) pilot_on_exit(s, st, now);
                    }
                } else if (si.ssi_signo == SIGINT) {
                    /* 两套约定，按宿主分：
                     *   PID 1：Ctrl-Alt-Del 在内核里映射成 SIGINT，语义是重启。
                     *   用户实例：SIGINT 就是 Ctrl-C，人想的是"停掉它"，
                     *   不是"重启系统" —— 而且这里也重启不了。
                     * dinit 同样处理：非 system_mgr 时把 SIGINT 当 SIGTERM。 */
                    stop = 1;
                    result = m->is_user ? SVCMGR_STOP : SVCMGR_REBOOT;
                } else {
                    stop = 1;
                    result = SVCMGR_STOP;
                }
            }
        }
        if (exit_req) {
            stop = 1;
            result = exit_req;
        }
        reconcile(m->svcs, m->n, now);
        out_register(ep, m->svcs, m->n);
    }

    stop_all(m->svcs, m->n);

    /* socket 最后删：停服务的过程中可能还有客户端在连，
     * 早一步删掉等于把还没处理完的连接退回给客户端。
     * 顺序是"先停服务，再摘入口"。 */
    for (int i = 0; i < m->n; i++)
        if (m->svcs[i].sock_path) sock_close(&m->svcs[i]);

    if (lfd >= 0) close(lfd);
    close(ep);
    close(sfd);
    return result;
}
