#include "svc/sched.h"
#include "svc/console.h"

#include "core/prim.h"
#include <errno.h>
#include <stdio.h>
#include <signal.h>
#include <string.h>

/* 依赖满足：process 类型必须 UP；oneshot 只要成功跑完过（done）就算。
 * 退避中的依赖不算满足 —— 但它迟早会起，所以只是"这轮不满足"，不是"永远不满足"。 */
static int deps_ok(const service_t *svcs, int n, const service_t *s)
{
    /* console 和依赖是同一类拦阻：都表示"现在还不能起"，都不是失败。
     * 放在同一个函数里，是因为两个调用点（首轮和重试轮）只认这一个判据 ——
     * 在调用点各加一次，早晚会有一处漏掉，那时独占就成了空话。 */
    if (!console_ready(s)) return 0;

    for (int k = 0; k < s->ndeps; k++) {
        const int d = s->dep_idx[k];
        if (d < 0 || d >= n) continue;
        const service_t *dep = &svcs[d];

        switch (s->dep_kind[k]) {
        case DT_AFTER:
            /* 只排序，不拦。dinit 在这里要等依赖"开始"（进入 STARTING），
             * 因为它的启动是异步的；我们的 reconcile 是顺序推进，排在前面
             * 的服务在同一轮里已经 spawn 过了，等价条件已经成立。 */
            break;

        case DT_REQUIRES:
        case DT_PREPARED:      /* prepared-by 在"等"这一侧和 depends-on 完全一样 */
        case DT_MILESTONE:
            /* 启动阶段两者一样硬：依赖没就绪，等。 */
            if (dep->done || dep->cur == S_UP) break;
            return 0;

        case DT_SOFT:
            /* 不等，也不连坐 —— 依赖在跑是最好，没跑我也起。
             * 和 AFTER 的差别不在运行时，在语义：AFTER 只说"排序"，
             * 不建立依赖关系；SOFT 是"我要它"，只是不强求结果。 */
            break;

        case DT_WAITS:
            /* 等出结果，不等好结果：UP / oneshot 做完 / 已经失败 / 不会再起 */
            if (dep->done || dep->cur == S_UP || dep->cur == S_FAILED) break;
            if (dep->settled || dep->desired == D_DOWN) break;
            return 0;
        }
    }
    return 1;
}

/*
 * 硬依赖"再也不会满足"：它停下了，而且目标也是停。
 *
 * 只对 depends-on（DT_REQUIRES）成立 —— after 和 waits-for 本来就不连坐。
 * 退避中的依赖（FAILED + desired=up）不算，它还有救；STARTING 的也不算，
 * 那一拍依赖可能刚 exec 成功还没落到状态上。
 */
static int requires_lost(const service_t *svcs, int n, const service_t *s)
{
    for (int k = 0; k < s->ndeps; k++) {
        /* 这里只认 DT_REQUIRES。MILESTONE 一旦满足就转软，
         * 依赖之后停下不连坐 —— 这正是它和 depends-on 的唯一区别，
         * 区别只出现在这个函数里。 */
        if (s->dep_kind[k] != DT_REQUIRES && s->dep_kind[k] != DT_PREPARED) continue;
        const int d = s->dep_idx[k];
        if (d < 0 || d >= n) continue;
        const service_t *dep = &svcs[d];
        if (dep->done || dep->cur == S_UP) continue;
        if (dep->cur == S_STARTING) continue;
        if (dep->desired == D_UP && !dep->settled) continue;
        return 1;
    }
    return 0;
}

/*
 * 依赖"不会再有结果了"：已经停在 DOWN、目标也是 DOWN，而且不是做完的 oneshot。
 *
 * 原实现要求 cur==FAILED —— 但放弃的路径（gave up max restarts、exec 失败不重试、
 * 用户手动 stop）全都把状态落在 DOWN，FAILED 只存在一拍就被协调成 DOWN，
 * 于是这条判断实际上什么都抓不到，F_DEPFAIL 是条死路径。
 *
 * 退避中的依赖是 FAILED + desired==UP，不满足这里 —— 它还有救。
 */
static int dep_gave_up(const service_t *svcs, int n, const service_t *s)
{
    for (int k = 0; k < s->ndeps; k++) {
        /* 启动失败要连坐：MILESTONE 在"还没满足"的时候是硬依赖。 */
        if (s->dep_kind[k] != DT_REQUIRES && s->dep_kind[k] != DT_PREPARED &&
            s->dep_kind[k] != DT_MILESTONE) continue;
        const int d = s->dep_idx[k];
        if (d < 0 || d >= n) continue;
        const service_t *dep = &svcs[d];
        if (dep->settled ||
            (dep->cur == S_DOWN && dep->desired == D_DOWN && !dep->done))
            return 1;
    }
    return 0;
}

/* prepared-by 的依赖里还有活着的（UP / STARTING / STOPPING 都算）。
 * STOPPING 也算：它正在停，但还没停完，这时候起本服务就抢跑了。 */
static int prep_deps_live(const service_t *svcs, int n, const service_t *s)
{
    for (int k = 0; k < s->ndeps; k++) {
        if (s->dep_kind[k] != DT_PREPARED) continue;
        const int d = s->dep_idx[k];
        if (d < 0 || d >= n) continue;
        const state_t c = svcs[d].cur;
        if (c == S_UP || c == S_STARTING || c == S_STOPPING) return 1;
        /* oneshot 的"准备工作有效"不体现在状态上 —— 它跑完就落 DOWN，
         * 只有 done 记得"做过了"。漏掉这一条，最常见的 prepared-by
         * （oneshot 清运行时状态）永远不会被重做。 */
        if (svcs[d].done) return 1;
    }
    return 0;
}

/* 停止落定那一刻结算重启策略。
 *
 * 为什么只在这里做：STOPPING → DOWN 的出口有六处（收尸、主进程没了、笼子空了、
 * 关机、整组空了……），逐个加记账等于等下一次"改了五个漏了第六个"——上一批
 * 重启窗口就栽在这个形状上。这里用"上一轮是什么态"做边缘检测，一处覆盖全部。
 *
 * 只有启动超时才记：管理性停止（人为 stop、依赖没了）不是失败，不该消耗
 * 重启预算 —— 这也是 reason 存在的意义，光看 desired 分不出两者。
 */
/* 把信号发给"这个服务的全部进程"，不是只发主 pid。
 *
 * dinit 的启动超时是 "send SIGINT to the service's process group"。只发主 pid 的话，
 * `sh -c 'worker & wait'` 这种常见写法里 worker 收不到，它会一直跑到 stop-timeout
 * 才被 SIGKILL —— 这个服务等于从来没有过"收手的机会"，只是把 SIGKILL 推迟了几秒。
 *
 * 子进程在 prim_spawn 里 setsid，pgid == pid，所以 -pgid 不会打到 init 自己。
 * 组不在了（ESRCH）才退回去打单个 pid：主进程可能已经脱离这个组。 */
static void signal_service(service_t *s, int sig)
{
    if (s->pgid > 0 && kill(-s->pgid, sig) == 0) return;
    if (s->pid > 0) (void)prim_kill(s->pid, sig);
}

void sched_settle_stop(service_t *s, uint64_t now)
{
    if (s->stop_cause != SC_START_TIMEOUT) return;
    s->stop_cause = SC_NONE;            /* 结算过就不再算第二次 */

    s->restarts++;
    if (s->restart == RS_NEVER || pilot_restart_over_limit(s, now)) {
        s->settled = 1;
        svc_log(s, "start timeout, giving up");
        return;
    }
    /* 退避沿用同一条曲线：超时和崩溃都是"这一次没起来"，没理由区别对待。 */
    s->next_ms = now + pilot_backoff_ms(s);
    svc_log(s, "start timeout -> retry in %llu ms",
            (unsigned long long)(s->next_ms - now));
}

void reconcile(service_t *svcs, int n, uint64_t now)
{
    /* 有依赖时一轮不够：A 在本轮刚起来，B 要等下一轮才看得到它 UP。
     * 所以循环到没有推进（上限 n 轮）。否则 B 只能等一个 epoll 事件，
     * 而"纯等待依赖"根本没有事件 —— 会一直挂到 timeout 到期。 */
    for (int round = 0; round < n; round++) {
        int moved = 0;

        for (int i = 0; i < n; i++) {
            service_t *s = &svcs[i];
            switch (s->cur) {
            case S_DOWN:
                /* 结算"上一次停"如果是启动超时导致的。
                 *
                 * 不能用"上一轮是 STOPPING、这一轮是 DOWN"来判断：STOPPING → DOWN
                 * 有一半出口在 SIGCHLD 路径里（pilot_on_exit），根本不经过 reconcile
                 * 的这个 switch，边缘检测会漏掉它们。stop_cause 是持久标记，落 DOWN
                 * 之后还在，所以在这里按它结算，六个出口一处不漏。 */
                if (s->stop_cause == SC_START_TIMEOUT)
                    sched_settle_stop(s, now);

                /* 被 console 挡住的排队要留一行。dinit 也只在这里静一下 ——
                 * 但它的目标是真机，console 永远在；hinit 的目标里包括
                 * 没有控制台的容器，静默排队在那儿看起来就是"卡住了"。 */
                if (s->desired == D_UP && !s->console_warned &&
                    s->console_mode != CON_NONE && !console_ready(s)) {
                    svc_log(s, "waiting for console（%s 正占用，不抢占）",
                            console_owner() ? console_owner() : "/dev/console 不可用");
                    s->console_warned = 1;
                }

                if (s->desired != D_UP || s->settled || now < s->next_ms)
                    break;

                /* prepared-by：我要重启，准备工作必须重来一遍。
                 *
                 * 只在"起过至少一次"之后做 —— 首次启动时准备工作还没做过，
                 * 先停一遍等于让准备服务白起一次。smooth-recovery 不算重启
                 * （dinit 文档明确），那条路根本不进这里。
                 *
                 * prep_pending 是"这一轮重启的准备工作已经安排过了"。必须是二态，
                 * 不能发完就清：准备服务停掉之后马上会被 reconcile 拉回来
                 * （它 desired=UP），标志若已经清了，下一轮又看到"它活着"，
                 * 于是再停一次 —— 准备服务被反复打断，永远起不来。
                 * 标志一直留到本服务真正起来。 */
                if (s->ever_up && s->prep_pending == 0 && prep_deps_live(svcs, n, s)) {
                    s->prep_pending = 1;
                    for (int k = 0; k < s->ndeps; k++) {
                        if (s->dep_kind[k] != DT_PREPARED) continue;
                        const int d = s->dep_idx[k];
                        if (d < 0 || d >= n) continue;
                        service_t *dep = &svcs[d];
                        if (dep->cur == S_UP || dep->cur == S_STARTING)
                            (void)pilot_stop_why(dep, now, W_DEPS_LOST);
                        /* oneshot 的准备结果不在状态里，在 done 上：
                         * 它早就落 DOWN 了，只是"做过了"还留着。作废它，
                         * 它才会被重新拉起 —— 这是 prepared-by 最常见的用法
                         * （清运行时状态的 oneshot）。 */
                        else if (dep->done)
                            dep->done = 0;
                        /* 依赖者要它，它就得起 —— 否则 app 会永远等一个
                         * 没人愿意启动的准备服务。 */
                        dep->desired = D_UP;
                        dep->settled = 0;
                    }
                    svc_log(s, "restarting: prepared-by dependencies stopped first");
                    moved++;
                    break;
                }
                /* 不在这里等"依赖停干净"：deps_ok 已经拦住了。依赖在 STOPPING
                 * 或 done 已作废时，硬依赖判定自然不满足；等它重新就绪，
                 * 本服务才起。在这里再等一遍等于把同一个事实表达两次。 */

                if (deps_ok(svcs, n, s)) {
                    /* 失败的启动也改变了状态（FAILED + 退避），算推进 ——
                     * 否则同一轮里排在前面的服务刚把依赖判死，
                     * 排在后面的依赖者就再也轮不到，只能等 epoll 超时，
                     * 而它根本没有超时（next_ms 是 0）。 */
                    (void)pilot_start(s, now);
                    /* 真的起来了，这一轮重启的准备工作算做完。
                     * 还停在 DOWN 说明 pilot_start 跳过了（triggered 等），
                     * 那时不能清 —— 清了下一轮又要重做一遍准备。 */
                    if (s->cur != S_DOWN) s->prep_pending = 0;
                    moved++;
                } else if (dep_gave_up(svcs, n, s)) {
                    if (s->fail != F_DEPFAIL) {
                        /* 状态不动（DOWN 自环），只把原因记下来：
                         * "想跑但起不来"用 desired=up + state=down +
                         * fail=depfail 表达，比塞进 FAILED 更准确。 */
                        (void)state_go(&s->cur, W_DEPS_LOST);
                        s->fail = F_DEPFAIL;
                        svc_log(s, "dependency gave up");
                    }
                }
                break;

            case S_STARTING:
                /* 等 SIGCHLD 或外部 stop；没有 ready-notification 的 process
                 * 已经在 pilot_start 里同步设过 UP/FAILED，不会走到这里。
                 * 会停留的有两种：
                 *   scripted —— 等启动脚本退出；
                 *   配了 ready-notification 的 —— 等那一个字节。
                 * 两者都需要一条"不会来也要来"的期限，否则一个卡住的服务
                 * 就是一个永远不动的表项，既没日志也没错误。 */
                /* start-interruptible：启动中被要求停，就现在打断，不等启动完成。
                 * 没配的等它启动完 —— S_UP 那一轮自然会停。这不只是"少等几秒"：
                 * 一个写到一半的 mkfs 被 SIGINT 打断，可能留下半成品。
                 * 打断用 SIGINT 而不是 term-signal：dinit 的口径是"取消启动"，
                 * 不是"停止一个已经跑起来的服务"。 */
                if (s->desired == D_DOWN && s->start_intr && s->pid > 0) {
                    s->stop_cause        = SC_REQUEST;
                    s->start_deadline_ms = 0;
                    s->stop_deadline_ms  = now + s->stop_timeout_ms;
                    signal_service(s, SIGINT);
                    (void)state_go(&s->cur, W_STOP);
                    svc_log(s, "startup interrupted (SIGINT)");
                    moved++;
                    break;
                }

                if ((s->type == ST_SCRIPTED || s->ready_kind != READY_NONE) &&
                    s->start_deadline_ms && now >= s->start_deadline_ms) {
                    /* dinit 的行为：启动超时不是"判失败"，是"发 SIGINT 让它收手"，
                     * 然后进 stopping 受 stop-timeout 约束，停完再按 restart 策略
                     * 决定重不重试。直接 SIGKILL 等于不给启动脚本任何反应时间。
                     *
                     * 顺手修掉一条死路：原来这里从 S_STARTING 出发调
                     * W_START_EXPIRED，而表里只有 S_UP 那一条边 —— debug 构建直接
                     * 断言 abort（PID 1 死），release 构建静默不推进，服务永久卡在
                     * starting。现在两个起点都在表里。
                     *
                     * 重试与放弃不在这里做，交给 stop_settled()：它只在
                     * "STOPPING 落 DOWN"那一刻跑一次，五个停止出口共用。 */
                    s->start_deadline_ms = 0;
                    s->fail       = F_TIMEOUT;
                    s->stop_cause = SC_START_TIMEOUT;
                    s->stop_deadline_ms = now + s->stop_timeout_ms;
                    signal_service(s, SIGINT);
                    (void)state_go(&s->cur, W_START_EXPIRED);
                    svc_log(s, "%s -> SIGINT, %llu ms to leave",
                            s->type == ST_SCRIPTED ? "start script timeout"
                                                   : "ready notification timeout",
                            (unsigned long long)s->stop_timeout_ms);
                    moved++;
                }
                break;

            case S_UP:
                if (s->desired == D_DOWN) {
                    (void)pilot_stop(s, now);
                    moved++;
                    break;
                }

                /* 硬依赖没了：自己也得停。
                 *
                 * dinit 的 stop_dependents() 做同一件事，但它是在"依赖停下"那一刻
                 * 沿 dependents 链表往下推。我们没有反向链表，也不打算有 ——
                 * reconcile 每轮重算一遍"现在的依赖还满不满足"，
                 * 推和拉的区别只在于"依赖恢复时谁先知道"，而这里根本不恢复。
                 *
                 * desired 一起改成 DOWN：不停地下次要启动它，
                 * 停下之后又会被 reconcile 拉起来，变成启停循环。 */
                if (s->desired == D_UP && requires_lost(svcs, n, s)) {
                    (void)desired_set(svcs, n, s->name, D_DOWN);
                    (void)pilot_stop_why(s, now, W_DEPS_LOST);
                    svc_log(s, "hard dependency lost, stopping");
                    moved++;
                    break;
                }
                /* smooth-recovery：进程没了但状态还是 UP，退避到点就重拉。
                 * desired 在上面已经判过不是 D_DOWN —— 有人要停的话
                 * 停止路径接管，这里根本走不到。 */
                if (s->smooth && s->pid == 0 && !s->settled && now >= s->next_ms) {
                    (void)pilot_recover(s, now);
                    moved++;
                }

                /* oneshot 跑着的时候 cur 也是 UP —— 这个 UP 不表示"服务可用"，
                 * 只表示"启动还没完成"。超时就是启动失败。 */
                if (s->type == ST_ONESHOT && s->start_deadline_ms &&
                    now >= s->start_deadline_ms) {
                    /* 和 scripted 同一条路：SIGINT → STOPPING → 受 stop-timeout
                     * 约束 → 落 DOWN 时由 stop_settled() 结算重试或放弃。
                     * 不在这里 restarts++ / 排 next_ms：那样等于在"停"这一侧
                     * 做"起"的决策，而 stop 有五个出口，改一处漏四处。 */
                    s->start_deadline_ms = 0;
                    s->fail       = F_TIMEOUT;
                    s->stop_cause = SC_START_TIMEOUT;
                    s->stop_deadline_ms = now + s->stop_timeout_ms;
                    signal_service(s, SIGINT);
                    (void)state_go(&s->cur, W_START_EXPIRED);
                    svc_log(s, "start timeout -> SIGINT, %llu ms to leave",
                            (unsigned long long)s->stop_timeout_ms);
                    moved++;
                    break;
                }

                /* bgprocess 的"死了没"不能靠 SIGCHLD：组里的孙子不是我们的
                 * 子进程，它们死的时候没有任何人收到通知。只能每轮问一句
                 * "组里还有人吗" —— probe_ms 保证最多隔 500ms 就问一次。 */
                if (s->type == ST_BGPROCESS && s->pid == 0) {
                    /* 组里没人 ≠ 服务没了：daemon 可能 setsid 逃出了这个组，
                     * pid-file 才是它真正的 pid。先问一句再判死 —— 不问的话，
                     * 一个正常的 daemon 化服务会被当场判死，日志还理直气壮地
                     * 写着 "group empty"。pgroup 降级档最容易在这里骗人。 */
                    if (!pilot_alive_in(s) && s->pid_file)
                        (void)pilot_check_pidfile(s);
                    if (!pilot_alive_in(s)) {
                        s->probe_ms = 0;
                        /* 先说"发生了什么"，再说"然后怎么办"。
                         * 反过来读日志会看到 "failed" 在前、"group empty" 在后。 */
                        svc_log(s, "group empty (bgprocess)");
                        pilot_group_gone(s, now);
                        moved++;
                        break;
                    }
                    if (s->probe_ms <= now) s->probe_ms = now + 500;
                }
                break;

            case S_STOPPING:
                /* 停止途中被要求启动：把意图写进状态机（自环）。
                 * 不写的话，"停完要起"和"停完就停"只差 desired 一个字段，
                 * 读代码的人得知道这个约定才知道差别 —— 那就是隐式。 */
                if (s->desired == D_UP)
                    (void)state_go(&s->cur, W_START);

                /* 没有主进程、笼子也是空的：停已经完成了，不用等宽限期。
                 * 这条专门给 FAILED→STOPPING 走（那边的进程早就没了）。 */
                if (s->pid == 0) {
                    if (!pilot_alive_in(s)) {
                        if (s->cg_ok && cgroup_remove(s->cg_path) == 0) s->cg_ok = 0;
                        (void)state_go(&s->cur, W_STOPPED);
                        svc_log(s, "stopped (nothing alive)");
                        moved++;
                        break;
                    }
                    /* 主进程早就走了，而剩下那些不是我们的子进程 —— 没有人会
                     * 送 SIGCHLD 过来，只能在这里自己收尾。不收的话，宽限期
                     * 一到就重发一次 SIGKILL，服务永远停在 stopping（CI 上
                     * 一个 job 的日志里能看到 7 行 "stop timeout -> SIGKILL"）。
                     * 配了 signal-process-only 时判据只看主进程，后代归服务。 */
                    if (s->sig_proc_only) {
                        svc_log(s, "descendants left running (signal-process-only)");
                        pilot_stop_settle(s);
                        moved++;
                        break;
                    }
                }

                /* 宽限期到就补 SIGKILL。deadline 往后推 1s 是为了等收尸，
                 * 否则每轮协调都会重发一次。状态没变，不算"推进"。
                 *
                 * 有笼子时用 cgroup.kill：它杀的是"这个服务的全部后代"，
                 * 不管它们还有没有父子关系 —— SIGKILL 只能杀一个 pid。 */
                if (s->stop_deadline_ms && now >= s->stop_deadline_ms) {
                    pilot_kill_hard(s);
                    (void)state_go(&s->cur, W_STOP_EXPIRED);
                    /* 升级：这是"怎么停的"，不是新原因。已经 ESCALATED 就保持。 */
                    if (s->stop_cause == SC_REQUEST) s->stop_cause = SC_ESCALATED;
                    s->stop_deadline_ms = now + 1000;
                    svc_log(s, "stop timeout -> SIGKILL");
                }
                break;                    /* 真正落地等 SIGCHLD */

            case S_FAILED:
                if (s->desired == D_DOWN) {
                    /* 失败也可能留着活着的子孙（主进程 exec 失败是干净的，
                     * 但运行期崩掉时笼子里还可能有东西）。统一走 STOPPING，
                     * 由它判断"是不是真的空了"再落 DOWN。 */
                    (void)state_go(&s->cur, W_STOP);
                    moved++;
                    break;
                }
                if (s->fail == F_DEPFAIL) {
                    /* 依赖恢复 → 回 DOWN 重新走正常路径。
                     * 不走 FAILED→STARTING：那条边是给"自己坏了"用的，
                     * 这里坏的不是自己。 */
                    if (deps_ok(svcs, n, s)) {
                        s->fail = F_NONE;
                        (void)state_go(&s->cur, W_DEPS_READY);
                        svc_log(s, "dependency recovered");
                        moved++;
                    }
                    break;
                }
                if (now >= s->next_ms) {
                    if (pilot_start(s, now) == 0) moved++;
                }
                break;

            /* 故意不写 default：-Wswitch（-Wall 里）只在没有 default 时才对
             * 枚举漏 case 报警。原来的 default: UNREACHABLE() 等于把这道编译期
             * 检查关掉 —— 将来 state.h 加第六个状态，编译器一声不响，跑到
             * 这里还是 UB（-O2 下可能静默落进相邻 case）。
             * 显式列出哨兵 S__COUNT，新增状态必然插在它前面 → 编译直接失败。 */
            case S__COUNT:
                __builtin_trap();  /* state_go 只写 S_DOWN..S_FAILED */
            }
        }

        if (!moved) break;
    }
}

uint64_t reconcile_deadline(const service_t *svcs, int n)
{
    uint64_t best = 0;
    for (int i = 0; i < n; i++) {
        const service_t *s = &svcs[i];

        /* 停止宽限期也是"不用事件也会到来"的时刻。漏掉它的后果很具体：
         * 一个忽略 SIGTERM 的服务永远不发 SIGCHLD，epoll_wait 就一直等，
         * 而它等的事件再也不会来。 */
        if (s->cur == S_STOPPING) {
            /* 不能要求 pid > 0：主进程可能已经死了，而笼子里还有它的子孙。
             * 那种情况下等的是"笼子空"，不是"主进程退出"——
             * 而笼子空这件事只会由这里的 deadline 触发。 */
            if (s->stop_deadline_ms && (best == 0 || s->stop_deadline_ms < best))
                best = s->stop_deadline_ms;
            continue;
        }

        /* bgprocess 在 UP 且主进程已经走了：组空这件事没人通知，
         * 只能自己定时问。漏掉它的后果是 epoll_wait 睡到底 ——
         * 服务早就没了，表里一直写着 up。 */
        if (s->cur == S_UP && s->type == ST_BGPROCESS && s->pid == 0 &&
            s->probe_ms && (best == 0 || s->probe_ms < best)) {
            best = s->probe_ms;
            continue;
        }

        /* smooth 重拉的退避也是"不靠事件也会到来"的时刻：cur 还是 UP，
         * 进程已经没了，之后不会再有属于它的 SIGCHLD。漏掉它，
         * epoll_wait 会一直睡到下一个无关事件 —— 服务表里写着 up，
         * 机器上两个进程都没有。 */
        if (s->cur == S_UP && s->smooth && s->pid == 0 && s->next_ms &&
            (best == 0 || s->next_ms < best)) {
            best = s->next_ms;
            continue;
        }

        /* oneshot 的启动超时同样属于"不靠事件也会到来"的时刻：
         * 卡住的 oneshot 永远不发 SIGCHLD，漏掉它 epoll_wait 就永远睡。 */
        if (s->cur == S_STARTING &&
            (s->type == ST_SCRIPTED || s->ready_kind != READY_NONE) &&
            s->start_deadline_ms) {
            if (best == 0 || s->start_deadline_ms < best)
                best = s->start_deadline_ms;
            continue;
        }

        if (s->cur == S_UP && s->type == ST_ONESHOT && s->start_deadline_ms) {
            if (best == 0 || s->start_deadline_ms < best)
                best = s->start_deadline_ms;
            continue;
        }

        if (s->desired != D_UP || s->next_ms == 0)
            continue;
        if (s->cur != S_DOWN && s->cur != S_FAILED)
            continue;
        if (best == 0 || s->next_ms < best)
            best = s->next_ms;
    }
    return best;
}

/* 把依赖链一起提起来。
 *
 * dinit 的 bring_up() 走的是同一条路：起一个服务，它的依赖必须跟着起，
 * 否则"启动"只会得到一个永远在等依赖的 DOWN。AFTER 不参与 ——
 * 它只说排序，不建立依赖关系，拉起它等于凭一条排序边启服务。
 *
 * 只向上传播，不向下：停 s 不自动停依赖，因为依赖可能被别的服务共用。
 * 向下那半在 reconcile 里，靠 requires_lost 每轮重算。 */
static void raise_deps(service_t *svcs, int n, service_t *s, int depth)
{
    if (depth > n) return;         /* 成环加载期已经挡过，这里是最后一道保险 */
    for (int k = 0; k < s->ndeps; k++) {
        if (s->dep_kind[k] == DT_AFTER) continue;
        const int d = s->dep_idx[k];
        if (d < 0 || d >= n) continue;
        if (svcs[d].desired == D_UP) continue;
        svcs[d].desired = D_UP;
        svcs[d].settled = 0;
        raise_deps(svcs, n, &svcs[d], depth + 1);
    }
}

service_t *desired_set(service_t *svcs, int n, const char *name, desired_t d)
{
    if (!svcs || n <= 0 || !name) return NULL;
    for (int i = 0; i < n; i++) {
        if (strcmp(svcs[i].name, name) == 0) {
            svcs[i].desired = d;
            /* 用户重新要求启动，等于撤销"系统已收手"这个结论。 */
            if (d == D_UP) {
                svcs[i].settled = 0;
                raise_deps(svcs, n, &svcs[i], 0);
            }
            return &svcs[i];
        }
    }
    return NULL;
}
