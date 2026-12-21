#ifndef SVCDEF_H
#define SVCDEF_H
#include "core/cgroup.h"
#include "core/ext.h"
#include "core/state.h"
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include "core/capiab.h"

/* 静态预算：PID 1 不接受 "malloc 失败" 这种失效模式。
 * 32 × (64 + 8×128 + 9×8) ≈ 34KB，可以忽略。 */
#define CFG_MAX_SERVICES  32
#define CFG_MAX_NAME      64
#define CFG_MAX_DEPS       8
#define CFG_MAX_ARGS       8
#define CFG_MAX_ENV        8
#define CFG_MAX_ARG_LEN  128
#define CFG_MAX_LINE    1024
#define CFG_MAX_FILE    8192

/* 服务定义目录。带 .d 是 Unix 的目录惯例（init.d / cron.d / sysctl.d），
 * 带项目名是为了和 /etc/init.d（sysvinit）彻底分开 —— 两者只差两个字符，
 * 混淆的代价是"我的服务为什么没起来"。 */
#define CFG_DIR_DEFAULT "/etc/hinit.d"

/* ==================== 服务记录 ==================== */

/* 标准输出去哪。三档都显式 —— 不做"默认悄悄丢进 console"。
 * journal: 进 PID 1 的统一日志（默认，对标 systemd 的 StandardOutput=journal）
 * inherit: 不重定向，直接进 console
 * discard: /dev/null
 * 不做"每个服务一个文件"：那让"日志"退化成"去 /run/hinit 下 ls 一堆文件"。 */
typedef enum {
    OUT_JOURNAL = 0,
    OUT_INHERIT,
    OUT_DISCARD,
    /* dinit 的 log-type=file：写到 logfile 指定的文件，追加模式。
     * 和 journal 的区别不是"存哪"，而是谁负责轮转 —— 交给 logrotate，
     * 这里只负责 append，永远不 truncate：重启会擦掉上次崩溃前那几行，
     * 而那正是最该留的。 */
    OUT_FILE,
    /* dinit 的 log-type=pipe：写进一条管道，由另一个服务的 stdin 消费
     * （consumer-of）。管道归 hinit 所有，两端都留在 service_t 里 ——
     * 服务重启时复用同一条，否则消费者那边会看到对端换了一个新管道。 */
    OUT_PIPE,
    /* dinit 的 log-type=buffer：攒在内存里，等 dinitctl catlog 来取。
     * 和 pipe 的区别是"有没有第二个进程在消费"；和 journal 的区别是
     * "谁能查"—— 统一日志是全局流水，这个是每个服务一小段最近的历史。 */
    OUT_BUFFER,
} out_mode_t;

/* 就绪通知的三档。NONE 是默认 —— 不配就是"exec 成功即就绪"，
 * 这是 process 型一贯的语义，不因为加了这个键就变。 */
typedef enum {
    READY_NONE = 0,
    READY_FD,        /* pipefd:N */
    READY_ENV,       /* pipevar:NAME */
} ready_kind_t;

/* console 三档。CON_NONE 是默认：服务不碰 console，输出照 out_mode 走。 */
#define CON_NONE   0
#define CON_RUNS   1
#define CON_STARTS 2
#define CON_SHARES 3

#define HINIT_LOG_DIR  "/run/hinit"
#define HINIT_LOG_PATH HINIT_LOG_DIR "/log"

typedef enum {
    RS_NEVER = 0,     /* 死了就是 DOWN */
    RS_ON_FAIL,       /* 非 0 退出 / 被信号杀 才重启 */
    RS_ALWAYS,        /* 任何退出都重启 */
} restart_t;

/* dinit 的 failure-conditions：什么算"失败"（不是"退出"）。
 * process-stops 任何停止都算；process-fails 只有非零退出、或被"非故意"
 * 信号杀掉才算 —— dinit 把 SIGHUP/SIGINT/SIGUSR1/SIGUSR2/SIGTERM 视为
 * 故意终止，登出/管理动作不该被记成服务坏了。 */
typedef enum {
    FC_NONE = 0,       /* 退出一律不算失败 */
    FC_PROCESS_FAILS,  /* 默认：非零退出 / 非故意信号 */
    FC_PROCESS_STOPS,  /* 任何停止都算失败 */
} fail_cond_t;

typedef enum {
    ST_PROCESS = 0,   /* exec 成功即 UP，退出即结束 */
    ST_ONESHOT,       /* 跑完 0 退出算完成，不再起 */
    /* 没有进程的服务：只是一组依赖的聚合点（dinit 的 internal）。
     * 依赖满足即 UP，停即 DOWN。用途是对上 Chimera 那套 target 结构 ——
     * boot / system 都是这种，它们不执行任何东西，只表达"这些得先起来"。 */
    ST_INTERNAL,
    /* 主进程只是个发射架：它退了、进程组里还有人，服务就还在跑。
     * dinit 的 bgprocess —— Chimera 的 boot 就是这种（脚本后台拉起真身再退出）。
     * 判活只能靠 kill(-pgid, 0)，因为组里的孙子不是我们的子进程，
     * 它们死的时候没有任何人收到 SIGCHLD。 */
    ST_BGPROCESS,
    /* 启动要跑完一个脚本才算就绪，停止要跑另一个脚本。
     * dinit 的 scripted —— STARTING 横跨启动脚本的执行期间（见 service.h 顶部注释）。
     * 和 process 的区别：process 的 STARTING 只到 exec 成功为止，scripted 到脚本退出。 */
    ST_SCRIPTED,
    /* 自己有就绪门，别人说"起"不算数，得 trigger 一次。
     * dinit 的 triggered：bring_up() 里 is_triggered 才 started()，
     * 而 is_triggered 是粘性的 —— 停掉再起不用再 trigger。 */
    ST_TRIGGERED,
} svc_type_t;

/*
 * 依赖的种类。命名和语义都照 dinit 的 dependency_type，不照 systemd ——
 * dinit 是这套服务文件格式的母本，Artix / Chimera 的服务直接能读，
 * 而 systemd 那边 Requires=/Wants=/After=/BindsTo 的交叉组合没有对应物。
 *
 * 四种就够，因为"顺序"和"失败要不要连坐"是两个正交的维度：
 *
 *   键          排序  等就绪  失败连坐
 *   after        ✓     ✗       ✗        只要它也开始了，我就能起
 *   depends-on   ✓     ✓       ✓        硬依赖：它起不来我就不起
 *   waits-for    ✓     ✗       ✗        等它出结果，但结果好坏都不拦我
 *   before       ✓     ✗       ✗        反向的 after（转成对方的一条 after 边）
 *
 * "等就绪"和"等出结果"的区别只在失败时显现：depends-on 的依赖放弃了，
 * 本服务跟着不动；waits-for 的依赖放弃了，本服务照常起。
 */
typedef enum {
    DT_AFTER = 0,     /* 只排序：依赖"已经开始了"就够，不要求它就绪 */
    DT_REQUIRES,      /* depends-on：必须就绪，失败连坐 */
    DT_WAITS,         /* waits-for：等出结果，失败不连坐 */
    /* depends-ms：启动时和 depends-on 一样硬（失败连坐），
     * 一旦依赖 UP 就变软 —— 它之后停下不连坐。
     * dinit 的 MILESTONE，判定见 service.h 的 is_hard()：
     * REGULAR || PREPARED_BY || (MILESTONE && waiting_on)。 */
    DT_MILESTONE,
    /* soft：像 waits-for 一样"失败不连坐"，但连等都不等 —— 依赖并行起，
     * 我按自己的节奏起。dinit 的 SOFT 只在内部枚举里，服务文件没有语法入口；
     * 这里给了 depends-soft 键，属于扩展，不是对齐。 */
    DT_SOFT,
    /* prepared-by：硬依赖（等、连坐都和 depends-on 一样），
     * 唯一区别是"我要重启，准备工作也得重来一遍" —— 依赖跟着重启。
     * 用在"重启前必须清掉运行时状态"的场景。 */
    DT_PREPARED,
} dep_kind_t;

/*
 * 为什么正在停。一个原因，不是一串标志 —— 升级（SIGKILL）是"怎么停的"，
 * 不是第二个原因。将来加 watchdog / 依赖失败时，往这里加值，
 * 而不是再加一个 bool：三个 bool 就是 8 种状态，其中 6 种是假的。
 */
typedef enum {
    SC_NONE = 0,      /* 没在停 */
    SC_REQUEST,       /* 有人要求停止 */
    SC_ESCALATED,     /* 宽限期到，SIGKILL */
    SC_DEPFAIL,       /* 硬依赖没了，被连带停掉 */
    SC_START_TIMEOUT, /* 启动超时：发 SIGINT 让它收手，停完再决定重不重试 */
} stop_cause_t;

/*
 * 配置字段 + 运行时字段放同一个结构。等 cgroup 进来时再拆 cfg / rt
 * （systemd 的 CGroupContext / CGroupRuntime 模式）。
 */
typedef struct service {
    /* ---- 配置 ---- */
    const char *name;
    svc_type_t  type;
    /* consumer-of：消费哪个服务的输出。NULL = 不消费。
     * 被消费的那个服务必须 log-type = pipe（配置期校验）。 */
    const char *consumer_of;
    /* 上面那个名字在配置期解析出来的源服务。配置加载完之后 svcs 数组不再搬，
     * 指针稳定 —— 运行期就不用每轮按名字扫一遍全表。 */
    const struct service *cons_src;
    /* 管道的两端。log_w 常驻在 hinit 这边，启动时 dup 一份给子进程；
     * 不关它，所以消费者读不到 EOF —— 这是有意的：管道要跨服务重启复用，
     * 关了就只能换一条新的，而消费者手里还是旧的。 */
    int         log_r, log_w;

    /* log-type = buffer 的环形缓冲。按行存，超容量覆盖最旧的 —— 留"最近
     * 发生了什么"，而不是"最早那几行满了就再也不记"。 */
    char       *log_ring;
    size_t      log_cap;        /* 字节容量，0 = 还没分配 */
    size_t      log_used;       /* 已有内容字节数（<= log_cap） */
    size_t      log_wpos;       /* 下一次写的位置 */
    unsigned    log_bsize_cfg;  /* log-buffer-size，0 = 默认 4000 */
    char      **argv;
    /* 停止脚本。NULL = 没有，停止时按 term-signal 走。
     * scripted 用它做清理；process/bgprocess 用它"代替"发信号
     * （dinit 原文 instead of signalling the service process）。 */
    char      **stop_argv;
    /* 停止命令只跑一次。跑完原进程还活着也不能再跑第二遍 ——
     * 一个 stop 脚本被调两次，好一点的重复 umount，糟一点的重复删数据。 */
    int         stop_ran;
    /* start-interruptible：启动被要求停时立刻 SIGINT 打断，不等启动完成。
     * 没配就等 —— 一个写到一半的文件不该因为"有人按了停"被截断。 */
    int         start_intr;
    /* skippable（scripted）：启动脚本被**外部** SIGINT 打断 = 这一步跳过了、
     * 算成功（"跳过 fsck 继续启动"就靠它）。我们自己发的取消不算 ——
     * 那是"不想跑了"，不是"这一步可以跳"。 */
    int         skippable;
    /* 跑停止命令时 s->pid 要让位给脚本（收尸靠它匹配，见 svcmgr）。
     * 原服务的 pid/pgid 存这里：宽限期到了还要靠它们清场。 */
    pid_t       stop_saved_pid, stop_saved_pgid;
    /* triggered：被 trigger 过没有。粘性 —— 置 1 之后不再回到 0 */
    int         triggered;
    restart_t   restart;
    fail_cond_t fail_cond;            /* failure-conditions，默认 process-fails */
    uint64_t    restart_delay_ms;
    unsigned    restart_max;          /* 窗口内最多几次，0 = 无限 */
    /* dinit 的 restart-limit-interval：restart_max 限的是"这个窗口内的次数"，
     * 不是"连续次数"。默认 10 秒（上游 DEFAULT_RESTART_LIMIT_INTERVAL）。 */
    uint64_t    restart_window_ms;
    uint64_t    rl_start_ms;          /* 当前窗口起点，0 = 还没开窗 */
    unsigned    rl_count;             /* 窗口内已重启次数 */
    uint64_t    stop_timeout_ms;      /* SIGTERM 到 SIGKILL 的宽限；0 = 默认 3000 */
    /* oneshot 的启动超时：0 = 不限。默认 60s，写在 svc_prepare 里。
     * 只对 oneshot 有意义 —— process 的"启动完成"就是 exec 成功，没有等待窗口。 */
    uint64_t    start_timeout_ms;

    /* ---- 输出 ----
     * out_r 是管道读端：子进程的 1/2 都接到写端，PID 1 读它、加前缀、
     * 落统一日志。out_reg 记录"已经进 epoll"，避免重复 ADD（EEXIST）。 */
    out_mode_t  out_mode;
    /* 这根管道属于哪个进程。收尸会把 s->pid 清成 0，但那一行日志还是它的 ——
     * 用 s->pid 打前缀，退得快的服务全都变成 name[0]。
     * 有点冗余，但它是"这条日志谁说的"的唯一正确来源。 */
    pid_t       out_owner_pid;
    int         out_r;
    int         out_reg;
    char        out_buf[256];         /* 行缓冲：凑满一行才写，半行不落盘 */
    size_t      out_len;

    /* console 三档，互斥（dinit：设了 shares 就清掉另外两个，反之亦然）。
     *   CON_RUNS   独占，运行期一直持有
     *   CON_STARTS 独占，只在启动期持有（仅 bgprocess / scripted）
     *   CON_SHARES 给 I/O，但不独占、不排队
     * 配了 console 的键，log-type 就作废 —— 输出去了 console，
     * 再落一份日志文件是两套重定向抢同一个 fd，dinit 也是这个语义。 */
    int         console_mode;
    /* console 独占者拿到它的时刻。STARTS 用它来判定"启动结束了吗" ——
     * 不能拿 cur == S_UP 判：scripted 的 UP 是脚本退出之后，那时早该放了；
     * 而 bgprocess 的 UP 也在 exec 之后就成立。 */
    int         console_held;
    int         console_warned;   /* 排队日志只打一次 */

    /* run-in-cgroup：跑在指定的共享笼子里，不自己建。
     * 空串 = 没有（自动建一个服务名的笼子）。
     * 共享笼子**不是隔离边界**：里面可能坐着别的服务的进程，所以
     * 停止时不能整笼杀、不能删目录、不能改限额。这几个"不能"合起来
     * 就是"这个服务的隔离退回进程组"，status 的 iso 会如实写成
     * cgroup-shared —— 有一个共享笼子，但没有它带来的隔离。 */
    char        cg_name[64];
    int         cg_shared;

    /* ---- 就绪通知 ----
     * dinit 的 ready-notification：进程把管道写端拿到手，写一个字节表示
     * "我准备好了"。在这之前状态停在 STARTING —— 这是 process 型唯一的
     * 等待窗口，也是 startup 超时唯一有意义的地方（trivial 之外）。
     * READY_FD 是 pipefd:N（写死号码），READY_ENV 是 pipevar:NAME
     * （号码由 init 挑，写进环境变量）。 */
    ready_kind_t ready_kind;
    int         ready_fd;             /* pipefd:N 的 N */
    char        ready_env[24];        /* pipevar:NAME 的 NAME */
    int         ready_r;              /* 运行期读端，-1 = 没有 */
    int         ready_reg;            /* 已进 epoll */

    /* ---- 依赖 ---- */
    /* dep_names 是配置里写的名字，指向 cfg->depstr；
     * dep_idx 是 cfg_resolve 填的本表下标，-1 = 未解析（或内置表）。 */
    /* 服务环境：默认 PATH/HOME/TERM 由 cfg_parse 注入，配置里的同名项覆盖。
     * 不为 NULL —— PID 1 自己的 environ 几乎是空的，让子进程继承它，
     * 结果是"写脚本的人以为 PATH 有值"。 */
    char      **envp;

    const char *dep_names[CFG_MAX_DEPS];
    dep_kind_t  dep_kind [CFG_MAX_DEPS];
    int         dep_idx  [CFG_MAX_DEPS];
    int         ndeps;
    /* 这条依赖是从 .d 目录里读出来的（不是 conf 里手写的）。
     * 区别只在出错时怎么办：目录里的条目是包管理器留下的，找不到就忽略；
     * 手写的名字找不到是作者写错了，必须致命。 */
    int         dep_from_dir[CFG_MAX_DEPS];

    /* before 是反向边：A 的 before 列表里写 B，实际加的是"B 依赖 A（after）"。
     * 解析完由 cfg_load_dir 里的 link_before() 落成普通的 dep 项，
     * 之后解析、排序、运行期都只看 dep_names / dep_kind，不再看这里。 */
    const char *bef_names[CFG_MAX_DEPS];
    int         nbef;

    /* ---- 运行时 ---- */
    state_t     cur;
    desired_t   desired;
    fail_t      fail;
    pid_t       pid;
    int         status;
    unsigned    restarts;
    uint64_t    next_ms;              /* 下次允许启动的单调时钟毫秒 */
    /* bgprocess 主进程走了以后，"组里还有人吗"这件事没人通知，
     * 只能定时问。这就是下次问的时刻。 */
    uint64_t    probe_ms;
    int         done;                 /* oneshot 成功退出过：作为依赖时算满足 */

    /* 系统自己收了手：失败放弃、重启次数用尽、restart=never 退出。
     * 和 desired 是两件事 —— desired 是"用户要它怎样"，这个字段是
     * "系统已经决定不再自己拉起它"。用 desired=down 表达放弃会撒谎：
     * 用户没说要停，而 status 会显示成"用户让它停"。 */
    int         settled;

    /* 每个服务一个笼子。cg_ok=0 表示这个服务没有 cgroup：
     * 仍然能跑，只是停止时杀不干净它的后代（会在日志里留痕，不静默）。 */
    char        cg_path[CG_PATH_MAX];
    int         cg_ok;
    /* 这次运行实际用的隔离档位。cg_ok 在停止后会被清成 0（笼子拆了），
     * 但"这次是怎么隔离的"不该跟着变 —— 否则日志和 status 会把一次
     * cgroup 停止说成 pgroup 停止，等于凭空报了一次降级。 */
    int         cg_used;
    /* 配额。0 = 没写这一项（不是"不限"，是"不管"）。 */
    const char *working_dir;    /* NULL = 继承（通常就是 /） */
    int         term_sig;       /* 停止信号，默认 SIGTERM；0 = 未设 */

    /* daemon 自己写的 pid 文件。
     * bgprocess 的主进程退出后，组探测是唯一的判活手段 —— 但两次 setsid
     * 的 daemon 早就脱离进程组了，组里空空如也，服务会被判成"已经停了"
     * 而实际上还在跑。pid 文件是这条路上唯一的证据。
     * 只在组探测失败时才读：读文件比 kill(0) 贵，多数服务用不上。 */
    const char *pid_file;

    /* 关机最后一步交给谁。dinit 的同名选项：用来做 soft-reboot / kexec，
     * 或者把控制权交给下一个 init。只有 PID 1 模式下有意义 ——
     * 用户实例里 base 都没有，更谈不上"交给下一个"。 */
    const char *chain_to;

    /* ---- 激活 socket ----
     * dinit 的 socket-listen：由 init 先把 socket 建好并 listen，再作为 fd 3
     * 连同 systemd 的 LISTEN_FDS/LISTEN_PID 环境交给服务。
     *
     * 它本身不是 socket activation（连接到来不会拉起服务）——
     * 它保证的是"客户端在服务准备好 accept 之前就能连上"，
     * 连接排在内核 backlog 里，服务起来后一次收走。dinit 文档也这么说。 */
    /* log-type=file 的落点。NULL = 没有（默认走 journal）。
     * 属主/权限只在首次创建时生效，已有文件不 chmod —— 一个 init 不该
     * 在开机时悄悄改掉别人正在写的日志的权限。 */
    const char *log_file;
    unsigned    log_mode;           /* 八进制，默认 0644 */
    uid_t       log_uid;
    gid_t       log_gid;

    const char *sock_path;
    unsigned    sock_mode;          /* 八进制权限，默认 0666 */
    uid_t       sock_uid;           /* (uid_t)-1 = 跟着 hinit 所有者的用户 */
    gid_t       sock_gid;           /* (gid_t)-1 = 跟着用户的主组 */

    /* smooth-recovery：意外退出就地重拉，状态不变、依赖者不动。
     * 只对 process / bgprocess 有效；oneshot 没有"意外退出"这回事，
     * scripted 的重拉等于重跑脚本，语义上就是普通 restart。 */
    int smooth;

    /* 运行期：激活 socket 的 fd。由 svcmgr 在启动时建好并一直持有 ——
     * 服务重启时复用它，否则"排队中的连接"会随服务重启一起丢，
     * 客户端看到的是一次莫名其妙的断开。-1 = 没有或没建。 */
    int         sock_fd;

    /* 运行期：这个路径确实是本进程 bind 出来的。
     * 只有它为真才允许 unlink —— 配了 socket-listen 但 sock_open 失败
     * （路径被别人占着、或者根本是个普通文件）时，路径上不是我们的东西，
     * 退出清理不能顺手删掉。 */
    int         sock_owned;

    /* 运行期：起过至少一次。prepared-by 靠它区分"首次启动"（准备工作还没做过，
     * 不用重做）和"重启"（准备工作必须重来）。 */
    int ever_up;

    /* 运行期：prepared-by 的传播已经发出去了，正在等准备工作停干净。
     * 没有它，reconcile 每一轮都会重新发一次停止请求 —— 准备服务永远
     * 停在 STOPPING 里反复重启。 */
    int prep_pending;

    /* ---- 身份与限额 ----
     * 全在 exec 之前落进子进程，由 prim 的 child_limits() 统一执行。
     *
     * 用 uid_t/(gid_t)-1 当哨兵，不用 0：uid 0 就是 root，
     * 拿 0 表示"没配"会让"显式要求 root"和"没写这一行"无法区分，
     * 而这两件事在审计时的分量完全不同。 */
    uid_t       run_uid;
    gid_t       run_gid;
    /* dinit 的 load-options：export-passwd-vars / export-service-name。 */
    bool        export_svc_name;
    bool        export_passwd_vars;
    /* run-as 写的是名字时留一份。dinit 用名字会走 initgroups（把用户该有的
     * 附加组都给他），用纯数字则不动附加组；只记 uid/gid 的话这两条路
     * 就没法区分了。空串 = 没配或写的是数字。 */
    char        run_user[CFG_MAX_NAME];
    int         nice;              /* SPAWN_INT_UNSET = 不设 */
    int         oom_adj;           /* 同上 */
    long        nofile_soft;       /* -1 = 不设 */
    long        nofile_hard;       /* -1 = 跟 soft 一样 */

    /* dinit 的 rlimit-core / rlimit-data / rlimit-addrspace。
     * 各一对 soft/hard，-1 = 没配；解析期把"只写一个值"展开成 soft == hard。
     * core 特别提一句：0 是合法配置（禁 core dump），所以哨兵只能用 -1。 */
    long        rl_core[2];
    long        rl_data[2];
    long        rl_addr[2];

    /* no-new-privs。run-as 只决定"我是谁"，挡不住服务里跑一个 setuid
     * 程序把权限提回去；这条补的是后者，两者合起来才是完整的降权。 */
    int         no_new_privs;
    int         sig_proc_only; /* signal-process-only：只发主进程 */
    caps_iab_t  caps;         /* capabilities：IAB 三向量，set=0 表示没配 */
    secbits_t   secbits;      /* securebits：capabilities 的配套 */

    /* ioprio，编码见 prim.h 的 HINIT_IOPRIO_*；-1 = 没配。 */
    int         ioprio;
    unsigned long pids_limit;
    double      cpus;
    /* 配额是否真的生效了：位图，1 = pids, 2 = cpu。
     * 和 iso 一样，降级必须能被读出来 —— 写了 pids-limit=64 而内核不支持，
     * 运维不该靠猜"到底限没限住"。 */
    int         cg_limits;
    /* 配额降级只说一次。和 cg_warned 分开：那是"没有笼子"，
     * 这是"有笼子但限不住"，两件事各自都要留一次痕。 */
    int         quota_warned;
    int         cg_warned;            /* 降级日志只说一次：重启循环里不刷屏 */

    /* 降级手段：没有 cgroup 时，靠进程组。
     * 子进程在 prim_spawn 里 setsid()，所以它自己就是组长，pgid == pid。
     * 局限写清楚：孙辈如果自己 setsid() 就逃出这个组，杀不到 ——
     * 这正是 cgroup 比进程组强的地方，也是降级必须留痕的原因。 */
    pid_t       pgid;
    /* 从 pid-file 读出来的真身。0 = 没有 pid-file 或还没读过。
     * 停止时要清 —— 不清的话下次启动会拿着一个已经死掉的旧 pid 去判活，
     * 而那个 pid 可能已经被系统分配给别的进程了。 */
    pid_t       daemon_pid;

    /* ---- 停止宽限期 ----
     * 不理 SIGTERM 的服务否则会永远停在 STOPPING，而且 start 也救不回来
     * （pilot_start 见 cur != DOWN/FAILED 就幂等返回）。deadline 是这条
     * 死路的唯一出口，所以它必须是运行时状态，不能靠调用方记得。 */
    uint64_t    start_deadline_ms;    /* oneshot 启动超时的时刻；0 = 没在计时 */
    uint64_t    stop_deadline_ms;     /* 该送 SIGKILL 的时刻；0 = 没在停 */
    stop_cause_t stop_cause;          /* 为什么在停（升级是"怎么停的"，不是新原因） */
} service_t;

/* 激活 socket：由 svcmgr 在建服务表之后建一次、退出时删一次。
 * 失败要能被调用方看见 —— 配了 socket-listen 却拿不到 fd 3 的服务，
 * 起来之后第一件事就是 accept 一个不存在的 fd。 */
int  sock_open(service_t *s);
void sock_close(service_t *s);

/* 这个路径上有没有活着的监听者：1 有，0 没有（残留文件），负 = 判断不了。
 * control_listen 用它决定"能不能删掉路径上那个旧 socket"—— 一个 init
 * 不能因为要重建自己的入口，就把别人的入口拔掉。 */
int  sock_path_live(const char *path);

const char *svc_id_backend(void);   /* "nss" 或 "file"，glibc 动态构建才有 NSS */
void       svc_prepare(service_t *s);
service_t *svc_find(service_t *svcs, int n, pid_t pid);
service_t *svc_find_by_name(service_t *svcs, int n, const char *name);
service_t *svc_find_name(service_t *svcs, int n, const char *name);
void       svc_log(const service_t *s, const char *fmt, ...)
                  PRINTF_FMT(2, 3) NONNULL(1, 2);

/* ==================== 从 /etc/hinit.d 加载 ==================== */
/*
 * 一个文件一个服务，文件名（去 .conf）就是服务名。
 *
 *   # 整行注释；不支持行尾注释（引号里出现 # 会有歧义）
 *   type = process            # process | oneshot
 *   command = /bin/sh -c "echo tick; sleep 1; exit 0"
 *   restart = always          # never | on-fail | always，默认 never
 *   restart-delay = 500       # 毫秒，整数，默认 0
 *   restart-max = 3           # 0 = 无限，默认 0
 *   stop-timeout = 3000       # 毫秒，SIGTERM 后等多久送 SIGKILL，默认 3000（写 0 也是默认）
 *   depends-on = db network   # 空格分词；process 依赖必须 UP，oneshot 依赖必须已完成
 *
 * 未知键直接报错。拼错的 restarts = always 若被静默忽略，
 * 结果就是服务永不重启，而日志里什么都没有 —— 这种问题查三天。
 */


typedef struct {
    service_t svcs[CFG_MAX_SERVICES];                 /* 连续，可直接喂 reconcile */
    int       n;

    /* cfg_parse 的存储：svcs[i].name / svcs[i].argv 指向下面 */
    char  names[CFG_MAX_SERVICES][CFG_MAX_NAME];
    char  args [CFG_MAX_SERVICES][CFG_MAX_ARGS][CFG_MAX_ARG_LEN];
    char *argv [CFG_MAX_SERVICES][CFG_MAX_ARGS + 1];
    char  stop_args[CFG_MAX_SERVICES][CFG_MAX_ARGS][CFG_MAX_ARG_LEN];
    char *stop_argv[CFG_MAX_SERVICES][CFG_MAX_ARGS + 1];
    char  depstr[CFG_MAX_SERVICES][CFG_MAX_DEPS][CFG_MAX_NAME];
    char  consstr[CFG_MAX_SERVICES][CFG_MAX_NAME];   /* consumer-of 的服务名 */
    char  envstr[CFG_MAX_SERVICES][CFG_MAX_ENV][CFG_MAX_ARG_LEN];
    /* load-options 生成的变量（DINIT_SERVICE + export-passwd-vars 的六个）。
     * 存在这里而不是每次启动现算：算错了要在加载期报出来，而不是等到
     * 某个服务起不来的时候才从环境里反推。 */
    char  envload[CFG_MAX_SERVICES][8][CFG_MAX_ARG_LEN];
    int   nenvload[CFG_MAX_SERVICES];
    char  workdir[CFG_MAX_SERVICES][CFG_MAX_ARG_LEN];
    char  pidfile[CFG_MAX_SERVICES][CFG_MAX_ARG_LEN];
    char  chainto[CFG_MAX_ARG_LEN];
    char  sockpath[CFG_MAX_SERVICES][CFG_MAX_ARG_LEN];
    char  logfile [CFG_MAX_SERVICES][CFG_MAX_ARG_LEN];
    char  befstr[CFG_MAX_SERVICES][CFG_MAX_DEPS][CFG_MAX_NAME];
    char *envp  [CFG_MAX_SERVICES][CFG_MAX_ENV + 12];  /* 默认 3 + 配置 8 + load-options 7 + NULL */

    /* 目录依赖：槽 0 = depends-on.d，槽 1 = waits-for.d。空串 = 没写。
     * 值是目录路径，相对 conf 所在目录；以 '/' 开头的按绝对路径。 */
    /* 三个目录槽：depends-on.d / waits-for.d / depends-ms.d */
    char  depdir [CFG_MAX_SERVICES][3][CFG_MAX_NAME];
    int   ndepdir[CFG_MAX_SERVICES];
    /* 目录里找不到的依赖条数。为 0 说明所有钩子都对得上；
     * 非 0 时由调用方打一行 warn —— 这不是错误，是包卸载后的正常残留。 */
    int   nwarn;
} config_t;

/* 把一份服务定义解析到 cfg 的第 idx 槽。成功 0；失败 -EINVAL，err 里是 "line N: 原因"。
 * 不分配内存、不碰文件系统。 */
int cfg_parse(config_t *cfg, int idx, const char *name, const char *body,
              char *err, size_t errlen);

/* 按 envstr 重建 envp（默认 3 项 + 配置项）。reload 搬完存储要重调一次：
 * envp 里的指针必须指向本表自己的缓冲，不能留在临时表上。 */
void cfg_build_envp(config_t *cfg, int idx);

/* 把 dep_names 解析成 dep_idx，并检查：名字存在、不依赖自己、无环。
 * 必须在 cfg_load_dir 之后、reconcile 之前调用一次。
 * 失败信息示例："web: 依赖 'db' 不存在" / "依赖成环: a -> b -> a"。 */
int cfg_resolve(config_t *cfg, char *err, size_t errlen);

/* 解析 dir 下所有 *.conf（末尾会自动 cfg_resolve）。
 * 目录不存在 → 0 个服务；任一文件失败 → 报错并带文件名。 */
int cfg_load_dir(config_t *cfg, const char *dir, char *err, size_t errlen);

/* 读 depends-on.d / waits-for.d / depends-ms.d 三个目录，每个文件名算一条
 * 依赖。住在 svcdeps.c：它和依赖解析是同一个变更理由，而 svcdef.c 顶到
 * 单文件上限了。 */
void cfg_load_dep_dirs(config_t *cfg, int idx, const char *dir);

/* ==================== v0.1 内置表（无 /etc/hinit.d 时用） ==================== */
service_t *services_builtin(int *out_n);

#endif
