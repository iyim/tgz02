/*
 * ownership_rx.h -- T9-30：Hook 侧的归属表读取 + 回执（在 :core 进程内运行）
 *
 * 边界（与 T9-28 的设计一致，且必须轻）：
 *   - 只在 ASR final 时工作；读表最多 500ms 一次（缓存），回执按决策写（≥100ms 节流）；
 *   - 无动态分配、无锁（调用方是 onStream 回调，与 onNlpResult 不同线程，但本模块只被
 *     final 路径写、只被自身读，且写入都是短小的整数/字符串，用一把 pthread mutex 保护）；
 *   - **任何不确定都放行原厂**（I2 不静默）；不放行只在"表已生效且该意图归 local/ai"时。
 *
 * 与 worker 的协议：
 *   worker 写 ownership.json（gen/not_before/exp/requires_hook_build/rules_hash/owner{}）；
 *   hook 读它，按 owner 判 PASS/TAKE，并把**每条决策**（含真实 event_id）写进
 *   ownership.ack.json 的 decisions 环；worker 用 event_id 精确匹配后才执行本地技能。
 */
#ifndef T9_30_OWNERSHIP_RX_H
#define T9_30_OWNERSHIP_RX_H

#include <stddef.h>

#define OWN_RX_MAX_INTENTS 16
#define OWN_RX_KEY_MAX     20
#define OWN_RX_VAL_MAX     8
#define OWN_RX_DEC        8
#define OWN_RX_EVID_MAX    48
#define OWN_RX_PATH_MAX    160
#define OWN_RX_BUILD_MAX   24
#define OWN_RX_TABLE_MAX   4096
#define OWN_RX_ACK_MAX     2048

typedef enum {
    OWN_RX_OFF = 0,      /* 未启用：不读表、不写回执，判定交回旧的 mask 逻辑 */
    OWN_RX_NO_TABLE,     /* 启用但表不存在/不可读 -> PASS_ALL */
    OWN_RX_PENDING,      /* 表合法但还没到 not_before -> 用上一张已生效表；没有则 PASS_ALL */
    OWN_RX_ACTIVE,       /* 表已生效 */
    OWN_RX_EXPIRED,      /* 租约过期 -> PASS_ALL */
    OWN_RX_REFUSED       /* proto/build 不符 -> PASS_ALL */
} own_rx_state;

typedef struct {
    int  enabled;
    char table_path[OWN_RX_PATH_MAX];
    char ack_path[OWN_RX_PATH_MAX];
    char build[OWN_RX_BUILD_MAX];

    /* 最近一次解析出的表 */
    long long gen;
    long long not_before_ms;
    long long exp_ms;
    char requires_build[OWN_RX_BUILD_MAX];
    unsigned long rules_hash;
    int  proto;
    int  mask;
    char key[OWN_RX_MAX_INTENTS][OWN_RX_KEY_MAX];
    char val[OWN_RX_MAX_INTENTS][OWN_RX_VAL_MAX];
    int  nkeys;

    /* 已生效的那一份（PENDING 期间继续用它） */
    int  applied;                 /* 1 = applied_* 可用 */
    long long ap_gen, ap_exp_ms, ap_not_before_ms;
    unsigned long ap_hash;
    char ap_key[OWN_RX_MAX_INTENTS][OWN_RX_KEY_MAX];
    char ap_val[OWN_RX_MAX_INTENTS][OWN_RX_VAL_MAX];
    int  ap_nkeys;

    own_rx_state state;
    long long last_read_ms;
    long long last_ack_ms;

    /* 决策环（每条带真实 event_id） */
    int  dec_n;
    char dec_evid[OWN_RX_DEC][OWN_RX_EVID_MAX];
    char dec_kind[OWN_RX_DEC][5];      /* take / pass */
    long long dec_ms[OWN_RX_DEC];

    /* 观测 */
    unsigned long reads, applies, refuses, expired, passes, takes, ack_writes, ack_fail,
                  unknown_intent, decisions;
} own_rx;

long long own_rx_now_ms(void);

void own_rx_init(own_rx *o);

/* 需要时刷新表（内部 500ms 缓存）。返回当前状态。 */
own_rx_state own_rx_refresh(own_rx *o, long long now_ms);

/*
 * 判定某个意图：
 *   1  = PASS（交原厂）
 *   0  = TAKE（我们自己/模型处理）
 *  -1  = 没有意见（未启用 -> 调用方回落到旧的 mask 逻辑）
 */
int own_rx_decide(own_rx *o, const char *intent_name, long long now_ms);

/* 记录一条决策（带真实 event_id），并按节流写回执 */
void own_rx_note(own_rx *o, const char *evid, const char *intent, int decision, long long now_ms);

/* 立即写回执（状态变化时调用；内部也做节流） */
int own_rx_flush(own_rx *o, long long now_ms);

const char *own_rx_state_name(own_rx_state s);

#endif /* T9_30_OWNERSHIP_RX_H */
