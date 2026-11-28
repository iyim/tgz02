/*
 * t9_30_hook_rx_unit_test.c -- T9-30：Hook 侧归属表读取/判定/回执（纯 host）
 *
 * 这一层是 Hook 与 Worker 之间的**协议端**：表怎么读、什么情况必须放行原厂、
 * 回执里是否带着真实 event_id。协议两端各有一个单测（worker 侧见 t9_29_ownership_*），
 * 合起来才算"同一套事件关联协议"。
 */
#include "ownership_rx.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

static void check(int cond, const char *what)
{
    if (cond) { g_pass++; }
    else { g_fail++; printf("  FAIL %s\n", what); }
}

static const char *TABLE = "out/t9_30rx/ownership.json";
static const char *ACK   = "out/t9_30rx/ownership.ack.json";

static void setenv_pair(const char *k, const char *v)
{
#ifdef _WIN32
    _putenv_s(k, v);
#else
    setenv(k, v, 1);
#endif
}

static void write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");

    if (f == NULL) { printf("  FAIL cannot write %s\n", path); g_fail++; return; }
    fwrite(text, 1, strlen(text), f);
    fclose(f);
}

static void table(long long gen, long long nb_off, long long exp_off, int proto,
                  const char *requires, const char *music, const char *weather)
{
    char body[512];

    snprintf(body, sizeof(body),
             "{\"v\":1,\"proto\":%d,\"gen\":%lld,\"seq\":1,\"writer_pid\":1,"
             "\"boot_ms\":0,\"not_before_ms\":%lld,\"exp_ms\":%lld,\"heartbeat_ms\":2000,"
             "\"requires_hook_build\":\"%s\",\"rules_hash\":\"cea6602f\",\"mask\":247,"
             "\"owner\":{\"music\":\"%s\",\"weather\":\"%s\",\"time\":\"factory\"}}\n",
             proto, gen, nb_off, exp_off, requires, music, weather);
    write_text(TABLE, body);
}

static int file_has(const char *path, const char *needle)
{
    char buf[2048];
    FILE *f = fopen(path, "rb");
    size_t n;

    if (f == NULL) return 0;
    n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return strstr(buf, needle) != NULL;
}

int main(void)
{
    own_rx rx;
    long long now;
    char body[256];

    snprintf(body, sizeof(body), "mkdir out\\t9_30rx");
#ifdef _WIN32
    system(body);
#else
    system("mkdir -p out/t9_30rx");
#endif

    printf("== disabled by default ==\n");
    setenv_pair("TG_NLU_OWNERSHIP", "0");
    own_rx_init(&rx);
    check(rx.enabled == 0, "ownership off by default");
    check(own_rx_decide(&rx, "music", 1000) == -1, "off: no opinion (-1)");

    printf("== enabled: table read and apply ==\n");
    setenv_pair("TG_NLU_OWNERSHIP", "1");
    setenv_pair("TG_OWNERSHIP_FILE", TABLE);
    setenv_pair("TG_OWNERSHIP_ACK", ACK);
    setenv_pair("TG_HOOK_BUILD", "hookbuild-A");
    now = own_rx_now_ms();
    table(5, now - 1000, now + 60000, 2, "", "local", "factory");
    own_rx_init(&rx);
    check(own_rx_refresh(&rx, now) == OWN_RX_ACTIVE, "table applied (active)");
    check(rx.ap_gen == 5, "applied gen is 5");
    check(own_rx_decide(&rx, "music", now) == 0, "music -> TAKE");
    check(own_rx_decide(&rx, "weather", now) == 1, "weather -> PASS (factory)");
    check(own_rx_decide(&rx, "nonsense", now) == 1, "unknown intent -> PASS (conservative)");

    printf("== pending / expired / refused / rollback ==\n");
    {
        own_rx p;

        table(6, now + 60000, now + 120000, 2, "", "local", "factory");
        own_rx_init(&p);
        check(own_rx_refresh(&p, now) == OWN_RX_PENDING, "future not_before -> pending");
        check(own_rx_decide(&p, "music", now) == 1, "pending without applied -> PASS");
    }
    {
        own_rx e;

        table(7, now - 5000, now - 1000, 2, "", "local", "factory");
        own_rx_init(&e);
        check(own_rx_refresh(&e, now) == OWN_RX_EXPIRED, "past exp -> expired");
        check(own_rx_decide(&e, "music", now) == 1, "expired -> PASS (never silent)");
    }
    {
        own_rx r;

        table(8, now - 1000, now + 60000, 3, "", "local", "factory");
        own_rx_init(&r);
        check(own_rx_refresh(&r, now) == OWN_RX_REFUSED, "proto!=2 -> refused");
        check(own_rx_decide(&r, "music", now) == 1, "refused -> PASS");
    }
    {
        own_rx b;

        table(9, now - 1000, now + 60000, 2, "otherbuild", "local", "factory");
        own_rx_init(&b);
        check(own_rx_refresh(&b, now) == OWN_RX_REFUSED, "build mismatch -> refused");
    }
    {
        own_rx g;
        long long t = own_rx_now_ms();

        table(20, t - 1000, t + 60000, 2, "", "local", "factory");
        own_rx_init(&g);
        check(own_rx_refresh(&g, t) == OWN_RX_ACTIVE, "gen 20 applied");
        table(19, t - 1000, t + 60000, 2, "", "local", "factory");
        check(own_rx_refresh(&g, t + 600) == OWN_RX_REFUSED, "gen rollback refused");
        check(own_rx_decide(&g, "music", t + 600) == 0, "still using the applied (gen 20) table");
    }
    {
        own_rx m;

        table(30, now - 1000, now + 60000, 2, "", "local", "factory");
        own_rx_init(&m);
        check(own_rx_refresh(&m, now) == OWN_RX_ACTIVE, "missing ack file is not fatal");
    }

    printf("== ack carries the real event id ==\n");
    {
        own_rx n;
        long long t = own_rx_now_ms();

        table(41, t - 1000, t + 60000, 2, "", "local", "factory");
        own_rx_init(&n);
        (void)own_rx_refresh(&n, t);
        (void)own_rx_flush(&n, t);                     /* 先写一次（空决策） */
        own_rx_note(&n, "t6-4242-7-g99", "music", 0, t + 1);
        own_rx_note(&n, "t6-4242-7-g100", "weather", 1, t + 2);
        check(n.dec_n == 2, "two decisions recorded");
        check(file_has(ACK, "\"e\":\"t6-4242-7-g99\""), "ack has first event id");
        check(file_has(ACK, "\"d\":\"take\""), "ack marks take");
        check(file_has(ACK, "\"e\":\"t6-4242-7-g100\""), "ack has second event id");
        check(file_has(ACK, "\"d\":\"pass\""), "ack marks pass");
        check(file_has(ACK, "\"gen\":41"), "ack carries the generation");
        check(file_has(ACK, "\"build\":\"hookbuild-A\""), "ack carries the hook build");
    }

    printf("\nPASS %d  FAIL %d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
