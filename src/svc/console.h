#ifndef SVCCONSOLE_H
#define SVCCONSOLE_H
#include "svc/svcdef.h"

/* 系统里只有一处 console —— 这不是简化，是 dinit 的前提：
 * 独占的原话是"prevents other services from running on the console"，
 * 有两个 console 就没有"独占"这件事了。
 *
 * 所有"打不开 console"的情况（容器里没有 /dev/console、chroot 漏了 devtmpfs）
 * 都在 init 里一次判定，之后每个服务看到的是同一个答案。
 * 配了 console 键但 console 打不开 -> 服务起不来，不静默降级：一个没有
 * console 的 getty 不是"降级运行"，是一个什么都不做的进程。 */
void  console_init(void);
int   console_fd(void);
const char *console_owner(void);

/* 现在能不能起这个服务。独占型要看持有者；共享型永远能起。 */
int   console_ready(const service_t *s);

/* 拿到 console。独占型记名，共享型什么也不做（它不挡别人，也不被挡）。 */
void  console_acquire(service_t *s);

/* 释放。只释放自己持有的那份 —— 服务名比对，防止 A 停的时候把 B 的
 * console 放掉了（两端都以为自己独占，实际谁都没独占）。 */
void  console_release(const service_t *s);

/* 测试用：把状态清回初始。 */
void  console_reset_for_test(int fd);

#endif

/* 两种"放"是两件事：starts-on-console 在启动完成时还，runs-on-console 只在
 * 服务真正结束时还。"主进程退出"不等于"服务结束"—— bgprocess 的发射架退了、
 * 后台进程还在 tty 上跑，这时把 console 交出去，两个进程就会抢同一个 tty。 */
void console_release_start(service_t *s);
void console_release_done(service_t *s);
