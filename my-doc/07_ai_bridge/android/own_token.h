/*
 * own_token.h -- T9-30：事件令牌（Worker 与 Hook 共用同一份实现）
 *
 * 为什么不再用 session+text：
 *   T9-29 用 (session + 文本 + gen) 做关联，同一会话连说两遍同一句话会得到同一个令牌，
 *   无法证明"这条回执属于这一次事件"。审查意见要求必须绑真实 event_id。
 *
 * 现在的定义（两侧唯一实现，编进两个二进制）：
 *   token = fnv1a64(event_id || 0x1f || gen) 取低 32 位，8 位小写 hex
 *
 * event_id 由 Hook 在入队时生成（"t6-<pid>-<sid>-g<seq>"），随 asr_final 帧送到桥接端，
 * Worker 在事件里读到的是同一个字符串 —— 所以两侧天然对齐，不需要文本参与。
 *
 * 仍然保留 gen：同一 event_id 在不同代次下被视为不同事件（防"旧回执被新表复用"）。
 */
#ifndef T9_29_OWN_TOKEN_H
#define T9_29_OWN_TOKEN_H

#include <stddef.h>

#define OWN_TOK_MAX   9        /* 8 hex + NUL */
#define OWN_EVID_MAX  48

/* 计算令牌。event_id 为空返回 -1；out 容量需 >= OWN_TOK_MAX。 */
int  own_token(const char *event_id, long long gen, char *out, size_t cap);

#endif /* T9_29_OWN_TOKEN_H */
