#include "svc/sched.h"

#include "core/prim.h"
#include "svc/console.h"
#include "svc/svclog.h"
#include "core/parse.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static void settle_exit(service_t *s, int ok, int status, uint64_t now);

/* bgprocess 组空探测的间隔。500ms 是折中：孙子的死没人通知，
 * 只能问；问得太勤是空转，问得太懒，"服务已经死了"会晚半秒才被发现。 */
#define PILOT_PROBE_MS 500u

/* dinit 的 restart-limit-count 限的是"一个时间窗口内的重启次数"（默认 10 秒
 * 3 次），不是"连续次数"。差别在"偶尔崩一次"的服务上：每 11 秒崩一次、
 * 每次都重启的进程，在 dinit 下永远攒不到上限，在"连续次数"下会被停掉。
 * 窗口到期就重开、计数归零。返回 1 = 该放弃。 */
int pilot_restart_over_limit(service_t *s, uint64_t now)
{
    if (!s->restart_max) return 0;
    if (s->rl_start_ms == 0 || now - s->rl_start_ms > s->restart_window_ms) {
        s->rl_start_ms = now;
        s->rl_count   = 0;
    }
    return ++s->rl_count > s->restart_max;
}

uint64_t pilot_backoff_ms(const service_t *s)
{
    uint64_t base = s->restart_delay_ms;
    unsigned sh = s->restarts > 6 ? 5 : (s->restarts > 0 ? s->restarts - 1 : 0);
    /* 先挡上限再移位。restart-delay 只校验"是非负整数"，没说上限，
     * 有人写个 2^60 就会在移位里回绕成一个很小的退避 —— 那正好是
     * 配置最不希望发生的事（写了个大数，得到的是秒级重试）。
     * 反正结果本来就要 clamp 到 60000，base 已经到顶就直接返回。 */
    if (base >= 60000) return 60000;
    const uint64_t v = base << sh;
    return v > 60000 ? 60000 : v;
}

/* 真正 fork/exec 的那一半。pilot_start 之外，smooth 重拉也走这里 ——
 * 两条路的分歧只在"状态位动不动"和"失败后降不降级"，所以用 recovering 分开，
 * 而不是把 40 行 cgroup/限额/握手拷一份。 */
static int spawn_now(service_t *s, uint64_t now, int recovering)
{
    /* 笼子先建好：已存在的目录会被 cgroup_open 清空重建，
     * 否则新 pid 会和上辈子的进程躺在同一个 cgroup 里。 */
    char join[CG_PATH_MAX + 16];
    join[0] = '\0';
    s->cg_ok = 0;
    s->cg_used = 0;
    const int shared = (s->cg_name[0] != '\0');
    const int cg_r = !cgroup_probe() ? -1
                   : shared ? cgroup_open_shared(s->cg_path, sizeof s->cg_path, s->cg_name)
                            : cgroup_open(s->cg_path, sizeof s->cg_path, s->name);
    if (cg_r == 0) {
        s->cg_shared = shared;
        s->cg_used = 1;
        /* 共享笼子只当记账，不当边界 —— cg_ok 是"这个笼子归我，可以整笼
         * 杀、可以删、可以改限额"的意思，共享的一概不成立。
         * 置 0 之后 pilot_alive_in / settle_group / pilot_kill_hard
         * 全部自动退回进程组，不需要每一处再判一次 s->cg_shared。 */
        s->cg_ok = shared ? 0 : 1;
        if (cgroup_procs_path(join, sizeof join, s->cg_path) < 0) join[0] = '\0';
        if (shared) svc_log(s, "joining shared cgroup %s (not an isolation boundary)", s->cg_name);
    } else if (!s->cg_warned) {
        /* C5：降级必须留痕，且只说一次（重启循环里不刷屏）。
         * 没有笼子时靠进程组，杀得掉同组后代，杀不掉自己 setsid 的孙子。 */
        svc_log(s, cgroup_probe()
                    ? "cgroup open failed, falling back to process group"
                    : "no cgroup, falling back to process group (setsid children escape)");
        s->cg_warned = 1;
    }

    /* 配额跟着笼子走：没有笼子就没有"这个服务的全部后代"这个集合，
     * 限额无从谈起。写了却没生效必须留痕 —— 静默不生效比直接报错更糟，
     * 因为它会让人以为"限住了"。 */
    if (s->cg_shared && (s->pids_limit || s->cpus > 0) && !s->quota_warned) {
        /* 改共享笼子的限额 = 改同笼所有人的限额。不做，且要说出来 ——
         * 静默跳过会让人以为"配了 pids-limit，限住了"。 */
        svc_log(s, "配额跳过：run-in-cgroup 是共享笼子，改限额会连带改别人");
        s->quota_warned = 1;
    }
    if (s->cg_ok && (s->pids_limit || s->cpus > 0)) {
        int got = 0;
        cgroup_enable_limits(s->cg_path);
        if (s->pids_limit) {
            int r2 = cgroup_set_pids(s->cg_path, s->pids_limit);
            if (r2 == 0) got |= 1;
            else if (!s->quota_warned) {
                svc_log(s, "pids-limit 未生效（%s），内核可能没编 CONFIG_CGROUP_PIDS",
                        r2 == -ENOTSUP ? "没有 pids.max" : strerror(-r2));
                s->quota_warned = 1;
            }
        }
        if (s->cpus > 0) {
            int r2 = cgroup_set_cpu(s->cg_path, s->cpus);
            if (r2 == 0) got |= 2;
            else if (!s->quota_warned) {
                svc_log(s, "cpus 未生效（%s），内核可能没编 CONFIG_CFS_BANDWIDTH",
                        r2 == -ENOTSUP ? "没有 cpu.max" : strerror(-r2));
                s->quota_warned = 1;
            }
        }
        s->cg_limits = got;
    } else if (!s->cg_ok && (s->pids_limit || s->cpus > 0) && !s->quota_warned) {
        svc_log(s, "配额被忽略：没有 cgroup，限不住这个服务的全部后代");
        s->quota_warned = 1;
    }

    /* 上一条管道的数据读不完了（服务已经死了或正在重启）。
     * 先关掉：close 会顺带把 fd 从 epoll 摘掉，不会留一个注册在里面的死人。 */
    if (s->out_r >= 0) {
        close(s->out_r);
        s->out_r = -1;
        s->out_reg = 0;
        s->out_len = 0;
    }
    if (s->ready_r >= 0) {
        close(s->ready_r);
        s->ready_r = -1;
        s->ready_reg = 0;
    }
    /* 这里不碰 console：重拉不是"结束"。smooth 重拉的契约是服务没停过，
     * 中途把 console 让出去，排队者会立刻插进来，然后两个进程抢同一个 tty。
     * 释放只发生在两处：启动完成（只放 starts 那份）和服务真正结束。 */

    /* 配了 console 就不接日志：输出去了终端，再落一份文件是两套重定向
     * 抢同一个 fd。dinit 的文档也是这么定的（log-type 对 console 服务无效）。 */
    const int om = (s->console_mode != CON_NONE) ? PRIM_OUT_NONE
                 : (s->out_mode == OUT_JOURNAL || s->out_mode == OUT_BUFFER) ? PRIM_OUT_PIPE
                 : (s->out_mode == OUT_DISCARD) ? PRIM_OUT_NULL
                 : (s->out_mode == OUT_FILE)    ? PRIM_OUT_FILE
                 : PRIM_OUT_NONE;

    /* 身份与限额原样从配置搬进 spawn。这里不做任何"取默认值"的加工 ——
     * 哨兵一路传到 prim，只有 prim 知道 -1 和 INT_MIN 是什么意思。 */
    spawn_opts_t so = spawn_opts_blank();
    so.wd        = s->working_dir;
    so.join_file = join[0] ? join : NULL;
    so.out_mode  = om;
    so.uid       = s->run_uid;
    so.gid       = s->run_gid;
    so.user_name = s->run_user[0] ? s->run_user : NULL;
    so.nice      = s->nice;
    so.oom_adj   = s->oom_adj;
    so.nofile_soft = s->nofile_soft;
    so.nofile_hard = s->nofile_hard;
    so.listen_fd   = s->sock_fd;
    so.listen_name = s->name;
    so.rl_soft[0] = s->rl_core[0];  so.rl_hard[0] = s->rl_core[1];
    so.rl_soft[1] = s->rl_data[0];  so.rl_hard[1] = s->rl_data[1];
    so.rl_soft[2] = s->rl_addr[0];  so.rl_hard[2] = s->rl_addr[1];
    so.no_new_privs = s->no_new_privs;
    so.caps         = s->caps;
    so.secbits      = s->secbits;
    so.ioprio       = s->ioprio;
    so.log_path     = s->log_file;
    so.log_mode     = s->log_mode;
    so.log_uid      = s->log_uid;
    so.log_gid      = s->log_gid;
    so.console_fd   = (s->console_mode != CON_NONE) ? console_fd() : -1;

    /* 就绪管道先建好再 fork：父进程要留着读端，所以不能交给 prim 去建
     * （它只会把读端当"输出管道"这一个语义来理解）。
     * O_CLOEXEC 对读端无害 —— 它不出 exec，写端在子进程里被 dup2/F_DUPFD
     * 换成新 fd，新 fd 不带 CLOEXEC。 */
    int rp[2] = { -1, -1 };
    /* smooth 重拉不建：对外说好的 UP 是"进程换了，依赖者什么都看不到"，
     * 如果这里还等一个字节，就等于把新进程的启动期暴露给了依赖者 ——
     * 那正是 smooth-recovery 要消除的东西。管道建了没人等，也是白建。 */
    if (s->ready_kind != READY_NONE && !recovering) {
        if (pipe2(rp, O_CLOEXEC) < 0) return -errno;
        so.ready_w    = rp[1];
        so.ready_fd   = (s->ready_kind == READY_FD) ? s->ready_fd : -1;
        so.ready_name = (s->ready_kind == READY_ENV) ? s->ready_env : NULL;
    }

    /* log-type = pipe：拿一个写端给子进程。仓库里那根（s->log_w）不交出去 ——
     * 交了它，子进程一 exec 就只剩它自己那一份，服务重启时对端就断了。 */
    int pipe_w = -1;
    if (s->out_mode == OUT_PIPE) {
        const int w = log_pipe_write_end(s);
        if (w < 0) {
            if (rp[0] >= 0) { close(rp[0]); close(rp[1]); }
            return w;
        }
        pipe_w = so.out_fd = w;
    }
    /* consumer-of：这个服务的 0 是另一个服务的管道读端。
     * 找不到源（没启动过、没建管道）就不接管，stdin 走 /dev/null。 */
    int cons_r = -1;
    if (s->cons_src) cons_r = so.in_fd = log_pipe_read_end(s->cons_src);

    pid_t p = 0;
    int rd = -1;
    int r = prim_spawn_opts(s->argv, s->envp, &so, &rd, &p);
    /* 两端的副本只给子进程用：留在父进程里，管道就永远等不到"没人写了"
     * （虽然这里本来也不等 EOF，但没有理由多留一份）。 */
    if (pipe_w >= 0) close(pipe_w);
    if (cons_r >= 0) close(cons_r);
    if (r == 0) {
        s->out_r = rd;
        s->out_owner_pid = p;
        /* prim 已经在父进程关掉了写端，这里只剩读端。读端要非阻塞，
         * 否则主循环读它的时候会和服务比谁先动。 */
        if (rp[0] >= 0) {
            (void)fcntl(rp[0], F_SETFL, O_NONBLOCK);
            s->ready_r = rp[0];
        }
    } else if (rp[0] >= 0) {
        close(rp[0]);
        s->ready_r = -1;
    }
    if (r < 0) {
        s->fail = F_EXEC;
        s->pid  = 0;
        s->restarts++;

        /* 笼子是这一轮建的，进程却没起来：留着它就是一份"这个服务有
         * 后代"的假证据。exec 失败时子进程可能还在笼子里退出，拆不掉
         * 就留给下一轮 cgroup_open 清空重建，不在这里硬等。 */
        if (s->cg_ok && cgroup_remove(s->cg_path) == 0) s->cg_ok = 0;

        /* exec 失败也必须服从重启策略。原实现直接进退避，
         * 于是 restart=never 的服务 exec 失败会永远重试 ——
         * 一个"永不重启"配置被无声地改成了"一直重启"。 */
        const int give_up = (s->restart == RS_NEVER) ||
                            pilot_restart_over_limit(s, now);
        if (recovering) {
            /* smooth 重拉失败：状态位还是 UP。依赖者看不见任何东西，
             * 这正是 smooth 的全部意义。只有"再也不试了"那一刻才允许降级 ——
             * 那时再装作 UP 就是撒谎。 */
            if (give_up) {
                (void)state_go(&s->cur, W_GAVE_UP);
                s->settled = 1;
                svc_log(s, "smooth respawn failed (%s), giving up", strerror(-r));
            } else {
                s->next_ms = now + pilot_backoff_ms(s);
                svc_log(s, "smooth respawn failed (%s) -> retry", strerror(-r));
            }
            return r;
        }
        if (give_up) {
            /* 一次都没起来过，就不该在 FAILED 上留影子：
             * 从 STARTING 一步落到 DOWN，fail=F_EXEC 记住原因。 */
            (void)state_go(&s->cur, W_SPAWN_GAVE_UP);
            s->settled = 1;               /* 不是用户要停，是系统放弃 */
            /* 带上 errno 名字：EPERM 和 ENOENT 的处理人不一样 ——
             * 前者是 run-as/限额没权限，后者是 command 写错路径。 */
            svc_log(s, "spawn failed (%s), giving up", strerror(-r));
            return r;
        }
        (void)state_go(&s->cur, W_SPAWN_FAILED);
        s->next_ms = now + pilot_backoff_ms(s);
        svc_log(s, "spawn failed (%s) -> backoff", strerror(-r));
        return r;
    }

    s->pid    = p;
    s->pgid   = p;          /* setsid 保证它是组长 */
    /* 新一轮生命期开始，停止命令的"跑过了"作废 —— 不然服务重启之后再停
     * 就一条 stop 脚本都不跑，直接发信号。 */
    s->stop_ran = 0;
    if (s->console_mode != CON_NONE) {
        console_acquire(s);
        s->console_held = 1;
    }
    s->ever_up = 1;
    s->fail   = F_NONE;
    /* oneshot 的"启动完成"是"它退出了"。不给它一个期限，一个卡住的 oneshot
     * 会把依赖它的服务永远拖在 DOWN —— 没有日志，没有错误，只有一个不动的表。 */
    if (s->type == ST_ONESHOT && s->start_timeout_ms)
        s->start_deadline_ms = now + s->start_timeout_ms;
    s->status = 0;

    if (s->type == ST_SCRIPTED) {
        /* 启动脚本还在跑。UP 的意思是"就绪"，现在还不能说 ——
         * 这是 scripted 和 process 唯一的不同：STARTING 横跨整个脚本执行期，
         * 不是到 exec 成功为止。脚本退出的那一刻由 pilot_on_exit 推上去。 */
        if (s->start_timeout_ms) s->start_deadline_ms = now + s->start_timeout_ms;
        svc_log(s, "start script running");
        return 0;
    }

    if (recovering) {
        /* 已经 UP 了，只是换了个进程：不 state_go，依赖者什么都不知道。 */
        svc_log(s, "recovered (smooth)");
        return 0;
    }

    if (s->ready_kind != READY_NONE) {
        /* 配了就绪通知：exec 成功不等于准备好了。停在 STARTING，
         * 由主循环等那一个字节 —— 这是 process 型唯一的等待窗口。
         * 超时只在配了 start-timeout 时才设：不配就是"一直等"，
         * 和 dinit 一样，不偷偷给个默认值。 */
        if (s->start_timeout_ms) s->start_deadline_ms = now + s->start_timeout_ms;
        svc_log(s, "started, waiting for ready notification");
        return 0;
    }

    (void)state_go(&s->cur, W_SPAWNED);
    svc_log(s, "started");
    return 0;
}

int pilot_start(service_t *s, uint64_t now)
{
    if (s->cur != S_DOWN && s->cur != S_FAILED)
        return 0;                              /* 幂等 */

    /* 上次的停因到这里作废：又要起了，"上次为什么停"不再是当前问题。 */
    s->stop_cause = SC_NONE;

    if (s->type == ST_TRIGGERED && !s->triggered) {
        /* 别人说"起"不算数，得有人 trigger 一次。dinit 的 bring_up() 在这里
         * 直接返回、什么都不做 —— 服务停在"想起来但没起"的位置，
         * 和"依赖不满足"是两回事，所以不能借用依赖的理由去表达。
         * 这里只 return 0，态不动：DOWN 就是"还没起来"的诚实说法。 */
        return 0;
    }

    if (s->type == ST_INTERNAL || s->type == ST_TRIGGERED) {
        /* 没有进程可起。依赖是否满足由 reconcile 判过才调进来，所以这里
         * 只做一件事：把态推上去。不走 STARTING —— 那个态的语义是
         * "已 fork，未确认"，internal 根本没有 fork 这一步。
         * 也不置 done：done 是 oneshot 的"跑完过"，internal 靠 UP 表达就绪，
         * 停了就该重新算不满足，否则依赖会一直以为它还在。 */
        /* 非法转换在这里是 abort，不是可以返回的错误 —— 见 state_go 的契约。 */
        (void)state_go(&s->cur, W_READY);
        svc_log(s, "up (%s)", s->type == ST_TRIGGERED ? "triggered" : "internal");
        return 0;
    }

    (void)state_go(&s->cur, W_START);

    return spawn_now(s, now, 0);
}


/* ---- 隔离的两档 ----
 * 有笼子就用笼子，没有就退回进程组。这不是两个功能，是同一个问题的两个精度：
 *   cgroup：杀"这个服务的全部后代"，包括自己 setsid 逃走的孙子；
 *   pgroup：只杀同一个进程组，setsid 过的孙子逃得掉。
 * 精度必须能被读出来（status 的 iso 字段），否则运维无法判断
 * "停干净了"到底是哪一种干净。
 * 子进程在 prim_spawn 里 setsid()，所以 pgid == pid。 */

/* 读 pid-file 拿真身。返回 0 表示拿到了活着的 pid，负 = 没有或已死。
 *
 * 只在组探测失败后调用：两次 setsid 的 daemon 会彻底脱离进程组，
 * 组里查不到任何东西，但它自己写的 pid 文件还在。
 * pid 会被系统复用，所以读到的 pid 必须立刻 kill(pid, 0) 验一次 ——
 * 只信文件内容不验证，等于把"pid 被别的进程复用"当成"服务还活着"。 */
static int pilot_read_pidfile(service_t *s)
{
    if (!s->pid_file) return -ENOENT;

    char buf[32];
    int n = prim_read_file(s->pid_file, buf, sizeof buf);
    if (n <= 0) return -ENOENT;

    /* pid 文件几乎都带一个换行；先去掉尾部空白，再按"整串纯数字"解析。
     * "12abc" 这种半截数字不能被当成 12 —— 那会指向另一个进程。 */
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
                     buf[n - 1] == ' ' || buf[n - 1] == '\t'))
        buf[--n] = '\0';

    unsigned long p = 0;
    if (parse_uint(buf, 0x7fffffffUL, &p) < 0 || p == 0) return -EINVAL;

    if (!prim_pid_alive((pid_t)p)) return -ESRCH;
    s->daemon_pid = (pid_t)p;
    return 0;
}

/* 组空之后再去问 pid-file。放在这里导出，是因为判"bgprocess 死了没"的
 * 探测在 sched.c 里（500ms 一轮），而读 pid-file 需要非 const 的 service_t
 * 才能写 daemon_pid。不导出的话，sched 那边只能看到一个空组，把正常的
 * daemon 化服务当场判死。 */
int pilot_check_pidfile(service_t *s) { return pilot_read_pidfile(s); }

int pilot_alive_in(const service_t *s)
{
    if (s->cg_ok) return cgroup_count(s->cg_path) > 0;
    if (s->pgid > 0 && kill(-s->pgid, 0) == 0) return 1;
    /* daemon_pid 是上一轮探测从 pid-file 读到的，已经验过活着。
     * 这里再验一次，因为它可能在这期间死了 —— 而死掉的 pid 不该算"还在"。 */
    if (prim_pid_alive(s->daemon_pid)) return 1;
    return 0;
}

void pilot_kill_hard(service_t *s)
{
    /* cgroup.kill 在某些环境里是"写进去返回成功、但实际上没生效"的，
     * 也可能是写不进去。所以清场走 cgroup_kill_all（带退回），
     * 剩下几个要如实说 —— 宽限期到了还在等，日志里却说"杀了"，
     * 下次排障的人只能从头猜。 */
    /* signal-process-only：整笼和整组都不碰，只杀主进程本身。
     * 配了这个键的人说的是"后代归服务自己管"，那这里替它清场就是越权。
     * 但下面 pid-file 那一行不在此列 —— 它是服务进程本身，必须杀，
     * 否则表里写着 down、机器上还跑着那个服务，正是 hinit 最反对的状态。 */
    if (s->sig_proc_only) {
        if (s->pid > 0) (void)kill(s->pid, SIGKILL);
    } else if (s->cg_ok) {
        int left = cgroup_kill_all(s->cg_path);
        if (left > 0) svc_log(s, "SIGKILL left %d alive in cgroup", left);
    } else if (s->pgid > 0) {
        (void)kill(-s->pgid, SIGKILL);
    }
    if (s->daemon_pid > 0) (void)kill(s->daemon_pid, SIGKILL);
}

/* 主进程结束 = 这个服务的进程组到此为止。
 * 笼子里剩下的都是它留下的孤儿，一起清掉（systemd 的 KillMode=control-group
 * 就是这个意思）。不清的话，一个 `sh -c "daemon & exit"` 就能把服务表
 * 和真实进程完全脱钩：表里写着 down，机器上还跑着。 */
/* 降级档的日志尾巴。cgroup 档的"停了"和 pgroup 档的"停了"不是同一句话：
 * 前者是"这个服务的全部后代都没了"，后者是"这个进程组没了，后代可能还在"。 */
static const char *iso_tail(const service_t *s)
{
    /* 用 cg_used 而不是 cg_ok：日志写在停止之后，那时笼子已经拆了。
     * 拿 cg_ok 判断会把每次 cgroup 停止都说成降级。 */
    if (s->cg_shared) return " [cgroup-shared: leftovers left alone]";
    return s->cg_used ? "" : " [pgroup: setsid children may survive]";
}

static void settle_group(service_t *s)
{
    /* signal-process-only：不替服务清后代。剩下的会被下一次启动作业看见
     * （组还在、pid 还没被复用），但不会由我们杀 —— 这正是键的意思。 */
    if (s->sig_proc_only) {
        svc_log(s, "signal-process-only: 跳过清场（后代归服务自己管）");
        return;
    }
    if (s->cg_ok) {
        if (cgroup_count(s->cg_path) > 0) {
            int left = cgroup_kill_all(s->cg_path);
            if (left > 0) svc_log(s, "killed leftover children in cgroup, %d still alive", left);
            else svc_log(s, "killed leftover children in cgroup");
        }
        /* 还有活口时 rmdir 会 EBUSY，笼子留着 —— 下一轮协调会再试，
         * 而 cg_ok 保持 1 意味着 pilot_alive_in 仍然看笼子，不会误判 down。 */
        if (cgroup_remove(s->cg_path) == 0) s->cg_ok = 0;
        return;
    }
    /* pgroup 档：无条件补一刀。组里没人时是 ESRCH，无害；
     * 但"看起来空了"不能成为跳过这一刀的理由 —— 那正是降级档最容易骗人的地方。 */
    if (s->pgid > 0) {
        if (pilot_alive_in(s))
            svc_log(s, "killed leftover children in pgroup");
        (void)kill(-s->pgid, SIGKILL);
    }
}

/* smooth 重拉的入口。sched 在退避到期时调它。
 * 只接受"名义 UP 但没有进程"的服务 —— 别的情况走 pilot_start。 */
int pilot_recover(service_t *s, uint64_t now)
{
    if (!s || !s->smooth || s->cur != S_UP || s->pid > 0) return 0;
    return spawn_now(s, now, 1);
}

/* STOPPING 落 DOWN 的唯一出口。两处调用它：主进程收尸（pilot_on_exit）、
 * 协调循环的轮询分支（sched.c）。后者是"主进程早就走了、没有人会给我们
 * 送 SIGCHLD"的那条路 —— bgprocess 的子孙不是我们的子进程。
 * 写成两份的话，改一处漏一处，而漏掉的那份就是一个永远停在 stopping 的服务。 */
void pilot_stop_settle(service_t *s)
{
    const stop_cause_t cause = s->stop_cause;
    (void)state_go(&s->cur, W_STOPPED);
    console_release_done(s);
    s->daemon_pid = 0;
    s->stop_deadline_ms = 0;
    /* stop_cause 不清：DOWN 状态下它表示"上次为什么停的"，
     * 下一次 pilot_start 才清。和 dinit 的 stop_reason 一样 ——
     * "它停了"和"它怎么停的"是两个问题，后者查不到就没法排查。 */
    if (s->cg_ok) {
        /* 笼子已经空了，拆掉。拆不掉不是错误（可能是别的进程还在退），
         * 但目录留着会让下次 cgroup_open 走"清空重建"路径，仍然正确。 */
        if (cgroup_remove(s->cg_path) == 0) s->cg_ok = 0;
    }
    /* 降级档的停止日志必须带尾巴：这条"stopped"和 cgroup 档的"stopped"
     * 不是同一句话，读日志的人有权知道差别。 */
    svc_log(s, "%s%s",
            cause == SC_ESCALATED   ? "stopped (SIGKILL after timeout)" :
            cause == SC_DEPFAIL     ? "stopped (hard dependency lost)"   : "stopped",
            iso_tail(s));
}

void pilot_on_exit(service_t *s, int status, uint64_t now)
{
    s->status = status;
    s->pid    = 0;
    s->start_deadline_ms = 0;      /* 退出了，启动过程结束（成功或失败） */
    /* 注意：这里不放 console。"主进程退出"不等于"服务结束" —— 这条函数
     * 后半段有三条 return 是"主进程没了但服务还在"（bgprocess 组里还有人、
     * pid-file 说守护进程活着、smooth 待重拉）。释放点见下面各分支和
     * settle_exit。 */

    /* scripted 在 STARTING 里退出 = 启动脚本结束，退出码决定成败。
     * 必须在下面的通用退出处理之前：那套代码假设"退出 = 服务结束"，
     * 而这里退出恰恰意味着"服务刚开始"。 */
    if (s->type == ST_SCRIPTED && s->cur == S_STARTING) {
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            s->start_deadline_ms = 0;
            s->fail = F_NONE;
            (void)state_go(&s->cur, W_READY);
            console_release_start(s);
            svc_log(s, "start script ok -> up");
        } else if (s->skippable &&
                   WIFSIGNALED(status) && WTERMSIG(status) == SIGINT) {
            /* skippable：这一步被**外部** SIGINT 打断 = 跳过它、继续启动。
             * "跳过 fsck 照常开机"就是这件事。
             *
             * 不需要额外记"这个 SIGINT 是不是我们发的"：我们自己发的取消
             * （stop 请求、启动超时）都先把状态推到 STOPPING，压根不进这条分支 ——
             * 走到这里看的就是 cur == STARTING。多一个标记只会是摆设。 */
            s->fail = F_NONE;
            (void)state_go(&s->cur, W_READY);
            svc_log(s, "startup skipped (SIGINT)");
        } else {
            s->fail = WIFSIGNALED(status) ? F_SIGNALED : F_EXIT;
            svc_log(s, "start script failed");
            settle_exit(s, 0, status, now);
        }
        return;
    }

    /* pid-file 先读一次：下面两条"主进程没了但服务还在"的分支都要用它。
     * 只放在后一条里读的话，组里恰好还有活口时 daemon_pid 永远是 0 ——
     * 之后停止时就没有目标可发，服务停在 STOPPING 里反复 SIGKILL 一个空集合。 */
    if (s->cur == S_UP && s->type == ST_BGPROCESS && s->pid_file)
        (void)pilot_read_pidfile(s);

    /* bgprocess：主进程只是发射架。它退了、组里还有人，服务就还在跑。
     * 必须在 settle_group 之前拦下 —— 那一步会把组里的孙子当成"主进程
     * 留下的孤儿"杀掉，正好把 bgprocess 要守护的对象一个个清空。 */
    /* 只认 UP：STARTING 的语义是"已 fork，未确认"，那时主进程秒退
     * 是启动失败，不是"发射架正常退出"。 */
    if (s->cur == S_UP && s->type == ST_BGPROCESS && pilot_alive_in(s)) {
        s->probe_ms = now + PILOT_PROBE_MS;
        console_release_start(s);
        svc_log(s, "main exited, group alive (bgprocess)");
        return;
    }
    /* 组里没人了，但配了 pid-file 就再确认一次：daemon 可能 setsid 过两次，
     * 彻底脱离了这个进程组。读文件失败（没写、写坏、pid 已死）就当它真结束了。 */
    if (s->cur == S_UP && s->type == ST_BGPROCESS && s->daemon_pid > 0) {
        s->probe_ms = now + PILOT_PROBE_MS;
        console_release_start(s);
        svc_log(s, "main exited, pid-file says %d alive", (int)s->daemon_pid);
        return;
    }

    /* smooth-recovery：没进停止流程（cur 还是 UP），进程却没了。
     *
     * 状态一个字不动、依赖者什么都不知道，过一会儿就地重拉。这是它和
     * 普通 restart 的唯一差别：普通 restart 要经过 STOPPING/DOWN，
     * 依赖者看得见，会跟着停一下再起。
     *
     * 必须放在 settle_group 之前：那一步会把笼子拆了、组里剩下的清掉，
     * 而 smooth 的前提恰恰是"服务没停过"，笼子和组都该原样留着。 */
    if (s->smooth && s->cur == S_UP &&
        (s->type == ST_PROCESS || s->type == ST_BGPROCESS)) {
        s->pgid = 0;               /* 主进程没了，pgid 指向的东西也可能已经被复用 */
        s->daemon_pid = 0;
        s->restarts++;
        /* 重启上限照样管 —— smooth 是"要重启"的声明，不是"无限重启"的许可。
         * 到了上限就必须降级：一个永远起不来的服务挂在 UP 上，
         * 比停机更糟，依赖者会一直以为后端在。 */
        if (pilot_restart_over_limit(s, now)) {
            (void)state_go(&s->cur, W_GAVE_UP);
            s->settled = 1;
            svc_log(s, "exited, smooth recovery gave up (max restarts)");
            return;
        }
        s->next_ms = now + pilot_backoff_ms(s);
        svc_log(s, "exited (%s), smooth recovery pending",
                WIFSIGNALED(status) ? "signaled" : "code");
        return;
    }

    /* 不在停止流程里时才立刻清；停止流程有自己的宽限期，不能在这里抢跑。 */
    if (s->cur != S_STOPPING)
        settle_group(s);

    const int ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;

    /* oneshot 跑成功就再也不会 UP 了，但依赖它的服务等的是"这件事做完了"，
     * 不是"它还在跑"。done 就是这个事实的载体。 */
    if (ok && s->type == ST_ONESHOT)
        s->done = 1;

    /* 显式停止：唯一能进 STOPPING→DOWN 而不重启的路径 */
    if (s->cur == S_STOPPING) {
        /* 主进程走了，但笼子里还有它的子孙。落 DOWN 就是撒谎：
         * DOWN 的意思是"这里没有活着的东西"。留在 STOPPING 等宽限期，
         * 到期由 reconcile 用 cgroup.kill 一起清掉。 */
        if (pilot_alive_in(s)) {
            if (!s->sig_proc_only) {
                svc_log(s, s->cg_ok ? "main exited, children still in cgroup"
                                    : "main exited, children still in pgroup");
                return;
            }
            /* signal-process-only 下，停止的完成判据退回"只看主进程" ——
             * 否则配了这个键的服务永远停在 STOPPING：它说的"后代不归你管"
             * 和这里的"必须等后代死光"是直接矛盾的。剩下的变孤儿，
             * 必须说出来，不能让日志看起来像干净停止。 */
            svc_log(s, "stopped, descendants left running (signal-process-only)");
        }
        pilot_stop_settle(s);
        return;
    }

    settle_exit(s, ok, status, now);
}

/* 这次退出现在算不算"失败"。和"干净退出"（ok）不是一回事：
 * failure-conditions = none 时两者可以同时为假 —— 进程确实是崩的，
 * 但这个服务不把这当失败（常驻的登出监控、oneshot 的探测之类）。 */
static int exit_failed(const service_t *s, int status)
{
    if (s->fail_cond == FC_NONE) return 0;
    if (status < 0) return 1;                 /* 组空了但不知道原因：按失败算 */
    if (s->fail_cond == FC_PROCESS_STOPS) return 1;
    if (WIFSIGNALED(status)) {
        /* dinit：这几个信号是"故意终止"，不算服务坏了。 */
        switch (WTERMSIG(status)) {
        case SIGHUP: case SIGINT: case SIGUSR1: case SIGUSR2: case SIGTERM:
            return 0;
        default:
            return 1;
        }
    }
    return !(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* 进程没了之后该怎么办：重启策略、次数上限、退避。
 * 两条路都要走它：正常收到 SIGCHLD，和 bgprocess 发现组空了。 */
static void settle_exit(service_t *s, int ok, int status, uint64_t now)
{
    /* 服务到这里就是真的结束了 —— console 的唯一无条件释放点。 */
    console_release_done(s);

    /* 服务到这里就是真的结束了：daemon_pid 必须清掉。
     * 不清的话下次启动会拿着旧 pid 去判活，而那个 pid 可能已经被
     * 系统分配给一个完全无关的进程 —— 于是"服务没起来"看起来像"还在跑"。 */
    s->daemon_pid = 0;

    const int failed = exit_failed(s, status);
    const int signaled = status >= 0 && WIFSIGNALED(status);
    int want_restart = (s->restart == RS_ALWAYS) ||
                       (failed && s->restart == RS_ON_FAIL);
    if (ok && s->type == ST_ONESHOT)
        want_restart = 0;

    /* ---- 不重启 ---- */
    if (!want_restart) {
        /* 失败但决定不重启：状态落 DOWN，fail 原因留下来 ——
         * 否则 status 里只有一个 down，看不出上次是正常退出还是挂了。 */
        if (failed)
            s->fail = signaled ? F_SIGNALED : F_EXIT;
        (void)state_go(&s->cur, W_EXITED);
        s->settled = 1;                   /* restart=never 的结束不是"用户要停" */
        svc_log(s, ok ? "exited ok%s" : "failed, no restart%s", iso_tail(s));
        return;
    }

    /* ---- 要重启：先看次数 ---- */
    s->restarts++;
    if (pilot_restart_over_limit(s, now)) {
        (void)state_go(&s->cur, W_GAVE_UP);
        s->settled = 1;
        svc_log(s, "gave up (max restarts)");
        return;
    }

    if (ok) {
        /* RS_ALWAYS 下的正常退出：不标 FAILED（服务没坏），落 DOWN 带退避 */
        (void)state_go(&s->cur, W_EXITED_RETRY);
        s->next_ms = now + pilot_backoff_ms(s);
        svc_log(s, "exited ok -> restart scheduled");
        return;
    }

    if (failed)
        s->fail = signaled ? F_SIGNALED : F_EXIT;
    (void)state_go(&s->cur, W_EXITED_FAILED);
    s->next_ms = now + pilot_backoff_ms(s);
    svc_log(s, "failed -> retry scheduled");
}

void pilot_group_gone(service_t *s, uint64_t now)
{
    /* 组空了。没有收尸，所以退出码不可知 —— 按"非 0"处理：
     * 一个不知道怎么就没了的东西，不该被记成正常退出。 */
    s->probe_ms = 0;
    s->pid      = 0;
    /* 组空了，笼子也该拆。拆不掉不算错：目录留着，下次 cgroup_open
     * 走"清空重建"的路径，仍然正确。 */
    if (s->cg_ok && cgroup_remove(s->cg_path) == 0) s->cg_ok = 0;
    settle_exit(s, 0, -1, now);   /* 组空了，没有具体 status */
}

int pilot_stop(service_t *s, uint64_t now)
{
    return pilot_stop_why(s, now, W_STOP);
}

int pilot_stop_why(service_t *s, uint64_t now, why_t why)
{
    if (s->cur != S_UP && s->cur != S_STARTING)
        return 0;

    if (s->type == ST_SCRIPTED) {
        if (state_go(&s->cur, why) < 0) return -EPERM;
        s->stop_cause        = (why == W_DEPS_LOST) ? SC_DEPFAIL : SC_REQUEST;
        s->start_deadline_ms = 0;
        s->stop_deadline_ms  = now + s->stop_timeout_ms;

        if (!s->stop_argv) {
            /* 没有停止脚本 = 没有要等的东西。停在 STOPPING 等一件不会发生的事，
             * 只能等到宽限期然后 SIGKILL 一个不存在的进程。 */
            (void)state_go(&s->cur, W_STOPPED);
            s->stop_deadline_ms = 0;
            svc_log(s, "down (scripted, no stop-command)");
            return 0;
        }

        /* 停止脚本的输出也走同一套收集，不然 "为什么停不掉" 就只能靠猜。 */
        const int om = (s->out_mode == OUT_JOURNAL || s->out_mode == OUT_BUFFER) ? PRIM_OUT_PIPE
                     : (s->out_mode == OUT_DISCARD) ? PRIM_OUT_NULL
                     : PRIM_OUT_NONE;
        pid_t p = 0;
        int rd = -1;
        if (s->out_r >= 0) { close(s->out_r); s->out_r = -1; s->out_reg = 0; s->out_len = 0; }
        /* 就绪管道同理：停都停了，还等着它说"我准备好了"没有意义。
         * 不关的话它一直挂在 epoll 里，而且服务重启时这份旧读端
         * 会被当成新进程的 —— 一个永远等不到写端的幽灵。 */
        if (s->ready_r >= 0) { close(s->ready_r); s->ready_r = -1; s->ready_reg = 0; }
        int r = prim_spawn_at(s->stop_argv, s->envp, NULL,
                              s->working_dir, om, &rd, &p);
        if (r < 0) {
            /* 停不下来比停得慢更糟：脚本都起不来，就别等了。 */
            (void)state_go(&s->cur, W_STOPPED);
            s->stop_deadline_ms = 0;
            svc_log(s, "stop script exec failed, down anyway");
            return r;
        }
        s->out_r = rd;
        s->out_owner_pid = p;
        s->pid  = p;
        s->pgid = p;
        svc_log(s, "stop script running");
        return 0;
    }

    if (s->type == ST_INTERNAL || s->type == ST_TRIGGERED) {
        /* 没有进程可等，一步到 DOWN。不走 STOPPING：
         * "已发 SIGTERM，等宽限期"对这里是假话。 */
        s->stop_cause = (why == W_DEPS_LOST) ? SC_DEPFAIL : SC_REQUEST;
        (void)now;
        if (state_go(&s->cur, W_STOPPED) < 0)
            return -EPERM;
        svc_log(s, "down (%s)", s->type == ST_TRIGGERED ? "triggered" : "internal");
        return 0;
    }

    if (state_go(&s->cur, why) < 0)
        return -EPERM;

    /* 宽限期从这里起算。它是 STOPPING 唯一通向 DOWN 的出边 ——
     * 没有它，不理 SIGTERM 的服务永远停在这里，start 也救不回来。 */
    /* 为什么停是给日志看的：SC_REQUEST 和 SC_DEPFAIL 都走同一套 SIGTERM →
     * SIGKILL，区别只在读日志的人要不要去查"谁让它停的"。 */
    s->stop_cause       = (why == W_DEPS_LOST) ? SC_DEPFAIL : SC_REQUEST;
    s->start_deadline_ms = 0;      /* 有人叫它停，启动超时不再有意义 */
    s->stop_deadline_ms = now + s->stop_timeout_ms;

    /* oneshot 被要求停，"跑完过"这件事作废 —— 它的完成状态会被清掉重来
     * （prepared-by 就靠这个让准备工作真的重做）。不清的话，停掉再起时
     * 依赖者看到的还是"已经做完了"，准备工作等于没做。 */
    if (s->type == ST_ONESHOT) s->done = 0;

    /* -1 是 term-signal = none：dinit 允许"一个信号都不发，让它自己发现该退"。
     * 0 是没配 → 默认 SIGTERM。两者必须分开：none 是有意为之，不能因为 0
     * 是假值就悄悄变回 SIGTERM。 */
    /* 配了停止命令就先跑它，一个信号都不发。dinit 原话是 "instead of
     * signalling the service process" —— 不是"发完信号再跑一下"。
     * 两条路都走的话，"到底是谁把它停掉的"在日志里永远说不清。 */
    if (s->stop_argv && s->type != ST_SCRIPTED && !s->stop_ran) {
        s->stop_ran        = 1;
        s->stop_saved_pid  = s->pid;
        s->stop_saved_pgid = s->pgid;
        const int om = (s->out_mode == OUT_JOURNAL || s->out_mode == OUT_BUFFER) ? PRIM_OUT_PIPE
                     : (s->out_mode == OUT_DISCARD) ? PRIM_OUT_NULL
                     : PRIM_OUT_NONE;
        if (s->out_r >= 0) {
            close(s->out_r);
            s->out_r = -1;
            s->out_reg = 0;
            s->out_len = 0;
        }
        if (s->ready_r >= 0) { close(s->ready_r); s->ready_r = -1; s->ready_reg = 0; }
        pid_t sp = 0;
        int rd = -1;
        int sr = prim_spawn_at(s->stop_argv, s->envp, NULL,
                               s->working_dir, om, &rd, &sp);
        if (sr < 0) {
            /* 停止命令起不来，退回发信号 —— 一条起不来的脚本不该让服务
             * 卡在 STOPPING 等宽限期。日志要留痕，否则读的人会以为
             * "stop-command 生效了"。 */
            s->stop_ran = 0;
            svc_log(s, "stop command cannot start (%d), falling back to signal", sr);
        } else {
            s->out_r         = rd;
            s->out_owner_pid = sp;
            /* s->pid 让位给脚本：收尸靠它匹配（svcmgr 的 svc_find 按 pid）。
             * 原进程的 pid 在 stop_saved_pid 里，宽限期到了靠它清场。 */
            s->pid = sp;
            svc_log(s, "stop command running (pid %d)", (int)sp);
            return 0;
        }
    }

    const int tsig = s->term_sig < 0 ? 0 : (s->term_sig ? s->term_sig : SIGTERM);

    /* none 不是"发 0 号信号"（那只是探活，什么也不做）。直接进超时等
     * SIGKILL —— stop_deadline_ms 上面已经设好了，主循环会来收。 */
    if (tsig == 0) return 0;

    if (s->pid > 0) {
        int r = prim_kill(s->pid, tsig);
        if (r == 0 || r == -ESRCH)
            return 0;               /* ESRCH = 已死，等 SIGCHLD 收尸 */
        return r;
    }
    /* 主进程已经走了，只剩 bgprocess 组里的孙子。它们是这个服务的一部分，
     * 停止请求当然要发到整个组（prim_kill 只杀单进程）。
     *
     * signal-process-only 去掉的是"进程组"这个集合，不是"服务进程"。
     * 所以这里只跳过组，**不能 return** —— 下面 pid-file 里的真身还要发：
     * 它是这个服务的身份，不是一堆后代。上一版写成 return，结果是软停止
     * 不碰真身、硬杀却照杀，两条路径对同一个键的理解不一样。 */
    if (s->pgid > 0 && !s->sig_proc_only) {
        if (kill(-s->pgid, tsig) == 0) return 0;
        /* ESRCH = 组里已经没人了。不能就此收工：daemon 可能 setsid 逃出了
         * 这个组，它还在跑，只是不在这组里 —— 继续往 pid-file 找。 */
        if (errno != ESRCH) return -errno;
    }
    /* 组也没了，只剩 pid-file 里的真身。 */
    if (s->daemon_pid > 0) {
        int r = prim_kill(s->daemon_pid, tsig);
        if (r == 0 || r == -ESRCH) return 0;
        return r;
    }
    return 0;
}
