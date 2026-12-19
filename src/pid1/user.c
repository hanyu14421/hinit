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

int user_main(void)
{
    static char rundir[512], cdir[512];
    int is_xdg = 0;

    if (!pick_runtime_dir(rundir, sizeof rundir, &is_xdg)) {
        fprintf(stderr, "[hinit] fatal: 既没有 XDG_RUNTIME_DIR 也没有 HOME\n");
        return 1;
    }
    if (!pick_config_dir(cdir, sizeof cdir)) {
        fprintf(stderr, "[hinit] fatal: 找不到配置目录（设 HINIT_DIR 或 HOME）\n");
        return 1;
    }

    /* socket 名字跟着放法走：有 XDG 就直接 hinit.sock（目录是干净的），
     * 退到 HOME 时加点前缀，否则 $HOME 里会多一个裸 socket 文件。
     * dinit 也是这么分的（XDG 下叫 dinitctl，HOME 下叫 .dinitctl）。 */
    static char sock[768], ldir[768], lpath[1024];
    if (is_xdg) {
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
     * 读 /proc/self/cgroup 拿路径，rebase 到 /sys/fs/cgroup 下面。 */
    static char cgbase[512];
    fprintf(stderr, "[hinit] run-as 后端: %s\n", svc_id_backend());

    if (!getenv("HINIT_NO_CGROUP") && cgroup_base_from_self(cgbase, sizeof cgbase) == 0) {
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

    fprintf(stderr, "[hinit] 用户实例：%d 个服务，socket %s\n", n, sock);

    svcmgr_t m = { .svcs = svcs, .n = n,
                   .demo_sec = d ? (unsigned)strtoul(d, NULL, 10) : 0,
                   .cfg = have_cfg ? &cfg : NULL,
                   .cfg_dir = cdir,
                   .is_user = 1,
                   .sock_path = sock,
                   .log_dir = ldir,
                   .log_path = lpath };

    const svcmgr_exit_t r = svcmgr_run(&m);
    fprintf(stderr, "[hinit] 退出 (%d)\n", (int)r);
    return r == SVCMGR_ERROR ? 1 : 0;
}
