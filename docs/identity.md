# 身份解析：hinit 用不用 NSS，用哪一条

一句话：**hinit 先读本地文件，查不到才问 libc。** 在 glibc 上那条回落是 NSS，
在 musl 上是它内建的 nscd 协议客户端。只有静态 glibc 没有这条回落 ——
不是调不了，是它的外部后端要 `dlopen`，而 `initramfs` 里没有那些 `.so`。

## musl 到底有什么（按源码与实测）

musl 没有 glibc 那种可插拔的 NSS 调度框架，但它**不是**"什么都没有"：

- `getpwnam` / `getgrnam` 的前端后端是固定的文件读取，不看 `nsswitch.conf`；
- `getspnam` / `getspnam_r` / `getspent` 这一族**是有的**（`src/passwd/getspnam_r.c`
  读 `/etc/shadow`，还支持 Openwall TCB 的 `/etc/tcb/<user>/shadow`）。缺的不是
  "shadow 的支持"，是"这些符号背后能换后端"。真机 `nm` 只确认了前两个
  （`T getspnam`、`T getspnam_r`，见文末实测），`getspent` 没有单独验；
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
| glibc + 静态 | `file` | 边界在**外部后端**：ldap / sss / winbind 要运行时 `dlopen libnss_*.so.2`，initramfs 里没有。files 本身能跑（见下节实测） |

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

### 静态 glibc 硬要调 libc 会怎样

上面说「glibc 静态 0 个定义」，那是**没有调用**，不是**调不了**。把同一个
`lookup_user` 的调用编进静态二进制，本机（glibc 2.35）实测：

```
$ ls -l /lib/x86_64-linux-gnu/libnss_files.so.2
-rw-r--r-- 1 root root 14352 ...     # 只剩一层壳
$ nm -D --defined-only /lib/x86_64-linux-gnu/libnss_files.so.2
0000000000000000 A GLIBC_PRIVATE     # 一个 _nss_files_* 都没有
$ nm -D /lib/x86_64-linux-gnu/libc.so.6 | grep -c _nss_files_getpwnam_r
1                                    # 在 libc 里
$ nm sn_static | grep -c _nss_dns
10                                   # 静态二进制里就带着
```

链接与运行：

```
$ gcc -static -O2 -o sn_static sn.c
/usr/bin/ld: warning: Using 'getpwnam_r' in statically linked applications
              requires at runtime the shared libraries from the glibc version used for linking
$ ./sn_static
getpwnam_r(nobody): e=0 r=ok uid=65534 gid=65534 shell=/usr/sbin/nologin
getpwnam_r(root):   e=0 r=ok uid=0 gid=0
```

只有一个通用警告，没有链接错误，结果正确。（那次 `initgroups` 返回 `EPERM`
是因为用非 root 跑，和 NSS 无关 —— 它已经走到 `setgroups` 了。）

所以「静态 glibc 用不了 libc 的 `getpwnam_r`」是错的，「静态 glibc 的
**外部**后端用不了」才对：glibc 2.34 起 files / dns / compat 都编进了 libc，
而 ldap / sss / winbind 仍然是 `dlopen` 的模块。initramfs 里只有这一个二进制，
所以那边一定断。hinit 不定义宏是选择：让 `run-as` 的结果只取决于那份
`/etc/passwd`，不取决于运行期能不能 `dlopen`。

顺带纠正：`-Wl,--fatal-warnings` 从来没有加进构建（`grep` 全仓只有注释里
那一处），所以「链接期被挡下来」不成立；拦下它的是 target 不传 `nss_args`。

## 一个外部实现参考，以及为什么「直接复用 libnss_ldap」不成立

2026-12 收到一份独立实现（`sdkit-nss`，4754 行，C23，符号插入 + 可选 daemon）。
在**本机 glibc 2.35 上**实测通过三件事：

1. 26 个符号（passwd / group / shadow 全家 + `getgrouplist` / `initgroups`，
   外加自创的 `getspuid*`）真的被插入 —— 一个不链接它的普通程序，
   `LD_PRELOAD` 之后从 daemon 拿到了假 root 里的 `fakeuser/7101`；
2. daemon 与 plan 的回落都工作：daemon 不在时结果与不 preload 完全一致；
3. `_r` 的 `ERANGE` 语义正确（小 buffer 返回 `-ERANGE` 且不写半截）。

它明确不读 `nsswitch.conf`、不接 LDAP / sssd / winbind —— 定位是「跨 libc
行为一致的 files 后端」，不是 NSS 兼容层。

这个包**只有 native 面**（符号插入 + daemon），没有 nscd 协议。它的演化体
`sdkit`（86381 行，`libsystemd` / `libsd-bus` 的独立重实现）补齐了这一面，
所以最终选定的是 `sdkit` 的 `sd-nssd`，见下一节。

### 真机：两个发行版的 musl 上的插入实测

它的 `make check` 证明不了 musl 上能插入 —— `test-nss` 把 `nss-interpose.c`
编进**同一个二进制**，那是编译期选符号，不是 `LD_PRELOAD`。这一步单独验，
在**两家独立编的 musl** 上各做一遍（都是 2026-12-21）：

- Alpine 3.23 Base，aarch64，musl 1.2.6，Droidspaces unprivileged 容器；
- Chimera Linux，x86_64，upstream musl + clang，同一套 Droidspaces 特权容器。

两边结果逐字相同：

```
$ /tmp/p                       # 不 preload
fakeuser -> NULL
root     -> root
$ LD_PRELOAD=$PWD/build/libsd-nss-intercept.so /tmp/p
fakeuser -> fakeuser
root     -> NULL
```

判据在 `root` 那行：假 root 里只有 `fakeuser`，没有 `root`。它变成 `NULL`
说明请求真的走了假 root。只看 `fakeuser` 不够 —— 「没插入、回落 libc」和
「插入了、daemon 没起」在这个名字上结果一样，都是 `NULL`。

顺带把三件事定死（符号地址分别取自 Alpine/aarch64 与 Chimera/x86_64，
是两份不同的 libc）：

```
$ nm -D /lib/ld-musl-*.so.1 | grep -E ' (T|W) (getspnam|getgrouplist|initgroups|getpwnam)$'
   Alpine (aarch64)          Chimera (x86_64)
0x467fc T getgrouplist    0x8cbe0 T getgrouplist
0x47078 T getpwnam        0x8d548 T getpwnam
0x4727c T getspnam        0x8d7b4 T getspnam
0x47598 T getspnam_r      0x8d8d8 T getspnam_r
0x3c534 T initgroups      0x7cf10 T initgroups
```

1. musl **有** `getspnam` / `getspnam_r`（`T`，不是弱符号也不是桩）。所以
   「musl 不碰 shadow」这类说法是错的，缺的是 `<shadow.h>` 和 `struct spwd`；
2. **只覆盖 `getpwnam_r` 时 `getpwnam` 完全不生效**（输出与不 preload 逐字
   相同）。musl 的 `getpwnam` 是内部直调，不走 PLT —— 和 glibc 一样。所以
   要写 shim 就得覆盖全部公开入口，收窄不了；
3. `strings` 里有 `/var/run/nscd/socket` —— **两家都编进去了**。这一条比
   前两条要紧：Alpine 的 musl 常带发行版补丁，Chimera 用的是 upstream musl
   自己编，两份互不相干的 libc 都留着这个字符串，说明 nscd 钩子是 musl 的
   常态而不是某个发行版的特供。hinit 走 `file+nscd` 因此不是赌一家。

Chimera 那边还有个附带结果：`make` 的命令行里 `-std=c23` 原样保留、没有
退成 `-std=c2x`，说明它的 clang 认 C23；`-Wall -Wextra` 同样零警告。这和
我们 CI 里 chimera job 用的正是 musl + clang 对得上。

顺带核实掉一条流传的说法：「daemon 用 glibc 编译，就能直接复用
`libnss_ldap` / `libnss_sss`」。不成立。glibc 的外部模块导出的是私有 ABI：

```
$ nm -D --defined-only /lib/x86_64-linux-gnu/libnss_hesiod.so.2 | grep getpwnam
0000000000003c60 T _nss_hesiod_getpwnam_r@@GLIBC_PRIVATE
$ nm -D --defined-only …/libnss_hesiod.so.2 | grep -c ' T getpwnam$'
0
```

没有公开的 `getpwnam` 可以调，版本还是 `GLIBC_PRIVATE`。想复用可以，但要自己
写 dispatcher：`dlopen` + `dlsym` 到 `_nss_<x>_getpwnam_r`、按五参签名和
`NSS_STATUS_*` 返回值做映射、`initgroups_dyn` 那组参数
（`gid_t **, long *, long *, gid_t, long *`）也得照抄。也就是说，省掉的是
「LDAP 客户端」，不是「NSS 调度」。

## 选定的实现：sdkit 的 `sd-nssd`

上面两条原则不变，具体落到一个现成服务端上：

1. **配置不依赖名字**。`run-as` 收数字 uid，数字不查库。
2. **要一个能在 musl 上查外部用户的 `getpwnam`**，做成独立的 nscd 协议
   服务端。用 `sdkit` 的 `sd-nssd`。

`sdkit` 是 `libsystemd` / `libsd-bus` 的独立重实现（LGPL-2.1-or-later），
它的 nss 部分是同一个 daemon 的两个面：

| 面 | 入口 | 覆盖 |
|---|---|---|
| native | `libsd-nss-intercept.so`（`LD_PRELOAD`） | 26 个 libc 符号，含枚举与 shadow |
| nscd | `--nscd-socket PATH` | `getpwnam`/`getpwuid`/`getgrnam`/`getgrgid`/`getgrouplist` |

**hinit 只用 nscd 面**，理由是它不要求预加载、静态二进制也能命中，正是
`file+nscd` 需要的形状。native 面要 `LD_PRELOAD`，而 init 不该靠这个。

### 部署

`sd-nssd` 会自己建 socket 目录，不需要预先 `mkdir`：

```ini
# /etc/hinit/services/sd-nssd
type = process
command = /usr/sbin/sd-nssd --socket=/run/sd-nss.sock \
          --nscd-socket=/var/run/nscd/socket --foreground
restart = true
```

`--nscd-socket` 是**必须显式给**的（不给就不开这一面）。hinit 侧不需要任何
配置：musl 构建的后端本来就是 `file+nscd`。

启动顺序有两条约束：

- **hinit 自己不能依赖 nscd**。PID 1 在解析 `run-as` 时如果等一个还没起来的
  daemon，就是启动死锁。`lookup_user` 先读文件的顺序就是为了这个。
- **被管服务要等 `sd-nssd`**。`run-as` 写了本地没有的用户名时，那个服务得
  `depends-on = sd-nssd`，否则它会在 nssd 起来之前拿到 `-ENOENT`。

### 没装也不会坏

socket 不存在时，musl 的 nscd 客户端把它当"未找到"、保持 errno、不挂死
（不是 `dlopen`，静态链接也带这段代码）。所以不装 `sd-nssd` 只是查不到外部
用户，不会让 init 或服务启动卡住。

### 实测

真 musl 1.2.5（Alpine v3.20 的 `musl-1.2.5-r4` 解开当根，`unshare -Urm` 里
`chroot` 进去，`mount --bind` 把 socket 挂进根），chroot 的 `/etc/passwd`
**只放 `root`、不放 `fakeuser`/`alice`**，所以查得到就只能是走了 nscd：

```
无 socket   id root      uid=0(root) gid=0(root) groups=0(root)
无 socket   id fakeuser  id: unknown user fakeuser
有 socket   id fakeuser  uid=7101(fakeuser) gid=7101(fakegroup) groups=7101(fakegroup)
有 socket   id alice     uid=7102(alice) gid=7102(alice) groups=7102(alice),7101(fakegroup)
```

最后一行里 `7101(fakegroup)` 是因为 `alice` 是 `fakegroup` 的成员，说明
`getgr_a` 的长度表 + 字符串块解析对，`getgrouplist` 这一面也通。

协议是逐字节吻合的：12 字节请求（三个 host-order int32 + **带终止符**的
key）、passwd 9 字应答 + 5 个字符串、group 6 字 + 长度表 + 字符串块、
getgrouplist 3 字 + gids。**应答前面没有额外头**——musl 无条件读固定 36 字节，
第一个字就是 version。它的 `tests/test-nscd.c`（637 行）照 musl 1.2.5 逐字节
转写，与实机一致。

Alpine v3.23 的 musl 也是 **1.2.5**（仅打包修订号不同），所以上面这组结果
对当前两个主流 musl 发行版同时成立。

### hinit 自己的 lookup 也走通了

上面验的是 libc 的 `getpwnam`。hinit 用的是自己的 `lookup_user` /
`lookup_group`（`svcid.c`），中间还有一层「先读文件、未命中才问 libc」的
顺序，所以要单独验一次。

在同一个 Alpine 根的 musl 1.2.5 上补 `gcc` + `musl-dev`（13.2.1），用
`-DHINIT_USE_NSS=1 -DHINIT_USE_NSS_GROUPS=1` 编
`svcid.c` + `prim.c` + `parse.c` + `capiab.c` 加一个小驱动程序，chroot 内
`/etc/passwd` 只有 `root`：

```
后端: file+nscd
lookup_user("fakeuser")     rc=0 uid=7101 gid=7101
lookup_user("root")         rc=0 uid=0 gid=0
lookup_user("nosuch")       rc=-2
lookup_group("fakegroup")   rc=0 gid=7101
```

不挂 socket 时 `fakeuser` 那条变成 `rc=-2`。也就是说：`fakeuser` 在本地
文件里并不存在，hinit 是从 `sd-nssd` 拿到的 uid/gid，而后端名报出来的就是 `file+nscd`。

这条不进 `tests/test_svcid.c` —— 它明确写着不搭外部后端。要复现用
`tools/check-nscd-e2e.sh`：给它 `SD_NSSD` 加上 `MUSL_CC`（或 `CHROOT_ROOT`），
缺任一项就退 77 变 SKIP。

判据是双向的：有服务端时 `fakeuser` 必须是 `0 7101 7101`，拿掉服务端后同一个
查询必须回落 `-2`。往本地 `/etc/passwd` 里也写一条 `fakeuser`，反向那条会红 ——
所以它真的能区分「经由 nscd 拿到」和「从本地文件读到」，而不是碰巧查到了。

### 三条固有限制

nscd 协议本身决定的，不是实现缺陷：

1. **没有枚举原语**。`getpwent`/`getgrent` 走这个面只能看到本地文件。
2. **不能覆盖 `/etc/passwd` 已有条目**。musl 只在文件未命中后才问 socket，
   所以本地写了的账号永远本地说了算。
3. **shadow 不过这个 socket**。musl 直接读 `/etc/shadow`，协议里也没有
   shadow 请求类型。要 shadow 只能走 native 面。

### 许可证

`sd-nssd` 是运行时 `exec` 的独立进程，hinit 不链接它、不包含它的代码，
LGPL-2.1-or-later 不波及 hinit 本体。
