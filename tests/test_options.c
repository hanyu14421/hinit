/* dinit 的语法对齐：只测"真实 dinit 服务文件能不能原样进来"那些点。
 * 放在独立文件里，是因为 svcdef.c 的键面还会继续补，而 test_config.c 已经
 * 贴着 1300 行上限。 */
#include "svc/svcdef.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

static int fails = 0, checks = 0;

#define OK(c) do {                                                          \
    checks++;                                                               \
    if (!(c)) { printf("FAIL  %s:%d  %s\n", __FILE__, __LINE__, #c); fails++; } \
} while (0)

/* dinit 把若干行为塞进 `options = a b c` 这一个键。hinit 早期把它们做成
 * 独立键，于是真实 dinit 服务文件在 hinit 里会撞「未知键」直接不加载 ——
 * 而几乎每份 dinit 服务文件都写着 options。 */
static void t_options(void)
{
    static config_t cfg;
    char err[256];

    err[0] = '\0';
    int r = cfg_parse(&cfg, 0, "o1",
        "type = process\ncommand = /bin/true\n"
        "options = no-new-privs signal-process-only\n", err, sizeof err);
    OK(r == 0);
    if (r == 0) {
        OK(cfg.svcs[0].no_new_privs == 1);
        OK(cfg.svcs[0].sig_proc_only == 1);
        OK(cfg.svcs[0].skippable == 0);          /* 没写的不能跟着开 */
    } else printf("      err=%s\n", err);

    /* dinit 的 options 是加法：多行累加 */
    err[0] = '\0';
    r = cfg_parse(&cfg, 0, "o2",
        "type = process\ncommand = /bin/true\n"
        "options = no-new-privs\noptions = skippable\n", err, sizeof err);
    OK(r == 0);
    if (r == 0) { OK(cfg.svcs[0].no_new_privs == 1); OK(cfg.svcs[0].skippable == 1); }
    else printf("      err=%s\n", err);

    /* console 家族已经在 svccon 里实现了，options 里写它要真的接到那个状态上 */
    err[0] = '\0';
    r = cfg_parse(&cfg, 0, "o3",
        "type = process\ncommand = /bin/true\noptions = runs-on-console\n",
        err, sizeof err);
    OK(r == 0);
    if (r == 0) OK(cfg.svcs[0].console_mode == CON_RUNS);
    else printf("      err=%s\n", err);

    err[0] = '\0';
    r = cfg_parse(&cfg, 0, "o3b",
        "type = process\ncommand = /bin/true\noptions = shares-console\n",
        err, sizeof err);
    OK(r == 0);
    if (r == 0) OK(cfg.svcs[0].console_mode == CON_SHARES);

    /* 真正不实现的必须报错，不能静默忽略 */
    const char *reject[] = { "always-chain", "kill-all-on-stop", "pass-cs-fd", "starts-log" };
    for (unsigned i = 0; i < sizeof reject / sizeof reject[0]; i++) {
        char body[256];
        snprintf(body, sizeof body,
                 "type = process\ncommand = /bin/true\noptions = %s\n", reject[i]);
        err[0] = '\0';
        r = cfg_parse(&cfg, 0, "o3c", body, err, sizeof err);
        OK(r < 0);
        OK(strstr(err, "不实现") != NULL);
        OK(strstr(err, reject[i]) != NULL);
    }

    /* 空的 options 不是「什么都不做」，是一个写坏了的行 */
    err[0] = '\0';
    r = cfg_parse(&cfg, 0, "o4",
        "type = process\ncommand = /bin/true\noptions = \n", err, sizeof err);
    OK(r < 0);

    /* secure-bits 是 dinit manpage 里的另一种拼法，同一个键 */
    err[0] = '\0';
    r = cfg_parse(&cfg, 0, "o5",
        "type = process\ncommand = /bin/true\nsecure-bits = noroot\n", err, sizeof err);
    OK(r == 0);
    if (r == 0) { OK(cfg.svcs[0].secbits.set == 1); OK(cfg.svcs[0].secbits.bits != 0); }
    else printf("      err=%s\n", err);

    /* rlimit-nofile 和 rlimit-core 现在共用一份解析：'100:' 两个键都要报错 */
    err[0] = '\0';
    OK(cfg_parse(&cfg, 0, "o6",
        "type = process\ncommand = /bin/true\nrlimit-nofile = 100:\n", err, sizeof err) < 0);
    err[0] = '\0';
    OK(cfg_parse(&cfg, 0, "o7",
        "type = process\ncommand = /bin/true\nrlimit-core = 100:\n", err, sizeof err) < 0);
    err[0] = '\0';
    OK(cfg_parse(&cfg, 0, "o8",
        "type = process\ncommand = /bin/true\nrlimit-nofile = unlimited:1024\n",
        err, sizeof err) == 0);
}


int main(void)
{
    t_options();
    printf("options: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
