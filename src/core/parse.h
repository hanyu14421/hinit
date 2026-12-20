/* 严格整数解析。
 *
 * 之所以单列一个文件：这里每一个失败形态都不是"读错一个数"，而是读到 0。
 * 而 0 在本项目里到处有特殊含义 —— uid 0 是 root，gid 0 是 root 组，
 * TracerPid 0 是"没人 trace 我"。strtoul("abc") 恰好返回 0，所以任何
 * "裸 strtoul 当解析"的地方，畸形输入都会变成一次提权或者一次误判。
 *
 * 规则：整串必须是十进制数字，不允许正负号、不允许 0x、不允许空白，
 * 不接受"读到一半"（"12abc" 不是 12，是错），不溢出，不超过上限。
 * 任何一条不满足就返回 -EINVAL，调用方必须当作"不可信"处理。 */
#ifndef HINIT_CORE_PARSE_H
#define HINIT_CORE_PARSE_H

/* 严格十进制无符号整数。max 是调用方给的上限（例如 uid 用 0xfffffffeUL）。 */
int parse_uint(const char *s, unsigned long max, unsigned long *out);

/* 严格解析 "Field:<十进制非负整数>" 形式的一行（/proc/<pid>/status 那类）。
 *
 * 返回 0 且 *out 赋值；-ENOENT 表示这行不是该字段；-EINVAL 表示是该字段
 * 但格式不合法 —— 调用方对 -EINVAL 必须当作"不可信"，不能跳过继续找。
 *
 * 与 parse_uint 的差别只在 /proc 的排版：允许冒号后的空格/制表符，
 * 允许数字后跟空白（行尾 \n）。 */
int parse_pid_field(const char *line, const char *field, long *out);

#endif
