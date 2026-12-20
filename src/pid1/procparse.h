/* /proc 行解析：碰安全判据的字段一律严格解析，不接受"能读个大概"。
 *
 * 独立成文件是为了能单测 —— 这些函数的每一分支都必须用畸形输入打一遍，
 * 靠环境去碰（比如造一个 proot 里 TracerPid: abc）既不可重复，也只能碰到
 * 其中一种畸形。 */
#ifndef HINIT_PID1_PROCPARSE_H
#define HINIT_PID1_PROCPARSE_H

/* 严格解析 "Field:<十进制非负整数>" 形式的一行。
 *
 * 返回 0 且 *out 赋值；-ENOENT 表示这行不是该字段；-EINVAL 表示是该字段
 * 但格式不合法 —— 调用方对 -EINVAL 必须当作"不可信"，不能跳过继续找。
 *
 * 合法输入的要求：字段名和冒号必须严格匹配；冒号后允许空格/制表符；
 * 至少要有一位数字；strtol 必须成功且不溢出；数字之后只允许空白；
 * 结果必须在 [0, INT_MAX]。 */
int proc_parse_pid_line(const char *line, const char *field, long *out);

#endif
