/*
 * ownership_rx.c -- T9-30：Hook 侧归属表读取 + 回执写入（无第三方依赖）
 *
 * 只做三件事：读一张小表、按 owner 给出 PASS/TAKE、把每条决策连同真实 event_id 写回回执。
 * 任何异常（缺文件、解析失败、租约过期、版本不符）都收敛成"放行原厂"，绝不静默。
 */
#include "ownership_rx.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#  include <io.h>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <windows.h>
#  define RX_OPEN_RO(p)  _open((p), _O_RDONLY | _O_BINARY)
#  define RX_OPEN_WO(p)  _open((p), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IREAD | _S_IWRITE)
#  define RX_READ        _read
#  define RX_WRITE       _write
#  define RX_CLOSE       _close
#else
#  include <fcntl.h>
#  include <time.h>
#  include <unistd.h>
#  include <sys/stat.h>
#  define RX_OPEN_RO(p)  open((p), O_RDONLY)
#  define RX_OPEN_WO(p)  open((p), O_WRONLY | O_CREAT | O_TRUNC, 0664)
#  define RX_READ        read
#  define RX_WRITE       write
#  define RX_CLOSE       close
#endif

#define RX_READ_INTERVAL_MS 500
#define RX_ACK_INTERVAL_MS  100

long long own_rx_now_ms(void)
{
#ifdef _WIN32
    /* host 测试专用：GetTickCount() 32 位，49.7 天回绕；真机走 CLOCK_MONOTONIC，不受影响 */
    return (long long)GetTickCount();
#else
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000L);
#endif
}

const char *own_rx_state_name(own_rx_state s)
{
    switch (s) {
    case OWN_RX_OFF:      return "off";
    case OWN_RX_NO_TABLE: return "no-table";
    case OWN_RX_PENDING:  return "pending";
    case OWN_RX_ACTIVE:   return "active";
    case OWN_RX_EXPIRED:  return "expired";
    case OWN_RX_REFUSED:  return "refused";
    default:              return "?";
    }
}

static void rx_copy(char *dst, size_t cap, const char *src)
{
    size_t n;

    if (dst == NULL || cap == 0) return;
    if (src == NULL) { dst[0] = '\0'; return; }
    n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void rx_env(const char *name, char *out, size_t cap, const char *dflt)
{
    const char *v = getenv(name);

    rx_copy(out, cap, (v != NULL && v[0] != '\0') ? v : dflt);
}

/* 开关来源（按优先级）：
 *   1) 环境变量 TG_NLU_OWNERSHIP=1/0（显式，优先；测试与特殊部署用）
 *   2) 表目录下的哨兵文件 enable（内容 "1"/"0"）：:core 里拿不到注入环境的场景用这个，
 *      由部署脚本写（root，0644），App 不可写；
 *   3) 都没有 = 关闭（行为与 T9-29 之前完全一致）。 */
static int rx_enable_from_sentinel(const char *table_path)
{
    char dir[OWN_RX_PATH_MAX];
    char path[OWN_RX_PATH_MAX];       /* 单独一个缓冲：T9-30 首版把路径塞进 8 字节的取值缓冲，被截断 */
    char val[8];
    size_t n = 0;
    char *slash;
    FILE *f;

    rx_copy(dir, sizeof(dir), table_path);
    slash = strrchr(dir, '/');
    if (slash == NULL) return 0;
    *slash = '\0';
    snprintf(path, sizeof(path), "%s/enable", dir);

    f = fopen(path, "rb");
    if (f == NULL) return 0;
    n = fread(val, 1, sizeof(val) - 1, f);
    fclose(f);
    return (n > 0 && val[0] == '1') ? 1 : 0;
}

void own_rx_init(own_rx *o)
{
    const char *v;

    if (o == NULL) return;
    memset(o, 0, sizeof(*o));
    v = getenv("TG_NLU_OWNERSHIP");
    o->enabled = (v != NULL && (v[0] == '1' || v[0] == 'y' || v[0] == 'Y')) ? 1 : 0;
    rx_env("TG_OWNERSHIP_FILE", o->table_path, sizeof(o->table_path),
           "/data/misc/tgz02/ownership.json");
    rx_env("TG_OWNERSHIP_ACK", o->ack_path, sizeof(o->ack_path),
           "/data/misc/tgz02/ownership.ack.json");
    rx_env("TG_HOOK_BUILD", o->build, sizeof(o->build), "dev");
    if (!o->enabled) o->enabled = rx_enable_from_sentinel(o->table_path);
    o->state = o->enabled ? OWN_RX_NO_TABLE : OWN_RX_OFF;
    o->last_read_ms = 0;
    o->last_ack_ms = 0;
}

/* ---------------- 极简 JSON 取值（只处理我们自己写的扁平格式） ---------------- */

static int rx_find_int(const char *buf, const char *key, long long *out)
{
    char pat[48];
    const char *p;

    snprintf(pat, sizeof(pat), "\"%s\":", key);
    p = strstr(buf, pat);
    if (p == NULL) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') p++;
    if (*p < '0' || *p > '9') return 0;
    *out = atoll(p);
    return 1;
}

static int rx_find_str(const char *buf, const char *key, char *out, size_t cap)
{
    char pat[48];
    const char *p, *q;
    size_t n;

    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    p = strstr(buf, pat);
    if (p == NULL) return 0;
    p += strlen(pat);
    q = strchr(p, '"');
    if (q == NULL) return 0;
    n = (size_t)(q - p);
    if (n >= cap) n = cap - 1;
    memcpy(out, p, n);
    out[n] = '\0';
    return 1;
}

/* 解析 "owner":{ "music":"local", ... } */
static int rx_parse_owner(const char *buf, own_rx *o)
{
    const char *p = strstr(buf, "\"owner\":");
    int n = 0;

    if (p == NULL) return 0;
    p = strchr(p, '{');
    if (p == NULL) return 0;
    p++;
    for (;;) {
        const char *ks, *ke, *vs, *ve;

        while (*p == ' ' || *p == '\t' || *p == ',' || *p == '\r' || *p == '\n') p++;
        if (*p == '}' || *p == '\0') break;
        if (*p != '"') return -1;
        ks = ++p;
        ke = strchr(ks, '"');
        if (ke == NULL) return -1;
        p = ke + 1;
        while (*p == ' ' || *p == '\t') p++;
        if (*p != ':') return -1;
        p++;
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '"') return -1;
        vs = ++p;
        ve = strchr(vs, '"');
        if (ve == NULL) return -1;
        p = ve + 1;
        if (n < OWN_RX_MAX_INTENTS) {
            size_t kl = (size_t)(ke - ks);
            size_t vl = (size_t)(ve - vs);

            if (kl >= OWN_RX_KEY_MAX) kl = OWN_RX_KEY_MAX - 1;
            if (vl >= OWN_RX_VAL_MAX) vl = OWN_RX_VAL_MAX - 1;
            memcpy(o->key[n], ks, kl);
            o->key[n][kl] = '\0';
            memcpy(o->val[n], vs, vl);
            o->val[n][vl] = '\0';
            n++;
        }
    }
    o->nkeys = n;
    return 0;
}

/* ---------------- 读表 ---------------- */

static int rx_read_file(const char *path, char *buf, size_t cap, size_t *outlen)
{
    int fd;
    size_t got = 0;

    *outlen = 0;
    fd = RX_OPEN_RO(path);
    if (fd < 0) return -1;
    for (;;) {
        long n;

        if (got + 1 >= cap) break;
        n = (long)RX_READ(fd, buf + got, (unsigned)(cap - 1 - got));
        if (n < 0) { RX_CLOSE(fd); return -1; }
        if (n == 0) break;
        got += (size_t)n;
    }
    RX_CLOSE(fd);
    buf[got] = '\0';
    *outlen = got;
    return 0;
}

static void rx_copy_applied(own_rx *o)
{
    int i;

    o->ap_gen = o->gen;
    o->ap_exp_ms = o->exp_ms;
    o->ap_not_before_ms = o->not_before_ms;
    o->ap_hash = o->rules_hash;
    o->ap_nkeys = o->nkeys;
    for (i = 0; i < o->nkeys && i < OWN_RX_MAX_INTENTS; i++) {
        rx_copy(o->ap_key[i], sizeof(o->ap_key[i]), o->key[i]);
        rx_copy(o->ap_val[i], sizeof(o->ap_val[i]), o->val[i]);
    }
    o->applied = 1;
}

own_rx_state own_rx_refresh(own_rx *o, long long now_ms)
{
    char buf[OWN_RX_TABLE_MAX];
    size_t len = 0;
    long long v;

    if (o == NULL || !o->enabled) return OWN_RX_OFF;
    if (now_ms - o->last_read_ms < RX_READ_INTERVAL_MS) return o->state;
    o->last_read_ms = now_ms;
    o->reads++;

    if (rx_read_file(o->table_path, buf, sizeof(buf), &len) != 0 || len == 0) {
        /* 表不可读：不放行"自己猜"，直接 PASS_ALL（applied 也不再使用） */
        o->state = OWN_RX_NO_TABLE;
        return o->state;
    }
    o->proto = 0;
    o->gen = 0;
    o->not_before_ms = 0;
    o->exp_ms = 0;
    o->rules_hash = 0;
    o->requires_build[0] = '\0';
    o->nkeys = 0;

    (void)rx_find_int(buf, "proto", &v);
    o->proto = (int)v;
    (void)rx_find_int(buf, "gen", &o->gen);
    (void)rx_find_int(buf, "not_before_ms", &o->not_before_ms);
    (void)rx_find_int(buf, "exp_ms", &o->exp_ms);
    (void)rx_find_int(buf, "mask", &v);
    o->mask = (int)v;
    {
        char hs[16];

        if (rx_find_str(buf, "rules_hash", hs, sizeof(hs))) o->rules_hash = strtoul(hs, NULL, 16);
    }
    (void)rx_find_str(buf, "requires_hook_build", o->requires_build, sizeof(o->requires_build));
    if (rx_parse_owner(buf, o) != 0) {
        o->state = OWN_RX_NO_TABLE;    /* 表结构坏：同样 FAIL-OPEN */
        return o->state;
    }

    if (o->proto != 2) { o->state = OWN_RX_REFUSED; o->refuses++; return o->state; }
    if (o->requires_build[0] != '\0' && strcmp(o->requires_build, o->build) != 0) {
        o->state = OWN_RX_REFUSED;
        o->refuses++;
        return o->state;
    }
    if (o->applied && o->gen < o->ap_gen) {
        /* 代次回退（恢复旧备份）：拒绝，继续用已生效的那份直到过期 */
        o->state = OWN_RX_REFUSED;
        o->refuses++;
        return o->state;
    }
    if (now_ms >= o->exp_ms) {
        o->state = OWN_RX_EXPIRED;
        o->expired++;
        return o->state;
    }
    if (now_ms < o->not_before_ms) {
        o->state = OWN_RX_PENDING;     /* 上一张已生效表继续用 */
        return o->state;
    }
    rx_copy_applied(o);
    o->state = OWN_RX_ACTIVE;
    o->applies++;
    /* 采用新表后立刻写一次回执：Worker 在说第一句话之前就能确认"Hook 已经用上这张表"，
     * 不必等到有语音才建立握手。 */
    o->last_ack_ms = 0;
    (void)own_rx_flush(o, now_ms);
    return o->state;
}

/* ---------------- 判定 ---------------- */

static int rx_lookup(const own_rx *o, const char *intent)
{
    int i;

    if (intent == NULL) return -1;
    for (i = 0; i < o->ap_nkeys; i++) {
        if (strcmp(o->ap_key[i], intent) == 0) {
            if (strcmp(o->ap_val[i], "local") == 0 || strcmp(o->ap_val[i], "ai") == 0) return 0;
            return 1;                      /* factory（或未知值 -> 保守放行原厂） */
        }
    }
    return -1;
}

int own_rx_decide(own_rx *o, const char *intent_name, long long now_ms)
{
    own_rx_state st;
    int r;

    if (o == NULL || !o->enabled) return -1;
    st = own_rx_refresh(o, now_ms);

    /* 有资格 TAKE 的只有两种情况：
     *   1) 当前表已生效（ACTIVE）；
     *   2) 已生效的上一张还没过期（PENDING / 新表被拒 / 新表刚过期 —— 都属于"切换瞬间"）。
     * 其余（没表、表坏了、旧表也过期了）一律 PASS（I2 不静默）。 */
    if (st != OWN_RX_ACTIVE) {
        if (!o->applied || now_ms >= o->ap_exp_ms) return 1;
    }

    r = rx_lookup(o, intent_name);
    if (r < 0) {
        /* 表里没有这个意图：保守放行原厂，并计数（说明注册表与意图表不同步） */
        o->unknown_intent++;
        return 1;
    }
    if (r == 0) o->takes++;
    else         o->passes++;
    return r;
}

/* ---------------- 回执 ---------------- */

void own_rx_note(own_rx *o, const char *evid, const char *intent, int decision, long long now_ms)
{
    int slot;

    if (o == NULL || !o->enabled) return;
    if (evid == NULL || evid[0] == '\0') return;

    /* 环里找同 event_id 的旧条目（重投时覆盖，不重复占位） */
    slot = -1;
    {
        int i;

        for (i = 0; i < o->dec_n; i++) {
            if (strcmp(o->dec_evid[i], evid) == 0) { slot = i; break; }
        }
    }
    if (slot < 0) {
        if (o->dec_n < OWN_RX_DEC) {
            slot = o->dec_n++;
        } else {
            /* 满：整体左移一格（最旧的丢弃），新条目占最后一格 */
            int i;

            for (i = 1; i < OWN_RX_DEC; i++) {
                rx_copy(o->dec_evid[i - 1], sizeof(o->dec_evid[i - 1]), o->dec_evid[i]);
                rx_copy(o->dec_kind[i - 1], sizeof(o->dec_kind[i - 1]), o->dec_kind[i]);
                o->dec_ms[i - 1] = o->dec_ms[i];
            }
            slot = OWN_RX_DEC - 1;
        }
    }
    rx_copy(o->dec_evid[slot], sizeof(o->dec_evid[slot]), evid);
    rx_copy(o->dec_kind[slot], sizeof(o->dec_kind[slot]), decision == 0 ? "take" : "pass");
    o->dec_ms[slot] = now_ms;
    o->decisions++;
    (void)intent;

    /* 一条决策一次写入（每次几十字节）：这里绕过 100ms 节流，
     * 因为 Worker 只有在这一条落盘后才能执行 —— 迟到的回执等于没写。 */
    o->last_ack_ms = 0;
    (void)own_rx_flush(o, now_ms);
}

int own_rx_flush(own_rx *o, long long now_ms)
{
    char js[OWN_RX_ACK_MAX];
    int n = 0, fd, i;

    if (o == NULL || !o->enabled) return 0;
    if (now_ms - o->last_ack_ms < RX_ACK_INTERVAL_MS) return 0;
    o->last_ack_ms = now_ms;

    n = snprintf(js, sizeof(js),
                 "{\"v\":1,\"proto\":2,\"gen\":%lld,\"state\":\"%s\",\"build\":\"%s\","
                 "\"rules_hash\":\"%08lx\",\"boot_ms\":%lld,\"decisions\":[",
                 (o->state == OWN_RX_ACTIVE) ? o->ap_gen : o->gen,
                 own_rx_state_name(o->state), o->build,
                 ((o->state == OWN_RX_ACTIVE) ? o->ap_hash : o->rules_hash) & 0xFFFFFFFFUL,
                 now_ms);
    if (n < 0 || (size_t)n >= sizeof(js)) { o->ack_fail++; return -1; }

    for (i = 0; i < o->dec_n; i++) {
        int k = snprintf(js + n, sizeof(js) - (size_t)n,
                         "%s{\"e\":\"%s\",\"d\":\"%s\",\"t\":%lld}",
                         (i == 0) ? "" : ",", o->dec_evid[i], o->dec_kind[i], o->dec_ms[i]);
        if (k < 0 || (size_t)k >= sizeof(js) - (size_t)n) { o->ack_fail++; return -1; }
        n += k;
    }
    {
        int k = snprintf(js + n, sizeof(js) - (size_t)n, "]}\n");

        if (k < 0 || (size_t)k >= sizeof(js) - (size_t)n) { o->ack_fail++; return -1; }
        n += k;
    }

    fd = RX_OPEN_WO(o->ack_path);
    if (fd < 0) { o->ack_fail++; return -1; }
    if ((long)RX_WRITE(fd, js, (unsigned)n) != (long)n) {
        RX_CLOSE(fd);
        o->ack_fail++;
        return -1;
    }
    RX_CLOSE(fd);
    o->ack_writes++;
    return 0;
}
