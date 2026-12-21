# 身份解析：hinit 为什么不给 musl 补一层 NSS

一句话：**hinit 不调用 libc 的身份查询接口**，所以"musl 没有 NSS"这件事对它
不成立。这不是"暂时没做"，是有意的位置选择。

## 事实

musl 没有 glibc 那种可插拔的 NSS 调度框架：

- `getpwnam` / `getgrnam` 的前端后端是固定的文件读取，不看 `nsswitch.conf`；
- `getspnam` / `getspnam_r` / `getspent` 这一族**是有的**（读 `/etc/shadow`，
  也支持 Openwall TCB 的 `/etc/tcb/<user>/shadow` 布局），不要按"没有 shadow"
  去设计 —— 缺的不是符号，是"这些符号背后能换后端"；
- `getaddrinfo` 不做 `nsswitch.conf` 式的多源聚合；
- `libnss_*.so.2` 用不了 —— 那些模块依赖 glibc 的调度器、内部符号和版本化
  ABI，而 musl 的 libc 里没有"查找模块"那段代码，不会去 `dlopen` 它们。

**musl 唯一的外部查询钩子是 nscd 协议，不是 nsswitch。** 1.1.7 起，
`/etc/passwd` / `/etc/group` 里查不到的条目会按 nscd 协议发到
`/var/run/nscd/socket`。这条钩子有三个限制：只在文件未命中时才用；协议
本身不支持枚举（`getpwent` 走不通）；是否编进取决于那一版 musl。
但它的存在意味着，在 musl 上想要"外部用户库"，最省事的一条不是写 shim，
而是**只写服务端**（`musl-nscd` 就是干这个的）。

要在 musl 上得到 glibc 那种 NSS，也可以在外面自己补。常见四条路：
符号覆盖 + 自写后端（`LD_PRELOAD`，静态则把 shim `.o` 放在 `-lc` 前）、
daemon + 瘦客户端 shim（nsss 那一类）、本地 DNS 转发器（只解决 hosts）、
fork 一份 musl 把 dispatch 编进去。

## hinit 为什么一条都不走

### 1. 静态构建一个身份接口都不引用

```
$ nm --undefined-only build/hinit-static | grep -E 'getpwnam|getgrnam|getpwuid|initgroups|getaddrinfo'
(无)
$ nm --undefined-only build/hinit-static | grep -E 'dlopen|nss'
(无)
```

对照同一份源码的 glibc 动态构建：

```
U getgrnam_r@GLIBC_2.2.5
U getpwnam_r@GLIBC_2.2.5
U getpwuid_r@GLIBC_2.2.5
U initgroups@GLIBC_2.2.5
```

也就是说：静态/musl 形态下 `run-as`、`initgroups`、`getpwnam` 这些名字在二进制
里**一次都没出现**。它自己解析 `/etc/passwd`、`/etc/group`（`svcid.c` 的
`lookup_user`、`prim.c` 的 `fill_groups_local`）。

给这样的二进制补 NSS 层，唯一效果是让它继续不调用。所以不是"musl 缺少能力"，
是"这条路径不需要那个能力"。

### 2. PID 1 这个位置本身就不能依赖 NSS

即使不谈静态链接，daemon + shim 那条路（nsss 是这类设计里做得最干净的）在
PID 1 场景下是死结：

- hinit 是**启动者**。nsss 那类 daemon 要由它拉起来，但 hinit 在拉起它之前
  就要解析 `run-as` 的用户名 —— 先有鸡还是先有蛋。
- 退一步，让 shim 在 daemon 不可用时回落本地文件：那和现在直接读文件是同一
  件事，只是多了一次 socket 往返和一个可能挂住的超时。PID 1 卡在 25 秒的
  socket 超时上，整机就起不来。
- glibc 动态构建那条路（`getpwnam_r` → `dlopen libnss_files.so.2`）在 PID 1
  早期同样悬：`/usr` 可能还没挂上，模块加载不出来。所以代码里那条路有回落，
  查不到就退回本地文件解析 —— `HINIT_USE_NSS` 是给"装机后的发行版里 hinit
  当普通 init / 用户会话用"准备的，不是 PID 1 的必需品。

### 3. hosts 那条路无关

hinit 不做主机名解析：`socket-listen` 只接 unix socket，`chain-to` 是本地
路径，控制面是 NDJSON over unix socket。所以"本地 DNS 转发器"那套（方案 3）
在这里没有落点。

## 留下的是什么

`HINIT_USE_NSS` 只在一种情形下打开：**glibc + 动态链接**。`nss_args` 挂在
target 级 `c_args` 上，`hinit` 这个 target 传、`hinit-static` 不传 —— 所以
"静态 glibc 怎么办"不是靠链接期报错拦下来的，是那个 target 压根没定义它。
它存在的理由是"发行版装机之后，LDAP / sssd / winbind 里的用户可能真的要
`run-as`"，而那时运行期环境是完整的。

两条路径对外行为必须一致，这是 `svcid.c` 的约束：数字 uid 直接接受、找不到
就报错、只写用户时取主组。启动日志里有一行 `run-as 后端: nss|file` 说明实际
走了哪条 —— 用了哪条路必须能读出来，不靠猜。

## 如果以后真要支持目录服务

该做的不是往 hinit 里塞 NSS，而是**让配置不依赖名字**：`run-as` 已经接受数字
uid，数字不查 passwd（一个还没创建的用户 id 也可以预先写进配置，这在装包时是
必需的）。目录服务里的用户想跑 hinit 的服务，把 uid 写进来即可，不需要 hinit
认识 LDAP。

反过来，如果哪天需要一个"能在 musl 上查 LDAP 的 getpwnam"，那是给**普通程序**
用的东西，不是编进 PID 1。那种东西怎么选，按需求分：

| 局面 | 选什么 | 为什么 |
|---|---|---|
| 那版 musl 带 nscd 钩子 | **只写服务端**（musl-nscd 那类），零 shim | 程序一行不改；代价是只用得上查询、用不上枚举 |
| 要枚举、要静态、后端可配 | daemon + 瘦客户端 shim（nsss 那类） | shim 只做 socket 收发，静态可链；daemon 里放目录服务依赖 |
| 单后端、程序少、动态为主 | 符号覆盖 + 后端编进 shim | 最快落地；但 `LD_PRELOAD` 对 setuid 程序无效，`login` / `su` / `passwd` 全都躲不过 |
| 只差 hosts | 本地 DNS 转发器 | 不碰 `getaddrinfo` 的 `EAI_*`、canonname 那些细节 |
| 做发行版 | fork musl | 上游不收，成本自己背 |

前两条的共同前提是"能接受一次 socket 往返"。凡是要求 boot 早期就解析身份的位置
（PID 1、`initramfs` 里的工具、syslog 之前的东西），这个前提都不成立，只能
回落本地文件 —— 那就回到了"自己读 `/etc/passwd`"，也就是 hinit 现在的做法。

