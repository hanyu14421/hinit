#ifndef RELOAD_H
#define RELOAD_H

#include "svc/svcdef.h"
#include <stddef.h>

/* 重新读 dir，和 cfg 里现有的服务表对齐。
 *
 * 语义（和 systemd 的 daemon-reload 对齐，但便宜得多）：
 *   - 同名服务：换配置，**保留运行时**（pid / 状态 / 重启计数 / cgroup / 日志管道）
 *   - 新名字：加进表，desired = UP
 *   - 旧表里有、新表没有：desired = DOWN（不删，等它自己停；和 systemd 一样，
 *     unit 文件删了 unit 还在内存里）
 *   - 新表成环 / 解析失败：整单拒绝，cfg 一个字节都不动
 *
 * 成功 0；失败 -EINVAL，err 里是原因。
 * 调用方负责在成功后让 reconcile 跑一轮 —— 这里不启动、不停止任何进程。 */
typedef struct {
    int added;      /* 新表有、旧表没有 */
    int changed;    /* 两边都有（配置已按新表重写，运行时保留） */
    int removed;    /* 旧表有、新表没有（desired 置 DOWN，条目保留到它停下） */
    int reclaimed;  /* 这次 reload 从表里摘掉了几个停干净的旧槽 */
    /* 目录依赖里对不上的条数：包卸载后的正常残留，不是失败。
     * 由调用方打一行 warn —— 这一层不打日志。 */
    int warn;
} reload_report_t;

int svc_reload(config_t *cfg, const char *dir, reload_report_t *rep,
               char *err, size_t errlen);

#endif
