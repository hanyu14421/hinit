/* 服务配置的词法边界：注释、引号、env 值。
 *
 * 和 test_config.c 分开是因为关注点不同：
 * 那边验"解析出来的结构体对不对"，这里验"哪些写法被接受、哪些必须报错"。
 * 词法是最容易静默出错的一层 —— "command = /bin/true # x" 曾经被
 * 当成三个参数，不报错也不生效，日志里什么都看不出来。 */
#include "svc/svcdef.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

static int fails = 0, checks = 0;

#define OK(c) do {                                                          \
    checks++;                                                               \
    if (!(c)) { printf("FAIL  %s:%d  %s\n", __FILE__, __LINE__, #c); fails++; } \
} while (0)

static int has_env(char *const *envp, const char *kv)
{
    for (int i = 0; envp && envp[i]; i++)
        if (!strcmp(envp[i], kv)) return 1;
    return 0;
}

/* 行尾注释：以前会被静默当成参数（"true # x" 是三个参数），是最难查的一类错。 */
static void t_comment(void)
{
    static config_t cfg;
    char err[256] = "";

    OK(cfg_parse(&cfg, 0, "a", "type = process\ncommand = /bin/true # 别删\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].argv[1] == NULL);            /* '#' 没有变成参数 */

    /* 引号内的 '#' 不是注释 */
    OK(cfg_parse(&cfg, 0, "b", "type = process\ncommand = /bin/sh -c \"echo a#b\"\n",
                 err, sizeof err) == 0);
    OK(cfg.svcs[0].argv[2] != NULL && !strcmp(cfg.svcs[0].argv[2], "echo a#b"));

    /* 没有前置空白的 '#' 属于名字本身 */
    OK(cfg_parse(&cfg, 0, "c", "type = process\ncommand = /usr/bin/foo#bar\n",
                 err, sizeof err) == 0);
    OK(!strcmp(cfg.svcs[0].argv[0], "/usr/bin/foo#bar"));

    /* 只有注释的行 = 空行 */
    OK(cfg_parse(&cfg, 0, "d", "type = process\ncommand = /bin/true\n# 整行\n",
                 err, sizeof err) == 0);
}

/* 引号可以出现在 token 中间：shell 语义，a"b c"d == "ab cd" */
static void t_inline_quote(void)
{
    static config_t cfg;
    char err[256] = "";

    OK(cfg_parse(&cfg, 0, "a", "type = process\ncommand = --flag=\"a b\" /bin/x\n",
                 err, sizeof err) == 0);
    OK(!strcmp(cfg.svcs[0].argv[0], "--flag=a b"));
    OK(!strcmp(cfg.svcs[0].argv[1], "/bin/x"));

    OK(cfg_parse(&cfg, 0, "b", "type = process\ncommand = a\"b c\"d\n",
                 err, sizeof err) == 0);
    OK(!strcmp(cfg.svcs[0].argv[0], "ab cd"));

    /* 未闭合仍然报错，行号要有 */
    OK(cfg_parse(&cfg, 0, "c", "type = process\ncommand = /bin/x \"oops\n",
                 err, sizeof err) == -EINVAL);
    OK(strstr(err, "引号未闭合") != NULL && strstr(err, "line 2") != NULL);
}

/* env 的值可以带空格：JAVA_OPTS="-Xmx1g -Xms1g" */
static void t_env_quoted(void)
{
    static config_t cfg;
    char err[256] = "";

    OK(cfg_parse(&cfg, 0, "a",
                 "type = process\ncommand = /bin/true\nenv = JO=\"-Xmx1g -Xms1g\" LANG=C\n",
                 err, sizeof err) == 0);
    OK(has_env(cfg.svcs[0].envp, "JO=-Xmx1g -Xms1g"));
    OK(has_env(cfg.svcs[0].envp, "LANG=C"));

    /* 名字校验照旧 */
    OK(cfg_parse(&cfg, 0, "b", "type = process\ncommand = /bin/true\nenv = 1A=1\n",
                 err, sizeof err) == -EINVAL);
    OK(strstr(err, "不能以 '1' 开头") != NULL);
}


int main(void)
{
    t_comment();
    t_inline_quote();
    t_env_quoted();

    printf("syntax: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
