/* config.c 的独立 oracle：纯字符串进，结构体出。
 * 完全不碰文件系统（除了最后一个 t_dir 用 mkdtemp 验整条路径）。 */
#include "svc/svcdef.h"
#include "svc/reload.h"
#include <signal.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>

static int has_env(char *const *envp, const char *kv);

static int fails = 0, checks = 0;

#define OK(c) do {                                                          \
    checks++;                                                               \
    if (!(c)) { printf("FAIL  %s:%d  %s\n", __FILE__, __LINE__, #c); fails++; } \
} while (0)

static void t_min(void)
{
    static config_t cfg;
    char err[256] = "";
    int r = cfg_parse(&cfg, 0, "true", "type = process\ncommand = /bin/true\n", err, sizeof err);
    OK(r == 0);
    if (r < 0) { printf("      err=%s\n", err); return; }

    OK(!strcmp(cfg.svcs[0].name, "true"));
    OK(cfg.svcs[0].type == ST_PROCESS);
    OK(cfg.svcs[0].restart == RS_NEVER);        /* 默认 */
    OK(cfg.svcs[0].restart_delay_ms == 200);      /* dinit 默认 0.2s */
    OK(cfg.svcs[0].restart_max == 0);
    OK(cfg.svcs[0].argv != NULL);
    OK(!strcmp(cfg.svcs[0].argv[0], "/bin/true"));
    OK(cfg.svcs[0].argv[1] == NULL);
}

static void t_full(void)
{
    static config_t cfg;
    char err[256] = "";
    const char *body =
        "# 注释行\n"
        "\n"
        "type = process\n"
        "command = /bin/sh -c \"echo tick; sleep 1; exit 0\"\n"
        "restart = always\n"
        "restart-delay = 500ms\n"
        "restart-max = 3\n"
        "stop-timeout = 500ms\n";
    int r = cfg_parse(&cfg, 0, "tick", body, err, sizeof err);
    OK(r == 0);
    if (r < 0) { printf("      err=%s\n", err); return; }

    OK(cfg.svcs[0].type == ST_PROCESS);
    OK(cfg.svcs[0].restart == RS_ALWAYS);
    OK(cfg.svcs[0].restart_delay_ms == 500);
    OK(cfg.svcs[0].restart_max == 3);
    OK(cfg.svcs[0].stop_timeout_ms == 500);
    OK(cfg.svcs[0].argv[0] && !strcmp(cfg.svcs[0].argv[0], "/bin/sh"));
    OK(cfg.svcs[0].argv[1] && !strcmp(cfg.svcs[0].argv[1], "-c"));
    /* 引号内空格必须完整保留 */
    OK(cfg.svcs[0].argv[2] && !strcmp(cfg.svcs[0].argv[2], "echo tick; sleep 1; exit 0"));
    OK(cfg.svcs[0].argv[3] == NULL);
}

/* 多个槽位互不干扰：填 idx 0 和 idx 1，检查存储没串 */
static void t_two_slots(void)
{
    static config_t cfg;
    char err[256] = "";
    OK(cfg_parse(&cfg, 0, "a", "type = process\ncommand = /bin/a\n", err, sizeof err) == 0);
    OK(cfg_parse(&cfg, 1, "b", "type = oneshot\ncommand = /bin/b x\n", err, sizeof err) == 0);
    OK(!strcmp(cfg.svcs[0].name, "a"));
    OK(!strcmp(cfg.svcs[1].name, "b"));
    OK(!strcmp(cfg.svcs[0].argv[0], "/bin/a"));
    OK(!strcmp(cfg.svcs[1].argv[0], "/bin/b"));
    OK(cfg.svcs[1].argv[1] && !strcmp(cfg.svcs[1].argv[1], "x"));
    OK(cfg.svcs[1].type == ST_ONESHOT);
}

static void t_crlf(void)
{
    static config_t cfg;
    char err[256] = "";
    int r = cfg_parse(&cfg, 0, "w", "type = process\r\ncommand = /bin/true\r\n", err, sizeof err);
    OK(r == 0);
    if (r < 0) printf("      err=%s\n", err);
    else OK(!strcmp(cfg.svcs[0].argv[0], "/bin/true"));   /* 不能带 \r */
}

static void t_no_trailing_newline(void)
{
    static config_t cfg;
    char err[256] = "";
    OK(cfg_parse(&cfg, 0, "n", "type = process\ncommand = /bin/true", err, sizeof err) == 0);
    OK(!strcmp(cfg.svcs[0].argv[0], "/bin/true"));
}

static void expect_err(const char *what, const char *body, const char *substr)
{
    static config_t cfg;
    char err[256] = "";
    int r = cfg_parse(&cfg, 0, "x", body, err, sizeof err);
    checks++;
    if (r != -EINVAL) {
        printf("FAIL  %s : 期望 -EINVAL，得到 %d\n", what, r);
        fails++;
        return;
    }
    if (!strstr(err, substr)) {
        printf("FAIL  %s : err '%s' 不含 '%s'\n", what, err, substr);
        fails++;
    }
}

static void t_errors(void)
{
    expect_err("缺 type",    "command = /bin/true\n",                     "缺 type");
    expect_err("缺 command", "type = process\n",                          "缺 command");
    expect_err("未知键",     "type = process\ncommand = /bin/t\nnope = 1\n", "未知键 'nope'");
    expect_err("type 非法",  "type = daemon\ncommand = /bin/t\n",         "只接受 process|oneshot");
    expect_err("restart 非法", "type = process\ncommand = /bin/t\nrestart = maybe\n", "只接受 never");
    expect_err("引号未闭合", "type = process\ncommand = /bin/sh -c \"oops\n", "引号未闭合");
    expect_err("缺等号",     "type process\n",                            "缺 '='");
    expect_err("负数",       "type = process\ncommand = /bin/t\nrestart-max = -1\n", "超范围");
    expect_err("非数字",     "type = process\ncommand = /bin/t\nrestart-delay = 5x\n", "不是时长");
    expect_err("空 command", "type = process\ncommand =   \n",            "command 为空");
}

static void t_lineno(void)
{
    static config_t cfg;
    char err[256] = "";
    const char *body = "type = process\ncommand = /bin/true\nbad_key = 1\n";
    OK(cfg_parse(&cfg, 0, "x", body, err, sizeof err) == -EINVAL);
    OK(strstr(err, "line 3") != NULL);
}

static void t_too_many_args(void)
{
    static config_t cfg;
    char err[256] = "";
    const char *body = "type = process\ncommand = a b c d e f g h i\n";   /* 9 个 */
    OK(cfg_parse(&cfg, 0, "x", body, err, sizeof err) == -EINVAL);
    OK(strstr(err, "超过 8 个") != NULL);
}

static void t_truncated_slot_id(void)
{
    static config_t cfg;
    char err[256] = "";
    OK(cfg_parse(&cfg, CFG_MAX_SERVICES, "x", "type = process\n", err, sizeof err) == -EINVAL);
    OK(cfg_parse(&cfg, -1, "x", "type = process\n", err, sizeof err) == -EINVAL);
}



/* 整条路径：目录扫描 + 只认 .conf + 坏文件整体失败 */
static int has_env(char *const *envp, const char *kv)
{
    if (!envp) return 0;
    for (int i = 0; envp[i]; i++)
        if (strcmp(envp[i], kv) == 0) return 1;
    return 0;
}

static int find_svc(const config_t *c, const char *n)
{
    for (int i = 0; i < c->n; i++)
        if (c->svcs[i].name && strcmp(c->svcs[i].name, n) == 0) return i;
    return -1;
}

static void wconf(const char *dir, const char *name, const char *body)
{
    char p[512];
    /* 带点的不再加 .conf：片段文件故意不用 .conf 后缀，
     * 否则它会被 cfg_load_dir 当成服务文件，然后因缺 type 而失败。 */
    snprintf(p, sizeof p, "%s/%s%s", dir, name, strchr(name, '.') ? "" : ".conf");
    FILE *f = fopen(p, "w");
    if (!f) { printf("SKIP  写 %s 失败\n", p); return; }
    fputs(body, f);
    fclose(f);
}

static void rm_conf(const char *dir, const char *name)
{
    char p[512];
    snprintf(p, sizeof p, "%s/%s.conf", dir, name);
    if (remove(p) != 0) printf("SKIP  删 %s 失败\n", p);
}

static void t_env(void)
{
    char dir[] = "/tmp/hinit-env-XXXXXX";
    if (mkdtemp(dir) == NULL) { printf("SKIP  mkdtemp 失败\n"); return; }

    static config_t cfg;
    char err[256] = "";

    /* 不写 env：默认三项都在 */
    wconf(dir, "a", "type = process\ncommand = /bin/true\n");
    OK(cfg_load_dir(&cfg, dir, err, sizeof err) == 0);
    OK(has_env(cfg.svcs[0].envp, "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"));
    OK(has_env(cfg.svcs[0].envp, "HOME=/"));
    OK(has_env(cfg.svcs[0].envp, "TERM=linux"));

    /* 覆盖：写了 PATH 就没默认 PATH，其余默认填缝 */
    wconf(dir, "a", "type = process\ncommand = /bin/true\nenv = PATH=/custom\n");
    OK(cfg_load_dir(&cfg, dir, err, sizeof err) == 0);
    OK(has_env(cfg.svcs[0].envp, "PATH=/custom"));
    OK(!has_env(cfg.svcs[0].envp, "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"));
    OK(has_env(cfg.svcs[0].envp, "HOME=/"));

    /* 多项，值本身带 = */
    wconf(dir, "a", "type = process\ncommand = /bin/true\nenv = FOO=bar BAZ=a=b\n");
    OK(cfg_load_dir(&cfg, dir, err, sizeof err) == 0);
    OK(has_env(cfg.svcs[0].envp, "FOO=bar"));
    OK(has_env(cfg.svcs[0].envp, "BAZ=a=b"));

    /* 缺 = */
    wconf(dir, "a", "type = process\ncommand = /bin/true\nenv = NOEQ\n");
    err[0] = '\0';
    OK(cfg_load_dir(&cfg, dir, err, sizeof err) == -EINVAL);
    OK(strstr(err, "env") != NULL);

    /* 非法 key（数字开头） */
    wconf(dir, "a", "type = process\ncommand = /bin/true\nenv = 1BAD=x\n");
    err[0] = '\0';
    OK(cfg_load_dir(&cfg, dir, err, sizeof err) == -EINVAL);

    /* 两个服务的 env 不串 */
    wconf(dir, "a", "type = process\ncommand = /bin/true\nenv = WHICH=a\n");
    wconf(dir, "b", "type = process\ncommand = /bin/true\nenv = WHICH=b\n");
    OK(cfg_load_dir(&cfg, dir, err, sizeof err) == 0);
    int ia = find_svc(&cfg, "a"), ib = find_svc(&cfg, "b");
    OK(ia >= 0 && ib >= 0);
    OK(has_env(cfg.svcs[ia].envp, "WHICH=a"));
    OK(!has_env(cfg.svcs[ia].envp, "WHICH=b"));
    OK(has_env(cfg.svcs[ib].envp, "WHICH=b"));
    OK(!has_env(cfg.svcs[ib].envp, "WHICH=a"));

    snprintf(err, sizeof err, "rm -rf %s", dir);
    if (system(err) != 0) printf("SKIP  清理失败\n");
}

static void t_reload(void)
{
    char dir[] = "/tmp/hinit-reload-XXXXXX";
    if (mkdtemp(dir) == NULL) { printf("SKIP  mkdtemp 失败\n"); return; }

    static config_t cfg;
    char err[300] = "";

    wconf(dir, "a", "type = process\ncommand = /bin/true\nrestart = never\n");
    OK(cfg_load_dir(&cfg, dir, err, sizeof err) == 0);
    int ia = find_svc(&cfg, "a");
    OK(ia >= 0);

    /* 造一个"正在跑"的运行时，reload 之后它必须原样还在 */
    cfg.svcs[ia].pid      = 4242;
    cfg.svcs[ia].cur      = S_UP;
    cfg.svcs[ia].restarts = 3;
    cfg.svcs[ia].desired  = D_UP;

    /* 1. 同名：配置换掉，运行时留下 */
    wconf(dir, "a", "type = process\ncommand = /bin/true\nrestart = always\n");
    reload_report_t rp = { -1, -1, -1, -1, -1 };
    OK(svc_reload(&cfg, dir, &rp, err, sizeof err) == 0);
    OK(rp.changed == 1 && rp.added == 0 && rp.removed == 0);
    ia = find_svc(&cfg, "a");
    OK(ia >= 0);
    OK(cfg.svcs[ia].restart == RS_ALWAYS);
    OK(cfg.svcs[ia].pid == 4242);
    OK(cfg.svcs[ia].cur == S_UP);
    OK(cfg.svcs[ia].restarts == 3);

    /* 2. 新增：进表，desired = UP，运行时是干净的 */
    wconf(dir, "b", "type = process\ncommand = /bin/true\n");
    OK(svc_reload(&cfg, dir, &rp, err, sizeof err) == 0);
    OK(rp.changed == 1 && rp.added == 1 && rp.removed == 0);
    OK(cfg.n == 2);
    int ib = find_svc(&cfg, "b");
    OK(ib >= 0);
    OK(cfg.svcs[ib].desired == D_UP);
    OK(cfg.svcs[ib].pid == 0);
    OK(cfg.svcs[ib].cur == S_DOWN);
    OK(find_svc(&cfg, "a") >= 0);

    /* 3. 删除：desired = DOWN，条目保留（和 systemd 一样，得先停） */
    rm_conf(dir, "b");
    OK(svc_reload(&cfg, dir, &rp, err, sizeof err) == 0);
    OK(rp.changed == 1 && rp.added == 0 && rp.removed == 1);
    OK(cfg.n == 2);
    ib = find_svc(&cfg, "b");
    OK(ib >= 0);
    OK(cfg.svcs[ib].desired == D_DOWN);
    OK(rp.reclaimed == 0);      /* 刚标 DOWN 的这一轮不回收 */

    /* 3.5 下一轮才回收：它已经 DOWN 且配置里没有，槽位让出来 */
    OK(svc_reload(&cfg, dir, &rp, err, sizeof err) == 0);
    OK(cfg.n == 1);
    OK(rp.reclaimed == 1);
    OK(find_svc(&cfg, "b") < 0);
    OK(find_svc(&cfg, "a") >= 0);
    /* a 的运行时不能被回收动作打乱 */
    OK(cfg.svcs[find_svc(&cfg, "a")].pid == 4242);
    OK(cfg.svcs[find_svc(&cfg, "a")].cur == S_UP);
    OK(cfg.svcs[find_svc(&cfg, "a")].restarts == 3);

    /* 3.6 不能回收"配置里还在、只是被手动停过"的服务 */
    wconf(dir, "c", "type = process\ncommand = /bin/true\n");
    OK(svc_reload(&cfg, dir, &rp, err, sizeof err) == 0);
    int ic = find_svc(&cfg, "c");
    OK(ic >= 0);
    cfg.svcs[ic].desired = D_DOWN;      /* 手动停过，但配置里还在 */
    cfg.svcs[ic].cur     = S_DOWN;
    OK(svc_reload(&cfg, dir, &rp, err, sizeof err) == 0);
    OK(cfg.n == 2);                     /* 不能被摘掉 */
    OK(find_svc(&cfg, "c") >= 0);
    OK(cfg.svcs[find_svc(&cfg, "c")].desired == D_DOWN);   /* 运行时保留 */

    /* 4. 成环：整单拒绝，旧表一个字段都不动 */
    wconf(dir, "x", "type = process\ncommand = /bin/true\ndepends-on = y\n");
    wconf(dir, "y", "type = process\ncommand = /bin/true\ndepends-on = x\n");
    const int n_before = cfg.n;
    const int a_pid_before = cfg.svcs[find_svc(&cfg, "a")].pid;
    err[0] = '\0';
    OK(svc_reload(&cfg, dir, NULL, err, sizeof err) == -EINVAL);
    OK(cfg.n == n_before);
    OK(find_svc(&cfg, "x") < 0);
    OK(cfg.svcs[find_svc(&cfg, "a")].pid == a_pid_before);

    /* 5. 坏配置：同样整单拒绝 */
    wconf(dir, "z", "type = process\ncommand = /bin/true\nbogus = 1\n");
    err[0] = '\0';
    OK(svc_reload(&cfg, dir, NULL, err, sizeof err) == -EINVAL);

    /* 6. envp 在 reload 之后必须指向本表缓冲，不能悬空到临时表 */
    rm_conf(dir, "x"); rm_conf(dir, "y"); rm_conf(dir, "z");
    wconf(dir, "a", "type = process\ncommand = /bin/true\nenv = K=V\n");
    OK(svc_reload(&cfg, dir, NULL, err, sizeof err) == 0);
    ia = find_svc(&cfg, "a");
    OK(ia >= 0);
    OK(has_env(cfg.svcs[ia].envp, "K=V"));
    int owned = 0;
    for (int k = 0; cfg.svcs[ia].envp[k]; k++)
        for (int j = 0; j < CFG_MAX_ENV; j++)
            if (cfg.svcs[ia].envp[k] == cfg.envstr[ia][j]) owned++;
    OK(owned == 1);

    snprintf(err, sizeof err, "rm -rf %s", dir);
    if (system(err) != 0) printf("SKIP  清理失败\n");
}

static void t_dep_kind(void)
{
    char dir[] = "/tmp/hinit-dep-XXXXXX";
    if (mkdtemp(dir) == NULL) { printf("SKIP  mkdtemp 失败\n"); return; }

    static config_t cfg;
    char err[300] = "";

    wconf(dir, "base", "type = process\ncommand = /bin/true\n");
    wconf(dir, "app",  "type = process\ncommand = /bin/true\ndepends-on = base\n");
    wconf(dir, "wkr",  "type = process\ncommand = /bin/true\nwaits-for = base\n");
    wconf(dir, "srt",  "type = process\ncommand = /bin/true\nafter = base\n");
    OK(cfg_load_dir(&cfg, dir, err, sizeof err) == 0);
    OK(cfg.n == 4);

    int i_app = find_svc(&cfg, "app");
    int i_wkr = find_svc(&cfg, "wkr");
    int i_srt = find_svc(&cfg, "srt");
    OK(i_app >= 0 && i_wkr >= 0 && i_srt >= 0);

    /* 四个键落成三种类型，顺序边是 DT_AFTER */
    OK(cfg.svcs[i_app].ndeps == 1 && cfg.svcs[i_app].dep_kind[0] == DT_REQUIRES);
    OK(cfg.svcs[i_wkr].ndeps == 1 && cfg.svcs[i_wkr].dep_kind[0] == DT_WAITS);
    OK(cfg.svcs[i_srt].ndeps == 1 && cfg.svcs[i_srt].dep_kind[0] == DT_AFTER);
    OK(cfg.svcs[i_app].dep_idx[0] == find_svc(&cfg, "base"));

    /* 空值算错 */
    wconf(dir, "bad", "type = process\ncommand = /bin/true\ndepends-on =\n");
    err[0] = '\0';
    OK(cfg_load_dir(&cfg, dir, err, sizeof err) == -EINVAL);
    OK(strstr(err, "为空") != NULL);
    rm_conf(dir, "bad");

    /* before 是反向边：A before B ⇒ B 依赖 A，类型 after */
    char d2[] = "/tmp/hinit-bef-XXXXXX";
    if (mkdtemp(d2) != NULL) {
        wconf(d2, "early", "type = process\ncommand = /bin/true\nbefore = late\n");
        wconf(d2, "late",  "type = process\ncommand = /bin/true\n");
        OK(cfg_load_dir(&cfg, d2, err, sizeof err) == 0);
        int i_late = find_svc(&cfg, "late");
        int i_early = find_svc(&cfg, "early");
        OK(i_late >= 0 && i_early >= 0);
        OK(cfg.svcs[i_late].ndeps == 1);
        OK(cfg.svcs[i_late].dep_kind[0] == DT_AFTER);
        OK(cfg.svcs[i_late].dep_idx[0] == i_early);
        OK(cfg.svcs[i_early].ndeps == 0);      /* 反向边不落在自己身上 */

        /* 目标不存在 / 指自己：都报错 */
        wconf(d2, "x", "type = process\ncommand = /bin/true\nbefore = nope\n");
        err[0] = '\0';
        OK(cfg_load_dir(&cfg, d2, err, sizeof err) == -EINVAL);
        OK(strstr(err, "nope") != NULL);
        rm_conf(d2, "x");

        wconf(d2, "y", "type = process\ncommand = /bin/true\nbefore = y\n");
        err[0] = '\0';
        OK(cfg_load_dir(&cfg, d2, err, sizeof err) == -EINVAL);
        rm_conf(d2, "y");

        snprintf(err, sizeof err, "rm -rf %s", d2);
        if (system(err) != 0) printf("SKIP  清理失败\n");
    }

    snprintf(err, sizeof err, "rm -rf %s", dir);
    if (system(err) != 0) printf("SKIP  清理失败\n");
}

static void t_dir(void)
{
    char dir[] = "/tmp/hinit-cfg-XXXXXX";
    if (mkdtemp(dir) == NULL) { printf("SKIP  mkdtemp 失败\n"); return; }

    char p[512];
    FILE *f;

    snprintf(p, sizeof p, "%s/alpha.conf", dir);
    f = fopen(p, "w"); fprintf(f, "type = process\ncommand = /bin/true\n"); fclose(f);

    snprintf(p, sizeof p, "%s/beta.conf", dir);
    f = fopen(p, "w"); fprintf(f, "type = oneshot\ncommand = /bin/echo hi\n"); fclose(f);

    snprintf(p, sizeof p, "%s/ignored.txt", dir);
    f = fopen(p, "w"); fprintf(f, "这不是配置\n"); fclose(f);

    static config_t cfg;
    char err[256] = "";
    int r = cfg_load_dir(&cfg, dir, err, sizeof err);
    OK(r == 0);
    OK(cfg.n == 2);

    int seen_a = 0, seen_b = 0;
    for (int i = 0; i < cfg.n; i++) {
        if (!strcmp(cfg.svcs[i].name, "alpha")) seen_a = 1;
        if (!strcmp(cfg.svcs[i].name, "beta"))  seen_b = 1;
    }
    OK(seen_a && seen_b);

    /* 坏文件必须整体失败，不跳过 */
    snprintf(p, sizeof p, "%s/gamma.conf", dir);
    f = fopen(p, "w"); fprintf(f, "type = process\nbogus = 1\n"); fclose(f);
    err[0] = '\0';
    OK(cfg_load_dir(&cfg, dir, err, sizeof err) == -EINVAL);
    OK(strstr(err, "gamma.conf") != NULL);

    /* 目录不存在 → 0 个服务，不是错误 */
    static config_t cfg2;
    err[0] = '\0';
    OK(cfg_load_dir(&cfg2, "/tmp/hinit-no-such-dir-xyz", err, sizeof err) == 0);
    OK(cfg2.n == 0);

    snprintf(p, sizeof p, "rm -rf %s", dir);
    if (system(p) != 0) printf("SKIP  清理 %s 失败\n", dir);
}


static void t_deps(void)
{
    static config_t cfg;
    char err[256] = "";
    const char *body =
        "type = process\n"
        "command = /bin/web\n"
        "depends-on = db network\n";
    int r = cfg_parse(&cfg, 0, "web", body, err, sizeof err);
    OK(r == 0);
    if (r < 0) { printf("      err=%s\n", err); return; }
    OK(cfg.svcs[0].ndeps == 2);
    OK(!strcmp(cfg.svcs[0].dep_names[0], "db"));
    OK(!strcmp(cfg.svcs[0].dep_names[1], "network"));
    OK(cfg.svcs[0].dep_idx[0] == -1);          /* 解析前是 -1，不猜 */
}

static void t_resolve(void)
{
    static config_t cfg;
    char err[256] = "";
    memset(&cfg, 0, sizeof cfg);

    OK(cfg_parse(&cfg, 0, "web",
                 "type = process\ncommand = /bin/web\ndepends-on = db\n",
                 err, sizeof err) == 0);
    OK(cfg_parse(&cfg, 1, "db",
                 "type = oneshot\ncommand = /bin/db\n", err, sizeof err) == 0);
    cfg.n = 2;

    OK(cfg_resolve(&cfg, err, sizeof err) == 0);
    /* resolve 之后是拓扑序：db 排在 web 前面，不是文件读进来的顺序 */
    OK(strcmp(cfg.svcs[0].name, "db") == 0);
    OK(strcmp(cfg.svcs[1].name, "web") == 0);
    OK(cfg.svcs[1].ndeps == 1);
    OK(cfg.svcs[1].dep_idx[0] == 0);           /* web → 槽位 0（db） */
    OK(cfg.svcs[0].ndeps == 0);
}

static void t_resolve_missing(void)
{
    static config_t cfg;
    char err[256] = "";
    memset(&cfg, 0, sizeof cfg);
    OK(cfg_parse(&cfg, 0, "web",
                 "type = process\ncommand = /b\ndepends-on = db\n",
                 err, sizeof err) == 0);
    cfg.n = 1;
    OK(cfg_resolve(&cfg, err, sizeof err) == -EINVAL);
    OK(strstr(err, "不存在") != NULL);
    OK(strstr(err, "db") != NULL);
}

static void t_resolve_self(void)
{
    static config_t cfg;
    char err[256] = "";
    memset(&cfg, 0, sizeof cfg);
    OK(cfg_parse(&cfg, 0, "web",
                 "type = process\ncommand = /b\ndepends-on = web\n",
                 err, sizeof err) == 0);
    cfg.n = 1;
    OK(cfg_resolve(&cfg, err, sizeof err) == -EINVAL);
    OK(strstr(err, "依赖自己") != NULL);
}

static void t_resolve_cycle(void)
{
    static config_t cfg;
    char err[256] = "";
    memset(&cfg, 0, sizeof cfg);
    OK(cfg_parse(&cfg, 0, "a", "type = process\ncommand = /b\ndepends-on = b\n",
                 err, sizeof err) == 0);
    OK(cfg_parse(&cfg, 1, "b", "type = process\ncommand = /b\ndepends-on = a\n",
                 err, sizeof err) == 0);
    cfg.n = 2;
    OK(cfg_resolve(&cfg, err, sizeof err) == -EINVAL);
    OK(strstr(err, "成环") != NULL);
}

/* 默认值只有一个来源：svc_prepare。cfg_parse 必须走它，
 * 否则"默认 60s"只对内置表生效、对配置文件无效。 */
static void t_start_timeout(void)
{
    static config_t cfg;
    char err[256] = "";

    memset(&cfg, 0, sizeof cfg);
    OK(cfg_parse(&cfg, 0, "a", "type = oneshot\ncommand = /b\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].start_timeout_ms == 60000);         /* 默认 */

    OK(cfg_parse(&cfg, 1, "b", "type = oneshot\ncommand = /b\nstart-timeout = 0\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[1].start_timeout_ms == 0);             /* 显式不限 */

    /* 裸数字是秒（dinit 口径）：1234 是 1234 秒，不是 1234 毫秒 */
    OK(cfg_parse(&cfg, 2, "c", "type = oneshot\ncommand = /b\nstart-timeout = 1234\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[2].start_timeout_ms == 1234000);
    OK(cfg_parse(&cfg, 2, "c", "type = oneshot\ncommand = /b\nstart-timeout = 1.5\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[2].start_timeout_ms == 1500);          /* dinit 写小数秒 */

    OK(cfg_parse(&cfg, 3, "d", "type = oneshot\ncommand = /b\nstart-timeout = 99999999\n",
                 err, sizeof err) == -EINVAL);          /* 越界 */
}

/* 输出通道三档 + 名字白名单。名字会拼进 /run/hinit/<name>.log，
 * 一个 '/' 就是路径穿越 —— 这是"配置可信"假设被打破的地方。 */
static void t_stdout_and_name(void)
{
    static config_t cfg;
    char err[256] = "";

    OK(cfg_parse(&cfg, 0, "a", "type = process\ncommand = /bin/true\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].out_mode == OUT_JOURNAL);                       /* 默认进日志 */

    OK(cfg_parse(&cfg, 0, "a", "type = process\ncommand = /bin/true\nstdout = inherit\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].out_mode == OUT_INHERIT);

    OK(cfg_parse(&cfg, 0, "a", "type = process\ncommand = /bin/true\nstdout = discard\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].out_mode == OUT_DISCARD);

    /* 拼错不静默降级：写成 log 以外的词必须报错，不能当成默认值 */
    OK(cfg_parse(&cfg, 0, "a", "type = process\ncommand = /bin/true\nstdout = file\n",
                 err, sizeof err) == -EINVAL);
    OK(cfg_parse(&cfg, 0, "a", "type = process\ncommand = /bin/true\nstdout = log\n",
                 err, sizeof err) == -EINVAL);   /* 旧名字不再被接受，避免两套说法 */

    OK(cfg_parse(&cfg, 0, "../etc/passwd",
                 "type = process\ncommand = /bin/true\n", err, sizeof err) == -EINVAL);
    OK(cfg_parse(&cfg, 0, "a b",
                 "type = process\ncommand = /bin/true\n", err, sizeof err) == -EINVAL);
    OK(cfg_parse(&cfg, 0, ".hidden",
                 "type = process\ncommand = /bin/true\n", err, sizeof err) == -EINVAL);
    OK(cfg_parse(&cfg, 0, "web-2.x_y",
                 "type = process\ncommand = /bin/true\n", err, sizeof err) == 0);
}


/* @include：把一个文件并进来。价值全在"错误信息带文件名"上 ——
 * 拼进来的内容出错时，说 "line 3" 等于什么都没说。 */
static int mkdirp(const char *dir, const char *sub)
{
    char p[512];
    snprintf(p, sizeof p, "%s/%s", dir, sub);
    return mkdir(p, 0755);
}

static char *mkinc(const char *pfx)
{
    static char buf[8][64];
    static int slot;
    char *d = buf[slot++ % 8];
    snprintf(d, 64, "/tmp/hinit-%s-XXXXXX", pfx);
    return mkdtemp(d) ? d : NULL;
}

static void t_include(void)
{
    char err[256] = "";
    static config_t cfg;

    /* 1) 基本：片段只写一部分键 */
    char *d1 = mkinc("inc1");
    if (!d1) { printf("SKIP  mkdtemp 失败\n"); return; }
    wconf(d1, "common.inc", "stdout = inherit\nrestart = always\n");
    wconf(d1, "main",
          "type = process\n"
          "command = /bin/true\n"
          "@include common.inc\n");
    /* 后写覆盖先写 */
    wconf(d1, "over", "stdout = discard\n@include common.inc\n");
    wconf(d1, "over", "type = process\ncommand = /bin/true\n"
                      "stdout = discard\n@include common.inc\n");
    OK(cfg_load_dir(&cfg, d1, err, sizeof err) == 0);
    int m = find_svc(&cfg, "main");
    OK(m >= 0);
    if (m >= 0) {
        OK(cfg.svcs[m].out_mode == OUT_INHERIT);
        OK(cfg.svcs[m].restart == RS_ALWAYS);
    }
    int o = find_svc(&cfg, "over");
    OK(o >= 0);
    if (o >= 0) OK(cfg.svcs[o].out_mode == OUT_INHERIT);

    /* 2) 嵌套两层：main2 -> outer -> common，且片段可以再 include */
    char *d2 = mkinc("inc2");
    wconf(d2, "common.inc", "restart = always\n");
    wconf(d2, "outer.inc", "stdout = discard\n@include common.inc\n");
    wconf(d2, "main2",
          "type = process\n"
          "command = /bin/true\n"
          "@include outer.inc\n");
    memset(&cfg, 0, sizeof cfg);
    OK(cfg_load_dir(&cfg, d2, err, sizeof err) == 0);
    int m2 = find_svc(&cfg, "main2");
    OK(m2 >= 0);
    if (m2 >= 0) {
        OK(cfg.svcs[m2].restart == RS_ALWAYS);
        OK(cfg.svcs[m2].out_mode == OUT_DISCARD);
    }

    /* 3) 片段里有错：错误必须指明是哪个文件的第几行 */
    char *d3 = mkinc("inc3");
    wconf(d3, "main3", "type = process\ncommand = /bin/true\n@include bad.inc\n");
    wconf(d3, "bad.inc",   "nonsense = 1\n");
    memset(&cfg, 0, sizeof cfg);
    OK(cfg_load_dir(&cfg, d3, err, sizeof err) == -EINVAL);
    OK(strstr(err, "bad.inc:1") != NULL);

    /* 4) include-opt：文件不在就跳过 */
    char *d4 = mkinc("inc4");
    wconf(d4, "opt", "type = process\ncommand = /bin/true\n@include-opt nope.inc\n");
    memset(&cfg, 0, sizeof cfg);
    OK(cfg_load_dir(&cfg, d4, err, sizeof err) == 0);

    /* 5) 不带 -opt 的缺失文件：致命 */
    char *d5 = mkinc("inc5");
    wconf(d5, "need", "type = process\ncommand = /bin/true\n@include nope.inc\n");
    memset(&cfg, 0, sizeof cfg);
    OK(cfg_load_dir(&cfg, d5, err, sizeof err) == -EINVAL);
    OK(strstr(err, "include") != NULL);

    /* 6) 自包含成环：深度上限兜住 */
    char *d6 = mkinc("inc6");
    wconf(d6, "loop", "type = process\ncommand = /bin/true\n@include loop.conf\n");
    memset(&cfg, 0, sizeof cfg);
    OK(cfg_load_dir(&cfg, d6, err, sizeof err) == -EINVAL);
    OK(strstr(err, "include 超过") != NULL);

    /* 7) 内联解析没有目录，include 无从解析 —— 明确拒绝 */
    static config_t c2;
    OK(cfg_parse(&c2, 0, "x", "type = process\n@include a.inc\n",
                 err, sizeof err) == -EINVAL);
    OK(strstr(err, "只能用在文件配置里") != NULL);
}

/* bgprocess：主进程只是发射架，组里还有人服务就还在跑 */
static void t_bgprocess(void)
{
    static config_t cfg;
    char err[256] = "";

    OK(cfg_parse(&cfg, 0, "b",
                 "type = bgprocess\ncommand = /bin/sh -c \"sleep 1 & exit 0\"\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].type == ST_BGPROCESS);

    /* 它要执行命令，所以缺 command 是死配置（和 process 同一条规矩） */
    OK(cfg_parse(&cfg, 0, "b", "type = bgprocess\n", err, sizeof err) == -EINVAL);
    OK(strstr(err, "缺 command") != NULL);

    /* 拼错的名字要说清楚收哪几种 */
    OK(cfg_parse(&cfg, 0, "b", "type = bgproc\ncommand = /bin/true\n",
                 err, sizeof err) == -EINVAL);
    OK(strstr(err, "bgprocess") != NULL);
}

/* depends-ms：启动时和 depends-on 一样硬，一旦满足就变软 */
static void t_milestone(void)
{
    static config_t cfg;
    char err[256] = "";
    OK(cfg_parse(&cfg, 0, "a",
                 "type = process\ncommand = /bin/true\ndepends-ms = db\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].ndeps == 1);
    OK(cfg.svcs[0].dep_kind[0] == DT_MILESTONE);

    /* 目录版：三个槽号互不串味 */
    char *d = mkinc("ms");
    if (!d) return;
    (void)mkdirp(d, "a.d");
    (void)mkdirp(d, "b.d");
    (void)mkdirp(d, "c.d");
    /* 每个目录里放一个条目；名字必须对应真实服务，否则手写的那种要报"不存在"，
     * 目录来源的只 warn。这里放同名服务，走"不存在"之外的正常路径。 */
    wconf(d, "a.d/req", "");
    wconf(d, "c.d/ms", "");
    wconf(d, "dd",
          "type = process\ncommand = /bin/true\n"
          "depends-on.d = a.d\nwaits-for.d = b.d\ndepends-ms.d = c.d\n");
    memset(&cfg, 0, sizeof cfg);
    OK(cfg_load_dir(&cfg, d, err, sizeof err) == 0);
    int i = find_svc(&cfg, "dd");
    OK(i >= 0);
    if (i >= 0) {
        int nreq = 0, nms = 0;
        for (int k = 0; k < cfg.svcs[i].ndeps; k++) {
            if (cfg.svcs[i].dep_kind[k] == DT_REQUIRES)  nreq++;
            if (cfg.svcs[i].dep_kind[k] == DT_MILESTONE) nms++;
        }
        OK(nreq == 1);   /* a.d 里一个 */
        OK(nms  == 1);   /* c.d 里一个 */
    }
}

/* 行尾 \ 续行：拼成一个逻辑行 */
static void t_continuation(void)
{
    static config_t cfg;
    char err[256] = "";
    OK(cfg_parse(&cfg, 0, "c",
                 "type = process\n"
                 "command = /bin/sh \\\n"
                 "  -c \\\n"
                 "  \"echo hi\"\n",
                 err, sizeof err) == 0);
    /* argv 是 NULL 结尾的，靠它数个数 */
    int ac = 0;
    while (cfg.svcs[0].argv[ac]) ac++;
    OK(ac == 3);
    OK(strcmp(cfg.svcs[0].argv[0], "/bin/sh") == 0);
    OK(strcmp(cfg.svcs[0].argv[1], "-c") == 0);
    OK(strcmp(cfg.svcs[0].argv[2], "echo hi") == 0);

    /* 拼出来超长：报的是"行超过"，不是悄悄截断 */
    /* 每段 600 字节都不超，拼起来 1200 超了 —— 报的是限长，不是截断 */
    char big[CFG_MAX_LINE * 2];
    size_t q = (size_t)snprintf(big, sizeof big, "type = process\ncommand =");
    for (int i = 0; i < 600; i++) big[q++] = 'x';
    big[q++] = ' ';
    big[q++] = '\\';
    big[q++] = '\n';
    for (int i = 0; i < 600; i++) big[q++] = 'y';
    big[q] = '\0';
    OK(cfg_parse(&cfg, 0, "c", big, err, sizeof err) == -EINVAL);
    OK(strstr(err, "行超过") != NULL);
}

/* += 和 = 同义：追加 */
static void t_plusassign(void)
{
    static config_t cfg;
    char err[256] = "";
    OK(cfg_parse(&cfg, 0, "p",
                 "type = process\ncommand = /bin/true\n"
                 "depends-on = a\n"
                 "depends-on += b\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].ndeps == 2);
    OK(strcmp(cfg.svcs[0].dep_names[0], "a") == 0);
    OK(strcmp(cfg.svcs[0].dep_names[1], "b") == 0);

    /* 粘着写也对 */
    OK(cfg_parse(&cfg, 0, "p",
                 "type = process\ncommand = /bin/true\ndepends-on+= c\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].ndeps == 1);
    OK(strcmp(cfg.svcs[0].dep_names[0], "c") == 0);
}

/* 配额：只认正数，且不假装它一定生效 */
static void t_quota(void)
{
    static config_t cfg;
    char err[256] = "";

    OK(cfg_parse(&cfg, 0, "q",
                 "type = process\ncommand = /bin/true\npids-limit = 64\ncpus = 0.5\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].pids_limit == 64);
    OK(cfg.svcs[0].cpus > 0.49 && cfg.svcs[0].cpus < 0.51);
    OK(cfg.svcs[0].cg_limits == 0);      /* 还没启动，什么都没生效 */

    OK(cfg_parse(&cfg, 0, "q",
                 "type = process\ncommand = /bin/true\npids-limit = 0\n",
                 err, sizeof err) == -EINVAL);
    OK(cfg_parse(&cfg, 0, "q",
                 "type = process\ncommand = /bin/true\ncpus = -1\n",
                 err, sizeof err) == -EINVAL);
    OK(cfg_parse(&cfg, 0, "q",
                 "type = process\ncommand = /bin/true\npids-limit = 12x\n",
                 err, sizeof err) == -EINVAL);
}

/* working-dir / term-signal / env-file */
/* run-as / nice / oom-adj / rlimit-nofile：解析出来的值必须原样落到字段上，
 * 越界和查不到的必须拒绝 —— 静默接受一个 -100 的 nice 就是让它永远起不来。 */
static void t_ids_and_limits(void)
{
    static config_t cfg;
    char err[256] = "";

    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "run-as = root\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].run_uid == 0);
    OK(cfg.svcs[0].run_gid == 0);

    /* 数字 uid:gid */
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "run-as = 1234:5678\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].run_uid == 1234);
    OK(cfg.svcs[0].run_gid == 5678);

    /* 只写用户：组取主组，不能留在 root 组 */
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "run-as = 1234\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].run_uid == 1234);
    OK(cfg.svcs[0].run_gid == (gid_t)-1);   /* 数字用户没有主组可查 */

    /* 没写就是没写：不能悄悄变成 uid 0 */
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].run_uid == (uid_t)-1);
    OK(cfg.svcs[0].run_gid == (gid_t)-1);
    OK(cfg.svcs[0].nice == INT_MIN);
    OK(cfg.svcs[0].oom_adj == INT_MIN);
    OK(cfg.svcs[0].nofile_soft == -1);

    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "nice = -5\noom-adj = -900\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].nice == -5);
    OK(cfg.svcs[0].oom_adj == -900);

    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "rlimit-nofile = 1024\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].nofile_soft == 1024);
    OK(cfg.svcs[0].nofile_hard == 1024);

    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "rlimit-nofile = 1024:4096\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].nofile_soft == 1024);
    OK(cfg.svcs[0].nofile_hard == 4096);

    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "rlimit-nofile = unlimited\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].nofile_soft == -2);
    OK(cfg.svcs[0].nofile_hard == -2);

    /* 拒绝路径：每一条都得真的 -EINVAL，并且 err 里说人话 */
    err[0] = '\0';
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "run-as = nosuchuser_hinit_test\n", err, sizeof err) == -EINVAL);
    OK(err[0] != '\0');

    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "run-as = root:nosuchgroup_hinit_test\n", err, sizeof err) == -EINVAL);

    /* nice 越界是钳制不是报错（dinit："clamped to the supported range"）。
     * 报错会拒掉一份本来能跑的配置。 */
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "nice = 20\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].nice == 19);
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "nice = -21\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].nice == -20);
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "oom-adj = 1001\n", err, sizeof err) == -EINVAL);
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "rlimit-nofile = 4096:1024\n", err, sizeof err) == -EINVAL);
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "rlimit-nofile = abc\n", err, sizeof err) == -EINVAL);
}

static void t_more_keys(void)
{
    static config_t cfg;
    char err[256] = "";
    char dir[] = "/tmp/hinit-mk-XXXXXX";
    if (mkdtemp(dir) == NULL) { printf("SKIP  mkdtemp 失败\n"); return; }

    char envp[512];
    snprintf(envp, sizeof envp, "%s/vars.env", dir);
    FILE *f = fopen(envp, "w");
    OK(f != NULL);
    if (f) {
        fputs("# comment\n\nBAR=from-file\nBAZ=\"quoted stays\"\n", f);
        fclose(f);
    }

    char body[1024];
    snprintf(body, sizeof body,
             "type = process\ncommand = /bin/true\n"
             "working-dir = /tmp\nterm-signal = SIGINT\n"
             "env = FOO=bar\nenv-file = %s/vars.env\n", dir);
    OK(cfg_parse(&cfg, 0, "m", body, err, sizeof err) == 0);

    /* working-dir 必须指向本表缓冲，不能悬空 */
    OK(cfg.svcs[0].working_dir != NULL);
    OK(cfg.svcs[0].working_dir == cfg.workdir[0]);
    OK(strcmp(cfg.svcs[0].working_dir, "/tmp") == 0);
    OK(cfg.svcs[0].term_sig == SIGINT);

    /* env + env-file 合进同一份 */
    int hit_foo = 0, hit_bar = 0, hit_baz = 0;
    for (int k = 0; cfg.svcs[0].envp && cfg.svcs[0].envp[k]; k++) {
        if (!strcmp(cfg.svcs[0].envp[k], "FOO=bar")) hit_foo = 1;
        if (!strcmp(cfg.svcs[0].envp[k], "BAR=from-file")) hit_bar = 1;
        if (!strcmp(cfg.svcs[0].envp[k], "BAZ=\"quoted stays\"")) hit_baz = 1;
    }
    OK(hit_foo);
    OK(hit_bar);
    OK(hit_baz);      /* 引号原样保留：env-file 不是脚本 */

    /* 错误路径 */
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "term-signal = SIGBOGUS\n", err, sizeof err) == -EINVAL);
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "env-file = /nonexistent/nope.env\n", err, sizeof err) == -EINVAL);

    /* env-file 里不是 KEY=VALUE 的那一行必须报错，不能静默跳过 */
    snprintf(envp, sizeof envp, "%s/bad.env", dir);
    f = fopen(envp, "w");
    if (f) { fputs("NOVALUEHERE\n", f); fclose(f); }
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "env-file = bad.env\n", err, sizeof err) == -EINVAL);

    /* ---- pid-file / chain-to ---- */
    OK(cfg_parse(&cfg, 0, "m", "type = bgprocess\ncommand = /bin/true\n"
                 "pid-file = /run/foo.pid\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].pid_file != NULL);
    /* 必须指向表缓冲：键字符串在 lexer 的临时区里，出了这句就没了 */
    OK(cfg.svcs[0].pid_file == cfg.pidfile[0]);
    OK(strcmp(cfg.svcs[0].pid_file, "/run/foo.pid") == 0);

    /* 设了 pid-file 就必须从 0 开始：拿着上一轮读出来的 daemon_pid
     * 去判一个新启动的服务，等于把别人的进程当成自己的 */
    OK(cfg.svcs[0].daemon_pid == 0);

    /* chain-to 是全局唯一的：写两处没有"谁赢"的规则，只能报错 */
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "chain-to = /sbin/next\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].chain_to != NULL);
    OK(strcmp(cfg.chainto, "/sbin/next") == 0);
    /* 同一条配置里写两次 */
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "chain-to = /sbin/a\nchain-to = /sbin/b\n", err, sizeof err) == -EINVAL);

    /* ---- smooth-recovery / prepared-by / depends-soft ---- */
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "smooth-recovery = yes\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].smooth == 1);
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "smooth-recovery = false\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].smooth == 0);
    /* 只认四个词：yes/no/true/false。'1' 之类不收 —— 猜一个真值出来
     * 比报错更糟，配置里写错了会静默生效 */
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "smooth-recovery = 1\n", err, sizeof err) == -EINVAL);

    /* 两种新依赖类型都要落到对的 kind 上：写错一个词就变成普通 after，
     * 而 after 不拦、不连坐、也不拉起 —— 差别在运行时才看得见，
     * 到那时才发现就晚了。 */
    OK(cfg_parse(&cfg, 0, "m",
                 "type = process\ncommand = /bin/sleep 1\n"
                 "depends-soft = b\nprepared-by = c\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].ndeps == 2);
    OK(cfg.svcs[0].dep_kind[0] == DT_SOFT);
    OK(cfg.svcs[0].dep_kind[1] == DT_PREPARED);

    /* ---- socket-listen / socket-permissions / socket-uid ---- */
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "socket-listen = /run/x.sock\nsocket-permissions = 660\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].sock_path == cfg.sockpath[0]);
    OK(strcmp(cfg.svcs[0].sock_path, "/run/x.sock") == 0);
    OK(cfg.svcs[0].sock_mode == 0660);

    /* 默认 0666：和 dinit 一致。默认成 0600 会让"开箱即用"变成
     * "非属主的客户端连不上"，而报错点在客户端那边，排查方向是错的。 */
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "socket-listen = /run/y.sock\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].sock_mode == 0666);

    /* 权限必须是八进制：999 里没有合法的八进制位 */
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "socket-listen = /run/z.sock\nsocket-permissions = 999\n",
                 err, sizeof err) == -EINVAL);

    /* AF_UNIX 的 sun_path 是 108 字节含结尾 0，107 就该拒绝在解析期，
     * 而不是等 bind 返回 ENAMETOOLONG —— 那时不知道是哪一行写的 */
    char longpath[256];
    snprintf(longpath, sizeof longpath, "/run/%0100d.sock", 7);
    char body2[512];
    snprintf(body2, sizeof body2,
             "type = process\ncommand = /bin/true\nsocket-listen = %s\n", longpath);
    OK(cfg_parse(&cfg, 0, "m", body2, err, sizeof err) == -EINVAL);

    /* 数字 id 直接用；名字要查库，只给 uid 时 gid 跟着用户的主组走 */
    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "socket-listen = /run/a.sock\n"
                 "socket-uid = 1234\nsocket-gid = 5678\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].sock_uid == 1234);
    OK(cfg.svcs[0].sock_gid == 5678);

    OK(cfg_parse(&cfg, 0, "m", "type = process\ncommand = /bin/true\n"
                 "socket-listen = /run/b.sock\nsocket-uid = root\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].sock_uid == 0);
    OK(cfg.svcs[0].sock_gid == 0);      /* root 的主组 */

    char cmd[300];
    snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
    if (system(cmd) != 0) printf("SKIP  清理失败\n");
}


/* scripted：启动脚本退出 0 才算就绪，停止跑另一个脚本 */
static void t_scripted(void)
{
    static config_t cfg;
    char err[256] = "";

    OK(cfg_parse(&cfg, 0, "sc",
                 "type = scripted\n"
                 "command = /bin/sh -c \"echo starting\"\n"
                 "stop-command = /bin/sh -c \"echo stopping\"\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].type == ST_SCRIPTED);
    OK(cfg.svcs[0].stop_argv != NULL);
    OK(strcmp(cfg.svcs[0].stop_argv[0], "/bin/sh") == 0);
    OK(strcmp(cfg.svcs[0].stop_argv[2], "echo stopping") == 0);

    /* 没有 stop-command 是合法的：停的时候没什么可等，直接算完 */
    OK(cfg_parse(&cfg, 0, "sc", "type = scripted\ncommand = /bin/true\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].stop_argv == NULL);

    /* scripted 必须有 command —— 它启动的就是那个脚本 */
    OK(cfg_parse(&cfg, 0, "sc", "type = scripted\n", err, sizeof err) == -EINVAL);
    OK(strstr(err, "缺 command") != NULL);

    /* process/bgprocess 也认 stop-command：dinit 里它是"用这个命令停服务"，
     * 不是只给 scripted 的清理脚本。 */
    OK(cfg_parse(&cfg, 0, "p",
                 "type = process\ncommand = /bin/true\nstop-command = /bin/false\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].stop_argv != NULL);
    OK(strcmp(cfg.svcs[0].stop_argv[0], "/bin/false") == 0);

    OK(cfg_parse(&cfg, 0, "b",
                 "type = bgprocess\ncommand = /bin/true\nstop-command = /bin/false\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].stop_argv != NULL);

    /* internal / oneshot 写了没有执行者：报错，别让它静默失效 */
    OK(cfg_parse(&cfg, 0, "i",
                 "type = internal\nstop-command = /bin/true\n",
                 err, sizeof err) == -EINVAL);
    OK(strstr(err, "只对 process / bgprocess / scripted 有效") != NULL);
}

/* triggered：自己有就绪门 */
static void t_triggered(void)
{
    static config_t cfg;
    char err[256] = "";

    OK(cfg_parse(&cfg, 0, "t", "type = triggered\n", err, sizeof err) == 0);
    OK(cfg.svcs[0].type == ST_TRIGGERED);
    OK(cfg.svcs[0].triggered == 0);

    /* 它不跑东西：给 command 是误解 */
    OK(cfg_parse(&cfg, 0, "t", "type = triggered\ncommand = /bin/true\n",
                 err, sizeof err) == -EINVAL);
    OK(strstr(err, "不执行命令") != NULL);
}

/* internal：没有进程的服务，只有依赖。它对上 dinit 的 internal，
 * 用途是 Chimera 那种 target 结构 —— boot / system 都不执行任何东西。 */
static void t_internal(void)
{
    static config_t cfg;
    char err[256] = "";

    OK(cfg_parse(&cfg, 0, "boot", "type = internal\ndepends-on = net\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].type == ST_INTERNAL);
    OK(cfg.svcs[0].argv == NULL);                 /* 没有命令 */
    OK(cfg.svcs[0].ndeps == 1);

    /* 写了 command 是误解了语义 —— 说出来，别静默忽略 */
    OK(cfg_parse(&cfg, 0, "x", "type = internal\ncommand = /bin/true\n",
                 err, sizeof err) == -EINVAL);
    OK(strstr(err, "internal 服务不执行命令") != NULL);

    /* 别的类型缺 command 仍然致命 */
    OK(cfg_parse(&cfg, 0, "y", "type = process\n", err, sizeof err) == -EINVAL);
    OK(strstr(err, "缺 command") != NULL);

    /* 类型名写错时的提示要带上 internal */
    OK(cfg_parse(&cfg, 0, "z", "type = daemon\n", err, sizeof err) == -EINVAL);
    OK(strstr(err, "process|oneshot|internal") != NULL);
}

/* .d 目录：每个文件名一条依赖，内容不看；残留条目忽略（不是致命错误），
 * 非法文件名忽略。这条是"包管理钩子"的全部语义，必须钉死。 */
static void t_depdir(void)
{
    char dir[] = "/tmp/hinit-dd-XXXXXX";
    if (mkdtemp(dir) == NULL) { printf("SKIP  mkdtemp 失败\n"); return; }

    char sub[512], p[600];
    snprintf(sub, sizeof sub, "%s/boot.d", dir);
    OK(mkdir(sub, 0755) == 0);

    /* 目录里的三个条目：两个真依赖 + 一个坏名字 */
    const char *ents[] = { "db", "cache", "bad name" };
    for (unsigned i = 0; i < sizeof ents / sizeof ents[0]; i++) {
        snprintf(p, sizeof p, "%s/%s", sub, ents[i]);
        FILE *f = fopen(p, "w");
        if (f) fclose(f);
    }

    wconf(dir, "db",    "type = process\ncommand = /bin/true\n");
    wconf(dir, "cache", "type = process\ncommand = /bin/true\n");
    wconf(dir, "app",
          "type = process\n"
          "command = /bin/true\n"
          "depends-on.d = boot.d\n");

    static config_t cfg;
    char err[256] = "";
    int r = cfg_load_dir(&cfg, dir, err, sizeof err);
    OK(r == 0);
    if (r < 0) { printf("      err=%s\n", err); return; }

    int a = find_svc(&cfg, "app");
    OK(a >= 0);
    if (a < 0) return;
    OK(cfg.svcs[a].ndeps == 2);                  /* bad name 被滤掉 */
    OK(cfg.nwarn == 0);                          /* 都在 */

    /* 标记来源：这两条是目录来的 */
    int seen_db = 0, seen_cache = 0;
    for (int k = 0; k < cfg.svcs[a].ndeps; k++) {
        if (!strcmp(cfg.svcs[a].dep_names[k], "db"))    { seen_db = 1;    OK(cfg.svcs[a].dep_from_dir[k]); }
        if (!strcmp(cfg.svcs[a].dep_names[k], "cache")) { seen_cache = 1; OK(cfg.svcs[a].dep_from_dir[k]); }
        OK(cfg.svcs[a].dep_kind[k] == DT_REQUIRES);  /* depends-on.d = 硬 */
    }
    OK(seen_db && seen_cache);

    /* 删掉一个服务：残留的钩子不能让整机起不来，只计数 */
    rm_conf(dir, "cache");
    memset(&cfg, 0, sizeof cfg);
    r = cfg_load_dir(&cfg, dir, err, sizeof err);
    OK(r == 0);
    OK(cfg.nwarn == 1);
    a = find_svc(&cfg, "app");
    OK(a >= 0 && cfg.svcs[a].ndeps == 2);
    if (a >= 0) {
        int miss = 0;
        for (int k = 0; k < cfg.svcs[a].ndeps; k++)
            if (cfg.svcs[a].dep_idx[k] < 0) miss++;
        OK(miss == 1);                           /* 只有 cache 被标成未解析 */
    }

    /* waits-for.d 走软依赖：同一个目录机制，两种语义 */
    {
        char w[512];
        snprintf(w, sizeof w, "%s/cache.d", dir);
        OK(mkdir(w, 0755) == 0);
        snprintf(p, sizeof p, "%s/db", w);
        FILE *f = fopen(p, "w"); if (f) fclose(f);

        wconf(dir, "bad2", "type = process\ncommand = /bin/true\nwaits-for.d: cache.d\n");
        static config_t c2;
        memset(&c2, 0, sizeof c2);
        OK(cfg_load_dir(&c2, dir, err, sizeof err) == 0);
        int b2 = find_svc(&c2, "bad2");
        OK(b2 >= 0 && c2.svcs[b2].ndeps == 1);
        if (b2 >= 0) OK(c2.svcs[b2].dep_kind[0] == DT_WAITS);
    }

    /* 手写的依赖找不到仍然致命 —— 和目录来的区别就在这 */
    wconf(dir, "bad", "type = process\ncommand = /bin/true\ndepends-on = ghost\n");
    memset(&cfg, 0, sizeof cfg);
    OK(cfg_load_dir(&cfg, dir, err, sizeof err) == -EINVAL);
    OK(strstr(err, "依赖 'ghost' 不存在") != NULL);
}

int main(void)
{
    t_start_timeout();
    t_stdout_and_name();

    t_deps();
    t_resolve();
    t_resolve_missing();
    t_resolve_self();
    t_resolve_cycle();


    t_min();
    t_full();
    t_two_slots();
    t_crlf();
    t_no_trailing_newline();
    t_errors();
    t_lineno();
    t_too_many_args();
    t_truncated_slot_id();
    t_dir();
    t_depdir();
    t_internal();
    t_include();
    t_bgprocess();
    t_milestone();
    t_continuation();
    t_plusassign();
    t_quota();
    t_more_keys();
    t_ids_and_limits();
    t_scripted();
    t_triggered();
    t_env();
    t_dep_kind();
    t_reload();

    printf("config: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
