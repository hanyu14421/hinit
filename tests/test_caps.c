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

int main(void)
{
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

    printf("caps: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
