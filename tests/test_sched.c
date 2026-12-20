/* 停止结算的幂等性。
 *
 * reconcile 每轮都会走到 case S_DOWN:，而结算就在那里。它只做一次的全部依据
 * 是"结算完把 stop_cause 清成 SC_NONE"——顺序一动，就变成每轮 restarts++
 * 一次，restart-limit-count 静默失效（服务明明只崩过一次，却被判超额）。
 * 这个文件就是为了让那种改动立刻变红。
 */
#include "svc/sched.h"
#include "svc/svcdef.h"
#include "core/state.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

static int checks, fails;
#define OK(c) do { checks++; if (!(c)) { fails++; \
    printf("FAIL  %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

static service_t *mk(config_t *cfg, const char *body)
{
    char err[256] = "";
    if (cfg_parse(cfg, 0, "x", body, err, sizeof err) < 0) {
        printf("FAIL  配置解析: %s\n", err);
        fails++;
        return NULL;
    }
    return &cfg->svcs[0];
}

int main(void)
{
    static config_t cfg;

    /* 1. 同一次结算只记一次账 */
    service_t *s = mk(&cfg, "type = oneshot\ncommand = /bin/true\n"
                            "restart = always\nrestart-limit-count = 5\n");
    if (!s) return 1;
    s->stop_cause = SC_START_TIMEOUT;
    sched_settle_stop(s, 1000);
    OK(s->restarts == 1);
    OK(s->stop_cause == SC_NONE);      /* 结算过就必须清，靠它保证幂等 */
    sched_settle_stop(s, 1000);
    OK(s->restarts == 1);              /* 第二次不该再涨 */
    sched_settle_stop(s, 2000);
    OK(s->restarts == 1);
    OK(s->settled == 0);               /* 5 次之内不放弃 */
    OK(s->next_ms > 1000);             /* 排了退避 */

    /* 2. 非超时的停止不消耗重启预算 */
    s = mk(&cfg, "type = oneshot\ncommand = /bin/true\n"
                 "restart = always\nrestart-limit-count = 5\n");
    if (!s) return 1;
    s->stop_cause = SC_REQUEST;
    sched_settle_stop(s, 1000);
    OK(s->restarts == 0);
    OK(s->stop_cause == SC_REQUEST);   /* 别人的原因不能被我清掉 */

    /* 3. restart = never 直接放弃 */
    s = mk(&cfg, "type = oneshot\ncommand = /bin/true\nrestart = never\n");
    if (!s) return 1;
    s->stop_cause = SC_START_TIMEOUT;
    sched_settle_stop(s, 1000);
    OK(s->restarts == 1);
    OK(s->settled == 1);

    /* 4. 到上限放弃；清零后重新开始计数 */
    s = mk(&cfg, "type = oneshot\ncommand = /bin/true\n"
                 "restart = always\nrestart-limit-count = 2\nrestart-limit-interval = 60\n");
    if (!s) return 1;
    s->stop_cause = SC_START_TIMEOUT; sched_settle_stop(s, 1000);
    OK(s->settled == 0);
    s->stop_cause = SC_START_TIMEOUT; sched_settle_stop(s, 1100);
    OK(s->settled == 0);               /* 第 2 次仍在限内（>2 才放弃） */
    s->stop_cause = SC_START_TIMEOUT; sched_settle_stop(s, 1200);
    OK(s->settled == 1);               /* 第 3 次超限 */

    printf("sched: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
