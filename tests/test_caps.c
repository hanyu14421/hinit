/* capabilities（IAB 三向量）的解析与落地测试。
 *
 * 两段完全不同性质的判据：
 *
 *   解析   纯字符串，任何权限都跑，所有边界都在这测。
 *   落地   必须有 CAP_SETPCAP 才有意义。root 下验真值（从 /proc/self/status
 *          读回 CapInh / CapAmb / CapBnd），非 root 下验 EPERM 反证 ——
 *          "能不能设"是 hinit 的行为，"设成什么"是内核的记账，两回事。
 *
 * 为什么非 root 下不能验真值：非 root 进程的 permitted 本来就是 0，
 * inheritable 只能是 permitted 的子集，所以设 I 一定 EPERM。这时进程
 * 根本没资格谈"我设成了什么"，只能谈"我被拒了"。
 */
#include "core/capiab.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>

static int fails, checks;

#define OK(c) do {                                            \
    checks++;                                                 \
    if (!(c)) {                                               \
        printf("FAIL  %s:%d  %s\n", __FILE__, __LINE__, #c);   \
        fails++;                                              \
    }                                                         \
} while (0)

static caps_iab_t parse_on(caps_iab_t *inout, const char *text, int plus, int *rc_out)
{
    caps_iab_t c;
    char err[256] = "";
    if (inout) c = *inout;
    else memset(&c, 0, sizeof c);
    const int rc = caps_parse(text, &c, plus, err, sizeof err);
    if (rc_out) *rc_out = rc;
    if (rc < 0) printf("      (解析被拒，理由: %s)\n", err);
    if (inout) *inout = c;
    return c;
}

static caps_iab_t parse(const char *text, int plus, int *rc_out)
{
    return parse_on(NULL, text, plus, rc_out);
}

/* 读 /proc/self/status 里某一行的十六进制掩码。CapInh/CapAmb/CapBnd 都是
 * 64 位十六进制，没有 0x 前缀。 */
static uint64_t read_mask(const char *key)
{
    FILE *f = fopen("/proc/self/status", "re");
    if (!f) return 0;
    char line[256];
    uint64_t v = 0;
    const size_t kl = strlen(key);
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, key, kl) && line[kl] == ':') {
            unsigned long long tmp = 0;
            (void)sscanf(line + kl + 1, "%llx", &tmp);
            v = (uint64_t)tmp;
            break;
        }
    }
    fclose(f);
    return v;
}

/* CAP_SETPCAP 在位 = 这个进程真有资格改别人的能力集合（也就是能改自己的
 * bounding / inheritable）。root 不一定有 —— 容器里默认就被丢掉了。 */
static int have_cap_setpcap(void)
{
    return (read_mask("CapPrm") & (1ULL << 8)) != 0;
}

/* exec 之后读自己的 CapEff 报成十六进制。父进程用一个管道接。
 * 这条路径专供 securebits 的行为反证 —— 那个键没有读回接口，
 * 只有"exec 之后还有没有能力"这一个可观察的事实。 */
/* 返回 0 表示"这条路径走通了，*out 是 exec 之后的 CapEff"；非 0 表示
 * 路径本身没走通（fork/pipe 失败、apply 失败、exec 失败、没数据）。
 *
 * 这个区分是承重的。上一版这里直接返回 0，于是
 *
 *   secbits_apply 失败 -> 子进程 _exit(9) -> 管道没数据 -> 返回 0
 *
 * 和"设置成功、CapEff 真的是 0"是同一个值，测试照样通过。安全的判据
 * 混进了自己的失败信号，等于把"没做成"记成"做到了"。
 *
 * 失败用例由调用方用 force_fail 造出来，专门验这一点。 */
static int capeff_via_exec(int noroot, int force_fail, uint64_t *out)
{
    int p[2];
    if (pipe(p) < 0) return -1;
    const pid_t c = fork();
    if (c < 0) { close(p[0]); close(p[1]); return -1; }
    if (c == 0) {
        close(p[0]);
        (void)dup2(p[1], 1);
        close(p[1]);
        if (force_fail) _exit(9);        /* 模拟"设置失败" */
        if (noroot) {
            secbits_t sb = { .bits = 1u << 0 /* SECBIT_NOROOT */, .set = 1 };
            if (secbits_apply(&sb) != 0) _exit(9);
        }
        execl("/proc/self/exe", "test_caps", "--report-caps", (char *)NULL);
        _exit(8);                        /* execl 失败不该发生 */
    }
    close(p[1]);
    char buf[64] = "";
    const ssize_t n = read(p[0], buf, sizeof buf - 1);
    close(p[0]);
    int st = 0;
    if (waitpid(c, &st, 0) < 0) return -1;
    /* 子进程必须正常退出且退出码为 0。少了这一条，"设置失败"和"结果是 0"
     * 就分不开 —— 判据失败时最该报的是"我没测到"，而不是"通过"。 */
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) return -1;
    if (n <= 0) return -1;
    buf[n] = '\0';
    *out = (uint64_t)strtoull(buf, NULL, 16);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--report-caps")) {
        printf("%llx\n", (unsigned long long)read_mask("CapEff"));
        return 0;
    }

    /* ---- 解析：单个前缀 ---- */
    int rc = 0;
    caps_iab_t c = parse("^CAP_NET_BIND_SERVICE", 0, &rc);
    OK(rc == 0);
    OK(c.set == 1);
    OK(c.inh == (1ULL << 10));      /* ^ 同时进 I 和 A */
    OK(c.amb == (1ULL << 10));
    OK(c.blk == 0);

    c = parse("%CAP_NET_RAW", 0, &rc);
    OK(rc == 0 && c.inh == 0 && c.amb == (1ULL << 13) && c.blk == 0);

    c = parse("!CAP_SYS_ADMIN", 0, &rc);
    OK(rc == 0 && c.inh == 0 && c.amb == 0 && c.blk == (1ULL << 21));

    c = parse("cap_setuid", 0, &rc);  /* 无前缀 + 小写 + 无 CAP_ */
    OK(rc == 0 && c.inh == (1ULL << 7) && c.amb == 0);

    /* 逗号和空白混着写都得认 —— dinit 的 IAB 是"逗号分隔"，
     * 但抄来的配置里空格也常见，不认的话报错理由会是"不认识 'cap_x '" */
    c = parse("^cap_net_bind_service, !cap_sys_admin  %cap_kill", 0, &rc);
    OK(rc == 0);
    OK(c.inh == (1ULL << 10));
    OK(c.amb == ((1ULL << 10) | (1ULL << 5)));
    OK(c.blk == (1ULL << 21));

    /* ---- 覆盖 vs 追加 ---- */
    c = parse("^cap_kill", 0, &rc);
    OK(rc == 0 && c.amb == (1ULL << 5));
    c = parse_on(&c, "^cap_net_raw", 0, &rc);   /* = 语义：覆盖 */
    OK(rc == 0 && c.amb == (1ULL << 13) && c.inh == (1ULL << 13));
    c = parse_on(&c, "^cap_kill", 1, &rc);   /* += 语义：追加 */
    OK(rc == 0);
    OK((c.amb & (1ULL << 5)) != 0 && (c.amb & (1ULL << 13)) != 0);

    /* ---- 拒绝的几种 ---- */
    (void)parse("^cap_does_not_exist", 0, &rc);
    OK(rc < 0);                              /* 名字不认识：不猜位号 */
    (void)parse("^", 0, &rc);
    OK(rc < 0);                              /* 只有前缀 */
    /* 同一个位既抬 ambient 又砍 bounding：砍完永远抬不起来，自相矛盾 */
    (void)parse("^cap_kill,!cap_kill", 0, &rc);
    OK(rc < 0);
    /* 顺序反过来也一样 —— 判据是整个集合，不是"先写的赢" */
    (void)parse("!cap_kill,^cap_kill", 0, &rc);
    OK(rc < 0);

    /* ---- 落地 ---- */
    const int am_root = geteuid() == 0;
    const pid_t p = fork();
    if (p == 0) {
        caps_iab_t t = parse("^cap_net_bind_service,!cap_sys_admin", 0, &rc);
        if (rc != 0) _exit(10);
        const int rc2 = caps_apply(&t);
        if (rc2 != 0) _exit(rc2 == EPERM ? 2 : 3);
        /* 真值从子进程自己的 /proc 读回，父进程拿不到别人的 */
        const int ok_amb = (read_mask("CapAmb") & (1ULL << 10)) != 0;
        const int ok_bnd = (read_mask("CapBnd") & (1ULL << 21)) == 0;
        const int ok_inh = (read_mask("CapInh") & (1ULL << 10)) != 0;
        _exit(ok_amb && ok_bnd && ok_inh ? 0 : 1);
    }
    int st = 0;
    (void)waitpid(p, &st, 0);
    const int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    printf("      caps_apply: root=%d exit=%d\n", am_root, code);
    if (am_root && have_cap_setpcap()) {
        OK(code == 0);                       /* 有权限就必须真设上 */
    } else {
        /* 没权限时必须明确失败，而不是"看起来成功了" ——
         * 静默不放权比报错更糟：配置里写着 capabilities，日志里什么都没有。 */
        OK(code == 2);
    }

    /* ---- securebits：解析 ---- */
    {
        secbits_t sb;
        char e[256] = "";
        memset(&sb, 0, sizeof sb);
        OK(secbits_parse("noroot", &sb, 0, e, sizeof e) == 0);
        OK(sb.set == 1 && sb.bits == (1u << 0));
        OK(secbits_parse("keep-caps-locked", &sb, 0, e, sizeof e) == 0);
        OK(sb.bits == ((1u << 4) | (1u << 5)));   /* 锁定是把 lock 位一起置 */
        OK(secbits_parse("no-setuid-fixup noroot", &sb, 0, e, sizeof e) == 0);
        OK(sb.bits == ((1u << 2) | (1u << 0)));
        sb.bits = 1u << 2;                        /* += 语义：并进去，不覆盖 */
        OK(secbits_parse("noroot", &sb, 1, e, sizeof e) == 0);
        OK(sb.bits == ((1u << 2) | (1u << 0)));
        OK(secbits_parse("no-cap-ambient-raise", &sb, 0, e, sizeof e) < 0);
        OK(secbits_parse("noroot-bogus", &sb, 0, e, sizeof e) < 0);
    }

    /* ---- securebits：行为反证（只有 root 有信息量） ---- */
    if (geteuid() == 0) {
        uint64_t plain = 0, noroot = 0, junk = 0;
        const int r1 = capeff_via_exec(0, 0, &plain);
        const int r2 = capeff_via_exec(1, 0, &noroot);
        printf("      securebits: CapEff 无 noroot=%llx (rc=%d) 有 noroot=%llx (rc=%d)\n",
               (unsigned long long)plain, r1, (unsigned long long)noroot, r2);
        /* 路径本身必须走通。走不通时下面的判据全是假的，先在这里拦下。 */
        OK(r1 == 0);
        OK(r2 == 0);
        /* 对照组必须非零，否则这个判据什么也没测到 ——
         * 一个"两个都是 0"的测试看起来永远通过，其实是被测环境没资格。 */
        OK(plain != 0);
        OK(noroot == 0);
        /* 反过来的那一条：子进程自己失败时，绝不能返回值当成 0 收下。
         * 这是图里指出的漏洞的回归 —— 上一版这里会得到 0 并且通过。 */
        OK(capeff_via_exec(0, 1, &junk) != 0);
    }

    printf("caps: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
