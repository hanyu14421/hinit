#ifndef PRIM_H
#define PRIM_H
#include "core/ext.h"
#include <stddef.h>
#include <sys/types.h>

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
};

/* envp: NULL = 继承 hinit 的 environ（PID 1 下几乎是空的，只给内置表用）。 */
WUR int prim_spawn(char *const argv[], char *const envp[], const char *join_file,
                   int out_mode, int *out_rd, pid_t *out_pid)
    NONNULL(1, 6);

/* 同上，但 chdir(wd) 之后才 exec（wd 为 NULL 等价于 prim_spawn）。
 * chdir 在子进程里做：失败必须让启动失败，不能悄悄留在继承来的目录 ——
 * 服务的相对路径会指向一个它从没打算用的地方。 */
WUR int prim_spawn_at(char *const argv[], char *const envp[], const char *join_file,
                      const char *wd, int out_mode, int *out_rd, pid_t *out_pid)
    NONNULL(1, 7);

/* waitpid(-1, WNOHANG)。0 = 收到一个（填 out），1 = 暂时没有，负 = 出错。 */
WUR int prim_reap(pid_t *out_pid, int *out_status);

/* 读整个文件，返回字节数或 -errno。 */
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
