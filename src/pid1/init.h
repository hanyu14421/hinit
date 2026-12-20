#ifndef INIT_H
#define INIT_H

/*
 * PID 1 宿主：只做"这台机器"的事，不碰服务表。
 *
 * 允许（本层独有）：
 *   mount /proc /sys /dev、PR_SET_CHILD_SUBREAPER、
 *   kill(-1) 兜孤儿、sync、umount、reboot(RB_POWER_OFF)
 *
 * 不允许：知道任何具体服务名、直接 fork 服务、读 service_t 的字段
 */
int init_main(void);      /* 正常路径不返回：关机或 _exit(1) */
/* 非 PID 1 的两个入口。都不是 child_reaper，都不做宿主级动作。 */
/* /proc 自洽吗？不看谁挂的、叫什么名字，只看 /proc/self 和 Pid 字段
 * 是不是指向自己。不成立时 namespace 和 cgroup 路径一律不可用。 */
int proc_is_trustworthy(void);
const char *proc_untrusted_reason(void);
int user_main(void);      /* 用户会话：$XDG_RUNTIME_DIR + 自己的配置目录 */
int container_main(void); /* chroot 这类没有 pid namespace 的"容器"：/etc/hinit.d */
#endif
