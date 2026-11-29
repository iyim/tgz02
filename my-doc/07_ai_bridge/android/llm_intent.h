/*
 * llm_intent.h -- T9-40: 大模型统一意图识别（理解归模型，执行归本地）
 *
 * 状态（T9-40-R1）：代码保留，**默认关闭**。真机实测这一步要 1.6-4.2 s（云端模型），
 * 而本地关键词规则是 0-1 ms；用户明确要求"太慢了，回退本地识别"。开关在 worker.conf：
 *   llm_intent_enabled=0  llm_intent_shadow=0
 * 关闭时 aiw_llm_stage() 在第一个 if 就返回，日志一行都不打（可据此确认没有模型参与）。
 * 打开方法、Schema、校验规则、单测都还在，等模型延迟可接受（流式/小模型/本地推理）
 * 或需要"自然语言长尾"时再开。
 *
 * 这一层只做三件事，且**不执行任何动作**：
 *   1) 把"能力目录 + 少量上下文 + 这一句原话"拼成一次模型请求（纯字符串，可 host 单测）；
 *   2) 解析模型返回的固定 Schema JSON；
 *   3) 用**技能注册表**做全部校验（存在/启用/参数/枚举/长度/危险字符），并把结果翻译成
 *      既有路由的 ir_result，让后面的技能派发、归属闸门、hook 放行标记一行都不用改。
 *
 * 硬约束（T9-40 §3）：
 *   - 模型返回的 owner 只是建议，**以注册表为准**；模型不能靠"随便写个函数名/命令/Shell"
 *     绕过注册表 —— 它只能选 skill_id，参数只能落在注册表声明的 Schema 里。
 *   - 解析失败/未注册/参数非法/置信度不足：绝不猜着执行；要么追问，要么交回兼容路径。
 *
 * 无 Android 依赖、无 I/O、无动态分配：同一份代码既进 ARM APK 之外的两个二进制，
 * 也进 host 单测（tests/t9_40_llm_intent_unit_test.c）。
 */
#ifndef T9_40_LLM_INTENT_H
#define T9_40_LLM_INTENT_H

#include <stddef.h>

#include "intent_route.h"
#include "skill_registry.h"

#define LII_ID_MAX     32
#define LII_TEXT_MAX   96
#define LII_ERR_MAX    64
#define LII_PROMPT_MAX 4096
#define LII_CATALOG_MAX 1536

typedef struct {
    int    ok;                        /* 1 = 通过全部校验（或明确要求追问），可进入下一步 */
    int    need_clarify;              /* 1 = 必须追问用户，不许执行 */
    char   clarify[LII_TEXT_MAX];     /* 追问/澄清话术（已净化，可直接播报） */
    char   intent[LII_ID_MAX];        /* 模型给的标准意图名（仅记录/日志） */
    char   skill_id[LII_ID_MAX];      /* 注册表 id */
    int    skill_idx;                 /* 注册表下标；-1 = 未注册 */
    sk_owner owner;                   /* 来自注册表，不来自模型 */
    int    confidence_pm;             /* 千分比 0..1000 */
    char   action[16];                /* music.ctrl 的 pause/resume/next/prev */
    char   query[LII_TEXT_MAX];       /* music.play 的检索词 */
    int    value;                     /* volume.set 的百分比等整数参数 */
    int    has_value;
    char   response_hint[LII_TEXT_MAX];/* 模型建议的口播（可选，仅日志/兜底） */
    char   error[LII_ERR_MAX];        /* ok=0 时的原因：no_json/unknown_skill/… */
    int    model_owner_suggested;     /* 模型写了 owner 就算 1（只用于日志对照） */
    int    intent_mapped_to_skill;    /* 模型 skill_id=none 但 intent 命中注册表 id：按注册表映射 */
} lii_result;

/* 固定 Schema 文本：既给模型当指令，也给文档/单测当基准 */
const char *lii_schema_text(void);

/* 组一次请求的 user 正文（纯函数）。catalog/history/text 均可为 NULL。
 * 返回写入长度；容量不足返回 -1 且不写半成品。 */
int lii_build_prompt(const char *catalog, const char *history, const char *text,
                     char *out, size_t cap);

/* 解析并校验。min_conf_pm = 低于该置信度就转成追问。 */
void lii_parse(const char *model_text, const sk_registry *reg, int min_conf_pm,
               lii_result *out);

/* 把通过校验的结果翻译成既有路由结构（args 按注册表 argv0/Schema 生成）。 */
int lii_to_ir(const lii_result *r, const sk_registry *reg, ir_result *ir);

/* 危险内容判定（参数里出现就拒绝）：Shell 元字符、换行、协议前缀、过长 */
int lii_text_safe(const char *s);

const char *lii_error_name(int code);

#endif /* T9_40_LLM_INTENT_H */
