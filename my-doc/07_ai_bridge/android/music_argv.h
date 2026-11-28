/*
 * music_argv.h -- T9-30：音乐命令参数拼装（纯函数，便于 host 单测）
 *
 * 为什么单独拿出来：T9-29 的 t9_music_am() 用 argv[12] 装"12 个参数 + NULL"，
 * 带歌名的点歌会越界写栈。参数拼装是纯逻辑，抽出来就能用单测把"容量不够怎么办"
 * 钉死，而不是靠读代码。
 */
#ifndef T9_30_MUSIC_ARGV_H
#define T9_30_MUSIC_ARGV_H

/* 需要的最多槽位：am + 动词 + -n + comp + -a + action + --es + cmd + <cmd>
 *                 + --es + arg + <arg> + NULL = 13；留 1 格余量 = 14 */
#define T9_MUSIC_ARGV_MAX 14

/*
 * 组装 "am start-foreground-service -n <comp> -a <action> --es cmd <cmd> [--es arg <arg>]"
 * 返回参数个数（不含结尾 NULL）；容量不足返回 -1（调用方必须按失败处理，不能自己截断）。
 * 成功时 argv[n] == NULL。
 */
int t9_music_build_argv(const char *cmd, const char *arg, const char **argv, int cap);

#endif /* T9_30_MUSIC_ARGV_H */
