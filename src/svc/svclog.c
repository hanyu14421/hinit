#include "svc/svclog.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "svc/svclex.h"

int log_type_set(service_t *s, const char *v, const char *fname, int lineno,
                 char *err, size_t errlen)
{
    /* buffer 现在等价于 journal（进 PID 1 的统一日志）。它和"真正的环形缓冲
     * + catlog"还差一个存放层，这里不假装有 —— 但也不是无声降级：
     * 统一日志本来就比"每人一份内存缓冲"更接近 hinit 的取向。 */
    if (!strcmp(v, "file"))        s->out_mode = OUT_FILE;
    else if (!strcmp(v, "none"))   s->out_mode = OUT_DISCARD;
    else if (!strcmp(v, "buffer")) s->out_mode = OUT_JOURNAL;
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
