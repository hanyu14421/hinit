/* prim_reap 的三种结果必须互相分得开。
 *
 * 这是 PID 1 里唯一能回答"还有没有没死透的进程"的接口。原来 p == 0 和
 * ECHILD 都返回 1，于是"这一轮没有死掉的"和"当前一个子进程都没有"混成
 * 一句话 —— 关机清理那条路上它决定"还要不要等"，排障时它决定"还能不能
 * 再问下去"。混在一起，两条判据都没了。
 */
#include "core/prim.h"
#include <stdio.h>
#include <unistd.h>
#include <sys/wait.h>

static int fails;

#define CHECK(c, msg) do { if (!(c)) { printf("FAIL  %s\n", msg); fails++; } } while (0)

int main(void)
{
    pid_t p = -1;
    int   st = 0;

    /* ① 有活着的子进程、没有已死的 → 1 */
    pid_t live = fork();
    if (live == 0) { usleep(400000); _exit(0); }
    CHECK(prim_reap(&p, &st) == 1, "子进程还活着时必须返回 1");

    /* ② 有已退出未回收的子进程 → 0，且 pid 是它 */
    pid_t dead = fork();
    if (dead == 0) _exit(7);
    int r = -1;
    for (int i = 0; i < 200 && r != 0; i++) {   /* 等它变成僵尸，不是等固定秒数 */
        r = prim_reap(&p, &st);
        if (r == 1) usleep(10000);
    }
    CHECK(r == 0, "已退出的子进程必须被回收（返回 0）");
    CHECK(p == dead, "回收到的 pid 必须是那个子进程");
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 7, "退出码必须原样带出来");

    /* ③ 还剩 live 活着 → 仍是 1，不能是 2 */
    CHECK(prim_reap(&p, &st) == 1, "还有一个活着的子进程时必须返回 1，不能是 2");

    /* ④ 收干净 → 2 */
    pid_t w = waitpid(live, &st, 0);
    CHECK(w == live, "waitpid 收掉最后一个子进程");
    CHECK(prim_reap(&p, &st) == 2, "一个子进程都没有时必须返回 2");

    /* ⑤ 之后 fork 出来的新子进程照样能收到 —— 2 不是"永远" */
    pid_t again = fork();
    if (again == 0) _exit(3);
    r = prim_reap(&p, &st);
    for (int i = 0; i < 200 && r == 1; i++) { r = prim_reap(&p, &st); if (r == 1) usleep(10000); }
    CHECK(r == 0 && p == again, "拿到 2 之后再 fork，新子进程仍然可以回收");

    printf("reap: 5 checks, %d failed\n", fails);
    return fails ? 1 : 0;
}
