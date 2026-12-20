#ifndef SVCMGR_H
#define SVCMGR_H
#include "svc/svcdef.h"

/*
 * 服务管理器：只管"服务从 desired 到 current"，不知道 PID 1 存在。
 *
 * 不可调用（本层禁止）：
 *   getpid() == 1 判断、mount、umount、reboot、kill(-1)
 * 那些是 init.c 的事。这一层放到任何进程里都能跑。
 */

/*
 * 为什么不是"就一个 STOP"：调用者要据此决定 reboot 还是 poweroff。
 * 本层不知道有 reboot 这个 syscall，但它必须能表达"用户要的是哪一种"。
 */
typedef enum {
    SVCMGR_STOP = 0,      /* SIGTERM：停下来（容器里被 docker stop 走这条） */
    SVCMGR_REBOOT,        /* SIGINT / 控制面 shutdown reboot（Ctrl-Alt-Del 是 SIGINT） */
    SVCMGR_REBOOT_NS,     /* SIGHUP：pid namespace 里内核把 reboot(2) 降级成发给 init 的
                           * 信号（reboot_pid_ns 用 SEND_SIG_PRIV，绕过 sigprocmask，
                           * 屏蔽了也照样送达）。服务已经停干净，调用方不该再调
                           * reboot(2) —— 那会再收到一个 SIGHUP，死循环。 */
    SVCMGR_POWEROFF,      /* 控制面 shutdown poweroff（断电） */
    SVCMGR_HALT,          /* 控制面 shutdown halt（停机，不断电） */
    SVCMGR_DEMO_DONE,     /* --demo 到时 */
    SVCMGR_ERROR,         /* 事件循环故障 */
} svcmgr_exit_t;

typedef struct {
    service_t   *svcs;
    int          n;
    unsigned     demo_sec;   /* 0 = 永久运行 */
    /* reload 的入口。cfg == NULL 表示服务表不是从目录读来的
     * （内置表 / 调用方自己喂的数组）—— 那种情况下 reload 应当被拒绝，
     * 因为没有"重新读一次"的对象。 */
    config_t    *cfg;
    const char  *cfg_dir;
    /* ---- 用户实例 ---- *
     * 同一个 svcmgr，跑在用户会话里：不是 PID 1、不碰 mount、不关机。
     * 路径必须能改，否则一个用户实例会和系统实例抢 /run/hinit.sock。 */
    int          is_user;
    /* 由调用方填：自己在不在子 pid namespace 里。只有它能区分
     * "SIGHUP 是内核把 reboot(2) 降级了"和"裸机上有人 kill -HUP 1"。 */
    int          in_child_pidns;
    const char  *sock_path;   /* NULL = 用 HINIT_CTL_PATH */
    const char  *log_dir;     /* NULL = 用 HINIT_LOG_DIR */
    const char  *log_path;    /* NULL = 用 HINIT_LOG_PATH */
} svcmgr_t;

/* 跑协调循环，直到收到停止信号或 demo 到时。
 * 返回前保证：所有服务已 SIGTERM → 等待 → SIGKILL → 收尸完毕。
 * 返回后调用者负责"这台机器要不要关机"——本层不管。 */
svcmgr_exit_t svcmgr_run(svcmgr_t *m);
#endif
