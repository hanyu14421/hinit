#include "pid1/init.h"
#include "core/parse.h"
#include "core/prim.h"
#include "svc/svcdef.h"
#include "pid1/svcmgr.h"
#include <dirent.h>
#include <signal.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/reboot.h>
#include <time.h>
#include <unistd.h>

/*
 * 在不在子 pid namespace 里，靠 /proc/self/ns/pid 的 inode 判断。
 *
 * 根 pid namespace 的 inode 从内核 3.8 起是硬编码的 0xEFFFFFFC
 * （PROC_PID_INIT_INO），不进它就是在子 namespace 里。systemd 的
 * running_in_pidns() 用的就是这一条，是它几条判据里的最后一道兜底。
 *
 * 之前这里数的是 /proc/self/status 的 NSpid 有几个数字块，那是错的：
 * NSpid 列的是"从最外层到当前 namespace"每一层的 pid，只有当 procfs
 * 是宿主挂进来的时候才会出现多层。容器自己 mount 了 /proc（Droidspaces
 * 就是这样）时它只有一个值，和裸机一模一样 —— 实测 NSpid: 3，被判成裸机，
 * 容器分支整个没执行，而 CI 是绿的。
 *
 * 三态，不是两态。读不到 namespace 的时候返回 -1，调用方必须把 -1 和 0
 * 分开处理：0 会走裸机路径，那条路的第一步就是 prim_umount_all()，在容器里
 * 那是去卸宿主的 /proc、/sys、bind 挂载。判不出来的时候按"最不具破坏性的
 * 一边"站，也就是按容器处理 —— 误判成容器最坏只是少卸几个文件系统，
 * 误判成裸机是会伤到宿主。
 *
 * 为什么非要分：裸机上 PID 1 退出等于内核 panic，容器里 PID 1 退出正是
 * reboot 该做的事；裸机上要 umount 全部非根文件系统，容器里一件都不该卸。
 */
static int in_child_pidns(void)
{
    if (!proc_is_trustworthy())
        return -1;      /* /proc 不可信，它里面的 namespace inode 也不可信 */
    struct stat st;
    if (stat("/proc/self/ns/pid", &st) < 0)
        return -1;      /* 判不出来，不是"确定在裸机上" */
    return (unsigned long)st.st_ino != 0xEFFFFFFCUL ? 1 : 0;
}

/*
 * 这块 /proc 可不可信 —— 不靠容器名字判断。
 *
 * 之前这里是 in_proot()，拿 TracerPid tracee 的 comm 前缀 "proot" 当判据。
 * 那是名字依赖：comm 谁都能改，而且它回答的是"我被谁 ptrace 了"，不是
 * 我们真正要问的问题。systemd 的 detect_container() 里有九条判据，八条
 * 是启发式（自报的环境变量、特定文件名、cgroup 路径字符串），只有
 * running_in_pidns() 查的是内核硬编码的 inode。名字类的判据天生不可靠。
 *
 * 真正要问的是：/proc 里的东西能不能拿来做决定。答案是只看自洽性：
 *   /proc/self        必须指向自己的 pid
 *   /proc/self/status 的 Pid 必须是自己的 pid
 * 真 procfs 这两条恒成立。被伪造、被绑了一个空目录、被 ptrace 模拟器
 * 换成别的东西，就不成立 —— 不管是哪家做的、叫什么名字。
 *
 * 不成立时，所有依赖 /proc 的判断都作废：namespace inode、
 * /proc/self/cgroup 的路径，一个都不能用。
 */
static const char *g_proc_why = "";

/* 上一次 proc_is_trustworthy() 为什么判不可信。判可信时是空串。
 * 日志里带出来，否则"对不上自己"会盖住真实原因（大多数时候是 TracerPid）。 */
const char *proc_untrusted_reason(void)
{
    return g_proc_why;
}

int proc_is_trustworthy(void)
{
    g_proc_why = "";
    /* 四道，从"我的 syscall 还能不能信"往下退。
     *
     * 先说清楚这四道是什么、不是什么：它们都是**排除已知形态**的纵深防御，
     * 没有一条是证明。谁有能力控制整个模拟环境（自己实现一个 procfs、或者
     * 自己当 tracer 并且连 status 一起伪造），就能骗过其中任意一条。所以
     * 设计上不指望某一条兜住全部 —— 每条各自能独立拒绝，拒绝之后的下游
     * （cgroup 写不进去就降级）也不依赖这里的结论。
     *
     * 0) TracerPid 必须为 0。
     *    这一条在最前面，因为它压过后面全部。被 ptrace 时，tracer 改写的是
     *    syscall 的返回值本身 —— proot 就是这么工作的：它把 open/stat/readlink
     *    的返回结果换成 rootfs 里的那些。那种情况下 statfs 报 f_type=0x9fa0、
     *    stat 报一个 0xE0000000 以上的 inode，全都是 tracer 替我看见的，
     *    不是内核说的。
     *
     *    但它只是"排除已知的 ptrace 前缀"，不是"证明可信"：
     *      - 有能力的 tracer 可以连 /proc/self/status 的内容一起伪造；
     *      - TracerPid 的数值还受 pid namespace 可见性影响；
     *      - 合法的 strace / gdb 也会让这个值非零 —— 那时 hinit 会拒绝当
     *        PID 1，这是预期行为，不是 bug，也不提供绕过开关。
     *    所以它只能单向用：非 0 一定不信；为 0 也不宣称可信，继续往下查。
     *
     *    这一条不依赖名字：只读这个数字本身，不问是谁 trace 我。（不是
     *    "comm 以 proot 开头"那种判据 —— 那种谁都能改。）
     *
     *    场景对照：真 chroot、真 docker、真 pid namespace 里 TracerPid 都是 0，
     *    不受影响；只有 ptrace 系的环境被挡下，而那里本来就什么都不该信。
     *
     * 1) statfs("/proc").f_type 必须是 PROC_SUPER_MAGIC (0x9fa0)。
     *    挡住"把 /proc 换成普通目录"和"FUSE 顶一个"（FUSE 的 f_type
     *    是 0x65735546）。挂真 procfs 需要 CAP_SYS_ADMIN。
     *
     * 2) /proc/self/ns/pid 的 inode >= 0xE0000000。procfs 的 inode 由内核
     *    在这之上分配，普通文件系统上造的假文件差着数量级。
     *
     * 3) 自洽：/proc/self 指向自己的 pid，/proc/self/status 的 Pid 也等于它。
     *    这一条只能排除半成品 —— 伪造的文件当然能自己写对 Pid，它证明不了
     *    任何事。解析走 parse_pid_field()，格式异常一律当不可信：把
     *    "TracerPid: abc" 读成 0 就是放行，那是 fail-open。
     *
     * 仍然承认边界：没有 tracer 的前提下，一个宿主的真 procfs 被 bind 到
     * /proc，1、2、3 全过，而 /proc/self/cgroup 确实是宿主的路径。这一条
     * 靠 cgroup 自己兜 —— 写不进去就降级，不靠这里猜。 */
    FILE *sf = fopen("/proc/self/status", "re");
    if (!sf) {
        g_proc_why = "读不到 /proc/self/status：procfs 不完整，或者 /proc 根本不是 procfs";
        return 0;
    }
    char line[256];
    long tracer = -1;
    int seen = 0;   /* 0 没找到，1 解析成功，2 找到但格式不对 */
    while (fgets(line, sizeof line, sf)) {
        const int r = parse_pid_field(line, "TracerPid", &tracer);
        if (r == 0) { seen = 1; break; }
        if (r == -EINVAL) { seen = 2; break; }
    }
    fclose(sf);
    if (seen != 1) {
        g_proc_why = seen == 2
            ? "TracerPid 字段格式异常：判据不接受读歪的输入，一律当不可信"
            : "读不到 TracerPid 字段：procfs 不完整";
        return 0;
    }
    if (tracer != 0) {
        g_proc_why = "TracerPid 非 0：syscall 返回值可被 tracer 改写，/proc 内容一律不算数";
        return 0;
    }

    struct statfs sfst;
    if (statfs("/proc", &sfst) < 0) {
        g_proc_why = "statfs(/proc) 失败";
        return 0;
    }
    if ((unsigned long)sfst.f_type != 0x9fa0UL) {
        g_proc_why = "/proc 不是 procfs（f_type 不是 PROC_SUPER_MAGIC），多半是普通目录或 FUSE";
        return 0;
    }

    struct stat st;
    if (stat("/proc/self/ns/pid", &st) < 0) {
        g_proc_why = "/proc/self/ns/pid 不存在";
        return 0;
    }
    if ((unsigned long)st.st_ino < 0xE0000000UL) {
        g_proc_why = "/proc/self/ns/pid 的 inode 不在 procfs 区间，是普通文件冒充的";
        return 0;
    }

    char want[32], got[64];
    snprintf(want, sizeof want, "%d", (int)getpid());

    const ssize_t n = readlink("/proc/self", got, sizeof got - 1);
    if (n <= 0) {
        g_proc_why = "readlink(/proc/self) 失败";
        return 0;
    }
    got[n] = '\0';
    if (strcmp(got, want) != 0) {
        g_proc_why = "/proc/self 不指向自己的 pid";
        return 0;
    }

    FILE *f = fopen("/proc/self/status", "re");
    if (!f) {
        g_proc_why = "/proc/self/status 打不开";
        return 0;
    }
    int ok = 0;
    long pid = -1;
    while (fgets(line, sizeof line, f)) {
        const int r = parse_pid_field(line, "Pid", &pid);
        if (r == 0) { ok = (pid == (long)getpid()); break; }
        if (r == -EINVAL) { ok = 0; break; }   /* 格式异常同样不放行 */
    }
    fclose(f);
    if (!ok) g_proc_why = "Pid 字段不是自己的 pid，或者格式异常";
    return ok;
}

static int count_procs(void)
{
    DIR *d = opendir("/proc");
    if (!d) return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)))
        if (e->d_name[0] >= '1' && e->d_name[0] <= '9') n++;
    closedir(d);
    return n;
}

/*
 * 临时硬编码。将来这三行变成 /etc/hinit.d 里的 oneshot 单元：
 *
 *   proc.conf: type = oneshot / command = /bin/mount -t proc proc /proc
 *   sys.conf:  depends-on = proc
 *   dev.conf:  depends-on = proc
 *
 * 一个必须守住的约束：/proc 要早于 svcmgr。svcmgr 自己不读 /proc
 * （只用 signalfd/epoll/waitpid/socket），所以 "挂 /proc 的服务" 可以
 * 由 svcmgr 自己拉起来 —— 鸡生蛋问题不存在。任何人往 svcmgr 里加
 * "读 /proc" 的代码，这个前提就破了。
 */
static void boot_early(void)
{
    (void)mount("proc",     "/proc", "proc",     0, NULL);
    (void)mount("sysfs",    "/sys",  "sysfs",    0, NULL);
    (void)mount("devtmpfs", "/dev",  "devtmpfs", 0, NULL);

    /* cgroup2：服务的笼子。没有它服务照样跑，只是杀不干净后代 ——
     * 所以失败必须留痕，不能静默降级。 */
    if (getenv("HINIT_NO_CGROUP")) {
        /* 显式要求降级：容器里 cgroup 会干扰宿主、或内核没有 cgroup2 时用。
         * 降级的精度由 status 的 iso 字段报出来，不靠日志猜。 */
        fprintf(stderr, "[init] HINIT_NO_CGROUP: cgroup 关闭，服务只靠进程组\n");
    } else {
        (void)mkdir("/sys/fs/cgroup", 0755);
        if (mount("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, NULL) < 0 && errno != EBUSY)
            fprintf(stderr, "[init] warn: cgroup2 未挂载（%s），服务降级为进程组\n",
                    strerror(errno));
    }

    /* PID 1 下冗余（内核已把孤儿给它），但留着对所有子进程树都生效，
     * 且如果将来做多级 init，这行就是必需的。 */
    if (prim_subreaper() < 0)
        fprintf(stderr, "[init] warn: PR_SET_CHILD_SUBREAPER failed (orphans may escape)\n");
}

/* kill 之后必须 reap —— 否则僵尸还占着 /proc/<pid> 和 PID 表。
 * PID 1 没有父进程替它收尸，这一步只能自己做。 */
static void reap_until_quiet(int max_ms)
{
    for (int waited = 0; waited < max_ms; waited += 10) {
        pid_t p; int st;
        int r;
        while ((r = prim_reap(&p, &st)) == 0) { }
        /* ECHILD：当前没有子进程了，再等下去只是白等 500ms。
         * 这里可以直接返回，是因为关机路径上已经没有谁再 fork —— ECHILD
         * 本身只说明"现在没有"，不等于"以后不会再有"。 */
        if (r == 2) return;
        struct timespec ts = { 0, 10 * 1000000L };
        nanosleep(&ts, NULL);   /* waive:C4 等已 SIGKILL 的子进程死透，有 500ms 上限，不进主循环 */
    }
}

NORETURN static void boot_late(int cmd)
{
    /* 安全底线，不是防御性编程：这个函数里每一件事都只有 child_reaper
     * 才做得。
     *
     * child_reaper 的唯一可靠判据就是 getpid() == 1 —— 在自己的 pid
     * namespace 里，1 号必然是 child_reaper。
     *
     * 注意 chroot 本身不是判据：纯 chroot 没有 pid namespace，里面不存在
     * 1 号；但 chroot + unshare -p -f 就有，那里 hinit 可以正经当 PID 1。
     * proot 则永远没有 1 号（纯 ptrace 模拟）。这三者只能靠 getpid() 区分，
     * 靠"是不是 chroot"永远分不对。
     * 这种身份下：
     *   prim_kill(-1, ...)   在宿主 namespace 里是杀掉宿主所有进程
     *   prim_umount_all()    卸的是宿主的挂载
     *   reboot(2)            -EPERM，或者留下遗嘱杀掉宿主 init
     * 所以宁可这里直接退出，也绝不往下走一步。 */
    if (getpid() != 1) {
        fprintf(stderr,
                "[init] fatal: boot_late 被非 child_reaper 调用（pid=%d）。"
                "chroot / 非 init 位置不能执行关机流程\n", (int)getpid());
        _exit(2);
    }

    /* 容器判断必须放在任何 umount 之前。in_child_pidns() 读的是
     * /proc/self/status，而下面的 prim_umount_all() 连 /proc 一起卸
     * （它只放过 / 一个挂载点），卸完再读就是 fopen 失败、返回 0，
     * 于是容器分支整个不执行 —— 而外面看容器照样停了，分辨不出走的哪条。
     * 这个顺序错了一次，CI 是绿的。 */
    const int ns = in_child_pidns();
    /* -1（判不出来）按容器处理，理由见 in_child_pidns()：这条路唯一的破坏性
     * 动作是 prim_umount_all()，而它在容器里卸的是宿主的挂载。 */
    const int in_container = ns != 0;

    /* 容器里 init 的退出码和 stderr 外面都看不见，把判定依据先落盘：
     * 这一条出过错（返回 0 导致容器分支整个没执行），没有它只能靠猜。 */
    {
        char diag[160];
        snprintf(diag, sizeof diag, "ns=%d in_container=%d cmd=0x%x\n", ns, in_container, cmd);
        if (prim_write_str("/container-diag", diag) < 0)
            fprintf(stderr, "[init] warn: 写 /container-diag 失败（%s）\n", strerror(errno));
    }

    const int before = count_procs();

    /* 孤儿兜底：只有 PID 1 能这么干（内核排除自己）。
     * 服务表里的进程在 svcmgr 里已经被 SIGTERM/SIGKILL 干净了，
     * 这里收拾的是被收养的孙子进程。 */
    (void)prim_kill(-1, SIGTERM);
    reap_until_quiet(500);

    (void)prim_kill(-1, SIGKILL);
    reap_until_quiet(500);

    const int after = count_procs();
    fprintf(stderr, "[init] procs %d -> %d\n", before, after);

    /* 卸载非根文件系统：必须在 kill 之后（进程还开着文件会 EBUSY）、
     * sync 之前（数据要落到即将卸掉的设备上）。
     *
     * 容器里整段跳过。/proc、/sys、宿主 bind 进来的目录都是宿主机级的：
     * 卸得掉的（比如 /tmp 的独立挂载）会拆掉别人在用的东西，卸不掉的
     * （/proc 自己还在用）只是徒劳。systemd 的 shutdown.c 就是
     * need_umount = !in_container，容器停的时候交给容器管理器统一回收。 */
    if (!in_container) {
        const int unmounted = prim_umount_all();
        if (unmounted < 0)
            fprintf(stderr, "[init] warn: 读 mounts 失败（%d），跳过 umount\n", unmounted);
        else
            fprintf(stderr, "[init] unmounted %d filesystems\n", unmounted);
    } else {
        fprintf(stderr, "[init] in container: 跳过 umount，留给容器管理器\n");
    }

    sync();

    /* 容器里 poweroff/halt 不能调 reboot(2)。
     *
     * reboot(2) 进了子 pid namespace 就不走"关机"了，它走 reboot_pid_ns()
     * （kernel/pid_namespace.c）：
     *     pid_ns->reboot = SIGINT;   // RB_POWER_OFF / RB_HALT_SYSTEM
     *     send_sig(SIGKILL, pid_ns->child_reaper, 1);
     *     do_exit(0);
     * 也就是先立一份遗嘱、再当场把自己 do_exit 掉。容器管理器 waitpid 拿到
     * WTERMSIG == SIGINT，按它的约定读作"要重启"—— 于是"关机"变成无限重启，
     * 永远关不掉。
     *
     * 注意这里不是"被 SIGINT 打死"：SIGINT 从未投递到我们身上。是我们自己
     * do_exit，SIGINT 只是留给父进程看的那一行遗嘱。
     *
     * 这是实打实踩出来的：systemd v262 的 shutdown.c 只有 arg_verb == "exit"
     * 才 return arg_exit_code，poweroff 照旧落到 reboot(cmd)，在 Droidspaces
     * 里日志停在 "Powering off." 然后容器又起来了。main 分支改了判据：
     *   if (in_container && IN_SET(cmd, RB_POWER_OFF, RB_HALT_SYSTEM)) {
     *           log_info("Exiting container.");
     *           return arg_exit_code;
     *   }
     * 原话是 "so that our exit status is propagated to the container manager"。
     * 我们跟新的：正常退出，不碰 reboot(2)。
     *
     * reboot 相反，必须真调 reboot(2)：那份遗嘱（RB_AUTOBOOT -> SIGHUP）正是
     * 容器管理器唯一能读到"有人要重启"的通道（systemd 同段注释："For reboots
     * we stick to reboot(), since that is how the container manager learns"）。 */
    if (cmd != RB_AUTOBOOT && in_container) {
        fprintf(stderr, "[init] in container: 不调 reboot(0x%x)，退出交给容器管\n", cmd);
        /* 留痕。容器里 init 的退出码外面看不见，只有写盘才分得出走的是
         * "正常退出"还是"调 reboot(2) 被降级成 SIGINT 打死"——
         * 后者在容器管理器看来同样是容器停了。 */
        if (prim_write_str("/container-exit", "clean\n") < 0)
            fprintf(stderr, "[init] warn: 写 /container-exit 失败（%s）\n", strerror(errno));
        _exit(0);
    }

    /* 这一行下面的代码在正常路径上走不到。
     *
     * reboot(2) 的返回值只有两种可能：
     *   - 有 CAP_SYS_BOOT：先过权限检查，再进 reboot_pid_ns()。子 pid
     *     namespace 里那一步是 do_exit(0)，永不返回；初始 namespace 里
     *     是真重启，也不返回。
     *   - 没有 CAP_SYS_BOOT：syscall 在进 reboot_pid_ns() 之前就 -EPERM。
     *     Docker 默认丢弃 CAP_SYS_BOOT，所以 docker 里的 -EPERM 是这个原因，
     *     跟"是不是 child_reaper"没有关系。
     * 能走到下一行的只有后一种。那就退出去把控制权交回容器管理器 /
     * 调用方，别停在半死状态。 */
    if (reboot(cmd) < 0) {
        const int e = errno;
        fprintf(stderr, "[init] reboot(0x%x) failed: %s\n", cmd, strerror(e));
        (void)reboot(RB_POWER_OFF);   /* 兜底：重启失败就关机，别停在半死状态 */
    }
    _exit(1);
}

int init_main(void)
{
    boot_early();

    int n = 0;
    service_t *svcs = services_builtin(&n);

    /* 配置目录：默认 CFG_DIR_DEFAULT，HINIT_DIR 可覆盖（QEMU/demo 用；
     * 真机 PID 1 拿不到环境变量，所以默认值必须是生产值，不能反过来）。 */
    const char *cdir = getenv("HINIT_DIR");
    if (!cdir || !*cdir) cdir = CFG_DIR_DEFAULT;

    /* HINIT_DEMO 只给 QEMU/测试用：既决定"跑 N 秒后关机"，也是唯一允许
     * 使用内置服务表的入口。生产环境拿不到它。 */
    const char *d = getenv("HINIT_DEMO");
    const unsigned demo = d ? (unsigned)strtoul(d, NULL, 10) : 0;

    static config_t cfg;
    char cerr[256] = "";
    int have_cfg = 0;

    if (caps_is_dir(cdir)) {
        if (cfg_load_dir(&cfg, cdir, cerr, sizeof cerr) < 0) {
            /* 有配置却读不动：不静默回退内置表。半残比缺失危险。 */
            fprintf(stderr, "[init] fatal: %s 解析失败: %s\n", cdir, cerr);
            boot_late(RB_POWER_OFF);
        }
        /* 目录依赖里有对不上的条目：不是错误（包卸载后的残留），但要说一声。
         * 一声都不说就会出现"我明明放了钩子，依赖却没生效"的猜谜。 */
        if (cfg.nwarn > 0)
            fprintf(stderr, "[init] warn: %d 条目录依赖找不到，已忽略\n", cfg.nwarn);
        if (cfg.n > 0) {
            svcs = cfg.svcs;
            n    = cfg.n;
            have_cfg = 1;
            fprintf(stderr, "[init] loaded %d services from %s\n", n, cdir);
            fprintf(stderr, "[init] run-as 后端: %s\n", svc_id_backend());
        } else {
            fprintf(stderr, "[init] warn: %s 存在但没有服务\n", cdir);
        }
    } else {
        fprintf(stderr, "[init] warn: 没有 %s\n", cdir);
    }

    /* 零服务 = 没起来的系统。以前这里静默回退内置表，于是"真机上没装配置"
     * 看起来和"跑起来了"一模一样 —— 那是这个项目最反对的那种状态。
     * 现在只有 HINIT_DEMO 能走到内置表。 */
    if (!have_cfg) {
        if (!d) {
            fprintf(stderr, "[init] fatal: 零服务，拒绝以半残状态运行\n");
            fprintf(stderr, "[init]        测试入口：设 HINIT_DEMO=<秒> 使用内置服务表\n");
            boot_late(RB_POWER_OFF);
        }
        fprintf(stderr, "[init] HINIT_DEMO 模式：使用内置服务表（%d 个）\n", n);
    }

    svcmgr_t m = { .svcs = svcs, .n = n, .demo_sec = demo,
                   .cfg = have_cfg ? &cfg : NULL,
                   .cfg_dir = cdir,
                   };
    const svcmgr_exit_t r = svcmgr_run(&m);
    fprintf(stderr, "[init] svcmgr exited (%d), shutting down\n", (int)r);

    /* 默认关机：stop / demo 到期 / 出错全部落到 RB_POWER_OFF。
     * "误重启"比"误关机"难收拾 —— 后者只是停了，前者会带着没修好的问题回来。 */
    int how = RB_POWER_OFF;
    if (r == SVCMGR_REBOOT) how = RB_AUTOBOOT;
    else if (r == SVCMGR_HALT)     how = RB_HALT_SYSTEM;

    /* chain-to：关机最后一步不重启，交给另一个程序。
     * 只有服务都停干净了才 exec —— 半停机状态下 exec 下一个 init，
     * 等于把一堆还活着的进程连同一个新系统混在一起，没人收拾得了。 */
    if (have_cfg && cfg.chainto[0] != '\0') {
        const char *chain = cfg.chainto;
        fprintf(stderr, "[init] chain-to: %s\n", chain);
        /* 参数表只有程序自己：链过去的程序不该继承我们的参数，
         * 它有自己的。argv[0] 用配置里写的那条路径，和 shell 的 $0 一致。 */
        char *argv[2] = { cfg.chainto, NULL };
        execv(chain, argv);
        fprintf(stderr, "[init] chain-to 失败：%s\n", strerror(errno));
    }

    boot_late(how);
    UNREACHABLE();                     /* boot_late 不返回 */
}
