project('hinit', 'c',
  version: '0.1.0',
  meson_version: '>=1.1',
  default_options: [
    'buildtype=debugoptimized',
    'warning_level=2',        # -Wall -Wextra；不用 3，-Wpedantic 会和 _GNU_SOURCE 打架
    'werror=true',
    'c_std=none',          # 标准由下面探测决定，不用 Meson 内置那一套
  ])

cc = meson.get_compiler('c')

# C 标准：从新到旧试，编译器认哪个就用哪个。
#
# 各家用词不一致：gcc 11 只认 -std=c2x，gcc 13+ 和 clang 16+ 认 -std=c23，
# gcc 15+ / clang 20+ 才认 -std=c2y。写死任何一个都会在另一半上炸，所以问
# 编译器而不是猜。用 -Dstd=c17 可以强制回到低标准验兼容性。
#
# 探测链从新到旧，意味着**滚动发行版会自动用上 c2y** —— 那些发行版的编译器
# 本来就更严，用它们编旧标准等于把最锋利的那把刀收起来。本地 gcc 11 走到
# c2x 就停，CI 的 arch / chimera 走 c2y，两边各自编到自己的上限。
_std_opt = get_option('std')

# 显式指定就不探测：要求 c2y 就是 c2y，编译器不认就在编译期报错。
# 探测链在这里是有害的 —— has_argument 失败是静默的（meson 只打 YES 不打印
# 失败的那条），于是"要求 c2y"变成"悄悄退回 c23"，而日志里看起来一切正常。
_c_std_arg = ''
if _std_opt != 'auto'
  _c_std_arg = '-std=' + _std_opt
else
  foreach _cand : ['-std=c2y', '-std=c23', '-std=c2x', '-std=c17']
    if _c_std_arg == '' and cc.has_argument(_cand)
      _c_std_arg = _cand
    endif
  endforeach
  if _c_std_arg == ''
    error('编译器不支持 C17，无法构建')
  endif
endif
add_project_arguments(_c_std_arg, language: 'c')
message('C 标准: ' + _c_std_arg)

# run-as 的身份解析后端按构建形态分流，规则是「先本地文件，未命中问 libc」：
#   动态（glibc）—— file+nss：NSS，能查 LDAP / sssd / winbind
#   动态（musl）  —— file+nscd：musl 内建的 nscd 协议客户端
#   静态（musl）  —— file+nscd：同一个客户端，普通代码不是 dlopen，静态就带
#   静态（glibc） —— file：只有这一种没有 libc 回落
# 第四行不是「用不了」。glibc 2.34 起 files / dns 已经编进 libc，静态链接调
# getpwnam_r 只有一个「requires at runtime the shared libraries」的通用警告，
# 实测能跑出正确结果（docs/identity.md 有命令与输出）。准确的说法是「静态
# glibc 的外部后端用不了」：ldap / sss / winbind 仍要运行时 dlopen
# libnss_*.so.2，initramfs 里没有。所以它只读文件 —— 行为只取决于那份
# /etc/passwd，不取决于运行期能否 dlopen。
have_glibc = cc.has_header_symbol('features.h', '__GLIBC__')
message('libc: ' + (have_glibc ? 'glibc' : '非 glibc（musl 等）'))
# 宏挂在这里，由各 target 自己决定传不传，不进 add_project_arguments。
#
# 附加组为什么也跟着走 libc：dinit 的 run-as 写名字时要「按系统组数据库初始化
# 附加组」（dinit-service.5），在 musl 上那份 dinit 用的就是 musl 的 initgroups
# —— 和配置语义对齐比省一次 socket 更重要。代价是：run-as 写名字时，一个卡住
# 的 nscd / LDAP 服务端能阻塞 spawn。这是 dinit 也有的性质，写在 docs 里。
nss_args = ['-DHINIT_USE_NSS=1', '-DHINIT_USE_NSS_GROUPS=1'] + \
           (have_glibc ? ['-DHINIT_LIBC_GLIBC=1'] : [])

add_project_arguments('-D_GNU_SOURCE', language: 'c')


foreach w : ['-Wshadow', '-Wstrict-prototypes', '-Wmissing-prototypes']
  if cc.has_argument(w)
    add_project_arguments(w, language: 'c')
  endif
endforeach

# C2y 把 0755 这种八进制字面量标成 deprecated，替代写法 0o755 是 C23 才有的。
# 这个代码要 C17 可编 —— 八进制在这里是唯一可行的写法，没有对应的修法。
# 所以只关这一条；其它 c2y 新增的警告照旧 -Werror（钉 c2y 的价值就在那部分）。
#
# 用正向探测而不是直接写 -Wno-：clang 对未知的 -Wno-foo 会给
# "unknown warning option"，在 -Werror 下直接变成错误。
if cc.has_argument('-Wdeprecated-octal-literals')
  add_project_arguments('-Wno-deprecated-octal-literals', language: 'c')
endif

inc = include_directories('src')

core_src = files(
  'src/core/prim.c',
  'src/core/parse.c',
  'src/core/cgroup.c', 'src/core/capiab.c',
  'src/core/state.c',
  'src/svc/svcdef.c', 'src/svc/svcid.c', 'src/svc/svclim.c', 'src/svc/svccon.c', 'src/svc/svclog.c', 'src/svc/console.c', 'src/svc/svclex.c', 'src/svc/svcdeps.c', 'src/svc/subst.c', 'src/svc/reload.c',
  'src/svc/sock.c',
  'src/svc/sched.c', 'src/svc/pilot.c',
  'src/svc/control.c',
  'src/pid1/svcmgr.c',
  'src/pid1/init.c',
  'src/pid1/user.c',
)

# ---- 产品二进制 ----
# b_ndebug=false：调试期 assert 就是要炸（state_set 的非法转移靠它立刻暴露）
hinit = executable('hinit',
  core_src, 'src/pid1/main.c',
  include_directories: inc,
  c_args: nss_args,
  override_options: ['b_ndebug=false'],
  install: true)

# ---- 静态版：initramfs / QEMU 当 PID 1 用 ----
# sanitizer 与 -static 互斥（gcc: "cannot specify -static with -fsanitize=address"），
# 所以开了 sanitizer 就不出静态版 —— ASan 跑的是测试和动态二进制。
have_static = get_option('b_sanitize') == 'none' and \
              cc.links('int main(void){return 0;}', args: '-static')
if get_option('static_binary') and have_static
  executable('hinit-static',
    core_src, 'src/pid1/main.c',
    include_directories: inc,
    c_args: have_glibc ? [] : nss_args,
    override_options: ['b_ndebug=false'],
    link_args: ['-static'],
    build_by_default: true)
endif

# ---- hinitctl：控制面客户端 ----
# 独立二进制，不链接 core_src —— 客户端和服务端之间只有 JSON 这一层契约。
hinitctl = executable('hinitctl', 'client/hinitctl.c', install: true)
if have_static and get_option('static_binary')
  executable('hinitctl-static', 'client/hinitctl.c',
    link_args: ['-static'],
    build_by_default: true)
endif

# ---- 测试 ----
# 两个 target 各自钉死 b_ndebug，不依赖构建类型。
# 这是 Makefile 双目录做法换成 Meson 后最直接的收益。
test_state = executable('test_state',
  'tests/test_state.c', 'src/core/state.c',
  include_directories: inc,
  override_options: ['b_ndebug=true'])       # NDEBUG：验证拒绝路径不靠 assert

test_assert = executable('test_assert',
  'tests/test_assert.c', 'src/core/state.c',
  include_directories: inc,
  override_options: ['b_ndebug=false'])      # 强制 assert：验证非法转移会 abort

# 测试也挂 nss_args + groups_args：让 glibc 动态构建的 CI 真的走 NSS 那条分支，
# 而不是只测了回落路径。两者行为必须一致，测试要在两条路上都成立。
test_config = executable('test_config',
  'tests/test_config.c', 'src/svc/svcdef.c', 'src/svc/svcid.c', 'src/svc/svclim.c', 'src/svc/svccon.c', 'src/svc/svclog.c', 'src/svc/console.c', 'src/svc/svclex.c', 'src/svc/svcdeps.c', 'src/svc/sock.c', 'src/svc/subst.c', 'src/core/capiab.c', 'src/svc/reload.c', 'src/core/prim.c', 'src/core/state.c', 'src/core/parse.c',
  include_directories: inc,
  c_args: nss_args,
  override_options: ['b_ndebug=true'])

test_sock = executable('test_sock',
  'tests/test_sock.c', 'src/svc/sock.c',
  include_directories: inc,
  override_options: ['b_ndebug=true'])


test('sock', test_sock, suite: 'unit')

test_spawn = executable('test_spawn',
  'tests/test_spawn.c', 'src/core/prim.c', 'src/core/parse.c', 'src/core/capiab.c',
  include_directories: inc)
test('spawn', test_spawn, suite: 'unit')

test_console = executable('test_console',
  'tests/test_console.c', 'src/svc/console.c', 'src/svc/svccon.c', 'src/svc/svclog.c', 'src/svc/svcid.c', 'src/svc/svcdef.c', 'src/svc/subst.c',
  'src/svc/svcid.c', 'src/svc/svclim.c', 'src/svc/svclex.c', 'src/svc/svcdeps.c',
  'src/core/prim.c', 'src/core/parse.c', 'src/core/state.c', 'src/core/capiab.c',
  include_directories: inc)
test('console', test_console, suite: 'unit')

test_caps = executable('test_caps',
  'tests/test_caps.c', 'src/core/capiab.c',
  include_directories: inc)
test('caps', test_caps, suite: 'unit')

test_reap = executable('test_reap',
  'tests/test_reap.c', 'src/core/prim.c', 'src/core/capiab.c', 'src/core/parse.c',
  include_directories: inc)
test('reap', test_reap, suite: 'unit')

test('state', test_state, suite: 'unit')

test_sched = executable('test_sched',
  'tests/test_sched.c', 'src/svc/svcdef.c', 'src/svc/subst.c', 'src/svc/svcid.c', 'src/svc/svclim.c', 'src/svc/svccon.c', 'src/svc/svclog.c', 'src/svc/console.c', 'src/svc/svclex.c', 'src/svc/svcdeps.c',
  'src/svc/sched.c', 'src/svc/pilot.c', 'src/core/prim.c', 'src/core/state.c',
  'src/core/cgroup.c', 'src/core/capiab.c', 'src/core/parse.c',
  include_directories: inc)
test('sched', test_sched, suite: 'unit')
test('config', test_config, suite: 'unit')

test_options = executable('test_options',
  'tests/test_options.c', 'src/svc/svcdef.c', 'src/svc/svcid.c', 'src/svc/svclim.c', 'src/svc/svccon.c', 'src/svc/svclog.c', 'src/svc/console.c', 'src/svc/svclex.c', 'src/svc/svcdeps.c', 'src/svc/sock.c', 'src/svc/subst.c', 'src/core/capiab.c', 'src/svc/reload.c', 'src/core/prim.c', 'src/core/state.c', 'src/core/parse.c',
  include_directories: inc,
  c_args: nss_args,
  override_options: ['b_ndebug=true'])
test('options', test_options, suite: 'unit')

test_subst = executable('test_subst',
  'tests/test_subst.c', 'src/svc/subst.c', 'src/svc/svclex.c', 'src/core/parse.c',
  include_directories: inc, c_args: nss_args,
  override_options: ['b_ndebug=true'])
test('subst', test_subst, suite: 'unit')

test_cmdsubst = executable('test_cmdsubst',
  'tests/test_cmdsubst.c', 'src/svc/svcdef.c', 'src/svc/svcid.c', 'src/svc/svclim.c', 'src/svc/svccon.c', 'src/svc/svclog.c', 'src/svc/console.c', 'src/svc/svclex.c', 'src/svc/svcdeps.c', 'src/svc/sock.c', 'src/svc/subst.c', 'src/core/capiab.c', 'src/svc/reload.c', 'src/core/prim.c', 'src/core/state.c', 'src/core/parse.c',
  include_directories: inc,
  c_args: nss_args,
  override_options: ['b_ndebug=true'])
test('cmdsubst', test_cmdsubst, suite: 'unit')

test_syntax = executable('test_syntax',
  'tests/test_syntax.c', 'src/svc/svcdef.c', 'src/svc/svcid.c', 'src/svc/svclim.c', 'src/svc/svccon.c', 'src/svc/svclog.c', 'src/svc/console.c', 'src/svc/svclex.c', 'src/svc/svcdeps.c', 'src/svc/subst.c', 'src/core/prim.c', 'src/core/state.c', 'src/core/parse.c', 'src/core/capiab.c',
  include_directories: inc,
  c_args: nss_args,
  override_options: ['b_ndebug=true'])
test('syntax', test_syntax, suite: 'unit')

test_consume = executable('test_consume',
  'tests/test_consume.c', 'src/svc/svcdef.c', 'src/svc/svcid.c', 'src/svc/svclim.c', 'src/svc/svccon.c', 'src/svc/svclog.c', 'src/svc/console.c', 'src/svc/svclex.c', 'src/svc/svcdeps.c', 'src/svc/subst.c', 'src/core/prim.c', 'src/core/state.c', 'src/core/parse.c', 'src/core/capiab.c',
  include_directories: inc,
  c_args: nss_args,
  override_options: ['b_ndebug=true'])
test('consume', test_consume, suite: 'unit')

test_svcid = executable('test_svcid',
  'tests/test_svcid.c', 'src/svc/svcid.c', 'src/core/prim.c',
  'src/core/parse.c', 'src/core/capiab.c',
  include_directories: inc,
  c_args: nss_args,
  override_options: ['b_ndebug=true'])
test('svcid', test_svcid, suite: 'unit')

# run-as 走外部后端那条路，单元测试里不搭（见 test_svcid.c 的注释）。
# 这个脚本补那个缺口：需要 sd-nssd 与 musl 编译器，缺任一项就退 77 变 SKIP，
# 所以在 CI 里它只保证脚本本身还能跑到 skip 分支。
test('nscd-e2e', find_program('tools/check-nscd-e2e.sh'), suite: 'unit')

test_control = executable('test_control',
  'tests/test_control.c', 'src/svc/control.c', 'src/svc/sock.c',
  'src/svc/svclog.c', 'src/svc/svcid.c', 'src/svc/svclex.c', 'src/core/state.c',
  'src/core/prim.c', 'src/core/parse.c', 'src/core/capiab.c',
  include_directories: inc,
  override_options: ['b_ndebug=true'])

test('control', test_control, suite: 'unit')

test('assert', test_assert, suite: 'unit')

# 安全判据的解析单测：畸形输入只能靠穷举打，环境碰不到。
test_parse = executable('test_parse',
  'tests/test_parse.c', 'src/core/parse.c',
  include_directories: inc,
  override_options: ['b_ndebug=true'])
test('parse', test_parse, suite: 'unit')

# ---- 集成：走真的 svcmgr_run()，单测 control.c 抓不到全局状态 ----
py3 = find_program('python3', required: false)
if py3.found()
  test('integration-control', py3,
    args: [files('tests/integration/control.py'), hinit, hinitctl],
    depends: [hinit, hinitctl],
    timeout: 120,
    suite: 'integration')
endif

# ---- 判据：源码目录跑，不是构建目录 ----
run_target('check',
  command: [find_program('sh'), '-c',
    'cd "@0@" && ./checks/checks.sh . ; ./checks/layers.sh src'
      .format(meson.current_source_dir())])
