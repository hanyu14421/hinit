#include "pid1/init.h"

#include "core/prim.h"
#include "core/cgroup.h"
#include "svc/svcdef.h"
#include "pid1/svcmgr.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* 找一个能写的目录，返回 NULL 表示哪个都没有。
 * 顺序照 dinit：XDG_RUNTIME_DIR 优先（会话结束自动清），退到 HOME。 */
static const char *pick_runtime_dir(char *buf, size_t cap, int *is_xdg)
{
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && *xdg) {
        snprintf(buf, cap, "%s", xdg);
        *is_xdg = 1;
        return buf;
    }
    const char *home = getenv("HOME");
    if (home && *home) {
        snprintf(buf, cap, "%s", home);
        *is_xdg = 0;
        return buf;
    }
    return NULL;
}

static const char *pick_config_dir(char *buf, size_t cap)
{
    /* HINIT_DIR 优先：和系统实例同一个变量，方便测试和换目录 */
    const char *d = getenv("HINIT_DIR");
    if (d && *d) { snprintf(buf, cap, "%s", d); return buf; }

    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) { snprintf(buf, cap, "%s/hinit.d", xdg); return buf; }

    const char *home = getenv("HOME");
    if (home && *home) { snprintf(buf, cap, "%s/.config/hinit.d", home); return buf; }
    return NULL;
}

/* 两个入口共用一个实现，因为它们的差别只有三处：配置目录、socket 落地位置、
 * SIGHUP 的语义。共同点是从来不做宿主级动作 —— 没有 mount、没有 umount、
 * 没有 kill(-1)、没有 reboot(2)，一条都没有。
 *
 * as_container = 0：用户会话里管自己的服务（--user）
 * as_container = 1：chroot 这类"有文件系统隔离、但没有 pid namespace"的
 *                   环境里当 init 用（--container）。这种环境没有 1 号进程，
 *                   hinit 永远不会是 child_reaper，所以它只能做"管服务 +
 *                   收自己的子进程"，不能做"关这台机"。 */
static int run_without_pid1(int as_container)
{
    static char rundir[512], cdir[512];
    int is_xdg = 0;

    if (!as_container && !pick_runtime_dir(rundir, sizeof rundir, &is_xdg)) {
        fprintf(stderr, "[hinit] fatal: 既没有 XDG_RUNTIME_DIR 也没有 HOME\n");
        return 1;
    }
    if (as_container) {
        const char *d = getenv("HINIT_DIR");   /* 测试要能换目录 */
        snprintf(cdir, sizeof cdir, "%s", (d && *d) ? d : "/etc/hinit.d");
    } else if (!pick_config_dir(cdir, sizeof cdir)) {
        fprintf(stderr, "[hinit] fatal: 找不到配置目录（设 HINIT_DIR 或 HOME）\n");
        return 1;
    }

    /* socket 名字跟着放法走：有 XDG 就直接 hinit.sock（目录是干净的），
     * 退到 HOME 时加点前缀，否则 $HOME 里会多一个裸 socket 文件。
     * dinit 也是这么分的（XDG 下叫 dinitctl，HOME 下叫 .dinitctl）。 */
    static char sock[768], ldir[768], lpath[1024];
    if (as_container) {
        /* 绝不和宿主的 /run/hinit.sock 抢名字。chroot 常常把宿主的 /run
         * bind 进去，同名就会 unlink 掉真正的 init 的控制面。 */
        /* 两个都认：HINIT_CTL_PATH 是"放哪"的历史名字，HINIT_SOCK 是
         * hinitctl 唯一认的名字。只认前者的话，container 模式下必须给两个
         * 变量各设一遍才连得上 —— 而 svcmgr 那边写着"服务端也认 HINIT_SOCK"，
         * 实际因为 m->sock_path 已经有值而永远走不到那一行。 */
        const char *o = getenv("HINIT_CTL_PATH");
        if (!o || !*o) o = getenv("HINIT_SOCK");
        snprintf(sock, sizeof sock, "%s", (o && *o) ? o : "/run/hinit-container.sock");
        const char *ld = getenv("HINIT_LOG_DIR");
        snprintf(ldir, sizeof ldir, "%s", (ld && *ld) ? ld : "/run/hinit-container");
    } else if (is_xdg) {
        snprintf(sock, sizeof sock, "%s/hinit.sock", rundir);
        snprintf(ldir, sizeof ldir, "%s/hinit", rundir);
    } else {
        snprintf(sock, sizeof sock, "%s/.hinit.sock", rundir);
        snprintf(ldir, sizeof ldir, "%s/.hinit", rundir);
    }
    snprintf(lpath, sizeof lpath, "%s/log", ldir);

    /* 用户会话里 pid 1 不是我们，孤儿会落到 pid 1 上。
     * 但设了 subreaper 之后，服务 fork 出去的孙子归我们收 ——
     * 不设的话它们变成 pid 1 的孩子，我们再也看不到，也杀不到。 */
    if (prim_subreaper() < 0)
        fprintf(stderr, "[hinit] warn: PR_SET_CHILD_SUBREAPER failed (%s)\n",
                strerror(errno));

    /* cgroup：只有"自己所在的 cgroup"可写才算数。
     * 读 /proc/self/cgroup 拿路径，rebase 到 /sys/fs/cgroup 下面。
     *
     * proot 下整段跳过：它伪造 /proc，/proc/self/cgroup 里写的是宿主的
     * 路径，照着去设限额，限制的是宿主上那群进程。 */
    static char cgbase[512];
    const int proc_ok = proc_is_trustworthy();
    fprintf(stderr, "[hinit] run-as 后端: %s\n", svc_id_backend());
    if (!proc_ok)
        fprintf(stderr, "[hinit] /proc 不可信（%s）："
                        "namespace 与 cgroup 路径一律不采用，全程禁用 cgroup\n",
                proc_untrusted_reason());

    if (proc_ok && !getenv("HINIT_NO_CGROUP")
        && cgroup_base_from_self(cgbase, sizeof cgbase) == 0) {
        if (cgroup_set_base(cgbase) == 0)
            fprintf(stderr, "[hinit] cgroup 根: %s\n", cgbase);
    } else {
        fprintf(stderr, "[hinit] cgroup 不可用，服务只靠进程组\n");
    }

    static config_t cfg;
    char cerr[256] = "";
    service_t *svcs = NULL;
    int n = 0, have_cfg = 0;

    if (caps_is_dir(cdir)) {
        if (cfg_load_dir(&cfg, cdir, cerr, sizeof cerr) < 0) {
            fprintf(stderr, "[hinit] fatal: %s 解析失败: %s\n", cdir, cerr);
            return 1;
        }
        if (cfg.nwarn > 0)
            fprintf(stderr, "[hinit] warn: %d 条目录依赖找不到，已忽略\n", cfg.nwarn);
        if (cfg.n > 0) { svcs = cfg.svcs; n = cfg.n; have_cfg = 1; }
    }

    const char *d = getenv("HINIT_DEMO");
    if (!have_cfg) {
        if (!d) {
            /* 和系统实例同一条规矩：零服务不装作跑起来了 */
            fprintf(stderr, "[hinit] fatal: %s 里没有服务\n", cdir);
            return 1;
        }
        svcs = services_builtin(&n);
        fprintf(stderr, "[hinit] HINIT_DEMO 模式：内置服务表（%d 个）\n", n);
    }

    fprintf(stderr, "[hinit] %s：%d 个服务，socket %s\n",
            as_container ? "容器实例（非 child_reaper）" : "用户实例", n, sock);

    svcmgr_t m = { .svcs = svcs, .n = n,
                   .demo_sec = d ? (unsigned)strtoul(d, NULL, 10) : 0,
                   .cfg = have_cfg ? &cfg : NULL,
                   .cfg_dir = cdir,
                   .is_user = as_container ? 0 : 1,
                   .sock_path = sock,
                   .log_dir = ldir,
                   .log_path = lpath };

    const svcmgr_exit_t r = svcmgr_run(&m);
    if (as_container)
        fprintf(stderr,
                "[hinit] 容器实例退出（%d）。只停服务：没有 pid namespace 的 1 号身份，"
                "umount 和 reboot(2) 都不该由我们做。本进程退出就是容器关机的全部含义："
                "外层看 exit 状态即可\n", (int)r);
    else
        fprintf(stderr, "[hinit] 退出 (%d)\n", (int)r);
    return r == SVCMGR_ERROR ? 1 : 0;
}

int user_main(void)      { return run_without_pid1(0); }

/* chroot 里当 init：读 /etc/hinit.d、管服务、收自己的子进程，
 * 但永远不碰 mount/umount/kill(-1)/reboot —— 那四件事只有
 * child_reaper 能做，chroot 里没有 1 号。 */
int container_main(void) { return run_without_pid1(1); }
