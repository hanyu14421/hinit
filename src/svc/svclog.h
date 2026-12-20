/* log-type = pipe + consumer-of：一条管道把一个服务的输出接到另一个服务的
 * 标准输入。dinit 用它做"日志代理服务"（把 syslog 之外的东西收进一个服务）。
 *
 * 管道归 hinit 所有，不归任何一边：
 *   - 被消费的服务拿到写端（1/2）
 *   - 消费者拿到读端（0）
 *   - 管道本身活得比两边都久。服务重启时复用同一条 —— 消费者重启一次就换
 *     一条新管道的话，被消费的那个下次写就是 EPIPE，而且它自己不知道。
 *
 * 代价：消费者永远读不到 EOF（hinit 这边的写端不关）。dinit 也是这样，
 * 这不是遗漏 —— 要 EOF 就得允许管道被换，而换了就对端断了。
 */
#ifndef HINIT_SVCLOG_H
#define HINIT_SVCLOG_H

#include <stddef.h>

#include "svc/svcdef.h"

/* log-type 的取值：file | none | buffer | pipe。0 或 -EINVAL（已填 err）。 */
int log_type_set(service_t *s, const char *v, const char *fname, int lineno,
                 char *err, size_t errlen);

/* log-buffer-size：正数，上限 1 MiB（每个服务一份，PID 1 没有堆预算可挥霍）。 */
int log_buffer_size_set(service_t *s, const char *v, const char *fname, int lineno,
                        char *err, size_t errlen);

/* 追加一行（不含换行，这里补）。环形满了覆盖最旧的。 */
void log_buf_append(service_t *s, const char *line, size_t n);

/* 释放环形缓冲。进程退出时不做也没事（内核收），但测试和 reload 摘槽
 * 之后要调 —— 一个"只增不减"的分配点，sanitizer 一定会指出来。 */
void log_ring_release(service_t *s);

/* 把缓冲内容按"从旧到新"拷进 out（带换行），返回拷贝的字节数（可能被截断）。 */
size_t log_buf_read(const service_t *s, char *out, size_t cap);

/* 配置期校验：
 *   ① consumer-of 指向的服务必须存在且 log-type = pipe；
 *   ② consumer 自己只能 process / bgprocess（scripted 跑完就退，接不住）。 */
int log_check_cfg(config_t *cfg, char *err, size_t errlen);

/* 启动被消费的服务时取一个写端（没有管道就建一条）。返回 fd 或 -errno。
 * 调用方用完要 close —— 那是给子进程的副本，不是仓库里那根。 */
int log_pipe_write_end(service_t *s);

/* 消费者启动时取读端。返回 fd 或 -1（对方没配 pipe，此时 stdin 走 /dev/null）。 */
int log_pipe_read_end(const service_t *src);

#endif
