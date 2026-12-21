/* command / stop-command 的变量替换接线。判据是"跑起来以后 argv 长什么样"，
 * 不是"替换函数返回什么" —— subst 本身在 test_subst.c 里钉过了，这里钉的是
 * 它被调在分词之后（dinit 的顺序），以及服务参数确实从名字里取。 */
#include "svc/svcdef.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int checks, fails;
#define OK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static config_t cfg;
static char err[256];

/* 解析一份配置，成功返回 0。 */
static int P(const char *name, const char *body)
{
    return cfg_parse(&cfg, 0, name, body, err, sizeof err);
}

int main(void)
{
    setenv("HINIT_CS_SP", "a b", 1);
    setenv("HINIT_CS_ONE", "one", 1);

    /* ① 先分词、后替换：变量值里的空格不许把参数撑成两个。 */
    OK(P("a", "type = process\ncommand = /bin/echo $HINIT_CS_SP\n") == 0);
    OK(cfg.svcs[0].argv != NULL);
    OK(cfg.svcs[0].argv[1] != NULL && !strcmp(cfg.svcs[0].argv[1], "a b"));
    OK(cfg.svcs[0].argv[2] == NULL);          /* 有三个参数就是分裂了 */

    /* ② 单值键也替换（logfile 走的是入口那次替换）。 */
    OK(P("a", "type = process\ncommand = /bin/true\nlogfile = /tmp/$HINIT_CS_ONE.log\n") == 0);
    OK(cfg.svcs[0].log_file && !strcmp(cfg.svcs[0].log_file, "/tmp/one.log"));

    /* ③ 服务参数：base@arg 的 arg 进 $1。 */
    OK(P("ip@eth0", "type = process\ncommand = /bin/ip link set $1 up\n") == 0);
    OK(cfg.svcs[0].argv != NULL && cfg.svcs[0].argv[3] != NULL &&
       !strcmp(cfg.svcs[0].argv[3], "eth0"));

    /* ④ stop-command 是另一条分支，容易漏。 */
    OK(P("a", "type = process\ncommand = /bin/true\n"
              "stop-command = /bin/echo $HINIT_CS_SP\n") == 0);
    OK(cfg.svcs[0].stop_argv != NULL);
    OK(cfg.svcs[0].stop_argv[1] != NULL && !strcmp(cfg.svcs[0].stop_argv[1], "a b"));
    OK(cfg.svcs[0].stop_argv[2] == NULL);

    /* ⑤ 未定义的变量变成一个空参数，不是"整条命令消失"。 */
    OK(P("a", "type = process\ncommand = /bin/echo [$HINIT_CS_NOPE]\n") == 0);
    OK(cfg.svcs[0].argv != NULL && cfg.svcs[0].argv[1] != NULL &&
       !strcmp(cfg.svcs[0].argv[1], "[]"));

    /* ⑥ $/NAME 在命令行里真的会撑成多个参数 */
    setenv("HINIT_CS_ARGS", "-l -a /tmp", 1);
    OK(P("a", "type = process\ncommand = /bin/ls $/HINIT_CS_ARGS\n") == 0);
    OK(cfg.svcs[0].argv != NULL);
    OK(cfg.svcs[0].argv[1] && !strcmp(cfg.svcs[0].argv[1], "-l"));
    OK(cfg.svcs[0].argv[2] && !strcmp(cfg.svcs[0].argv[2], "-a"));
    OK(cfg.svcs[0].argv[3] && !strcmp(cfg.svcs[0].argv[3], "/tmp"));
    OK(cfg.svcs[0].argv[4] == NULL);

    /* 同样的值走 $NAME 就是一个参数（含空格） */
    OK(P("a", "type = process\ncommand = /bin/ls $HINIT_CS_ARGS\n") == 0);
    OK(cfg.svcs[0].argv[1] && !strcmp(cfg.svcs[0].argv[1], "-l -a /tmp"));
    OK(cfg.svcs[0].argv[2] == NULL);

    /* ⑦ 单值键里出现 $/ 要明确报错，不静默当 $NAME（单值键没有"多个"） */
    OK(P("a", "type = process\ncommand = /bin/true\nlogfile = $/HINIT_CS_ARGS\n") < 0);

    /* ⑧ 超长值：报错而不是截断 —— 截断的命令会跑起来但参数是错的。 */
    {
        char big[1300];
        memset(big, 'x', sizeof big - 1);
        big[sizeof big - 1] = '\0';
        char body[1400];
        snprintf(body, sizeof body, "type = process\ncommand = /bin/echo %s\n", big);
        OK(P("a", body) < 0);
    }

    printf("cmdsubst: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
