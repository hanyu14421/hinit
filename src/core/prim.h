#ifndef PRIM_H
#define PRIM_H
#include "core/ext.h"
#include <stddef.h>
#include <sys/types.h>
#include "core/capiab.h"

/*
 * 内核原语薄壳。封的是错误处理策略，不是 syscall 边界。
 * 全部返回 0 或 -errno；零全局态；零错误枚举。
 */

/* fork + exec。exec 成功才返回 0，失败返回 -errno（如 -ENOENT）。
 * 内部用 CLOEXEC 管道握手，所以返回时子进程已经 exec 完成或已经死掉。 */
/* join_file 非 NULL 时，子进程在 exec 之前把自己的 pid 写进这个文件。
 *
 * 为什么必须在 exec 前：父进程 fork 返回后再写，中间有窗口 ——
 * 子进程可能已经 exec 并 fork 出孙子，那时再把它放进 cgroup，
 * 孙子已经漏在笼子外了。写文件这一步是原子的"投名状"。 */
/* 子进程的标准输出怎么处理。PIPE 的读端交给调用方（非阻塞），
 * 调用方负责读到 EOF 并 close —— 不读会写满管道把服务卡住。 */
enum {
    PRIM_OUT_NONE = 0,   /* 不重定向 */
    PRIM_OUT_PIPE,       /* 建管道，读端经 out_rd 交回 */
    PRIM_OUT_NULL,       /* /dev/null */
    PRIM_OUT_FILE,       /* 追加写 log_path（dinit 的 log-type=file） */
};

/* ioprio 的编码：内核 ABI 是 class << 13 | data，从 2.6.13 起没变过。
 * 不 include <linux/ioprio.h>：那是 uapi 头，PID 1 不该为了三个常量
 * 去依赖一份和 libc 头可能打架的内核头。 */
#define HINIT_IOPRIO_CLASS_NONE 0
#define HINIT_IOPRIO_CLASS_RT   1   /* dinit 的 realtime: */
#define HINIT_IOPRIO_CLASS_BE   2   /* dinit 的 best-effort: */
#define HINIT_IOPRIO_CLASS_IDLE 3
#define HINIT_IOPRIO_PRIO_VALUE(c, d) (((c) << 13) | ((d) & 0x1fff))

/* envp: NULL = 继承 hinit 的 environ（PID 1 下几乎是空的，只给内置表用）。 */
WUR int prim_spawn(char *const argv[], char *const envp[], const char *join_file,
                   int out_mode, int *out_rd, pid_t *out_pid)
    NONNULL(1, 6);

/* 子进程在 exec 之前要落地的属性。全放在一个结构里，而不是继续往
 * 参数表后面加 —— 七个位置参数已经是"调用点写错也没人看得出来"的边缘。
 *
 * 未设的哨兵值：uid/gid 用 (uid_t)-1、(gid_t)-1；nice/oom-adj 用 SPAWN_INT_UNSET；
 * nofile 用 -1。为什么不用 0 当哨兵：uid 0 是 root，nice 0 是默认值，
 * 用它们表示"没写"会让"显式要求 root"和"没配"变成同一件事。 */
#define SPAWN_INT_UNSET INT_MIN

typedef struct {
    const char *wd;            /* NULL = 继承 */
    const char *join_file;     /* NULL = 不投名状 */
    int         out_mode;
    uid_t       uid;
    gid_t       gid;
    /* run-as 用的是名字时填这里：有名字才去 initgroups 拿附加组，
     * 纯数字的 uid 没有组信息可查。 */
    const char *user_name;
    int         nice;
    int         oom_adj;       /* /proc/self/oom_score_adj，-1000..1000 */
    long        nofile_soft;   /* -1 = 不变 */
    long        nofile_hard;   /* -1 = 跟 soft 一样 */

    /* 激活 socket：>=0 时作为 fd 3 交给子进程，并追加 systemd 的三件套
     * LISTEN_FDS / LISTEN_PID / LISTEN_FDNAMES。不这么做的话，
     * 任何按 systemd 协议写的服务（nginx、多数网络守护进程）都拿不到它。 */
    int         listen_fd;
    const char *listen_name;   /* LISTEN_FDNAMES 的值，通常是服务名 */

    /* 额外 rlimit：下标 0=core 1=data 2=addrspace，-1 = 不设。
     * 成对存放 —— 解析期已经把"只写一个值"展开成 soft == hard，
     * 这里不再区分"只给了 soft"这种情况。 */
    long        rl_soft[3];
    long        rl_hard[3];

    /* no-new-privs：一次 prctl。降权只挡住"我是谁"，挡不住
     * "服务里跑一个 setuid 程序把权限拿回来"，这条补的是后者。 */
    int         no_new_privs;
    caps_iab_t  caps;
    secbits_t   secbits;

    /* 已编码的 ioprio 值，-1 = 不设。 */
    int         ioprio;

    /* 日志写文件。out_mode == PRIM_OUT_FILE 时才看。
     * mode 只在创建时生效；uid/gid 为 -1 表示不改属主。 */
    const char *log_path;
    unsigned    log_mode;
    uid_t       log_uid;
    gid_t       log_gid;

    /* 就绪通知的写端。-1 = 没配。管道由调用方建（它要留着读端），
     * 这里只负责把它安到子进程该看见的位置，并在父进程关掉自己的副本 ——
     * 不关的话读端等不到 EOF，服务死了都还挂着。
     *   ready_name == NULL → dup2 到 ready_fd（pipefd:N）
     *   ready_name != NULL → 挑一个空闲 fd，把号码写进这个环境变量（pipevar）
     * 注意 pipefd:N 与激活 socket 的 fd 3 冲突时 N 不能是 3。 */
    int         ready_w;
    int         ready_fd;
    const char *ready_name;

    /* log-type = pipe：写端由调用方建好（它要留着读端给 consumer）。
     * >=0 时 dup2 到 1/2，out_mode 作废 —— 两个同时给的话，结果取决于
     * dup2 顺序，那不是设计，是运气。 */
    int         out_fd;
    /* consumer-of：把另一个服务的管道读端接到本服务的 0。
     * 必须排在 /dev/null 之后，否则 0 先被 /dev/null 占掉。 */
    int         in_fd;

    /* console fd：>=0 时 0/1/2 全部 dup2 到它，out_mode 作废。
     * console 是唯一一处"输出目的地和日志目的地是同一个地方"的情形，
     * 两套重定向同时打开只会互相踩。 */
    int         console_fd;
} spawn_opts_t;

/* 全哨兵的 spawn_opts。所有调用点必须从这里起步，不能写 {0} ——
 * uid 0 是 root、rlimit 0 是"禁 core dump"、ioprio 0 是"none" 类，
 * 把"没配"清成 0 会让这几项从"不管"变成"明确要求"。 */
spawn_opts_t spawn_opts_blank(void);

/* 顺序在子进程里是有意的：先设要特权的项（nice / oom / rlimit），
 * 再投名状（写 cgroup.procs 要 root），最后降权、chdir、exec。
 * 降权之后 chdir —— 工作目录对目标用户不可读这件事，应该在这里失败，
 * 而不是等服务的第一个相对路径写错地方。 */
WUR int prim_spawn_opts(char *const argv[], char *const envp[],
                        const spawn_opts_t *o, int *out_rd, pid_t *out_pid)
    NONNULL(1, 3, 5);   /* out_rd 可为 NULL：调用方只关心 pid 时就不收管道 */

/* 同上，但 chdir(wd) 之后才 exec（wd 为 NULL 等价于 prim_spawn）。
 * chdir 在子进程里做：失败必须让启动失败，不能悄悄留在继承来的目录 ——
 * 服务的相对路径会指向一个它从没打算用的地方。 */
WUR int prim_spawn_at(char *const argv[], char *const envp[], const char *join_file,
                      const char *wd, int out_mode, int *out_rd, pid_t *out_pid)
    NONNULL(1, 7);

/* waitpid(-1, WNOHANG)。
 *   0 = 收到一个（填 out）
 *   1 = 暂时没有：还有子进程，只是都还活着
 *   2 = 当前一个子进程都没有（ECHILD）。只说明"现在没有"，不保证"以后
 *       也没有" —— 之后再 fork 仍会出现。与 1（还有子进程，只是都活着）
 *       不是一件事：1 是"这一轮没死"，2 是"现在没得等"。
 *   负 = 出错 */

WUR int prim_reap(pid_t *out_pid, int *out_status);

/* 读整个文件，返回字节数或 -errno。 */
/* 活着 = 能干活且没变成僵尸。没有 /proc 时退回 kill(p,0)。 */
WUR int prim_pid_alive(pid_t p);
WUR int prim_read_file(const char *path, char *buf, size_t cap) NONNULL(1, 2);

/* 写字符串到文件（O_WRONLY，不追加）。返回 0 或 -errno（原值透传）。 */
WUR int prim_write_str(const char *path, const char *s) NONNULL(1, 2);

/* mkdir -p。返回 0 或 -errno。 */
WUR int prim_mkdir_p(const char *path, mode_t mode) NONNULL(1);

/* kill。返回 0 或 -errno（ESRCH 原样返回，不当成功）。 */
int prim_kill(pid_t pid, int sig);

/* PR_SET_CHILD_SUBREAPER。PID 1 必做，非 PID 1 也无害。 */
WUR int prim_subreaper(void);

/* 能力探测：只回答"这个环境有没有"，不尝试、不改状态。
 * 把"降级"从"试一次失败再说"改成"先看再决定" —— 前者分不开"没有"和"坏了"。 */
/* 卸载除 / 以外的全部挂载点（读 /proc/self/mounts，逆序）。
 * 第一遍正常卸，失败的再来一遍 MNT_DETACH。返回成功卸载数或 -errno。
 * 不处理 \\040 转义 —— 设备路径里的空格在容器里不存在，出现就是异常。 */
int prim_umount_all(void);

int caps_is_dir(const char *path);    /* 存在且是目录 */
int caps_is_file(const char *path);   /* 存在且是普通文件 */
#endif
