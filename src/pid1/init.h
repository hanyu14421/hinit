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
int user_main(void);
#endif
