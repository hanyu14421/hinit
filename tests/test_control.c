/* control_respond 的 oracle：纯字符串进，纯字符串出，不需要 socket。 */
#include "svc/control.h"
#include "svc/svclog.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

static int fails = 0, checks = 0;
#define OK(c) do {                                                          \
    checks++;                                                               \
    if (!(c)) { printf("FAIL  %s:%d  %s\n", __FILE__, __LINE__, #c); fails++; } \
} while (0)

static service_t mk(const char *n, state_t c, desired_t d, pid_t p, unsigned r, fail_t f)
{
    service_t s;
    memset(&s, 0, sizeof s);
    s.name = n; s.cur = c; s.desired = d; s.pid = p; s.restarts = r; s.fail = f;
    return s;
}

int main(void)
{
    service_t svcs[2] = {
        mk("tick", S_UP,     D_UP, 117, 2, F_NONE),
        mk("fail", S_FAILED, D_UP,   0, 3, F_EXIT),
    };
    char out[4096];
    int r;

    r = control_respond("{\"cmd\":\"status\"}\n", svcs, 2, out, sizeof out);
    OK(r == 0);
    OK(strstr(out, "\"ok\":true")        != NULL);
    OK(strstr(out, "\"n\":2")            != NULL);
    OK(strstr(out, "\"name\":\"tick\"")  != NULL);
    OK(strstr(out, "\"state\":\"up\"")   != NULL);
    OK(strstr(out, "\"pid\":117")        != NULL);
    OK(strstr(out, "\"restarts\":2")     != NULL);
    OK(strstr(out, "\"name\":\"fail\"")  != NULL);
    OK(strstr(out, "\"state\":\"failed\"") != NULL);
    OK(strstr(out, "\"fail\":\"exit\"")  != NULL);
    OK(strstr(out, "\"desired\":\"up\"") != NULL);
    OK(strstr(out, "} ,{") == NULL && strstr(out, "},{") != NULL);  /* 两条之间有逗号 */
    OK(out[strlen(out) - 1] == '\n');    /* 一行一条，NDJSON */

    /* 未知命令：显式拒绝，且不泄漏服务名 */
    r = control_respond("{\"cmd\":\"launch_nuke\"}\n", svcs, 2, out, sizeof out);
    OK(r == 0);
    OK(strstr(out, "\"ok\":false")     != NULL);
    OK(strstr(out, "unknown command")  != NULL);
    OK(strstr(out, "tick")             == NULL);

    /* 缓冲不够必须报错，不能静默截断（截断的 JSON 客户端只会看到半个对象） */
    char tiny[64];
    OK(control_respond("{\"cmd\":\"status\"}\n", svcs, 2, tiny, sizeof tiny) == -ENOSPC);

    /* 空表 */
    r = control_respond("{\"cmd\":\"status\"}\n", svcs, 0, out, sizeof out);
    OK(r == 0);
    OK(strstr(out, "\"n\":0")     != NULL);
    OK(strstr(out, "\"svc\":[]")  != NULL);

    /* ---- control_parse：纯解析，不碰服务表 ---- */
    ctl_req_t q;
    OK(control_parse("{\"cmd\":\"status\"}\n", &q) == 0);
    OK(control_parse("{\"cmd\":\"status\"}\n", &q) == 0 && q.cmd == CTL_CMD_STATUS);
    /* showshm 是 status 的别名，走同一条渲染路径 */
    OK(control_parse("{\"cmd\":\"showshm\"}\n", &q) == 0 && q.cmd == CTL_CMD_STATUS);
    OK(q.cmd == CTL_CMD_STATUS);
    OK(control_parse("{\"cmd\":\"start\",\"name\":\"tick\"}\n", &q) == 0);
    OK(q.cmd == CTL_CMD_START && strcmp(q.name, "tick") == 0);
    OK(control_parse("{\"cmd\":\"stop\",\"name\":\"fail\"}\n", &q) == 0);
    OK(q.cmd == CTL_CMD_STOP && strcmp(q.name, "fail") == 0);
    /* start 缺 name、name 为空、未知命令 → 全部 -EINVAL，不猜 */
    OK(control_parse("{\"cmd\":\"start\"}\n", &q) == -EINVAL);
    OK(control_parse("{\"cmd\":\"start\",\"name\":\"\"}\n", &q) == -EINVAL);
    OK(control_parse("{\"cmd\":\"launch_nuke\"}\n", &q) == -EINVAL);

    /* shutdown：动作必须白名单，认不出来的拒绝，绝不默认 */
    OK(control_parse("{\"cmd\":\"shutdown\",\"action\":\"reboot\"}\n", &q) == 0);
    OK(q.cmd == CTL_CMD_SHUTDOWN && strcmp(q.action, "reboot") == 0);
    OK(control_parse("{\"cmd\":\"shutdown\",\"action\":\"poweroff\"}\n", &q) == 0);
    OK(q.cmd == CTL_CMD_SHUTDOWN && strcmp(q.action, "poweroff") == 0);
    OK(control_parse("{\"cmd\":\"shutdown\",\"action\":\"halt\"}\n", &q) == 0);
    OK(q.cmd == CTL_CMD_SHUTDOWN && strcmp(q.action, "halt") == 0);
    OK(control_parse("{\"cmd\":\"shutdown\"}\n", &q) == -EINVAL);
    OK(control_parse("{\"cmd\":\"shutdown\",\"action\":\"suspend\"}\n", &q) == -EINVAL);

    char sd[128];
    OK(control_render_shutdown("reboot", sd, sizeof sd) == 0);
    OK(strstr(sd, "\"action\":\"reboot\"") != NULL);
    OK(control_render_shutdown("reboot", sd, 8) == -ENOSPC);

    /* render_one 与 status 数组里的元素同形，客户端可以复用一套解析 */
    char one[512];
    OK(control_render_one(&svcs[0], one, sizeof one) == 0);
    OK(strstr(one, "\"ok\":true") != NULL);
    OK(strstr(one, "\"name\":\"tick\"") != NULL);
    OK(strstr(one, "\"svc\":{") != NULL);
    OK(control_render_one(&svcs[0], one, 16) == -ENOSPC);

    /* 路径超过 sun_path */
    char longp[256];
    memset(longp, 'a', sizeof longp - 1);
    longp[sizeof longp - 1] = '\0';
    OK(control_listen(longp) == -ENAMETOOLONG);

    /* ---- catlog 的线协议：日志是任意字节流，不能直接进 JSON 字符串 ---- */
    {
        service_t cs;
        memset(&cs, 0, sizeof cs);
        cs.name = "svc";
        cs.out_mode = OUT_BUFFER;

        /* 里面有一个孤立的 0xFF —— 严格 JSON 解析器读到它就该报错。
         * 这个用例存在的理由：日志来自外部进程，不是我们生成的文本。 */
        /* append 会补一个换行，这里不自己带 —— 否则比对时要多算一个字节 */
        const char bomb[] = "ok\n\xff\xfe" "end";
        const char want[] = "ok\n\xff\xfe" "end\n";   /* log_buf_append 补的换行 */
        log_buf_append(&cs, bomb, sizeof bomb - 1);

        char resp[4096];
        OK(control_render_catlog(&cs, resp, sizeof resp) == 0);
        OK(strstr(resp, "\"truncated\":false") != NULL);
        OK(strstr(resp, "log_b64") != NULL);

        /* 独立解一遍（不复用被测的编码器，否则两个错误能互相抵消） */
        const char *p = strstr(resp, "\"log_b64\":\"");
        OK(p != NULL);
        if (p) {
            static const char T[] =
                "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            char back[64];
            size_t bn = 0;
            unsigned acc = 0;
            int nbits = 0;
            for (p += 11; *p && *p != '"'; p++) {
                const char *hit = strchr(T, *p);
                if (!hit) continue;
                acc = (acc << 6) | (unsigned)(hit - T);
                nbits += 6;
                if (nbits >= 8 && bn < sizeof back) {
                    nbits -= 8;
                    back[bn++] = (char)((acc >> nbits) & 0xff);
                }
            }
            OK(bn == sizeof want - 1);
            OK(bn == sizeof want - 1 && memcmp(back, want, bn) == 0);
        }

        /* 输出缓冲小到装不下：返回错误而不是越界写（ASAN 会抓越界，
         * 但下溢那种写法在某些容量下会先算出一个巨大的 size_t） */
        OK(control_render_catlog(&cs, resp, 40) < 0);
        OK(control_render_catlog(&cs, resp, 8) < 0);
        log_ring_release(&cs);
    }

    printf("control: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
