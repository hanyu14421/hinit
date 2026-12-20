/* parse_uint() / parse_pid_field(): 畸形输入穷举。
 *
 * 这两条判据守的都是"读歪了会不会变成 0"：
 *   - uid/gid 读歪成 0 就是从 root 跑；
 *   - TracerPid 读歪成 0 就是"没人 trace 我"，直接放行。
 * strtoul 的默认行为恰好就是那样（非数字返回 0），所以能读歪的形态逐个钉住。 */
#include "core/parse.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>

static int fails, checks;

#define UOK(s_, max_, want_) do {                                             \
    unsigned long v_ = 999;                                                   \
    int r_ = parse_uint(s_, max_, &v_);                                       \
    checks++;                                                                 \
    if (r_ != 0 || v_ != (want_)) {                                            \
        printf("FAIL  parse_uint 期望接受 %-20s -> %lu，得到 r=%d v=%lu\n",      \
               "\"" s_ "\"", (unsigned long)(want_), r_, v_);                  \
        fails++; }                                                            \
} while (0)

#define UBAD(s_, max_) do {                                                   \
    unsigned long v_ = 999;                                                   \
    int r_ = parse_uint(s_, max_, &v_);                                       \
    checks++;                                                                 \
    if (r_ != -EINVAL) {                                                      \
        printf("FAIL  parse_uint 期望拒绝 %-19s，得到 r=%d v=%lu\n",            \
               "\"" s_ "\"", r_, v_);                                          \
        fails++; }                                                            \
    else if (v_ != 999) {                                                     \
        printf("FAIL  parse_uint 拒绝了 %-17s 却写出了 v=%lu\n",               \
               "\"" s_ "\"", v_);                                             \
        fails++; }                                                            \
} while (0)

#define FOK(line_, field_, want_) do {                                        \
    long v_ = -999;                                                           \
    int r_ = parse_pid_field(line_, field_, &v_);                              \
    checks++;                                                                 \
    if (r_ != 0 || v_ != (want_)) {                                            \
        printf("FAIL  parse_pid_field 期望接受 %-22s -> %ld，得到 r=%d v=%ld\n", \
               "\"" line_ "\"", (long)(want_), r_, v_);                        \
        fails++; }                                                            \
} while (0)

#define FBAD(line_, field_, want_err_) do {                                   \
    long v_ = -999;                                                           \
    int r_ = parse_pid_field(line_, field_, &v_);                              \
    checks++;                                                                 \
    if (r_ != (want_err_)) {                                                   \
        printf("FAIL  parse_pid_field 期望拒绝(%d) %-16s，得到 r=%d\n",         \
               (want_err_), "\"" line_ "\"", r_);                             \
        fails++; }                                                            \
    else if (v_ != -999) {                                                     \
        printf("FAIL  parse_pid_field 拒绝了 %-14s 却写出了 v=%ld\n",           \
               "\"" line_ "\"", v_);                                          \
        fails++; }                                                            \
} while (0)

int main(void)
{
    /* ---------- parse_uint：配置里的 uid/gid 走这条 ---------- */
    UOK("0", 0xfffffffeUL, 0);
    UOK("1000", 0xfffffffeUL, 1000);
    UOK("4294967294", 0xfffffffeUL, 4294967294UL);   /* uid_t 上限前一位 */
    UOK("7", 10, 7);

    UBAD("", 0xfffffffeUL);                 /* 空串：strtoul 给 0 —— 就是 root */
    UBAD("abc", 0xfffffffeUL);              /* 同上 */
    UBAD(" 12", 0xfffffffeUL);              /* 前导空白 */
    UBAD("+12", 0xfffffffeUL);              /* 正号 */
    UBAD("-1", 0xfffffffeUL);               /* 负号 */
    UBAD("-0", 0xfffffffeUL);
    UBAD("0x10", 0xfffffffeUL);
    UBAD("12abc", 0xfffffffeUL);            /* 半截 */
    UBAD("12 ", 0xfffffffeUL);              /* 尾随空白也不接受 */
    UBAD("4294967295", 0xfffffffeUL);       /* (uid_t)-1 保留 */
    UBAD("4294967296", 0xfffffffeUL);       /* 超 32 位 */
    UBAD("99999999999999999999999", 0xfffffffeUL);  /* ERANGE */
    UBAD("8", 7);                           /* 超上限 */

    /* ---------- parse_pid_field：/proc/<pid>/status 走这条 ---------- */
    FOK("TracerPid:\t0\n", "TracerPid", 0);
    FOK("TracerPid: 0\n", "TracerPid", 0);
    FOK("TracerPid:0", "TracerPid", 0);
    FOK("TracerPid:  1234  \n", "TracerPid", 1234);
    FOK("TracerPid: 4194304\r\n", "TracerPid", 4194304);   /* PID_MAX_LIMIT 量级 */
    FOK("Pid:\t1\n", "Pid", 1);
    FOK("Pid: 2147483647\n", "Pid", 2147483647L);

    FBAD("PPid:\t1\n", "Pid", -ENOENT);
    FBAD("TracerPid0\n", "TracerPid", -ENOENT);
    FBAD("TracerPid\n", "TracerPid", -ENOENT);
    FBAD("Name:\thinit\n", "TracerPid", -ENOENT);

    FBAD("TracerPid:\tabc\n", "TracerPid", -EINVAL);   /* strtoul 给 0 —— 最危险 */
    FBAD("TracerPid:\n", "TracerPid", -EINVAL);
    FBAD("TracerPid: \t \n", "TracerPid", -EINVAL);
    FBAD("TracerPid: -1\n", "TracerPid", -EINVAL);
    FBAD("TracerPid: +1\n", "TracerPid", -EINVAL);
    FBAD("TracerPid: 0x10\n", "TracerPid", -EINVAL);   /* strtoul 读成 0 */
    FBAD("TracerPid: 12abc\n", "TracerPid", -EINVAL);
    FBAD("TracerPid: 12 34\n", "TracerPid", -EINVAL);
    FBAD("TracerPid: 2147483648\n", "TracerPid", -EINVAL);   /* > INT_MAX */
    FBAD("TracerPid: 999999999999999999999\n", "TracerPid", -EINVAL);

    printf("%s  %d 检查，%d 失败\n", fails ? "FAIL" : "ok", checks, fails);
    return fails ? 1 : 0;
}
