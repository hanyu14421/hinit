/* log-type = pipe + consumer-of 的配置期校验。
 *
 * 单独一个文件是因为它要建目录、写多个服务文件，而 test_config.c 已经
 * 顶着 1300 行的上限（C6）。顺便也是好的切分：日志消费是一块独立的功能。
 *
 * 三条校验一条都不能省 —— 少任何一条，配错的配置都会在运行期表现为
 * "日志是空的"，而"空的"和"还没来得及写"分不开。
 */
#include "svc/svcdef.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;

static void ok(int cond, const char *what)
{
    checks++;
    if (!cond) {
        printf("FAIL  %s\n", what);
        fails++;
    }
}

static void wconf(const char *dir, const char *name, const char *body)
{
    char p[256];
    snprintf(p, sizeof p, "%s/%s.conf", dir, name);
    FILE *f = fopen(p, "w");
    if (!f) { printf("SKIP  写 %s 失败\n", p); return; }
    fputs(body, f);
    fclose(f);
}

static const service_t *by_name(const config_t *cfg, const char *name)
{
    for (int i = 0; i < cfg->n; i++)
        if (!strcmp(cfg->svcs[i].name, name))
            return &cfg->svcs[i];
    return NULL;
}

int main(void)
{
    char dir[] = "/tmp/hinit-cons-XXXXXX";
    if (mkdtemp(dir) == NULL) { printf("SKIP  mkdtemp 失败\n"); return 0; }

    static config_t cfg;
    char err[256] = "";

    wconf(dir, "w", "type = process\nlog-type = pipe\ncommand = /bin/true\n");
    wconf(dir, "c", "type = process\nconsumer-of = w\ncommand = /bin/true\n");
    ok(cfg_load_dir(&cfg, dir, err, sizeof err) == 0, "pipe + consumer-of 能过");

    /* 名字要在配置期解析成指针：pilot 起服务时手里只有自己这一条记录，
     * 拿不到整张表。 */
    const service_t *sc = by_name(&cfg, "c");
    const service_t *sw = by_name(&cfg, "w");
    ok(sc != NULL && sc->consumer_of != NULL, "consumer_of 记下来了");
    ok(sc != NULL && sw != NULL && sc->cons_src == sw, "consumer_of 解析成了指针");
    ok(sc != NULL && sc->out_mode != OUT_PIPE, "consumer 自己不是 pipe 输出");

    /* 源不是 pipe：消费者会拿到 /dev/null，日志永远是空的 */
    wconf(dir, "w", "type = process\nlog-type = none\ncommand = /bin/true\n");
    ok(cfg_load_dir(&cfg, dir, err, sizeof err) < 0, "源不是 pipe 时拒绝");
    ok(strstr(err, "log-type = pipe") != NULL, "报错说清是缺 log-type = pipe");

    /* 源不存在 */
    wconf(dir, "w", "type = process\nlog-type = pipe\ncommand = /bin/true\n");
    wconf(dir, "c", "type = process\nconsumer-of = nope\ncommand = /bin/true\n");
    ok(cfg_load_dir(&cfg, dir, err, sizeof err) < 0, "源不存在时拒绝");
    ok(strstr(err, "不存在") != NULL, "报错带上了那个名字");

    /* scripted 跑完就退，接不住一条持续的流 */
    wconf(dir, "c", "type = scripted\nconsumer-of = w\ncommand = /bin/true\n");
    ok(cfg_load_dir(&cfg, dir, err, sizeof err) < 0, "scripted 不能当 consumer");
    ok(strstr(err, "只对 process") != NULL, "报错说清类型限制");

    printf("consume: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
