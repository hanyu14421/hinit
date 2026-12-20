#ifndef CONTROL_H
#define CONTROL_H
#include "svc/svcdef.h"
#include <stddef.h>

/*
 * 控制面：unix socket + 一行一条 JSON（NDJSON）。
 *
 * 这一层**只解析和渲染，不碰任何状态**。start/stop 的效果由调用方
 * （svcmgr）交给 sched 的 desired_set —— desired 只有一个写者，
 * 控制面不能绕过去直接改 service_t。
 *
 * 不写 JSON 解析器：只匹配固定命令字，输入上限 256 字节。
 * 在 PID 1 里解析外部输入，攻击面越小越好；不认的命令显式拒绝。
 */

#define HINIT_CTL_PATH "/run/hinit.sock"

/* listen backlog。4 太小：客户端突发几条连接就会撞 EAGAIN，而控制面本来
 * 就是"人在连着敲"的场景。连接表是 8 槽，backlog 给到两倍留余量。 */
#define HINIT_CTL_BACKLOG 16

typedef enum {
    CTL_CMD_UNKNOWN = 0,
    CTL_CMD_STATUS,
    CTL_CMD_START,
    CTL_CMD_STOP,
    CTL_CMD_SHUTDOWN,        /* 要 action: reboot | poweroff | halt */
    CTL_CMD_TABLE,           /* 把状态机本身吐出来：调不动的时候先看表 */
    CTL_CMD_RELOAD,          /* 重新读配置目录 */
    CTL_CMD_TRIGGER,         /* triggered 服务的就绪门：推开一次，此后一直开着 */
    CTL_CMD_CATLOG,          /* 把某个服务的 log-type=buffer 内容吐出来 */
} ctl_cmd_t;

typedef struct {
    ctl_cmd_t cmd;
    char      name[CFG_MAX_NAME];    /* start/stop 必有；status 为空 */
    char      action[16];            /* shutdown 必有：reboot | poweroff | halt */
} ctl_req_t;

/* 在 path 上监听。返回 fd 或 -errno（-ENAMETOOLONG / -EADDRINUSE ...）。 */
int control_listen(const char *path);

/* 纯解析。0 = 认得的命令；-EINVAL = 不认、或 start/stop 缺 name。 */
int control_parse(const char *req, ctl_req_t *out);

/* 纯渲染。缓冲不够一律 -ENOSPC，绝不静默截断。 */
int control_render_status(const service_t *svcs, int n, char *out, size_t cap);
int control_render_one(const service_t *s, char *out, size_t cap);
int control_render_err(const char *msg, char *out, size_t cap);
int control_render_shutdown(const char *action, char *out, size_t cap);
int control_render_table(char *out, size_t cap);
/* log-type=buffer 的尾巴（截断时 truncated=true，不假装是全部） */
int control_render_catlog(const service_t *s, char *out, size_t cap);

/* 兼容层：只认 status 的一行进一行出。测试与单发查询用。 */
int control_respond(const char *req, const service_t *svcs, int n,
                    char *out, size_t cap);


#endif
