# 身份解析：hinit 为什么不给 musl 补一层 NSS

一句话：**hinit 不调用 libc 的身份查询接口**，所以"musl 没有 NSS"这件事对它
不成立。这不是"暂时没做"，是有意的位置选择。

## 事实

musl 没有 glibc 那种 NSS 调度框架：

- `getpwnam` / `getgrnam` 固定读 `/etc/passwd`、`/etc/group`，不看 `nsswitch.conf`；
- 没有 `getspnam` / `getspent` 这一族（shadow 完全不碰）；
- `getaddrinfo` 固定读 `/etc/hosts` 和 `/etc/resolv.conf`，同样不看 `nsswitch.conf`；
- `libnss_*.so.2` 用不了 —— 那些模块依赖 glibc 的调度器、内部符号和版本化
  ABI，而 musl 的 libc 里根本没有"查找模块"那段代码，不会去 `dlopen` 它们。

要在 musl 上得到 glibc 那种 NSS，只能在 libc 外面自己补。常见四条路：
符号覆盖 + 自写后端（`LD_PRELOAD`，静态则把 shim `.o` 放在 `-lc` 前）、
daemon + 瘦客户端 shim（nsss / musl-nscd 那一类）、本地 DNS 转发器（只解决
hosts）、fork 一份 musl 把 dispatch 编进去。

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

`HINIT_USE_NSS` 只在一种情形下打开：**glibc + 动态链接**（`meson.build` 只在
非静态构建时定义它）。它存在的理由是"发行版装机之后，LDAP / sssd / winbind
里的用户可能真的要 `run-as`"，而那时运行期环境是完整的。

两条路径对外行为必须一致，这是 `svcid.c` 的约束：数字 uid 直接接受、找不到
就报错、只写用户时取主组。启动日志里有一行 `run-as 后端: nss|file` 说明实际
走了哪条 —— 用了哪条路必须能读出来，不靠猜。

## 如果以后真要支持目录服务

该做的不是往 hinit 里塞 NSS，而是**让配置不依赖名字**：`run-as` 已经接受数字
uid，数字不查 passwd（一个还没创建的用户 id 也可以预先写进配置，这在装包时是
必需的）。目录服务里的用户想跑 hinit 的服务，把 uid 写进来即可，不需要 hinit
认识 LDAP。

反过来，如果哪天需要一个"能在 musl 上查 LDAP 的 getpwnam"，那是给**普通程序**
用的东西，应该做成方案 1 或方案 2 那样的独立库/daemon，而不是编进 PID 1。
