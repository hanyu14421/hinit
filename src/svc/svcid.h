#ifndef SVCID_H
#define SVCID_H
#include <sys/types.h>

/*
 * run-as 的身份解析。从 svcdef.c 里搬出来，理由只有一个：那边已经
 * 顶到单文件 1300 行上限，而这一段是文件里唯一自成一体、不碰解析状态的部分。
 *
 * 后端按构建形态分流（HINIT_USE_NSS / 读本地文件），对外行为必须一致：
 * 数字 uid 直接接受、找不到就报错、只写用户时取主组。
 * 走的是哪条路由 svc_id_backend() 报出来，启动日志里打一行 ——
 * 和 cgroup 降级同一个原则：用了哪条路必须能读出来，不能靠猜。
 */
int  lookup_user(const char *name, uid_t *uid, gid_t *gid);
int  lookup_group(const char *name, gid_t *gid);

/* 一个值可能是名字也可能是数字。is_uid 决定解析成 uid 还是 gid。
 * 返回 0 或 -ENOENT（找不到）/ -EINVAL（格式不对）。 */
int  svc_lookup_id(const char *v, int is_uid, uid_t *uid, gid_t *gid);

const char *svc_id_backend(void);

/* uid → 名字 / 家目录 / shell（export-passwd-vars 用）。
 * 返回 0，或 -ENOENT（这个 uid 不在 passwd 里）/ -EINVAL（文件格式坏了）。 */
int  lookup_uid_info(uid_t uid, char *name, size_t nlen,
                     char *home, size_t hlen, char *shell, size_t slen);

#endif
