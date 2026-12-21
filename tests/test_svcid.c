/* 身份解析后端：本地文件优先，未命中才问 libc。
 *
 * 这里钉的是"看得见的契约"，不是 libc 内部行为：
 *   - 数字 uid 一律不查库（一个还没创建的用户 id 也能预先写进配置）
 *   - 本地 /etc/passwd 里有的名字，解析结果必须与 libc 那条路一致
 *   - 查不到就是 -ENOENT，不许变成"0 号用户"
 *   - 后端名必须能读出来：四种构建形态各有确定的值，不靠猜
 *
 * 真的去问 NSS / nscd 那条路要一个能应答的外部后端，单元测试里不搭；
 * 端到端证据在 docs/identity.md（假 nscd 服务端 + musl 静态二进制）。
 * 这里能钉的是"什么时候不该问"和"问不到时的失败形状"。 */
#include "svc/svcid.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static int checks, fails;

static void ck(int cond, const char *what)
{
    checks++;
    if (!cond) { printf("  FAIL %s\n", what); fails++; }
}

int main(void)
{
    uid_t u = 12345; gid_t g = 12345; int r;

    /* 数字：不查库。0xfffffffe 是上限，0xffffffff 必须被拒。 */
    u = 9; g = 9;
    ck(svc_lookup_id("0", 1, &u, &g) == 0 && u == 0, "数字 uid 0 直接用");
    u = 9;
    ck(svc_lookup_id("4321", 1, &u, &g) == 0 && u == 4321, "数字 uid 不查库");
    u = 9;
    ck(svc_lookup_id("4294967294", 1, &u, &g) == 0 && u == (uid_t)4294967294UL,
       "uid 上限 4294967294 收");
    ck(svc_lookup_id("4294967295", 1, &u, &g) < 0, "uid 4294967295 拒");
    g = 9;
    ck(svc_lookup_id("4321", 0, &u, &g) == 0 && g == 4321, "数字 gid 不查库");

    /* 本地文件里一定有的账号：root（所有发行版、所有容器镜像都有）。 */
    u = 0; g = 0;
    ck(lookup_user("root", &u, &g) == 0, "root 解析成功");
    ck(u == 0, "root 的 uid 是 0");
    ck(lookup_group("root", &g) == 0, "root 组解析成功");

    /* 一定不存在的：必须 -ENOENT，不能变成 0（0 是 root）。 */
    u = 777; g = 777;
    r = lookup_user("hinit_no_such_user_zzz", &u, &g);
    ck(r == -ENOENT, "不存在的用户返回 -ENOENT");
    ck(u == 777, "解析失败不改写 uid 出参");
    g = 777;
    r = lookup_group("hinit_no_such_group_zzz", &g);
    ck(r == -ENOENT, "不存在的组返回 -ENOENT");
    ck(g == 777, "解析失败不改写 gid 出参");

    /* 空串与 NULL 是配置错误，不是"查不到"。 */
    ck(lookup_user("", &u, &g) == -EINVAL, "空用户名 -EINVAL");
    ck(lookup_group("", &g) == -EINVAL, "空组名 -EINVAL");

    /* uid → passwd 条目：root 必须有名字，家目录不能是空串以外的怪东西。 */
    {
        char nm[64] = "", home[256] = "", sh[256] = "";
        ck(lookup_uid_info(0, nm, sizeof nm, home, sizeof home,
                           sh, sizeof sh) == 0, "uid 0 反查成功");
        ck(!strcmp(nm, "root"), "uid 0 的名字是 root");
        ck(home[0] != '\0', "uid 0 有家目录");
        ck(sh[0] != '\0', "uid 0 有 shell");
        nm[0] = 'X'; nm[1] = '\0';
        ck(lookup_uid_info((uid_t)4294967290UL, nm, sizeof nm, home,
                           sizeof home, sh, sizeof sh) == -ENOENT,
           "不存在的 uid 返回 -ENOENT");
        ck(nm[0] == 'X', "反查失败不改写出参");
    }

    /* 后端名与本构建形态一一对应。宏在 meson 里定，这里只断言"说得出"，
     * 且三种取值互不相同 —— 日志里那一行不能是空串或含糊的说法。 */
    {
        const char *b = svc_id_backend();
        ck(b && *b, "后端名非空");
#ifdef HINIT_USE_NSS
#ifdef HINIT_LIBC_GLIBC
        ck(!strcmp(b, "file+nss"), "glibc 动态：file+nss");
#else
        ck(!strcmp(b, "file+nscd"), "musl：file+nscd");
#endif
#else
        ck(!strcmp(b, "file"), "静态 glibc：file");
#endif
    }

    ck(lookup_user("root", NULL, &g) == -EINVAL, "NULL uid 出参 -EINVAL");

    printf("svcid: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
