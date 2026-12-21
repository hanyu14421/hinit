#!/bin/sh
# 把"踩过的坑"编译成机器检查。
#
# 设计原则：这不是静态分析，是烟雾报警器。它只找**已经用 10.4 万行实证过**的
# 那几类形状，命中就是可疑，不命中不代表没问题。
#
# 用法:  ./checks.sh /path/to/repo
# 退出:  0 全过, 1 有命中

set -u
R=${1:-.}
NFAIL=0

hr()   { printf '\n--- %s\n' "$1"; }
pass() { printf '  PASS  %s\n' "$1"; }
fail() { printf '  FAIL  %s\n' "$1"; NFAIL=$((NFAIL+1)); }

src() { find "$R" -type f \( -name '*.c' -o -name '*.cc' -o -name '*.cpp' \) -not -path '*/.git/*' -not -path '*/build*/*' 2>/dev/null; }

# ── C1 状态单写者 ─────────────────────────────────────────────────────
# 坑: faro 67 处 `u.svc.state = ...`，socket.cpp 一个文件就 6 处
#     (src/manager/socket.cpp:442/479/501/533/542/579)
# 症状: 状态机不可验证——任何断言都覆盖不到散落的赋值
hr "C1  current 只有一个写入口"
H=$(src | xargs grep -nE '(current|service_state|svc\.state|->state)[[:space:]]*=[^=]' 2>/dev/null \
    | grep -vE '/(state|transitions)\.(c|cc|cpp):' | head -8)
if [ -n "$H" ]; then fail "赋值出现在 state 模块之外:"; echo "$H"; else pass "单写者"; fi

# ── C2 waitpid 必须拿 status ──────────────────────────────────────────
# 坑: faro `waitpid(-1, nullptr, WNOHANG)` (src/manager/main.cpp:201/220)
# 症状: 退出码被丢弃，FAILED 无法从状态机读出，只能旁路猜
hr "C2  waitpid 保留 status"
H=$(src | xargs grep -nE 'waitpid\([^,]+,[[:space:]]*(NULL|nullptr)[[:space:]]*,' 2>/dev/null | grep -v '/tests/' | grep -vE 'waive:C2([^0-9]|$)' | head -6)
if [ -n "$H" ]; then fail "status 被丢弃:"; echo "$H"; else pass "status 均被接收"; fi

# ── C3 不收尸就不许用阻塞 waitpid ──────────────────────────────────────
# 坑: helmsman boot 阶段 `waitpid(pid,&status,0)` + sleep_ms(20) 轮询
#     (src/boot/internal.c:98-112)
# 症状: 主循环停摆，PID 1 卡在 boot 里
hr "C3  不使用阻塞 waitpid（第三参数 0）"
H=$(src | xargs grep -nE 'waitpid\([^)]*,[[:space:]]*0[[:space:]]*\)' 2>/dev/null | grep -v '/tests/' | grep -vE 'waive:C3([^0-9]|$)' | head -6)
if [ -n "$H" ]; then fail "阻塞收尸:"; echo "$H"; else pass "无非阻塞以外用法"; fi

# ── C4 停机/主循环里不许睡眠 ──────────────────────────────────────────
# 坑: Nexora nx_cgroup_kill 里 nanosleep(5ms) 轮询 (runtime/cgroup.c:262)
#     helmsman boot 里 sleep_ms(20)
# 症状: 异步问题被当成同步，堵住唯一的主线程
hr "C4  主路径无 sleep 轮询"
H=$(src | xargs grep -nE '\b(usleep|nanosleep|sleep_ms|sleep)\(' 2>/dev/null \
    | grep -vE '(test|selftest|shutdown|reboot|poweroff)' | grep -vE 'waive:C4([^0-9]|$)' | head -8)
if [ -n "$H" ]; then fail "疑似轮询睡眠:"; echo "$H"; else pass "无睡眠轮询"; fi

# ── C5 降级必须可观测 ─────────────────────────────────────────────────
# 坑: Nexora 只把失败写进 degrade[] 字符串，控制面读不到位图
#     (manager/orchestrate.c:nx_orch_cgroup_release)
# 症状: 半残但不自知，比缺失更危险
hr "C5  降级路径有可见出口"
D=$(src | xargs grep -lE 'degrade|fallback|降级' 2>/dev/null | head -4)
if [ -n "$D" ]; then
    W=$(src | xargs grep -lE 'caps|capability|probe' 2>/dev/null | head -1)
    if [ -n "$W" ]; then pass "有降级也有能力探测"; else fail "有降级但无能力探测出口: $(echo $D)"; fi
else pass "无隐式降级"; fi

# ── C6 单文件上限 ─────────────────────────────────────────────────────
# 坑: Nexora control.c 700 行 / driver.c 700 行；faro socket.cpp 640 行成重灾区
# 症状: 单文件一旦超长，状态直写和特判就开始堆积
# 口径: 1300 是"还能读"的硬上限，不是目标值。
hr "C6  单文件 ≤ 1300 行"
H=$(src | xargs wc -l 2>/dev/null | awk '$1>1300 && $2!="total" {printf "  %6d  %s\n",$1,$2}' | head -8)
if [ -n "$H" ]; then fail "超长文件:"; echo "$H"; else pass "均在 1300 行内"; fi

# ── C7 服务结构体里的 bool 数量 ───────────────────────────────────────
# 坑: dinit 上游 64 个 bool → c23 版 83 个；四态装不下的东西全躲进 bool
# 症状: 状态集合被隐式炸开，转移表看不见它们
hr "C7  服务结构体 bool ≤ 15（状态类 bool 的代理指标）"
S=$(src | xargs grep -lE 'struct (service|unit|svc)' 2>/dev/null | head -1)
if [ -n "$S" ]; then
    N=$(awk '/^struct |^typedef struct/{instruct=1} instruct&&/bool /{c++} /^\};/{instruct=0} END{print c+0}' "$S")
    if [ "$N" -gt 15 ]; then fail "$S 有约 $N 个 bool 字段"; else pass "$S 有 $N 个 bool"; fi
else pass "未找到服务结构体"; fi

# ── C8 转移表必须显式表全 ─────────────────────────────────────────────
# 坑: dinit 4 态 16 格里只表态 12 格（含自环），剩 4 格静默
#     STOPPING→STARTING 就是靠 bool 补的
# 症状: 未表态的转移不报错，会静默发生
hr "C8  状态转移表存在且可数"
T=$(src | xargs grep -lE 'transition|_rules\[\]|state_legal' 2>/dev/null | head -1)
if [ -n "$T" ]; then pass "找到表: $T"; else fail "没有集中式转移表"; fi

# ── C9 控制面输出必须可解析 ───────────────────────────────────────────
# 坑: Artix dinit-hook 用 `dinitctl list | grep -qF "[[+]     ] $1"` 判状态
# 症状: 控制面是给人看的字符串，脚本只能匹配空格
hr "C9  控制面有结构化输出"
P=$(src | xargs grep -liE 'json|ndjson|"\\{|printf\("\\{"' 2>/dev/null | head -1)
if [ -n "$P" ]; then pass "有结构化输出: $P"; else fail "只见人类可读文本"; fi

# ── C10 不靠 NDEBUG 删安全检查 ────────────────────────────────────────
# 坑: Release 一开 -DNDEBUG，assert 全消失，状态机没人管
hr "C10 断言不随 NDEBUG 消失"
H=$(src | xargs grep -nE '#ifdef NDEBUG|#ifndef NDEBUG' 2>/dev/null | grep -iE 'return|skip' | head -4)
if [ -n "$H" ]; then fail "NDEBUG 分支改变了行为:"; echo "$H"; else pass "无 NDEBUG 行为分支"; fi


# ── C11 服务管理器不许碰 PID 1 专属动作 ───────────────────────────────
# 坑: main.c 里 getpid()==1 和 reconcile 循环混在一起，kill(-1) 一出现就误伤 make
# 症状: 拆不开 → 不能作为库/普通进程复用 → 测试只能靠 QEMU
hr "C11 svcmgr 层不得出现 PID 1 专属调用"
SM=$(find src -name 'svcmgr.c' 2>/dev/null | head -1)
if [ -n "$SM" ]; then
  H=$(grep -nE 'getpid\(\) *== *1|\bmount\(|\breboot\(|kill\(-1' "$SM" 2>/dev/null | grep -vE ':[[:space:]]*(/\*|\*|//)')
  if [ -n "$H" ]; then fail "$SM 混入 PID 1 动作:"; echo "$H"; else pass "$SM 干净（0 处）"; fi
else fail "找不到 svcmgr.c —— 判据不能靠"文件不存在"通过"; fi

hr "C12 扩展集中（ext.h 之外不得出现裸 __attribute__ / __builtin_ / __typeof__）"
if [ -d src ]; then
  H=$(grep -rnE '__attribute__|__builtin_|__typeof__' --include='*.c' --include='*.h' src 2>/dev/null \
      | grep -v '/ext\.h:' | grep -vE ':[[:space:]]*(/\*|\*|//)')
  if [ -n "$H" ]; then fail "发现裸扩展用法:"; echo "$H"; else pass "全部经 ext.h"; fi
else pass "src 不存在，跳过"; fi

hr "C13 desired 只有 sched 能写"
# 坑: 控制面/信号处理直接改 desired，绕开协调循环 → "谁改的目标态"没有答案
# svcdef.c 的 svc_prepare 是初始化（跑起来之前），不算旁路
H=$(src | xargs grep -nE '\->desired[[:space:]]*=[^=]' 2>/dev/null \
    | grep -vE '/(sched|svcdef|reload)\.c:' | grep -v '/tests/' | head -6)
if [ -n "$H" ]; then fail "desired 被旁路写入:"; echo "$H"; else pass "desired 单写者（sched + svcdef 初始化）"; fi

hr "C14 状态只能经 state_go 改"
# 坑: 留一个"直接把 cur 设成某态"的入口，等于把转移表降级成建议 ——
# 绕过它的那行代码不会报错，而表外的一切组合本来是"不可能发生"的。
H=$(src | xargs grep -nE '(->|\.)cur[[:space:]]*=[^=]' 2>/dev/null \
    | grep -vE '/svcdef\.c:' | grep -v '/tests/' | grep -v 'waive:C14' | head -6)
if [ -n "$H" ]; then fail "cur 被直接赋值（应改调 state_go）:"; echo "$H"; else pass "cur 只由 state_go 写（svcdef 初始化除外）"; fi

hr "C15 旧的状态写入 API 不得复活"
# state_set 是"只给目标态、不给理由"的旧入口。它回来一条，
# 整个 (态, 理由) 设计就多一个后门，而且调用点看起来完全正常。
# 只认调用形式（后面跟左括号）：注释里写"没有 state_set"是说明，不是后门
H=$(grep -rnE '\b(state_set|state_legal)[[:space:]]*\(' --include=*.c --include=*.h src tests client 2>/dev/null | head -6)
if [ -n "$H" ]; then fail "state_set / state_legal 仍在:"; echo "$H"; else pass "只有 state_go"; fi

hr "C16 状态机的每个理由都有产生路径"
# 坑: 表里写了边、代码里没人走 —— 死边。读表的人会以为它能发生，
#     排障时去查一条永远不会触发的转移，然后得出错误结论。
if [ -d src ] && [ -f src/core/state.c ]; then
  MISS=""
  for w in $(grep -oE 'W_[A-Z_]+' src/core/state.c | sort -u); do
    [ "$w" = "W__COUNT" ] && continue
    grep -rqE "state_go\([^;]*$w" --include='*.c' src || MISS="$MISS $w"
  done
  if [ -n "$MISS" ]; then fail "理由没有产生路径:$MISS"; else pass "每个理由都有 state_go 调用点"; fi
else pass "state.c 不存在，跳过"; fi

# ── C17 重启上限只有一个判据 ───────────────────────────────────────────
# 坑: 把重启上限从"连续次数"改成"时间窗口内次数"时，只改了 pilot.c 的三处
#     （普通崩溃 / exec 失败 / smooth 恢复），sched.c 的两个启动超时分支
#     （S_STARTING 的 scripted、S_UP 的 oneshot）还留着旧写法
#     `s->restarts > s->restart_max`。
# 症状: 同一份配置在"普通崩溃"下按窗口计数、在"启动超时"下按连续次数 ——
#     解析器接受了新语义，运行路径只用了一半。这类"语义分裂"不会报错，
#     只会让同一份配置在两条路上给出不同结论。
hr "C17 重启上限只走 pilot_restart_over_limit"
H=$(src | xargs grep -nE 'restarts[[:space:]]*[<>]=?[[:space:]]*s->restart_max' 2>/dev/null | head -6)
if [ -n "$H" ]; then fail "绕过统一判据:"; echo "$H"; else pass "判据唯一"; fi

# ── C18 状态表边数：注释里的数字必须等于表里实际行数 ──────────────────
# 坑: state.c 开头那句"状态机就是这张表：N 条边"是读者对这张表的第一印象，
#     表改了没人改它，于是注释说 20 条、实际 28 条 —— 而文件通篇在讲
#     "表不该是作者的黑箱"。数字对不上，那句话就是反例本身。
if [ -f src/core/state.c ]; then
  hr "C18 状态表边数：注释里的数字等于表里实际行数"
  DECL=$(grep -oE '[0-9]+ 条边' src/core/state.c | head -1 | grep -oE '^[0-9]+')
  REAL=$(awk '/^#define TRANSITIONS/,/^$/' src/core/state.c | grep -cE '^ +X\(')
  if [ -z "$DECL" ]; then
    fail "找不到「N 条边」这句 —— 注释被删了还是改了说法"
  elif [ "$DECL" != "$REAL" ]; then
    fail "注释写 $DECL 条边，表里实际 $REAL 条"
  else
    pass "注释与表一致（$REAL 条）"
  fi
fi

printf '\n=== %d 项命中 ===\n' "$NFAIL"
[ "$NFAIL" -eq 0 ]

