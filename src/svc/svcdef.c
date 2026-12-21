#include "svc/svcdef.h"
#include "core/parse.h"
#include "svc/svcid.h"
#include "svc/svclog.h"
#include "svc/svccon.h"
#include "svc/svclim.h"
#include "svc/svclex.h"
#include "svc/subst.h"
#include "core/prim.h"

#include <errno.h>
#include <limits.h>
#ifdef HINIT_USE_NSS
#include <grp.h>
#include <pwd.h>
#endif
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void svc_prepare(service_t *s)
{
    s->cur      = S_DOWN;
    s->desired  = D_UP;
    s->fail     = F_NONE;
    s->pid      = 0;
    s->status   = 0;
    /* socket 由 svcmgr 持有、跨服务重启复用。prepare 之后紧接着就是
     * sock_open，所以这里必须是"还没有"，不能是 0 —— 0 是 stdin，
     * 会让 sock_open 误以为已经建好了。 */
    s->sock_fd  = -1;
    s->sock_owned = 0;
    s->restarts = 0;
    s->next_ms  = 0;
    s->rl_start_ms = 0;             /* 窗口跟着运行时一起清：换了 desired 再回来
                                     * 时不该还背着上一轮的次数 */
    s->rl_count    = 0;
    s->probe_ms = 0;
    s->done     = 0;
    s->stop_deadline_ms = 0;
    s->stop_cause       = SC_NONE;
    s->settled          = 0;
    /* 下面这几个以前漏了：运行时会被 pilot_start 覆盖，看着"能跑"，
     * 但 prepare 的职责就是把对象置成已知状态，漏一个就是一个未定义行为的种子。 */
    s->cg_path[0]       = '\0';
    s->cg_ok            = 0;
    s->cg_used          = 0;
    s->cg_limits        = 0;
    s->quota_warned     = 0;
    s->cg_warned        = 0;
    s->pgid             = 0;
    s->daemon_pid       = 0;
    s->start_deadline_ms = 0;
    s->out_owner_pid    = 0;
    s->out_r            = -1;
    s->out_reg          = 0;
    s->ready_r          = -1;
    s->ready_reg        = 0;
    s->out_len          = 0;
    /* 注意这里**不**设 start_timeout_ms 之类的配置默认值。
     * svcmgr_run 在启动时会对每个服务调一次 svc_prepare —— 那是"重置运行时"，
     * 如果它顺手把配置字段也重置，读进来的 start-timeout 就被默认值悄悄冲掉。 */
}

service_t *svc_find_by_name(service_t *svcs, int n, const char *name)
{
    if (!svcs || !name) return NULL;
    for (int i = 0; i < n; i++)
        if (svcs[i].name && strcmp(svcs[i].name, name) == 0) return &svcs[i];
    return NULL;
}

service_t *svc_find(service_t *svcs, int n, pid_t pid)
{
    if (pid <= 0) return NULL;
    for (int i = 0; i < n; i++)
        if (svcs[i].pid == pid)
            return &svcs[i];
    return NULL;
}

/* 名字查找。返回第一个匹配；找不到 NULL。 */
service_t *svc_find_name(service_t *svcs, int n, const char *name)
{
    if (!svcs || n <= 0 || !name) return NULL;
    for (int i = 0; i < n; i++)
        if (svcs[i].name && strcmp(svcs[i].name, name) == 0)
            return &svcs[i];
    return NULL;
}

/* 三色 DFS。灰=在栈上，碰到灰就是环。 */



void svc_log(const service_t *s, const char *fmt, ...)
{
    char buf[256];
    va_list ap;

    va_start(ap, fmt);
    (void)vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    fprintf(stderr, "[%s] %-8s desired=%s restarts=%u pid=%d  %s\n",
            s->name, state_name(s->cur),
            s->desired == D_UP ? "up" : "down",
            s->restarts, (int)s->pid, buf);
    fflush(stderr);
}

#include <stddef.h>

static char *argv_tick[]   = { "/bin/sh", "-c", "echo tick; sleep 1; exit 0", NULL };
static char *argv_fail[]   = { "/bin/sh", "-c", "exit 3", NULL };
static char *argv_once[]   = { "/bin/sh", "-c", "echo once; exit 0", NULL };
static char *argv_daemon[] = { "/bin/sh", "-c", "sleep 30 & exit 0", NULL };

static service_t g_svcs[] = {
    { .name = "tick", .type = ST_PROCESS, .argv = argv_tick,
      .restart = RS_ALWAYS,  .restart_delay_ms = 500, .restart_max = 0 },

    { .name = "fail", .type = ST_PROCESS, .argv = argv_fail,
      .restart = RS_ON_FAIL, .restart_delay_ms = 300, .restart_max = 3 },

    { .name = "once", .type = ST_PROCESS, .argv = argv_once,
      .restart = RS_ON_FAIL, .restart_delay_ms = 0,   .restart_max = 0 },

    /* 父进程立刻退出，fork 出的 sleep 变孤儿 —— 只有 PID 1 宿主能兜住 */
    { .name = "daemon", .type = ST_PROCESS, .argv = argv_daemon,
      .restart = RS_ON_FAIL, .restart_delay_ms = 0,   .restart_max = 0 },
};

service_t *services_builtin(int *out_n)
{
    *out_n = (int)(sizeof g_svcs / sizeof g_svcs[0]);
    return g_svcs;
}

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const env_defaults[] = {
    "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
    "HOME=/",
    "TERM=linux",
};

static int env_key_is(const char *kv, const char *key, size_t keylen)
{
    return strncmp(kv, key, keylen) == 0 && kv[keylen] == '=';
}

/* 组装 envp：配置项优先，默认项填缝。配置能覆盖默认，反过来不行 ——
 * 不然"我写了 PATH"和"它没生效"之间没有可观察的区别。 */
void cfg_build_envp(config_t *cfg, int idx)
{
    char **e = cfg->envp[idx];
    int k = 0;

    int nenv = 0;
    while (nenv < CFG_MAX_ENV && cfg->envstr[idx][nenv][0] != '\0') nenv++;

    for (size_t d = 0; d < sizeof env_defaults / sizeof env_defaults[0]; d++) {
        const char *def = env_defaults[d];
        const char *eq = strchr(def, '=');
        const size_t keylen = (size_t)(eq - def);

        int overridden = 0;
        for (int i = 0; i < nenv; i++)
            if (env_key_is(cfg->envstr[idx][i], def, keylen)) { overridden = 1; break; }
        if (!overridden) e[k++] = (char *)def;
    }
    for (int i = 0; i < nenv; i++)
        e[k++] = cfg->envstr[idx][i];
    svc_append_load_env(cfg, idx, e, &k);
    e[k] = NULL;

    /* 组好之后必须回填：service_t::envp 是指向 config_t 自己缓冲的视图，
     * 漏了这一行，prim_spawn 拿到的就是 NULL —— env 配置静默失效。 */
    cfg->svcs[idx].envp = e;
}


/*
 * 四个依赖键共用一套分词。before 存 befstr（反向边，稍后 link_before 落地），
 * 其余直接进 dep 列表。空值算错 —— "depends-on =" 写成空，本意是"没有依赖"，
 * 那就别写这一行；把空当真会让人以为写了就算数。
 */
static int parse_deps(config_t *cfg, int idx, service_t *s, const char *key,
                      const char *v, const char *fname, int lineno,
                      char *err, size_t errlen)
{
    const int is_before = (strcmp(key, "before") == 0);
    const dep_kind_t kind =
        !strcmp(key, "depends-on")  ? DT_REQUIRES :
        !strcmp(key, "depends-ms")  ? DT_MILESTONE :
        !strcmp(key, "waits-for")   ? DT_WAITS   :
        !strcmp(key, "depends-soft")? DT_SOFT    :
        !strcmp(key, "prepared-by") ? DT_PREPARED : DT_AFTER;

    int added = 0;
    const char *q = v;
    while (*q) {
        while (*q == ' ' || *q == '\t') q++;
        if (!*q) break;
        const char *tok = q;
        while (*q && *q != ' ' && *q != '\t') q++;
        const size_t tl = (size_t)(q - tok);

        if (tl >= CFG_MAX_NAME) {
            perr(err, errlen, fname, lineno, "%s 的名字超过 %d 字节",
                     key, CFG_MAX_NAME - 1);
            return -EINVAL;
        }

        if (is_before) {
            if (s->nbef >= CFG_MAX_DEPS) {
                perr(err, errlen, fname, lineno, "before 超过 %d 个", CFG_MAX_DEPS);
                return -EINVAL;
            }
            char *dst = cfg->befstr[idx][s->nbef];
            memcpy(dst, tok, tl);
            dst[tl] = '\0';
            s->bef_names[s->nbef++] = dst;
        } else {
            if (s->ndeps >= CFG_MAX_DEPS) {
                perr(err, errlen, fname, lineno, "%s 超过 %d 个", key, CFG_MAX_DEPS);
                return -EINVAL;
            }
            char *dst = cfg->depstr[idx][s->ndeps];
            memcpy(dst, tok, tl);
            dst[tl] = '\0';
            s->dep_names[s->ndeps] = dst;
            s->dep_kind [s->ndeps] = kind;
            s->dep_idx  [s->ndeps] = -1;
            s->ndeps++;
        }
        added++;
    }
    if (added == 0) {
        perr(err, errlen, fname, lineno, "%s 为空", key);
        return -EINVAL;
    }
    return 0;
}

/* 解析状态跨 include 共享：一个被 include 的文件可以补 type、补 command。
 * 做完再判断"该有的有没有"，而不是每个文件各自判一次。 */
typedef struct {
    int have_type, have_cmd, nenv, have_stop_cmd;
    int have_dd[3];
} parse_ctx_t;

#define CFG_INCLUDE_MAX 4

static int parse_lines(config_t *cfg, int idx, const char *name, const char *body,
                       const char *fname, const char *dir, int depth,
                       parse_ctx_t *ctx, char *err, size_t errlen);

static int parse_body(config_t *cfg, int idx, const char *name, const char *body,
                      const char *fname, const char *dir, int depth,
                      parse_ctx_t *ctx, char *err, size_t errlen);

static int parse_body(config_t *cfg, int idx, const char *name, const char *body,
                      const char *fname, const char *dir, int depth,
                      parse_ctx_t *ctx, char *err, size_t errlen)
{
    if (idx < 0 || idx >= CFG_MAX_SERVICES) {
        snprintf(err, errlen, "槽位越界 %d", idx);
        return -EINVAL;
    }
    if (strlen(name) >= CFG_MAX_NAME) {
        snprintf(err, errlen, "服务名超过 %d 字节: %s", CFG_MAX_NAME - 1, name);
        return -EINVAL;
    }
    /* 名字会拼进 /run/hinit/<name>.log 和 cgroup 目录：'/' 是路径穿越，空格要引号
     * —— 白名单比黑名单短。dinit 的实例名 base@arg 也用这个字符，所以 @ 放行。 */
    if (name[0] == '.' || name[0] == '\0') {
        snprintf(err, errlen, "服务名不能为空或以 '.' 开头: %s", name);
        return -EINVAL;
    }
    for (const char *q = name; *q; q++) {
        const int ok = (*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') ||
                       (*q >= '0' && *q <= '9') || *q == '_' || *q == '-' || *q == '.' || *q == '@';
        if (!ok) {
            snprintf(err, errlen, "服务名只允许 [A-Za-z0-9_.@-]: %s", name);
            return -EINVAL;
        }
    }

    service_t *s = &cfg->svcs[idx];
    /* 默认值只有一个来源：svc_prepare。这里原来自己 memset + 手填，
     * 于是"默认 start-timeout 60s"写在 prepare 里、对配置文件却无效 ——
     * 两个初始化路径各写一套，迟早对不上。 */
    svc_prepare(s);
    memcpy(cfg->names[idx], name, strlen(name) + 1);
    s->name    = cfg->names[idx];
    s->working_dir = NULL;      /* 填了才有；指向 cfg->workdir[idx] */
    /* 配置字段的默认值归这里。oneshot 卡住会把依赖它的服务永远拖在 DOWN，
     * 所以默认给 60 秒；显式写 0 才是不限。 */
    s->restart          = RS_NEVER;
    /* 三个时长默认值都跟 dinit 走（configs/mconfig.Linux 的
     * DEFAULT_START_TIMEOUT=60 / DEFAULT_STOP_TIMEOUT=10，restart-delay 0.2）。
     * 以前 stop 是 3000、restart-delay 是 0，而且这两个数写在 pilot.c 的
     * 三目里（`? : 3000`）—— 配置层看不见的默认值等于没有默认值。 */
    s->fail_cond        = FC_PROCESS_FAILS;   /* dinit 默认 */
    s->start_timeout_ms = 60000;
    s->stop_timeout_ms  = 10000;
    s->restart_delay_ms = 200;
    s->restart_window_ms = 10000;        /* dinit: restart-limit-interval 默认 10 秒 */
    s->out_mode         = OUT_JOURNAL;
    s->working_dir      = NULL;
    s->term_sig         = SIGTERM;
    /* 身份与限额也是配置，默认值必须写在这里而不是 svc_prepare ——
     * svcmgr_run 启动时会对每个服务调一次 prepare，写那边就等于
     * 把刚读进来的 run-as 悄悄清成"没配"。 */
    s->pid_file         = NULL;
    s->consumer_of      = NULL;
    s->log_r            = -1;
    s->log_w            = -1;
    s->smooth           = 0;
    s->sock_path        = NULL;
    s->sock_mode        = 0666;      /* dinit 的默认值 */
    s->sock_uid         = (uid_t)-1;
    s->sock_gid         = (gid_t)-1;
    s->chain_to         = NULL;
    s->run_uid          = (uid_t)-1;
    s->run_gid          = (gid_t)-1;
    s->export_svc_name  = false;
    s->export_passwd_vars = false;
    s->run_user[0]      = '\0';
    s->nice             = INT_MIN;
    s->oom_adj          = INT_MIN;
    s->nofile_soft      = -1;
    s->nofile_hard      = -1;
    /* 三项 rlimit 和 ioprio 的哨兵只能是负数：core 0 是"禁 core dump"、
     * ioprio 0 是 none 类，两者都是合法配置，用 0 表示"没配"会让
     * "我要这样"和"我不管"变成同一件事。 */
    s->rl_core[0] = s->rl_core[1] = -1;
    s->rl_data[0] = s->rl_data[1] = -1;
    s->rl_addr[0] = s->rl_addr[1] = -1;
    s->ioprio           = -1;
    s->no_new_privs     = 0;
    s->log_file         = NULL;
    s->log_mode         = 0644;
    s->log_uid          = (uid_t)-1;
    s->log_gid          = (gid_t)-1;
    s->console_mode     = CON_NONE;
    s->console_held     = 0;
    s->cg_name[0]       = '\0';
    s->cg_shared        = 0;
    s->ready_kind       = READY_NONE;
    s->ready_fd         = -1;
    s->ready_r          = -1;
    s->ready_env[0]     = '\0';
    /* 依赖计数归这里清：svc_prepare 只重置运行时，不动配置字段，
     * 所以同一个 config_t 反复 cfg_load_dir 时 ndeps/nbef 会往上累加。
     * 真跑不到（每次进程只 load 一次），但 reload 和测试都在反复 load。 */
    s->stop_argv        = NULL;
    s->triggered        = 0;
    s->ndeps            = 0;
    s->nbef             = 0;
    /* from_dir 跟着 ndeps 走：不清的话 reload 之后旧的"来自目录"标记
     * 会落到新列表的同一下标上，于是手写的依赖被当成目录条目放行。 */
    memset(s->dep_from_dir, 0, sizeof s->dep_from_dir);
    cfg->ndepdir[idx] = 0;
    cfg->workdir[idx][0] = '\0';
    memset(cfg->depdir[idx], 0, sizeof cfg->depdir[idx]);

    return parse_lines(cfg, idx, name, body, fname, dir, depth, ctx, err, errlen);
}

static int parse_lines(config_t *cfg, int idx, const char *name, const char *body,
                       const char *fname, const char *dir, int depth,
                       parse_ctx_t *ctx, char *err, size_t errlen)
{
    (void)idx;
    service_t *s = &cfg->svcs[idx];
    int lineno = 0;
    const char *p = body;

    while (*p) {
        char line[CFG_MAX_LINE];
        size_t len = 0;
        const char *eol = NULL;

        /* 物理行拼成逻辑行：行尾 '\' 吞掉换行，和下一行接上。
         * 这是"读文件"的行为，不是词法 —— 不看引号（dinit 也不看）。
         * lineno 取最后一条物理行的行号：报错指到这一行的结尾，不指开头。 */
        for (;;) {
            const char *raw_end = strchr(p, '\n');
            size_t n = raw_end ? (size_t)(raw_end - p) : strlen(p);
            lineno++;

            int cont = 0;
            if (n >= 1 && p[n - 1] == '\\') { n--; cont = 1; }
            else if (n >= 2 && p[n - 1] == '\r' && p[n - 2] == '\\') { n -= 2; cont = 1; }

            if (len + n + 1 > sizeof line) {
                perr(err, errlen, fname, lineno, "行超过 %d 字节", CFG_MAX_LINE - 1);
                return -EINVAL;
            }
            memcpy(line + len, p, n);
            len += n;

            if (!cont || !raw_end) { eol = raw_end; break; }
            p = raw_end + 1;
        }
        line[len] = '\0';
        if (len && line[len - 1] == '\r')
            line[--len] = '\0';          /* CRLF：只在这里认一次 */

        lex_strip_comment(line);

        char *k = lex_lead(line);
        if (*k == '\0' || *k == '#') {
            if (!eol) break;
            p = eol + 1;
            continue;
        }

        /* 分隔符认 '=' 和 ':' —— dinit 两种都收，Chimera 自己的服务文件
         * 写的是 "waits-for.d: /etc/dinit.d/boot.d"。要复用那边的配置就得跟着认。
         * 取第一个出现的那个：值里的 ':' 和 '='（端口、URL、env 的 KEY=VALUE）不受影响。 */
        if (*k == '@') {
            /* @include 把一个文件并进来；@include-opt 在文件不存在时跳过。
             * 路径相对当前文件所在目录，绝对路径直接用。
             * 和 dinit 同一套语法（load-service.h 里 @include / @include-opt）。
             * @meta 认了但丢弃（see below）。变量替换是另一层，不在这里。 */
            int opt = 0;
            char *cmd = k + 1;
            if (!strncmp(cmd, "include-opt", 11)) { opt = 1; cmd += 11; }
            else if (!strncmp(cmd, "include", 7))  { cmd += 7; }
            else if (!strncmp(cmd, "meta", 4)) {
                /* @meta enable-via <svc>：给 dinitctl enable 用的提示 —— "这个
                 * 服务要启用时，把它加到谁下面"。hinit 没有 enable 这一步
                 * （desired 就是唯一真相，改它即生效），所以解析后丢弃。
                 * 不报错：它对运行行为零影响，报错却会让整份 dinit 配置
                 * 加载失败 —— 那才是真的不兼容。 */
                if (!eol) break;
                p = eol + 1;
                continue;
            }
            else {
                perr(err, errlen, fname, lineno, "未知的 @ 命令 '%s'", k);
                return -EINVAL;
            }

            char *path = lex_lead(cmd);
            lex_rtrim(path);
            if (*path == '\0') {
                perr(err, errlen, fname, lineno, "@include 缺路径");
                return -EINVAL;
            }
            if (!dir) {
                perr(err, errlen, fname, lineno, "@include 只能用在文件配置里");
                return -EINVAL;
            }
            if (depth >= CFG_INCLUDE_MAX) {
                perr(err, errlen, fname, lineno,
                     "include 超过 %d 层（写成了环？）", CFG_INCLUDE_MAX);
                return -EINVAL;
            }

            char inc[512];
            if (path[0] == '/') snprintf(inc, sizeof inc, "%s", path);
            else                snprintf(inc, sizeof inc, "%s/%s", dir, path);

            /* 8000 字节 × 4 层的栈，换来的是一份配置可以被拆成几段复用。
             * 不用静态缓冲：父文件的 body 正指着它，递归一写就把自己脚下的梯子锯了。 */
            char ibuf[CFG_MAX_FILE];
            int ir = prim_read_file(inc, ibuf, sizeof ibuf);
            if (ir < 0) {
                /* 注意：不能裸 continue —— 本循环靠尾部 p = eol + 1 推进，
                 * 跳过它就原地打转。 */
                if (opt && ir == -ENOENT) {
                    if (!eol) break;
                    p = eol + 1;
                    continue;
                }
                perr(err, errlen, fname, lineno, "include %s 失败: %s",
                     inc, strerror(-ir));
                return ir;
            }

            /* 子文件的行号是它自己的行号，所以错误前缀必须带文件名 ——
             * 否则 "line 3" 指向哪一份文件只有天知道。 */
            const char *base = strrchr(inc, '/');
            base = base ? base + 1 : inc;

            char subdir[512];
            snprintf(subdir, sizeof subdir, "%s", inc);
            char *sl = strrchr(subdir, '/');
            if (sl) *sl = '\0';
            else    snprintf(subdir, sizeof subdir, ".");

            /* 走 parse_lines 而不是 parse_body：include 是文本合并，
             * 再走一遍 parse_body 会把父文件已经解析出来的字段全部重置。 */
            int r2 = parse_lines(cfg, idx, name, ibuf, base, subdir, depth + 1,
                                 ctx, err, errlen);
            if (r2 < 0) return r2;
            if (!eol) break;
            p = eol + 1;
            continue;
        }

        int plus = 0;
        char *eq = k + strcspn(k, "=:");
        char *v;
        if (*eq == '\0') {
            /* 无值键。dinit 里有一批（no-new-privs、smooth-recovery、
             * runs-on-console …），语义是"写出来就等于打开"，没有值可给。
             * 这里不再要求 '=' —— 要求了，这批键就一条都写不了。
             *
             * 有值键配到空串是另一回事：它会在各自的解析里报错
             * （command 空串被 lex_split 拒、rlimit 空串被格式检查拒），
             * 不会静默变成"跑一个空命令"这种状态。 */
            lex_rtrim(k);
            /* 无值键的键名里不可能有空白。有空白说明这行本意是 "key value"，
             * 只是漏了分隔符 —— 报"缺 '=' 或 ':'"比报"未知键 'type process'"
             * 有用：后者让人以为自己写了个不存在的键，其实是少打了个等号。 */
            for (const char *q = k; *q; q++) {
                if (*q == ' ' || *q == '\t') {
                    perr(err, errlen, fname, lineno, "缺 '=' 或 ':'");
                    return -EINVAL;
                }
            }
            v = eq;                  /* 指向行尾的那个空字符（分隔符已被换成 '\0'） */
        } else {
            *eq = '\0';
            lex_rtrim(k);
            /* "key += value" 里的加号只是被接受，不改变行为：我们的 '='
             * 本来就是追加（同名多行叠加成一条列表），没有 dinit 那种
             * "覆盖"语义。写 += 的人要的是追加，给他追加。 */
            const size_t kl = strlen(k);
            plus = (kl && k[kl - 1] == '+');
            if (plus) { k[kl - 1] = '\0'; lex_rtrim(k); }
            v = lex_lead(eq + 1);
            lex_rtrim(v);
        }

        /* dinit 的变量替换：值里的 $NAME / ${...} / $1 / $$ 在解析前展开。
         * 服务参数取名字里的 @ 之后部分（实例名 base@arg）。 */
        const char *sarg = strchr(name, '@');
        sarg = sarg ? sarg + 1 : NULL;
        char vsub[CFG_MAX_ARG_LEN * 2];   /* 单值键最长就是落到那些 256 字节槽里的东西 */
        /* command / stop-command 走后面那次"分词后逐项替换" —— dinit 就是
         * 这个顺序，含空格的变量值因此不会把参数撑成两个。 */
        const int is_cmd = !strcmp(k, "command") || !strcmp(k, "stop-command");
        if (v && !is_cmd && subst_value(v, vsub, sizeof vsub, sarg, err, errlen, lineno) < 0)
            return -EINVAL;
        if (v && !is_cmd) v = vsub;

        /* log 一族先试（svclog.c —— svcdef.c 到 1300 行上限了）。
         * 必须在链外：放在 else-if 里，函数返回负数时的错误会被当成
         * "这个键不认识"继续往下走，于是"八进制写错"变成"未知键"。 */
        {
            const int lr = svc_parse_log_key(k, v, s, cfg, idx, plus, fname, lineno,
                                             err, errlen);
            if (lr < 0) return -EINVAL;
            if (lr > 0) goto next_line;
        }

        /* console 那组键先试。它们和其余键没有先后关系，单独一个函数 ——
         * 但必须在链外调用：放进 else-if 里，第一个不匹配的键就会把 cr
         * 留在上一次的值上，后面的键全部走错分支。 */
        {
            const int cr = svc_parse_console_key(k, v, s, fname, lineno, err, errlen);
            if (cr < 0) return -EINVAL;
            /* goto 而不是 continue：continue 会跳到 while 顶上，跳过循环
             * 末尾的 p = eol + 1，于是同一行被反复解析 —— 一个配了
             * runs-on-console 的服务会让 init 在解析阶段空转不返回。 */
            if (cr > 0) goto next_line;
        }

        if (!strcmp(k, "type")) {
            if (!strcmp(v, "process"))       s->type = ST_PROCESS;
            else if (!strcmp(v, "oneshot"))  s->type = ST_ONESHOT;
            else if (!strcmp(v, "internal")) s->type = ST_INTERNAL;
            else if (!strcmp(v, "bgprocess")) s->type = ST_BGPROCESS;
            else if (!strcmp(v, "scripted"))  s->type = ST_SCRIPTED;
            else if (!strcmp(v, "triggered")) s->type = ST_TRIGGERED;
            else {
                perr(err, errlen, fname, lineno, "type 只接受 process|oneshot|internal|bgprocess|scripted|triggered，得到 '%s'",
                         v);
                return -EINVAL;
            }
            ctx->have_type = 1;

        } else if (!strcmp(k, "command")) {
            int r = lex_split(v, cfg->args[idx], cfg->argv[idx], "command",
                               err, errlen, lineno);
            if (r < 0) return r;
            if (subst_argv(cfg->args[idx], CFG_MAX_ARGS, cfg->argv[idx], sarg, err, errlen, lineno) < 0)
                return -EINVAL;
            s->argv  = cfg->argv[idx];
            ctx->have_cmd = 1;

        } else if (!strcmp(k, "working-dir")) {
            /* 存进 cfg->workdir[idx]，让 s->working_dir 指向本表缓冲 ——
             * 指向 v 的话，下一行解析就把它改掉了。 */
            if (strlen(v) >= CFG_MAX_ARG_LEN) {
                perr(err, errlen, fname, lineno, "working-dir 太长");
                return -EINVAL;
            }
            memcpy(cfg->workdir[idx], v, strlen(v) + 1);
            s->working_dir = cfg->workdir[idx];

        } else if (!strcmp(k, "pid-file")) {
            if (strlen(v) >= CFG_MAX_ARG_LEN) {
                perr(err, errlen, fname, lineno, "pid-file 太长");
                return -EINVAL;
            }
            memcpy(cfg->pidfile[idx], v, strlen(v) + 1);
            s->pid_file = cfg->pidfile[idx];

        } else if (!strcmp(k, "chain-to")) {
            /* 全局只有一条：关机是整台机器的事，不是某个服务的事。
             * 写两处就报错，不然"到底 exec 哪个"要靠遍历顺序决定 —— 那是运气。 */
            if (cfg->chainto[0] != '\0') {
                perr(err, errlen, fname, lineno, "chain-to 只能有一个，已经在别处配置过");
                return -EINVAL;
            }
            if (strlen(v) >= CFG_MAX_ARG_LEN) {
                perr(err, errlen, fname, lineno, "chain-to 太长");
                return -EINVAL;
            }
            memcpy(cfg->chainto, v, strlen(v) + 1);
            s->chain_to = cfg->chainto;

        } else if (!strcmp(k, "socket-listen")) {
            if (strlen(v) >= CFG_MAX_ARG_LEN) {
                perr(err, errlen, fname, lineno, "socket-listen 太长");
                return -EINVAL;
            }
            /* AF_UNIX 的路径上限是 sun_path 的 108 字节，含结尾 0。
             * 到这里才报，比等 bind 时返回 ENAMETOOLONG 好：
             * 那时只知道"建不出来"，不知道是哪一行配置的。 */
            if (strlen(v) >= 108) {
                perr(err, errlen, fname, lineno,
                     "socket-listen 路径超过 107 字节（AF_UNIX 上限）");
                return -EINVAL;
            }
            memcpy(cfg->sockpath[idx], v, strlen(v) + 1);
            s->sock_path = cfg->sockpath[idx];

        } else if (!strcmp(k, "socket-permissions")) {
            char *end = NULL;
            const unsigned long m = strtoul(v, &end, 8);
            if (end == v || *end != '\0' || m > 07777) {
                perr(err, errlen, fname, lineno,
                     "socket-permissions 要是八进制权限，如 660");
                return -EINVAL;
            }
            s->sock_mode = (unsigned)m;

        } else if (!strcmp(k, "socket-uid") || !strcmp(k, "socket-gid")) {
            const int is_uid = !strcmp(k, "socket-uid");
            uid_t u = (uid_t)-1;
            gid_t g = (gid_t)-1;
            if (svc_lookup_id(v, is_uid, &u, &g) < 0) {
                perr(err, errlen, fname, lineno, "%s: 找不到 '%s'", k, v);
                return -EINVAL;
            }
            if (is_uid) {
                s->sock_uid = u;
                /* 只给用户不给组：socket 的组取这个用户的主组。
                 * 否则组会跟着 hinit 自己（通常是 root），
                 * 而"属主是服务用户、组是 root"几乎从来不是想要的。 */
                if (s->sock_gid == (gid_t)-1) s->sock_gid = g;
            } else {
                s->sock_gid = g;
            }

        } else if (!strcmp(k, "term-signal")) {
            /* dinit 写的是不带 SIG 前缀的名字（`term-signal = HUP`），而且有
             * `none`——"不发信号，让它自己想怎么退"。hinit 的配置一直写
             * SIGTERM，dinit 的写 TERM，两种都收：一个键的两种拼法不该
             * 变成迁移路上的第一块石头。
             * 名字而不是编号的旧理由仍然成立：SIGRTMIN+3 这类编号在不同
             * 内核/线程模型下不一致。 */
            static const struct { const char *n; int v; } tab[] = {
                { "TERM", SIGTERM }, { "INT",  SIGINT  },
                { "QUIT", SIGQUIT }, { "HUP",  SIGHUP  },
                { "USR1", SIGUSR1 }, { "USR2", SIGUSR2 },
                { "KILL", SIGKILL },
            };
            if (!strcmp(v, "none")) {
                s->term_sig = -1;           /* -1 = 不发信号，见 pilot.c */
            } else {
                const char *nm = (v[0] == 'S' && v[1] == 'I' && v[2] == 'G') ? v + 3 : v;
                int got = 0;
                for (size_t t = 0; t < sizeof tab / sizeof tab[0]; t++)
                    if (!strcmp(nm, tab[t].n)) { s->term_sig = tab[t].v; got = 1; break; }
                if (!got) {
                    perr(err, errlen, fname, lineno, "term-signal 不认识 '%.64s'", v);
                    return -EINVAL;
                }
            }

        } else if (!strcmp(k, "env-file")) {
            /* 一行一个 KEY=VALUE；# 开头整行注释；空行跳过。
             * 不做 $VAR 展开、不做引号 —— 环境文件不是脚本。
             * 路径相对 conf 所在目录，和 @include 一致。 */
            char path[CFG_MAX_ARG_LEN * 2];
            const size_t evl = strlen(v);
            const size_t edl = dir ? strlen(dir) : 0;
            /* 手工拼而不是 snprintf("%s/%s")：拼起来超长要报错，静默截断会
             * 让我们去读一个"看起来存在"的错路径，报出来的错还指向别处。 */
            if (evl >= sizeof path || evl + 1 + edl >= sizeof path) {
                perr(err, errlen, fname, lineno, "env-file 路径太长（上限 %zu 字节）",
                     sizeof path - 1);
                return -EINVAL;
            }
            if (v[0] == '/') memcpy(path, v, evl + 1);
            else if (dir) {
                /* NOLINT(bugprone-not-null-terminated-result)：这一行不写
                 * '\0' 是有意的 —— 下一行补分隔符，再下一行的 memcpy 带
                 * evl+1ï¼'\0' 在那里。分三步写是为了不依赖 snprintf 的
                 * 截断行为（那才是真会静默出错的地方）。 */
                memcpy(path, dir, edl);          // NOLINT
                path[edl] = '/';
                memcpy(path + edl + 1, v, evl + 1);
            } else {
                perr(err, errlen, fname, lineno, "env-file 需要绝对路径或目录上下文");
                return -EINVAL;
            }

            char buf[CFG_MAX_FILE];
            int nr = prim_read_file(path, buf, sizeof buf - 1);
            if (nr < 0) {
                perr(err, errlen, fname, lineno, "env-file 读不到 %s: %s",
                     path, strerror(-nr));
                return -EINVAL;
            }
            buf[nr] = '\0';

            char *eln = buf;
            while (eln && *eln) {
                char *enl = strchr(eln, '\n');
                if (enl) *enl = '\0';

                char *t = eln;
                while (*t == ' ' || *t == '\t') t++;
                if (*t && *t != '#') {
                    char *eqp = strchr(t, '=');
                    if (!eqp || eqp == t) {
                        perr(err, errlen, fname, lineno, "env-file 里不是 KEY=VALUE：'%s'", t);
                        return -EINVAL;
                    }
                    /* 尾随空白去掉，值里的空格保留 */
                    char *end = enl ? enl : t + strlen(t);
                    while (end > eqp + 1 && (end[-1] == ' ' || end[-1] == '\t')) end--;

                    if (ctx->nenv >= CFG_MAX_ENV) {
                        perr(err, errlen, fname, lineno,
                             "环境变量超过 %d 条（env + env-file 合计）", CFG_MAX_ENV);
                        return -EINVAL;
                    }
                    size_t kl = (size_t)(eqp - t);
                    if (kl >= CFG_MAX_ARG_LEN) {
                        perr(err, errlen, fname, lineno, "env-file 的键太长");
                        return -EINVAL;
                    }
                    size_t vl = (size_t)(end - eqp - 1);
                    if (kl + 1 + vl >= CFG_MAX_ARG_LEN) {
                        perr(err, errlen, fname, lineno, "env-file 的值太长");
                        return -EINVAL;
                    }
                    memcpy(cfg->envstr[idx][ctx->nenv], t, kl);
                    cfg->envstr[idx][ctx->nenv][kl] = '=';
                    memcpy(cfg->envstr[idx][ctx->nenv] + kl + 1, eqp + 1, vl);
                    cfg->envstr[idx][ctx->nenv][kl + 1 + vl] = '\0';
                    ctx->nenv++;
                }

                eln = enl ? enl + 1 : NULL;
            }

        } else if (!strcmp(k, "pids-limit")) {
            /* 限额只在 cgroup 存在时有效。没有笼子就限不住"这个服务的全部后代"，
             * 那就不该假装限住了 —— 启动时 warn 一次，status 里不带这一位。 */
            char *end = NULL;
            errno = 0;
            unsigned long v2 = strtoul(v, &end, 10);
            if (errno || !end || *end || v2 == 0) {
                perr(err, errlen, fname, lineno, "pids-limit 要正整数，得到 '%s'", v);
                return -EINVAL;
            }
            s->pids_limit = v2;

        } else if (!strcmp(k, "cpus")) {
            char *end = NULL;
            errno = 0;
            double c2 = strtod(v, &end);
            if (errno || !end || *end || c2 <= 0) {
                perr(err, errlen, fname, lineno, "cpus 要正数（0.5 = 半核），得到 '%s'", v);
                return -EINVAL;
            }
            s->cpus = c2;

        } else if (!strcmp(k, "stop-command")) {
            /* dinit 允许 process / bgprocess / scripted 三种。前两种里它
             * 是"用这个命令停服务"（不给服务进程发信号），scripted 里是
             * 停完后跑的清理脚本。internal/oneshot 写了没有执行者 ——
             * 一个永远不会跑的配置行比一个不存在的配置行更该报错。 */
            if (s->type != ST_SCRIPTED && s->type != ST_PROCESS &&
                s->type != ST_BGPROCESS) {
                perr(err, errlen, fname, lineno,
                     "stop-command 只对 process / bgprocess / scripted 有效"
                     "（当前 type 不是这三种）");
                return -EINVAL;
            }
            if (lex_split(v, cfg->stop_args[idx], cfg->stop_argv[idx], "stop-command",
                          err, errlen, lineno) < 0)
                return -EINVAL;
            if (subst_argv(cfg->stop_args[idx], CFG_MAX_ARGS, cfg->stop_argv[idx], sarg,
                           err, errlen, lineno) < 0)
                return -EINVAL;
            s->stop_argv = cfg->stop_argv[idx];
            ctx->have_stop_cmd = 1;

        } else if (!strcmp(k, "run-as")) {
            /* user[:group]。名字查 /etc/passwd，纯数字直接当 uid。
             * 组不写就用用户的主组 —— 不写组却留着 root 组，是降权最常见的漏。 */
            char usr[CFG_MAX_ARG_LEN];
            const char *grp = NULL;
            const char *colon = strchr(v, ':');
            size_t ulen = colon ? (size_t)(colon - v) : strlen(v);
            /* 上限取两者中小的那个：run_user 要能完整装下这个名字，
             * 否则 initgroups 拿到的是一个被截断的用户。 */
            if (ulen == 0 || ulen >= sizeof usr || ulen >= sizeof s->run_user) {
                perr(err, errlen, fname, lineno, "run-as 格式：user[:group]");
                return -EINVAL;
            }
            memcpy(usr, v, ulen);
            usr[ulen] = '\0';
            if (colon && colon[1]) grp = colon + 1;

            uid_t uid;
            gid_t gid;
            char *end = NULL;
            const long un = strtol(usr, &end, 10);
            if (end && *end == '\0' && un >= 0) {
                uid = (uid_t)un;
                gid = (gid_t)-1;
            } else {
                if (lookup_user(usr, &uid, &gid) < 0) {
                    perr(err, errlen, fname, lineno, "run-as 在 /etc/passwd 里找不到 '%s'", usr);
                    return -EINVAL;
                }
            }

            if (grp) {
                char *ge = NULL;
                const long gn = strtol(grp, &ge, 10);
                if (ge && *ge == '\0' && gn >= 0) {
                    gid = (gid_t)gn;
                } else {
                    if (lookup_group(grp, &gid) < 0) {
                        perr(err, errlen, fname, lineno, "run-as 在 /etc/group 里找不到 '%s'", grp);
                        return -EINVAL;
                    }
                }
            }
            s->run_uid = uid;
            s->run_gid = gid;
            /* 纯数字的 uid 没有名字可查，留空 —— 那种情况本来就不该
             * 去猜附加组。 */
            if (!(end && *end == '\0' && un >= 0)) {
                memcpy(s->run_user, usr, ulen + 1);
            } else {
                s->run_user[0] = '\0';
            }

        } else if (!strcmp(k, "nice")) {
            char *end = NULL;
            long n = strtol(v, &end, 10);
            if (!end || *end != '\0') {
                perr(err, errlen, fname, lineno, "nice 不是整数 '%s'", v);
                return -EINVAL;
            }
            /* dinit 的做法是钳制到系统范围、不报错（"when the given value is
             * out of range for the operating system, it will be clamped"）。
             * 报错会拒掉一份本来能跑的配置，而钳制的结果服务也确实跑起来了 ——
             * 只是优先级和作者写的不完全一样。 */
            if (n < -20) n = -20;
            if (n > 19)  n = 19;
            s->nice = (int)n;

        } else if (!strcmp(k, "oom-adj") || !strcmp(k, "oom-score-adj")) {
            char *end = NULL;
            const long n = strtol(v, &end, 10);
            if (!end || *end != '\0' || n < -1000 || n > 1000) {
                perr(err, errlen, fname, lineno, "oom-adj 要在 -1000..1000 之间，得到 '%s'", v);
                return -EINVAL;
            }
            s->oom_adj = (int)n;

        } else if (!strcmp(k, "rlimit-nofile")) {
            /* 以前这里是 svc_parse_rlim 的 43 行副本：同一个 "soft[:hard]" 有两份
             * 实现，于是 "100:" 在 nofile 上被当成 100、在 core 上报错。
             * 合并之后只有一个判据，顺带把 svcdef.c 腾出空间给 options。 */
            long rl[2] = { -1, -1 };
            if (svc_parse_rlim(v, k, rl, fname, lineno, err, errlen) < 0)
                return -EINVAL;
            s->nofile_soft = rl[0];
            s->nofile_hard = rl[1];

        } else if (!strcmp(k, "rlimit-core")) {
            if (svc_parse_rlim(v, k, s->rl_core, fname, lineno, err, errlen) < 0)
                return -EINVAL;
        } else if (!strcmp(k, "rlimit-data")) {
            if (svc_parse_rlim(v, k, s->rl_data, fname, lineno, err, errlen) < 0)
                return -EINVAL;
        } else if (!strcmp(k, "rlimit-addrspace")) {
            if (svc_parse_rlim(v, k, s->rl_addr, fname, lineno, err, errlen) < 0)
                return -EINVAL;

        } else if (!strcmp(k, "no-new-privs") || !strcmp(k, "signal-process-only") ||
                   !strcmp(k, "start-interruptible") || !strcmp(k, "skippable")) {
            /* 四个无值键：裸写 = 打开，写 no/false 能明确关掉。
             * signal-process-only 是"任何时候发信号都只发主进程"，不只是停止。 */
            const int b = svc_bool(v, k, fname, lineno, err, errlen);
            if (b < 0) return -EINVAL;
            if (!strcmp(k, "no-new-privs"))               s->no_new_privs  = b;
            else if (!strcmp(k, "signal-process-only"))   s->sig_proc_only = b;
            else if (!strcmp(k, "start-interruptible"))   s->start_intr    = b;
            else                                          s->skippable     = b;

        } else if (!strcmp(k, "load-options")) {
            if (svc_parse_load_options(v, s, fname, lineno, err, errlen) < 0)
                return -EINVAL;

        } else if (!strcmp(k, "failure-conditions")) {
            if (svc_parse_fail_cond(v, &s->fail_cond, fname, lineno, err, errlen) < 0)
                return -EINVAL;

        } else if (!strcmp(k, "options")) {
            /* dinit 把 several 行为塞进这一个键：options = runs-on-console 之类。
             * 不认它的话，几乎每份 dinit 服务文件都会在 hinit 里报"未知键"。 */
            if (svc_apply_options(s, v, fname, lineno, err, errlen) < 0)
                return -EINVAL;

        } else if (!strcmp(k, "ioprio")) {
            if (svc_parse_ioprio(v, k, &s->ioprio, fname, lineno, err, errlen) < 0)
                return -EINVAL;

        } else if (!strcmp(k, "capabilities")) {
            /* IAB 记法，见 capabilities(7)。`+=` 是真的追加，`=` 是覆盖 ——
             * dinit 口径：从那边抄来的多行配置都按追加算的话，权限会多一圈。 */
            if (caps_parse(v, &s->caps, plus, err, errlen) < 0) return -EINVAL;
        } else if (!strcmp(k, "securebits") || !strcmp(k, "secure-bits")) {
            /* dinit manpage 两处写法都出现：属性头写 securebits，`+=` 那条写
             * secure-bits。同一份文档两种拼法，认它就完了。 */
            if (secbits_parse(v, &s->secbits, plus, err, errlen) < 0) return -EINVAL;
        } else if (!strcmp(k, "run-in-cgroup")) {
            /* 共享笼子的名字，只允许 cgroup 名字符。
             * 带 '/' 就是路径了 —— 那等于让配置决定写到哪个层级，
             * 而 cgroup 的层级是"谁建的谁负责"，不该由服务配置越权。 */
            const size_t ln = strlen(v);
            if (ln == 0 || ln >= sizeof s->cg_name ||
                strspn(v, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.:-") != ln ||
                strstr(v, "..")) {
                perr(err, errlen, fname, lineno,
                     "run-in-cgroup 的名字只能用字母数字和 _.:-，得到 '%s'", v);
                return -EINVAL;
            }
            if (strlen(v) >= sizeof s->cg_name) {
                perr(err, errlen, fname, lineno, "run-in-cgroup 的名字超过 %zu 字节",
                     sizeof s->cg_name - 1);
                return -EINVAL;
            }
            memcpy(s->cg_name, v, strlen(v) + 1);

        } else if (!strcmp(k, "ready-notification")) {
            /* pipefd:N | pipevar:NAME。dinit 用管道，不是 sd_notify 的
             * unix socket —— 没有协议、没有 fd 传递，服务写一个字节就算数。
             * 正因为这么简单，"就绪前不能算起来"才完全落在状态机上，
             * 而不是落在某个守护库的实现里。 */
            if (!strncmp(v, "pipefd:", 7)) {
                char *e5 = NULL;
                const long fd = strtol(v + 7, &e5, 10);
                /* 0/1/2 是标准流：服务往"就绪管道"里写的那一个字节
                 * 会变成它的 stdout，或者反过来把日志写成就绪信号。 */
                if (!e5 || *e5 != '\0' || fd < 3 || fd > 1023) {
                    perr(err, errlen, fname, lineno,
                         "ready-notification 的 fd 要 3..1023，得到 '%s'", v);
                    return -EINVAL;
                }
                s->ready_kind = READY_FD;
                s->ready_fd   = (int)fd;
            } else if (!strncmp(v, "pipevar:", 8)) {
                const char *nm = v + 8;
                if (!*nm || strlen(nm) >= sizeof s->ready_env || strchr(nm, '=')) {
                    perr(err, errlen, fname, lineno,
                         "ready-notification 的变量名非法 '%s'", nm);
                    return -EINVAL;
                }
                s->ready_kind = READY_ENV;
                (void)snprintf(s->ready_env, sizeof s->ready_env, "%s", nm);
            } else {
                perr(err, errlen, fname, lineno,
                     "ready-notification 只接受 pipefd:N | pipevar:NAME，得到 '%.64s'", v);
                return -EINVAL;
            }

        } else if (!strcmp(k, "smooth-recovery")) {
            if (!strcmp(v, "yes") || !strcmp(v, "true"))       s->smooth = 1;
            else if (!strcmp(v, "no") || !strcmp(v, "false"))  s->smooth = 0;
            else {
                perr(err, errlen, fname, lineno,
                     "smooth-recovery 只接受 yes/true/no/false");
                return -EINVAL;
            }

        } else if (!strcmp(k, "restart")) {
            /* dinit 的取值是 yes|true|on-failure|no|false，hinit 自己的是
             * never|on-fail|always —— 两套零交集。一个键的两种拼法，
             * 迁 dinit 配置时第一行就会撞上，所以两套都认。 */
            if (!strcmp(v, "never") || !strcmp(v, "no") || !strcmp(v, "false"))
                s->restart = RS_NEVER;
            else if (!strcmp(v, "on-fail") || !strcmp(v, "on-failure"))
                s->restart = RS_ON_FAIL;
            else if (!strcmp(v, "always") || !strcmp(v, "yes") || !strcmp(v, "true"))
                s->restart = RS_ALWAYS;
            else {
                perr(err, errlen, fname, lineno,
                     "restart 只接受 never|no|false|on-fail|on-failure|always|yes|true，得到 '%s'",
                     v);
                return -EINVAL;
            }

        } else if (!strcmp(k, "restart-delay")) {
            unsigned long long n;
            if (lex_duration(v, &n) < 0) {
                perr(err, errlen, fname, lineno, "restart-delay 不是时长 '%s'", v);
                return -EINVAL;
            }
            s->restart_delay_ms = n;

        } else if (!strcmp(k, "restart-max") || !strcmp(k, "restart-limit-count")) {
            unsigned long long n;
            if (lex_u64(v, &n) < 0 || n > 0xffffffffULL) {
                perr(err, errlen, fname, lineno, "restart-max 超范围 '%s'", v);
                return -EINVAL;
            }
            s->restart_max = (unsigned)n;

        } else if (!strcmp(k, "restart-limit-interval")) {
            unsigned long long n;
            if (lex_duration(v, &n) < 0 || n > 3600000ULL) {
                perr(err, errlen, fname, lineno,
                     "restart-limit-interval 超范围 '%s'（0–3600 秒）", v);
                return -EINVAL;
            }
            s->restart_window_ms = n;

        } else if (!strcmp(k, "stop-timeout")) {
            unsigned long long n;
            if (lex_duration(v, &n) < 0 || n > 3600000ULL) {
                perr(err, errlen, fname, lineno, "stop-timeout 超范围 '%s'（0–3600 秒）",
                         v);
                return -EINVAL;
            }
            s->stop_timeout_ms = n;

        } else if (!strcmp(k, "start-timeout")) {
            unsigned long long n;
            if (lex_duration(v, &n) < 0 || n > 3600000ULL) {
                perr(err, errlen, fname, lineno, "start-timeout 超范围 '%s'（0–3600 秒）",
                         v);
                return -EINVAL;
            }
            s->start_timeout_ms = n;

        } else if (!strcmp(k, "stdout")) {
            if (!strcmp(v, "journal"))      s->out_mode = OUT_JOURNAL;
            else if (!strcmp(v, "inherit")) s->out_mode = OUT_INHERIT;
            else if (!strcmp(v, "discard")) s->out_mode = OUT_DISCARD;
            else {
                perr(err, errlen, fname, lineno, "stdout 只接受 journal|inherit|discard，得到 '%s'",
                         v);
                return -EINVAL;
            }

        } else if (!strcmp(k, "depends-on.d") || !strcmp(k, "waits-for.d") ||
                   !strcmp(k, "depends-ms.d")) {
            /* 目录依赖（对齐 dinit）：值是目录，里面每个文件名算一条依赖。
             * 用途是包管理钩子 —— 装包时丢一个空文件进去，不必改主配置；
             * 对应的服务不用了就把文件删掉，配置本身一直不用动。 */
            /* 槽号就是"哪种依赖"，直接由键名决定，不靠顺序猜 */
            const int slot = !strcmp(k, "depends-on.d") ? 0 :
                             !strcmp(k, "waits-for.d")  ? 1 : 2;
            if (v[0] == '\0') {
                perr(err, errlen, fname, lineno, "%s 为空", k);
                return -EINVAL;
            }
            if (strlen(v) >= CFG_MAX_NAME) {
                perr(err, errlen, fname, lineno, "%s 路径超过 %d 字节",
                         k, CFG_MAX_NAME - 1);
                return -EINVAL;
            }
            if (ctx->have_dd[slot]) {
                perr(err, errlen, fname, lineno, "重复的 %s", k);
                return -EINVAL;
            }
            ctx->have_dd[slot] = 1;
            memcpy(cfg->depdir[idx][slot], v, strlen(v) + 1);
            if (cfg->ndepdir[idx] < slot + 1)
                cfg->ndepdir[idx] = slot + 1;

        } else if (!strcmp(k, "env")) {
            /* 和 command 共用一套分词，于是 env = MSG="hello world" 能写：
             * 环境变量的值里带空格是常态（JAVA_OPTS 之类），
             * 不让人写就得逼着绕脚本。
             * 仍然不解析 $VAR：展开的语义（何时展开、用谁的环境）是另一套东西。 */
            char  st[CFG_MAX_ENV][CFG_MAX_ARG_LEN];
            char *tv[CFG_MAX_ENV + 1];

            if (lex_split(v, st, tv, "env", err, errlen, lineno) < 0)
                return -EINVAL;

            for (int i = 0; tv[i]; i++) {
                const char *tok = tv[i];
                const char *eqp = strchr(tok, '=');
                if (!eqp || eqp == tok) {
                    perr(err, errlen, fname, lineno, "env 项必须是 KEY=VALUE，得到 '%s'", tok);
                    return -EINVAL;
                }
                /* 首字符不能是数字：POSIX 里 shell 无法把 1BAD 当名字处理，
                 * 放过去的话服务会拿到一个自己读不到的环境变量。 */
                if (!((tok[0] >= 'A' && tok[0] <= 'Z') ||
                      (tok[0] >= 'a' && tok[0] <= 'z') || tok[0] == '_')) {
                    perr(err, errlen, fname, lineno, "env 名不能以 '%c' 开头：'%.*s'",
                             tok[0], (int)(eqp - tok), tok);
                    return -EINVAL;
                }
                for (const char *z = tok; z < eqp; z++)
                    if (!((*z >= 'A' && *z <= 'Z') || (*z >= 'a' && *z <= 'z') ||
                          (*z >= '0' && *z <= '9') || *z == '_')) {
                        perr(err, errlen, fname, lineno, "env 名只允许 [A-Za-z0-9_]：'%.*s'",
                                 (int)(eqp - tok), tok);
                        return -EINVAL;
                    }
                if (ctx->nenv >= CFG_MAX_ENV) {
                    perr(err, errlen, fname, lineno, "env 超过 %d 项", CFG_MAX_ENV);
                    return -EINVAL;
                }
                const size_t tl = strlen(tok);
                memcpy(cfg->envstr[idx][ctx->nenv], tok, tl);
                cfg->envstr[idx][ctx->nenv][tl] = '\0';
                ctx->nenv++;
            }

        } else if (!strcmp(k, "after") || !strcmp(k, "before") ||
                   !strcmp(k, "depends-on") || !strcmp(k, "waits-for") ||
                   !strcmp(k, "depends-ms") || !strcmp(k, "depends-soft") ||
                   !strcmp(k, "prepared-by")) {
            if (parse_deps(cfg, idx, s, k, v, fname, lineno, err, errlen) < 0)
                return -EINVAL;

        } else {
            /* 显式拒绝，不静默忽略 —— 见 config.h 顶部注释 */
            perr(err, errlen, fname, lineno, "未知键 '%s'", k);
            return -EINVAL;
        }

        if (!eol) break;
    next_line:
        p = eol + 1;
    }

    (void)ctx->nenv;
    if (svc_prepare_load_env(cfg, idx, err, errlen) < 0) return -EINVAL;
    cfg_build_envp(cfg, idx);

    /* 完整性只在顶层判。@include 进来的是片段 —— 一个只写
     * "stdout = inherit" 的公共文件是合法的、也是有用的写法，
     * 它凭什么非得自己带 type 和 command。 */
    if (depth > 0) return 0;
    if (!ctx->have_type) { snprintf(err, errlen, "缺 type"); return -EINVAL; }
    /* internal 没有进程，自然没有 command。别的类型缺了就是死配置：
     * 一个永远起不来的服务比一个不存在的服务更难查。 */
    if (!ctx->have_cmd && s->type != ST_INTERNAL && s->type != ST_TRIGGERED) {
        snprintf(err, errlen, "缺 command");
        return -EINVAL;
    }
    /* triggered 没有进程可跑：dinit 的 triggered_service 的 bring_up()
     * 只做一件事 —— 被 trigger 过就把自己标成就绪。 */
    if (ctx->have_cmd && s->type == ST_TRIGGERED) {
        snprintf(err, errlen, "triggered 服务不执行命令，去掉 command");
        return -EINVAL;
    }
    (void)ctx->have_stop_cmd;
    /* 反过来：internal 写了 command 是误解了它的语义，要说出来 */
    if (ctx->have_cmd && s->type == ST_INTERNAL) {
        snprintf(err, errlen, "internal 服务不执行命令，去掉 command");
        return -EINVAL;
    }
    return 0;
}

/* 内联解析：没有文件名、没有目录，@include 会被拒绝。
 * 存在的意义是让 test_config 能直接喂字符串，不必造目录。 */
int cfg_parse(config_t *cfg, int idx, const char *name, const char *body,
              char *err, size_t errlen)
{
    parse_ctx_t ctx = { 0 };
    return parse_body(cfg, idx, name, body, NULL, NULL, 0, &ctx, err, errlen);
}

int cfg_load_dir(config_t *cfg, const char *dir, char *err, size_t errlen)
{
    cfg->n     = 0;
    cfg->nwarn = 0;

    DIR *d = opendir(dir);
    if (!d) {
        if (errno == ENOENT)
            return 0;                    /* 没有配置目录 = 没有服务，交给调用方回退 */
        snprintf(err, errlen, "打开 %s 失败: %s", dir, strerror(errno));
        return -errno;
    }

    /* 单线程 PID 1，不重入；8KB 放静态区，不压栈 */
    static char body[CFG_MAX_FILE];

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        size_t l = strlen(de->d_name);
        if (l <= 5 || strcmp(de->d_name + l - 5, ".conf") != 0)
            continue;

        if (cfg->n >= CFG_MAX_SERVICES) {
            snprintf(err, errlen, "服务数超过 %d", CFG_MAX_SERVICES);
            closedir(d);
            return -EINVAL;
        }

        char path[512];
        snprintf(path, sizeof path, "%s/%s", dir, de->d_name);

        int r = prim_read_file(path, body, sizeof body);
        if (r < 0) {
            snprintf(err, errlen, "读 %s 失败: %s", de->d_name, strerror(-r));
            closedir(d);
            return r;
        }

        size_t nl = l - 5;
        if (nl >= CFG_MAX_NAME) {
            snprintf(err, errlen, "文件名超过 %d 字节: %s", CFG_MAX_NAME - 1, de->d_name);
            closedir(d);
            return -EINVAL;
        }
        char nm[CFG_MAX_NAME];
        memcpy(nm, de->d_name, nl);
        nm[nl] = '\0';

        /* 走 parse_body 而不是 cfg_parse：这里要的是"文件名 + 目录"，
         * 有了它 @include 才解析得动，错误才说得清是哪个文件的第几行。 */
        parse_ctx_t ctx = { 0 };
        char e2[256];
        if (parse_body(cfg, cfg->n, nm, body, de->d_name, dir, 0, &ctx,
                       e2, sizeof e2) < 0) {
            snprintf(err, errlen, "%s", e2);
            closedir(d);
            return -EINVAL;
        }
        cfg_load_dep_dirs(cfg, cfg->n, dir);
        cfg->n++;
    }

    closedir(d);

    if (cfg->n > 0) {
        char re[256];
        if (cfg_resolve(cfg, re, sizeof re) < 0) {
            snprintf(err, errlen, "%s", re);
            return -EINVAL;
        }
    }

    /* 跨键校验必须放在这里：type 和 console 键谁先写是不定的，
     * 解析到 console 那一行时 type 可能还没读到。 */
    if (cfg->n > 0 && svc_check_console(cfg, err, errlen) < 0) return -EINVAL;
    /* 放在最后：log-type 和 consumer-of 谁先写不定，和 console 三键同一个理由。 */
    if (cfg->n > 0 && log_check_cfg(cfg, err, errlen) < 0) return -EINVAL;
    return 0;
}
