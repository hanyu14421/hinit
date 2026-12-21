#include "svc/control.h"
#include "svc/svclog.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

int control_listen(const char *path)
{
    if (strlen(path) >= sizeof(((struct sockaddr_un *)0)->sun_path))
        return -ENAMETOOLONG;

    /* NONBLOCK 是必须的：主循环现在用 accept 循环把 backlog 一次收干净，
     * 阻塞的 listen fd 会在收完之后把整条循环挂在 accept4 上 —— 和"阻塞
     * read 冻住 init"是同一个病的另一个入口。SOCK_NONBLOCK 在这里只作用于
     * 监听 socket 本身，accept 出来的 c 另外由 accept4 的标志决定。 */
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return -errno;

    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path, path, strlen(path) + 1);

    /* 路径上已经有东西时不许无脑删：hinit 是 init，删错了没人能纠正它。
     * 判据和服务 socket 一样（sock.c 的 sock_path_live）：只有"确实是
     * socket 且上面没人监听"（上次崩溃的残留）才删。有人在听 → 那是别的
     * 实例，报 EADDRINUSE；不是 socket → 可能是用户自己的文件，报 EEXIST
     * 让调用方决定，绝不替人删。 */
    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            close(fd);
            return -EEXIST;
        }
        const int live = sock_path_live(path);
        if (live == 1) { close(fd); return -EADDRINUSE; }
        if (live < 0)  { close(fd); return live; }
        if (unlink(path) < 0) {
            const int ue = -errno;
            close(fd);
            return ue;
        }
    }

    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        int e = -errno;
        close(fd);
        return e;
    }
    /* 权限必须在 listen 之前设：listen 之前没有任何人能连上，所以这里
     * 不存在窗口期。bind 之后 socket 文件已按 umask 落地，默认 022 给出
     * 0755 —— 任何本地用户都能 connect 并发 poweroff。这是 dinit 的写法
     * (dinit.cc:1057)，不是我自己想的：带上权限的创建没有原子接口。 */
    if (chmod(path, S_IRUSR | S_IWUSR) < 0) {
        int e = -errno;
        close(fd);
        return e;
    }
    if (listen(fd, HINIT_CTL_BACKLOG) < 0) {
        int e = -errno;
        close(fd);
        return e;
    }
    return fd;
}

/* 从 `..."key":"value"...` 里取值。没有 JSON 转义处理 ——
 * 服务名和 action 都限制成 [a-zA-Z0-9._-]，配置解析和本层白名单各自保证。 */
static int parse_field(const char *req, const char *key, char *dst, size_t cap)
{
    const char *p = strstr(req, key);
    if (!p) return -EINVAL;

    p = strchr(p, ':');
    if (!p) return -EINVAL;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n') p++;
    if (*p != '"') return -EINVAL;
    p++;

    const char *q = strchr(p, '"');
    if (!q) return -EINVAL;

    size_t len = (size_t)(q - p);
    if (len == 0 || len >= cap) return -EINVAL;
    memcpy(dst, p, len);
    dst[len] = '\0';
    return 0;
}

static int parse_name(const char *req, char *dst, size_t cap)
{
    return parse_field(req, "\"name\"", dst, cap);
}

int control_parse(const char *req, ctl_req_t *out)
{
    if (!req || !out) return -EINVAL;
    memset(out, 0, sizeof *out);

    /* showshm 是 status 的别名：同一个动词，两个名字。
     * 别名在协议层认，客户端就只是转发，不用知道谁是谁的别名。 */
    if (strstr(req, "\"status\"") || strstr(req, "\"showshm\"")) {
        out->cmd = CTL_CMD_STATUS;
        return 0;
    }

    /* 状态机不是作者的黑箱：运维发现服务卡住时，第一件事是看表。 */
    if (strstr(req, "\"reload\"")) {
        out->cmd = CTL_CMD_RELOAD;
        return 0;
    }

    if (strstr(req, "\"table\"")) {
        out->cmd = CTL_CMD_TABLE;
        return 0;
    }

    if (strstr(req, "\"shutdown\"")) {
        if (parse_field(req, "\"action\"", out->action, sizeof out->action) < 0)
            return -EINVAL;
        /* 白名单，不是"猜"：认不出来的一律拒绝，绝不默认一个动作 */
        if (strcmp(out->action, "reboot")   != 0 &&
            strcmp(out->action, "poweroff") != 0 &&
            strcmp(out->action, "halt")     != 0)
            return -EINVAL;
        out->cmd = CTL_CMD_SHUTDOWN;
        return 0;
    }

    /* catlog 排在 start 之前：两个动词都带 name，而 "start" 不是 "catlog"
     * 的子串，顺序其实无关 —— 但显式一条命令一条分支比藏在下面清楚。 */
    if (strstr(req, "\"catlog\"")) {
        if (parse_name(req, out->name, sizeof out->name) < 0) return -EINVAL;
        out->cmd = CTL_CMD_CATLOG;
        return 0;
    }

    const int is_start   = strstr(req, "\"start\"")   != NULL;
    const int is_stop    = strstr(req, "\"stop\"")    != NULL;
    const int is_trigger = strstr(req, "\"trigger\"") != NULL;
    if (!is_start && !is_stop && !is_trigger) return -EINVAL;

    if (parse_name(req, out->name, sizeof out->name) < 0) return -EINVAL;
    out->cmd = is_trigger ? CTL_CMD_TRIGGER
             : is_start   ? CTL_CMD_START : CTL_CMD_STOP;
    return 0;
}

int control_render_err(const char *msg, char *out, size_t cap)
{
    int w = snprintf(out, cap, "{\"ok\":false,\"error\":\"%s\"}\n", msg);
    if (w < 0) return -EIO;
    if ((size_t)w >= cap) return -ENOSPC;
    return 0;
}

/* 这一档是"这个服务的死活消息有多可信"。
 * 不显示它，停干净和没停干净在 status 里长得一样。 */
/* "为什么在停"的单值来源。SC_ESCALATED 是"怎么停的"，不是第二个原因 ——
 * 它和 SC_REQUEST 是同一个格子的两种取值，不是叠加的两个标志。 */
static const char *cause_name(stop_cause_t c)
{
    switch (c) {
    case SC_NONE:      return "none";
    case SC_REQUEST:   return "request";
    case SC_ESCALATED: return "escalated";
    case SC_DEPFAIL:   return "depfail";
    case SC_START_TIMEOUT: return "timeout";
    }
    return "?";
}

static const char *type_name(const service_t *s)
{
    switch (s->type) {
    case ST_PROCESS:   return "process";
    case ST_ONESHOT:   return "oneshot";
    case ST_INTERNAL:  return "internal";
    case ST_BGPROCESS: return "bgprocess";
    case ST_SCRIPTED:  return "scripted";
    case ST_TRIGGERED: return "triggered";
    }
    return "?";
}

/* 配额位图转文字：生效的才列出来。写了没生效的已经在启动日志里 warn 过，
 * 这里如实反映"真限住了什么"。 */
static void limits_str(const service_t *s, char *buf, size_t cap)
{
    buf[0] = '\0';
    if (!s->pids_limit && s->cpus <= 0) return;
    snprintf(buf, cap, "%s%s%s",
             (s->cg_limits & 1) ? "pids" : "",
             (s->cg_limits & 1) && (s->cg_limits & 2) ? "," : "",
             (s->cg_limits & 2) ? "cpu" : "");
    if (!buf[0]) snprintf(buf, cap, "none");
}

static const char *iso_name(const service_t *s)
{
    /* 运行中用 cg_ok，停下之后用 cg_used —— 见 svcdef.h 的说明 */
    /* 共享笼子单独一档：有笼子这个事实要说，没有隔离这个事实更要说。
     * 都写成 cgroup 等于宣称了一件没发生的事。 */
    if (s->cg_shared) return "cgroup-shared";
    if (s->cg_ok || s->cg_used) return "cgroup";
    if (s->pgid > 0) return "pgroup";
    return "none";
}

int control_render_status(const service_t *svcs, int n, char *out, size_t cap)
{
    size_t off = 0;

#define APPEND(...) do {                                                      \
        if (off >= cap) return -ENOSPC;                                       \
        int w_ = snprintf(out + off, cap - off, __VA_ARGS__);                  \
        if (w_ < 0) return -EIO;                                              \
        if ((size_t)w_ >= cap - off) return -ENOSPC;                           \
        off += (size_t)w_;                                                    \
    } while (0)

    APPEND("{\"ok\":true,\"n\":%d,\"svc\":[", n);
    for (int i = 0; i < n; i++) {
        const service_t *s = &svcs[i];
        char lims[16];
        limits_str(s, lims, sizeof lims);
        APPEND("%s{\"name\":\"%s\",\"type\":\"%s\",\"state\":\"%s\","
               "\"desired\":\"%s\","
               "\"pid\":%d,\"restarts\":%u,\"fail\":\"%s\",\"settled\":%d,"
               "\"cause\":\"%s\",\"iso\":\"%s\",\"limits\":\"%s\","
               "\"sock\":\"%s\"}",
               i ? "," : "",
               s->name, type_name(s), state_name(s->cur),
               s->desired == D_UP ? "up" : "down",
               (int)s->pid, s->restarts, fail_name(s->fail), s->settled,
               cause_name(s->stop_cause), iso_name(s), lims,
               s->sock_path ? s->sock_path : "");
    }
    APPEND("]}\n");
#undef APPEND
    return 0;
}

int control_render_one(const service_t *s, char *out, size_t cap)
{
    char lims[16];
    limits_str(s, lims, sizeof lims);
    int w = snprintf(out, cap,
        "{\"ok\":true,\"svc\":{\"name\":\"%s\",\"type\":\"%s\",\"state\":\"%s\","
        "\"desired\":\"%s\","
        "\"pid\":%d,\"restarts\":%u,\"fail\":\"%s\",\"settled\":%d,"
        "\"cause\":\"%s\",\"iso\":\"%s\",\"limits\":\"%s\","
        "\"sock\":\"%s\"}}\n",
        s->name, type_name(s), state_name(s->cur),
        s->desired == D_UP ? "up" : "down",
        (int)s->pid, s->restarts, fail_name(s->fail), s->settled,
        cause_name(s->stop_cause), iso_name(s), lims,
        s->sock_path ? s->sock_path : "");
    if (w < 0) return -EIO;
    if ((size_t)w >= cap) return -ENOSPC;
    return 0;
}

int control_render_table(char *out, size_t cap)
{
    size_t off = 0;

#define APPEND(...) do {                                                      \
        if (off >= cap) return -ENOSPC;                                       \
        int w_ = snprintf(out + off, cap - off, __VA_ARGS__);                  \
        if (w_ < 0) return -EIO;                                              \
        if ((size_t)w_ >= cap - off) return -ENOSPC;                           \
        off += (size_t)w_;                                                    \
    } while (0)

    const int n = state_edge_count();
    APPEND("{\"ok\":true,\"n\":%d,\"edges\":[", n);
    for (int i = 0; i < n; i++) {
        why_t w; state_t f, t;
        if (state_edge(i, &w, &f, &t) < 0) continue;
        APPEND("%s{\"why\":\"%s\",\"from\":\"%s\",\"to\":\"%s\"}",
               i ? "," : "", why_name(w), state_name(f), state_name(t));
    }
    APPEND("]}\n");
#undef APPEND
    return 0;
}

int control_render_shutdown(const char *action, char *out, size_t cap)
{
    int w = snprintf(out, cap, "{\"ok\":true,\"action\":\"%s\"}\n", action);
    if (w < 0) return -EIO;
    if ((size_t)w >= cap) return -ENOSPC;
    return 0;
}

int control_respond(const char *req, const service_t *svcs, int n,
                    char *out, size_t cap)
{
    ctl_req_t q;
    if (control_parse(req, &q) < 0 || q.cmd != CTL_CMD_STATUS)
        return control_render_err("unknown command", out, cap);
    return control_render_status(svcs, n, out, cap);
}

/* 日志是外部进程写出来的字节流：可能带引号、反斜杠、裸控制字符。
 * 原样塞进 NDJSON 会把这条记录弄坏，而控制面是"一行一条"的协议 ——
 * 坏一行不是丢一条日志，是让这一整次读取卡在半条记录上。
 * 只算长度时传 dst = NULL。返回值是"完整写出需要的字节数"。 */
static size_t json_esc(char *dst, size_t cap, const char *src, size_t n)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        const unsigned char ch = (unsigned char)src[i];
        char tmp[8];
        size_t tl;

        if (ch == '"' || ch == '\\') { tmp[0] = '\\'; tmp[1] = (char)ch; tl = 2; }
        else if (ch == '\n') { tmp[0] = '\\'; tmp[1] = 'n'; tl = 2; }
        else if (ch == '\t') { tmp[0] = '\\'; tmp[1] = 't'; tl = 2; }
        else if (ch == '\r') { tmp[0] = '\\'; tmp[1] = 'r'; tl = 2; }
        else if (ch < 0x20)   { tl = (size_t)snprintf(tmp, sizeof tmp, "\\u%04x", ch); }
        else { tmp[0] = (char)ch; tl = 1; }   /* >=0x80 原样透传：日志是字节流，不假装它是 UTF-8 */

        if (dst && o + tl < cap) memcpy(dst + o, tmp, tl);
        o += tl;
    }
    return o;
}

/* 日志是任意字节流，JSON 字符串要求合法 Unicode。一个孤立的 0xFF 就能让
 * 整条 NDJSON 变成非法 UTF-8，而"不合法字节"没有正确的转义写法 ——
 * 转 \u00ff 是把字节 0xFF 改写成 U+00FF，转 U+FFFD 是静默丢信息。
 * 唯一无损又协议安全的是 Base64。 */
static size_t b64_enc(char *dst, size_t cap, const char *src, size_t n)
{
    static const char T[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0, i = 0;

    for (; i + 3 <= n; i += 3) {
        if (o + 4 > cap) return o;
        const unsigned v = ((unsigned char)src[i] << 16)
                         | ((unsigned char)src[i + 1] << 8)
                         | (unsigned char)src[i + 2];
        dst[o++] = (char)T[(v >> 18) & 63];
        dst[o++] = (char)T[(v >> 12) & 63];
        dst[o++] = T[(v >> 6) & 63];
        dst[o++] = T[v & 63];
    }
    if (i < n && o + 4 <= cap) {   /* 尾巴 1~2 字节，补 '=' */
        const unsigned v = ((unsigned char)src[i] << 16)
                         | ((i + 1 < n ? (unsigned char)src[i + 1] : 0u) << 8);
        dst[o++] = T[(v >> 18) & 63];
        dst[o++] = T[(v >> 12) & 63];
        dst[o++] = (char)((i + 1 < n) ? T[(v >> 6) & 63] : '=');
        dst[o++] = '=';
    }
    return o;
}

int control_render_catlog(const service_t *s, char *out, size_t cap)
{
    /* 控制面一次回 4 KiB，环形缓冲可以到 1 MiB —— 装不下。给的是**最新**的
     * 一段（`log_buf_tail` 保证起点落在整行上），base64 后仍远小于 4 KiB。
     * 截断了就置 truncated，不假装那是全部。 */
    enum { RAW_CAP = 512 };
    char raw[RAW_CAP];
    int cut = 0;
    const size_t got = log_buf_tail(s, raw, sizeof raw, &cut);

    char name[128];
    const size_t nneed = json_esc(NULL, 0, s->name, strlen(s->name));
    (void)json_esc(name, sizeof name, s->name, strlen(s->name));
    name[nneed < sizeof name ? nneed : sizeof name - 1] = '\0';

    const int hw = snprintf(out, cap,
        "{\"ok\":true,\"name\":\"%s\",\"bytes\":%zu,\"truncated\":%s,\"log_b64\":\"",
        name, s->log_used, cut ? "true" : "false");
    if (hw < 0 || (size_t)hw >= cap) return -ENOSPC;

    /* 收尾是 "\"}\n" 三个字节 + NUL。容量不够就明确失败 ——
     * 不再出现"在 0 上减一"的下溢：那会让 out + o 直接飞出去。 */
    size_t o = (size_t)hw;
    if (cap < o + 4 + 4) return -ENOSPC;
    const size_t room = (cap - o - 4) & ~(size_t)3;
    if (room < ((got + 2) / 3) * 4) return -ENOSPC;  /* 装不下就报错，不写半截 */

    o += b64_enc(out + o, room, raw, got);
    const int tw = snprintf(out + o, cap - o, "\"}\n");
    if (tw < 0 || (size_t)tw >= cap - o) return -ENOSPC;
    return 0;
}
