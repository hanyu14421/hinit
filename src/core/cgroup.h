#ifndef CGROUP_H
#define CGROUP_H
#include "core/ext.h"
#include <stddef.h>
#include <sys/types.h>

/*
 * 每个服务一个 cgroup：/sys/fs/cgroup/hinit/<name>
 *
 * 这一层只做"把服务的所有进程关进一个笼子"，不做配额。
 * 配额要动 cpu.max / pids.max，而那两个在 GKI 内核上会打破 kABI，
 * 工程上不该依赖（见 README）。结构 + kill 不需要任何 controller。
 *
 * 为什么值得做：SIGKILL 只能杀一个 pid。服务 fork 出守护进程再自己退出，
 * 那个孙子就会被 PID 1 收养、脱离服务表，从此谁也管不到它。
 * cgroup.kill 是按 cgroup 杀的，杀的是"这个服务的全部后代"，
 * 不管它们还有没有父子关系。
 */

#define CG_ROOT     "/sys/fs/cgroup"
#define CG_SLICE    CG_ROOT "/hinit"

/*
 * 用户实例的父目录：系统实例固定 CG_SLICE，用户实例必须落在
 * "这个进程自己所在的 cgroup" 下面 —— 它没有权限往 /sys/fs/cgroup 顶部写，
 * 也不该和系统实例的切片混在一起（两边的服务名会撞）。
 *
 * 全局变量不是好味道，但一个 hinit 进程只有一个 cgroup 根，
 * 它是进程级的配置而不是服务的属性。设一次，之后只读。
 */
int  cgroup_set_base(const char *base);   /* 传 NULL 恢复默认 CG_SLICE */
/* 用户实例：从 /proc/self/cgroup 推导出"自己所在的 cgroup"作为根 */
int  cgroup_base_from_self(char *out, size_t cap);
const char *cgroup_base(void);
#define CG_PATH_MAX 160        /* CG_SLICE(18) + 1 + 64 名字 + 余量 */

/* 探测一次：这个环境真的能建 cgroup 吗（不只看挂载点，真建一个再删）。
 * 幂等，结果缓存。1 = 可用，0 = 不可用。 */
int  cgroup_probe(void);

/* 建目录（已存在则先清空再用）。path 里返回完整路径。
 * 失败不致命：没有 cgroup 的服务仍然能跑，只是杀不干净孤儿。 */
int  cgroup_open(char *path, size_t cap, const char *name);

/* run-in-cgroup 用：只建，不清空。
 *
 * 和 cgroup_open 的全部区别就在这里，而这个区别是承重的：cgroup_open 会
 * 把已存在的目录里所有人 kill 掉再重建（那是为"上次崩溃的残留"设计的）。
 * 共享笼子里可能坐着别的服务，照那个流程走就是替别人做决定。
 * 代价是：残留不会被清，所以调用方不能把共享笼子当隔离边界用。 */
int  cgroup_open_shared(char *path, size_t cap, const char *name);

/*
 * 配额：可选能力，不是前提。
 *
 * CONFIG_CGROUP_PIDS / CONFIG_CFS_BANDWIDTH 在内核里是 bool，但打开它们会
 * 改变 struct task_group / cgroup 的布局，从而改掉成千上万个导出符号的 CRC。
 * 在 GKI 设备上这意味着 stock vendor 模块全部拒绝加载、开机就 bootloop。
 * 所以这里绝不能说"我需要它"——只能说"有就用"。
 *
 * 探测方式：看 pids.max / cpu.max 这两个文件在不在。文件不在 = 内核没编进去，
 * 返回 -ENOTSUP，调用方记一次降级痕迹，服务照常跑。
 */
int  cgroup_set_pids(const char *path, unsigned long max);
int  cgroup_set_cpu(const char *path, double cores);   /* 0.5 = 半个核 */
/* 探测：返回位图，1 = pids, 2 = cpu */
int  cgroup_limits_probe(const char *path);
/*
 * cgroup v2 的控制器是逐层下放的：只有父级 cgroup.subtree_control 里开了，
 * 子目录里才会出现 pids.max / cpu.max 这些文件。所以"文件不存在"有两种含义，
 * 必须分开：一种是内核没编（真不支持），一种是没人开门（我们自己没做）。
 * 这个函数沿路径把门打开，幂等。
 */
void cgroup_enable_limits(const char *path);

/* 写 procs 的文件路径，给 prim_spawn 的 join_file 用。 */
int  cgroup_procs_path(char *dst, size_t cap, const char *dir);

/* 把一个 pid 放进 cgroup。子进程在 exec 前调用，窗口为零。 */
int  cgroup_attach(const char *path, pid_t pid);

/* cgroup.kill 写 1：同步投递给 cgroup 里所有进程（含子孙），不阻塞。
 * 比逐个 kill(pid) 强的地方只有一个 —— 它能杀到已经不认识的那些。
 *
 * 它要求 cgroup v2 + 内核 5.14，而且在容器里未必还能用（冻结兜不住
 * 别人的 cgroup、或者直接被 seccomp 拦）。所以真正清场不要直接用它，
 * 用下面的 cgroup_kill_all —— 它是"能用就用，不能用就退回去"。 */
int  cgroup_kill(const char *path);

/* 把 cgroup 里现在的所有进程都 SIGKILL 掉，返回结束时还剩几个。
 *
 * 先试 cgroup.kill；它不认（-ENOENT/-EOPNOTSUPP/-EPERM）就退回读
 * cgroup.procs 逐个 kill。收集器 + 笼子"两条路各自都可能不可用"，
 * 任何一条单独用都会在某个环境里静默失效。
 *
 * 返回值 0 表示笼子空了；>0 表示还有活口，调用方必须把它说出来，
 * 不能当成功。单次 kill 的 EPERM/ESRCH 不在这里报 —— 集体清场是循环，
 * 一个进程的 errno 不该让整次清场提前收工。 */
int  cgroup_kill_all(const char *path);

/* cgroup.procs 里的进程数。只用于"是不是空了"，所以读缓冲区截断无害。
 * 僵尸不计（内核在 do_exit 里先 cgroup_exit 摘掉 css_set）。 */
int  cgroup_count(const char *path);

/* rmdir。还有活成员或子 cgroup 时返回 -EBUSY，这是调用方该等的情况。 */
int  cgroup_remove(const char *path);

#endif
