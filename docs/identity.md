# 身份解析：hinit 用不用 NSS，用哪一条

一句话：**hinit 先读本地文件，查不到才问 libc。** 在 glibc 上那条回落是 NSS，
在 musl 上是它内建的 nscd 协议客户端。静态 glibc 没有这条路。

## musl 到底有什么（按源码与实测）

musl 没有 glibc 那种可插拔的 NSS 调度框架，但它**不是**"什么都没有"：

- `getpwnam` / `getgrnam` 的前端后端是固定的文件读取，不看 `nsswitch.conf`；
- `getspnam` / `getspnam_r` / `getspent` 这一族**是有的**（`src/passwd/getspnam_r.c`
  读 `/etc/shadow`，还支持 Openwall TCB 的 `/etc/tcb/<user>/shadow`）。缺的不是
  "shadow 的支持"，是"这些符号背后能换后端"；
- **`/etc/passwd`、`/etc/group` 查不到时，会按 nscd 协议去问
  `/var/run/nscd/socket`**（`src/passwd/nscd_query.c`）。这条钩子被
  `getpw_a.c`、`getgr_a.c`、`getgrouplist.c` 用着；协议只有按名/按 id 查和
  `GETINITGR`（取附加组），**不支持枚举**——`getpwent` 只读文件；
- socket 不存在、权限不足或被拒绝时，musl **模拟"未找到"并保持 errno**
  （`nscd_query.c` 里 `EACCES / ECONNREFUSED / ENOENT` 那条分支），不挂死；
- `getaddrinfo` 不做 `nsswitch.conf` 式的多源聚合（hosts 与 DNS 就这两条）；
- `libnss_*.so.2` 用不了：那些模块依赖 glibc 的调度器、内部符号和版本化 ABI，
  musl 的 libc 里没有"查找模块"那段代码，不会去 `dlopen` 它们。

结论：**在 musl 上要外部用户库，不需要写 shim，只需要一个 nscd 协议服务端**
（musl-nscd 就是干这个的）。这是 musl 唯一的外部查询钩子。

## hinit 怎么用这条钩子

排序是刻意的：**本地文件优先，未命中才问 libc**（`svcid.c` 的 `lookup_user`、
`lookup_group`、`lookup_uid_info`）。

先文件的理由是 PID 1：一个坏掉的 nscd / LDAP 服务端能让阻塞在查询上的进程
停住，而 init 停住就是整机停住。`root`、`nobody`、各发行版的固定账号都在
`/etc/passwd` 里，为它们去碰 socket 没有任何收益。只有配置里真写了本地没有
的用户名时才走外部后端——而那种情况在改动之前是直接报错。

四种构建形态的后端（启动日志里那行 `run-as 后端: ...` 就是它）：

| 构建 | 后端 | libc 回落 |
|---|---|---|
| glibc + 动态 | `file+nss` | `getpwnam_r` → NSS（`libnss_*.so.2`） |
| musl + 动态 | `file+nscd` | `getpwnam_r` → 内建 nscd 客户端 |
| musl + 静态 | `file+nscd` | 同上，nscd 客户端是普通代码不是 dlopen，静态也带 |
| glibc + 静态 | `file` | **没有**。它的 NSS 要运行时 `dlopen libnss_files.so`，链接期就被 `-Wl,--fatal-warnings` 挡下来 |

附加组（`initgroups`）跟随同一条规则：glibc 动态与 musl（含静态）走 libc，
只有静态 glibc 自己读 `/etc/group`（`prim.c` 的 `fill_groups_local`）。

这里有个刻意的取舍。附加组查询**每次 spawn 一个 `run-as` 服务都要跑一次**，
比身份解析频繁得多，而它同样会 connect nscd / 进 NSS 调度。之所以还是让
musl 走 libc，是因为 dinit 的 `run-as` 语义就是这样：写**名字**时要"按系统
组数据库初始化附加组，并按系统组数据库补充附加组"（`dinit-service.5`，
`run-as = user-id` 那一节），而 musl 上编出来的 dinit 用的正是 musl 的
`initgroups`。hinit 要能原样加载 dinit 的服务文件，行为就得一致。代价是：
`run-as` 写名字时，一个卡住的 nscd / LDAP 服务端能阻塞服务启动。这是 dinit
也有的性质，不是 hinit 引入的；写数字 uid 就没有这个问题（见下）。

## `run-as` 与 dinit 的一致点

dinit 的规则（同一节）：

- 写**名字**：设主组，并按系统组数据库初始化附加组；
- 写**数字**：组保持不动，附加组全部丢弃。

hinit 两边都照做：名字走 `initgroups`（`HINIT_USE_NSS_GROUPS`）或本地聚合
（静态 glibc），数字走 `setgroups(0, NULL)`。数字这一路不查任何库，所以一个
还没创建的 uid 也能预先写进配置——装包时这是必需的。

## 实测证据

本机没有 musl 工具链，为了验证这条钩子是从源码编的（musl 1.2.5，只把
socket 路径改成 `/tmp/nscd.sock`，省得为了测一个只读查询去要 root）。

符号：`nm` 看**有没有定义**（`nm -u` 对静态二进制没有意义——静态链接后不存在
未定义符号，`nm --undefined-only` 恒为空，不能拿来说明"没引用"）：

```
build/hinit-static        (glibc 静态)  0 个定义 → 代码里根本没调用
build-musl/hinit-static   (musl 静态)   4 个定义 → getgrnam_r getpwnam_r
                                                    getpwuid_r initgroups
build/hinit               (glibc 动态)  nm -u 4 个未定义，@GLIBC_2.2.5
```

同一个 `lookup_user`，musl 静态二进制，先不启服务端：

```
后端: file+nscd
lookup_user(root)      = +0  uid=0 gid=0
lookup_user(ldapuser)  = -2          ← ENOENT，干净失败，不挂
lookup_uid_info(5000)  = -2
```

挂上一个假 nscd 服务端（返回虚构的 `ldapuser`，uid=5000，附加组 27、4242）：

```
后端: file+nscd
lookup_user(root)      = +0  uid=0 gid=0            ← 本地命中，没碰 socket
lookup_user(ldapuser)  = +0  uid=5000 gid=5000      ← 从 nscd 拿到
lookup_uid_info(5000)  = +0  ldapuser home=/home/ldapuser shell=/bin/sh
```

直接调 libc 时，`getgrouplist("ldapuser")` 返回 `5000 4242`——27 被
`/etc/group` 里的同名 gid 去重掉，这是 musl `getgrouplist.c` 的合并逻辑。

## 如果以后真要完整 NSS 语义

不该往 hinit 里塞。两个方向：

1. **配置不依赖名字**。`run-as` 收数字 uid，数字不查库。
2. **要一个能在 musl 上查 LDAP 的 `getpwnam`**，那是给普通程序用的东西，
   应该做成独立的 nscd 协议服务端（或者独立的库 / daemon），而不是编进
   PID 1。hinit 要做的只是"别绕开这条钩子"，现在已经不绕了。
