/*
 * t9_30_music_argv_unit_test.c -- T9-30：音乐命令参数拼装（容量边界 + 不越界）
 *
 * 这是审查意见 §P0.1 那个真实 Bug 的回归测试：
 *   T9-29 的 argv[12] 在"带歌名"时写 12 项 + NULL = 13 格，越界 1 格。
 * 这里把边界钉死：小容量必须返回 -1（而不是悄悄越界），正常容量必须正好装下。
 */
#include "music_argv.h"

#include <stdio.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

static void check(int cond, const char *what)
{
    if (cond) { g_pass++; }
    else { g_fail++; printf("  FAIL %s\n", what); }
}

/* 用 0xA5 填一段哨兵区，跑完检查没有被踩 */
#define GUARD 8

int main(void)
{
    const char *argv[T9_MUSIC_ARGV_MAX + GUARD];
    int i, n;

    printf("== argv capacity ==\n");

    /* 1) 不带歌名：应当 9 项 */
    for (i = 0; i < T9_MUSIC_ARGV_MAX + GUARD; i++) argv[i] = (const char *)0xA5;
    n = t9_music_build_argv("next", NULL, argv, T9_MUSIC_ARGV_MAX);
    check(n == 9, "no-arg count is 9");
    check(argv[9] == NULL, "no-arg terminates with NULL");
    check(strcmp(argv[0], "am") == 0 && strcmp(argv[1], "start-foreground-service") == 0,
          "verb is start-foreground-service");
    check(strcmp(argv[8], "next") == 0, "cmd is the verb");

    /* 2) 带歌名：应当 12 项（这是 T9-29 越界的那种输入） */
    for (i = 0; i < T9_MUSIC_ARGV_MAX + GUARD; i++) argv[i] = (const char *)0xA5;
    n = t9_music_build_argv("play", "周杰伦 晴天", argv, T9_MUSIC_ARGV_MAX);
    check(n == 12, "with-arg count is 12");
    check(argv[12] == NULL, "with-arg terminates with NULL at index 12");
    check(strcmp(argv[7], "cmd") == 0 && strcmp(argv[8], "play") == 0, "cmd pair intact");
    check(strcmp(argv[9], "--es") == 0 && strcmp(argv[10], "arg") == 0 &&
          strcmp(argv[11], "周杰伦 晴天") == 0, "arg pair intact");
    {
        int dirty = 0;

        /* 12 项 + NULL = 13 格被用；13..T9_MUSIC_ARGV_MAX-1 必须仍是哨兵 */
        for (i = 13; i < T9_MUSIC_ARGV_MAX; i++) {
            if (argv[i] != (const char *)0xA5) dirty = 1;
        }
        check(dirty == 0, "no write past the NULL terminator");
    }

    printf("== capacity too small -> explicit failure ==\n");
    /* 3) cap 恰好差一格：带歌名需要 13 格，cap=12 必须失败 */
    for (i = 0; i < T9_MUSIC_ARGV_MAX + GUARD; i++) argv[i] = (const char *)0xA5;
    n = t9_music_build_argv("play", "x", argv, 12);
    check(n == -1, "cap=12 with arg fails instead of overflowing");
    check(argv[0] == (const char *)0xA5, "nothing written when capacity is insufficient");

    /* 4) 极端小容量与空参数保护 */
    check(t9_music_build_argv("play", NULL, argv, 2) == -1, "cap=2 rejected");
    check(t9_music_build_argv("play", NULL, argv, 3) == -1, "cap=3 rejected");
    check(t9_music_build_argv(NULL, NULL, argv, T9_MUSIC_ARGV_MAX) == -1, "null cmd rejected");
    check(t9_music_build_argv("play", NULL, NULL, T9_MUSIC_ARGV_MAX) == -1, "null argv rejected");
    check(t9_music_build_argv("play", "", argv, T9_MUSIC_ARGV_MAX) == 9,
          "empty arg behaves like no arg");

    printf("\nPASS %d  FAIL %d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
