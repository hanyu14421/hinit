/* 服务配置的词法边界：注释、引号、env 值。
 *
 * 和 test_config.c 分开是因为关注点不同：
 * 那边验"解析出来的结构体对不对"，这里验"哪些写法被接受、哪些必须报错"。
 * 词法是最容易静默出错的一层 —— "command = /bin/true # x" 曾经被
 * 当成三个参数，不报错也不生效，日志里什么都看不出来。 */
#include <signal.h>
#include "svc/svcdef.h"
#include "core/prim.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

static int fails = 0, checks = 0;

#define OK(c) do {                                                          \
    checks++;                                                               \
    if (!(c)) { printf("FAIL  %s:%d  %s\n", __FILE__, __LINE__, #c); fails++; } \
} while (0)

static int has_env(char *const *envp, const char *kv)
{
    for (int i = 0; envp && envp[i]; i++)
        if (!strcmp(envp[i], kv)) return 1;
    return 0;
}

/* 行尾注释：以前会被静默当成参数（"true # x" 是三个参数），是最难查的一类错。 */
static void t_comment(void)
{
    static config_t cfg;
    char err[256] = "";

    OK(cfg_parse(&cfg, 0, "a", "type = process\ncommand = /bin/true # 别删\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].argv[1] == NULL);            /* '#' 没有变成参数 */

    /* 引号内的 '#' 不是注释 */
    OK(cfg_parse(&cfg, 0, "b", "type = process\ncommand = /bin/sh -c \"echo a#b\"\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].argv[2] != NULL && !strcmp(cfg.svcs[0].argv[2], "echo a#b"));

    /* 没有前置空白的 '#' 属于名字本身 */
    OK(cfg_parse(&cfg, 0, "c", "type = process\ncommand = /usr/bin/foo#bar\n",
                 err, sizeof err) == 0);
    OK(!strcmp(cfg.svcs[0].argv[0], "/usr/bin/foo#bar"));

    /* 只有注释的行 = 空行 */
    OK(cfg_parse(&cfg, 0, "d", "type = process\ncommand = /bin/true\n# 整行\n",
                 err, sizeof err) == 0);
}

/* 引号可以出现在 token 中间：shell 语义，a"b c"d == "ab cd" */
static void t_inline_quote(void)
{
    static config_t cfg;
    char err[256] = "";

    OK(cfg_parse(&cfg, 0, "a", "type = process\ncommand = --flag=\"a b\" /bin/x\n",
                 err, sizeof err) == 0);
    OK(!strcmp(cfg.svcs[0].argv[0], "--flag=a b"));
    OK(!strcmp(cfg.svcs[0].argv[1], "/bin/x"));

    OK(cfg_parse(&cfg, 0, "b", "type = process\ncommand = a\"b c\"d\n",
                 err, sizeof err) == 0);
    OK(!strcmp(cfg.svcs[0].argv[0], "ab cd"));

    /* 未闭合仍然报错，行号要有 */
    OK(cfg_parse(&cfg, 0, "c", "type = process\ncommand = /bin/x \"oops\n",
                 err, sizeof err) == -EINVAL);
    OK(strstr(err, "引号未闭合") != NULL && strstr(err, "line 2") != NULL);
}

/* env 的值可以带空格：JAVA_OPTS="-Xmx1g -Xms1g" */
static void t_env_quoted(void)
{
    static config_t cfg;
    char err[256] = "";

    OK(cfg_parse(&cfg, 0, "a",
                 "type = process\ncommand = /bin/true\nenv = JO=\"-Xmx1g -Xms1g\" LANG=C\n",
                 err, sizeof err) == 0);
    OK(has_env(cfg.svcs[0].envp, "JO=-Xmx1g -Xms1g"));
    OK(has_env(cfg.svcs[0].envp, "LANG=C"));

    /* 名字校验照旧 */
    OK(cfg_parse(&cfg, 0, "b", "type = process\ncommand = /bin/true\nenv = 1A=1\n",
                 err, sizeof err) == -EINVAL);
    OK(strstr(err, "不能以 '1' 开头") != NULL);
}



/* 时间长度：裸数字是毫秒，认 ms / s / m 后缀。
 *
 * 这条存在的理由不是"支持后缀"本身，而是 dinit 的 stop-timeout 是秒、
 * restart-delay 是毫秒 —— 同一个项目的两个时间键单位不同。照 dinit 写
 * `stop-timeout = 10` 迁过来得到 10 毫秒，服务还没来得及优雅退出就被
 * SIGKILL。裸数字保持毫秒（hinit 内部唯一单位），歧义靠"必须写单位"消。 */
/* 迁 dinit 配置最常撞的几处取值差异。每一条都是"照 dinit 文档写"必须能过。 */
static void t_dinit_values(void)
{
    static config_t cfg;
    char err[256] = "";
    const char *pre = "type = process\ncommand = /bin/true\n";

    struct { const char *v; restart_t want; } rs[] = {
        { "yes", RS_ALWAYS }, { "true", RS_ALWAYS }, { "always", RS_ALWAYS },
        { "on-failure", RS_ON_FAIL }, { "on-fail", RS_ON_FAIL },
        { "no", RS_NEVER }, { "false", RS_NEVER }, { "never", RS_NEVER },
    };
    for (size_t i = 0; i < sizeof rs / sizeof rs[0]; i++) {
        char b[256];
        snprintf(b, sizeof b, "%srestart = %s\n", pre, rs[i].v);
        OK(cfg_parse(&cfg, 0, "r", b, err, sizeof err) == 0);
        OK(cfg.svcs[0].restart == rs[i].want);
    }

    /* term-signal：带不带 SIG 前缀都认，none 表示不发信号 */
    OK(cfg_parse(&cfg, 0, "t", "type = process\ncommand = /bin/t\nterm-signal = HUP\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].term_sig == SIGHUP);
    OK(cfg_parse(&cfg, 0, "t", "type = process\ncommand = /bin/t\nterm-signal = SIGTERM\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].term_sig == SIGTERM);
    OK(cfg_parse(&cfg, 0, "t", "type = process\ncommand = /bin/t\nterm-signal = none\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].term_sig == -1);
    OK(cfg_parse(&cfg, 0, "t", "type = process\ncommand = /bin/t\nterm-signal = BOGUS\n",
                 err, sizeof err) == -EINVAL);

    /* 键名别名 */
    OK(cfg_parse(&cfg, 0, "a", "type = process\ncommand = /bin/t\noom-score-adj = -100\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].oom_adj == -100);
    OK(cfg_parse(&cfg, 0, "a", "type = process\ncommand = /bin/t\nrestart-limit-count = 7\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].restart_max == 7);

    /* restart-limit-interval：窗口长度按秒 */
    OK(cfg_parse(&cfg, 0, "w", "type = process\ncommand = /bin/t\nrestart-limit-interval = 30\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].restart_window_ms == 30000);
    OK(cfg_parse(&cfg, 0, "w", "type = process\ncommand = /bin/t\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].restart_window_ms == 10000);       /* dinit 默认 */
    OK(cfg_parse(&cfg, 0, "w", "type = process\ncommand = /bin/t\nrestart-limit-interval = 7200\n",
                 err, sizeof err) == -EINVAL);        /* 超 1 小时 */

    /* run-as 写名字要留名字（initgroups 靠它），写数字不留 */
    OK(cfg_parse(&cfg, 0, "u", "type = process\ncommand = /bin/t\nrun-as = root\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].run_uid == 0);
    OK(!strcmp(cfg.svcs[0].run_user, "root"));
    OK(cfg_parse(&cfg, 0, "u", "type = process\ncommand = /bin/t\nrun-as = 0\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].run_uid == 0);
    OK(cfg.svcs[0].run_user[0] == '\0');
}

/* 新补的六组键。重点不是"能解析"，是三个容易静默出错的点：
 *   1. rlimit-core = 0 是"禁 core dump"，不能被当成"没配"；
 *   2. unlimited 编码成 -2，和 -1（没配）必须分开；
 *   3. no-new-privs 是裸键，写错值必须报错而不是当 no ——
 *      一条安全配置看起来生效了而没生效，是最坏的失败形态。 */
static void t_limits_keys(void)
{
    static config_t cfg;
    char err[256] = "";
    const char *pre = "type = process\ncommand = /bin/true\n";

    /* core = 0：0 是合法配置，哨兵只能是 -1 */
    OK(cfg_parse(&cfg, 0, "r", "type = process\ncommand = /bin/t\nrlimit-core = 0\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].rl_core[0] == 0 && cfg.svcs[0].rl_core[1] == 0);

    /* 没配就是 -1，不能是 0 */
    OK(cfg_parse(&cfg, 0, "r", pre, err, sizeof err) == 0);
    OK(cfg.svcs[0].rl_core[0] == -1 && cfg.svcs[0].rl_data[0] == -1 &&
       cfg.svcs[0].rl_addr[0] == -1);
    OK(cfg.svcs[0].ioprio == -1);

    /* soft:hard */
    OK(cfg_parse(&cfg, 0, "r", "type = process\ncommand = /bin/t\nrlimit-data = 100:200\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].rl_data[0] == 100 && cfg.svcs[0].rl_data[1] == 200);

    /* unlimited 是 -2，不是 -1 */
    OK(cfg_parse(&cfg, 0, "r", "type = process\ncommand = /bin/t\nrlimit-addrspace = unlimited\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].rl_addr[0] == -2 && cfg.svcs[0].rl_addr[1] == -2);

    /* hard < soft 拒 */
    OK(cfg_parse(&cfg, 0, "r", "type = process\ncommand = /bin/t\nrlimit-data = 200:100\n",
                 err, sizeof err) < 0);

    /* no-new-privs：裸键 = 开 */
    OK(cfg_parse(&cfg, 0, "n", "type = process\ncommand = /bin/t\nno-new-privs\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].no_new_privs == 1);
    OK(cfg_parse(&cfg, 0, "n", "type = process\ncommand = /bin/t\nno-new-privs = no\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].no_new_privs == 0);
    /* 写错值必须报错，不能静默当 no */
    OK(cfg_parse(&cfg, 0, "n", "type = process\ncommand = /bin/t\nno-new-privs = maybe\n",
                 err, sizeof err) < 0);

    /* ioprio */
    OK(cfg_parse(&cfg, 0, "i", "type = process\ncommand = /bin/t\nioprio = idle\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].ioprio == HINIT_IOPRIO_PRIO_VALUE(3, 0));
    OK(cfg_parse(&cfg, 0, "i", "type = process\ncommand = /bin/t\nioprio = best-effort:4\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].ioprio == HINIT_IOPRIO_PRIO_VALUE(2, 4));
    OK(cfg_parse(&cfg, 0, "i", "type = process\ncommand = /bin/t\nioprio = best-effort:8\n",
                 err, sizeof err) < 0);
    OK(cfg_parse(&cfg, 0, "i", "type = process\ncommand = /bin/t\nioprio = rt:1\n",
                 err, sizeof err) < 0);

    /* 溢出：strtol 返回 LONG_MAX（是正数），只看符号会把它当有效上限收下 */
    OK(cfg_parse(&cfg, 0, "i", "type = process\ncommand = /bin/t\n"
                 "rlimit-data = 99999999999999999999999999999999\n", err, sizeof err) < 0);
    /* 尾巴是空的 ":"：不拒就会把漏写的 hard 悄悄补成 soft */
    OK(cfg_parse(&cfg, 0, "i", "type = process\ncommand = /bin/t\n"
                 "rlimit-data = 100:\n", err, sizeof err) < 0);
    OK(cfg_parse(&cfg, 0, "i", "type = process\ncommand = /bin/t\n"
                 "rlimit-data = :100\n", err, sizeof err) < 0);
    /* 上限附近仍要能过：LONG_MAX 本身是合法值（内核会当 RLIM_INFINITY 之外的最大） */
    OK(cfg_parse(&cfg, 0, "i", "type = process\ncommand = /bin/t\n"
                 "rlimit-data = 9223372036854775807\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].rl_data[0] == LONG_MAX);

    /* log-type / logfile */
    OK(cfg_parse(&cfg, 0, "l", "type = process\ncommand = /bin/t\n"
                 "log-type = file\nlogfile = /var/log/x.log\nlogfile-permissions = 0600\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].out_mode == OUT_FILE);
    OK(cfg.svcs[0].log_file && !strcmp(cfg.svcs[0].log_file, "/var/log/x.log"));
    OK(cfg.svcs[0].log_mode == 0600);

    /* 默认 0644，路径为空 */
    OK(cfg_parse(&cfg, 0, "l", pre, err, sizeof err) == 0);
    OK(cfg.svcs[0].log_file == NULL && cfg.svcs[0].log_mode == 0644);

    OK(cfg_parse(&cfg, 0, "l", "type = process\ncommand = /bin/t\nlog-type = none\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].out_mode == OUT_DISCARD);
    /* pipe：输出进一条由别的服务消费的管道（consumer-of） */
    OK(cfg_parse(&cfg, 0, "l", "type = process\ncommand = /bin/t\nlog-type = pipe\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].out_mode == OUT_PIPE);
    OK(cfg.svcs[0].log_r == -1 && cfg.svcs[0].log_w == -1);

    /* 不认识的值必须报错，不能悄悄当 journal */
    OK(cfg_parse(&cfg, 0, "l", "type = process\ncommand = /bin/t\nlog-type = socket\n",
                 err, sizeof err) < 0);

    /* ready-notification：pipefd:N | pipevar:NAME */
    OK(cfg_parse(&cfg, 0, "r", pre, err, sizeof err) == 0);
    OK(cfg.svcs[0].ready_kind == READY_NONE);

    OK(cfg_parse(&cfg, 0, "r", "type = process\ncommand = /bin/t\n"
                 "ready-notification = pipefd:5\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].ready_kind == READY_FD);
    OK(cfg.svcs[0].ready_fd == 5);

    /* 0/1/2 是标准流：服务的就绪字节会变成它的 stdout，或者反过来 */
    OK(cfg_parse(&cfg, 0, "r", "type = process\ncommand = /bin/t\n"
                 "ready-notification = pipefd:1\n", err, sizeof err) < 0);
    OK(cfg_parse(&cfg, 0, "r", "type = process\ncommand = /bin/t\n"
                 "ready-notification = pipefd:abc\n", err, sizeof err) < 0);

    OK(cfg_parse(&cfg, 0, "r", "type = process\ncommand = /bin/t\n"
                 "ready-notification = pipevar:READY_FD\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].ready_kind == READY_ENV);
    OK(!strcmp(cfg.svcs[0].ready_env, "READY_FD"));

    /* 空名 / 带等号的名字都没法 setenv，必须当场拒 */
    OK(cfg_parse(&cfg, 0, "r", "type = process\ncommand = /bin/t\n"
                 "ready-notification = pipevar:\n", err, sizeof err) < 0);
    OK(cfg_parse(&cfg, 0, "r", "type = process\ncommand = /bin/t\n"
                 "ready-notification = pipevar:A=B\n", err, sizeof err) < 0);
    OK(cfg_parse(&cfg, 0, "r", "type = process\ncommand = /bin/t\n"
                 "ready-notification = notify\n", err, sizeof err) < 0);

    /* run-in-cgroup：名字，不是路径 */
    OK(cfg_parse(&cfg, 0, "g", pre, err, sizeof err) == 0);
    OK(cfg.svcs[0].cg_name[0] == '\0' && cfg.svcs[0].cg_shared == 0);

    OK(cfg_parse(&cfg, 0, "g", "type = process\ncommand = /bin/t\n"
                 "run-in-cgroup = web.slice\n", err, sizeof err) == 0);
    OK(!strcmp(cfg.svcs[0].cg_name, "web.slice"));

    /* 带斜杠就是路径了：笼子写在哪一层不该由服务配置决定 */
    OK(cfg_parse(&cfg, 0, "g", "type = process\ncommand = /bin/t\n"
                 "run-in-cgroup = a/b\n", err, sizeof err) < 0);
    OK(cfg_parse(&cfg, 0, "g", "type = process\ncommand = /bin/t\n"
                 "run-in-cgroup = ..\n", err, sizeof err) < 0);
    OK(cfg_parse(&cfg, 0, "g", "type = process\ncommand = /bin/t\n"
                 "run-in-cgroup =\n", err, sizeof err) < 0);
}

static void t_duration(void)
{
    static config_t cfg;
    char err[256] = "";
    const char *body =
        "type = process\n"
        "command = /bin/true\n"
        "restart-delay = 2s\n"
        "stop-timeout = 1500ms\n"
        "start-timeout = 1m\n";
    OK(cfg_parse(&cfg, 0, "dur", body, err, sizeof err) == 0);
    if (err[0]) printf("      err=%s\n", err);
    OK(cfg.svcs[0].restart_delay_ms == 2000);
    OK(cfg.svcs[0].stop_timeout_ms == 1500);
    OK(cfg.svcs[0].start_timeout_ms == 60000);

    /* 裸数字是秒 —— dinit 的口径，也是这次改判据的核心。
     * 照 dinit 文档写 `stop-timeout = 10` 必须是 10 秒，不能是 10 毫秒。 */
    OK(cfg_parse(&cfg, 0, "d4", "type = process\ncommand = /bin/t\nstop-timeout = 10\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].stop_timeout_ms == 10000);
    OK(cfg_parse(&cfg, 0, "d5", "type = process\ncommand = /bin/t\nrestart-delay = 0.2\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].restart_delay_ms == 200);          /* 小数秒 */
    /* 0.0005s 不能变成 0（那是"不限"），向上取整到 1ms */
    OK(cfg_parse(&cfg, 0, "d6", "type = process\ncommand = /bin/t\nrestart-delay = 0.0005s\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].restart_delay_ms == 1);

    /* 未知单位必须报错，不能猜成毫秒 */
    OK(cfg_parse(&cfg, 0, "d2", "type = process\ncommand = /bin/t\nrestart-delay = 5h\n",
                 err, sizeof err) == -EINVAL);
    OK(cfg_parse(&cfg, 0, "d3", "type = process\ncommand = /bin/t\nrestart-delay = 5x\n",
                 err, sizeof err) == -EINVAL);
}

/* 依赖名带不带 .conf 都指同一个服务。
 *
 * 文件叫 db.conf、单位名是 db，而 dinit 的单位名就是文件名 ——
 * 两种写法都该解析到。不这样做的后果是静默的：after = db.conf 匹配不上
 * db，那条依赖就这么没了，服务照常起来，只是起在了它依赖的东西之前。 */
static void t_name_suffix(void)
{
    static config_t cfg;
    char err[256] = "";
    memset(&cfg, 0, sizeof cfg);

    OK(cfg_parse(&cfg, 0, "web",
                 "type = process\ncommand = /bin/web\nafter = db.conf\n",
                 err, sizeof err) == 0);
    OK(cfg_parse(&cfg, 1, "db",
                 "type = process\ncommand = /bin/db\n", err, sizeof err) == 0);
    cfg.n = 2;

    OK(cfg_resolve(&cfg, err, sizeof err) == 0);
    if (err[0]) printf("      err=%s\n", err);
    OK(strcmp(cfg.svcs[0].name, "db") == 0);   /* 拓扑序：db 在 web 前 */
    OK(strcmp(cfg.svcs[1].name, "web") == 0);
    OK(cfg.svcs[1].dep_idx[0] == 0);

    /* before 的反向边遵守同一条规则 */
    static config_t c2;
    memset(&c2, 0, sizeof c2);
    OK(cfg_parse(&c2, 0, "a", "type = process\ncommand = /bin/a\nbefore = b.conf\n",
                 err, sizeof err) == 0);
    OK(cfg_parse(&c2, 1, "b", "type = process\ncommand = /bin/b\n", err, sizeof err) == 0);
    c2.n = 2;
    OK(cfg_resolve(&c2, err, sizeof err) == 0);
    OK(strcmp(c2.svcs[0].name, "a") == 0);
    OK(c2.svcs[1].dep_idx[0] == 0);
}

int main(void)
{
    t_comment();
    t_inline_quote();
    t_env_quoted();
    t_duration();
    t_dinit_values();
    t_limits_keys();
    t_name_suffix();

    printf("syntax: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
