#include "svc/reload.h"
#include "svc/svclog.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

/* 运行时字段：reload 时一律不碰。判断标准是"这东西描述的是过去发生过的事，
 * 不是接下来该怎么做" —— pid、状态、重启计数、cgroup、日志管道都属于这类。 */
/* src 非 const：环形缓冲要搬所有权（搬完把源清空），不是复制。 */
static void keep_runtime(service_t *dst, service_t *src)
{
    /* 这两行是"恢复备份"，不是"转移状态"：值在这一刻之前就存在，
     * 不存在任何"从 A 变到 B"的语义。判据对 cur 的约束是"不许凭空造状态"。 */
    dst->cur              = src->cur;      /* waive:C14 恢复备份 */
    dst->desired          = src->desired;
    dst->fail             = src->fail;
    dst->pid              = src->pid;
    dst->status           = src->status;
    dst->restarts         = src->restarts;
    dst->next_ms          = src->next_ms;
    dst->probe_ms         = src->probe_ms;
    dst->done             = src->done;
    dst->settled          = src->settled;
    memcpy(dst->cg_path, src->cg_path, sizeof dst->cg_path);
    dst->cg_ok            = src->cg_ok;
    dst->cg_warned        = src->cg_warned;
    dst->pgid             = src->pgid;
    dst->start_deadline_ms = src->start_deadline_ms;
    dst->stop_deadline_ms  = src->stop_deadline_ms;
    dst->stop_cause        = src->stop_cause;
    dst->out_owner_pid     = src->out_owner_pid;
    dst->out_r             = src->out_r;
    dst->out_reg           = src->out_reg;
    dst->ready_r           = src->ready_r;
    dst->ready_reg         = src->ready_reg;
    memcpy(dst->out_buf, src->out_buf, sizeof dst->out_buf);
    dst->out_len           = src->out_len;

    /* 环形缓冲是 malloc 的，不指向 cfg 的存储，搬地址而不是复制 —— 复制会
     * 变成两块内存各存半份历史，源槽回收时把目标那份一起 free 掉。
     *
     * 但只在**两边都还是 buffer** 时才搬：log-type 改掉了还留着这份历史，
     * 改回来时一屏过期的日志会突然重现（catlog 看起来像"服务刚写过"）。
     * 模式变了就把旧的还掉，等于"换了个模式，历史从空开始"。 */
    if (dst->out_mode == OUT_BUFFER && src->out_mode == OUT_BUFFER) {
        dst->log_ring = src->log_ring;
        dst->log_cap  = src->log_cap;
        dst->log_used = src->log_used;
        dst->log_wpos = src->log_wpos;
        src->log_ring = NULL;
        src->log_cap  = src->log_used = src->log_wpos = 0;
    } else {
        log_ring_release(src);
    }
}

/* 同表内搬槽：把 src 的全套存储、配置、运行时搬到 dst，并把指针重新指向
 * 目标位置的存储。
 *
 * 为什么要重指：service_t 里的 name/argv/envp/dep_names 都是指向 cfg->names[i]
 * 这类数组的**内部指针**。memcpy 一个 service_t 只会把指针值复制过去，
 * 搬完它还指着老位置 —— 下一次写老位置就把两个服务串在一起了。
 * 这类错误不会在编译期暴露，只会在某个 reload 之后诡异地发作。 */
static void relink(config_t *cfg, int j)
{
    cfg->svcs[j].name = cfg->names[j];
    cfg->svcs[j].argv = cfg->argv[j];
    for (int k = 0; k < CFG_MAX_ARGS; k++)
        cfg->argv[j][k] = cfg->args[j][k];
    for (int k = 0; k < CFG_MAX_ARGS; k++)
        cfg->stop_argv[j][k] = cfg->stop_args[j][k];
    for (int k = 0; k < CFG_MAX_DEPS; k++)
        cfg->svcs[j].dep_names[k] = cfg->depstr[j][k];

    /* envp 必须重建：新鲜表里的指针指向新鲜表的缓冲，搬过来就悬空了。 */
    cfg_build_envp(cfg, j);
}

/* 可以从表里摘掉的槽：已经停下，且不留任何运行时残留。
 *
 * "停下"必须同时满足 desired==DOWN（配置里已经不要它了）、cur==DOWN（真停了）、
 * pid<=0（没有进程）、out_r<0 和 ready_r<0（两根管道都读完并关闭）。少一项就摘，会：
 *   - 摘掉一个还在停的服务 → 它的 SIGCHLD 找不到 service_t → 变孤儿
 *   - 摘掉一个管道没读完的 → 最后几行日志永远丢掉
 * desired==DOWN 这一条尤其关键：刚被本轮标 DOWN 的服务还没停，不能动。 */
static int reclaimable(const service_t *s)
{
    return s->desired == D_DOWN && s->cur == S_DOWN &&
           s->pid <= 0 && s->out_r < 0 && s->ready_r < 0 && s->out_owner_pid <= 0;
}

/* 把 fresh 第 i 个槽的**配置**搬进 cfg 第 j 个槽，存储和指针一起搬。
 * 只搬配置：运行时由调用方决定是保留（老服务）还是清零（新服务）。 */
static void move_config(config_t *cfg, int j, const config_t *fresh, int i)
{
    memcpy(cfg->names[j],  fresh->names[i],  CFG_MAX_NAME);
    memcpy(cfg->args[j],   fresh->args[i],   sizeof cfg->args[j]);
    memcpy(cfg->stop_args[j], fresh->stop_args[i], sizeof cfg->stop_args[j]);
    memcpy(cfg->envstr[j], fresh->envstr[i], sizeof cfg->envstr[j]);
    memcpy(cfg->depstr[j], fresh->depstr[i], sizeof cfg->depstr[j]);
    /* depdir 必须跟着搬：漏了它 reload 之后 .d 目录等于被删掉，
     * 而服务看起来一切正常（依赖已经展开进 ndeps 了，只是下次 reload 就没了）。 */
    memcpy(cfg->depdir[j], fresh->depdir[i], sizeof cfg->depdir[j]);
    cfg->ndepdir[j] = fresh->ndepdir[i];

    cfg->svcs[j] = fresh->svcs[i];
    relink(cfg, j);          /* 指针全部重新指向本表存储 + 重建 envp */
}

int svc_reload(config_t *cfg, const char *dir, reload_report_t *rep,
               char *err, size_t errlen)
{
    static config_t fresh;
    static config_t backup;

    reload_report_t r = { 0 };
    if (rep) *rep = r;

    memset(&fresh, 0, sizeof fresh);
    if (cfg_load_dir(&fresh, dir, err, errlen) < 0)
        return -EINVAL;

    /* 新表先整体 resolve：成环就整单拒绝，旧表一个字段都不动。
     * 这一步在合并之前做，是为了"失败时没什么可回滚的"。 */
    if (cfg_resolve(&fresh, err, errlen) < 0)
        return -EINVAL;

    backup = *cfg;                       /* 合并后 resolve 还可能失败，留一份 */

    const int old_n = cfg->n;
    unsigned char matched[CFG_MAX_SERVICES];
    memset(matched, 0, sizeof matched);

    for (int i = 0; i < fresh.n; i++) {
        int j = -1;
        for (int k = 0; k < old_n; k++)
            if (cfg->svcs[k].name && strcmp(cfg->svcs[k].name, fresh.svcs[i].name) == 0) {
                j = k;
                break;
            }

        const int is_new = (j < 0);
        if (is_new) {
            if (cfg->n >= CFG_MAX_SERVICES) {
                snprintf(err, errlen, "服务数超过 %d，reload 拒绝", CFG_MAX_SERVICES);
                *cfg = backup;
                return -EINVAL;
            }
            j = cfg->n++;
        } else {
            matched[j] = 1;
        }

        move_config(cfg, j, &fresh, i);

        if (is_new) {
            /* 新服务从全新运行时开始 —— move_config 已经把 fresh 的零值搬过来了。
             * desired 由这里给，等同"开机时它在配置里"。 */
            cfg->svcs[j].desired = D_UP;
            r.added++;
        } else {
            r.changed++;
            keep_runtime(&cfg->svcs[j], &backup.svcs[j]);
        }
    }

    /* 回收槽位：新表里没有、并且真停干净了的槽，从表里摘掉。
     *
     * 位置很关键 —— 必须在"标 removed"之前。这一轮刚被标 DOWN 的服务还没走完
     * 停止流程，绝不能在同一轮就摘：摘掉它的 service_t，接下来那个 SIGCHLD
     * 就找不到主了，进程变孤儿、日志丢尾巴。放前面之后，"够格被回收"的只剩
     * 上一轮及更早标过 DOWN 的槽。
     *
     * 另一个判据是"新表里没有"。少了它会误伤：手动 hinitctl stop 过的服务
     * desired 也是 DOWN，但配置里还在，下次 reload 该原样保留，不是摘掉。
     *
     * 为什么必须回收：表是定长 32，删掉的服务原先只标 DOWN 不删（见下面那段），
     * 于是反复增删会让 n 单调上涨，涨到 32 之后任何新增都拒绝 ——
     * 症状是"用久了就不能再装服务"，而且看不出和 reload 有关。
     *
     * 为什么在 resolve 之前：搬动会打乱 dep_idx（那是下标），必须让随后的
     * cfg_resolve 重填。 */
    int dst = 0;
    for (int k = 0; k < cfg->n; k++) {
        const char *nm = cfg->svcs[k].name;
        int gone = (nm != NULL);
        for (int i = 0; gone && i < fresh.n; i++)
            if (strcmp(fresh.svcs[i].name, nm) == 0) gone = 0;

        if (gone && reclaimable(&cfg->svcs[k])) {
            /* 槽被摘掉，环形缓冲跟着走。不像别的字段那样"进程退出就收"：
             * 长期跑 PID 1 的人 reload 是家常便饭，每次漏一份是累积泄漏。 */
            log_ring_release(&cfg->svcs[k]);
            continue;
        }

        if (dst != k) {
            memcpy(cfg->names[dst],     cfg->names[k],     CFG_MAX_NAME);
            memcpy(cfg->args[dst],      cfg->args[k],      sizeof cfg->args[dst]);
            memcpy(cfg->stop_args[dst], cfg->stop_args[k], sizeof cfg->stop_args[dst]);
            memcpy(cfg->envstr[dst],    cfg->envstr[k],    sizeof cfg->envstr[dst]);
            memcpy(cfg->depstr[dst],    cfg->depstr[k],    sizeof cfg->depstr[dst]);
            memcpy(cfg->depdir[dst],    cfg->depdir[k],    sizeof cfg->depdir[dst]);
            cfg->ndepdir[dst] = cfg->ndepdir[k];
            cfg->svcs[dst] = cfg->svcs[k];
            relink(cfg, dst);
        }
        dst++;
    }
    if (dst < cfg->n) {
        r.reclaimed = cfg->n - dst;
        memset(&cfg->svcs[dst], 0, sizeof cfg->svcs[dst] * (size_t)(cfg->n - dst));
        cfg->n = dst;
    }

    /* 旧表里有、新表里没有的：要它停，但不从表里删掉。
     * 和 systemd 一样 —— unit 文件删了，跑着的 unit 还在，得先停。 */
    for (int k = 0; k < cfg->n; k++) {
        int still = 0;
        for (int i = 0; i < fresh.n; i++)
            if (strcmp(fresh.svcs[i].name, cfg->svcs[k].name) == 0) { still = 1; break; }
        if (still) continue;
        cfg->svcs[k].desired = D_DOWN;
        r.removed++;
    }

    /* 合并后整表重解析：新表本身无环，但"删掉一个服务"可能让别人的
     * 依赖指向空 —— 那种情况这里会失败，回滚。 */
    char rerr[200] = "";
    if (cfg_resolve(cfg, rerr, sizeof rerr) < 0) {
        *cfg = backup;
        if (rep) *rep = (reload_report_t){ 0 };
        snprintf(err, errlen, "合并后依赖解析失败: %s", rerr);
        return -EINVAL;
    }
    if (rep) *rep = r;
    return 0;
}
