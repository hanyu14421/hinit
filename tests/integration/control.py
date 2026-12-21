#!/usr/bin/env python3
"""走真实 svcmgr_run() 的控制面集成测试。

为什么需要它：单测 control.c 的 parse/render 是纯函数，抓不到任何全局状态。
g_conns 那次事故就是活例子 —— 静态数组 BSS 清零给出 fd == 0，而"空槽"判据
是 fd < 0，于是 ctl_slot_free 永远返回 NULL，表能分配完全是靠 ctl_expire 把
8 个 fd=0 的槽当成超时连接、顺手 close(0) 的副作用。init 的 stdin 就这么没了。
只测 control_parse() 的人永远看不见这件事。

覆盖：连续请求、分段请求、静默连接超时、连接表满载，以及 fd 0 是否还在。
"""
import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
import time

HINIT, HINITCTL = sys.argv[1], sys.argv[2]

fails = 0


def ok(cond, msg):
    global fails
    print(("PASS  " if cond else "FAIL  ") + msg)
    if not cond:
        fails += 1


tmp = tempfile.mkdtemp(prefix="hinit-it-")
cfg = os.path.join(tmp, "cfg")
run = os.path.join(tmp, "run")
os.makedirs(cfg)
os.makedirs(run)
with open(os.path.join(cfg, "app.conf"), "w") as f:
    f.write("type = process\ncommand = /bin/sleep 30\n")

# 信号复位探针：要在启动之前就在配置目录里，才测得到 exec 前的处置。
# SigIgn 是 64 位掩码，SIGPIPE=13 → 第 (13-1) 位 → 0x1000。
probe_out = os.path.join(tmp, "sigign.txt")
with open(os.path.join(cfg, "probe.conf"), "w") as f:
    f.write('type = process\nrestart = never\n'
            'command = /bin/sh -c "grep SigIgn /proc/self/status > %s; sleep 5"\n' % probe_out)

sp = os.path.join(run, "hinit.sock")
env = dict(os.environ, XDG_RUNTIME_DIR=run, HINIT_DIR=cfg, HINIT_NO_CGROUP="1")
log = open(os.path.join(tmp, "out.log"), "w+")
p = subprocess.Popen([HINIT, "--user"], env=env, stdout=log, stderr=log)

def connectable(path, timeout=0.2):
    """socket 文件存在 != 已经在 listen。

    bind(2) 就会建出这个文件，listen(2) 还在后面，中间那几微秒里连上去
    拿的是 ECONNREFUSED。等"文件存在"就开跑，在本地 gcc 上一直没撞到，
    alpine/musl/clang-debug 上撞到了 —— 所以这里等到真能连上为止。
    探针连接本身无害：服务端 accept 后读到 EOF 就关，不占表位。
    """
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    try:
        s.connect(path)
        return True
    except OSError:
        return False
    finally:
        s.close()


for _ in range(300):
    if os.path.exists(sp) and connectable(sp):
        break
    time.sleep(0.02)


def conn(timeout=3.0):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)      # connect 也要给足时间，别用短超时把 connect 变成非阻塞
    s.connect(sp)
    return s


def ask(req, wait=3.0):
    s = conn()
    s.settimeout(wait)
    try:
        s.sendall(req)
        d = s.recv(4096)
    except OSError:
        d = b""
    s.close()
    return d


# 1) 启动后 fd 0 必须还在。BSS 清零当 -1 用的话，ctl_expire 会把它关掉。
ok(os.path.exists("/proc/%d/fd/0" % p.pid), "启动后 fd 0 仍在（没被连接表初始化误关）")

# 2) 连续请求
n_ok = 0
for _ in range(10):
    if b'"ok":true' in ask(b'{"cmd":"status"}\n'):
        n_ok += 1
ok(n_ok == 10, "连续 10 次 status 全成功（实际 %d）" % n_ok)

# 3) 分段请求：SOCK_STREAM 不保消息边界，一条请求拆两段是合法传输
s = conn()
s.settimeout(3)
s.sendall(b'{"cmd":')
time.sleep(0.25)
s.sendall(b'"status"}\n')
d = s.recv(4096)
s.close()
ok(b'"ok":true' in d, "分两段发送的请求能正常应答")

# 4) 静默连接：1.5 秒内不许被关（说明表真的在等），3 秒内必须被关
s = conn()
s.sendall(b'{"cmd":"sta')
s.settimeout(1.5)
early = False
try:
    d = s.recv(10)
    early = True                    # 提前收到 EOF 或数据都算"没等"
except socket.timeout:
    pass
ok(not early, "半条请求 1.5 秒内没有被提前关掉")
s.settimeout(3)
closed = False
try:
    d = s.recv(10)
    closed = (d == b"")
except OSError:
    closed = True
s.close()
ok(closed, "半条请求在 2 秒超时后被关（没有占着槽不放）")

# 5) 慢速发送：绝对 deadline 下，每 1.2 秒一个字节也占不住槽。
#    空闲 deadline 会允许它续期，8 个这样的客户端就能把控制面锁死。
s = conn()
s.settimeout(4)
s.sendall(b"{")
time.sleep(1.2)
try:
    s.sendall(b'"')
except OSError:
    pass
time.sleep(1.2)                     # 距 accept 已 2.4 秒，超过 2 秒绝对上限
try:
    drip = s.recv(10)
except socket.timeout:
    drip = "TIMEOUT"
except OSError:
    drip = b""
s.close()
ok(drip == b"", "慢速发送的请求在 2 秒绝对上限被关：实际 %r" % (drip,))

# 5) 表满：8 个槽占满后第 9 条被丢弃，但进程不许崩
holders = []
for _ in range(8):
    try:
        h = conn()
        h.sendall(b"x")     # 发一个字节：服务端才会 accept 并把它放进槽里占住
        holders.append(h)
    except OSError as e:
        print("      第 %d 条 holder 建立失败: %r" % (len(holders) + 1, e))
        break
time.sleep(0.3)             # 等 8 个都进表，别让第 9 条挤进还没 accept 的空位
ok(len(holders) == 8, "8 条连接都建立成功（表真的有 8 个槽）")

# 关键：socket.timeout 是 OSError 的子类。用 except OSError 兜住一切的话，
# "第 9 条被 accept 了、只是我们等不到响应"也会被当成"被拒绝"——测试通过而
# 什么都没验证。所以三种结局必须分开：EOF = 被拒（对），超时 = 没被拒（错），
# 收到数据 = 更错。
d9 = None
try:
    s9 = conn()
    s9.settimeout(1.5)
    try:
        d9 = s9.recv(10)
    except socket.timeout:
        d9 = "TIMEOUT"
    except OSError:
        d9 = b""
    s9.close()
except OSError as e:
    d9 = "CONNECT-FAIL: %s" % e
ok(d9 == b"", "第 9 条连接被立刻丢弃（表满）：实际 %r" % (d9,))
ok(p.poll() is None, "表满之后 hinit 还活着")

for h in holders:
    h.close()
time.sleep(2.3)                     # 等被占的槽过期
ok(b'"ok":true' in ask(b'{"cmd":"status"}\n'), "槽过期后控制面恢复正常")

# 6) 发完请求立刻挂断：应答写不出去，但 init 不许因此死掉
#
# 这条曾经真的杀掉过 PID 1，而且一次就中。控制面的写法是"客户端发一行、
# 我们回一行"，客户端完全可以在 sendall 之后立刻 close —— write() 会先让
# 内核递一个 SIGPIPE、再返回 EPIPE，默认动作是终止进程，所以进程在拿到
# 那个 -1 之前就没了，write_all() 里对 errno 的检查根本没机会执行。
# 修复是 init 忽略 SIGPIPE + 子进程 exec 前复位；这条测试盯的是前者。
for i in range(10):
    s = conn()
    try:
        s.sendall(b'{"cmd":"status"}\n')
    except (BrokenPipeError, ConnectionResetError):
        # 连接表满时，服务端 accept 之后立刻 drop —— 上面第 8、9 条就是验这个的。
        # 所以"连接建立成功"不等于"能写进去"，连续 10 次不间隔地建连，
        # 前面几条的 EOF 可能还没被处理、槽还没释放。这在这条测试里是预期，
        # 不是失败：这条只关心 init 有没有被 SIGPIPE 打死。
        pass
    s.close()                       # 不读应答就走人
    if p.poll() is not None:
        break
time.sleep(0.3)
ok(p.poll() is None,
   "发请求后立刻挂断 10 次，hinit 仍存活（死于此前的 SIGPIPE）")

# 子进程那一半：init 忽略 SIGPIPE 之后，服务必须拿回默认处置。
# SIG_IGN 跨 exec 保留，不复位就等于把 init 的选择强加给每个服务。
# 探针是启动前放进去的 probe.conf（见上），这里只读它的结果。
sigign = ""
for _ in range(100):
    try:
        sigign = open(probe_out).read().split()[-1]
        if sigign:
            break
    except OSError:
        pass
    time.sleep(0.02)
ok(bool(sigign) and not (int(sigign, 16) & 0x1000),
   "服务里的 SIGPIPE 是默认处置（SigIgn=%s，第 13 位应为 0）" % (sigign or "读不到"))

# 7) 退出码
p.terminate()
try:
    rc = p.wait(timeout=10)
except subprocess.TimeoutExpired:
    p.kill()
    rc = -1
ok(rc == 0, "SIGTERM 之后干净退出（exit=%s）" % rc)

# 8) 自己的 stdio 挂在坏 pipe 上时，init 自己不该被 SIGPIPE 带走。
#    第 6 条验的是"服务收到的是默认处置"，这一条验的是"init 自己忽略"——
#    两件事不矛盾，也不该互相顶掉。--user 不是 PID 1，没有 SIGNAL_UNKILLABLE
#    兜底：终端一关，任何一次 fprintf 都是 EPIPE + SIGPIPE 默认动作。
r, w = os.pipe()
os.close(r)                       # 读端立刻关：写端再写就是 EPIPE
pipe_run = tempfile.mkdtemp(prefix="hinit-pipe-")
env3 = dict(os.environ, XDG_RUNTIME_DIR=pipe_run, HINIT_DIR=cfg,
            HINIT_NO_CGROUP="1")
p3 = subprocess.Popen([HINIT, "--user"], env=env3, stdout=w, stderr=w,
                      start_new_session=True)
os.close(w)
time.sleep(1.2)
ok(p3.poll() is None, "stdio 是坏 pipe 时 --user 不该被 SIGPIPE 带走")
p3.terminate()
try:
    p3.wait(timeout=10)
except subprocess.TimeoutExpired:
    p3.kill()

# 9) --container：chroot 这类"有文件隔离、没有 pid namespace"的环境专用入口。
#    它和 --user 的差别只有配置目录 / socket / SIGHUP 语义，最大的共同点是
#    从不做宿主级动作（没有 mount、umount、kill(-1)、reboot）。这里验两件事：
#    能起来，以及 SIGHUP 走 reload 而不是退出 —— 后者正是 is_user 的标志位。
ccfg = tempfile.mkdtemp(prefix="hinit-cc-")
with open(os.path.join(ccfg, "z.conf"), "w") as f:
    f.write('type = process\nrestart = never\ncommand = /bin/sleep 30\n')
csock = os.path.join(ccfg, "h.sock")
env5 = dict(os.environ, HINIT_DIR=ccfg, HINIT_CTL_PATH=csock,
            HINIT_LOG_DIR=os.path.join(ccfg, "log"), HINIT_NO_CGROUP="1")
p5 = subprocess.Popen([HINIT, "--container"], env=env5,
                      stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                      start_new_session=True)
for _ in range(200):
    if os.path.exists(csock):
        break
    time.sleep(0.02)
time.sleep(0.4)
ok(p5.poll() is None, "--container 能起来")
p5.send_signal(signal.SIGHUP)
time.sleep(0.6)
ok(p5.poll() is None, "--container 收到 SIGHUP 走 reload，不该退出（is_user 必须为 0）")
p5.terminate()
try:
    p5.wait(timeout=10)
except subprocess.TimeoutExpired:
    p5.kill()

# 6) signal-process-only：停止的完成判据退回"只看主进程"。
#
#    这键的语义是"任何时候发信号都只发主进程"，也就是后代归服务自己管。
#    那就有一个必然后果：主进程死了、组里还有孙子时，我们既不该替它杀，
#    也不该干等 —— 否则配了这个键的服务永远停在 STOPPING，说得和做得相反。
#
#    两组对照：都留一个 sleep 300 的孙子，一个配了键、一个没配。
socfg = os.path.join(tmp, "socfg")
os.makedirs(socfg)
child_a = os.path.join(tmp, "child_a.pid")
child_b = os.path.join(tmp, "child_b.pid")
with open(os.path.join(socfg, "a.conf"), "w") as f:
    f.write('type = process\nterm-signal = USR1\nstop-timeout = 5\n'
            'signal-process-only\n'
            'command = /bin/sh -c "sleep 300 & echo $! > %s; wait"\n' % child_a)
with open(os.path.join(socfg, "b.conf"), "w") as f:
    f.write('type = process\nterm-signal = USR1\nstop-timeout = 1\n'
            'command = /bin/sh -c "sleep 300 & echo $! > %s; wait"\n' % child_b)
sosock = os.path.join(tmp, "so.sock")
env6 = dict(os.environ, HINIT_DIR=socfg, HINIT_SOCK=sosock,
            HINIT_LOG_DIR=os.path.join(tmp, "solog"), HINIT_NO_CGROUP="1")
p6 = subprocess.Popen([HINIT, "--container"], env=env6,
                      stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                      start_new_session=True)
for _ in range(300):
    if connectable(sosock):
        break
    time.sleep(0.02)

def ctl(*args):
    return subprocess.run([HINITCTL] + list(args),
                          env=dict(env6, HINIT_SOCK=sosock),
                          capture_output=True, text=True, timeout=20)

def alive(pid):
    """活着 = 还能干活，不是"pid 还没被回收"。

    kill(pid, 0) 对僵尸照样成功。测试里那些进程是 hinit 的孙子，
    死在别人的 PID 1 底下（CI runner 的容器 init），收尸可以拖很久 ——
    不排掉僵尸这条判据就会在慢机器上随机失败，而且失败得毫无道理。"""
    try:
        with open("/proc/%d/stat" % pid) as f:
            st = f.read()
    except OSError:
        return False
    return st.rsplit(")", 1)[1].split()[0] != "Z"

def read_pid(path):
    for _ in range(200):
        if os.path.exists(path):
            with open(path) as f:
                t = f.read().strip()
            if t:
                return int(t)
        time.sleep(0.02)
    return 0

pa, pb = read_pid(child_a), read_pid(child_b)
ok(pa > 0 and pb > 0, "两个服务都留下了孙进程（%d / %d）" % (pa, pb))
ok(ctl("stop", "a").returncode == 0, "stop a 返回成功")
ok(ctl("stop", "b").returncode == 0, "stop b 返回成功")
# 配了键的那一路必须**立刻**落 down：stop-timeout 是 5 秒，这里 0.5 秒就看 ——
# 如果它走了"等宽限期再清场"，0.5 秒时还在 stopping。等 3 秒再看就分不出
# "立刻停完"和"超时后停完"，判据会变成永远通过。
time.sleep(0.5)
st_a = ctl("status", "a").stdout
ok(alive(pa), "signal-process-only 下孙进程没被我们杀掉")
ok('"state":"down"' in st_a, "signal-process-only 下主进程死了就算停完：%s" % st_a.strip()[:120])
# 没配的：祖先关系照旧，宽限期（1 秒）到了之后组被清干净
time.sleep(3.0)
st_b = ctl("status", "b").stdout
ok(not alive(pb), "没配的对照组成员被清掉（判据不是永远为真的）")
ok('"state":"down"' in st_b, "对照组也落到 down")
# 7) bgprocess + pid-file + signal-process-only：硬杀路径必须照杀真身。
#
#    这里判的是"服务进程"和"进程组"的边界。signal-process-only 去掉的是
#    进程组那个集合；pid-file 声明的那个 pid 是服务本身的身份，不是一堆
#    后代，所以两条路径都得发。上一版软停掉是 return 出函数，把这段一起
#    跳过了，硬杀却照杀 —— 同一个键在两条路径上理解不一样。
pidcfg = os.path.join(tmp, "pidcfg")
os.makedirs(pidcfg)
dpid = os.path.join(tmp, "daemon.pid")
with open(os.path.join(pidcfg, "d.conf"), "w") as f:
    f.write('type = bgprocess\nsignal-process-only\nstop-timeout = 2\n'
            'pid-file = %s\n'
            'command = /bin/sh -c "setsid sleep 300 & echo $! > %s; exit 0"\n'
            % (dpid, dpid))
pidsock = os.path.join(tmp, "pid.sock")
env7 = dict(os.environ, HINIT_DIR=pidcfg, HINIT_SOCK=pidsock,
            HINIT_LOG_DIR=os.path.join(tmp, "pidlog"), HINIT_NO_CGROUP="1")
# hinit 的话要留档：这组失败过两次，两次都只能看到"真身还活着"，
# 看不到 hinit 自己说了什么 —— 没有日志就只能猜。
os.makedirs(os.path.join(tmp, "pidlog"), exist_ok=True)
err7 = open(os.path.join(tmp, "pidlog", "hinit.err"), "w")
p7 = subprocess.Popen([HINIT, "--container"], env=env7,
                      stdout=subprocess.DEVNULL, stderr=err7,
                      start_new_session=True)
for _ in range(300):
    if connectable(pidsock):
        break
    time.sleep(0.02)

def ctl7(*args):
    return subprocess.run([HINITCTL] + list(args),
                          env=dict(env7, HINIT_SOCK=pidsock),
                          capture_output=True, text=True, timeout=20)

dp = read_pid(dpid)
ok(dp > 0, "pid-file 里读到了守护进程（%d）" % dp)
time.sleep(0.4)
st_d = ctl7("status", "d").stdout
ok('"state":"up"' in st_d, "bgprocess 主进程退出、真身还在 = up：%s" % st_d.strip()[:110])
ok(alive(dp), "主进程退出后真身还活着（发射架语义）")
ok(ctl7("stop", "d").returncode == 0, "stop d 返回成功")
# 等它真的死，而不是固定睡 3 秒。固定睡眠在慢机器上分不出
# "按宽限期停掉了"和"还没轮到它" —— 而这两件事的结论完全相反。
killed = False
for _ in range(160):              # 最多 8 秒
    if not alive(dp):
        killed = True
        break
    time.sleep(0.05)
# 真身必须被杀：signal-process-only 不保护"服务进程本身"
ok(killed, "signal-process-only 下 pid-file 真身仍被停掉（它是服务进程，不是进程组）")
if not killed:
    err7.flush()
    try:
        with open(os.path.join(tmp, "pidlog", "hinit.err")) as f:
            print("---- hinit 日志 ----")
            print(f.read()[-1500:])
    except OSError:
        pass
st_d2 = ctl7("status", "d").stdout
ok('"state":"down"' in st_d2, "真身被杀后落到 down")
try:
    os.kill(dp, signal.SIGKILL)
except OSError:
    pass
p7.terminate()
try:
    p7.wait(timeout=10)
except subprocess.TimeoutExpired:
    p7.kill()

# 8) stop-command 在 process 上 = 用它代替发信号。
#
#    这里判两件事，缺一件这组测试就没意义：
#    ① 停止命令真的跑了（ran 文件）；
#    ② 一个 term-signal 都没发（sig 文件不存在）。只判 ① 的话，一个"既跑
#       脚本又发信号"的实现照样过 —— 而那正是 dinit 明确排掉的语义。
sccfg = os.path.join(tmp, "sccfg")
os.makedirs(sccfg)
ep = os.path.join(tmp, "e.pid")
ran = os.path.join(tmp, "e.ran")
sig = os.path.join(tmp, "e.sig")
with open(os.path.join(sccfg, "e.conf"), "w") as f:
    f.write('type = process\nstop-timeout = 3\nterm-signal = USR1\n')
    f.write('stop-command = /bin/sh -c "kill -9 $(cat %s); echo ran > %s"\n'
            % (ep, ran))
    # svclex 只认双引号（单引号不分组，整串会被按空格切成 8 个参数撞上限）。
    # 所以外层双引号，里面给 trap 用单引号 —— sh 收得到原文，$$ 由它展开。
    # 四个 $：dinit 的变量替换把 $$ 压成一个字面 $（与 dinit 一致，不然真实
    # dinit 服务文件里的 $$ 全错），所以这里要写 $$$$ 才能让 sh 见到 $$。
    f.write('command = /bin/sh -c "echo $$$$ > %s; trap \'echo sig > %s\' USR1; '
            'while :; do sleep 0.2; done"\n' % (ep, sig))
scsock = os.path.join(tmp, "sc.sock")
env8 = dict(os.environ, HINIT_DIR=sccfg, HINIT_SOCK=scsock,
            HINIT_LOG_DIR=os.path.join(tmp, "sclog"), HINIT_NO_CGROUP="1")
p8 = subprocess.Popen([HINIT, "--container"], env=env8,
                      stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                      start_new_session=True)
for _ in range(300):
    if connectable(scsock):
        break
    time.sleep(0.02)

def ctl8(*args):
    return subprocess.run([HINITCTL] + list(args),
                          env=dict(env8, HINIT_SOCK=scsock),
                          capture_output=True, text=True, timeout=20)

time.sleep(0.5)
t0 = time.time()
ok(ctl8("stop", "e").returncode == 0, "stop e（配了 stop-command）返回成功")
for _ in range(200):
    if '"state":"down"' in ctl8("status", "e").stdout:
        break
    time.sleep(0.05)
el = time.time() - t0
ok(os.path.exists(ran), "stop-command 被执行了")
ok(not os.path.exists(sig), "配了 stop-command 就没发 term-signal（一个都没发）")
ok(el < 2.0, "靠停止命令几秒内就停完，没等宽限期（%.2fs）" % el)
ok('"state":"down"' in ctl8("status", "e").stdout, "e 落到 down")
p8.terminate()
try:
    p8.wait(timeout=10)
except subprocess.TimeoutExpired:
    p8.kill()

# 9) 真身留在进程组里（setsid 没成功的机器/实现）。
#
#    distro-ci 上第 7 组红过：那边 setsid 没让 sleep 逃出组，于是
#    pilot_on_exit 走的是"组里还有人"分支，从来没读过 pid-file，
#    daemon_pid 一直是 0 —— 停止时没有目标可发，宽限期一到就重发一次
#    SIGKILL，日志里七行 "stop timeout -> SIGKILL"，状态永远 stopping。
#    这条钉的就是"组里有活口时也要先读 pid-file"。
gcfg = os.path.join(tmp, "gcfg")
os.makedirs(gcfg)
gp = os.path.join(tmp, "g.pid")
with open(os.path.join(gcfg, "f.conf"), "w") as f:
    f.write('type = bgprocess\nsignal-process-only\nstop-timeout = 2\n'
            'pid-file = %s\n'
            'command = /bin/sh -c "sleep 300 & echo $! > %s; exit 0"\n'
            % (gp, gp))
gsock = os.path.join(tmp, "g.sock")
os.makedirs(os.path.join(tmp, "glog"), exist_ok=True)
env9 = dict(os.environ, HINIT_DIR=gcfg, HINIT_SOCK=gsock,
            HINIT_LOG_DIR=os.path.join(tmp, "glog"), HINIT_NO_CGROUP="1")
err9 = open(os.path.join(tmp, "glog", "hinit.err"), "w")
p9 = subprocess.Popen([HINIT, "--container"], env=env9,
                      stdout=subprocess.DEVNULL, stderr=err9,
                      start_new_session=True)
for _ in range(300):
    if connectable(gsock):
        break
    time.sleep(0.02)

def ctl9(*args):
    return subprocess.run([HINITCTL] + list(args),
                          env=dict(env9, HINIT_SOCK=gsock),
                          capture_output=True, text=True, timeout=20)

gf = read_pid(gp)
ok(gf > 0, "组内真身 pid 读到了（%d）" % gf)
time.sleep(0.4)
ok('"state":"up"' in ctl9("status", "f").stdout, "组里有活口 = up")
ok(ctl9("stop", "f").returncode == 0, "stop f 返回成功")
gkilled = False
for _ in range(160):
    if not alive(gf):
        gkilled = True
        break
    time.sleep(0.05)
ok(gkilled, "组内真身也被停掉（组里有活口时 pid-file 照样读了）")
ok('"state":"down"' in ctl9("status", "f").stdout, "f 落到 down（不再卡在 stopping）")
if not gkilled:
    err9.flush()
    try:
        with open(os.path.join(tmp, "glog", "hinit.err")) as f:
            print("---- hinit 日志 ----")
            print(f.read()[-1500:])
    except OSError:
        pass
try:
    os.kill(gf, signal.SIGKILL)
except OSError:
    pass
p9.terminate()
try:
    p9.wait(timeout=10)
except subprocess.TimeoutExpired:
    p9.kill()

# 10) start-interruptible / skippable
#
#    三件事分开判，因为它们互相能伪装：
#    ① 配了 start-interruptible，启动中被停就立刻断（不等 5 秒的启动脚本）；
#    ② 没配的必须等 —— 只判 ① 的话，一个"永远立刻打断"的实现也能过；
#    ③ skippable 只认**外部** SIGINT：我们发的取消（stop / 启动超时）
#       必须仍算失败，不能伪装成"跳过了"。
aicfg = os.path.join(tmp, "aicfg")
os.makedirs(aicfg)
for name, body in (("i1", "type = scripted\nstart-interruptible\ncommand = /bin/sleep 5\n"),
                   ("i2", "type = scripted\ncommand = /bin/sleep 5\n"),
                   ("i3", "type = scripted\nskippable\ncommand = /bin/sleep 5\n"),
                   # 我们自己发的取消（启动超时）不能被 skippable 伪装成"跳过了"。
                   # 这才是 skippable 最危险的那一面：一个没起来的服务被记成 up。
                   ("i4", "type = scripted\nskippable\nstart-timeout = 1\n"
                          "command = /bin/sleep 5\n")):
    with open(os.path.join(aicfg, name + ".conf"), "w") as f:
        f.write(body)
aisock = os.path.join(tmp, "ai.sock")
os.makedirs(os.path.join(tmp, "ailog"), exist_ok=True)
env10 = dict(os.environ, HINIT_DIR=aicfg, HINIT_SOCK=aisock,
             HINIT_LOG_DIR=os.path.join(tmp, "ailog"), HINIT_NO_CGROUP="1")
p10 = subprocess.Popen([HINIT, "--container"], env=env10,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                       start_new_session=True)
for _ in range(300):
    if connectable(aisock):
        break
    time.sleep(0.02)

def ctl10(*args):
    return subprocess.run([HINITCTL] + list(args),
                          env=dict(env10, HINIT_SOCK=aisock),
                          capture_output=True, text=True, timeout=20)

def st10(name):
    """取某个服务的 (state, pid)。"""
    d = json.loads(ctl10("status", name).stdout)
    for x in d["svc"]:
        if x["name"] == name:
            return x["state"], x["pid"]
    return "", 0

time.sleep(0.6)
ok(st10("i1")[0] == "starting", "三个服务都还在启动中")
ok(ctl10("stop", "i1").returncode == 0, "stop i1（配了 start-interruptible）返回成功")
fast = False
for _ in range(40):              # 最多 2 秒
    if st10("i1")[0] == "down":
        fast = True
        break
    time.sleep(0.05)
ok(fast, "配了 start-interruptible：启动被立刻打断，没等那个 5 秒的脚本")
ok(st10("i2")[0] == "starting", "没配的对照服务仍在等启动完成（判据不是永远为真）")

i3pid = st10("i3")[1]
ok(i3pid > 0, "拿到 i3 的启动脚本 pid")
try:
    os.kill(i3pid, signal.SIGINT)
except OSError:
    pass
skipped = False
for _ in range(60):
    if st10("i3")[0] == "up":
        skipped = True
        break
    time.sleep(0.05)
ok(skipped, "skippable：外部 SIGINT 打断启动 = 跳过并算启动完成（up）")

# i4 的 1 秒启动超时早就到了：那个 SIGINT 是我们发的，必须算失败。
time.sleep(1.6)
st4, _ = st10("i4")
ok(st4 != "up", "skippable 不吞我们自己发的取消（启动超时后不是 up，是 %s）" % st4)
p10.terminate()
try:
    p10.wait(timeout=10)
except subprocess.TimeoutExpired:
    p10.kill()

# 11) log-type = pipe + consumer-of：一个服务的输出进另一个服务的 stdin
#
#    判的是"字节真的从 w 的 1 走到了 c 的 0"，而不是"配置解析没报错"。
#    中间要跨：pipe 建在 hinit 这边、写端 dup 给 w、读端 dup 给 c、
#    两端都不许落在 hinit 手里把对端撑住。
lcfg = os.path.join(tmp, "lcfg")
os.makedirs(lcfg)
got = os.path.join(tmp, "got.txt")
with open(os.path.join(lcfg, "w.conf"), "w") as f:
    f.write('type = process\nlog-type = pipe\n'
            'command = /bin/sh -c "echo hello-from-w; sleep 5"\n')
with open(os.path.join(lcfg, "c.conf"), "w") as f:
    f.write('type = process\nconsumer-of = w\ndepends-on = w\n'
            'command = /bin/sh -c "head -1 > %s; sleep 30"\n' % got)
lsock = os.path.join(tmp, "l.sock")
os.makedirs(os.path.join(tmp, "llog"), exist_ok=True)
env11 = dict(os.environ, HINIT_DIR=lcfg, HINIT_SOCK=lsock,
             HINIT_LOG_DIR=os.path.join(tmp, "llog"), HINIT_NO_CGROUP="1")
p11 = subprocess.Popen([HINIT, "--container"], env=env11,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                       start_new_session=True)
for _ in range(300):
    if connectable(lsock):
        break
    time.sleep(0.02)

line = ""
for _ in range(120):
    try:
        with open(got) as f:
            line = f.read().strip()
    except OSError:
        line = ""
    if line:
        break
    time.sleep(0.05)
ok(line == "hello-from-w", "w 的输出进了 c 的 stdin（读到 '%s'）" % line)
p11.terminate()
try:
    p11.wait(timeout=10)
except subprocess.TimeoutExpired:
    p11.kill()

# 12) log-type = buffer + catlog：攒在内存里，控制面能取回来
#
#    判的是"catlog 拿到的是这个服务自己写的、顺序是旧→新、并且环形真的在
#    顶掉最旧的"，而不是"配置解析没报错"。最后一条判据尤其重要：
#    容量不生效时，catlog 看起来一切正常，只是它返回的是"从开机以来的全部"。
bufcfg = os.path.join(tmp, "bufcfg")
os.makedirs(bufcfg)
with open(os.path.join(bufcfg, "b1.conf"), "w") as f:
    f.write('type = process\nlog-type = buffer\nlog-buffer-size = 120\n'
            'command = /bin/sh -c "echo BUF-ONE; echo BUF-TWO; sleep 30"\n')
with open(os.path.join(bufcfg, "b2.conf"), "w") as f:
    f.write('type = process\nlog-type = buffer\nlog-buffer-size = 100\n'
            'command = /bin/sh -c "seq 1 50; sleep 30"\n')
with open(os.path.join(bufcfg, "b3.conf"), "w") as f:
    # 200 行 ~600 字节：缓冲装得下全部，但 catlog 一次只回 512 字节。
    # 这一条专门盯"取最新还是取最旧"—— 容量 100 的 b2 装得下时两种实现一样。
    f.write('type = process\nlog-type = buffer\nlog-buffer-size = 4000\n'
            'command = /bin/sh -c "seq 1 200; sleep 30"\n')
with open(os.path.join(bufcfg, "b4.conf"), "w") as f:
    # 给 reload 用：先 buffer、再 none、再 buffer。旧历史不该在换回来时复活。
    f.write('type = process\nlog-type = buffer\nlog-buffer-size = 4000\n'
            'command = /bin/sh -c "seq 1 5; sleep 30"\n')
with open(os.path.join(bufcfg, "n1.conf"), "w") as f:
    f.write('type = process\nlog-type = none\ncommand = /bin/sleep 30\n')
bsock = os.path.join(tmp, "buf.sock")
os.makedirs(os.path.join(tmp, "buflog"), exist_ok=True)
env12 = dict(os.environ, HINIT_DIR=bufcfg, HINIT_SOCK=bsock,
             HINIT_LOG_DIR=os.path.join(tmp, "buflog"), HINIT_NO_CGROUP="1")
p12 = subprocess.Popen([HINIT, "--container"], env=env12,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                       start_new_session=True)
for _ in range(300):
    if connectable(bsock):
        break
    time.sleep(0.02)

def ctl12(*args):
    return subprocess.run([HINITCTL] + list(args),
                          env=dict(env12, HINIT_SOCK=bsock),
                          capture_output=True, text=True, timeout=20)

# 等 b1 两行都进缓冲。不睡固定秒数 —— 慢机器上会假红。
bout = ""
for _ in range(120):
    bout = ctl12("catlog", "b1").stdout
    if "BUF-TWO" in bout:
        break
    time.sleep(0.05)
ok("BUF-ONE" in bout, "catlog 拿得到第一行（%r）" % bout[:80])
ok("BUF-TWO" in bout, "catlog 拿得到第二行")
ok(bout.find("BUF-ONE") < bout.find("BUF-TWO"), "catlog 输出从旧到新")
ok("{\"ok\":true" not in bout, "catlog 打的是日志本身，不是 JSON")

# b2 输出 50 行 ~140 字节，容量 100 —— 最前面的必须已经被顶掉
b2out = ""
for _ in range(120):
    b2out = ctl12("catlog", "b2").stdout
    if "50" in b2out:
        break
    time.sleep(0.05)
ok("50\n" in b2out, "最新一行还在（%r）" % b2out[-40:])
ok("1\n2\n" not in b2out, "容量满了以后最旧的被顶掉，不是无限攒")

# b3：catlog 必须落在最新端。取最旧的实现会返回 1..87，看起来也"有内容"
b3out = ""
for _ in range(120):
    b3out = ctl12("catlog", "b3").stdout
    if "200" in b3out:
        break
    time.sleep(0.05)
ok("\n200\n" in b3out, "catlog 给的是最后一行（尾部是 %r）" % b3out[-12:])
ok("1\n2\n" not in b3out, "catlog 不含最早的行")   # seq 从 1 开始，取最旧时开头就是这句
ok(b3out.startswith("hinitctl:") is False, "没有多余的 stderr 混进 stdout")

# b4：reload 把 log-type 换掉之后，旧的历史缓冲必须已经还掉。
#     留着的话，切回 buffer 时 catlog 会突然吐出一屏"服务刚写过"的过期日志。
b4out = ""
for _ in range(120):
    b4out = ctl12("catlog", "b4").stdout
    if "5\n" in b4out:
        break
    time.sleep(0.05)
ok(b4out.count("\n") == 5, "b4 缓冲里有 seq 的五行（%r）" % b4out[:40])

def bw4(body):
    with open(os.path.join(bufcfg, "b4.conf"), "w") as f:
        f.write(body)

bw4('type = process\nlog-type = none\ncommand = /bin/sh -c "seq 1 5; sleep 30"\n')
ok(ctl12("reload").returncode == 0, "reload 成 none 成功")
gone = False
for _ in range(80):
    if ctl12("catlog", "b4").returncode != 0:
        gone = True
        break
    time.sleep(0.05)
ok(gone, "换成 none 之后 catlog 明确拒绝")

bw4('type = process\nlog-type = buffer\nlog-buffer-size = 4000\n'
    'command = /bin/sh -c "seq 1 5; sleep 30"\n')
ok(ctl12("reload").returncode == 0, "reload 回 buffer 成功")
time.sleep(0.3)          # 服务在 sleep，不会有新输出
r4 = ctl12("catlog", "b4")
ok(r4.returncode == 0, "换回 buffer 后 catlog 可用（%r）" % r4.stdout[:80])
ok(r4.stdout == "", "换回 buffer 后旧历史没有复活（%r）" % r4.stdout[:80])

# 没配 buffer 的服务：明确拒绝，不返回空串
r = ctl12("catlog", "n1")
ok(r.returncode != 0 and "buffer" in r.stdout, "非 buffer 服务明确报错（%r）" % r.stdout[:80])
r = ctl12("catlog", "nope")
ok(r.returncode != 0, "不存在的服务报错")

# 缓冲里的东西不该同时进统一日志：那会让 catlog 看起来像重复
ulog = b""
for name in os.listdir(os.path.join(tmp, "buflog")):
    with open(os.path.join(tmp, "buflog", name), "rb") as f:
        ulog += f.read()
ok(b"BUF-ONE" not in ulog, "buffer 的内容不进统一日志")

p12.terminate()
try:
    p12.wait(timeout=10)
except subprocess.TimeoutExpired:
    p12.kill()

for pid in (pa, pb):
    try:
        os.kill(pid, signal.SIGKILL)
    except OSError:
        pass
p6.terminate()
try:
    p6.wait(timeout=10)
except subprocess.TimeoutExpired:
    p6.kill()

print("integration/control: %d failed" % fails)
sys.exit(1 if fails else 0)
