#include "pid1/init.h"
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
#include <sys/reboot.h>
#include <time.h>
#include <unistd.h>

/*
 * /proc/self/status 的 NSpid 有几个数：1 个 = 初始 pid namespace（裸机），
 * 2 个以上 = 在子 namespace 里（容器）。这是用户态唯一能直接读到的
 * "我在不在 init_pid_ns 里"的证据，不用 mount 任何东西。
 *
 * 为什么非要分：裸机上 PID 1 退出等于内核 panic，而容器里 PID 1 退出
 * 正是 reboot 该做的事。同一个 SIGHUP，两种活法。
 */
static int in_child_pidns(void)
{
    FILE *f = fopen("/proc/self/status", "re");
    if (!f) return 0;
    char line[256];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "NSpid:", 6) != 0) continue;
        int prev_digit = 0;
        for (const char *p = line + 6; *p != '\0'; p++) {
            const int is_digit = (*p >= '0' && *p <= '9');
            if (is_digit && !prev_digit) n++;
            prev_digit = is_digit;
        }
        break;
    }
    fclose(f);
    return n > 1;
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
        while (prim_reap(&p, &st) == 0) { }
        struct timespec ts = { 0, 10 * 1000000 };
        nanosleep(&ts, NULL);   /* waive:C4 等已 SIGKILL 的子进程死透，有 500ms 上限，不进主循环 */
    }
}

NORETURN static void boot_late(int cmd)
{
    /* 容器判断必须放在任何 umount 之前。in_child_pidns() 读的是
     * /proc/self/status，而下面的 prim_umount_all() 连 /proc 一起卸
     * （它只放过 / 一个挂载点），卸完再读就是 fopen 失败、返回 0，
     * 于是容器分支整个不执行 —— 而外面看容器照样停了，分辨不出走的哪条。
     * 这个顺序错了一次，CI 是绿的。 */
    const int in_container = in_child_pidns();

    /* 容器里 init 的退出码和 stderr 外面都看不见，把判定依据先落盘：
     * 这一条出过错（返回 0 导致容器分支整个没执行），没有它只能靠猜。 */
    {
        char diag[160];
        snprintf(diag, sizeof diag, "in_container=%d cmd=0x%x\n", in_container, cmd);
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

    /* 容器里 poweroff/halt 不能调 reboot(2)：内核会把它也降级成信号发给 init
     * （reboot_pid_ns: RB_POWER_OFF/RB_HALT_SYSTEM -> SIGINT），于是"关机"
     * 变成"init 被信号打死"，而容器管理器是按死法区分两者的 —— 被信号杀死
     * 算重启。关机就永远关不掉，只会一直重启。
     *
     * 这是实打实踩出来的：systemd v262 的 src/shutdown/shutdown.c 只有
     * arg_verb == "exit" 才 return arg_exit_code，poweroff 照旧落到
     * reboot(cmd)，所以在 Droidspaces 里 poweroff 的日志停在 "Powering off."
     * 然后容器又起来了。main 分支已经改了条件：
     *   if (in_container && IN_SET(cmd, RB_POWER_OFF, RB_HALT_SYSTEM)) {
     *           log_info("Exiting container.");
     *           return arg_exit_code;
     *   }
     * 注释原话是 "so that our exit status is propagated to the container manager"。
     * 我们跟新的。
     *
     * reboot 不一样：那边必须真的调 reboot(2)，因为那是容器管理器唯一能
     * 读到"有人要重启"的方式（systemd 同段注释："For reboots we stick to
     * reboot(), since that is how the container manager learns"）。 */
    if (cmd != RB_AUTOBOOT && in_container) {
        fprintf(stderr, "[init] in container: 不调 reboot(0x%x)，退出交给容器管\n", cmd);
        /* 留痕。容器里 init 的退出码外面看不见，只有写盘才分得出走的是
         * "正常退出"还是"调 reboot(2) 被降级成 SIGINT 打死"——
         * 后者在容器管理器看来同样是容器停了。 */
        if (prim_write_str("/container-exit", "clean\n") < 0)
            fprintf(stderr, "[init] warn: 写 /container-exit 失败（%s）\n", strerror(errno));
        _exit(0);
    }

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
                   .in_child_pidns = in_child_pidns() };
    const svcmgr_exit_t r = svcmgr_run(&m);
    fprintf(stderr, "[init] svcmgr exited (%d), shutting down\n", (int)r);

    /* 在子 pid namespace 里收到 SIGHUP，说明有人调了 reboot(2)、内核把它降级
     * 成发给我们的信号。服务已经停干净了，此时再调 reboot(2) 只会再收到一个
     * SIGHUP —— 死循环。直接退出，让 namespace 收尾、容器管这一层重拉。
     * LXC 里 reboot 就是这么走的。
     *
     * 裸机上（NSpid 只有一个数）不能退：PID 1 退出 = 内核 panic。那种 SIGHUP
     * 是"重启"的通用约定，落到下面的 RB_AUTOBOOT。 */
    if (r == SVCMGR_REBOOT_NS && in_child_pidns()) {
        /* 容器里 reboot 的协议，systemd 在 src/shutdown/shutdown.c 里说得很直白：
         *   "For reboots we stick to reboot(), since that is how the container
         *    manager learns that a reboot was requested."
         * 容器管理器靠 init 的死法区分两件事：被信号杀死 = 重启，正常退出 = 关机。
         * （systemd 对 poweroff/halt 就是直接 return arg_exit_code，不调 reboot()。）
         *
         * 所以这里不能 _exit(0) —— 那在 LXC 里是关机。必须真的调 reboot(2)，
         * 让内核按 namespace 语义再发一个 SIGHUP 回来，然后按默认动作死掉。
         *
         * 而我们刚才是靠屏蔽 SIGHUP 才活到这一步的，得先把这层保护主动拆掉：
         * 恢复 SIG_DFL、解除屏蔽。systemd 是靠 PID 1 reexec 成 systemd-shutdown
         * 顺带丢掉 handler 做到同一件事 —— 我们单进程没有那次 reexec，只能自己拆。 */
        struct sigaction dfl;
        memset(&dfl, 0, sizeof dfl);
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        (void)sigaction(SIGHUP, &dfl, NULL);
        sigset_t un;
        sigemptyset(&un);
        sigaddset(&un, SIGHUP);
        (void)sigprocmask(SIG_UNBLOCK, &un, NULL);
        sync();
        (void)reboot(RB_AUTOBOOT);
        /* 走到这里说明内核没有降级（我们其实不在子 namespace 里），
         * 或者 reboot 被拒。不管哪种，服务已经停完，退出把控制权交回去。 */
        fprintf(stderr, "[init] namespace reboot: reboot(2) 返回了，退出兜底\n");
        _exit(0);
    }

    /* 默认关机：stop / demo 到期 / 出错全部落到 RB_POWER_OFF。
     * "误重启"比"误关机"难收拾 —— 后者只是停了，前者会带着没修好的问题回来。 */
    int how = RB_POWER_OFF;
    if (r == SVCMGR_REBOOT || r == SVCMGR_REBOOT_NS) how = RB_AUTOBOOT;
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
