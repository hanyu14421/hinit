#include "svc/svccon.h"
#include "svc/svclex.h"

#include <errno.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>

int svc_parse_console_key(const char *k, const char *v, service_t *s,
                          const char *fname, int lineno, char *err, size_t errlen)
{
    (void)v;

    if (!strcmp(k, "runs-on-console") || !strcmp(k, "starts-on-console") ||
        !strcmp(k, "shares-console")) {
        /* 三个互斥。dinit 的写法是"设了就清掉另外两个"，这里照做：
         * 两行都写时后写的赢，而不是留下一个两种模式同时打开的服务。 */
        s->console_mode = !strcmp(k, "runs-on-console")   ? CON_RUNS
                        : !strcmp(k, "starts-on-console") ? CON_STARTS
                                                          : CON_SHARES;
        return 1;
    }

    if (!strcmp(k, "unmask-intr")) {
        /* dinit 默认给 console 服务屏蔽 SIGINT，这个键取消屏蔽。
         * hinit 从不屏蔽（spawn 时全复位成 SIG_DFL），没有"取消"可做 ——
         * 认它不做事，两边行为本来就一样。 */
        return 1;
    }

    if (!strcmp(k, "starts-rwfs")) {
        /* dinit 里这个键是给 dinit 的信号："根文件系统可写了，去建控制
         * socket"。hinit 的控制面在启动时就建（建不成只留一行日志），
         * 时点本来就对 —— 认它不做事。 */
        return 1;
    }

    if (!strcmp(k, "inittab-id") || !strcmp(k, "inittab-line")) {
        /* 唯一的用途是往 utmp 写登录记录。hinit 不写：glibc 的 utmp
         * 在 musl 下没有，静态构建还要拖一整套 NSS。认了却不写等于宣称
         * 一件没做的事 —— 明确拒绝，同 log-type = pipe。 */
        perr(err, errlen, fname, lineno,
             "%s 需要写 utmp，hinit 不做这件事（不是没实现，是决定不做）", k);
        return -1;
    }

    return 0;
}

int svc_check_console(const config_t *cfg, char *err, size_t errlen)
{
    for (int i = 0; i < cfg->n; i++) {
        const service_t *s = &cfg->svcs[i];
        /* starts-on-console 的"释放"发生在启动完成那一刻。process 型的
         * 启动完成就是 exec，也就是说拿到手的瞬间就该还回去 —— 这个键
         * 在 process 上没有任何可观察的语义，配了只能是写错了。 */
        if (s->console_mode == CON_STARTS && s->type != ST_BGPROCESS &&
            s->type != ST_SCRIPTED) {
            snprintf(err, errlen,
                     "%s: starts-on-console 只对 bgprocess/scripted 有意义"
                     "（process 的启动完成就是 exec，释放的时刻等于没持有）",
                     s->name);
            return -EINVAL;
        }
        /* 有 console 键而没有控制台：应该在这里炸，而不是让服务在服务表里
         * 静静躺着显示 down / desired up。上一轮就是在真机上撞到这个 ——
         * 日志一行没有，看上去像 init 卡住了。 */
        if (s->console_mode != CON_NONE && access("/dev/console", R_OK | W_OK) < 0) {
            snprintf(err, errlen,
                     "%s: 配了 console 键，但 /dev/console 打不开（%s）。"
                     "没有控制台就没有「独占控制台」这件事，不假装能跑",
                     s->name, strerror(errno));
            return -EINVAL;
        }
    }
    return 0;
}

/* dinit 的 `options = a b c`：一个键、值是空格分隔的选项名。
 *
 * 放在这里而不是 svclim（纯值层）的原因：一半选项落地到 console 状态，
 * 另一半（隔离类）是既是 svc 结构上的标志又是本层的语义，分两处处理会
 * 让"哪些选项认、哪些不认"散在两个文件里。
 *
 * 加法语义：dinit manpage 说 options 属 set additively，多行累加，
 * 所以这里只置位、不清零。 */
int svc_apply_options(struct service *s, const char *v, const char *fname, int lineno,
                      char *err, size_t errlen)
{
    char buf[256];
    if (strlen(v) >= sizeof buf) {
        perr(err, errlen, fname, lineno, "options 太长（上限 %zu）", sizeof buf - 1);
        return -EINVAL;
    }
    memcpy(buf, v, strlen(v) + 1);

    char *save = NULL;
    int nseen = 0;
    for (char *w = strtok_r(buf, " \t", &save); w; w = strtok_r(NULL, " \t", &save)) {
        nseen++;
        if (!strcmp(w, "no-new-privs"))              s->no_new_privs = 1;
        else if (!strcmp(w, "signal-process-only"))  s->sig_proc_only = 1;
        else if (!strcmp(w, "skippable"))            s->skippable     = 1;
        else if (!strcmp(w, "start-interruptible"))  s->start_intr    = 1;
        else if (svc_parse_console_key(w, "", s, fname, lineno, err, errlen) == 1) {
            /* runs-on-console / starts-on-console / shares-console /
             * unmask-intr / starts-rwfs：console 那层已经实现，直接接过来。 */
        } else {
            /* always-chain / kill-all-on-stop / pass-cs-fd / starts-log：
             * hinit 明确不做，理由在 docs/dinit-compat.md。静默忽略等于让
             * 用户以为他要的行为已经生效。 */
            perr(err, errlen, fname, lineno,
                 "options 里的 '%s' hinit 不实现（理由见 docs/dinit-compat.md）", w);
            return -EINVAL;
        }
    }
    if (nseen == 0) {
        perr(err, errlen, fname, lineno, "options 是空的");
        return -EINVAL;
    }
    return 0;
}

/* dinit 的 failure-conditions：什么算"失败"。默认 process-fails（上游
 * DEFAULT_FAILURE_CONDITIONS，发行版编译出来的常态）。 */
int svc_parse_fail_cond(const char *v, fail_cond_t *out, const char *fname, int lineno,
                        char *err, size_t errlen)
{
    if (!strcmp(v, "none"))               { *out = FC_NONE;          return 0; }
    if (!strcmp(v, "process-fails"))      { *out = FC_PROCESS_FAILS; return 0; }
    if (!strcmp(v, "process-stops"))      { *out = FC_PROCESS_STOPS; return 0; }
    perr(err, errlen, fname, lineno,
         "failure-conditions 只接受 none|process-fails|process-stops，得到 '%s'", v);
    return -EINVAL;
}
