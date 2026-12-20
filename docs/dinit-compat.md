# 与 dinit 的差异清单

对照对象：`davmac314/dinit`，`v0.23.0-16-gf719305`（2026-12-20 拉的 HEAD），
规格来源是 `doc/manpages/dinit-service.5.m4` 和 `src/includes/load-service.h`，
不是二手文档。

这份清单存在的理由：hinit 的主线是"逐项补齐 dinit 兼容面"，但在拿到上游源码
之前，所有语义都是凭记忆和文档推断的 —— `stop-timeout` 单位搞反就是这么来的
（dinit 是秒，hinit 当时按毫秒实现，`stop-timeout = 10` 得到 10 毫秒）。
现在每条差异都能指到上游的行。

## A 级：dinit 的配置文件在 hinit 上直接用不了

### A1. `restart` 的取值零交集

```
dinit:  restart = {yes | true | on-failure | no | false}
hinit:  restart = never | on-fail | always
```

一个取值都不重叠。实测把 dinit 风格的服务文件喂给 hinit：

```
$ hinit --user
[hinit] fatal: web.conf:3: restart 只接受 never|on-fail|always，得到 'yes'
```

第 3 行就停了。而且 hinit 的 `tests/test_config.c` 把 `restart = yes` 当作
"非法值"来断言 —— 那条测试正在锁死这个不兼容。

dinit 的默认值取决于编译期 `DEFAULT_AUTO_RESTART`（`yes` / `on-failure` / `no`）。

### A2. 依赖键的分隔符

dinit 的依赖族用**冒号**，别的键用等号，两种写法解析器都认：

```
depends-ms: tty1          # 上游 doc/linux/services/boot 原文
waits-for.d: boot.d
depends-on = service1     # 上游 igr-tests 里也这么写
```

hinit 只认 `=`。`depends-ms: db` 会走到"缺 '='"分支，整份配置拒绝加载。

### A3. 时间单位：秒 vs 毫秒

| 键 | dinit | hinit | 差 |
|---|---|---|---|
| `stop-timeout` | 秒，默认 **10** | 毫秒，默认 **3000** | `stop-timeout = 10` 是 10 **毫秒** |
| `start-timeout` | 秒，默认 **60** | 毫秒，默认 **60000** | 数值一样，语义差 1000 倍 |
| `restart-delay` | 秒，默认 **0.2** | 毫秒，默认 **0** | 单位 + 默认值都不同 |

默认值来自 `configs/mconfig.Linux` 的 `DEFAULT_START_TIMEOUT=60`、
`DEFAULT_STOP_TIMEOUT=10`。

`stop-timeout = 10` 在 hinit 下意味着"发出停止信号 10 毫秒后 SIGKILL"，
日志上只会显示"停得很干净"，实际每次都没优雅退出过。

`lex_ms()` 现在认 `10s` 后缀，所以 dinit 配置可以靠写单位绕过去 —— 但**裸数字
的默认口径和 dinit 正相反**，这是要单独定的决定。

### A4. dinit 支持小数秒

`restart-delay = 0.2`、`start-timeout = 1.5` 是合法写法。hinit 的 `lex_ms()`
只接受整数。

## B 级：键名和值格式不同

| 项 | dinit | hinit |
|---|---|---|
| 重启上限 | `restart-limit-count`，默认 **3** | `restart-max`，默认 **0**（不限） |
| 重启窗口 | `restart-limit-interval`，默认 **10 秒** | **没有** |
| 终止信号 | `term-signal = TERM`（无 `SIG` 前缀），还有 `none` | `term-signal = SIGTERM` |
| OOM 调整 | `oom-score-adj` | `oom-adj` |
| `nice` 越界 | 钳制到系统范围，**不报错** | 报错拒绝 |

`restart-max` 和 `restart-limit-count` 不只是名字不同：dinit 限的是**一个时间
窗口内的重启次数**（默认 10 秒内 3 次），hinit 限的是**连续次数**，没有窗口。
一个每 11 秒崩一次、每次都重启的服务，在 dinit 下永远不受限，在 hinit 下
`restart-max = 3` 会把它停掉。

## C 级：语义差异

### C1. `run-as` 用名字时，附加组该给还是该清

```
dinit:  名字 → group 设为主组，附加组按 group 数据库初始化（initgroups）
        数字 → group 保持不变，所有附加组丢弃
hinit:  不管名字还是数字，一律 setgroups(0, NULL) 清空
```

hinit 的做法是"安全优先"（避免留在 root 的附加组里），但把服务该有的组也一起
丢了：`run-as = postgres` 的服务拿不到 postgres 的附加组，读写组可写文件会失败。

正确做法是 `initgroups(name, gid)` —— 既不继承 root 的组，又给服务它自己的。

### C2. `start-timeout` 超时之后做什么

```
dinit:  向进程组发 SIGINT，进 stopping 状态，再受 stop-timeout 约束
hinit:  直接判 S_FAILED
```

dinit 的路径给了服务一个"启动太慢，收手吧"的机会；hinit 直接宣布失败，
服务进程还在跑，要靠后续 stop 兜。

### C3. hinit 没有的键（按是否计划做区分）

明确不做（沙箱族，见 README）：
`no-new-privs`、`capabilities`、`securebits`、`rlimit-core/data/addrspace`、
`ioprio`（待定）

功能缺口（属于兼容面）：
`always-chain`、`skippable`、`starts-on-console`、`runs-on-console`、
`shares-console`、`ready-notification`、`pass-cs-fd`、`run-in-cgroup`、
`log-type`/`logfile`、`load-options`

## 已经对上的

| 项 | 状况 |
|---|---|
| `type` | dinit 五个：`process` `bgprocess` `scripted` `internal` `triggered`；hinit 全有，另有 `oneshot`（扩展） |
| `socket-listen` + `socket-permissions/uid/gid` | 一致，且都用 systemd 的 `LISTEN_FDS`/`LISTEN_PID` 协议 |
| 依赖键名 | `depends-on` `depends-ms` `waits-for` `after` `before` `chain-to` `prepared-by` 全对，`.d` 目录形式也对 |
| `command` / `stop-command` / `working-dir` / `env-file` / `smooth-recovery` / `pid-file` | 一致 |

## 待定的一件事

**裸数字的时间口径**。两个选项：

1. **保持毫秒**（现状 + `s` 后缀）。已有配置不动，但和 dinit 正相反，
   迁移必须逐条改。
2. **改成秒**（dinit 口径 + `ms` 后缀）。兼容面立刻正确，但所有现有配置
   静默变成 1/1000 时长 —— 3000 变成 3000 秒，等于停止超时失效。

hinit 还没有外部用户，第 2 个选项的代价只是改自己的测试和 README。
拖得越久，第 2 个选项越贵。
