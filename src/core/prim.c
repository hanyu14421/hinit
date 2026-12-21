#include "core/prim.h"
#include "core/parse.h"
#include <grp.h>
#include <limits.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

/* 子进程里落地身份与限额。返回 0 或 errno（返回原值，不取负 ——
 * 调用方拿到的是"errno 语义"，不是本项目的 -errno 约定，因为它只在
 * 子进程内部用，跨过 fork 之后没人关心约定）。 */
#ifndef HINIT_USE_NSS_GROUPS
/* 静态 glibc 专用：不调 libc 的 initgroups，自己读 /etc/group 聚合附加组，
 * 格式 name:passwd:gid:member1,member2。
 *
 * 不是调不了。glibc 2.34 起 files 后端已经编进 libc，静态链接调 initgroups
 * 只有一个「requires at runtime the shared libraries」的通用警告，实测能跑
 * （docs/identity.md 有命令与输出）。准确的边界是「外部后端」：ldap / sss
 * 仍要运行时 dlopen libnss_*.so.2，initramfs 里没有那些 .so。所以这里读文件
 * —— 附加组只取决于那份 /etc/group，不取决于运行期能否 dlopen。
 *
 * 其余构建（glibc 动态、musl 动态与静态）都走 libc 的 initgroups：
 * dinit 的 run-as 写名字时要求"按系统组数据库初始化附加组"，在 musl 上那份
 * dinit 用的正是 musl 的 initgroups（内部会问 nscd、再自己读 /etc/group），
 * 和配置语义对齐优先。这条路径每次 spawn 都跑，代价写在 docs/identity.md。 */
static int fill_groups_local(const char *user, gid_t base)
{
    enum { MAXG = 64 };
    gid_t list[MAXG];
    int n = 0;
    list[n++] = base;

    char buf[65536];
    const int rc = prim_read_file("/etc/group", buf, sizeof buf);
    if (rc > 0) {
        for (char *p = buf; p && *p; ) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            char *next = nl ? nl + 1 : NULL;

            char *f[4];
            int nf = 0;
            f[nf++] = p;
            for (char *q = p; *q && nf < 4; q++)
                if (*q == ':') { *q = '\0'; f[nf++] = q + 1; }

            if (nf >= 4) {
                int hit = 0;
                for (char *m = f[3]; m && *m; ) {
                    char *c = strchr(m, ',');
                    if (c) *c = '\0';
                    if (!strcmp(m, user)) { hit = 1; break; }
                    m = c ? c + 1 : NULL;
                }
                if (hit) {
                    /* 解析不出来就跳过这一行，绝不当成 0 —— 0 是 root 组，
                     * 一行坏掉的 /etc/group 会把服务塞进 root 组。 */
                    unsigned long gv = 0;
                    if (parse_uint(f[2], 0xfffffffeUL, &gv) == 0) {
                        const gid_t g = (gid_t)gv;
                        int dup = 0;
                        for (int i = 0; i < n; i++) if (list[i] == g) dup = 1;
                        if (!dup && n < MAXG) list[n++] = g;
                    }
                }
            }
            p = next;
        }
    }
    return setgroups((size_t)n, list);
}
#endif

spawn_opts_t spawn_opts_blank(void)
{
    spawn_opts_t o;
    memset(&o, 0, sizeof o);
    o.uid = (uid_t)-1;
    o.gid = (gid_t)-1;
    o.nice = SPAWN_INT_UNSET;
    o.oom_adj = SPAWN_INT_UNSET;
    o.nofile_soft = -1;
    o.nofile_hard = -1;
    o.listen_fd = -1;
    o.ioprio = -1;
    o.log_uid = (uid_t)-1;
    o.log_gid = (gid_t)-1;
    o.ready_w = -1;
    o.out_fd = -1;
    o.in_fd = -1;
    o.ready_fd = -1;
    o.console_fd = -1;
    for (int i = 0; i < 3; i++) { o.rl_soft[i] = -1; o.rl_hard[i] = -1; }
    return o;
}

static int child_limits(const spawn_opts_t *o)
{
    if (o->nice != SPAWN_INT_UNSET &&
        setpriority(PRIO_PROCESS, 0, o->nice) < 0)
        return errno;                       /* 负 nice 要 CAP_SYS_NICE */

    if (o->oom_adj != SPAWN_INT_UNSET) {
        int fd = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
        if (fd < 0) return errno;
        char b[8];
        const int n = snprintf(b, sizeof b, "%d", o->oom_adj);
        const ssize_t w = write(fd, b, (size_t)n);
        const int e = errno;
        close(fd);
        if (w != (ssize_t)n) return e ? e : EIO;
    }

    if (o->nofile_soft >= 0) {
        struct rlimit rl;
        rl.rlim_cur = (rlim_t)o->nofile_soft;
        rl.rlim_max = (rlim_t)(o->nofile_hard >= 0 ? o->nofile_hard : o->nofile_soft);
        if (setrlimit(RLIMIT_NOFILE, &rl) < 0) return errno;
    }

    /* 其余三项 rlimit。dinit 的 rlimit-core / rlimit-data / rlimit-addrspace。
     * 逐项设，不是"一次设一组" —— 只配了 core 的服务不该顺带把 data 改成 0。
     * 哨兵是 -1 而不是 0：core 0 是"禁 core dump"，运维真的会这么配，
     * 用 0 表示"没配"会让"我要禁"和"我不管"变成同一件事。 */
    static const int which[3] = { RLIMIT_CORE, RLIMIT_DATA, RLIMIT_AS };
    for (int i = 0; i < 3; i++) {
        /* -1 是"没配"，-2 是 unlimited。判据必须写着 == -1：
         * 写成 < 0 会把 unlimited（-2）当成"没配"直接跳过 ——
         * 一个 rlimit-addrspace = unlimited 的服务会被悄悄限成默认值，
         * 而且日志里什么都不会出现。 */
        if (o->rl_soft[i] == -1) continue;
        struct rlimit rl2;
        rl2.rlim_cur = (rlim_t)o->rl_soft[i];
        rl2.rlim_max = (rlim_t)(o->rl_hard[i] != -1 ? o->rl_hard[i] : o->rl_soft[i]);
        if (setrlimit(which[i], &rl2) < 0) return errno;
    }

    /* ioprio 要 CAP_SYS_ADMIN 才能设 realtime 类，best-effort 不要特权。
     * 一律放在降权之前设：降权之后再调，realtime 那档就只剩 EPERM。 */
    if (o->ioprio >= 0) {
        if (syscall(SYS_ioprio_set, 1 /* IOPRIO_WHO_PROCESS */, 0, o->ioprio) < 0)
            return errno;
    }

    /* capabilities 排在降权之前，而且是 no-new-privs 之前：
     * 三步内核对 privileged 的要求是 CAP_SETPCAP，降权之后就没了；
     * no-new-privs 虽然不阻止 capset，但它的语义是"从这里开始不再获得
     * 新特权"，把"给服务一个 ambient 能力"放在它后面读起来就是自相矛盾的。 */
    if (o->caps.set) {
        const int ce = caps_apply(&o->caps);
        if (ce) return ce;
    }

    /* securebits 紧跟 capabilities：它是配套的一组位，改的是"exec 时内核
     * 怎么算 permitted"（noroot / no-setuid-fixup），本身不带任何权限。
     * 只能在降权之前设 —— locked 位要 CAP_SETPCAP。 */
    if (o->secbits.set) {
        const int se = secbits_apply(&o->secbits);
        if (se) return se;
    }

    /* no-new-privs 必须早于 exec，也早于降权：它锁的是"从此不再获得新特权"，
     * 降权本身不需要特权，所以放在前面不会误伤，而且即使降权那步失败，
     * 这个锁也已经落下了。 */
    if (o->no_new_privs && prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0)
        return errno;

    /* 降权放最后一步，上面几项都要特权，降完就再也改不回来。
     * 清附加组不能省：只 setuid 的话，进程还留在 root 的组里，
     * 组可读的配置文件照样能改 —— 降权降了个寂寞。 */
    if (o->uid != (uid_t)-1 || o->gid != (gid_t)-1) {
        /* 这里必须分两条路，混成一条就会错一边：
         *
         *   写名字（run-as = postgres）→ initgroups。服务需要它该有的附加组，
         *     否则 /var/lib/postgresql、/var/log/nginx 这类目录进不去。
         *     以前一律 setgroups(0)，安全上更严但服务真跑不起来。
         *
         *   写数字（run-as = 1000）→ setgroups(0)。没有名字可查，不能猜。
         *
         * 两条路都不保留调用者的组：只 setuid 不清组，进程还留在 root 的
         * 附加组里，组可读的文件照样能改 —— 半降权比不降更危险，因为配置
         * 上看起来已经降了。 */
        if (o->user_name && o->user_name[0]) {
            const gid_t base = o->gid != (gid_t)-1 ? o->gid : 0;
#ifdef HINIT_USE_NSS_GROUPS
            if (initgroups(o->user_name, base) < 0) {
                /* 静态构建 / 缺 nsswitch.conf 时 initgroups 会失败。这时退回
                 * "只有主组"：少给组，但不至于让本来能跑的服务起不来。
                 * 组不全这件事服务自己有数（它就是跑不起来），比 init 直接
                 * 拒绝启动要好。 */
                if (setgroups(1, &base) < 0) return errno;
            }
#else
            /* 自己读 /etc/group —— 和 lookup_group 的文件分支同源，
             * 两条路径对外行为必须一致。 */
            if (fill_groups_local(o->user_name, base) < 0) return errno;
#endif
        } else {
            if (setgroups(0, NULL) < 0) return errno;
        }
    }
    if (o->gid != (gid_t)-1 && setgid(o->gid) < 0) return errno;
    if (o->uid != (uid_t)-1 && setuid(o->uid) < 0) return errno;
    return 0;
}

int prim_spawn(char *const argv[], char *const envp[], const char *join_file,
               int out_mode, int *out_rd, pid_t *out_pid)
{
    return prim_spawn_at(argv, envp, join_file, NULL, out_mode, out_rd, out_pid);
}

int prim_spawn_at(char *const argv[], char *const envp[], const char *join_file,
                  const char *wd, int out_mode, int *out_rd, pid_t *out_pid)
{
    /* 必须从 spawn_opts_blank() 起步，不能用 { 指定字段 } 那种写法。
     * 这条路径（stop script 走的正是它）原先自己列了 6 个哨兵，
     * 加了 rl_soft/ioprio/log_uid 之后，没列到的字段是 0 —— 于是
     * stop-command 里跑的任何程序都继承了 rlimit-core=0、data=0、AS=0，
     * malloc 不到一页就死，而 init 只看到"停止脚本退得很快"。
     * 症状和原因隔了三个模块，查出来全靠这里被读了一遍。 */
    spawn_opts_t o = spawn_opts_blank();
    o.wd        = wd;
    o.join_file = join_file;
    o.out_mode  = out_mode;
    return prim_spawn_opts(argv, envp, &o, out_rd, out_pid);
}

int prim_spawn_opts(char *const argv[], char *const envp[],
                    const spawn_opts_t *o, int *out_rd, pid_t *out_pid)
{
    const char *wd        = o->wd;
    const char *join_file = o->join_file;
    const int   out_mode  = o->out_mode;
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) < 0)
        return -errno;

    int op[2] = { -1, -1 };
    if (out_mode == PRIM_OUT_PIPE) {
        /* 写端保持阻塞（子进程写满时该死等，而不是丢日志）；
         * 读端在父进程侧设成非阻塞，主循环才能一次读完不卡住。 */
        if (pipe2(op, O_CLOEXEC) < 0) {
            int e = errno;
            close(pfd[0]); close(pfd[1]);
            return -e;
        }
    }

    /* 激活 socket 的环境要在这里拼好：子进程 exec 用的是 envp，
     * setenv 改的是 environ，两者不是一回事 —— 在子进程里 setenv 再 execvpe
     * 等于白设。LISTEN_PID 只能等 fork 之后才知道，所以留一格占位、
     * 由子进程原地改写（缓冲在同一份 COW 页里）。 */
    char **ep = (char **)envp;
    /* 这份环境是不是我们分配的。比"ep 和 envp 的指针值是否相等"直白，
     * 也省掉 char** ↔ void* 的多级转换 —— 那几处在 clang-tidy 里报的
     * 正是"你其实想比较的是所有权，不是地址"。 */
    int ep_owned = 0;
    char lpid[32];
    char lname[96];
    char rname[64];
    if (o->listen_fd >= 0 || o->ready_name) {
        size_t n = 0;
        if (envp) while (envp[n]) n++;
        ep = (char **)calloc(n + 5, sizeof *ep);
        if (!ep) {
            close(pfd[0]); close(pfd[1]);
            if (op[0] >= 0) { close(op[0]); close(op[1]); }
            return -ENOMEM;
        }
        ep_owned = 1;
        for (size_t i = 0; i < n; i++) ep[i] = envp[i];
        if (o->listen_fd >= 0) {
            ep[n]     = (char *)"LISTEN_FDS=1";
            snprintf(lname, sizeof lname, "LISTEN_FDNAMES=%s",
                     o->listen_name ? o->listen_name : "hinit");
            ep[n + 1] = lname;
            ep[n + 2] = lpid;        /* 内容在子进程里填 */
            n += 3;
        }
        if (o->ready_name) {
            /* 先写 "NAME="，号码子进程才知道，补在后面。
             * 和 lpid 同一个道理：缓冲在 COW 页里，ford 之后两份。 */
            (void)snprintf(rname, sizeof rname, "%s=", o->ready_name);
            ep[n++] = rname;
        }
        ep[n] = NULL;
    }

    pid_t p = fork();
    if (p < 0) {
        int e = errno;
        close(pfd[0]); close(pfd[1]);
        if (op[0] >= 0) { close(op[0]); close(op[1]); }
        /* NOLINT：free 的参数是 void *，所以任何 char ** 走到这里都算一次
         * 多级转换 —— 这是标准库接口的形状，不是我们能改的。 */
        if (ep_owned) free(ep);   // NOLINT(bugprone-multi-level-implicit-pointer-conversion)
        return -e;
    }

    if (p == 0) {
        /* 子进程：这四步任何一步漏掉都会变成"服务收不到自己的子进程"。 */
        close(pfd[0]);

        /* fd 3 要让给激活 socket。内部管道很可能正好占着 3
         * （pipe2 拿的是最小空闲 fd），dup2 上去会把手握管道踩掉 ——
         * 表现是"启动成功但父进程永远等不到握手"。先把它们挪到高位。 */
        int hfd = pfd[1];
        int ofd = (out_mode == PRIM_OUT_PIPE) ? op[1] : -1;
        if (o->listen_fd >= 0) {
            if (hfd == 3) { hfd = fcntl(3, F_DUPFD_CLOEXEC, 10); close(3); }
            if (ofd == 3) { ofd = fcntl(3, F_DUPFD_CLOEXEC, 10); close(3); }
            if (o->listen_fd != 3) {
                if (dup2(o->listen_fd, 3) < 0) _exit(127);
                close(o->listen_fd);
            }
            /* dup2 会清 FD_CLOEXEC；本来就是 3 的情况要自己清 */
            (void)fcntl(3, F_SETFD, 0);
            (void)snprintf(lpid, sizeof lpid, "LISTEN_PID=%d", (int)getpid());
        }
        const int hwr = (o->listen_fd >= 0) ? hfd : pfd[1];
        const int outw = (o->listen_fd >= 0) ? ofd : op[1];
        /* 脱离终端。setsid 顺带让子进程成为新进程组的组长 ——
         * 没有 cgroup 时，降级路径靠 kill(-pid) 杀整组，所以这一条是承重的。
         * setsid 只在"调用者已是组长"时才失败，fork 出来不可能，兜底一次。 */
        if (setsid() < 0) (void)setpgid(0, 0);
        sigset_t empty;
        sigemptyset(&empty);
        (void)sigprocmask(SIG_SETMASK, &empty, NULL);   /* 恢复 mask（父进程屏蔽了 SIGCHLD） */

        /* 信号处置也要复位。掩码只管"暂存"，处置是另一回事：
         * 被 SIG_IGN 掉的信号在 exec 之后仍然是 SIG_IGN，而且 POSIX 规定
         * shell 不能 trap 一个启动时就已忽略的信号 —— 于是服务里的 trap
         * 静默失效，term-signal 发下去也没人接。
         *
         * 这不是假想：由 `cmd &` 或 docker run -d 之类的父进程启动时，
         * SIGINT/SIGQUIT 天生就是 SIG_IGN。init 的职责是给服务一份干净的
         * 开始，所以这几个在这里复位成默认动作。
         *
         * SIGPIPE 也在列表里，但理由不同：init 自己必须忽略它（控制面
         * 的客户端可以在写完请求后立刻挂断，见 svcmgr_run 里那段），
         * 而"SIG_IGN 跨 exec 保留"意味着不复位就会把 init 的选择强加给
         * 每一个服务。服务自己想忽略是合法用法，但那是它自己的决定。 */
        static const int reset[] = { SIGINT, SIGQUIT, SIGHUP, SIGTERM, SIGCHLD, SIGPIPE };
        for (size_t ri = 0; ri < sizeof reset / sizeof reset[0]; ri++)
            (void)signal(reset[ri], SIG_DFL);

        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) { dup2(devnull, 0); close(devnull); }

        /* 别人的输出当我的输入（consumer-of）。必须排在 /dev/null 之后 ——
         * 先接管道再被 /dev/null 踩掉，服务就读不到任何东西了。 */
        if (o->in_fd >= 0) {
            (void)dup2(o->in_fd, STDIN_FILENO);
            if (o->in_fd > STDERR_FILENO) close(o->in_fd);
        }

        /* 输出重定向放在 exec 之前：服务在哪一行崩的，那一行就在日志里。
         * dup2 会清掉 O_CLOEXEC，所以 exec 之后 1/2 还在；原件自己关掉。
         * 两个流接同一个写端 —— 同一 inode、同一写偏移，顺序天然保留。 */
        if (out_mode == PRIM_OUT_PIPE) {
            close(op[0]);
            (void)dup2(outw, STDOUT_FILENO);
            (void)dup2(outw, STDERR_FILENO);
            if (outw > STDERR_FILENO) close(outw);
        } else if (out_mode == PRIM_OUT_FILE) {
            /* 追加打开：服务的日志跨重启要连续，truncate 等于每次重启
             * 把上一次崩溃前的最后几行擦掉 —— 那正是最该留着的那几行。 */
            int lf = open(o->log_path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC,
                          (mode_t)(o->log_mode & 07777));
            if (lf < 0) _exit(127);
            /* 属主改不了就继续：一个 root 能写、服务读不了权限的日志，
             * 比"服务因为改不了属主而起不来"要好。这条不是安全边界。 */
            if (o->log_uid != (uid_t)-1 || o->log_gid != (gid_t)-1)
                (void)!fchown(lf, o->log_uid, o->log_gid);
            (void)dup2(lf, STDOUT_FILENO);
            (void)dup2(lf, STDERR_FILENO);
            if (lf > STDERR_FILENO) close(lf);
        } else if (out_mode == PRIM_OUT_NULL) {
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) {
                (void)dup2(dn, STDOUT_FILENO);
                (void)dup2(dn, STDERR_FILENO);
                if (dn > STDERR_FILENO) close(dn);
            }
        }

        /* log-type = pipe 的写端。排在这里的理由和上面一样：别被 console 踩。 */
        if (o->out_fd >= 0) {
            (void)dup2(o->out_fd, STDOUT_FILENO);
            (void)dup2(o->out_fd, STDERR_FILENO);
            if (o->out_fd > STDERR_FILENO) close(o->out_fd);
        }

        /* console 覆盖 0/1/2，必须排在 /dev/null 和 out_mode 之后 ——
         * 那两处都会 dup2 到 0/1/2，先接 console 再被踩等于没接。
         * 一个在 console 上的服务，输入输出就是终端本身，没有第二份。 */
        if (o->console_fd >= 0) {
            (void)dup2(o->console_fd, STDIN_FILENO);
            (void)dup2(o->console_fd, STDOUT_FILENO);
            (void)dup2(o->console_fd, STDERR_FILENO);
            if (o->console_fd > STDERR_FILENO) close(o->console_fd);
        }

        /* 就绪管道：交给服务，然后让它活到 exec。
         * 这里必须在输出重定向之后做 —— dup2 到 1/2 的路径会把原来的
         * fd 关掉，先安置好再被踩就白安置了（虽然实际号码不冲突，
         * 但顺序依赖不该靠"号码恰好不同"来成立）。 */
        if (o->ready_w >= 0) {
            if (o->ready_name) {
                /* pipevar：号码由我们挑，>= 4 避开 0/1/2 和可能的 3。
                 * F_DUPFD 不带 CLOEXEC，exec 之后还在 —— 这正是要的。 */
                const int t = fcntl(o->ready_w, F_DUPFD, 4);
                if (t < 0) _exit(127);
                close(o->ready_w);
                const size_t rl = strlen(rname);
                (void)snprintf(rname + rl, sizeof rname - rl, "%d", t);
            } else if (o->ready_fd != o->ready_w) {
                if (dup2(o->ready_w, o->ready_fd) < 0) _exit(127);
                close(o->ready_w);
                (void)fcntl(o->ready_fd, F_SETFD, 0);   /* dup2 已清，这里是兜底 */
            } else {
                (void)fcntl(o->ready_fd, F_SETFD, 0);   /* 原号就是目标号：CLOEXEC 得自己清 */
            }
        }

        /* 投名状必须排在降权之前。cgroup.procs 属于 root，run-as 之后
         * 再写就是 EACCES —— 而这里写失败只是静默跳过，于是笼子看着
         * 建好了（cg_ok = 1），里面一个人都没有：
         *   - settle_group 数出来 0 个成员，认为"这个服务没有后代"，不杀；
         *   - pilot_kill_hard 走 cgroup.kill 杀空目录，什么都没杀到。
         * 结果是 run-as + cgroup 的组合既停不干净、也没有任何报错，
         * 比没有笼子更糟：它宣称了一件没发生的事。
         *
         * 写失败仍然不阻止启动 —— 没有笼子的服务还能跑，只是杀不干净
         * 它的后代。但顺序错了会让笼子永远空着，那不是降级，是假的。 */
        if (join_file) {
            int jf = open(join_file, O_WRONLY | O_CLOEXEC);
            if (jf >= 0) {
                char b[24];
                int n = snprintf(b, sizeof b, "%d", (int)getpid());
                if (n > 0) (void)!write(jf, b, (size_t)n);
                close(jf);
            }
        }

        /* 身份与限额。任何一项设不上都必须让启动失败 —— 半个降权比不降
         * 更危险，因为配置文件已经声明了 run-as，运维会以为它生效了。 */
        int le = child_limits(o);
        if (le) {
            (void)!write(hwr, &le, sizeof le);
            _exit(127);
        }

        /* 切目录放在 exec 之前、投名状之前：失败要能通过握手管道报出去，
         * 让 pilot 看见"启动失败"而不是"服务起来了但行为诡异"。 */
        if (wd && chdir(wd) < 0) {
            int ce = errno;
            (void)!write(hwr, &ce, sizeof ce);
            _exit(127);
        }

        /* envp 为 NULL 才继承：有 envp 就彻底换掉环境。
         * 注意 execvpe 的 PATH 搜索用的是**调用者**的 PATH，不是 envp 里的 ——
         * 所以 command 写绝对路径才稳。 */
        if (envp || ep)
            execvpe(argv[0], argv, ep ? ep : envp);
        else
            execvp(argv[0], argv);
        int e = errno;
        (void)!write(hwr, &e, sizeof e);   /* 只有 exec 失败才走到这里 */
        _exit(127);
    }

    /* 父进程：等握手。成功则读到 EOF（管道被 exec 关掉），失败则读到 errno。 */
    if (ep_owned) free(ep);       // NOLINT(bugprone-multi-level-implicit-pointer-conversion)
    close(pfd[1]);
    /* 就绪管道的写端父进程也不能留：留一份，服务死了读端照样等不到 EOF，
     * 于是"服务已经没了"看起来像"它还在准备"。 */
    if (o->ready_w >= 0) close(o->ready_w);
    int e = 0;
    ssize_t n;
    do {
        n = read(pfd[0], &e, sizeof e);
    } while (n < 0 && errno == EINTR);
    close(pfd[0]);

    /* out_rd 声明成 NONNULL，编译器据此把 NULL 比较判成 bug；
     * 这里确实要写它，所以先断言一次再写。 */
    const int failed = (n > 0) ? -e : (n < 0 ? -errno : 0);
    if (failed) {
        (void)kill(p, SIGKILL);
        (void)waitpid(p, NULL, 0);   /* waive:C2 waive:C3 清理循环：只要 PID 不泄漏 status 就无用；对象已被 SIGKILL，短阻塞可接受 */
        if (out_mode == PRIM_OUT_PIPE) { close(op[0]); *out_rd = -1; }
        return failed;
    }

    if (out_mode == PRIM_OUT_PIPE) {
        close(op[1]);                       /* 父进程不留写端，否则永远等不到 EOF */
        (void)fcntl(op[0], F_SETFL, O_NONBLOCK);
        *out_rd = op[0];
    } else if (out_rd) {
        *out_rd = -1;
    }
    *out_pid = p;
    return 0;
}

int prim_pid_alive(pid_t p)
{
    if (p <= 0) return 0;

    /* 活着的意思是"还能干活"，不是"pid 还没被回收"。僵尸对 kill(pid, 0)
     * 照样成功 —— 而僵尸已经跑完了，只是在等收尸。把僵尸当活着，服务就会
     * 永远停在 UP（pid-file 里那个 pid 死了、但收尸的人还没来）。
     *
     * 没有 /proc 的 chroot 读不到 stat：这时退回 kill(0)。宁可乐观，
     * 也不能把活着的东西判死 —— 那会让服务被自己判成"结束了"。 */
    char path[32];
    char buf[256];
    int n = snprintf(path, sizeof path, "/proc/%d/stat", (int)p);
    if (n > 0 && (size_t)n < sizeof path) {
        n = prim_read_file(path, buf, sizeof buf);
        if (n > 0) {
            /* comm 里可以有空格和括号，所以从最后一个 ')' 往后找状态列 */
            const char *rp = strrchr(buf, ')');
            if (rp && rp[1] == ' ')
                return rp[2] != 'Z';
            return 1;              /* 读到了但格式不认，不敢据此说它死了 */
        }
    }
    return kill(p, 0) == 0;
}

int prim_reap(pid_t *out_pid, int *out_status)
{
    int st = 0;
    pid_t p;
    do {
        p = waitpid(-1, &st, WNOHANG);
    } while (p < 0 && errno == EINTR);

    if (p > 0)  { *out_pid = p; *out_status = st; return 0; }
    if (p == 0) return 1;          /* 还有子进程活着，只是没死 */
    /* ECHILD 和"暂时没有"不是一件事：前者是"现在没有子进程"，后者是"这一轮
     * 没有死掉的"。前者**不保证**以后也不会再有子进程 —— 之后再 fork 一样会出现，
     * 所以调用方不能把它当"永远"。
     * PID 1 里这个差别是判据：关机清理那条路（init.c 的 reap_until_quiet）靠它
     * 提前返回，排查"为什么还有进程没死"时混成一个值就少一条线索。 */
    if (errno == ECHILD) return 2;
    return -errno;
}

int prim_read_file(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    ssize_t n;
    do { n = read(fd, buf, cap - 1); } while (n < 0 && errno == EINTR);
    int e = errno;
    close(fd);
    if (n < 0) return -e;
    buf[n] = '\0';
    return (int)n;
}

int prim_write_str(const char *path, const char *s)
{
    /* 带 O_CREAT：这个函数原来只能覆写已存在的文件，写一个新路径直接
     * ENOENT —— 而返回值是 -errno、调用方又常常只看 != 0，于是"写了个
     * 不存在的文件"和一千万种其他失败长得一模一样。procfs/sysfs 会忽略
     * O_CREAT，对它们没有影响。 */
    int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return -errno;
    size_t len = strlen(s), off = 0;
    while (off < len) {
        ssize_t n = write(fd, s + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            int e = errno;
            close(fd);
            return -e;
        }
        off += (size_t)n;
    }
    close(fd);
    return 0;
}

int prim_mkdir_p(const char *path, mode_t mode)
{
    char tmp[512];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof tmp) return -ENAMETOOLONG;
    memcpy(tmp, path, len + 1);
    if (tmp[len - 1] == '/') tmp[len - 1] = '\0';

    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, mode) < 0 && errno != EEXIST) return -errno;
        *p = '/';
    }
    if (mkdir(tmp, mode) < 0 && errno != EEXIST) return -errno;
    return 0;
}

int prim_kill(pid_t pid, int sig)
{
    if (kill(pid, sig) < 0) return -errno;
    return 0;
}

int prim_subreaper(void)
{
    return prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) < 0 ? -errno : 0;
}

/* ---- 能力探测（原 caps.c） ---- */

int caps_is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

int caps_is_file(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

int prim_umount_all(void)
{
    static char buf[16384];
    static char mps[48][96];

    const int len = prim_read_file("/proc/self/mounts", buf, sizeof buf - 1);
    if (len <= 0) return len;

    int n = 0;
    char *p = buf, *end = buf + len;
    while (p < end && n < 48) {
        char *nl = memchr(p, '\n', (size_t)(end - p));
        char *le = nl ? nl : end;

        char *sp1 = memchr(p, ' ', (size_t)(le - p));
        if (sp1) {
            char *mp  = sp1 + 1;
            char *sp2 = memchr(mp, ' ', (size_t)(le - mp));
            if (sp2) {
                size_t mlen = (size_t)(sp2 - mp);
                if (mlen > 0 && mlen < sizeof mps[0] && !(mlen == 1 && mp[0] == '/')) {
                    memcpy(mps[n], mp, mlen);
                    mps[n][mlen] = '\0';
                    n++;
                }
            }
        }
        p = nl ? nl + 1 : end;
    }

    int done = 0;
    for (int pass = 0; pass < 2; pass++) {
        const int fl = pass == 0 ? 0 : MNT_DETACH;
        for (int i = n - 1; i >= 0; i--) {
            if (!mps[i][0]) continue;
            if (umount2(mps[i], fl) == 0) {
                if (pass == 0) done++;
                mps[i][0] = '\0';
            }
        }
    }
    return done;
}
