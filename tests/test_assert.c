/* 验证 debug 层真的存在：表外的 (态, 理由) 必须 abort。
 * 必须 fork —— 否则第一个非法组合就把测试进程打死，后面的都测不到。
 *
 * 这里测的"非法"是"表里没有这个 (态, 理由)"，不是"这个状态到不了那个状态"。
 * 后者已经是上一代的事：UP->DOWN 有时合法有时不合法，全靠理由区分。 */
#include "core/state.h"
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>

static int fails = 0, checks = 0;

/* 期望子进程被 SIGABRT 杀掉；返回 1 = 符合 */
static int dies(state_t from, why_t why)
{
    pid_t p = fork();
    if (p < 0) { perror("fork"); exit(2); }
    if (p == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) dup2(devnull, 2);   /* 吞掉 assert 的 stderr */
        state_t s = from;
        (void)state_go(&s, why);
        _exit(0);                             /* 没 abort 就走到这 */
    }
    int st = 0;
    waitpid(p, &st, 0);
    return WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT;
}

static int lives(state_t from, why_t why)
{
    pid_t p = fork();
    if (p == 0) {
        state_t s = from;
        int r = state_go(&s, why);
        _exit(r == 0 && s == state_next(from, why) ? 0 : 3);
    }
    int st = 0;
    waitpid(p, &st, 0);
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

int main(void)
{
    /* 表外组合：每一条都必须 abort。挑的是"看起来合理但其实没这回事"的，
     * 因为这些才是真会被写出来的错。 */
    static const struct { state_t from; why_t why; } bad[] = {
        { S_DOWN,     W_SPAWNED },        /* 没经过 STARTING 就"起好了" */
        { S_UP,       W_SPAWNED },        /* 一个进程只能被起一次 */
        { S_DOWN,     W_STOPPED },        /* 从没在停，哪来的"停完了" */
        /* UP + stopped 现在是合法的（internal 没有进程可等），
         * 所以这条从必须炸挪到下面 good 表里。 */
        { S_STOPPING, W_STOP },           /* 已经在停了 */
        { S_STOPPING, W_EXITED },         /* 停止中的退出发 W_STOPPED */
        { S_STOPPING, W_EXITED_FAILED },  /* 显式 stop 永不产生 FAILED */
        { S_UP,       W_STOP_EXPIRED },   /* 没在停，谈不上宽限期 */
        { S_DOWN,     W_DEPS_READY },     /* 依赖恢复只对 FAILED 有意义 */
        { S_FAILED,   W_SPAWNED },
    };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        checks++;
        if (!dies(bad[i].from, bad[i].why)) {
            printf("FAIL  %s + %s 应该 abort，但活着\n",
                   state_name(bad[i].from), why_name(bad[i].why));
            fails++;
        }
    }

    /* 表内组合：必须活着且落到表里写的那个态 */
    static const struct { state_t from; why_t why; } good[] = {
        { S_DOWN,     W_START },
        { S_DOWN,     W_STOP },           /* 自环 */
        { S_DOWN,     W_DEPS_LOST },      /* 自环 */
        { S_STARTING, W_SPAWNED },
        { S_STARTING, W_SPAWN_FAILED },
        { S_STARTING, W_SPAWN_GAVE_UP },
        { S_STARTING, W_EXITED },
        { S_UP,       W_STOPPED },        /* internal 停：没有进程可等 */
        { S_UP,       W_EXITED },
        { S_UP,       W_STOP },
        { S_UP,       W_GAVE_UP },        /* 重启次数用尽，落 DOWN */
        { S_STOPPING, W_STOPPED },
        { S_STOPPING, W_STOP_EXPIRED },   /* 自环 */
        { S_STOPPING, W_START },          /* 自环：停止途中被要求启动 */
        { S_FAILED,   W_START },
        { S_FAILED,   W_STOP },
        { S_FAILED,   W_DEPS_READY },
    };
    for (unsigned i = 0; i < sizeof good / sizeof good[0]; i++) {
        checks++;
        if (!lives(good[i].from, good[i].why)) {
            printf("FAIL  %s + %s 合法却 abort 或落点不对\n",
                   state_name(good[i].from), why_name(good[i].why));
            fails++;
        }
    }

    printf("assert-layer: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
