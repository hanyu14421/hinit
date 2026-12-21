/*
 * 编译器能力边界。
 *
 * 唯一走 C23 分支的一条：STATIC_ASSERT 单参数。
 *   只有它：在 gcc 11.4 的 -std=c2x + 全警告下**实测可用**（-Werror 通过）。
 *
 * 其余全部走 __attribute__ / __builtin__，理由不是"保守"，是实测：
 *   gcc 11.4 -std=c2x 下
 *     [[noreturn]]   → 'noreturn' attribute ignored [-Werror=attributes]
 *     unreachable()  → implicit declaration of function（是普通函数调用，不是内建）
 *     enum : uchar   → 语法错误
 *     nullptr / typeof / bool / constexpr / '  → 未实现
 *   目标机 gcc 14+ 当然都支持，但**本机验证不了的分支不写**——
 *   写了就永远不会被测试，等于死代码。
 *
 * 另外 __attribute__((warn_unused_result)) 与 [[nodiscard]] 有一个行为差：
 *   [[nodiscard]] 允许 (void) 显式忽略，warn_unused_result 不允许。
 * 用 __attribute__ 就消掉了这个分歧 —— 同一份源码只有一种行为。
 */
#ifndef HINIT_EXT_H
#define HINIT_EXT_H

#include <assert.h>      /* static_assert：C17 是 <assert.h> 的宏，C23 是关键字 */
#include <stdbool.h>     /* bool / true / false：C23 是关键字，C17 靠这个头 */

#if !defined(__GNUC__) && !defined(__clang__)
#  error "hinit requires GCC or Clang"
#endif

/* 分支线取 202000L：gcc 11 的 -std=c2x 报这个值，-std=c17 报 201710L。 */
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202000L
#  define STATIC_ASSERT(c)  static_assert(c)
#else
#  define STATIC_ASSERT(c)  _Static_assert(c, #c)   /* #c 绕开"表达式写两遍" */
#endif

/* 函数标注：语义与 C23 标准属性等价，两代编译器行为一致 */
#define NORETURN         __attribute__((noreturn))
#define WUR              __attribute__((warn_unused_result))
#define FALLTHROUGH      __attribute__((fallthrough))
#define UNUSED           __attribute__((unused))
#define NONNULL(...)     __attribute__((nonnull(__VA_ARGS__)))
#define PRINTF_FMT(a, b) __attribute__((format(printf, a, b)))

/* 内建：gcc 与 clang 都有 */
#define UNREACHABLE()    __builtin_unreachable()
/* 与 UNREACHABLE 的区别：unreachable 到不了就删代码，到了是 UB；
 * trap 到不了是空操作，到了当场 SIGILL。哨兵 case（S__COUNT 这类
 * "编译期才会来"的分支）必须用 TRAP，否则 -O2 把那行删了，什么都没发生。 */
#define TRAP()           __builtin_trap()
#define TYPEOF(x)        __typeof__(x)
#define LIKELY(x)        __builtin_expect(!!(x), 1)
#define UNLIKELY(x)      __builtin_expect(!!(x), 0)

/* 语句表达式 ({...}) 两家共有；参数只求值一次 */
#define MAX(a, b) ({ TYPEOF(a) _a_ = (a); TYPEOF(b) _b_ = (b); _a_ > _b_ ? _a_ : _b_; })
#define MIN(a, b) ({ TYPEOF(a) _a_ = (a); TYPEOF(b) _b_ = (b); _a_ < _b_ ? _a_ : _b_; })

#endif
