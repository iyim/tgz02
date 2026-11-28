/*
 * music_argv.c -- T9-30：音乐命令参数拼装（无 I/O、无分配、可 host 单测）
 *
 * 先算需要多少格、够了再写：容量不足时**一格都不写**并返回 -1。
 * 这样"越界"从根上不可能发生，调用方也拿不到半成品参数表。
 */
#include "music_argv.h"

#include <stddef.h>

#define BASE_ITEMS 9     /* am / verb / -n / comp / -a / action / --es / cmd / <cmd> */
#define ARG_ITEMS  3     /* --es / arg / <arg> */
#define NULL_SLOT  1

int t9_music_build_argv(const char *cmd, const char *arg, const char **argv, int cap)
{
    int need, n = 0;

    if (argv == NULL || cmd == NULL || cap < 3) return -1;

    need = BASE_ITEMS + NULL_SLOT;
    if (arg != NULL && arg[0] != '\0') need += ARG_ITEMS;
    if (need > cap) return -1;            /* 先判断，再写：失败时不留半成品 */

    argv[n++] = "am";
    argv[n++] = "start-foreground-service";
    argv[n++] = "-n";
    argv[n++] = "com.tgz02.voice/.MusicService";
    argv[n++] = "-a";
    argv[n++] = "com.tgz02.voice.action.MUSIC_CMD";
    argv[n++] = "--es";
    argv[n++] = "cmd";
    argv[n++] = cmd;

    if (arg != NULL && arg[0] != '\0') {
        argv[n++] = "--es";
        argv[n++] = "arg";
        argv[n++] = arg;
    }
    argv[n] = NULL;
    return n;
}
