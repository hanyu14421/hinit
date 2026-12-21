#include "pid1/svcmgr.h"
#include "svc/console.h"
#include "svc/control.h"
#include "core/prim.h"
#include "svc/reload.h"
#include "svc/svclog.h"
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

        /* 判据不能只看主 pid。bgprocess 的主进程 fork 完就退出，表里 pid
         * 已经是 0，而后台子孙还在同一个进程组 / cgroup 里跑 —— 只看 pid
         * 会让关机在这里直接 return：既不确知它们死了，也不升级 SIGKILL，
         * 那些进程就留给了后来的世界（chain-to 交棒时尤其糟）。 */
        int alive = 0;
        for (int i = 0; i < n; i++)
            if (svcs[i].pid > 0 || pilot_alive_in(&svcs[i])) alive++;
        if (!alive) return;

        if (ms_now() >= kill_at) {
            for (int i = 0; i < n; i++) {
                if (svcs[i].pid > 0) (void)prim_kill(svcs[i].pid, SIGKILL);
                if (svcs[i].pid > 0 || pilot_alive_in(&svcs[i])) {
                    (void)pilot_kill_hard(&svcs[i]);
                    svc_log(&svcs[i], "SIGKILL (shutdown grace expired)");
                }
            }
            kill_at = ms_now() + 1000;
        }
        struct timespec ts = { 0, 20 * 1000000L };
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
static size_t log_max = 8ul * 1024ul * 1024ul;   /* 默认 8 MiB，HINIT_LOG_MAX 覆盖 */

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

static void emit_line(service_t *s, const char *line, size_t n)
{
    /* log-type = buffer：不进统一日志，只进这个服务自己的环形缓冲，
     * 等 catlog 来取。两条路同时走的话，"日志里有一份、缓冲里又有一份"
     * 会让 catlog 的输出看起来像重复 —— 分流必须在这里，不能放在写完之后。 */
    if (s->out_mode == OUT_BUFFER) {
        log_buf_append(s, line, n);
        return;
    }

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
        { (void *)(const void *)line, n       },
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

/* 就绪管道和输出管道是两件事，所以两张注册表分开 —— 一个服务可能
 * 只有其中之一。合在一起的话 out_drain 会把就绪字节当日志打出来。 */
static void ready_register(int ep, service_t *svcs, int n)
{
    for (int i = 0; i < n; i++) {
        service_t *s = &svcs[i];
        if (s->ready_r < 0 || s->ready_reg) continue;
        struct epoll_event ev = { .events = EPOLLIN, .data.fd = s->ready_r };
        if (epoll_ctl(ep, EPOLL_CTL_ADD, s->ready_r, &ev) == 0)
            s->ready_reg = 1;
        else if (errno != EEXIST) {
            close(s->ready_r);
            s->ready_r = -1;
        }
    }
}

static service_t *svc_by_ready_fd(service_t *svcs, int n, int fd)
{
    for (int i = 0; i < n; i++)
        if (svcs[i].ready_r == fd) return &svcs[i];
    return NULL;
}

static service_t *svc_by_out_fd(service_t *svcs, int n, int fd)
{
    for (int i = 0; i < n; i++)
        if (svcs[i].out_r == fd) return &svcs[i];
    return NULL;
}

/* ---- 控制连接表 ----
 * 这是为什么它存在：accept 返回的那一刻，客户端的数据**不一定到了**。
 * connect 和 write 是两次系统调用，中间可能被调度走；内核在 listen backlog
 * 里给的是"连接"，不是"连接上的字节"。所以 accept 之后立刻 read 拿到
 * EAGAIN 是常态，不是异常 —— 而"一次 EAGAIN 就关连接"的实现会让 hinitctl
 * 随机报 write: Broken pipe（实测 20 次里 16 次失败）。
 *
 * 有了表，一条请求可以跨多轮 epoll 攒齐，顺带解决 SOCK_STREAM 不保边界
 * 的问题：半条 JSON 不再被当成 unknown command。表很小 —— 控制面是人在用
 * 的，并发一只手数得过来。 */
#define CTL_MAXCONN 8
#define CTL_REQ_MAX 256
#define CTL_CONN_TIMEOUT_MS 2000u   /* 一条请求 2 秒攒不齐，就不是人在打字 */

typedef struct {
    int      fd;                    /* -1 = 空槽 */
    size_t   got;
    uint64_t deadline;
    char     buf[CTL_REQ_MAX];
} ctl_conn_t;

static ctl_conn_t g_conns[CTL_MAXCONN];

/* 必须显式初始化成 -1。BSS 清零给出的是 fd == 0，而"空槽"的判据是 fd < 0 ——
 * 少了这一句，ctl_slot_free 永远找不到槽，而 ctl_expire 会把 8 个 fd=0 的槽
 * 当成超时连接，对每个槽 close(0) 一次：init 的 stdin 就这么被关了，
 * 表能分配完全是靠那个副作用。一个 init 不该靠"误删"来完成初始化。 */
static void ctl_init(void)
{
    for (int i = 0; i < CTL_MAXCONN; i++) {
        g_conns[i].fd       = -1;
        g_conns[i].got      = 0;
        g_conns[i].deadline = 0;
    }
}

static ctl_conn_t *ctl_slot(int fd)
{
    for (int i = 0; i < CTL_MAXCONN; i++)
        if (g_conns[i].fd == fd) return &g_conns[i];
    return NULL;
}

static ctl_conn_t *ctl_slot_free(void)
{
    for (int i = 0; i < CTL_MAXCONN; i++)
        if (g_conns[i].fd < 0) return &g_conns[i];
    return NULL;
}

static void ctl_drop(int ep, ctl_conn_t *c)
{
    if (c->fd < 0) return;
    (void)epoll_ctl(ep, EPOLL_CTL_DEL, c->fd, NULL);
    close(c->fd);
    c->fd  = -1;
    c->got = 0;
}

/* 连上不发、发一半不发的连接不能永远占着槽：控制面只有 8 个位置。 */
static void ctl_expire(int ep, uint64_t now)
{
    for (int i = 0; i < CTL_MAXCONN; i++)
        if (g_conns[i].fd >= 0 && now >= g_conns[i].deadline)
            ctl_drop(ep, &g_conns[i]);
}

/* 1 = 一条请求到齐了（buf 以 NUL 结尾），0 = 还没读完等下一轮，
 * -1 = 这个连接不该继续（对端关了 / 超过一行还没换行 / 读错误）。
 * 永远不阻塞：宁可丢一个对端，也不让单线程主循环停下来等它。 */
static int ctl_fill(ctl_conn_t *c)
{
    for (;;) {
        if (c->got >= sizeof c->buf - 1) return -1;   /* 满了还没有换行，不是我们的协议 */
        const ssize_t r = read(c->fd, c->buf + c->got, sizeof c->buf - 1 - c->got);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) return 0;
            return -1;
        }
        if (r == 0) return -1;                        /* 对端关了却没把一条说完 */
        c->got += (size_t)r;
        /* deadline 不在这里刷新：它是"从 accept 起 2 秒"，不是"空闲 2 秒"。
         * 区别在于谁能占住槽 —— 空闲超时下，一个每 1.9 秒发一个字节的客户端
         * 可以一直占着，8 个这样的连接就能把控制面锁死。控制请求是一问一答的
         * 一行，本来就不存在"合法的长请求"，所以这里要的是绝对上限。 */
        if (memchr(c->buf, '\n', c->got)) {
            c->buf[c->got] = '\0';
            return 1;
        }
    }
}

/* 一条完整请求的处理与回包。写回是尽力而为：对端不读、缓冲区满
 * （EAGAIN）就直接放弃 —— 单线程的 init 不能为了把一段 JSON 塞进
 * 一个不读的 socket 而原地打转。 */
/* 控制面 reload 和裸机 SIGHUP 走同一段：重读配置目录、接管新服务表。
 * 成功返回 0 并把统计写进 rep；失败返回 -1，失败时服务表一个字不动。 */
static int do_reload(svcmgr_t *m, reload_report_t *rep, char *err, size_t errsz)
{
    if (!m->cfg) {
        snprintf(err, errsz, "服务表不是从配置目录读来的，无法 reload");
        return -1;
    }
    if (svc_reload(m->cfg, m->cfg_dir, rep, err, errsz) != 0)
        return -1;
    if (rep->warn > 0)
        fprintf(stderr, "[init] warn: %d 条目录依赖找不到，已忽略\n", rep->warn);
    m->svcs = m->cfg->svcs;
    m->n    = m->cfg->n;
    if (rep->reclaimed)
        fprintf(stderr, "[svcmgr] reload: 回收 %d 个停干净的槽，剩 %d/%d\n",
                rep->reclaimed, m->n, CFG_MAX_SERVICES);
    return 0;
}

static void ctl_handle(int cfd, const char *req, svcmgr_t *m, uint64_t now,
                       svcmgr_exit_t *exit_req)
{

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
        char e[220] = "";
        reload_report_t rep;
        if (do_reload(m, &rep, e, sizeof e) == 0)
            snprintf(out, sizeof out,
                     "{\"ok\":true,\"n\":%d,\"added\":%d,\"changed\":%d,\"removed\":%d}\n",
                     m->n, rep.added, rep.changed, rep.removed);
        else
            snprintf(out, sizeof out, "{\"ok\":false,\"error\":\"%s\"}\n", e);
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

    if (q.cmd == CTL_CMD_CATLOG) {
        /* 取一个服务的缓冲尾巴。"服务不存在"和"这个服务没配 buffer"
         * 都明确报错，不回落成空字符串 —— 空日志和"根本没在记"
         * 在调用方眼里长得一模一样，那是最难查的一种失败。 */
        service_t *t = svc_find_by_name(m->svcs, m->n, q.name);
        if (!t) {
            if (control_render_err("no such service", out, sizeof out) == 0)
                write_all(cfd, out, strlen(out));
            return;
        }
        if (t->out_mode != OUT_BUFFER) {
            if (control_render_err("service is not log-type=buffer", out, sizeof out) == 0)
                write_all(cfd, out, strlen(out));
            return;
        }
        if (control_render_catlog(t, out, sizeof out) == 0)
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
    ctl_init();
    /* console 在这里打开一次，之后所有服务共享同一个 fd（理由见 console.h）。
     * 打不开不是致命错误：容器里没有 /dev/console 是常态，没有 console 键的
     * 服务完全不受影响；配了 console 键的服务由 console_ready 拦住并留日志。 */
    console_init();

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

    /* SIGPIPE 必须在这里就忽略掉，而且要在任何 write 之前。
     *
     * 控制面是"客户端发一行、我们回一行"。客户端完全可以在发出请求之后
     * 立刻关掉连接 —— 超时了、被打断了、脚本里 `hinitctl status | head -1`
     * 读够一行就走 —— 这时候 write() 会先让内核递一个 SIGPIPE，再返回
     * EPIPE。默认动作是终止进程，所以进程在拿到那 -1 之前就没了，
     * write_all() 里对 errno 的检查根本没机会执行。
     *
     * PID 1 被 SIGPIPE 杀掉的后果不是"这条响应丢了"，是整个 init 没了：
     * 之后每次连进来都是 ECONNREFUSED，正在跑的服务也再没人管。
     * 一个不肯读完应答的客户端不该有这个权力。
     *
     * 子进程不受影响：prim.c 在 exec 之前把它复位成 SIG_DFL ——
     * 服务自己想忽略 SIGPIPE 是合法用法，但那是它自己的决定。 */
    (void)signal(SIGPIPE, SIG_IGN);

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    /* SIGHUP 必须屏蔽。容器里 reboot(2) 被内核降级成发给 init 的 SIGHUP，
     * 不屏蔽就是默认动作 terminate —— init 被打死，stop_all 一步都不走，
     * 服务全被 namespace 清理连带杀掉。dinit 作为 system manager 用
     * sigfillset() 正是为了这个，我们只补 SIGHUP 这一条。 */
    sigaddset(&mask, SIGHUP);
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
    /* 服务端也认 HINIT_SOCK：hinitctl 一直认（不改它连不上别的实例），
     * 服务端不认就变成两边不对称，而且集成测试没法把控制面放到临时目录。 */
    const char *env_sock = getenv("HINIT_SOCK");
    if (!m->sock_path && env_sock && *env_sock) spath = env_sock;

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
    ready_register(ep, m->svcs, m->n);

    while (!stop) {
        int timeout = -1;

        uint64_t dl = reconcile_deadline(m->svcs, m->n);
        if (dl) {
            uint64_t d = dl > now ? dl - now : 0;
            timeout = d > 1000 ? 1000 : (int)d;
        }
        /* 控制连接的回收也要有人叫醒 epoll：没有这一条，ctl_expire 只在
         * "有别的事件"时才跑，一条连上不发垃圾的连接会一直占着槽 ——
         * 而没有任何事件时 epoll_wait(-1) 永远不返回。 */
        for (int i = 0; i < CTL_MAXCONN; i++)
            if (g_conns[i].fd >= 0) {
                uint64_t d = g_conns[i].deadline > now ? g_conns[i].deadline - now : 0;
                if (timeout < 0 || (uint64_t)timeout > d) timeout = (int)d;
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
                /* 一次事件要把 backlog 收干净，不是收一条就走。每次 epoll
                 * 只 accept 一个的话，突发 N 条连接要 N 轮才能收完，中间
                 * 客户端撞上满队列就是 EAGAIN —— 实测连 8 条时第 6 条会失败。 */
                for (;;) {
                    int c = accept4(lfd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
                    if (c < 0) break;                   /* EAGAIN：收干净了 */
                    /* 只收连接，不在这里读：数据可能还没到（见连接表注释） */
                    ctl_conn_t *cn = ctl_slot_free();
                    if (!cn) { close(c); continue; }    /* 表满就丢，控制面不排队 */
                    cn->fd       = c;
                    cn->got      = 0;
                    cn->deadline = now + CTL_CONN_TIMEOUT_MS;
                    struct epoll_event evc = { .events = EPOLLIN, .data.fd = c };
                    if (epoll_ctl(ep, EPOLL_CTL_ADD, c, &evc) < 0) {
                        close(c);
                        cn->fd = -1;
                    }
                }
                continue;
            }

            /* 控制连接：攒到一条完整请求再处理。 */
            ctl_conn_t *cn = ctl_slot(outs[i].data.fd);
            if (cn) {
                const int fr = ctl_fill(cn);
                if (fr > 0) ctl_handle(cn->fd, cn->buf, m, now, &exit_req);
                if (fr != 0) ctl_drop(ep, cn);
                continue;
            }

            /* 就绪通知：读到任意字节（或者 EOF）都算就绪。
             *
             * EOF 也算，这是有意的：服务写完一个字节就关掉写端，是
             * 最自然的写法；如果只认"读到数据"，一次 read 拿回数据+EOF
             * 的竞态会让它卡在 STARTING 直到超时 —— 一个正确的服务被
             * 判成起不来。
             *
             * 但 EOF 不能当成"这个服务还活着"的证据：写端关了就关了。
             * 所以这里只推状态，不管进程 —— 进程死了是 SIGCHLD 的事。 */
            if (outs[i].data.fd != sfd) {
                service_t *s = svc_by_ready_fd(m->svcs, m->n, outs[i].data.fd);
                if (s) {
                    char b[16];
                    const ssize_t rn = read(s->ready_r, b, sizeof b);
                    (void)rn;            /* 内容不重要，读到过就是就绪 */
                    close(s->ready_r);
                    s->ready_r = -1;
                    s->ready_reg = 0;
                    s->start_deadline_ms = 0;
                    if (s->cur == S_STARTING && state_go(&s->cur, W_READY) == 0)
                        svc_log(s, "ready");
                    continue;
                }
                s = svc_by_out_fd(m->svcs, m->n, outs[i].data.fd);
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
                } else if (si.ssi_signo == SIGHUP) {
                    /* SIGHUP 只有两种意思，按宿主分。
                     *
                     * 这里曾经有第三种：以为容器里 reboot(2) 会被内核降级成
                     * 发给 init 的 SIGHUP，于是收到 SIGHUP 就当重启。那是错的。
                     * reboot_pid_ns() 的实体是
                     *     pid_ns->reboot = SIGHUP;  do_exit(0);
                     * 调用者就是我们自己，当场就退出了，SIGHUP 永远投递不到
                     * 用户态；它只是被记进 pid_ns->reboot，等 namespace 收尾时
                     * 由 zap_pid_ns_processes 改写成 group_exit_code，留给容器
                     * 管理器的 waitpid 看。那条分支和它的判据一起删掉了。 */
                    if (m->is_user) {
                        /* 用户实例：终端挂断，人想的是"别跑了" */
                        stop = 1;
                        result = SVCMGR_STOP;
                    } else {
                        /* 裸机：SIGHUP 是 reload，不是重启。sysvinit 用它重读
                         * inittab，systemd 用它重载配置。当成重启是劫持。 */
                        char e[200] = "";
                        reload_report_t rr;
                        const int ok = do_reload(m, &rr, e, sizeof e) == 0;
                        fprintf(stderr, "[init] SIGHUP: reload %s%s%s\n",
                                ok ? "ok" : "failed", ok ? "" : ": ", ok ? "" : e);
                        /* 不用另外标脏：循环末尾每轮都 reconcile + out_register，
                         * 新表下一轮自然生效。 */
                    }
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
        ready_register(ep, m->svcs, m->n);
        ctl_expire(ep, now);
    }

    stop_all(m->svcs, m->n);

    /* socket 最后删：停服务的过程中可能还有客户端在连，
     * 早一步删掉等于把还没处理完的连接退回给客户端。
     * 顺序是"先停服务，再摘入口"。 */
    for (int i = 0; i < m->n; i++)
        if (m->svcs[i].sock_path) sock_close(&m->svcs[i]);

    for (int i = 0; i < CTL_MAXCONN; i++)
        if (g_conns[i].fd >= 0) ctl_drop(ep, &g_conns[i]);
    if (lfd >= 0) close(lfd);
    close(ep);
    close(sfd);
    return result;
}
