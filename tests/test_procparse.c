/* proc_parse_pid_line(): 畸形输入穷举。
 *
 * 这条判据守的是"TracerPid == 0 才继续"，所以任何"读歪了也返回 0"的解析
 * 路径都是 fail-open。strtol 的默认行为恰好就是那样：非数字返回 0。因此
 * 这里把能读歪的形态逐个钉住。 */
#include "pid1/procparse.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>

static int fails, checks;

#define OK(line_, field_, want_) do {                                         \
    long v_ = -999;                                                           \
    int r_ = proc_parse_pid_line(line_, field_, &v_);                          \
    checks++;                                                                 \
    if (r_ != 0 || v_ != (want_)) {                                            \
        printf("FAIL  期望接受 %-28s -> %ld，得到 r=%d v=%ld\n",                 \
               "\"" line_ "\"", (long)(want_), r_, v_);                         \
        fails++; }                                                            \
} while (0)

#define BAD(line_, field_, want_err_) do {                                    \
    long v_ = -999;                                                           \
    int r_ = proc_parse_pid_line(line_, field_, &v_);                          \
    checks++;                                                                 \
    if (r_ != (want_err_)) {                                                   \
        printf("FAIL  期望拒绝(%d) %-26s，得到 r=%d\n", (want_err_),            \
               "\"" line_ "\"", r_);                                           \
        fails++; }                                                            \
    else if (v_ != -999) {                                                     \
        printf("FAIL  拒绝了 %-28s 但写出了 v=%ld\n", "\"" line_ "\"", v_);     \
        fails++; }                                                            \
} while (0)

int main(void)
{
    /* ---- 合法 ---- */
    OK("TracerPid:\t0\n", "TracerPid", 0);
    OK("TracerPid: 0\n", "TracerPid", 0);
    OK("TracerPid:0", "TracerPid", 0);
    OK("TracerPid:  1234  \n", "TracerPid", 1234);
    OK("TracerPid: 4194304\r\n", "TracerPid", 4194304);   /* PID_MAX_LIMIT 量级 */
    OK("Pid:\t1\n", "Pid", 1);
    OK("Pid: 1", "Pid", 1);

    /* ---- 不是这个字段 ---- */
    BAD("PPid:\t1\n", "Pid", -ENOENT);
    BAD("TracerPid0\n", "TracerPid", -ENOENT);
    BAD("TracerPid\n", "TracerPid", -ENOENT);
    BAD("Name:\thinit\n", "TracerPid", -ENOENT);

    /* ---- 格式异常：安全的做法是一律 EINVAL，不是"读成 0" ---- */
    BAD("TracerPid:\tabc\n", "TracerPid", -EINVAL);   /* strtol 会给 0 —— 最危险的一条 */
    BAD("TracerPid:\n", "TracerPid", -EINVAL);        /* 没有数字 */
    BAD("TracerPid: \t \n", "TracerPid", -EINVAL);
    BAD("TracerPid: -1\n", "TracerPid", -EINVAL);     /* 负数 */
    BAD("TracerPid: +1\n", "TracerPid", -EINVAL);
    BAD("TracerPid: 0x10\n", "TracerPid", -EINVAL);   /* strtol 读成 0 —— 第二条危险 */
    BAD("TracerPid: 12abc\n", "TracerPid", -EINVAL);  /* 半截数字 */
    BAD("TracerPid: 12 34\n", "TracerPid", -EINVAL);
    BAD("TracerPid: 999999999999999999999\n", "TracerPid", -EINVAL);  /* ERANGE */
    BAD("TracerPid: 2147483648\n", "TracerPid", -EINVAL);            /* > INT_MAX */
    BAD("TracerPid: 1.5\n", "TracerPid", -EINVAL);

    /* ---- 边界 ---- */
    OK("TracerPid: 2147483647\n", "TracerPid", 2147483647L);
    BAD("TracerPid: 2147483648\n", "TracerPid", -EINVAL);

    printf("%s  %d 检查，%d 失败\n", fails ? "FAIL" : "ok", checks, fails);
    return fails ? 1 : 0;
}
