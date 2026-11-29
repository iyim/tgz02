/*
 * llm_intent.c -- T9-40 implementaton. See llm_intent.h for the contract.
 *
 * Everything here is deliberately dumb and strict: the model proposes, this file
 * validates against the skill registry, and anything that does not fit is refused instead
 * of being "guessed into" an execution.
 */
#include "llm_intent.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "skill_registry.h"

/* ---------------------------------------------------------------- schema */

const char *lii_schema_text(void)
{
    return
    "{\n"
    "  \"intent\": \"<稳定意图名，例如 music.play / music.ctrl / volume.set>\",\n"
    "  \"skill_id\": \"<技能目录里的 id；没有合适技能就填 none>\",\n"
    "  \"parameters\": { \"<参数名>\": \"<值>\" },\n"
    "  \"need_clarification\": false,\n"
    "  \"clarification\": \"<需要追问时的一句话>\",\n"
    "  \"confidence\": 0.0,\n"
    "  \"response_hint\": \"<可选：一句话口播建议>\"\n"
    "}";
}

/* ------------------------------------------------------- tiny json reader */

static const char *ji_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

/* find `"key"` (exact, quoted) and return the pointer just after the following ':' */
static const char *ji_field(const char *j, const char *key)
{
    size_t klen = strlen(key);
    const char *p = j;

    if (j == NULL || key == NULL || klen == 0) return NULL;
    while ((p = strchr(p, '"')) != NULL) {
        if (strncmp(p + 1, key, klen) == 0 && p[1 + klen] == '"') {
            const char *q = ji_ws(p + 2 + klen);
            if (*q == ':') return ji_ws(q + 1);
            return NULL;                 /* 同名但不是这个字段：放弃，宁可失败 */
        }
        p++;
    }
    return NULL;
}

static int ji_str(const char *j, const char *key, char *out, size_t cap)
{
    const char *p = ji_field(j, key);
    size_t o = 0;

    if (out == NULL || cap == 0) return 0;
    out[0] = '\0';
    if (p == NULL || *p != '"') return 0;
    p++;
    while (*p != '\0' && *p != '"') {
        char ch = *p;
        if (ch == '\\' && p[1] != '\0') {
            p++;
            switch (*p) {
            case 'n': case 't': case 'r': ch = ' '; break;
            case 'u': /* \uXXXX：不理解就丢掉，避免把转义写进用户可见文本 */
                p += 4;
                ch = ' ';
                break;
            default: ch = *p; break;
            }
        }
        if (o + 1 < cap) out[o++] = ch;
        p++;
    }
    out[o] = '\0';
    return (int)o;
}

static int ji_num(const char *j, const char *key, double *out)
{
    const char *p = ji_field(j, key);
    char buf[32];
    size_t n = 0;

    if (p == NULL || out == NULL) return 0;
    while (*p != '\0' && n + 1 < sizeof(buf) &&
           ((*p >= '0' && *p <= '9') || *p == '-' || *p == '+' || *p == '.' || *p == 'e' ||
            *p == 'E')) {
        buf[n++] = *p++;
    }
    if (n == 0) return 0;
    buf[n] = '\0';
    {
        char *end = NULL;
        double v = strtod(buf, &end);
        if (end == buf) return 0;
        *out = v;
        return 1;
    }
}

static int ji_bool(const char *j, const char *key, int *out)
{
    const char *p = ji_field(j, key);

    if (p == NULL || out == NULL) return 0;
    if (strncmp(p, "true", 4) == 0) { *out = 1; return 1; }
    if (strncmp(p, "false", 5) == 0) { *out = 0; return 1; }
    if (*p == '"') {
        if (strncmp(p + 1, "true", 4) == 0) { *out = 1; return 1; }
        if (strncmp(p + 1, "false", 5) == 0) { *out = 0; return 1; }
    }
    if (*p == '1') { *out = 1; return 1; }
    if (*p == '0') { *out = 0; return 1; }
    return 0;
}

/* first complete {...} object in the text (models like to wrap it in prose/code fences) */
static int ji_object(const char *text, char *out, size_t cap)
{
    const char *s;
    int depth = 0, in_str = 0;
    size_t o = 0;

    if (text == NULL || out == NULL || cap < 4) return 0;
    s = strchr(text, '{');
    if (s == NULL) return 0;
    for (; *s != '\0'; s++) {
        char c = *s;
        if (in_str) {
            if (c == '\\' && s[1] != '\0') {
                if (o + 2 < cap) { out[o++] = c; out[o++] = s[1]; }
                s++;
                continue;
            }
            if (c == '"') in_str = 0;
        } else {
            if (c == '"') in_str = 1;
            else if (c == '{') depth++;
            else if (c == '}') {
                depth--;
                if (depth == 0) {
                    if (o + 1 < cap) out[o++] = c;
                    out[o] = '\0';
                    return 1;
                }
            }
        }
        if (o + 1 < cap) out[o++] = c;
    }
    out[0] = '\0';
    return 0;
}

/* the "parameters" sub-object, so a top-level key never shadows a parameter */
static int ji_params(const char *j, char *out, size_t cap)
{
    const char *p = ji_field(j, "parameters");

    if (p == NULL) { if (cap) out[0] = '\0'; return 0; }
    if (*p != '{') { if (cap) out[0] = '\0'; return 0; }
    return ji_object(p, out, cap);
}

/* ------------------------------------------------------------- sanitizing */

int lii_text_safe(const char *s)
{
    const char *bad = ";|&$`<>\\\"'\n\r\t";
    if (s == NULL) return 0;
    if (strlen(s) > LII_TEXT_MAX) return 0;
    for (; *s != '\0'; s++) {
        unsigned char c = (unsigned char)*s;

        if (c < 0x20) return 0;                 /* 控制字符（含换行） */
        if (c < 0x80 && strchr(bad, (int)c) != NULL) return 0;
    }
    if (strstr(s, "://") != NULL) return 0;
    return 1;
}

static void ii_copy(char *dst, size_t cap, const char *src)
{
    size_t n;

    if (dst == NULL || cap == 0) return;
    if (src == NULL) src = "";
    n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* --------------------------------------------------------------- prompt */

int lii_build_prompt(const char *catalog, const char *history, const char *text,
                     char *out, size_t cap)
{
    int n;

    if (out == NULL || cap < 64 || text == NULL) return -1;
    n = snprintf(out, cap,
        "你是 TG-Z02 语音助手的意图解析器。只输出一个 JSON 对象，不要解释、不要代码块。\n"
        "\n"
        "可用技能（只能从这里选 id；不在列表里的 id 一律不存在）：\n"
        "%s\n"
        "\n"
        "输出 Schema：\n"
        "%s\n"
        "\n"
        "规则：\n"
        "1) 只要用户在指挥设备（放歌/换歌/暂停/音量/天气/闹钟/关屏），就必须选目录里对应的\n"
        "   skill_id 并按 Schema 填参数；\"none\" 只用于纯聊天、知识问答、讲笑话这类不需要设备动作的话。\n"
        "2) parameters 只能来自用户这句话或上下文，不许编造；没给的参数不要出现。\n"
        "3) 缺必要参数或指代不清：need_clarification=true，clarification 用一句中文追问。\n"
        "4) 不确定就降低 confidence 并追问，不要猜。\n"
        "5) 不许输出命令、路径、函数名、URL；skill_id 只能是上面列表里的 id 或 none。\n"
        "\n"
        "对话上下文：\n"
        "%s\n"
        "\n"
        "用户这次说：%s\n",
        (catalog != NULL && catalog[0] != '\0') ? catalog : "(目录为空)",
        lii_schema_text(),
        (history != NULL && history[0] != '\0') ? history : "(无)",
        text);
    if (n < 0 || (size_t)n >= cap) { out[0] = '\0'; return -1; }
    return n;
}

/* --------------------------------------------------------------- validate */

static int ii_fail(lii_result *r, const char *why)
{
    r->ok = 0;
    ii_copy(r->error, sizeof(r->error), why);
    return 0;
}

/* 用注册表里声明的参数 Schema 校验（缺必填 -> 追问；类型/枚举/长度/范围 -> 拒绝） */
static int ii_check_params(const sk_registry *reg, int idx, const char *params,
                           lii_result *r)
{
    const sk_desc *d = sk_registry_at(reg, idx);
    const sk_param *ps;
    int pn = 0, i;

    if (d == NULL) return ii_fail(r, "no_desc");
    ps = sk_registry_params(reg, idx, &pn);
    for (i = 0; i < pn; i++) {
        const sk_param *p = &ps[i];
        char sval[LII_TEXT_MAX];
        double nval = 0;
        int has;

        if (p->name[0] == '\0') continue;
        sval[0] = '\0';
        switch (p->type) {
        case SKP_INT:
            has = ji_num(params, p->name, &nval);
            if (!has) break;
            if (nval < (double)p->min || nval > (double)p->max) return ii_fail(r, "param_range");
            r->value = (int)nval;
            r->has_value = 1;
            continue;
        case SKP_ENUM:
            has = ji_str(params, p->name, sval, sizeof(sval));
            if (!has || sval[0] == '\0') break;
            {
                int k, matched = 0;
                for (k = 0; k < p->enum_count; k++) {
                    if (strcmp(sval, p->enums[k]) == 0) { matched = 1; break; }
                }
                if (!matched) return ii_fail(r, "param_enum");
            }
            if (strcmp(p->name, "action") == 0) ii_copy(r->action, sizeof(r->action), sval);
            if (strcmp(p->name, "direction") == 0) ii_copy(r->action, sizeof(r->action), sval);
            if (strcmp(p->name, "on") == 0)  ii_copy(r->action, sizeof(r->action), sval);
            continue;
        default: /* SKP_STR */
            has = ji_str(params, p->name, sval, sizeof(sval));
            if (!has || sval[0] == '\0') break;
            if (!lii_text_safe(sval)) return ii_fail(r, "param_unsafe");
            if (p->max_len > 0 && (int)strlen(sval) > p->max_len) return ii_fail(r, "param_long");
            if (strcmp(p->name, "query") == 0) ii_copy(r->query, sizeof(r->query), sval);
            continue;
        }
        /* 走到这里说明"有这个参数但没给值" */
        if (p->required) {
            r->need_clarify = 1;
            if (r->clarify[0] == '\0') {
                if (strcmp(p->name, "action") == 0) {
                    ii_copy(r->clarify, sizeof(r->clarify), "你想暂停、继续，还是换一首？");
                } else if (strcmp(p->name, "query") == 0) {
                    ii_copy(r->clarify, sizeof(r->clarify), "你想听什么歌或者谁的作品？");
                } else {
                    snprintf(r->clarify, sizeof(r->clarify), "请再补充一下%s", p->name);
                }
            }
            return 1;                      /* 追问，不算错误 */
        }
    }
    return 1;
}

void lii_parse(const char *model_text, const sk_registry *reg, int min_conf_pm,
               lii_result *out)
{
    char js[2048];
    char params[768];
    char s[LII_TEXT_MAX];
    double conf = -1;
    int flag = 0;
    int idx;

    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    out->skill_idx = -1;
    out->owner = SK_OWN_AI;

    if (!ji_object(model_text, js, sizeof(js))) { ii_fail(out, "no_json"); return; }

    (void)ji_str(js, "intent", out->intent, sizeof(out->intent));
    (void)ji_str(js, "skill_id", out->skill_id, sizeof(out->skill_id));

    /* owner：模型只能"建议"，这里只做记录 */
    if (ji_str(js, "owner", s, sizeof(s)) > 0 && s[0] != '\0') out->model_owner_suggested = 1;

    if (ji_bool(js, "need_clarification", &flag) && flag) out->need_clarify = 1;
    (void)ji_str(js, "clarification", out->clarify, sizeof(out->clarify));
    (void)ji_str(js, "response_hint", out->response_hint, sizeof(out->response_hint));
    if (ji_num(js, "confidence", &conf) && conf >= 0) {
        double pm = (conf <= 1.0) ? conf * 1000.0 : ((conf <= 100.0) ? conf * 10.0 : conf);
        if (pm < 0) pm = 0;
        if (pm > 1000) pm = 1000;
        out->confidence_pm = (int)(pm + 0.5);
    }

    (void)ji_params(js, params, sizeof(params));

    if (!lii_text_safe(out->clarify)) out->clarify[0] = '\0';

    /* 显式追问：不需要技能，直接把话说出来 */
    if (out->need_clarify) {
        if (out->clarify[0] == '\0') {
            ii_copy(out->clarify, sizeof(out->clarify), "你是想做什么？请再说具体一点");
        }
        out->ok = 1;
        return;
    }

    /* 模型的 intent 经常就是技能 id（真机实测：intent=volume.set 但 skill_id 填了 none）。
     * intent 能落在注册表里就按注册表映射过去 —— 依然只允许"已注册且已启用"的能力。 */
    if ((out->skill_id[0] == '\0' || strcmp(out->skill_id, "none") == 0) &&
        out->intent[0] != '\0' && sk_registry_find(reg, out->intent) >= 0) {
        ii_copy(out->skill_id, sizeof(out->skill_id), out->intent);
        out->intent_mapped_to_skill = 1;
    }

    /* 空 / none = 没有技能接得住 -> AI 能力（既有模型回答链路） */
    if (out->skill_id[0] == '\0' || strcmp(out->skill_id, "none") == 0) {
        ii_copy(out->skill_id, sizeof(out->skill_id), "none");
        out->ok = 1;
        out->owner = SK_OWN_AI;
        return;
    }

    idx = sk_registry_find(reg, out->skill_id);
    if (idx < 0) { ii_fail(out, "unknown_skill"); return; }
    out->skill_idx = idx;
    if (!sk_registry_enabled(reg, idx)) { ii_fail(out, "skill_disabled"); return; }
    out->owner = sk_registry_owner(reg, idx);      /* 注册表说了算 */

    if (ii_check_params(reg, idx, params, out) != 1) return;   /* error 已填 */
    if (out->need_clarify) { out->ok = 1; return; }

    if (min_conf_pm > 0 && out->confidence_pm > 0 && out->confidence_pm < min_conf_pm) {
        out->need_clarify = 1;
        if (out->clarify[0] == '\0') {
            ii_copy(out->clarify, sizeof(out->clarify), "我不太确定你的意思，能再说一遍吗？");
        }
        out->ok = 1;
        return;
    }
    out->ok = 1;
}

/* ------------------------------------------------------------- to ir */

int lii_to_ir(const lii_result *r, const sk_registry *reg, ir_result *ir)
{
    const sk_desc *d;
    char rule[IR_RULE_MAX];

    if (r == NULL || reg == NULL || ir == NULL || !r->ok || r->need_clarify) return 0;
    if (r->skill_idx < 0) return 0;
    d = sk_registry_at(reg, r->skill_idx);
    if (d == NULL || d->intent == IR_NONE) return 0;

    memset(ir, 0, sizeof(*ir));
    ir->intent = d->intent;
    snprintf(rule, sizeof(rule), "llm:%s", r->skill_id);
    ii_copy(ir->rule, sizeof(ir->rule), rule);

    switch (d->intent) {
    case IR_MUSIC:
        if (d->fixed_argv0) ii_copy(ir->arg, sizeof(ir->arg), d->argv0);
        else if (strcmp(r->action, "stop") == 0) ii_copy(ir->arg, sizeof(ir->arg), "pause");
        else ii_copy(ir->arg, sizeof(ir->arg), r->action);
        break;
    case IR_VOLUME:
        if (strcmp(r->skill_id, "volume.set") == 0) {
            if (!r->has_value) return 0;
            snprintf(ir->arg, sizeof(ir->arg), "set:%d", r->value);
        } else if (strcmp(r->skill_id, "volume.step") == 0) {
            ii_copy(ir->arg, sizeof(ir->arg), strcmp(r->action, "down") == 0 ? "down" : "up");
        } else {
            ii_copy(ir->arg, sizeof(ir->arg), strcmp(r->action, "on") == 0 ? "mute" : "unmute");
        }
        break;
    default:
        break;
    }
    ir->complete = 1;
    return 1;
}

const char *lii_error_name(int code)
{
    switch (code) {
    case 0:  return "ok";
    case 1:  return "no_json";
    case 2:  return "unknown_skill";
    case 3:  return "skill_disabled";
    case 4:  return "param_enum";
    case 5:  return "param_range";
    case 6:  return "param_unsafe";
    case 7:  return "param_long";
    default: return "?";
    }
}
