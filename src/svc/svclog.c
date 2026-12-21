#include "svc/svclog.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "svc/svcid.h"
#include "svc/svclex.h"
#include "svc/svcdef.h"

int log_type_set(service_t *s, const char *v, const char *fname, int lineno,
                 char *err, size_t errlen)
{
    if (!strcmp(v, "file"))        s->out_mode = OUT_FILE;
    else if (!strcmp(v, "none"))   s->out_mode = OUT_DISCARD;
    else if (!strcmp(v, "buffer")) s->out_mode = OUT_BUFFER;
    else if (!strcmp(v, "pipe"))   s->out_mode = OUT_PIPE;
    else {
        perr(err, errlen, fname, lineno,
             "log-type 只接受 file|buffer|pipe|none，得到 '%s'", v);
        return -EINVAL;
    }
    return 0;
}

int log_check_cfg(config_t *cfg, char *err, size_t errlen)
{
    for (int i = 0; i < cfg->n; i++) {
        service_t *s = &cfg->svcs[i];
        if (!s->consumer_of) continue;

        if (s->type != ST_PROCESS && s->type != ST_BGPROCESS) {
            /* scripted 的进程跑完就退，接不住一条持续的流；internal 没有进程。
             * 让它在配置期失败，比运行期"stdin 是空的"好查。 */
            perr(err, errlen, s->name, 0,
                 "consumer-of 只对 process / bgprocess 有效（当前 type 不是这两种）");
            return -EINVAL;
        }

        const service_t *src = NULL;
        for (int j = 0; j < cfg->n; j++)
            if (!strcmp(cfg->svcs[j].name, s->consumer_of))
                src = &cfg->svcs[j];

        if (!src) {
            perr(err, errlen, s->name, 0,
                 "consumer-of 指向的服务 '%s' 不存在", s->consumer_of);
            return -EINVAL;
        }
        /* 名字 -> 指针，一次解析。pilot 起服务时拿不到整张表，只能靠这个。 */
        s->cons_src = src;

        if (src->out_mode != OUT_PIPE) {
            /* 不报这个错的话，消费者拿到的 stdin 会是 /dev/null，
             * 而配的人以为自己在收集日志 —— 一份永远空的日志最难查。 */
            perr(err, errlen, s->name, 0,
                 "consumer-of '%s' 的服务没配 log-type = pipe（它现在不是管道输出）",
                 s->consumer_of);
            return -EINVAL;
        }
    }
    return 0;
}

int log_pipe_write_end(service_t *s)
{
    if (s->out_mode != OUT_PIPE) return -1;

    if (s->log_w < 0) {
        int p[2];
        if (pipe2(p, O_CLOEXEC) < 0) return -errno;
        s->log_r = p[0];
        s->log_w = p[1];
    }

    /* 每次都 dup 一份给子进程：直接把自己的 log_w 交出去，子进程一 exec
     * （prim 里会关掉多出来的 fd）我们这边就没了，服务重启还得重建管道。 */
    const int w = dup(s->log_w);
    return w < 0 ? -errno : w;
}

int log_pipe_read_end(const service_t *src)
{
    if (!src || src->log_r < 0) return -1;
    const int r = dup(src->log_r);
    return r < 0 ? -1 : r;
}

/* 每个服务的缓冲上限。4000 是 dinit 的默认值量级 —— 够装几十行，
 * 又不至于让 100 个服务各占 1 MiB。 */
#define LOG_BUF_DEFAULT 4000u
#define LOG_BUF_MAX     (1024ul * 1024ul)

int log_buffer_size_set(service_t *s, const char *v, const char *fname, int lineno,
                        char *err, size_t errlen)
{
    char *end = NULL;
    errno = 0;
    const unsigned long n = strtoul(v, &end, 10);
    /* errno 也判：溢出返回 ULONG_MAX，只看范围和符号会把溢出当有效值。
     * 0 单独拒绝 —— "零字节缓冲"不是配置，是把日志关掉的另一种写法，
     * 那种写法已经有了（log-type = none）。 */
    if (errno || !end || *end || n == 0 || n > LOG_BUF_MAX) {
        perr(err, errlen, fname, lineno,
             "log-buffer-size 要 1..%lu 字节，得到 '%s'", LOG_BUF_MAX, v);
        return -EINVAL;
    }
    s->log_bsize_cfg = (unsigned)n;
    return 0;
}

static int log_ring_ensure(service_t *s)
{
    const size_t want = s->log_bsize_cfg ? s->log_bsize_cfg : LOG_BUF_DEFAULT;
    if (s->log_ring && s->log_cap == want) return 0;

    char *p = realloc(s->log_ring, want);
    if (!p) return -ENOMEM;             /* 旧缓冲原样留着，比清空强 */
    s->log_ring = p;
    s->log_cap  = want;
    s->log_used = 0;
    s->log_wpos = 0;
    return 0;
}

void log_buf_append(service_t *s, const char *line, size_t n)
{
    if (!s->log_ring || s->log_cap == 0) {
        if (log_ring_ensure(s) < 0) return;
    }

    /* 单行比整个缓冲还长：只留尾部。头被截掉的日志仍然比整条丢掉好 ——
     * "谁报的错"通常在后半句。 */
    if (n >= s->log_cap) {
        line += n - (s->log_cap - 1);
        n = s->log_cap - 1;
    }

    /* 换行也算进容量，否则单行超长时缓冲里永远拼不出完整记录 */
    const char nl = '\n';
    for (int pass = 0; pass < 2; pass++) {
        const char *src = pass ? &nl : line;
        const size_t len = pass ? 1 : n;
        const size_t first = s->log_cap - s->log_wpos;
        if (len <= first) {
            memcpy(s->log_ring + s->log_wpos, src, len);
        } else {
            memcpy(s->log_ring + s->log_wpos, src, first);
            memcpy(s->log_ring, src + first, len - first);
        }
        s->log_wpos = (s->log_wpos + len) % s->log_cap;
        s->log_used = (s->log_used + len > s->log_cap) ? s->log_cap
                                                       : s->log_used + len;
    }
}

void log_ring_release(service_t *s)
{
    free(s->log_ring);
    s->log_ring = NULL;
    s->log_cap = s->log_used = s->log_wpos = 0;
}

size_t log_buf_tail(const service_t *s, char *out, size_t cap, int *skipped)
{
    if (skipped) *skipped = 0;
    if (!s->log_ring || s->log_used == 0 || cap < 2) return 0;

    const int full = (s->log_used == s->log_cap);
    const size_t start = full ? s->log_wpos : 0;

    /* 先定位"最后 cap-1 字节"的物理起点，再往后挪到行首。 */
    size_t skip = (s->log_used > cap - 1) ? s->log_used - (cap - 1) : 0;

    /* 起点必须落在行首：前一字节是 '\n'。唯一不需要判的是"没写满且跳过 0 个"
     * —— 那时物理 0 就是第一行的开头。 */
    int aligned = 0;
    while (skip < s->log_used) {
        const size_t at   = (start + skip) % s->log_cap;
        const size_t prev = (at + s->log_cap - 1) % s->log_cap;
        if ((!full && skip == 0) || s->log_ring[prev] == '\n') { aligned = 1; break; }
        skip++;
    }
    if (!aligned) return 0;    /* 整段都是残行，宁可给空也不给半行 */

    size_t take = s->log_used - skip;
    if (take > cap - 1) { take = cap - 1; if (skipped) *skipped = 1; }
    if (skip > 0 && skipped) *skipped = 1;

    for (size_t i = 0; i < take; i++)
        out[i] = s->log_ring[(start + skip + i) % s->log_cap];
    out[take] = '\0';
    return take;
}

size_t log_buf_read(const service_t *s, char *out, size_t cap)
{
    if (!s->log_ring || s->log_used == 0 || cap == 0) return 0;

    /* 满的时候最旧的那字节就在写指针上；没满就在 0。 */
    const size_t start = (s->log_used == s->log_cap) ? s->log_wpos : 0;
    size_t want = s->log_used;
    if (want > cap - 1) want = cap - 1;   /* 留一个位置给 NUL，调用方直接当字符串用 */

    for (size_t i = 0; i < want; i++)
        out[i] = s->log_ring[(start + i) % s->log_cap];
    out[want] = '\0';
    return want;
}

/* dinit 的 log 一族：log-type / log-buffer-size / consumer-of / logfile /
 * logfile-permissions / logfile-uid|gid。放在这里而不是 svcdef.c，因为
 * svcdef.c 顶到 1300 行上限了 —— 而且它们本来就和 svclog.c 的其余部分
 * 是一件事。pos 是 cfg 里的槽位号（consstr/logfile 都要落进 cfg）。 */
int svc_parse_log_key(const char *k, const char *v, service_t *s, config_t *cfg,
                      int pos, int plus, const char *fname, int lineno,
                      char *err, size_t errlen)
{
    (void)plus;                          /* log 一族没有 += 语义，恒为追加 */
    if (!strcmp(k, "log-type")) {
        if (log_type_set(s, v, fname, lineno, err, errlen) < 0) return -EINVAL;

    } else if (!strcmp(k, "log-buffer-size")) {
        if (log_buffer_size_set(s, v, fname, lineno, err, errlen) < 0)
            return -EINVAL;

    } else if (!strcmp(k, "consumer-of")) {
        /* 消费另一个服务的输出（它必须是 log-type = pipe）。
         * 名字长度上限和别的名字字段一致。 */
        if (!*v || strlen(v) >= sizeof cfg->consstr[pos]) {
            perr(err, errlen, fname, lineno, "consumer-of 的服务名太长或为空");
            return -EINVAL;
        }
        memcpy(cfg->consstr[pos], v, strlen(v) + 1);
        s->consumer_of = cfg->consstr[pos];

    } else if (!strcmp(k, "logfile")) {
        if (strlen(v) >= sizeof cfg->logfile[pos]) {
            perr(err, errlen, fname, lineno, "logfile 路径太长");
            return -EINVAL;
        }
        memcpy(cfg->logfile[pos], v, strlen(v) + 1);
        s->log_file = cfg->logfile[pos];

    } else if (!strcmp(k, "logfile-permissions")) {
        char *e5 = NULL;
        const unsigned long m = strtoul(v, &e5, 8);
        if (!e5 || *e5 != '\0' || m > 07777UL) {
            perr(err, errlen, fname, lineno,
                 "logfile-permissions 要八进制权限（如 0640），得到 '%s'", v);
            return -EINVAL;
        }
        s->log_mode = (unsigned)m;

    } else if (!strcmp(k, "logfile-uid") || !strcmp(k, "logfile-gid")) {
        const int is_uid = (k[9] == 'u');
        uid_t u = (uid_t)-1;
        gid_t g = (gid_t)-1;
        if (svc_lookup_id(v, is_uid, &u, &g) < 0) {
            perr(err, errlen, fname, lineno,
                 "%s 找不到 '%s'（查 /etc/passwd、/etc/group，或写数字）", k, v);
            return -EINVAL;
        }
        if (is_uid) s->log_uid = u;
        else        s->log_gid = g;
    } else {
        return 0;                        /* 不是 log 族的键 */
    }
    return 1;                            /* 认了 */
}
