#include "svc/svcdef.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

/* 依赖图的静态部分：before 反向边、名字→下标、成环检测、拓扑重排。
 *
 * 从 svcdef.c 拆出来的唯一理由是 C6（单文件 ≤ 650 行），不是为了分层 ——
 * 它和解析器是同一个变更理由（"依赖关系怎么表达"），只是行数放不下。
 * 运行时那一半（哪些依赖拦启动、哪些连坐）在 svc/sched.c 里，
 * 那里才需要知道 reconcile 的存在。 */

/*
 * before 是反向边：A 写 "before = B"，真正要加的是"B 依赖 A"，类型 after。
 * 放在 resolve 之前做，于是排序、成环检测、运行期判断都只看 dep 列表，
 * 不需要在任何别处记着"还有一种叫 before 的东西"。
 *
 * 目标不存在就报错（和 depends-on 一致）。dinit 也是这个选择：
 * 依赖写错名字，最好是加载期就炸，而不是开机后少一个服务。
 */
static int dep_dfs(config_t *cfg, int i, unsigned char *color,
                   char *err, size_t errlen)
{
    color[i] = 1;
    for (int k = 0; k < cfg->svcs[i].ndeps; k++) {
        const int d = cfg->svcs[i].dep_idx[k];
        if (d < 0) continue;
        if (color[d] == 1) {
            snprintf(err, errlen, "依赖成环: %s -> %s",
                     cfg->svcs[i].name, cfg->svcs[d].name);
            return -EINVAL;
        }
        if (color[d] == 0 && dep_dfs(cfg, d, color, err, errlen) < 0)
            return -EINVAL;
    }
    color[i] = 2;
    return 0;
}
/* 依赖名带不带 .conf 都认。文件叫 app.conf，单位名是 app；
 * dinit 的单位名就是文件名。两种写法都该指向同一个东西 ——
 * 写错了不报错、依赖安安静静地不存在，是最难查的那种配置事故
 * （服务照样起来，只是起在了它依赖的东西之前）。 */
static bool name_eq(const char *a, const char *b)
{
    static const char suf[] = ".conf";
    const size_t sl = sizeof suf - 1;
    size_t la = strlen(a), lb = strlen(b);

    if (la > sl && strcmp(a + la - sl, suf) == 0) la -= sl;
    if (lb > sl && strcmp(b + lb - sl, suf) == 0) lb -= sl;
    return la == lb && memcmp(a, b, la) == 0;
}

static int link_before(config_t *cfg, char *err, size_t errlen)
{
    for (int i = 0; i < cfg->n; i++) {
        service_t *s = &cfg->svcs[i];
        for (int b = 0; b < s->nbef; b++) {
            const char *tname = s->bef_names[b];
            if (name_eq(s->name, tname)) {
                snprintf(err, errlen, "%s: before 自己", s->name);
                return -EINVAL;
            }
            int j = -1;
            for (int k = 0; k < cfg->n; k++)
                if (cfg->svcs[k].name && name_eq(cfg->svcs[k].name, tname)) {
                    j = k;
                    break;
                }
            if (j < 0) {
                snprintf(err, errlen, "%s: before 指向 '%s'，不存在", s->name, tname);
                return -EINVAL;
            }

            service_t *t = &cfg->svcs[j];
            int dup = 0;
            for (int k = 0; k < t->ndeps; k++)
                if (name_eq(t->dep_names[k], s->name)) { dup = 1; break; }
            if (dup) continue;          /* 已经依赖我了，重复的排序边没有意义 */

            if (t->ndeps >= CFG_MAX_DEPS) {
                snprintf(err, errlen, "%s: 依赖超过 %d 个（含 before 反向边）",
                         t->name, CFG_MAX_DEPS);
                return -EINVAL;
            }
            char *dst = cfg->depstr[j][t->ndeps];
            snprintf(dst, CFG_MAX_NAME, "%s", s->name);
            t->dep_names[t->ndeps] = dst;
            t->dep_kind [t->ndeps] = DT_AFTER;
            t->dep_idx  [t->ndeps] = -1;
            t->ndeps++;
        }
    }
    return 0;
}

/*
 * 拓扑重排：依赖排在被依赖者之前。
 *
 * 必须重排，不能只检测环。readdir 的顺序和配置里写的顺序都不可靠，
 * 而 reconcile 是"按数组顺序推进一轮"—— 顺序错了，排序语义就等于没实现。
 *
 * dinit 不需要这一步：它维护依赖链表和 waiting_on 位，谁先谁后由事件决定。
 * 我们的协调循环没有"依赖就绪"事件，只有一轮一轮的重算，所以顺序必须
 * 在表里就位。这也正是"after 不拦启动"能成立的前提。
 *
 * 顺带修一个真 bug：重排前 dep_idx 存的是旧下标，必须重映射，
 * 否则 A 的依赖指针会指向重排后的另一个服务 —— 这类错误不会崩，
 * 只会让服务等错人。
 */
static void topo_visit(config_t *cfg, int i, unsigned char *mark, int *out, int *on)
{
    mark[i] = 1;
    for (int k = 0; k < cfg->svcs[i].ndeps; k++) {
        const int d = cfg->svcs[i].dep_idx[k];
        if (d >= 0 && mark[d] == 0) topo_visit(cfg, d, mark, out, on);
    }
    out[(*on)++] = i;
}

static void topo_sort(config_t *cfg)
{
    unsigned char mark[CFG_MAX_SERVICES];
    int out[CFG_MAX_SERVICES];
    int on = 0;

    memset(mark, 0, sizeof mark);
    for (int i = 0; i < cfg->n; i++)
        if (mark[i] == 0) topo_visit(cfg, i, mark, out, &on);

    int perm[CFG_MAX_SERVICES];
    static service_t tmp[CFG_MAX_SERVICES];
    for (int t = 0; t < cfg->n; t++) {
        perm[out[t]] = t;
        tmp[t] = cfg->svcs[out[t]];
    }
    for (int t = 0; t < cfg->n; t++) {
        cfg->svcs[t] = tmp[t];
        for (int k = 0; k < cfg->svcs[t].ndeps; k++)
            if (cfg->svcs[t].dep_idx[k] >= 0)
                cfg->svcs[t].dep_idx[k] = perm[cfg->svcs[t].dep_idx[k]];
    }
}

int cfg_resolve(config_t *cfg, char *err, size_t errlen)
{
    /* before 先落地成 after 边，后面解析/成环/重排都只看一种东西。
     * 放在这里而不是 cfg_load_dir 里，是为了让"resolve 一次 = 表可用一次"，
     * 谁调用都行；重复调用是幂等的（link_before 有重复检查）。 */
    if (link_before(cfg, err, errlen) < 0)
        return -EINVAL;

    for (int i = 0; i < cfg->n; i++) {
        service_t *s = &cfg->svcs[i];
        for (int k = 0; k < s->ndeps; k++) {
            if (name_eq(s->name, s->dep_names[k])) {
                snprintf(err, errlen, "%s: 依赖自己", s->name);
                return -EINVAL;
            }
            int found = -1;
            for (int j = 0; j < cfg->n; j++) {
                if (j == i) continue;
                if (cfg->svcs[j].name &&
                    name_eq(cfg->svcs[j].name, s->dep_names[k])) {
                    found = j;
                    break;
                }
            }
            if (found < 0) {
                /* 目录里来的条目找不到 = 包卸载后残留的钩子。忽略并计数：
                 * 为了一个空文件把整机拦在启动之前，比缺一条依赖更糟。
                 * 手写在 conf 里的名字仍然致命 —— 那是作者写错了。 */
                if (s->dep_from_dir[k]) {
                    s->dep_idx[k] = -1;
                    cfg->nwarn++;
                    continue;
                }
                snprintf(err, errlen, "%s: 依赖 '%s' 不存在", s->name, s->dep_names[k]);
                return -EINVAL;
            }
            s->dep_idx[k] = found;
        }
    }

    /* 环只能在解析完之后找 —— 名字对不上时先报"不存在"更有用 */
    unsigned char color[CFG_MAX_SERVICES];
    memset(color, 0, sizeof color);
    for (int i = 0; i < cfg->n; i++)
        if (color[i] == 0)
            if (dep_dfs(cfg, i, color, err, errlen) < 0)
                return -EINVAL;

    /* 无环之后才能重排：DFS 遇到环会提前返回，此时表是半成品 */
    topo_sort(cfg);
    return 0;
}

/* 目录依赖：每个文件名算一条依赖，文件内容不看（空文件、符号链接都行）。
 *
 * 和 conf 里手写的依赖合进同一个列表，靠 dep_from_dir 记住来源 ——
 * 出错时处理不一样：目录里的条目消失是常态（包卸载），手写的名字消失是笔误。
 * 目录打不开直接跳过：没装包就没有这个目录，这不是错误。
 */
void cfg_load_dep_dirs(config_t *cfg, int idx, const char *dir)
{
    service_t *s = &cfg->svcs[idx];

    for (int slot = 0; slot < cfg->ndepdir[idx]; slot++) {
        if (cfg->depdir[idx][slot][0] == '\0') continue;
        static const dep_kind_t slot_kind[3] = { DT_REQUIRES, DT_WAITS, DT_MILESTONE };
        const dep_kind_t kind = slot_kind[slot];

        char path[512];
        const char *p = cfg->depdir[idx][slot];
        if (p[0] == '/') snprintf(path, sizeof path, "%s", p);
        else             snprintf(path, sizeof path, "%s/%s", dir, p);

        DIR *d = opendir(path);
        if (!d) continue;

        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            const char *nm = de->d_name;
            if (nm[0] == '.') continue;              /* . / .. / 隐藏文件 */
            if (strlen(nm) >= CFG_MAX_NAME) continue;

            int ok = 1;
            for (const char *q = nm; *q; q++) {
                const char c = *q;
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
                    { ok = 0; break; }
            }
            if (!ok) continue;                       /* 包里留下的垃圾文件名 */
            if (s->ndeps >= CFG_MAX_DEPS) break;     /* 满 8 条，多的不看 */

            int dup = 0;
            for (int i = 0; i < s->ndeps; i++)
                if (!strcmp(s->dep_names[i], nm)) { dup = 1; break; }
            if (dup) continue;

            snprintf(cfg->depstr[idx][s->ndeps], CFG_MAX_NAME, "%.*s",
                     CFG_MAX_NAME - 1, nm);
            s->dep_names[s->ndeps]    = cfg->depstr[idx][s->ndeps];
            s->dep_kind[s->ndeps]     = kind;
            s->dep_from_dir[s->ndeps] = 1;
            s->ndeps++;
        }
        closedir(d);
    }
}
