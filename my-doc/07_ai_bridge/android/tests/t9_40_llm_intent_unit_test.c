/*
 * t9_40_llm_intent_unit_test.c -- T9-40 host unit test for the LLM intent front stage.
 *
 * Covers the parts that must never depend on a model being nice:
 *   - a well formed answer maps onto the existing route (music.play/ctrl, volume.set)
 *   - an unregistered skill, an illegal parameter, an unsafe string: refused, never executed
 *   - a disabled skill: refused
 *   - missing required parameter / low confidence / explicit clarification: ask, do not act
 *   - prose or a code fence around the JSON: still parsed
 *   - no JSON at all: refused
 *   - the model's "owner" never overrides the registry
 *   - the prompt carries the same catalog the registry publishes
 *
 * Build & run: tests\run_t9_40_llm_intent_test.ps1
 */
#include <stdio.h>
#include <string.h>

#include "llm_intent.h"
#include "skill_registry.h"

static int checks;
static int failed;

static void check(const char *what, int cond)
{
    checks++;
    if (!cond) { failed++; printf("FAIL %s\n", what); }
    else printf("ok   %s\n", what);
}

static void eqs(const char *what, const char *want, const char *got)
{
    checks++;
    if (got == NULL || strcmp(want, got) != 0) {
        failed++;
        printf("FAIL %s (want \"%s\", got \"%s\")\n", what, want, got ? got : "(null)");
    } else {
        printf("ok   %s = \"%s\"\n", what, got);
    }
}

static void eqi(const char *what, int want, int got)
{
    checks++;
    if (want != got) { failed++; printf("FAIL %s (want %d, got %d)\n", what, want, got); }
    else printf("ok   %s = %d\n", what, got);
}

static void enable_all(sk_registry *r)
{
    int i;

    for (i = 0; i < sk_registry_count(r); i++) (void)sk_registry_set_enabled(r, i, 1);
}

int main(void)
{
    sk_registry reg;
    lii_result r;
    ir_result ir;
    char cat[LII_CATALOG_MAX];
    char prompt[LII_PROMPT_MAX];

    if (sk_registry_init(&reg) != 0) { printf("FAIL registry init\n"); return 1; }

    /* 目录只含已启用技能 */
    for (int i = 0; i < sk_registry_count(&reg); i++) (void)sk_registry_set_enabled(&reg, i, 0);
    check("catalog empty when nothing enabled",
          sk_registry_catalog_text(&reg, cat, sizeof(cat)) == 0);
    enable_all(&reg);
    check("catalog has music.play",
          sk_registry_catalog_text(&reg, cat, sizeof(cat)) > 0 && strstr(cat, "music.play") != NULL);
    check("catalog carries params", strstr(cat, "action:enum(") != NULL);
    check("catalog carries examples", strstr(cat, "| ex:") != NULL);

    /* 1. 点歌：模型给 query */
    lii_parse("{\"intent\":\"music.play\",\"skill_id\":\"music.play\","
              "\"parameters\":{\"query\":\"周杰伦\"},\"need_clarification\":false,"
              "\"confidence\":0.92}", &reg, 450, &r);
    check("1 ok", r.ok == 1);
    eqs("1 skill", "music.play", r.skill_id);
    eqs("1 query", "周杰伦", r.query);
    check("1 owner from registry = local", r.owner == SK_OWN_LOCAL);
    check("1 to_ir", lii_to_ir(&r, &reg, &ir) == 1);
    eqi("1 ir.intent music", (int)IR_MUSIC, (int)ir.intent);
    eqs("1 ir.arg", "play", ir.arg);
    check("1 ir.complete", ir.complete == 1);

    /* 2. 控制：action=next */
    lii_parse("{\"intent\":\"music.ctrl\",\"skill_id\":\"music.ctrl\","
              "\"parameters\":{\"action\":\"next\"},\"confidence\":0.9}", &reg, 450, &r);
    check("2 ok", r.ok == 1);
    check("2 to_ir", lii_to_ir(&r, &reg, &ir) == 1);
    eqs("2 ir.arg next", "next", ir.arg);

    /* 3. 控制缺 action -> 追问，不执行 */
    lii_parse("{\"intent\":\"music.ctrl\",\"skill_id\":\"music.ctrl\","
              "\"parameters\":{},\"confidence\":0.5}", &reg, 450, &r);
    check("3 ok (clarify is not an error)", r.ok == 1);
    check("3 need_clarify", r.need_clarify == 1);
    check("3 clarify text present", r.clarify[0] != '\0');
    check("3 to_ir refuses while clarifying", lii_to_ir(&r, &reg, &ir) == 0);

    /* 4. 未注册技能（模型幻想） -> 拒绝 */
    lii_parse("{\"intent\":\"system.exec\",\"skill_id\":\"system.exec\","
              "\"parameters\":{\"cmd\":\"rm -rf /\"},\"confidence\":0.99}", &reg, 450, &r);
    check("4 rejected", r.ok == 0);
    eqs("4 reason", "unknown_skill", r.error);

    /* 5. 非法参数（枚举） -> 拒绝 */
    lii_parse("{\"intent\":\"music.ctrl\",\"skill_id\":\"music.ctrl\","
              "\"parameters\":{\"action\":\"shutdown\"},\"confidence\":0.9}", &reg, 450, &r);
    check("5 rejected", r.ok == 0);
    eqs("5 reason", "param_enum", r.error);

    /* 6. 参数越界（音量 140） -> 拒绝 */
    lii_parse("{\"intent\":\"volume.set\",\"skill_id\":\"volume.set\","
              "\"parameters\":{\"percent\":140},\"confidence\":0.9}", &reg, 450, &r);
    check("6 rejected", r.ok == 0);
    eqs("6 reason", "param_range", r.error);

    /* 7. 合法音量 -> 交给原厂链路 */
    lii_parse("{\"intent\":\"volume.set\",\"skill_id\":\"volume.set\","
              "\"parameters\":{\"percent\":30},\"confidence\":0.9}", &reg, 450, &r);
    check("7 ok", r.ok == 1);
    check("7 owner from registry = factory", r.owner == SK_OWN_FACTORY);
    check("7 to_ir", lii_to_ir(&r, &reg, &ir) == 1);
    eqs("7 ir.arg set:30", "set:30", ir.arg);

    /* 8. 参数里带 Shell 元字符 -> 拒绝 */
    lii_parse("{\"intent\":\"music.play\",\"skill_id\":\"music.play\","
              "\"parameters\":{\"query\":\"晴天; rm -rf /\"},\"confidence\":0.9}", &reg, 450, &r);
    check("8 rejected", r.ok == 0);
    eqs("8 reason", "param_unsafe", r.error);

    /* 9. 低置信度 -> 追问而不是执行 */
    lii_parse("{\"intent\":\"music.ctrl\",\"skill_id\":\"music.ctrl\","
              "\"parameters\":{\"action\":\"pause\"},\"confidence\":0.2}", &reg, 450, &r);
    check("9 ok", r.ok == 1);
    check("9 need_clarify on low confidence", r.need_clarify == 1);

    /* 10. 没有技能匹配 -> AI 能力（不是错误） */
    lii_parse("{\"intent\":\"ai.chat\",\"skill_id\":\"none\","
              "\"confidence\":0.8}", &reg, 450, &r);
    check("10 ok", r.ok == 1);
    eqs("10 skill none", "none", r.skill_id);
    check("10 owner ai", r.owner == SK_OWN_AI);

    /* 11. 模型爱包的代码块/前后废话 -> 仍能解析 */
    lii_parse("好的，结果如下：\n```json\n{\"intent\":\"music.ctrl\","
              "\"skill_id\":\"music.ctrl\",\"parameters\":{\"action\":\"prev\"},"
              "\"confidence\":0.77}\n```\n以上。", &reg, 450, &r);
    check("11 parsed through prose", r.ok == 1);
    eqs("11 action prev", "prev", r.action);

    /* 12. 根本没有 JSON -> 拒绝 */
    lii_parse("抱歉我不太明白。", &reg, 450, &r);
    check("12 rejected", r.ok == 0);
    eqs("12 reason", "no_json", r.error);

    /* 13. 模型写的 owner 不能覆盖注册表 */
    lii_parse("{\"intent\":\"music.play\",\"skill_id\":\"music.play\",\"owner\":\"factory\","
              "\"parameters\":{\"query\":\"晴天\"},\"confidence\":0.9}", &reg, 450, &r);
    check("13 ok", r.ok == 1);
    check("13 registry wins over model owner", r.owner == SK_OWN_LOCAL);
    check("13 model owner recorded", r.model_owner_suggested == 1);

    /* 14. 技能被关掉 -> 拒绝（不是静默执行） */
    {
        int idx = sk_registry_find(&reg, "music.play");
        (void)sk_registry_set_enabled(&reg, idx, 0);
        lii_parse("{\"intent\":\"music.play\",\"skill_id\":\"music.play\","
                  "\"parameters\":{\"query\":\"晴天\"},\"confidence\":0.9}", &reg, 450, &r);
        check("14 rejected", r.ok == 0);
        eqs("14 reason", "skill_disabled", r.error);
        (void)sk_registry_set_enabled(&reg, idx, 1);
    }

    /* 15. 显式追问：带话术 */
    lii_parse("{\"intent\":\"music.play\",\"skill_id\":\"music.play\","
              "\"parameters\":{},\"need_clarification\":true,"
              "\"clarification\":\"你想听谁的歌？\",\"confidence\":0.4}", &reg, 450, &r);
    check("15 ok", r.ok == 1);
    check("15 need_clarify", r.need_clarify == 1);
    eqs("15 clarification", "你想听谁的歌？", r.clarify);

    /* 16. prompt：包含目录、原话与 Schema */
    check("16 catalog ready", sk_registry_catalog_text(&reg, cat, sizeof(cat)) > 0);
    check("16 prompt built", lii_build_prompt(cat, "人: 播放周杰伦", "换一首", prompt,
                                              sizeof(prompt)) > 0);
    check("16 prompt has catalog id", strstr(prompt, "music.ctrl") != NULL);
    check("16 prompt has user text", strstr(prompt, "换一首") != NULL);
    check("16 prompt has history", strstr(prompt, "播放周杰伦") != NULL);
    check("16 prompt has schema", strstr(prompt, "need_clarification") != NULL);
    check("16 prompt refuses shell by rule", strstr(prompt, "不许输出命令") != NULL);

    /* 17. 模型把 intent 写对、skill_id 写成 none（真机 11:04 实测）：按注册表映射 */
    lii_parse("{\"intent\":\"volume.set\",\"skill_id\":\"none\","
              "\"parameters\":{\"percent\":30},\"confidence\":0.9}", &reg, 450, &r);
    check("17 ok", r.ok == 1);
    eqs("17 mapped skill", "volume.set", r.skill_id);
    check("17 mapping recorded", r.intent_mapped_to_skill == 1);
    check("17 to_ir", lii_to_ir(&r, &reg, &ir) == 1);
    eqs("17 ir.arg", "set:30", ir.arg);

    printf("\nchecks=%d failed=%d\n", checks, failed);
    return failed == 0 ? 0 : 1;
}
