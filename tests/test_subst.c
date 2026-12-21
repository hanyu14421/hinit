/* dinit 的变量替换。判据只钉"能观察到的东西"：展开结果、错误的有无。
 * 不钉内部实现，所以以后换实现方式不用改这里。 */
#include "svc/subst.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int ncheck, nfail;

static void chk(const char *what, const char *got, const char *want)
{
    ncheck++;
    if (strcmp(got, want) != 0) {
        nfail++;
        printf("FAIL %s\n  got  [%s]\n  want [%s]\n", what, got, want);
    }
}

/* 展开成功且等于 want。 */
static void eq(const char *what, const char *in, const char *arg, const char *want)
{
    char out[512], err[256] = {0};
    const int r = subst_value(in, out, sizeof out, arg, err, sizeof err, 1);
    if (r < 0) {
        ncheck++;
        nfail++;
        printf("FAIL %s\n  意外失败: %s\n", what, err);
        return;
    }
    chk(what, out, want);
}

/* 必须失败。 */
static void bad(const char *what, const char *in, const char *arg)
{
    char out[512], err[256] = {0};
    ncheck++;
    const int r = subst_value(in, out, sizeof out, arg, err, sizeof err, 1);
    if (r >= 0) {
        nfail++;
        printf("FAIL %s\n  本该报错，却返回 [%s]\n", what, out);
    } else if (err[0] == '\0') {
        nfail++;
        printf("FAIL %s\n  报错了但没给原因（报错不给原因等于没报）\n", what);
    }
}

int main(void)
{
    setenv("HINIT_T_A", "alpha", 1);
    setenv("HINIT_T_EMPTY", "", 1);

    /* 转义：dinit 的 $$$$ 不是"两个 $$"，是"一个 $" —— 这正是它和 shell 的
     * 分界，也是真实 dinit 服务文件里 $$ 的写法。 */
    eq("$$ 是字面 $", "$$", NULL, "$");
    eq("两个 $$ 给一个 $（shell 的 $$ 要写 $$$$）", "echo $$$$", NULL, "echo $$");

    /* 三种写法都认。 */
    eq("$NAME", "x$HINIT_T_A.y", NULL, "xalpha.y");
    eq("${NAME}", "x${HINIT_T_A}y", NULL, "xalphay");
    eq("未定义展开成空串", "[$HINIT_T_NOPE]", NULL, "[]");
    eq("未定义（花括号）也是空串", "[${HINIT_T_NOPE}]", NULL, "[]");

    /* 四种修饰：差在"空"算不算已设。 */
    eq("${NAME:-w} 未定义 → w", "${HINIT_T_NOPE:-def}", NULL, "def");
    eq("${NAME:-w} 空也算 → w", "${HINIT_T_EMPTY:-def}", NULL, "def");
    eq("${NAME:-w} 有值 → 值", "${HINIT_T_A:-def}", NULL, "alpha");
    eq("${NAME-w} 未定义 → w", "${HINIT_T_NOPE-def}", NULL, "def");
    eq("${NAME-w} 空不算未定义 → 空", "[${HINIT_T_EMPTY-def}]", NULL, "[]");
    eq("${NAME:+w} 有值 → w", "${HINIT_T_A:+alt}", NULL, "alt");
    eq("${NAME:+w} 空 → 空", "[${HINIT_T_EMPTY:+alt}]", NULL, "[]");
    eq("${NAME+w} 已设（哪怕空）→ w", "${HINIT_T_EMPTY+alt}", NULL, "alt");
    eq("${NAME+w} 未定义 → 空", "[${HINIT_T_NOPE+alt}]", NULL, "[]");

    /* $1 = 服务参数（base@arg 的 arg）。没有参数就是未定义，不报错 ——
     * 一份配置能不能加载，不该取决于它是不是被当成实例启动。 */
    eq("$1 取服务参数", "arg=$1", "eth0", "arg=eth0");
    eq("${1} 同上", "arg=${1}", "eth0", "arg=eth0");
    eq("$1 无参数 → 空", "[$1]", NULL, "[]");
    eq("$1 后面接非名字字符", "$1x", "v", "vx");

    /* 明确的拒绝：不静默。 */
    bad("$/NAME 报错（要改 argv 形状，不是文本替换）", "$/LIST", NULL);
    bad("坏的花括号", "${HINIT_T_A", NULL);
    bad("花括号里不是名字", "${1A}", NULL);
    bad("${ 后直接是修饰符", "${:-x}", NULL);

    /* 孤儿 $ 不是错误：`$` 后面既不是名字也不是特殊字符，就是那个字符。 */
    eq("行尾的 $ 原样留下", "cost$", NULL, "cost$");
    eq("$ 后跟空格", "a$ b", NULL, "a$ b");
    eq("$ 后跟数字不是 $1 的语境", "a$2", NULL, "a$2");

    /* 溢出必须失败，不能写半截 —— 半截的值会让服务跑起来但参数是错的。 */
    {
        char big[600];
        memset(big, 'x', sizeof big - 1);
        big[sizeof big - 1] = '\0';
        char out[64], err[256] = {0};
        ncheck++;
        if (subst_value(big, out, sizeof out, NULL, err, sizeof err, 1) >= 0 || err[0] == '\0') {
            nfail++;
            printf("FAIL 超长必须报错并给原因\n");
        }
    }

    /* argv 层：先分词后替换，所以含空格的值不会撑成两个参数。 */
    {
        char storage[8][128] = {"echo", "$HINIT_T_A"};
        char *argv[8] = {storage[0], storage[1], NULL};
        setenv("HINIT_T_SP", "a b", 1);
        char st2[8][128] = {"echo", "$HINIT_T_SP"};
        char *av2[8] = {st2[0], st2[1], NULL};
        char err[256] = {0};
        ncheck++;
        if (subst_argv(st2, av2, NULL, err, sizeof err, 1) < 0) {
            nfail++;
            printf("FAIL argv 替换失败: %s\n", err);
        }
        chk("argv 每项都替换了", av2[1], "a b");
        ncheck++;
        if (av2[2] != NULL) {
            nfail++;
            printf("FAIL 含空格的变量值把参数撑成了两个\n");
        }
        /* 顺带确认原来的用法（无变量）不会被改动 */
        ncheck++;
        if (subst_argv(storage, argv, NULL, err, sizeof err, 1) < 0)
            { nfail++; printf("FAIL 无变量时不该失败\n"); }
        chk("无变量的参数原样", argv[0], "echo");
    }

    printf("subst: %d checks, %d failed\n", ncheck, nfail);
    return nfail ? 1 : 0;
}
