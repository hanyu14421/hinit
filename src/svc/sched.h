#ifndef SCHED_H
#define SCHED_H
#include "svc/svcdef.h"
#include <stdint.h>

/* ---- pilot：单个服务的启停 ---- */

/* 启动。幂等：已在 UP/STARTING/STOPPING 时直接返回 0。
 * exec 失败时置 FAILED 并算好退避。 */
int      pilot_start(service_t *s, uint64_t now);
/* smooth-recovery：名义 UP 但没有进程时就地重拉，状态不动。 */
int      pilot_recover(service_t *s, uint64_t now);

/* 收尸后调用。把 (退出状态, 当前态, 重启策略) 转换成唯一的下一个状态。 */
void     pilot_on_exit(service_t *s, int status, uint64_t now);

/* 发 SIGTERM 并启动宽限期。宽限期到了由 reconcile 补 SIGKILL ——
 * 不在这里睡，PID 1 不能阻塞。 */
int      pilot_stop(service_t *s, uint64_t now);

/* 同上，但写明确切理由（W_STOP / W_DEPS_LOST）。
 * "能显式就不隐式"：状态机记的是理由，不是"谁调用的"。 */
int      pilot_stop_why(service_t *s, uint64_t now, why_t why);
/* bgprocess 专用：进程组空了，服务到此结束。 */
void     pilot_group_gone(service_t *s, uint64_t now);

/* 指数退避，上限 60s。 */
uint64_t pilot_backoff_ms(const service_t *s);

/* 该不该因为重启太频繁而放弃。窗口到期就重开、计数归零 —— dinit 的
 * restart-limit-count 限的是"窗口内次数"，不是"连续次数"。
 *
 * 放在这里而不是 pilot.c 内部，是因为启动超时（sched.c 的 S_STARTING /
 * S_UP 两个分支）也要走同一条判据。曾经那两处还留着旧的连续计数，
 * 结果同一份配置在"普通崩溃"和"启动超时"两条路上表现不一致。 */
int      pilot_restart_over_limit(service_t *s, uint64_t now);

/* STOPPING 落 DOWN 之后结算"上一次停"。只有 stop_cause == SC_START_TIMEOUT
 * 才记账，其余（人为停、依赖没了）不动重启预算。
 *
 * 导出是给测试用的：幂等性是这块的全部要害（DOWN 之后每轮 reconcile 都会
 * 走到这里），而它只靠"结算完把 cause 清成 SC_NONE"保证一次。没有测试锁着，
 * 下次有人重排这段顺序就会变成每轮自增，`restart-limit-count` 静默失效。 */
void     sched_settle_stop(service_t *s, uint64_t now);

/* 进程/组是否还有活口；硬杀整个组。
 * 这两个给 reconcile 的 SIGKILL 兜底用 —— 宽限期到了没人处理 SIGCHLD，
 * 只有协调循环自己能补这一刀，所以不能藏在 pilot.c 里当 static。 */
int      pilot_check_pidfile(service_t *s);
void     pilot_stop_settle(service_t *s);
int      pilot_alive_in(const service_t *s);
void     pilot_kill_hard(service_t *s);

/* ---- desired：唯一写入口 ---- */
/*
 * 期望状态只有这里能改。控制面、信号、任何外部输入都必须经它，
 * 这样"谁改了这个服务的目标态"永远只有一个答案。
 * 找不到同名服务返回 NULL（不静默成功）。
 */
service_t *desired_set(service_t *svcs, int n, const char *name, desired_t d);

/* ---- reconcile：全表协调 ---- */

/* 一轮协调：把每个服务从当前态推向 desired。幂等，可任意次调用。 */
void     reconcile(service_t *svcs, int n, uint64_t now);

/* 下一个"有意义的时刻"：退避到期或停止宽限期到期。0 = 没有。
 * 少了停止那一项，不理 SIGTERM 的服务永远等不到 SIGCHLD，循环会一直睡。 */
uint64_t reconcile_deadline(const service_t *svcs, int n);

#endif
