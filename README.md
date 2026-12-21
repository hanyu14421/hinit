# hinit

Linux 服务管理器。纯 C，无第三方依赖，既能当 PID 1，也能在容器或用户会话里当普通进程跑。

设计上不用 Job 模型，用**期望状态 + 协调循环**：每个服务只有"要它起来"或"要它停"两种期望，循环每轮看一次实际状态，把差距补上。

- C 标准：构建时问编译器，能编 C23 就用 C23，否则退到 `c2x`、再退到 C17
- 平台：Linux only
- 依赖：libc

## 和 dinit 的差异

对着上游 `v0.23.0-16-gf719305` 的 manpage 和解析器逐条核过，差异清单在
[`docs/dinit-compat.md`](docs/dinit-compat.md)。最要紧的三条：

- `restart` 的取值和 dinit **零交集**（dinit 是 `yes|on-failure|no`，hinit 是
  `never|on-fail|always`），dinit 的服务文件第 3 行就会被拒。
- dinit 的依赖键用冒号（`depends-ms: tty1`），hinit 只认等号。
- dinit 的时间键是**秒**，hinit 是毫秒，裸数字差一千倍。


## 编译

需要 meson（>= 1.1）和 ninja，gcc 或 clang 均可。

```sh
meson setup build
ninja -C build
```

默认只构建动态二进制 `hinit` 和 `hinitctl`。给 initramfs 或裸机当 PID 1 用时
才需要静态版，显式打开：

```sh
meson setup build -Dstatic_binary=true
ninja -C build hinit-static hinitctl-static
```

静态构建和 sanitizer 互斥（`-static` 与 `-fsanitize` 不能同时给），开了 sanitizer 时即使
`-Dstatic_binary=true` 也不会产出静态目标。

C 标准由构建脚本探测：从 `-std=c23` 试到 `-std=c17`，编译器认哪个用哪个。
gcc 11 只认 `c2x`，gcc 13+ 和 clang 16+ 认 `c23`，所以不写死。

要验低标准兼容性，显式指定：

```sh
meson setup build -Dstd=c17
```

可选值：`auto`（默认）`c23` `c2x` `c17`。

跑测试和源码判据：

```sh
meson test -C build
ninja -C build check
```

## 启动

**当 PID 1：**

```sh
exec /usr/sbin/hinit
```

挂载 `proc` / `sys` / `dev`、回收孤儿、关机时卸载并调用 `reboot()`，这些只在 `getpid() == 1` 时发生。

配置文件读 `/etc/hinit.d/*.conf`。零服务会直接关机 —— 服务管理器没有服务就没有用途。

**用户实例：**

```sh
hinit --user
```

不挂载、不关机、不碰别人的进程。路径从环境推：

| 用途 | 路径 |
|---|---|
| socket | `$XDG_RUNTIME_DIR/hinit.sock`，没有 XDG 时 `$HOME/.hinit.sock` |
| 日志 | `$XDG_RUNTIME_DIR/hinit/log` |
| 配置 | `$HINIT_DIR`，否则 `$XDG_CONFIG_HOME/hinit.d`，否则 `~/.config/hinit.d` |

用户实例里 `SIGINT` 等同 `SIGTERM`（Ctrl-C 就是"停"），`shutdown` 被拒绝。

## 服务文件

一个文件一个服务，文件名就是服务名：`/etc/hinit.d/web.conf`。

```conf
type = process
command = /usr/bin/myserver --port 8080
restart = on-fail
restart-delay = 500ms
```

### 全部键

**类型**

| 键 | 值 |
|---|---|
| `type` | `process` `oneshot` `internal` `bgprocess` `scripted` `triggered`，必填 |

- `process` —— 有主进程，主进程在就算 up
- `oneshot` —— 跑一次退出即成功；`start-timeout` 控制等多久
- `internal` —— 没有进程，只是一组依赖的聚合点
- `bgprocess` —— 主进程退出了，但进程组里还有人在跑，仍算 up
- `scripted` —— 启动/停止各跑一个脚本，脚本退出 0 才算就绪
- `triggered` —— 等 `trigger` 命令推开就绪门

**命令**

| 键 | 说明 |
|---|---|
| `command` | 启动命令，空格分词，双引号包住含空格的参数 |
| `stop-command` | 停止脚本，仅 `scripted` 有效 |
| `working-dir` | 工作目录，默认继承 |

**生命周期**

| 键 | 默认 | 说明 |
|---|---|---|
| `restart` | `never` | `never` `on-fail` `always`；也认 dinit 的 `no` `false` `on-failure` `yes` `true` |
| `restart-delay` | `0.2` | 时长（秒，见下） |
| `restart-max` / `restart-limit-count` | `0` | **窗口内**重启上限，0 = 不限 |
| `restart-limit-interval` | `10` | 重启上限的统计窗口（秒），到期计数归零 |
| `stop-timeout` | `10` | 时长（秒），超时后 SIGKILL |
| `start-timeout` | `60` | 时长（秒），仅 `oneshot`，0 = 不限 |
| `term-signal` | `TERM` | 停止信号，带不带 `SIG` 前缀都认；`none` = 一个信号都不发，等超时 |
| `smooth-recovery` | `no` | `yes`：进程意外退出就地重拉，状态不变、依赖者不动 |

**时长写法**：三个时间键都接受 `10`（秒）、`0.2`（小数秒）、`500ms`、`2s`、`1m`。

**裸数字是秒**，跟 dinit 一致（dinit 的 `stop-timeout` 默认 10、`start-timeout`
默认 60、`restart-delay` 默认 0.2，全是秒）。写毫秒要带后缀：`500ms`。

以前裸数字是毫秒，结果是照 dinit 文档写 `stop-timeout = 10` 得到 10 毫秒 ——
服务还没来得及优雅退出就被 SIGKILL，日志上只显示"停得很干净"。默认值也一并对齐
dinit：stop 3 秒 → 10 秒，restart-delay 0 → 0.2 秒。

这条改动会让自己那些按毫秒写的旧配置静默变成 1/1000 时长（`500` 从 0.5 秒变成
500 秒）。hinit 还没有外部用户，代价只是改测试和本文档。

`smooth-recovery` 和 `restart` 不是一回事，是两种不同的承诺：

- `restart` 走完整循环 —— 进程死 → STOPPING → DOWN → STARTING → UP。**依赖者看得见**，
  硬依赖会跟着停一下再起。
- `smooth-recovery` 不走状态机 —— 进程死 → 状态原地保持 UP → 退避后换一个进程。
  **依赖者什么都看不见**，pid 换了，`restarts` 加一，表里仍是 up。

只对 `process` / `bgprocess` 有效。重启上限照样管（`restart-max` 到顶必须降级落 DOWN ——
一个永远起不来的服务挂在 UP 上比停机更糟，依赖者会一直以为后端在）。

**输出与环境**

| 键 | 说明 |
|---|---|
| `stdout` | `journal`（默认，进统一日志）`inherit`（跟着 hinit 的终端）`discard`（丢） |
| `env` | `KEY=VALUE`，空格分隔多条，值带空格加引号 |
| `env-file` | 环境文件，一行一条 `KEY=VALUE`，`#` 整行注释，空行跳过 |

`env-file` 不做变量展开、不解析引号 —— 它不是脚本。相对路径按服务文件所在目录解析。

默认注入 `PATH`、`HOME=/`、`TERM=linux`，配置里写了同名键就覆盖。

**依赖**

| 键 | 语义 |
|---|---|
| `after` | 只排序：它开始了就轮到我，不等它就绪 |
| `before` | 反向排序 |
| `depends-on` | 硬依赖：它起不来我不起，它停我也停 |
| `waits-for` | 软依赖：等它出结果，好坏都放行 |
| `depends-ms` | 里程碑：启动时是硬依赖，它 up 之后转成软依赖 |
| `depends-soft` | 并行：不等它、不连坐，但会把它一起拉起来 |
| `prepared-by` | 硬依赖 + 重启传播：我重启，它也得重做一遍 |

三个都可以加 `.d` 后缀指向一个目录，目录里每个文件名算一条依赖（文件内容不看）：

```conf
depends-on.d = /etc/hinit.d/boot.d
waits-for.d  = app.d
```

装包时丢一个空文件进去、卸包时删掉，主配置不用改。

依赖名带不带 `.conf` 都指向同一个服务：文件叫 `db.conf`，单位名是 `db`，
写 `after = db` 和 `after = db.conf` 等价。dinit 的单位名就是文件名，
两种习惯都得认 —— 认错一个的后果是静默的：依赖不生效、也不报错，
服务照常起来，只是起在了它依赖的东西之前。目录里指向不存在的服务只警告，不阻止启动；手写的依赖名字写错直接拒绝启动。

`depends-soft` 和 `after` 的差别只在语义，不在运行时：`after` 只说"排在它后面"，
不建立依赖关系；`after` 的顺序由**加载期的拓扑排序**保证（`cfg_resolve` 里跑 DFS，
重排 `svcs[]` 并重映射 `dep_idx`），不是靠 reconcile 扫描时谁碰巧在前面 ——
所以就算配置文件名倒着写、目录读出来顺序随机，`after = zz` 依旧成立。
`depends-soft` 是"我要它"，起我的时候会把它一起提起来，
只是不等它、它失败也不连坐。dinit 里 SOFT 只存在于内部枚举，服务文件没有语法入口
（只能运行时通过控制面加），所以这个键是 hinit 的扩展。

`prepared-by` 用于"重启前必须重做准备工作"：干净的运行时状态、临时目录、
一次性的初始化脚本。它和 `depends-on` 在等待和连坐两侧完全一样，差别只有一条 ——
**我要重启，它也得重新跑一遍**。判据是"起过至少一次"，首次启动不触发
（准备工作还没做过，先停一遍等于让它白跑）。最常见的搭配是 oneshot：

```conf
# prep.conf：清运行时状态
type = oneshot
command = /bin/rm -rf /run/myserver

# app.conf：每次重启都要重新清
type = process
command = /usr/bin/myserver
prepared-by = prep
```

smooth-recovery 的服务不算重启（dinit 明确这一点），所以这一对别和
`smooth-recovery` 混用：平滑重拉的前提是"没停过"，而 prepared-by 要求"重新准备"。

**身份与限额**

在 `exec` 之前落进子进程，由内核原语层统一执行。任何一项设不上都会让启动失败 ——
半个降权比不降更危险，配置里写了 `run-as` 却还在 root 下跑是最糟的结果。

| 键 | 说明 |
|---|---|
| `run-as` | `user[:group]`，名字或数字；解析后端见下表 |
| `nice` | `-20`..`19`，越界钳制不报错；负值要 `CAP_SYS_NICE` |
| `oom-adj` / `oom-score-adj` | `-1000`..`1000`，写 `/proc/self/oom_score_adj` |
| `rlimit-nofile` | `soft[:hard]`，只写一个则两者相同，`unlimited` 表示不限 |
| `pid-file` | daemon 自己写的 pid 文件，`bgprocess` 用 |
| `socket-listen` | 预开一个 AF_UNIX 监听 socket，路径写这里 |
| `socket-permissions` | socket 文件的权限，八进制，默认 `0666` |
| `socket-uid` / `socket-gid` | socket 文件属主，名字或数字 |
| `chain-to` | 关机最后一步 exec 谁，全局只能一条 |

`run-as` 只写用户时用它的主组。降权时会清空附加组 —— 只 `setuid` 不清组，
进程仍留在 root 组里，组可读的文件照样能改。

`pid-file` 解决的是 `bgprocess` 的一个死角：两次 `setsid` 的 daemon 彻底脱离了
进程组，组探测什么都看不到，服务会被判成"已经停了"而它其实还在跑。配了
`pid-file` 之后，主进程退出时会读一次文件、`kill(pid,0)` 验活，验到才算服务还在。

**这条限制要写明白**：`kill(pid,0)` 验的是"这个号上有个进程"，不是"还是原来那个
进程"。daemon 死了、号被无关进程复用，hinit 会认为它还活着，于是永不重启。
彻底的解法是把 pid 和它的 starttime（`/proc/<pid>/stat` 第 22 字段）绑成一个身份，
每次比对；代价是每次探测多读一次 proc，且要处理"僵尸照样回答"这类边界。
dinit 也只做 `kill(0)`，这里先对齐它，把缺口记在明处而不是装作没有。

`socket-listen` 让客户端在服务准备好 `accept` 之前就能连上：init 先把 socket
`bind`+`listen` 好，再把 fd 以 **fd 3** 交给服务进程，同时设 `LISTEN_FDS=1`、
`LISTEN_PID=<子进程 pid>`、`LISTEN_FDNAMES=<服务名>`（systemd 的 socket 激活协议）。
内核的 backlog 替服务排队，服务起来慢慢 `accept` 就行，中间这段时间的连接不会丢。

```ini
type = process
command = /usr/sbin/myd
socket-listen = /run/myd.sock
socket-permissions = 660
socket-uid = myd
```

这个 socket **由 init 持有、跨服务重启复用** —— 服务崩了重拉，还是同一个监听
socket（日志里 `socket-listen ... (fd 4, 0666)` 只出现一次），重启期间排队的连接
原封不动交给新实例。

日志里那个数字是 **init 自己的 fd**，每个进程各算各的：同一个 socket 在 init 里
可能叫 4，在服务里永远是 **3**。别照日志里的数字去找 —— 它只说明"这个 socket
从头到尾没重建过"。如果把 socket 绑在服务生命周期上，重启就等于把入口摘掉，
那这套机制存在的意义就没了。

**这不是 socket activation。** 服务不会因为"有连接来了"才被拉起，拉起仍由
`restart`/`depends-on`/`hinitctl start` 决定；`socket-listen` 只解决"入口先开、
进程后到"。dinit 同样只做到这一步，这里对齐它。

路径上限 107 字节（`sun_path` 是 108 含结尾 0），超了在解析期就报错，不等 `bind`。
路径已存在时会先探活：不是 socket 直接 `-EEXIST` 报错**绝不删**；是 socket 但没人
在听（`ECONNREFUSED`/`ENOENT`）才当残留 `unlink` 掉重建。

**"绝不删"必须管到退出清理。** 这里原先是个事故：配了一个被别人占着的路径，hinit
一边在日志里写 `socket-listen 失败（Address already in use），服务不启动`，一边在
退出时把那个路径 `unlink` 了 —— 别人的 socket 入口、或者一个普通文件，就这么没了。
现在只有 `sock_open` 真的 `bind` 成功过（`s->sock_owned`）才允许删；失败路径上
`owned` 是 0，`sock_close` 一个字节都不碰。控制面有同一个毛病（`bind` 之前无条件
`unlink`），改成了同样的三段判据：不是 socket → `EEXIST`，有人在听 → `EADDRINUSE`，
是死 socket 才删。三种情形都有单测钉着（`t_sock_own`）。

`chain-to` 是关机最后一步：服务停干净、`svcmgr` 返回之后，`execv` 配置的那条路径，
不再 `reboot(2)`。用来做 soft-reboot、kexec，或者把控制权交给下一个 init。
exec 失败会回落到正常关机；exec 成功之后那个程序就是 PID 1，它再失败退出，
内核直接 panic —— 这是 chain 的固有代价，不是 hinit 能兜的。

身份解析：**先读本地文件，查不到才问 libc**。启动日志里那行
`run-as 后端: ...` 说明实际用了哪条：

| 构建 | 后端 | libc 回落 |
|---|---|---|
| glibc + 动态 | `file+nss` | NSS（`getpwnam_r` → `libnss_*.so.2`） |
| musl（动态 / 静态） | `file+nscd` | musl 内建的 nscd 协议客户端（`/var/run/nscd/socket`） |
| glibc + 静态 | `file` | 没有。边界在**外部后端**：ldap / sss 要运行时 `dlopen libnss_*.so.2`，initramfs 里没有；files 本身能跑（实测见 docs/identity.md） |

先文件的理由是 PID 1 —— 本地命中的名字（`root`、`nobody`）不该为解析去碰一个
可能挂住的 socket。只有配置里写了本地没有的用户名才走外部后端。

**musl 不需要补 NSS 层**：它自带 nscd 协议客户端，静态链接也带，socket 不存在
时模拟"未找到"而不挂死。要外部用户库只需要一个协议服务端（musl-nscd 那类），
不用写 shim、不用 daemon 进 PID 1。实测（静态 musl 二进制 + 假服务端拿到虚构
用户和附加组）、与 dinit `run-as` 的对齐点、以及"卡住的服务端会阻塞 spawn"
这个代价，都写在 [docs/identity.md](docs/identity.md)。

```conf
run-as = nobody
nice = 5
oom-adj = -500
rlimit-nofile = 4096:8192
```

**资源**

| 键 | 说明 |
|---|---|
| `pids-limit` | 进程数上限，写 cgroup 的 `pids.max` |
| `cpus` | CPU 配额，`0.5` = 半个核 |

两个都是可选的。内核没编 `CONFIG_CGROUP_PIDS` / `CONFIG_CFS_BANDWIDTH`、或者没有 cgroup 时自动降级，服务照常启动，只是限不住。是否生效可以从 `hinitctl status` 的 `limits` 字段读出来。

**复用**

| 指令 | 说明 |
|---|---|
| `@include` | 把另一个文件并进来，文件必须存在 |
| `@include-opt` | 同上，文件不存在就跳过 |

```conf
@include-opt tuning.inc
```

### 写法约定

- `=` 和 `:` 都行；`+=` 等同 `=`
- `#` 注释：整行和行尾都认。行尾注释要求 `#` 前面是空白
- 行尾 `\` 续行
- 引号内不处理转义
- 不认识的键直接报错，不静默忽略

## hinitctl

```
hinitctl status              列出所有服务（别名 showshm）
hinitctl log [-f] [name]     日志；-f 跟读
hinitctl reload              重读配置
hinitctl table               打印状态转移表
hinitctl start <name>
hinitctl stop  <name>
hinitctl trigger <name>      推开 triggered 服务的门
hinitctl reboot
hinitctl poweroff
hinitctl halt
```

`-u` 连用户实例，可以出现在任意位置。`HINIT_SOCK` 覆盖 socket 路径。

服务端返回 `"ok":true` 时退出码为 0。

控制面是 unix socket 上的 NDJSON，一行一条：

```
{"cmd":"status"}
{"cmd":"start","name":"web"}
{"cmd":"shutdown","action":"reboot"}
```

连接在 `accept4` 时就要两个保证，少一个都出过事故：

- `SOCK_CLOEXEC` —— 服务不能继承控制连接，否则客户端断开后 epoll 里会留一条永远 HUP 的死注册。
- `SOCK_NONBLOCK` —— 这里曾经是阻塞 fd：**一个只 `connect`、不发一个字节的对端，能把整个 init 冻在 `read()` 上**。单线程一停，SIGCHLD、定时器、reconcile 全停。实测过：修复前一条静默连接让后续 `hinitctl status` 卡住超过 3 秒（实际是无限），修复后 8 ms 返回。本地任意同用户进程都能做到这件事，所以它不是理论风险。

还有一条更隐蔽的：**`accept` 返回不代表对方的数据已经到了。** `connect` 和 `write`
是两次系统调用，中间可能被调度走；内核从 backlog 里交出来的是"连接"，不是"连接上的
字节"。所以 accept 之后立刻 `read` 拿到 `EAGAIN` 是常态 —— 而"一次 `EAGAIN` 就关连接"
会让 `hinitctl` 随机失败：实测修复前 `hinitctl status` 连发 20 次，**16 次报
`write: Broken pipe`**。

现在的做法是 accept 之后只把 fd 记进一张 8 槽的连接表、挂 `EPOLLIN`，等数据到了再读，
攒到换行才算一条请求 —— `SOCK_STREAM` 不保留消息边界，一条 JSON 被拆成两段到达是合法
传输，不是错误（实测：先发 `{"cmd":`、隔 300 ms 再发 `"status"}`，能正常应答）。
代价是一条连上就不说话的连接能占住一个槽，所以每个槽 2 秒没攒出一条完整请求就关掉；
这个 deadline 也算进 `epoll_wait` 的超时里 —— 不算进去的话，没有别的事件时根本没人来
回收它（半条请求实测 2.00 秒被关）。

**deadline 是绝对的，不是空闲的。** 它从 `accept` 起算，不因为又收到几个字节而续期。
空闲超时下，一个每 1.9 秒发一个字节的客户端可以一直占着槽，8 个这样的连接就能把
控制面锁死；而控制请求是一问一答的一行，本来就不存在"合法的长请求"。

**cgroup 归属必须排在降权之前。** 子进程写自己的 `cgroup.procs` 需要 root，
`run-as` 之后写就是 `EACCES`。而这里写失败是静默跳过的 —— 于是笼子看着建好了
（`cg_ok = 1`），里面一个人都没有：`settle_group` 数出 0 个成员、认为"没有后代"
不杀，`pilot_kill_hard` 走 `cgroup.kill` 杀一个空目录。`run-as` + cgroup 的组合
既停不干净、也不报错，比没有笼子更糟：它宣称了一件没发生的事。

**SIGPIPE 必须先忽略，而且要在任何 write 之前。** 控制面是"客户端发一行、我们回
一行"，客户端完全可以在发出请求之后立刻关掉连接 —— 超时了、被打断了、
`hinitctl status | head -1` 读够一行就走。这时候 `write()` 会先让内核递一个
SIGPIPE、再返回 EPIPE，而默认动作是终止进程，所以进程在拿到那个 -1 之前就
没了，`write_all()` 里对 errno 的检查根本没机会执行。PID 1 因此死掉的后果不是
"这条响应丢了"，是整个 init 没了：之后每次连进来都是 ECONNREFUSED，正在跑的
服务也再没人管。实测：修复前发一次"send 完就 close"就死（退出码 -13）。

子进程不受影响，但必须显式复位：`SIG_IGN` 跨 `exec` 保留，不复位就等于把 init
的选择强加给每一个服务。`prim.c` 的复位列表里有 SIGPIPE，集成测试会读服务的
`SigIgn` 字节确认第 13 位是 0。

**listen fd 必须非阻塞。** 主循环用 accept 循环把 backlog 一次收干净（一次只收一条的话，
突发 8 条连接要 8 轮，客户端会撞上满队列的 `EAGAIN` —— 实测第 6 条就失败）。
既然要循环 accept，监听 socket 自己就不能是阻塞的：收完之后那次 `accept4` 会
把整条主循环挂住，和"阻塞 `read` 冻住 init"是同一个病的另一个入口。

连接表的空槽判据是 `fd < 0`，所以启动时必须显式把它初始化成 `-1`。这里踩过一次：
`static` 数组由 BSS 清零给出的是 `fd == 0`，于是没有空槽可分配，而超时清理会把 8 个
`fd == 0` 的槽当成"过期连接"逐个 `close(0)` —— **init 的 stdin 就这么没了**，表能正常
分配完全是靠这个误删的副作用。现在 `ctl_init()` 明写，`tests/integration/control.py`
第一条断言就是"启动后 fd 0 还在"。

## 状态

五个状态：`down` `starting` `up` `stopping` `failed`。每个状态都带一个"为什么在这儿"的理由，`hinitctl table` 能打出来。

状态转移只有一张表，表外的转换一律 `abort` —— 不是 `return -EPERM` 了事。理由很直接：状态机走了一条不存在的边，说明代码有 bug，而 PID 1 带着这个 bug 继续跑，坏的是整台机器的服务视图。崩之前会先打一行带 `态`/`理由` 的日志，因为 assert 自己只说"断言失败"，不说哪一对：

```
hinit: 非法转换 up --start--> ?（表里没有这条边）
hinit: ../src/core/state.c:159: state_go: Assertion `!"transition has no meaning..."' failed.
```

产品的 assert 不会被 `NDEBUG` 删掉 —— `meson.build` 给 `hinit` 钉了 `b_ndebug=false`，release 构建里断言照旧生效。所以"release 静默吞掉"这个常见隐患在这里不成立。

停机优先级：`stop` 显式停止永不产生 `failed`，所以重启策略不会把它当成崩溃又拉起来。

## 和 dinit 的关系

服务文件的语法、依赖的语义、`.d` 目录、`internal`、`scripted`、`triggered` 都对齐 dinit 0.19+，可以直接搬大部分 dinit 服务描述。

`socket-listen`（含 `socket-permissions` / `socket-uid` / `socket-gid`）、
`smooth-recovery`、`prepared-by`、`depends-soft` 也已对上。

没做的：连接触发式的 socket activation（dinit 也不做）、`inittab` 兼容、
每服务独立日志文件、`rlimit-*` 的通用形式（只做了 `rlimit-nofile`）、
`ioprio`、`ready-notification`。

## 限制

- 不做 dbus、logind
- 关机时会等**进程组 / cgroup 里所有进程**结束，不只看主 pid。`bgprocess` 的主进程
  `fork` 完就退出，表里 `pid` 已经是 0，只看主 pid 会让关机在这里直接 `return`，
  把后台子孙留给后来的世界（`chain-to` 交棒时尤其明显）。宽限 2 秒之后 `SIGKILL`，
  每秒重发直到清空。实测：一个忽略 `SIGTERM` 的后台 `sleep`，修复前 hinit 15 ms 就
  退出、`sleep` 还活着；修复后等 2052 ms、`sleep` 没了。
- cgroup 配额不保证生效（依赖内核配置），降级是正常路径
- `env` 改完要重启服务才生效
