# 与 dinit 的差异清单

对照对象：`davmac314/dinit`，`v0.23.0-16-gf719305`（2026-12-20 拉的 HEAD），
规格来源是 `doc/manpages/dinit-service.5.m4` 和 `src/includes/load-service.h`，
不是二手文档。

这份清单存在的理由：hinit 的主线是"逐项补齐 dinit 兼容面"，但在拿到上游源码
之前，所有语义都是凭记忆和文档推断的 —— `stop-timeout` 单位搞反就是这么来的
（dinit 是秒，hinit 当时按毫秒实现，`stop-timeout = 10` 得到 10 毫秒）。
现在每条差异都能指到上游的行。

图例：**已修** = 代码已改并有测试钉住；**未做** = 仍是不兼容；
**不成立** = 原先判断错了，上游和 hinit 其实一致。

## A 级：dinit 的配置文件在 hinit 上直接用不了

### A1. `restart` 的取值零交集 —— 已修

```
dinit:  restart = {yes | true | on-failure | no | false}
hinit:  restart = never | on-fail | always
```

一个取值都不重叠。修复前实测把 dinit 风格的服务文件喂给 hinit：

```
$ hinit --user
[hinit] fatal: web.conf:3: restart 只接受 never|on-fail|always，得到 'yes'
```

第 3 行就停了。而且 hinit 的 `tests/test_config.c` 当时把 `restart = yes` 当作
"非法值"来断言 —— 那条测试正在锁死这个不兼容。

**已修**：两套取值全认（`never|no|false` / `on-fail|on-failure` /
`always|yes|true`），`tests/test_syntax.c` 的 `t_dinit_values` 逐条钉住映射，
非法值（`maybe`）仍然报错。dinit 的默认值取决于编译期 `DEFAULT_AUTO_RESTART`，
hinit 的默认仍是 `never`。

### A2. 依赖键的分隔符 —— 不成立

这条原先是判断错误，留在这里是因为错法值得记。

当时的推理：manpage 写的是 `\fBdepends\-on\fR: \fIservice-name\fR`（冒号），
hinit 的文档里都是 `depends-on = db`（等号），于是断定 hinit 只认等号、
dinit 配置第一行依赖就会被拒。

实际 `src/svc/svcdef.c` 里的切分是：

```c
char *eq = k + strcspn(k, "=:");
```

`=` 和 `:` 从第一版就都认，错误文案本身写的就是"缺 '=' 或 ':'"。实测：

```
$ cat web.conf
type = process
command = /bin/sleep 5
depends-ms: db

[hinit] 用户实例：2 个服务
[db] up       desired=up restarts=0 pid=0  up (internal)
[web] up       desired=up restarts=0 pid=10673  started
```

冒号和等号都能用，`depends-ms: db` 正常工作。

**教训**：从文档的排版推断实现行为，和从 README 推断代码一样不可靠。要断言
"hinit 不认 X"，得去 `svcdef.c` 的解析器里看一眼，或者跑一次。

### A3. 时间单位：秒 vs 毫秒 —— 已修

| 键 | dinit | hinit（修前） | hinit（现在） |
|---|---|---|---|
| `stop-timeout` | 秒，默认 **10** | 毫秒，默认 3000 | 秒，默认 **10** |
| `start-timeout` | 秒，默认 **60** | 毫秒，默认 60000 | 秒，默认 **60** |
| `restart-delay` | 秒，默认 **0.2** | 毫秒，默认 0 | 秒，默认 **0.2** |

默认值来自 `configs/mconfig.Linux` 的 `DEFAULT_START_TIMEOUT=60`、
`DEFAULT_STOP_TIMEOUT=10`。

修复前 `stop-timeout = 10` 意味着"发出停止信号 10 毫秒后 SIGKILL"，日志上只会
显示"停得很干净"，实际每次都没优雅退出过。

**已修**：`lex_ms()` 改名 `lex_duration()`，**裸数字按秒**，认 `ms` / `s` / `m`
后缀和小数。三个默认值从 `pilot.c` 的三目表达式（`s->stop_timeout_ms ?
s->stop_timeout_ms : 3000`）挪回 `svcdef.c` 的默认值区 —— 配置层看不见的默认值
等于没有默认值。

写毫秒要带后缀：`stop-timeout = 500ms`。

### A4. dinit 支持小数秒 —— 已修

`restart-delay = 0.2`、`start-timeout = 1.5` 是合法写法。修复前 `lex_ms()`
只接受整数（`strtoull`），`0.2` 报"不是非负整数"。

**已修**：`strtod` + 向上取整到毫秒。`0.0005s` 得 1ms 而不是 0 —— 0 在 hinit
里是"不限"，那是个语义陷阱。

## B 级：键名和值格式不同

| 项 | dinit | hinit | 状态 |
|---|---|---|---|
| 重启上限 | `restart-limit-count`，默认 **3** | `restart-max` / `restart-limit-count`，默认 0（不限） | 键名和窗口**已修**；默认值仍是 0 |
| 重启窗口 | `restart-limit-interval`，默认 **10 秒** | 同名键，默认 **10 秒** | **已修** |
| 终止信号 | `term-signal = TERM`（无 `SIG` 前缀），还有 `none` | 只有 `SIGTERM` 形式 | **已修** |
| OOM 调整 | `oom-score-adj` | `oom-adj` | **已修**（别名） |
| `nice` 越界 | 钳制到系统范围，**不报错** | 报错拒绝 | **已修** |

`restart-max` 和 `restart-limit-count` 不只是名字不同：dinit 限的是**一个时间
窗口内的重启次数**（默认 10 秒内 3 次），hinit 限的是**连续次数**，没有窗口。
一个每 11 秒崩一次、每次都重启的服务，在 dinit 下永远不受限，在 hinit 下
`restart-max = 3` 会把它停掉。

**已修**：键名别名照认，而且限的是"窗口内次数"而不是"连续次数"。窗口到期
计数归零，所以"偶尔崩一次"的服务永远攒不到上限。

实测对照（`restart-limit-count = 1`、`restart-delay = 3`、每次启动立刻退出）：

| `restart-limit-interval` | 11 秒后 restarts | 是否放弃 |
|---|---|---|
| 2 秒（比重启间隔短） | 3 | **否** —— 每次崩都在新窗口 |
| 30 秒（比重启间隔长） | 2 | **是** —— 第二次就在同一窗口内超限 |

修复前两种配置都在第二次崩时放弃，因为数的是"连续几次"。

**启动超时也走同一条判据**。第一版只改了 `pilot.c` 的三处（普通崩溃、exec
失败、smooth 恢复），漏了 `sched.c` 的两个启动超时分支（`S_STARTING` 的
scripted、`S_UP` 的 oneshot）—— 它们还留着 `s->restarts > s->restart_max`。
结果是同一份配置在"普通崩溃"下按窗口计数、在"启动超时"下按连续次数，两条
路径对同一个 `restart-limit-count` 给出不同结论。现在判定函数导出成
`pilot_restart_over_limit()`，五个调用点全走它。

oneshot 侧的对照（`start-timeout = 1`、`count = 1`、进程每次超时）：

| 窗口 | 8 秒后 restarts | 是否放弃 |
|---|---|---|
| 2 秒（比重启间隔长） | 2 | 是 |
| 1 秒（比重启间隔短） | 4 | 否 |

把两处调用退回旧判据，第二行立刻变成"2 次就放弃"—— 这正是修复前行为。

唯一剩下的差异是**默认值**：dinit 默认 `restart-limit-count = 3`，hinit 保持 0
（不限）。改成 3 会让"没配重启上限"的服务莫名停掉，这是行为变更，不在这次
范围里。

`term-signal` 修复后带不带 `SIG` 前缀都认，`none` 表示一个信号都不发
（`s->term_sig = -1`，`pilot_stop` 直接进超时等 SIGKILL）。`none` 不能用 0 表示
—— 0 是"没配 → 默认 SIGTERM"，两者混在一起会让 `none` 悄悄变回 SIGTERM。

`nice` 越界现在是钳制：`nice = 25` 得 19，不报错。报错会拒掉一份本来能跑的
配置。

## C 级：语义差异

### C1. `run-as` 用名字时，附加组该给还是该清 —— 已修

```
dinit:  名字 → group 设为主组，附加组按 group 数据库初始化（initgroups）
        数字 → group 保持不变，所有附加组丢弃
hinit:  修前不管名字还是数字，一律 setgroups(0, NULL) 清空
```

hinit 原来的做法"安全优先"（避免留在 root 的附加组里）没错，但把服务该有的组
也一起丢了：`run-as = postgres` 的服务拿不到 postgres 的附加组，读写组可写
文件会失败。

**已修**：写名字走 `initgroups`，写数字仍 `setgroups(0, NULL)`。`service_t`
里多存一份 `run_user`（用户名），空串 = 写的是数字或不写 —— 没有名字可查时
不该去猜附加组。

分流规则：**只有静态 glibc 不定义 `HINIT_USE_NSS_GROUPS`**，它走
`fill_groups_local()` 自己读 `/etc/group`；其余构建（glibc 动态、musl 动态与
静态）都走 libc 的 `initgroups`。

「静态 glibc 用不了」这个说法太满。glibc 2.34 起 files / dns 后端已经编进
libc，静态链接调 `initgroups` 只有一个「requires at runtime the shared
libraries」的通用警告，实测能跑（`docs/identity.md` 有命令与输出；早先这里
写的「`-Wl,--fatal-warnings` 会挡下来」更是不成立，那个 flag 从来没有加进
构建，拦下它的是「这个 target 不传 `nss_args`」）。真正的边界是外部后端：
ldap / sss / winbind 仍要运行时 `dlopen` `libnss_*.so.2`，initramfs 里没有。

musl 也走 libc 是为了和 dinit 语义对齐：dinit 的 `run-as` 写名字时要求"按
系统组数据库初始化附加组"，musl 上编出来的 dinit 用的就是 musl 的
`initgroups`（内部会问 nscd、再自己读 `/etc/group`）。代价是一个卡住的服务端
能阻塞 spawn，和 dinit 相同。两条路径对外行为必须一致，和 `lookup_user` 是
同一个原则，详见 [identity.md](identity.md)。

NSS 路径下 `initgroups` 失败时退回"只有主组"（`setgroups(1, &gid)`），不报错：
少给组服务会自己跑不起来，比 init 直接拒绝启动要好。

### C2. `start-timeout` 超时之后做什么 —— 已修

```
dinit:  向进程组发 SIGINT，进 stopping 状态，再受 stop-timeout 约束
hinit:  修前直接 SIGKILL 并判 S_FAILED
```

dinit 的路径给了服务一个"启动太慢，收手吧"的机会；hinit 直接宣布失败，
进程还在跑，要靠后续 stop 兜。

**已修**：超时只做三件事 —— 发 SIGINT、进 `S_STOPPING`、起 stop-timeout。
重试还是放弃不在这里决定。

决策放在哪，是这条的正题。dinit 用 `will_restart` 标志位，那是 job 模型的产物
（stop job 结束时要知道"完了之后干嘛"）。hinit 没有 job，所以按 reconcile 的
规矩来：**是 reconcile 的返回值，不是状态**。

- 进 `S_STOPPING` 时把 `stop_cause` 写成 `SC_START_TIMEOUT`（"为什么停"是事实，
  放 (态, 理由) 里名正言顺）
- `case S_DOWN:` 开头看到这个 cause 就结算一次：`restarts++`，按
  `restart == RS_NEVER` 或窗口判据决定 `settled = 1`（放弃）还是
  `next_ms = now + backoff`（退避重试）
- 下一轮 reconcile 看到 `desired == UP && !settled && now >= next_ms` 就拉起 ——
  这条判据本来就有，不需要新字段

**为什么不用"上一轮是 STOPPING、这一轮是 DOWN"做边缘检测**：第一版是这么写的，
实测发现 `STOPPING → DOWN` 有一半出口在 SIGCHLD 路径里（`pilot_on_exit`），
根本不经过 reconcile 的 switch，边缘检测全漏。`stop_cause` 是持久标记，落 DOWN
之后还在，按它结算一处覆盖六个出口。

管理性停止（人为 stop、硬依赖没了）不记账 —— 这也是 `stop_cause` 存在的意义，
光看 `desired` 分不出"管理员停的"和"自己崩的"。

**同一条路上还修掉一个会让 PID 1 直接死的 bug**：`sched.c` 的 scripted 分支
原来从 `S_STARTING` 出发调 `W_START_EXPIRED`，而状态表里只有 `S_UP →` 那一条边。

```
[s] starting ... start script running
hinit: 非法转换 starting --start-expired--> ?（表里没有这条边）
hinit: state.c:158: state_go: Assertion failed.
```

debug 构建直接 abort；release 构建里 `(void)` 吞掉返回值、`start_deadline_ms`
已经清零 —— 服务永久卡在 starting，不再有任何事件能推动它。现在两个起点都在表里，
终点统一是 `S_STOPPING`。

**SIGINT 发给整个进程组，不是只发主 pid。** dinit 的原话是 "send SIGINT to the
service's process group"。第一版写成 `prim_kill(s->pid, SIGINT)`（只发一个 pid），
`sh -c 'worker & wait'` 这种写法里 worker 收不到，它会一直跑到 stop-timeout 才被
SIGKILL —— 等于把 SIGKILL 推迟了几秒，这个服务从来没有过"收手的机会"。

现在 `signal_service()` 先 `kill(-pgid, SIGINT)`，组不在了才退回打单个 pid。
子进程在 `prim_spawn` 里 `setsid`，`pgid == pid`，所以 `-pgid` 打不到 init 自己。

对照（主进程忽略 INT、子进程响应 INT）：

| 信号目标 | 1.2 秒后组内 |
|---|---|
| 只发主 pid | `python3 Ss` + `sleep S`（子进程还活着） |
| 发整个组 | `python3 Ss` + `sleep <defunct>`（子进程已死） |

附带一个反直觉的坑：用 `sh -c 'sleep 300 & wait'` 测这条是测不出来的 —— POSIX sh
在非交互模式下让**后台作业默认忽略 SIGINT**，单播和组播的结果一模一样。测试
必须自己构造"主进程忽略、子进程响应"的组合。

实测（`restart-limit-count = 1`、窗口 10 秒）：

| 场景 | 结果 |
|---|---|
| oneshot + `sleep 30`，start-timeout 1 秒 | SIGINT → 立刻退 → down → retry in 200ms |
| oneshot + `trap "" INT`，stop-timeout 1 秒 | SIGINT 被忽略 → `stop timeout -> SIGKILL` → giving up（restart=never） |
| scripted + `sleep 30`，start-timeout 1 秒 | 不再 abort，走同一条路，第 2 次 giving up |
| scripted + `/bin/true` | 正常 `start script ok -> up` |

**残留限制：自己 `setsid` 的孙子跑不掉。** 组播覆盖的是"留在服务进程组里"的
后代。孙子要是自己调了 `setsid`，它就换了 pgid，`kill(-pgid)` 打不到它 —— 这个
服务停掉之后它还在跑，init 既不知道也无从回收（除非 cgroup 在）。dinit 靠
cgroup 或 `run-in-cgroup` 处理这种情况，hinit 在无 cgroup 时是明确降级：
日志尾巴会打 `[pgroup: setsid children may survive]`，不假装清干净了。

这不是 C2 引入的，是"进程组当边界"这个选择的固有上限。要真收干净得上
pidfd 追踪或子孙扫描（`/proc` 扫 ppid 链），两者都要在孙辈 fork 前就注册，
成本远超收益 —— 用户态 init 在容器里本来就该让容器 runtime 的 cgroup 兜底。

### C3. hinit 没有的键（按为什么没有分）

**打算做，还没做**（都属于兼容缺口，不是设计取舍）：

| 键 | 卡在哪 |
|---|---|
**不做，理由是代价大于收益**：

| 键 | 为什么不做 |
|---|---|
| `pass-cs-fd` | 等于放弃自建 NDJSON 控制协议，改成继承 dinit 的 fd。控制协议是 hinit 自己的边界，不为了兼容让出去 |
| `no-setuid-fixup` 作为独立键 | dinit 里它**不是**独立键，是 `securebits` 的一个 flag。按 flag 实现（见"已经对上的"），不另开键 |
| `start-interruptible` `skippable` | 已实现，见 C9。两个键一起做才有意义：一个说"启动可以被打断"，一个说"被打断就算跑过了" |
| `kill-all-on-stop` | 关机脚本专用：停这个服务之前先给系统里**所有别的**进程发 TERM、再发 KILL。hinit 的关机流程已经在 `stop_all` 之后用 `kill(-1)` 兜孤儿（`pid1/init.c`），位置和意图一样；再给单个服务开这个口子，等于允许配置在非关机时刻删掉别人的进程 |
| `load-options` | dinit 用它在配置里做变量替换。hinit 的键值就是字面量，没有求值层 —— 加这个等于加一门小语言 |
| `always-chain` | hinit 把 `chain-to` 提到系统级并在 `boot_late()` 前无条件执行，行为已经等价，没有单独的服务级开关可说 |

## 已经对上的

| 项 | 状况 |
|---|---|
| `type` | dinit 五个：`process` `bgprocess` `scripted` `internal` `triggered`；hinit 全有，另有 `oneshot`（扩展） |
| `socket-listen` + `socket-permissions/uid/gid` | 一致，且都用 systemd 的 `LISTEN_FDS`/`LISTEN_PID` 协议 |
| 依赖键名 + 分隔符 | `depends-on` `depends-ms` `waits-for` `after` `before` `chain-to` `prepared-by` 全对，等号和冒号都认，`.d` 目录形式也对 |
| `command` / `working-dir` / `env-file` / `smooth-recovery` / `pid-file` | 一致 |
| `stop-command` | 一致（process / bgprocess / scripted 三种；前两种是「代替发信号」，见 C6） |
| `restart` / `term-signal` / `oom-score-adj` / `restart-limit-count` / `nice` | 取值与格式已按 dinit 补齐（见 A1、B 级） |
| `run-in-cgroup` | 已实现，但**语义是降级**：进了共享笼子之后它就不再是隔离边界（笼子里可能坐着别人），所以停止时不整笼杀、不删目录、不改限额，`iso` 如实报 `cgroup-shared`。日志在进入时打一行 `joining shared cgroup ... (not an isolation boundary)` |
| `ready-notification` | 已实现，`pipefd:N` / `pipevar:NAME` 都支持。`process` 型在收到字节前停在 STARTING，`start-timeout` 从这一刻算；不配 `start-timeout` 就是一直等（dinit 口径，不偷偷给默认值） |
| `rlimit-core/data/addrspace` `no-new-privs` `ioprio` | 已实现。`rlimit-*` 接受 `soft[:hard]` 和 `unlimited`；`ioprio` 四档 `none/idle/realtime:PRIO/best-effort:PRIO` |
| `log-type = file` + `logfile` `logfile-permissions` `logfile-uid` `logfile-gid` | 已实现 |
| `log-type = pipe` + `consumer-of` | 已实现，见 C10 |
| `log-type = buffer` + `log-buffer-size` | 已实现（环形缓冲 + `hinitctl catlog`），见 C11 |
| `runs-on-console` `starts-on-console` `shares-console` | 已实现，单例仲裁：系统只有一个 console，`runs`/`starts` 独占（有人占着就排队，不是失败），`shares` 既不挡人也不被挡；三种互斥，后写的赢。配了 console 就 `PRIM_OUT_NONE`（dinit 同样规定 `log-type` 对 console 服务无效）。**`/dev/console` 打不开时配置期直接报错**，不让服务在表里静静躺着 down |
| `unmask-intr` | 认，不需要做事：hinit 从不屏蔽 SIGINT，spawn 时全部复位成 `SIG_DFL`，行为本来就等于"未屏蔽" |
| `starts-rwfs` | 认，不需要做事：它的意思是"此刻可以去建控制 socket / 记 wtmp"，而 hinit 的控制面在启动时就建好了，时点本来就对 |
| `capabilities` `capabilities +=` | 已实现，dinit 的 IAB 三向量原样搬家：`^cap` 同时进 I 和 A（"给非特权进程一个能力"的写法）、`%cap` 只进 A、`!cap` 进 B（从 bounding 砍掉）、裸 `cap` 只进 I。名字带不带 `CAP_` 都认，大小写不敏感；`all` 展开成内核当前的全部位。不链接 libcap —— capset / PR_CAPBSET_DROP / PR_CAP_AMBIENT 三步直接调，顺序在 `capiab.c` 里写明（先砍 bounding、再设 I、最后抬 A；反过来做会拿到一串 EPERM，而每一项本来都能成）。它和 `no-new-privs` 一起配是对的：ambient 在 exec 后仍在，no-new-privs 只是不许 exec 再拿新的，两者不打架 |
| `signal-process-only` | 已实现，按 dinit 原话"任何时候发信号都只发主进程"（不只是停止）：停止、硬杀、清场三条路径都不碰进程组和笼子。**它同时改了停止的完成判据** —— 主进程死了就算停完，组里剩下的变孤儿。不改的话配了这个键的服务永远停在 STOPPING：键说"后代归我管"，那里说"必须等后代死光"，两句直接打架。落 DOWN 时日志带 `descendants left running (signal-process-only)`。**边界：`signal-process-only` 去掉的是「进程组」这个集合，不是「服务进程」。**`pid-file` 声明的那个 pid 是服务的身份（单个进程），两条路径都要发；否则表里写着 `down`、机器上还跑着那个服务 —— 那正是 hinit 最反对的状态。上一版在 `pilot_stop()` 的组分支里 `return`，把 pid-file 那段一起跳过了，于是软停不碰真身、硬杀照杀，同一个键在两条路径上理解不一样 |
| `securebits` `securebits +=` | 已实现，dinit 的三族原样搬：`keep-caps` / `no-setuid-fixup` / `noroot`，各可加 `-locked` 后缀。`NO_CAP_AMBIENT_RAISE` 不开放 —— 那个位和 `capabilities` 的 ambient 抬升直接对冲，两个键一起配等于在配置里互相拆台。验证方式见 C5 |
| `inittab-id` `inittab-line` | **明确报错**。这两个键唯一用途是把 getty 注册进 utmp；glibc 的 utmp 在 musl 下没有，静态构建还要拖 NSS。认了不写等于宣称做了没做的事，同 `log-type = pipe` |

### C4. `capabilities` 与 `no-new-privs` 同时配时的顺序

`capiab.c` 在 prim 的子进程里排在 `no-new-privs` **之前**，也在降权之前。
理由不是风格：三步内核操作都要 CAP_SETPCAP，降权之后就没有了；而
`no-new-privs` 的语义是"从这里开始不再获得新特权"，把"给服务一个 ambient
能力"放在它后面，读起来就是自相矛盾 —— 虽然内核对 capset 本身不设这道闸。

`securebits` 一族（`keep-caps` / `no-setuid-fixup` / `noroot` 及各自 `-locked`）
仍未做：它是 `capabilities` 的配套，但内核不提供读回接口，无法像 IAB 那样
从 `/proc/self/status` 验真值 —— 只写不验的键，宁可不加。

### C11. `log-type = buffer` + `log-buffer-size` + `catlog`：攒在内存里，谁来看

和 C10 的 pipe 是两条不同的路，别再混：pipe 是**有第二个进程在消费**，
buffer 是**没人消费、等控制面来查**。所以 buffer 不再等于统一日志的别名 ——
那是个偷懒的等价，加 `log-buffer-size` 的时候会立刻露馅（改了容量却没有任何
东西跟着变）。

四条设计：

1. **环形，满了覆盖最旧的。** 留的是"最近发生了什么"，不是"最早那几行装满了
   就再也不记"。后者在长跑服务上等于日志停在开机那一刻。
2. **单行超过整个容量时只留尾部。** 整条丢掉的话，报错信息（通常在后半句）
   一起没了；半行也比没有强，而且拼接逻辑保证不会出现半条记录。
3. **`catlog` 一次只回 4 KiB，所以只给尾部整行。** 被切半的第一行直接丢弃 ——
   吐一行残缺的日志比不吐更误导。真截断了就带 `"truncated":true`，
   不假装那是全部。
4. **日志内容是外部进程写的字节流，进 JSON 前必须转义。** 一个带引号或裸
   控制字符的日志行会把这一整条 NDJSON 弄坏，而控制面是"一行一条" ——
   坏一行不是丢一条日志，是让这次读取卡在半条记录上。`< 0x20` 转 `\u00XX`，
   `>= 0x80` 原样透传（不假装它是 UTF-8，转码也做不到）。

**踩到的真 bug：`OUT_BUFFER` 在 `pilot_start()` 里落到了 `PRIM_OUT_NONE`。**
存储层、（配置）解析层、控制面全都对，但服务的 stdout 直接进了 `/dev/null` ——
`catlog` 永远返回空，而且"空"和"还没写"分不开。只有端到端判据能抓到它，
单测（直接调 `log_buf_append`）会一路绿。教训：**新增一种 out_mode 必须回头
把 spawn 那边的三处 `om` 选择一起改**（`pilot_start` 与两处重拉路径）。

**reload 时搬指针，不复制。** `log_ring` 是 `malloc` 的，`svc_rt_move` 是表内
搬槽 —— 直接搬地址，然后把源指针清空。复制就成了两块内存各自持有半份历史，
而且源槽被回收时连同目标那份一起 `free` 掉。

**第一版把"最新"写成了"最旧"。** `log_buf_read` 是从最旧字节开始拷 cap-1 的，
`catlog` 直接拿它当"尾部"用 —— 缓冲 4000、只给 1 KiB 时，返回的是早已过时的
一段，还带着 `truncated=false`。第 12 组当时没抓到，因为它用的服务容量只有
100 字节，一次装得下，两种实现的结果一模一样。现在分两个函数：
`log_buf_read`（全量 dump，从旧到新）和 `log_buf_tail`（最近一段，起点对齐到整行）。

**行边界是第二层。** 环形按字节覆盖，最旧位置可能落在某行中间，读出来就是
一句残句。`log_buf_tail` 从截断点往后挪到"前一字节是 `\n`"的位置；挪到尾巴都
没找到就返回空 —— 宁可什么都不给，也不给半行。这条判据不能只测一个容量：
某个容量可能恰好对齐，判据就成摆设，所以扫 31..47 共 17 个容量。

**日志的字节进不了 JSON 字符串。** 原来直接塞、只转义 `<0x20`，对 `>=0x80`
原样透传 —— 那个理由（"不假装日志是 UTF-8"）本身没错，但结论错了：JSON 字符串
要求合法 Unicode，一个孤立的 `0xFF` 就让整条 NDJSON 解析失败。而不合法字节
没有"正确"的转义（`\u00ff` 是把字节改写成 U+00FF，`U+FFFD` 是静默丢信息）。
改成 Base64：任意字节无损、协议安全。`hinitctl catlog` 解码后原样写 stdout。

**`reload` 的历史只跟着 buffer 这个模式走。** `log_ring` 是 malloc 的，搬地址不
复制；但只在两边都是 `OUT_BUFFER` 时才搬。`log-type` 改掉还留着这份历史，
改回来时一屏过期日志会突然重现，看起来像"服务刚写过"。模式变了就把旧的还掉。

判据：单测 34 checks（容量解析含溢出与 0、环形覆盖、旧→新顺序、tail 取尾部与
行首对齐、超长行留尾部、小缓冲补 NUL、空缓冲返回 0）+ `test_control` 57 checks
（含 0xFF 字节经 Base64 无损往返、输出缓冲过小时返回 -ENOSPC 而不是下溢越界）
+ 集成第 12 组（两行都拿到且顺序对、容量真的在顶掉最旧的、**600 字节的序列只
返回最后 512 字节**、reload 换模式后旧历史不复活、非 buffer 服务和非存在服务都
明确报错、buffer 内容不进统一日志）。注入过三处确认会 FAIL：读起点固定成 0、
跳过行对齐、reload 无条件搬 ring。

### C10. `log-type = pipe` + `consumer-of`：管道归 hinit，不归任何一边

一条管道把一个服务的输出（1/2）接到另一个服务的标准输入（0）。管道归 hinit
所有，两端都常驻在 `service_t` 里（`log_r` / `log_w`），启动时各 `dup` 一份
给对应的子进程，repo 里那两根不交出去。

**为什么常驻而不关：** 服务重启要复用同一条管道。每次都新建的话，消费者手里
还是旧的读端，被消费的那个下次写就是 EPIPE，而且它自己不知道 —— 症状是
"日志服务活着但什么也收不到"，而原因在另一个进程的文件描述符表里。

**代价：消费者永远读不到 EOF。** 这是有意的，不是漏了关。要 EOF 就得允许
管道被换，换了就对端断了 —— 两件事只能选一件，而"日志流"这个语义不需要 EOF。

**校验三条都在配置期**（`svclog.c` 的 `log_check_cfg`，放在 `cfg_load_dir` 末尾，
和 console 三键同一个理由：`log-type` 和 `consumer-of` 谁先写不定）：

1. `consumer-of` 指向的服务必须存在；
2. 它必须 `log-type = pipe`（否则消费者拿到的是 `/dev/null`，日志永远空 ——
   "空的"和"还没来得及写"在日志里分不开，这是最难查的那一类）；
3. 消费者只能是 `process` / `bgprocess`（scripted 跑完就退，接不住一条持续的流）。

名字在**配置期**就解析成 `cons_src` 指针：`pilot_start()` 的签名里只有
`service_t *s`，拿不到整张表，运行期按名字扫全表既慢又要多传一个参数。
配置加载完成后 `svcs` 数组不再搬，指针稳定。

判据一条就够，但必须是端到端的：`w` 输出 `hello-from-w`，`c`（`head -1`）
把它写进文件，测试读文件比对内容。只判"配置解析没报错"的话，接错 fd 的实现
照样过。注入（不把写端交给子进程）确认转 FAIL。

### C9. `start-interruptible` / `skippable`

这对键分两半，落在两个不同的地方：

- **`start-interruptible` 在协调循环里**（`sched.c` 的 `S_STARTING` 分支）。
  启动中被要求停，配了就**现在** SIGINT 打断，没配就等启动完成 —— `S_UP`
  那一轮自然会停。这不只是"少等几秒"：一个写到一半的 mkfs 被 SIGINT 打断，
  可能留下半成品。打断用 SIGINT 而不是 `term-signal`，因为 dinit 的口径是
  "取消启动"，不是"停一个已经跑起来的服务"。
- **`skippable` 在收尸里**（`pilot_on_exit` 的 scripted/STARTING 分支）。
  启动脚本被**外部** SIGINT 打断 = 这一步跳过、算启动完成（`up`）。

**没有加"这个 SIGINT 是不是我们发的"的标记。** 一开始加了，后来删了：
我们自己发的取消（stop 请求、启动超时）都先把状态推到 STOPPING，压根不进
skippable 那条分支 —— 走进那里看的就是 `cur == STARTING`。多一个标记只是摆设，
而摆设会让人以为它挡了什么。

判据三条，缺一条这组就是摆设：配了立刻断 / 没配的确实在等（否则一个"永远
立刻打断"的实现也能过）/ 启动超时后不是 `up`（`skippable` 不能吞我们自己的取消）。
第三条现在的状态机天然满足 —— 所以注入时得**绕过状态机直接写 `cur = S_UP`**
才演得出来，用 `state_go()` 注入会因为"STOPPING 到 UP 没有这条边"而注入失败，
看起来像测试通过。

### C8. STOPPING 落 DOWN 只能有一个出口

`pilot_stop_settle()` 是唯一出口，两处调用：主进程收尸（`pilot_on_exit`）和
协调循环的轮询分支（`sched.c`）。后者存在的理由是「主进程早就走了、没有人会
给我们送 SIGCHLD」—— `bgprocess` 的子孙不是 hinit 的子进程。

这条是 distro-ci 上一个 job 教出来的：那边的 `setsid` 没让 `sleep` 逃出进程组，
`pilot_on_exit` 走了「组里还有人」分支，于是 `pid-file` 从来没被读过，
`daemon_pid` 一直是 0。停止时没有目标可发，宽限期一到就重发一次 SIGKILL，
日志里七行 `stop timeout -> SIGKILL`，状态永远停在 `stopping`。两个修法缺一不可：

1. **`pid-file` 在 `pilot_on_exit` 里提前读。** 「组里还有人」和「真身还活着」
   两条分支都要用它；只放在后一条里读，前者命中时 `daemon_pid` 就是 0。
2. **轮询分支自己收尾。** 配了 `signal-process-only` 时停止判据只看主进程，
   主进程已经没了就该落 DOWN（日志带 `descendants left running`），
   而不是无限等一个不会来的 SIGCHLD。

本地和 ci 都是绿的，只有 distro-ci 红 —— 差别就在 `setsid` 是否真的让子进程
逃出组。所以第 9 组测试**故意不用 `setsid`**：真身留在组里，钉住这条最难的路径。

### C6. `stop-command` 在 process/bgprocess 上「代替」发信号

dinit 原话是 `instead of signalling the service process` —— 不是「发完信号再跑一下脚本」。
所以一旦配了这个键，一个 `term-signal` 都不发。

落地上的三个决定：

1. **`s->pid` 让位给停止脚本。** 收尸靠 `svc_find(svcs, n, pid)` 按 `s->pid` 匹配，
   脚本必须占这个位置才能收到 SIGCHLD。原服务的 pid/pgid 存进
   `stop_saved_pid` / `stop_saved_pgid`，宽限期到了靠它们清场。
2. **只跑一次**（`stop_ran`）。跑完原进程还活着也不能跑第二遍：重复 umount、
   重复删数据，比停得慢糟得多。原进程还活着就走正常宽限期 → `kill_hard`。
3. **脚本起不来就退回发信号**，并且日志留痕。一条起不来的脚本不该让服务
   卡在 STOPPING 等宽限期。

测试判两件事，缺一件就没意义：脚本真跑了（`ran` 文件）+ 一个 `term-signal`
都没发（`term-signal = USR1`，服务自己 trap 写 `sig` 文件）。只判前者的话，
「既跑脚本又发信号」的实现照样过 —— 而那正是 dinit 排掉的语义。

### C7. 僵尸不是活着的进程

`kill(pid, 0)` 对僵尸照样成功。这坑同时咬了两处：

- **hinit 自己**：`pilot_read_pidfile()` 拿僵尸 pid 当「真身还活着」，服务永远停在
  UP；`pilot_alive_in()` 同理，停不掉。改成 `prim_pid_alive()`：读
  `/proc/<pid>/stat`，从最后一个 `)` 往后取状态列，`Z` 算死。没有 `/proc` 的
  chroot 读不到 stat 时退回 `kill(p,0)` —— 宁可乐观，也不能把活着的东西判死。
- **集成测试**：第 7 组在 CI 上红了两次、本地绿。原因就是 `alive()` 用
  `kill(pid,0)`：那些 daemon 是 hinit 的孙子，死在 runner 容器的 PID 1 底下，
  收尸可以拖很久。判据在慢机器上随机失败，失败得毫无道理。

`prim_pid_alive()` 里 `comm` 字段可能带空格和括号，所以要从**最后**一个 `)`
往后找，不能从头找第一个。

### C5''. `bgprocess` 判死之前必须先问 pid-file

`sched.c` 的 UP 探测判的是「500ms 一轮，组里还有人吗」。但 `bgprocess` 的子孙不是 hinit 的子进程，`setsid` 之后连进程组都逃出去了 —— 于是组是空的、服务是活的，一轮之后被判死，日志还写着 `group empty (bgprocess)`，看上去理直气壮。所以判死之前先读一次 `pid-file`：组空 + 真身活着 = 还在 UP。

这条只有 `pgroup` 降级档才暴露（`HINIT_NO_CGROUP=1`）：有笼子时 `cgroup_count` 看得见逃出组的孙子，pid-file 只是保险。也就是说它是个环境依赖的 bug，在能跑 cgroup 的机器上永远测不出来 —— 集成测试第 7 组专门跑 `HINIT_NO_CGROUP=1`，就是为了钉住这条路。

### C5'. `signal-process-only` 的判据为什么要卡 0.5 秒

它的效果是"主进程死了就停完，不等组里剩下的"。如果测试等 3 秒再看，就分不出
"立刻停完"和"宽限期到、清场之后停完" —— 两者最终都是 down，判据变成永远通过。
所以要配一个很长的 `stop-timeout`（5 秒），然后在 0.5 秒时看状态；对照组则
配 1 秒的宽限期，3 秒后确认它的后代真被清掉。两半缺一半，这个测试就等于没写。

### C5. `securebits` 怎么验

这个键没有读回接口（内核不导出 SECBIT_*），所以不能说"我设成了什么"。
能说的是行为：设了 `noroot` 之后，root exec 一个新程序不再因为 uid 0 拿到
能力 —— 新进程的 `CapEff` 是 0。

测试就是这么判的：fork → 设 noroot → exec 自己（`/proc/self/exe`）→ 由
exec 之后的那个进程读 `/proc/self/status` 报回来。同时跑一个不设 noroot 的
对照组，**对照组必须非零** —— 否则"两个都是 0"看起来永远通过，其实是被测
环境根本没资格（非 root 的 CapEff 本来就是 0）。

非 root 环境跑不出信息量，所以这一段只在 euid 0 时执行。本地没有 root 时用
`unshare -Ur` 造一个 user namespace 就能跑（ns 内的 euid 是 0、CapEff 全开，
`PR_CAPBSET_DROP` 也允许），CI 里用 sudo。

## C 标准：滚动发行版钉 c2y，其余按编译器上限探测

`-Dstd=auto` 的探测链从 `-std=c2y` 往下试。但 **meson 的 `has_argument` 失败是
静默的**：日志里只有成功那条 `supports arguments -std=c23: YES`，而"c2y 被判不支持"
那一行根本不出现。结果就是日志看着一切正常，实际编的是 c23 —— 上一轮 arch 的
gcc 16.2.1 和 chimera 的 clang 23.1.7 都是这样。

现在的分工：

| 场景 | 标准 |
|---|---|
| 本地 / ubuntu / debian / alpine（`-Dstd=auto`） | 从 c2y 往下探测，编到编译器上限 |
| distro-ci 的 `arch` 与 `chimera`（`-Dstd=c2y`） | **钉死 c2y**，探针不过就红 |

钉死是有意的：滚动发行版带的是最新编译器，标准越严越早暴露问题，而那正是
它们存在的价值。探测链在这里反而有害 —— 它会把"要求 c2y"悄悄变成"实际 c23"。

两条配套规则：

1. **显式指定就不探测。** `std` 不是 `auto` 时直接把 `-std=...` 加进编译参数，
   不调 `has_argument`。编译器不认就在每个文件上明确报
   `unrecognized command-line option` —— 难看，但它说的是真话。
2. **八进制字面量这一条警告单独关掉。** 钉上 c2y 之后第一批红的是 8 处
   `0755` / `0644` / `0600`：`-Wdeprecated-octal-literals`。C2y 的替代写法是
   `0o755`，而那是 C23 才有的 —— 这份代码**要 C17 可编**，八进制在这里是唯一
   可行的写法，所以这条警告没有对应的修法。只关这一条（`-Wno-` 而已），
   其它 c2y 新增的告警照旧 `-Werror`；钉 c2y 的价值就在那部分。
   探测用正向的 `-Wdeprecated-octal-literals`：clang 对未知的 `-Wno-foo` 会给
   "unknown warning option"，在 `-Werror` 下直接变成错误。

3. **setup 之前先探针。** 钉了 c2y 而编译器不认，不加探针的话第一屏输出是几十条
   "源码里每行都错"，看起来像代码坏了。探针用
   `printf "int main(void){return 0;}\n" > /tmp/p.c` 编一次，失败时打
   `::error::` 并附编译器原话（`head -3 /tmp/p.err`）。

## 一次 review 的核实结果：三条成立、两条不成立

外部 review 提了四条，另外一条是本项目自查。逐条对过代码：

**成立、已改：**

- `state.c` 开头那句"这张表 20 条边"是旧的，表里实际 28 条。已经加判据 C18：
  注释里的数字必须等于 `TRANSITIONS` 展开后的实际行数（注入验证过，写 20 就红）。
  这个文件通篇在讲"表不该是作者的黑箱"，第一行的数字和表不一致，那句话本身就是反例。
- `state_go` 的返回值契约和实现不符：`assert` 在 `return -EPERM` 之前，而
  `meson.build` 对 hinit 钉了 `b_ndebug=false`，所以 `-EPERM` 在任何构建里都到不了。
  `pilot.c` 那两处 `if (state_go(...) < 0) return -EPERM;` 是永远不会执行的代码，
  却让人以为存在恢复路径。已改成 `(void)state_go(...)`，契约注释重写：
  非法转换是"留证据再 abort"，`-EPERM` 只对拿 `-DNDEBUG` 穷举表的测试有意义。
- `prim_reap` 把 `p == 0`（还有子进程，只是都活着）和 `ECHILD`（一个都没有了）
  混成同一个 `1`。已拆成 `1` / `2`。`reap_until_quiet()` 现在拿到 `2` 就立刻返回 ——
  关机时没有子进程就不必空等 500ms；排查"为什么还有进程没死"时也不必再从
  "暂时没有"里猜。实测：子进程活着时 `1`，收干净后 `2`。
  口径要注意：`ECHILD` 只说明**当前**没有子进程，不保证以后也没有（之后再 fork
  仍会出现）。关机清理那条路可以直接返回，是因为那里已经没有谁再 fork ——
  这个前提写在调用点上，不在接口契约里。
  三种结果已进自动化测试（`tests/test_reap.c`，5 条，含"拿到 2 之后 fork 出来的
  新子进程照样能回收"这一条，就是用来钉住"2 不是永远"的）。

另外顺手清了一处同类遗留：`tests/test_state.c` 里还写着"全表 20 条边"和
"5 × 14 = 70 个组合"（`W__COUNT` 早已是 15）。这次没有把数字改成新值 ——
改成从 `state_edge_count()` / `S__COUNT` / `W__COUNT` 取，不再写死，
否则下次改动又会过期。

**不成立（有代码为证）：**

- "因硬依赖丢失被停的服务，`stop_cause` 会被升级成 `SC_ESCALATED`，日志变成
  SIGKILL after timeout，真原因被覆盖" —— 升级点在 `sched.c` 的
  `if (s->stop_cause == SC_REQUEST) s->stop_cause = SC_ESCALATED;`，
  条件只认 `SC_REQUEST`。`SC_DEPFAIL`（`pilot.c` 里 `why == W_DEPS_LOST` 时设）
  不会被覆盖，日志仍然打 `stopped (hard dependency lost)`。
  `SC_ESCALATED` 本来就是"怎么停的"而不是"第二个原因"，`control.c` 的
  文案表里也是这么分的。
- "首条 start 失败留下的 `F_EXEC` 在成功路径上没人清" —— `pilot.c` 的
  `s->fail = F_NONE;` 在 spawn 成功之后的公共路径上，位置在
  scripted / recovering / ready-notification 各分支的 return 之前，所以每一类
  服务成功启动时都会清掉。

## dinit 的语法：`options` 这个键以前根本没有

之前逐键对的是"键名有没有实现"，漏了一件更基础的事：**dinit 把一批行为塞进
`options = a b c` 这一个键**，而 hinit 早期把其中四项做成了独立键。于是真实
dinit 服务文件（几乎每份都写着 `options = ...`）在 hinit 里会撞"未知键"，
整份配置直接拒绝加载 —— 键名对得上，语法对不上，等于没对上。

dinit 的 options 取值一共 13 个，hinit 的处理分两种：

| options 取值 | hinit |
|---|---|
| `no-new-privs` | 生效（映射到同名字段） |
| `signal-process-only` | 生效 |
| `skippable` | 生效 |
| `start-interruptible` | 生效 |
| `always-chain` / `kill-all-on-stop` / `pass-cs-fd` | 报错：不实现 |
| `runs-on-console` / `starts-on-console` / `shares-console` / `starts-log` / `starts-rwfs` / `unmask-intr` | 报错：console 家族未实现 |

没实现的一律**报错**，不静默忽略：忽略等于让用户以为他要的隔离或日志行为
已经生效了。错误信息里直接点出选项名，并指向这份文档。

`options` 是加法语义（dinit manpage：options 属 set additively），多行写下来
累加，所以只置位、不清零。独立的 `no-new-privs = true` 之类照旧能用 ——
两条路通向同一个字段。

顺带两处拼写/语义对齐：

- **`secure-bits`**。dinit manpage 里这个键出现两种拼法：属性头写
  `securebits`，`+=` 那条写 `secure-bits`。现在两种都认。
- **`rlimit-nofile` 合并到 `svc_parse_rlim`**。原来 nofile 有一份 43 行副本，
  于是 `100:` 这个写法在 nofile 上被静默当成 `100`（hard 被猜成跟 soft 一样），
  在 core 上报"`:` 后面没有值"。同一个语法两个结论。合并之后只有一个判据。

**还没对上的（明确列出，不是忘了）：**

- `failure-conditions = {none | process-stops | process-fails}`。这是语义层：
  `process-fails` 下收到 SIGTERM 算"故意终止"、不算失败，而 hinit 现在把
  任何信号都算失败。改了它，停机判定会跟着变 —— 这个要单独定，没有顺手改。
- `depends-on.d` / `waits-for.d` / `depends-ms.d`（读目录当依赖列表）。
- `pass-cs-fd`、`console` 五键、`unmask-intr`。

## 编译器扩展：只用能换到"更早发现"的那几条

一份外部清单把 GNU 扩展排成三档建议采用。逐条对过代码之后的结论是：
A 档的 `format` / `noreturn` / `unreachable`、B 档的 `__builtin_expect` /
`typeof` 早就收在 `src/core/ext.h` 里了，而且不收 `[[nodiscard]]` 有自己的
理由（它允许 `(void)` 显式忽略，`warn_unused_result` 不允许 —— 同一份源码
只想要一种行为）。剩下真正还能换到东西的只有一条：

**`-Wswitch` 才是那道检查，`default:` 不是。** `reconcile()` 里对当前状态
分派的那段原来是 `default: UNREACHABLE();`。`-Wswitch`（属 `-Wall`）**只在
没有 `default` 时**才报枚举漏 case —— 写了 `default` 就等于自己把编译期检查
关掉，而跑进 `unreachable` 是 UB，`-O2` 下完全可能静默落进相邻 case。

改成显式列出哨兵 `S__COUNT` 之后，`state.h` 里加第六个状态会直接编不过：
`enumeration value 'S_TEST' not handled in switch [-Werror=switch]`
（已注入验证；`state.c` 的 `STATIC_ASSERT(S__COUNT == 5)` 是第一道，
但它只管数量，把断言一起改掉之后剩下的就是 `-Wswitch` 这道）。

`init.c` 里那处 `UNREACHABLE()` 保持不动：它前面调的是 `noreturn` 的
`boot_late()`，"执行不到这里"是真的，不是侥幸。

不采用的几条，理由按项目实际情况：

| 建议 | 为什么不做 |
|---|---|
| `__builtin_*_overflow` | 本项目所有尺寸/超时算术都是"在入口处限界、再减"，不是"算完再检测"：`start-timeout` / `stop-timeout` 卡在 3600000ms，`log-buffer-size` 卡在 1..1MiB 且拒 0，`APPEND` 宏先判 `off >= cap`，`control_render_catlog` 先判 `cap < o + 8`。没有一处会因缺内建而算错，加了只是多一层看不见的东西 |
| `visibility("hidden")` | 单可执行 + 静态链接，没有对外导出符号，收益只到符号表大小 |
| `__builtin_popcount` / `ctz` | 全项目没有位图扫描 |
| `cleanup` | 同意：fd / pidfd / ring 的释放时机必须写在代码里看得见。`log_ring_release()` 就是这么来的 |
| `packed` / `always_inline` / 内联汇编 / `__auto_type` | 不用 |

## 时间口径已定

裸数字是**秒**（dinit 口径），`ms` 后缀写毫秒，`s` / `m` 后缀可选，认小数。

选它的代价是 hinit 自己那些按毫秒写的配置（`stop-timeout = 500`）会静默变成
500 秒。hinit 还没有外部用户，代价只是改自己的测试和 README，越拖越贵。

## 变量替换（`$NAME` / `${...}` / `$1` / `$$`）

dinit 在解析每个值之前展开一次。hinit 现在做同样的事，在键分发之前统一对
值做一遍（`src/svc/subst.c`）。

认：`$$` → 字面 `$`；`$NAME`；`${NAME}`；`${NAME:-w}`（未定义**或空**）；
`${NAME-w}`（未定义）；`${NAME:+w}`（已定义且非空）；`${NAME+w}`（已定义）；
`$1` / `${1}` = 服务参数（实例名 `base@arg` 的 `arg`，没有则按未定义）。
未定义的变量展开成空串 —— 一份配置能不能加载，不该取决于运行环境里恰好有没有某个变量。

`$/NAME`：值和 `$NAME` 一样，区别在**命令行参数里**会按空白再分一次词，一个
变量撑成多个参数（`command = /bin/ls $/ARGS`，`ARGS="-l -a /tmp"` → 三个参数）。
出现在单值键（`logfile` / `working-dir` 之类）里明确报错 —— 单值键没有「多个」
可言，静默当 `$NAME` 会让人以为那里也能分裂。

一个参数里只要出现 `$/`，整个参数展开后都参与分词。dinit 是逐段判断的，这是
已知的近似；写成一句话是为了不让人猜"哪一段被分了"。

三条与 dinit 的已知差异，都是"层"的问题而不是实现偷懒：

1. **替换用的环境**：dinit 的有效环境是"服务 env-file > `load-options` > dinit 进程环境"，前面两层在加载期还没生效（env-file 要读文件、`export-passwd-vars` 要真实 uid）。hinit 查的是进程环境，也就是 dinit 的第三层。
2. **`command` / `stop-command` 的替换时机**：已对齐 —— 先分词、再逐项替换，含空格的变量值不会撑成两个参数（`test_cmdsubst.c` 钉住了这一点）。
3. **`$$` 会吃掉 shell 的 `$$`**：要写 `$$$$`。这是 dinit 本来的行为，不是 hinit 的偏差 —— 真实 dinit 服务文件里都是这么写的。

## `options` 里现在真的生效的

上一节列的 13 个取值里，接通情况：

| 取值 | 状态 |
|---|---|
| `runs-on-console` / `starts-on-console` / `shares-console` | 生效（转 `svc_parse_console_key`） |
| `unmask-intr` / `starts-rwfs` | 接受，无操作（hinit 从不屏蔽 SIGINT、不参与 rwfs 挂载） |
| `no-new-privs` / `signal-process-only` / `skippable` / `start-interruptible` | 生效 |
| `always-chain` / `kill-all-on-stop` / `pass-cs-fd` / `starts-log` | 明确报错，不静默接受 |

把"接受但无操作"和"明确报错"分开是有意的：`unmask-intr` 是"不要多做一件事"，
hinit 本来就没做，接受它是诚实的；`always-chain` 要改的是依赖链的求值方式，
接受而不实现会让配置看起来能用、跑起来不对。

## `failure-conditions`

`none | process-fails | process-stops`，默认 `process-fails`。判在
`pilot.c` 的 `exit_failed()`：`process-fails` 下 `WIFSIGNALED` 且信号属于
`SIGHUP`/`SIGINT`/`SIGUSR1`/`SIGUSR2`/`SIGTERM` 视为"故意终止"、不算失败
（dinit 的白名单），其余按非零退出判。

## `@meta`

`@meta enable-via <服务名>` 解析后丢弃。它对运行行为零影响（hinit 没有
enable 这一步 —— desired 就是唯一真相，改它即生效），但报错会让整份 dinit
配置加载失败。

## 实例名 `base@arg`

服务名白名单加入了 `@`，`$1` 取 `@` 之后的部分。`/run/hinit/<name>.log` 和
cgroup 目录用整串，所以同一份配置起多个实例不会互相覆盖。

## `load-options`

`load-options: load_option...`（空格分隔，多行累加）。两个值都实现了：

| 值 | 效果 |
|---|---|
| `export-service-name` | 服务的环境里多一条 `DINIT_SERVICE=<服务名>`（实例名 `web@eth0` 整串） |
| `export-passwd-vars` | `USER` / `LOGNAME` / `HOME` / `SHELL` / `UID` / `GID`，按 run-as 的 uid 反查 passwd（没写 run-as 就是 0） |

优先级照 dinit：`load-options` 覆盖全局环境，但**服务自己的 `env` 覆盖它**。
所以 `env = USER=alice` 时 `USER` 是 alice，其余五个变量仍来自 passwd。

两个实现上的取舍：

- **在加载期算好**，存在 `config_t.envload` 里，不是启动时现算。这样"这个 uid
  不在 /etc/passwd 里"会在加载配置时报出来，而不是等到某个服务起不来、从环境
  里反推。代价是 reload 时这一段要重算（`svc_prepare_load_env` 在
  `cfg_build_envp` 之前调）。
- **找不到账号就报错**，不回落 root 的常识值。一个配了 `run-as=alice` 的服务
  拿到 `USER=root`，比加载失败难查得多。

`export-passwd-vars` 依赖真实账号文件；只看 `/etc/passwd` 就够，静态构建里
不碰 NSS（和 run-as 的后端选择同一套规则，见 [identity.md](identity.md)）。
