/* log-type = pipe + consumer-of 的配置期校验。
 *
 * 单独一个文件是因为它要建目录、写多个服务文件，而 test_config.c 已经
 * 顶着 1300 行的上限（C6）。顺便也是好的切分：日志消费是一块独立的功能。
 *
 * 三条校验一条都不能省 —— 少任何一条，配错的配置都会在运行期表现为
 * "日志是空的"，而"空的"和"还没来得及写"分不开。
 */
#include "svc/svcdef.h"
#include "svc/svclog.h"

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

    /* ---- log-buffer-size 的解析 ---- */
    service_t b;
    memset(&b, 0, sizeof b);
    b.name = "b";
    b.out_mode = OUT_BUFFER;

    ok(log_buffer_size_set(&b, "1000", "f", 1, err, sizeof err) == 0, "接受 1000");
    ok(b.log_bsize_cfg == 1000, "记下的是 1000");
    /* 0 是"零字节缓冲"，等于没配 —— 静默接受会让 catlog 永远返回空 */
    ok(log_buffer_size_set(&b, "0", "f", 1, err, sizeof err) < 0, "拒绝 0");
    ok(log_buffer_size_set(&b, "abc", "f", 1, err, sizeof err) < 0, "拒绝非数字");
    ok(log_buffer_size_set(&b, "99999999", "f", 1, err, sizeof err) < 0, "拒绝超过上限");
    /* 溢出返回 ULONG_MAX：只看范围会把溢出当成一个超大的合法值 */
    ok(log_buffer_size_set(&b, "9999999999999999999999", "f", 1, err, sizeof err) < 0,
       "拒绝溢出");

    /* ---- 环形覆盖：满了留最近的，且从旧到新 ---- */
    /* 16 字节正好装 4 行 4 字节（含换行），第 5 行把第一行顶掉 */
    b.log_bsize_cfg = 16;
    log_buf_append(&b, "aaa", 3);
    log_buf_append(&b, "bbb", 3);
    log_buf_append(&b, "ccc", 3);
    log_buf_append(&b, "ddd", 3);
    char got[256];
    size_t n = log_buf_read(&b, got, sizeof got);
    ok(n == 16, "装满时读回整容量");
    ok(strstr(got, "aaa") && strstr(got, "ddd"), "没溢出前四行都在");

    log_buf_append(&b, "eee", 3);
    n = log_buf_read(&b, got, sizeof got);
    ok(strstr(got, "eee") != NULL, "最后一次写的内容还在");
    ok(strstr(got, "aaa") == NULL, "最旧的被覆盖掉了");
    /* 顺序必须是旧→新：反了的话"最后发生什么"就看错 */
    const char *p2 = strstr(got, "bbb"), *p3 = strstr(got, "eee");
    ok(p2 && p3 && p2 < p3, "读出来是从旧到新");

    log_ring_release(&b);

    /* ---- 单行超过容量：只留尾部，不是整条丢掉 ---- */
    memset(&b, 0, sizeof b);
    b.name = "b";
    b.log_bsize_cfg = 16;
    const char *longline = "TAIL-MARKER-0123456789";
    log_buf_append(&b, longline, strlen(longline));
    n = log_buf_read(&b, got, sizeof got);
    ok(n > 0 && n <= 16, "超长行被裁到容量内");
    ok(strstr(got, "9\n") != NULL, "留下的是尾部");

    /* ---- 调用方缓冲比内容小：截断但不越界，且仍是字符串 ---- */
    n = log_buf_read(&b, got, 5);
    ok(n == 4 && got[4] == '\0', "小缓冲返回 cap-1 并补 NUL");

    /* ---- 没写过东西时什么都不返回 ---- */
    log_ring_release(&b);
    memset(&b, 0, sizeof b);
    b.name = "b";
    n = log_buf_read(&b, got, sizeof got);
    ok(n == 0, "空缓冲返回 0 而不是垃圾");

    /* ---- log_buf_tail：catlog 要的是"最近"，不是"最早" ----
     * 上一版 catlog 用 log_buf_read，从最旧开始拷 cap-1 字节：缓冲 4000、
     * 只给 512 时它返回的是一段早已过时的历史，还自称 truncated=false。 */
    memset(&b, 0, sizeof b);
    b.name = "b";
    b.log_bsize_cfg = 4000;
    for (int i = 0; i < 60; i++) {
        char ln[32];
        const int len = snprintf(ln, sizeof ln, "line-%02d", i);
        log_buf_append(&b, ln, (size_t)len);
    }
    int sk = 0;
    n = log_buf_tail(&b, got, 200, &sk);
    ok(n > 0 && n <= 199, "tail 不超出容量");
    ok(strstr(got, "line-59") != NULL, "tail 给的是最后一条");
    ok(strstr(got, "line-00") == NULL, "tail 不含最早的");
    ok(sk == 1, "被截断时置 skipped");
    ok(got[0] == 'l', "tail 首字符落在行首");

    char big[1024];
    sk = 0;
    n = log_buf_tail(&b, big, sizeof big, &sk);
    ok(sk == 0, "装得下时不报截断");
    ok(strstr(big, "line-00") && strstr(big, "line-59"), "装得下时首尾都在");
    log_ring_release(&b);

    /* ---- 不等长行交错覆盖：首行必须是完整的 ----
     * 按字节覆盖时最旧位置可能落在某行中间，读出来就是一句残句。
     * 一个固定容量可能恰好对齐（那样这条判据就是摆设），所以扫一串容量：
     * 只要有一个容量的首行拼不出整行，就说明没做行对齐。 */
    static const char *const L[] = { "alpha", "bb", "charlie-charlie", "ddddddd", "e" };
    int all_known = 1, saw_cut = 0;
    for (unsigned cap_try = 31; cap_try <= 47; cap_try++) {
        memset(&b, 0, sizeof b);
        b.name = "b";
        b.log_bsize_cfg = cap_try;
        for (int r = 0; r < 60; r++)
            log_buf_append(&b, L[r % 5], strlen(L[r % 5]));

        sk = 0;
        n = log_buf_tail(&b, got, 24, &sk);
        if (sk) saw_cut = 1;
        if (n > 0) {
            const char *nl = strchr(got, '\n');
            const size_t fl = nl ? (size_t)(nl - got) : n;
            int known = 0;
            for (int k = 0; k < 5; k++)
                if (strlen(L[k]) == fl && memcmp(got, L[k], fl) == 0) known = 1;
            if (!known) all_known = 0;
        }
        log_ring_release(&b);
    }
    ok(saw_cut, "小容量覆盖后确实产生了截断（否则这组判据没在测东西）");
    ok(all_known, "17 个容量下首行都是完整的一行，不是残句");

    printf("consume: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
