/*
 * ai_worker.c -- 独立 AI Worker 进程（见 ai_worker.h）
 *
 * 主循环（单线程，固定内存）：
 *   读一条完整记录 → 校验 → event_id 去重 → seq 缺口判定 → Provider 调用（失败则退避重试，
 *   期间不读下一条）→ 成功才提交偏移并落盘消费进度 → 刷新状态文件
 *
 * 三条硬约束（T5-06B P1 修复后）：
 *   1) 单实例靠 **内核 advisory lock**（flock/LockFileEx），fd 持有到进程退出；
 *      锁文件里的 PID 只做诊断，不参与正确性判断。
 *   2) Provider 失败 **不推进偏移、不写 recent_ids、不计成功数**：失败事件被保留并重试，
 *      后续事件不许越过它。超过重试上限只进入 error 状态继续重试，绝不静默跳过。
 *   3) 消费进度落盘失败 **不许继续读下一条事件**：状态转 error，反复重试，
 *      超过 --state-fail-exit-ms 仍未成功就带着最后一次尝试的结果退出（退出码 5）。
 */
#include "ai_worker.h"
#include "consumer_state.h"
#include "dead_letter.h"
#include "echo_filter.h"
#include "intent_route.h"
#include "seq_gap.h"
#include "session_ctrl.h"
#include "skill_dispatch.h"
#include "skill_registry.h"     /* T9-29 P0：统一技能注册表（默认关） */
#include "skill_manifest.h"
#include "skill_ownership.h"    /* T9-29 P1：归属表 / 租约 / 回执（默认关） */
#include "music_argv.h"         /* T9-30：音乐命令参数拼装（带容量检查） */
#include "llm_intent.h"          /* T9-40：大模型统一意图识别（理解归模型，执行归本地） */
#include "alarm_skill.h"
#include "t7_dup.h"
#include "talk_tap.h"
#include "tg_req_seq.h"
#include "tg_inbox.h"
#include "model_provider.h"
#include "model_json.h"

/* T9-08C: App 私有目录下的多厂商模型配置（App 写、worker 读；root 可读 app 私有文件）。 */
#define T6B_MODELS_PATH_DEFAULT "/data/data/com.tgz02.voice/files/models.json"
#include "worker_conf.h"
#include "worker_util.h"

#include <errno.h>
#include <dirent.h>      /* T9-55: scan /proc for our own pids to pin oom_score_adj */
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>      /* T9-24: fork/execl for "open" requests */

/* T9-55: defined next to t6b_worker_run(), but called from the command loop above it */
static void aiw_oom_pin_tick(long long now);
/* T9-56: same for the memory guard */
static void aiw_mem_guard_tick(long long now);

#ifdef _WIN32
#  include <fcntl.h>
#  include <io.h>
#  include <windows.h>
#endif

typedef struct {
    char         text[T6B_TEXT_MAX + 1];   /* 已合并/修订后的完整指令 */
    char         event_id[T6B_ID_MAX + 1]; /* 首条 final 的 event_id（去重与幂等用） */
    char         session[T6B_ID_MAX + 1];
    unsigned long seq;
    int          merges;
    long long    held_ms;
    char         why[24];
} t6b_utt;

#define T6B_UTT_QUEUE 4
#define T6B_ROUTE_TEXT_MAX 256

/*
 * T9-07R1: a text request from the UI that must be answered by the AI. It is kept in its own
 * small FIFO instead of being answered inside the inbox callback, because answering means a
 * network call: the inbox scan must return immediately (so the receipt and the next request
 * are not stuck behind a model call), and the answer must go through the same provider +
 * context + TTS queue path the voice turns use.
 */
#define T6B_TXTQ 4
typedef struct {
    char event_id[T6B_ID_MAX + 1];
    char text[T6B_TEXT_MAX + 1];
    int  text_bytes;
} t6b_txt;

typedef struct {
    t6b_config   cfg;
    char         events_path[T6B_PATH_MAX];
    char         state_path[T6B_PATH_MAX];
    char         status_path[T6B_PATH_MAX];
    char         lock_path[T6B_PATH_MAX];

    t6b_reader   rd;
    t6b_state    state;
    t6b_status   st;
    t6b_provider prov;
    t6b_mock     mock;
    t6b_ds       ds;
    int          prov_deepseek;         /* 1 = 当前 provider 是 deepseek（真实网络） */
    /* T9-08C: the unified model entry (multi-vendor config written by the App).
     * It IS a provider, so the /turn code is untouched: switching vendor only changes
     * the config, never the program. */
    model_provider mp;
    int          prov_models;           /* 1 = provider is the App's models.json config */
    t6b_gaptrack gaps;
    wu_lockfile  lock;
    cv_ctx       cv;                     /* T7-01：多轮上下文（独立模块） */
    char         msg_json[CV_JSON_MAX];  /* 本轮要发的 messages 数组（历史 + 本轮 user） */
    char         clear_path[T6B_PATH_MAX]; /* context.clear 请求文件 */
    ef_ctx       ef;                     /* T7-02：播报回声 / 无指令过滤 */
    ug_ctx       ug;                     /* T7-04：ASR 暂存门（半句话/修订合并） */
    cs_ctx       cs;                     /* T7-04：连续对话会话状态 */
    sc_ctx       sc;                     /* T8-13：会话控制中心（真实事件驱动的生命周期） */
    int          sc_prev_state;          /* T8-15：上一拍的会话状态（识别对话收束时刻） */
    /* T8-15.3 补充：原厂指令（音量/媒体/屏幕…）执行完不会有我方 TTS，自动续听需要
     * 由 worker 主动补一次"开麦"请求，否则连续对话在这里断掉。 */
    long long    native_relisten_due_ms;
    long long    native_rel_req_ms;      /* 请求发出的时刻（等原厂会话确认用） */
    long long    native_req_seq;         /* 已写出的最大请求序号（严格递增） */
    int          native_rel_waiting;     /* 1 = 已发请求，等待原厂开麦确认 */
    unsigned long native_relisten_requests;
    tt_ctx       tap;                    /* T8-15：原厂会话事件观察（只读 logcat 输出） */
    char         tap_path[T6B_PATH_MAX];
    int          tap_err_logged;         /* 只记一次 tap 读失败，避免刷日志 */
    ue_ctx       ue;                     /* T9-07：产品 UI 的只读事件/状态出口 */
    long long    last_ui_status_ms;      /* status.public.json 的上次刷新时刻 */
    long long    wall_started_ms;        /* 启动墙钟（uptime 只能同一个时钟相减） */
    t8_skill_registry sk;                /* T8-14.1：自有技能注册表（默认不接管任何意图） */
    /* T9-29 P0：统一技能注册表。reg_active=0 时下列字段一律不参与任何判定。 */
    sk_registry  reg;
    int          reg_active;             /* 1 = 注册表已初始化并参与 Shadow 统计 */
    unsigned long reg_hits;              /* Shadow 判定与生产路径一致（同样判给 local） */
    unsigned long reg_diff;              /* 两者不一致（P1 要消掉的差异） */
    unsigned long reg_snap_off;          /* App 快照强制关闭的技能数 */
    char         reg_err[96];            /* 初始化/清单错误（状态可见） */
    own_ctx      own;                    /* T9-29 P1：归属表上下文（默认 inactive） */
    int          own_on;                 /* 1 = 归属表已生效，执行前要过 own_can_exec */
    unsigned long own_gate_skip;         /* 因闸门拒绝而没有执行本地技能的条数 */
    char         pend_refusal[96];       /* T9-30：闸门拒绝时要**说出来**的一句话（防空） */
    int          pend_silent;            /* T9-30：Hook 明确 pass 时静默丢弃（避免与原厂双答） */
    t8_dev_ctx   dev;                    /* T8-14.2：device.status 的数据源路径 */
    /* T8-14.1：本轮 pend 由哪个技能执行（0 = 走 Provider）。放在 pend 之外是因为它
     * 必须跨 Provider 重试保留：重试的是"同一件事"，不是"换一条路重新问模型"。 */
    int          pend_skill_id;
    char         pend_skill_text[T8_SK_TEXT_MAX + 1]; /* T9-16：闹钟原文（skill 执行时用） */
    char         pend_skill_arg[64];      /* T9-38：结构化参数（music: play/pause/resume/next/prev） */
    /* T9-40：大模型意图识别的上下文环与观测（只留文本摘要，不留模型回答） */
    char         llm_hist[3][LII_TEXT_MAX];
    int          llm_hist_n;
    int          llm_hist_next;
    char         llm_last_skill[LII_ID_MAX];
    char         llm_query[LII_TEXT_MAX]; /* 模型抽取的检索词（音乐技能优先用它） */
    unsigned long llm_calls;
    unsigned long llm_ok;
    unsigned long llm_clarify;
    unsigned long llm_fallback;           /* 模型不可用/超时/格式错 -> 回兼容路径 */
    unsigned long llm_reject;             /* 未注册技能/非法参数 */
    unsigned long llm_skipped_factory;    /* 原厂能力的快路径（模型不参与，保时序） */
    long long     llm_last_ms;
    t9_alarm_ctx al;                     /* T9-16：闹钟技能上下文 */
    char         gate_hold_path[T6B_PATH_MAX];
    char         route_publish_path[T6B_PATH_MAX];
    t6b_utt      uttq[T6B_UTT_QUEUE];     /* 等待 Provider 的完整指令（最多 4 条） */
    int          uttq_head;
    int          uttq_count;
    unsigned long uttq_dropped;
    /* T9-07R1：UI 文字提问（kind=ask）的待答队列，按 FIFO 由主循环逐条送 Provider */
    t6b_txt      txtq[T6B_TXTQ];
    int          txtq_head;
    int          txtq_count;
    unsigned long txtq_answered;
    unsigned long txtq_failed;
    int          play_playing;            /* 最近一次读到的播报状态：1=playing */
    int          play_known;              /* 1 = 至少读到过一次播报状态 */
    /* T7-05：最近一次真正执行过的 native 指令（仅用于状态展示） */
    char         last_native_text[T6B_ROUTE_TEXT_MAX];
    long long    last_native_ms;
    int          last_native_intent;
    /* T7-05-R2：重复判定只看事件身份（event_id / session+seq+文本），不看时间窗 */
    t7_dup       dedup;

    /* 待 Provider 成功的事件（失败期间一直保留，不读下一条） */
    t6b_event    pend;
    int          have_pend;
    int          pend_attempts;
    int          pend_stuck;
    long long    pend_next_ms;
    long long    pend_backoff_ms;
    char         pend_error[160];

    long long    last_status_ms;
    long long    last_activity_ms;
    int          pending_advances;      /* 已提交但尚未写入消费状态文件的推进次数 */
    /* T7-09：死信回滚失败后的"持久化故障"闩锁。置位后不再对当前事件追加死信，
     * 也不再读下一条：宁可停住，也不制造重复记录或静默跳过。 */
    int          pend_dl_fault;
    t6b_dl_out   dl_out;                /* 最近一次死信追加的诊断信息（写状态用） */
} t6b_worker;

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void logf_(const t6b_config *cfg, const char *fmt, ...)
{
    va_list ap;
    char stamp[24];

    if (cfg != NULL && !cfg->verbose) return;
    wu_time_str(stamp, sizeof(stamp));
    fprintf(stdout, "[aiw] %s ", stamp);
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fputc('\n', stdout);
    fflush(stdout);
}

/* 无论如何都要打的一行（启动/退出/错误） */
static void always(const char *fmt, ...)
{
    va_list ap;
    char stamp[24];

    wu_time_str(stamp, sizeof(stamp));
    fprintf(stdout, "[aiw] %s ", stamp);
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fputc('\n', stdout);
    fflush(stdout);
}

static void join_path(char *out, size_t cap, const char *dir, const char *name)
{
    snprintf(out, cap, "%s/%s", dir, name);
}

/* 前置声明：进度落盘失败的处理路径要先刷新状态文件 */
static void publish_status(t6b_worker *w, const char *state);

/* ---------------- 单实例锁 ---------------- */

/* 0 = 拿到锁；1 = 已有实例；-1 = 其它错误 */
static int lock_acquire(t6b_worker *w, char *err, size_t errlen)
{
    int rc = wu_lock_acquire(&w->lock, w->lock_path, err, errlen);

    if (rc == 0) {
        if (w->lock.owner_pid > 1 && w->lock.owner_pid != wu_self_pid()) {
            /* 上一个实例被 kill -9：内核已释放 flock，这里只是把发现过程写进日志 */
            always("lock acquired; previous owner pid=%lld no longer holding it",
                   w->lock.owner_pid);
        }
        return 0;
    }
    if (rc == 1) {
        if (err) {
            if (w->lock.owner_pid > 1)
                snprintf(err, errlen, "another ai_worker is running: pid=%lld (flock held)",
                         w->lock.owner_pid);
            else
                snprintf(err, errlen, "another ai_worker is running (flock held)");
        }
        return 1;
    }
    return -1;
}

static void lock_release(t6b_worker *w)
{
    wu_lock_release(&w->lock);
}

/* ---------------- 消费进度 ---------------- */

/*
 * 返回 0 = 已原子落盘；-1 = 失败（两次都失败）。
 * 失败时**绝不允许调用方继续推进消费**：调用方要么停止读取并重试，要么带错误退出。
 */
static int state_save(t6b_worker *w, const char *why)
{
    char err[192];
    char dir[T6B_PATH_MAX];

    err[0] = '\0';
    w->state.offset = w->rd.off;
    w->state.dev = w->rd.saved_dev;
    w->state.ino = w->rd.saved_ino;
    /* 偏移和它的前缀指纹必须成对落盘：只存 offset 的话，inode 被复用后无法判断这是不是同一个文件 */
    w->state.prefix_hash = t6b_reader_prefix_hash(&w->rd);
    w->state.have_prefix_hash = t6b_reader_hash_valid(&w->rd);
    w->state.updated_at_ms = wu_wall_ms();

    if (t6b_state_save(&w->state, w->state_path, err, sizeof(err)) == 0) {
        w->st.state_saves++;
        w->pending_advances = 0;
        logf_(&w->cfg, "state saved (%s) offset=%lld processed=%llu", why,
              w->state.offset, w->state.processed_total);
        return 0;
    }

    /* 目录可能被删：重建一次再试（保留原有的二次尝试） */
    wu_dir_name(w->state_path, dir, sizeof(dir));
    if (wu_mkdir_p(dir) == 0) {
        char err2[192];
        err2[0] = '\0';
        if (t6b_state_save(&w->state, w->state_path, err2, sizeof(err2)) == 0) {
            w->st.state_saves++;
            w->pending_advances = 0;
            logf_(&w->cfg, "state saved (%s) after dir recreate, offset=%lld", why,
                  w->state.offset);
            return 0;
        }
        snprintf(err, sizeof(err), "%s", err2);
    }

    w->st.state_errors++;
    w->st.state_persist_failed = 1;
    snprintf(w->st.state, sizeof(w->st.state), "error");
    t6b_status_note_error(&w->st, "state save failed (%s): %s", why, err);
    always("state save failed (%s): %s -> stop consuming, retrying", why, err);
    return -1;
}

/* 落盘失败后的重试：期间不读任何事件；超过 state_fail_exit_ms 就放弃并返回 -1 */
static int state_persist_recover(t6b_worker *w)
{
    long long deadline = wu_now_ms() + w->cfg.state_fail_exit_ms;
    long long backoff = w->cfg.state_retry_ms;

    for (;;) {
        long long left;

        publish_status(w, "error");
        if (g_stop) return -1;
        if (wu_now_ms() >= deadline) break;
        (void)wu_sleep_ms(backoff);
        if (backoff < 1000) backoff *= 2;
        if (backoff > 1000) backoff = 1000;

        /* 重试保存；成功则清掉错误标记，恢复正常运行 */
        if (state_save(w, "retry") == 0) {
            w->st.state_persist_failed = 0;
            snprintf(w->st.state, sizeof(w->st.state), "running");
            always("state save recovered; resuming consumption at offset=%lld", w->rd.off);
            return 0;
        }
        left = deadline - wu_now_ms();
        (void)left;
    }
    return -1;
}

/* ---------------- 状态文件 ---------------- */

static void publish_status(t6b_worker *w, const char *state)
{
    char err[192];
    long long size = -1;

    wu_time_str(w->st.updated_at, sizeof(w->st.updated_at));
    w->st.updated_at_ms = wu_wall_ms();
    if (state != NULL) snprintf(w->st.state, sizeof(w->st.state), "%s", state);

    w->st.offset = w->rd.off;
    w->st.dev = w->rd.saved_dev;
    w->st.ino = w->rd.saved_ino;
    w->st.prefix_hash = t6b_reader_prefix_hash(&w->rd);
    w->st.prefix_hash_valid = t6b_reader_hash_valid(&w->rd);
    w->st.invalid_lines = w->rd.invalid_skips;
    w->st.oversize_lines = w->rd.oversize_skips;
    w->st.io_errors = w->rd.io_errors;
    w->st.truncations = w->rd.truncations;
    w->st.replacements = w->rd.replacements;
    w->st.identity_resets = w->rd.identity_resets;
    w->st.legacy_rescans = w->rd.legacy_rescans;
    w->st.mock_calls = w->mock.calls;
    w->st.gaps = w->gaps.gaps;
    w->st.gap_missing_total = w->gaps.missing_total;
    w->st.seq_resets = w->gaps.resets;
    w->st.seq_unknown_start = w->gaps.unknown_start;
    w->st.last_gap_from = w->gaps.last_gap_from;
    w->st.last_gap_to = w->gaps.last_gap_to;
    w->st.provider_stuck = w->pend_stuck;
    w->st.stuck_attempts = (unsigned long long)w->pend_attempts;
    if (w->have_pend)
        snprintf(w->st.pending_event_id, sizeof(w->st.pending_event_id), "%s", w->pend.event_id);
    else
        w->st.pending_event_id[0] = '\0';
    w->st.file_size = (t6b_reader_stat(&w->rd, &size) == 0) ? size : -1;

    /* T7-01：上下文观测（只放条数与计数，绝不含消息正文） */
    w->st.context_enabled = w->cv.cfg.enabled;
    w->st.context_max_messages = w->cv.cfg.max_messages;
    w->st.context_messages = w->cv.count;
    w->st.context_turns = cv_turn_count(&w->cv);
    w->st.context_saves = w->cv.saves;
    w->st.context_save_errors = w->cv.save_errors;
    w->st.context_evicted = w->cv.evicted_messages;
    w->st.context_load_state = w->cv.last_load_state;

    /* T7-02：回声过滤观测（只有计数与短枚举，绝不含事件正文） */
    w->st.echo_enabled = w->ef.cfg.enabled;
    w->st.echo_no_command = w->ef.cfg.drop_nocmd;
    w->st.echo_seen = w->ef.seen;
    w->st.echo_dropped_echo = w->ef.dropped_echo;
    w->st.echo_dropped_nocmd = w->ef.dropped_nocmd;
    w->st.echo_kept = w->ef.kept;
    w->st.echo_kept_in_window = w->ef.kept_in_window;
    w->st.echo_window_hits = w->ef.window_hits;
    w->st.echo_state_errors = w->ef.state_errors;
    snprintf(w->st.echo_last_reason, sizeof(w->st.echo_last_reason), "%s",
             ef_reason_name(w->ef.last_reason));
    snprintf(w->st.echo_last_detail, sizeof(w->st.echo_last_detail), "%s",
             w->ef.last_reason_text);
    snprintf(w->st.echo_state_file, sizeof(w->st.echo_state_file), "%s", w->ef.state_path);

    /* T7-04：路由 / 暂存门 / 会话（只放计数与短标签，不含用户正文） */
    w->st.route_enabled = w->cfg.route_native;
    w->st.route_intents = w->cfg.route_intents;
    w->st.gate_enabled = w->ug.cfg.enabled;
    w->st.gate_debounce_ms = w->ug.cfg.debounce_ms;
    w->st.gate_max_hold_ms = w->ug.cfg.max_hold_ms;
    w->st.gate_cross_session = w->ug.cfg.cross_session;
    w->st.gate_seen = w->ug.seen;
    w->st.gate_held = w->ug.held;
    w->st.gate_released = w->ug.released;
    w->st.gate_merged = w->ug.merged;
    w->st.gate_cross_merged = w->ug.cross_merged;
    w->st.gate_dropped_dup = w->ug.dropped_dup;
    w->st.gate_restored = w->ug.restored;
    w->st.route_dup_same_event = w->dedup.n_same_event;
    w->st.route_dup_same_report = w->dedup.n_same_report;
    w->st.route_same_text_new = w->dedup.n_same_text_new_event;
    if (w->ug.last_detail[0] != '\0') {
        snprintf(w->st.gate_last_detail, sizeof(w->st.gate_last_detail), "%s",
                 w->ug.last_detail);
    }
    w->st.session_enabled = w->cs.cfg.enabled;
    w->st.session_timeout_ms = w->cs.cfg.timeout_ms;
    snprintf(w->st.session_state, sizeof(w->st.session_state), "%s",
             cs_state_name(w->cs.state));
    w->st.session_turns = w->cs.turns;
    w->st.session_followups = w->cs.followups;
    w->st.session_opened = w->cs.opened;
    w->st.session_closed = w->cs.closed_by_timeout;
    snprintf(w->st.session_detail, sizeof(w->st.session_detail), "%s", w->cs.last_detail);

    /* T8-13：会话控制中心观测（真实事件驱动的生命周期） */
    w->st.sc_enabled = w->sc.cfg.enabled;
    snprintf(w->st.sc_state, sizeof(w->st.sc_state), "%s", sc_state_name(w->sc.state));
    snprintf(w->st.sc_session, sizeof(w->st.sc_session), "%s", w->sc.session);
    snprintf(w->st.sc_request, sizeof(w->st.sc_request), "%s", w->sc.request);
    w->st.sc_request_active = w->sc.request_active;
    w->st.sc_last_wake_ms = w->sc.last_wake_ms;          /* 唤醒事件未接入前恒 0 */
    w->st.sc_last_final_ms = w->sc.last_final_ms;
    snprintf(w->st.sc_last_final_event, sizeof(w->st.sc_last_final_event), "%s",
             w->sc.last_final_event);
    snprintf(w->st.sc_last_transition, sizeof(w->st.sc_last_transition), "%s",
             w->sc.last_transition);
    w->st.sc_transitions = w->sc.transitions;
    w->st.sc_opens = w->sc.opens;
    w->st.sc_stale_callbacks = w->sc.stale_callbacks;
    w->st.sc_duplicate_events = w->sc.duplicate_events;
    w->st.sc_timeouts = w->sc.timeouts;
    w->st.sc_interrupts = w->sc.interrupts;
    w->st.sc_closes = w->sc.closes;
    /* T8-15：连续对话（对话/轮次/续听窗口/上下文有效性）与 tap 观察值 */
    w->st.sc_round = w->sc.round;
    w->st.sc_max_round_seen = w->sc.max_round_seen;
    w->st.sc_relisten_armed = sc_is_relisten_armed(&w->sc);
    w->st.sc_ctx_valid = w->sc.ctx_valid;
    w->st.sc_device_listening = w->sc.device_listening;
    w->st.sc_followup_rounds = w->sc.followup_rounds;
    w->st.sc_rounds_total = w->sc.rounds_total;
    w->st.sc_session_ends = w->sc.session_ends;
    w->st.sc_round_cap_hits = w->sc.round_cap_hits;
    w->st.sc_wake_events = w->sc.wake_events;
    w->st.sc_talk_stops = w->sc.talk_stops;
    w->st.sc_listen_starts = w->sc.listen_starts;
    w->st.sc_exit_talks = w->sc.exit_talks;
    w->st.sc_continuous = w->sc.cfg.continuous;
    w->st.sc_relisten_ms = (int)(w->sc.cfg.relisten_ms > 0 ? w->sc.cfg.relisten_ms
                                                           : w->sc.cfg.followup_timeout_ms);
    w->st.sc_max_rounds = w->sc.cfg.max_rounds;
    snprintf(w->st.sc_end_reason, sizeof(w->st.sc_end_reason), "%s", w->sc.end_reason);
    w->st.tap_enabled = w->cfg.factory_talk_tap;
    snprintf(w->st.tap_file, sizeof(w->st.tap_file), "%s", w->tap_path);
    w->st.tap_lines = w->tap.lines;
    w->st.tap_recognized = w->tap.recognized;
    w->st.tap_wakes = w->tap.wakes;
    w->st.tap_listen_starts = w->tap.listen_starts;
    w->st.tap_talk_stops = w->tap.talk_stops;
    w->st.tap_listen_stops = w->tap.listen_stops;
    w->st.tap_ignored = w->tap.ignored;
    w->st.tap_malformed = w->tap.malformed;
    w->st.tap_resets = w->tap.resets;
    w->st.tap_exit_talks = w->tap.exit_talks;
    snprintf(w->st.tap_last_session_str, sizeof(w->st.tap_last_session_str), "%s",
             w->tap.last_session);

    /* T8-14.1：技能调度观测（只放计数与短标签，绝不含用户正文/参数） */
    w->st.sk_enabled = w->cfg.skill_dispatch;
    w->st.sk_calls = w->sk.calls;
    w->st.sk_ok = w->sk.ok;
    w->st.sk_fail = w->sk.fail;
    w->st.sk_noimpl = w->sk.noimpl;
    w->st.sk_device_enabled = w->cfg.skill_device_status;
    w->st.sk_alarm_enabled = w->cfg.skill_alarm_enabled;   /* T9-16 */

    /* Provider 观测：真实 Provider 才有 http/latency/resp_bytes；
     * 这些字段只放数字与短枚举，绝不含 key / 用户文本 / 上游正文。 */
    w->st.provider_mock = (w->prov_deepseek || w->prov_models) ? 0 : 1;
    if (w->prov_deepseek) {
        w->st.last_http_status = w->ds.last_http_status;
        w->st.last_curl_code = w->ds.last_curl_code;
        w->st.last_provider_latency_ms = w->ds.last_latency_ms;
        w->st.last_resp_bytes = w->ds.last_resp_bytes;
        snprintf(w->st.last_error_class, sizeof(w->st.last_error_class), "%s",
                 w->ds.last_class);
    } else if (w->prov_models) {
        /* T9-08C：统一模型入口的观测（多厂商里同一个字段，厂商差异在 last_error_class 里） */
        w->st.last_http_status = w->mp.last_http;
        w->st.last_curl_code = 0;
        w->st.last_provider_latency_ms = w->mp.last_latency_ms;
        w->st.last_resp_bytes = w->mp.last_resp_bytes;
        snprintf(w->st.last_error_class, sizeof(w->st.last_error_class), "%s",
                 w->mp.last_class);
    } else {
        w->st.last_http_status = 0;
        w->st.last_curl_code = 0;
        w->st.last_provider_latency_ms = 0;
        w->st.last_resp_bytes = 0;
        w->st.last_error_class[0] = '\0';
    }

    err[0] = '\0';
    if (t6b_status_write(&w->st, w->status_path, err, sizeof(err)) != 0) {
        w->st.state_errors++;
        fprintf(stdout, "[aiw] status write failed: %s\n", err);
        fflush(stdout);
    }
    w->last_status_ms = wu_now_ms();
}

/* ---------------- seq 缺口判定 ---------------- */

static void gap_report(t6b_worker *w, const t6b_event *ev)
{
    unsigned long from = 0, to = 0, missing = 0;
    t6b_gap_event ge = t6b_gap_observe(&w->gaps, ev->pid, ev->seq, &from, &to, &missing);

    switch (ge) {
    case T6B_GAP_LOSS:
        w->st.last_gap_from = from;
        w->st.last_gap_to = to;
        /* 只记录，不补造、不推测内容：缺口就是缺口 */
        always("seq gap pid=%lld missing=%lu range=[%lu,%lu] (recorded, NOT fabricated)",
               ev->pid, missing, from, to);
        break;
    case T6B_GAP_RESET:
        logf_(&w->cfg, "seq reset pid=%lld -> %lu (bridge restart, not a loss)", ev->pid, ev->seq);
        break;
    case T6B_GAP_SEGMENT_START_HIGH:
        logf_(&w->cfg, "new pid segment pid=%lld starts at seq=%lu (no baseline, not counted as gap)",
              ev->pid, ev->seq);
        break;
    default:
        break;
    }
}

/* ---- T7-06-R1：死信（dead letter） -------------------------------------
 * 现场教训：Provider 一直 503 时，pend 事件被"永远保留"，整条流水线（包括本地指令的
 * 路由标记）全被堵死 —— 用户看到的就是"叫得醒、什么都不回答"。
 * 现在：超过 provider_retry_max + T6B_DEAD_LETTER_EXTRA 次仍然失败 → 写一条死信、
 * 提交偏移（等于跳过这一条事件），流水线继续。事件本身不丢在日志里，落在死信文件里。 */
#define T6B_DEAD_LETTER_EXTRA 3

static int commit_event(t6b_worker *w);

/*
 * 死信（dead letter）：把"已经放弃的事件"落成一行 JSON Lines，然后提交偏移跳过它。
 *
 * 历史：T7-06-R1 把整行引号换成单引号（不是合法 JSON）；T7-06-R2 把序列化与落盘
 * 抽到 dead_letter.c 并用严格转义重写；T7-08 补了墙钟、无上限尾部修复、文件级互斥、
 * close 语义。T7-09 补最后一个洞：**回滚失败不能伪装成"普通可重试失败"**。
 *
 * 三档返回（来自 dead_letter.c）在这里的分工：
 *   T6B_DL_OK         -> 记录已持久化 -> commit_event() -> 返回 0（跳过该事件）
 *   T6B_DL_E_IO       -> 没写进去且已确认回滚 -> 返回 -1（保持 pending，按原策略重试，安全）
 *   T6B_DL_E_ROLLBACK -> 写失败且回滚没确认 -> 落故障标记 -> 返回 -5（进持久化故障状态，
 *                        不再追加、不推进 offset、不静默跳过）
 *
 * 故障标记文件（dead_letter.fault.json）的作用是**跨重启**也拒绝重复追加：
 * 只要它记着同一个 event_id，下次启动读到这条事件时也不会再写一遍。
 * 处理完现场必须由人删掉该文件（文档里写清楚，绝不自动删）。
 */
static void dl_fault_marker_path(const t6b_worker *w, char *out, size_t cap)
{
    snprintf(out, cap, "%s/dead_letter.fault.json",
             (w->cfg.state_dir[0] != '\0') ? w->cfg.state_dir : T6B_STATE_DIR_DEFAULT);
}

/* ---- T7-10：故障标记必须"要么确定写下，要么明确报错" -------------------------
 * T7-09 留下的两个洞：
 *   1) 标记写入是 void 函数，write/fsync/close/rename 四步的失败全被 (void) 吞掉 ——
 *      "跨重启保护"可能根本不存在，而状态文件看起来一切正常；
 *   2) 读标记失败被当成"标记不存在" —— 把"读不出来"当成"没问题"，重启后可能对同一个
 *      尾部状态不确定的死信文件再追加一次，把不确定变成确定的损坏。
 *
 * 现在只允许两种结论：确定的"有/没有"，或者"不知道"。不知道一律按故障处理：
 * 不追加、不推进 offset、进 dead_letter_failed，等人工处理（绝不自动删标记）。
 */
#define T6B_MARKER_ABSENT   0      /* 明确没有标记 */
#define T6B_MARKER_MATCH    1      /* 存在、可读、记的正是当前 event_id */
#define T6B_MARKER_UNKNOWN (-1)    /* 存在但读不出/内容异常/无法确认 -> 当故障 */

#define T6B_MARKER_STAGE_NONE   0
#define T6B_MARKER_STAGE_OPEN   1
#define T6B_MARKER_STAGE_WRITE  2
#define T6B_MARKER_STAGE_FSYNC  3
#define T6B_MARKER_STAGE_CLOSE  4
#define T6B_MARKER_STAGE_RENAME 5

/* 状态文件里回报"跨重启保护到底有没有建立" */
#define T6B_MARKER_STATE_NONE         0   /* 本轮未涉及标记 */
#define T6B_MARKER_STATE_WRITTEN      1   /* 标记已完整落盘：保护已建立 */
#define T6B_MARKER_STATE_WRITE_FAILED 2   /* 标记没写成功：保护未建立（进程内闩锁仍有效） */
#define T6B_MARKER_STATE_UNREADABLE   3   /* 标记存在但无法确认：按故障处理 */
#define T6B_MARKER_STATE_PRESENT      4   /* 标记存在且匹配：拒绝追加 */

typedef struct t6b_marker_out {
    int       stage;        /* T6B_MARKER_STAGE_* */
    int       io_errno;     /* 平台未提供时为 0 */
    long long len;          /* 标记文件长度；stat 失败为 -1 */
} t6b_marker_out;

static const char *dl_marker_stage_name(int stage)
{
    switch (stage) {
    case T6B_MARKER_STAGE_OPEN:   return "open";
    case T6B_MARKER_STAGE_WRITE:  return "write";
    case T6B_MARKER_STAGE_FSYNC:  return "fsync";
    case T6B_MARKER_STAGE_CLOSE:  return "close";
    case T6B_MARKER_STAGE_RENAME: return "rename";
    default:                      return "none";
    }
}

/*
 * 读故障标记，三态返回：
 *    0 = 明确不存在（stat 报 ENOENT）
 *    1 = 存在且匹配当前 event_id
 *   -1 = 存在但读不出来 / 空文件 / 内容异常 / 读不全 / stat 失败原因不明
 * 只有"确实不存在"才允许 0；任何无法确认的情况都必须 -1（不许当成没标记）。
 */
static int dl_marker_probe(const t6b_worker *w, t6b_marker_out *mo)
{
    char path[T6B_PATH_MAX];
    char buf[1024];
    char needle[T6B_ID_MAX + 32];
    size_t len = 0;
    long long sz;
    int err;

    if (mo != NULL) { mo->stage = T6B_MARKER_STAGE_NONE; mo->io_errno = 0; mo->len = 0; }
    dl_fault_marker_path(w, path, sizeof(path));

    errno = 0;
    sz = wu_file_size(path);
    err = errno;
    if (mo != NULL) mo->len = sz;
    if (sz < 0) {
        /* 只有"确实不存在"才算没有标记；其它 stat 失败原因不明，一律不能当成不存在 */
        if (err == 0 || err == ENOENT) return T6B_MARKER_ABSENT;
        if (mo != NULL) { mo->stage = T6B_MARKER_STAGE_OPEN; mo->io_errno = err; }
        return T6B_MARKER_UNKNOWN;
    }

    errno = 0;
    if (wu_read_file(path, buf, sizeof(buf), &len) != 0) {
        /* 存在但读不出来（权限 / 是目录 / IO 错误）：不知道内容 = 故障 */
        if (mo != NULL) { mo->stage = T6B_MARKER_STAGE_OPEN; mo->io_errno = errno; }
        return T6B_MARKER_UNKNOWN;
    }
    if (len == 0) return T6B_MARKER_UNKNOWN;              /* 存在但是空文件：内容异常 */
    if ((long long)len < sz) return T6B_MARKER_UNKNOWN;   /* 太大读不全：无法确认 */

    /* event_id 的字符集由 reader 限定为 [A-Za-z0-9._:-]，直接按原样匹配是安全的 */
    snprintf(needle, sizeof(needle), "\"event_id\":\"%s\"", w->pend.event_id);
    if (strstr(buf, needle) != NULL) return T6B_MARKER_MATCH;
    /* 能读、但连 event_id 字段都没有：不是我们写的标记，内容异常 */
    if (strstr(buf, "\"event_id\":\"") == NULL) return T6B_MARKER_UNKNOWN;
    /* 格式正常、记的是别的事件：对当前事件"明确不阻塞" */
    return T6B_MARKER_ABSENT;
}

/*
 * 写持久化故障标记：先写 .tmp 再 rename，读到的永远是完整内容。
 * 返回 0  = write/fsync/close/rename 四步全成功，跨重启保护已建立；
 * 返回 -1 = 某一步失败，mo 里带失败步骤与 errno；调用方必须按"保护未建立"上报，
 *           绝不能假装标记已经成功。
 * close 失败时不做 rename：数据虽然很可能已经 fsync 到盘，但我们不去声称这一点。
 */
static int dl_fault_marker_write(t6b_worker *w, const char *dl_path,
                                 const t6b_dl_out *o, t6b_marker_out *mo)
{
    char path[T6B_PATH_MAX];
    char tmp[T6B_PATH_MAX + 8];
    char body[1024];
    int fd;
    int n;
    int err;

    if (mo != NULL) { mo->stage = T6B_MARKER_STAGE_NONE; mo->io_errno = 0; mo->len = 0; }
    dl_fault_marker_path(w, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    n = snprintf(body, sizeof(body),
                 "{\"ts\":%lld,\"event_id\":\"%s\",\"seq\":%lu,\"attempts\":%d,"
                 "\"dead_letter_file\":\"%s\","
                 "\"io_stage\":%d,\"io_errno\":%d,"
                 "\"rollback_stage\":%d,\"rollback_errno\":%d,"
                 "\"pre_len\":%lld,\"cur_len\":%lld,\"cur_len_valid\":%d}\n",
                 wu_wall_ms(), w->pend.event_id, w->pend.seq, w->pend_attempts,
                 dl_path, o->io_stage, o->io_errno,
                 o->rollback_stage, o->rollback_errno,
                 o->pre_len, o->cur_len, o->cur_len_valid);
    if (n <= 0 || (size_t)n >= sizeof(body)) {
        if (mo != NULL) { mo->stage = T6B_MARKER_STAGE_WRITE; mo->io_errno = EINVAL; }
        return -1;
    }

    errno = 0;
    fd = wu_open_wo(tmp);
    if (fd < 0) {
        err = errno;
        if (mo != NULL) { mo->stage = T6B_MARKER_STAGE_OPEN; mo->io_errno = err; }
        return -1;
    }
    errno = 0;
    if (wu_write_all(fd, body, (size_t)n) != 0) {
        err = errno;
        (void)wu_close(fd);
        (void)wu_unlink(tmp);
        if (mo != NULL) { mo->stage = T6B_MARKER_STAGE_WRITE; mo->io_errno = err; }
        return -1;
    }
    errno = 0;
    if (wu_fsync(fd) != 0) {
        err = errno;
        (void)wu_close(fd);
        (void)wu_unlink(tmp);
        if (mo != NULL) { mo->stage = T6B_MARKER_STAGE_FSYNC; mo->io_errno = err; }
        return -1;
    }
    errno = 0;
    if (wu_close(fd) != 0) {
        err = errno;
        (void)wu_unlink(tmp);
        if (mo != NULL) { mo->stage = T6B_MARKER_STAGE_CLOSE; mo->io_errno = err; }
        return -1;
    }
    errno = 0;
    if (wu_rename_replace(tmp, path) != 0) {
        err = errno;
        (void)wu_unlink(tmp);
        if (mo != NULL) { mo->stage = T6B_MARKER_STAGE_RENAME; mo->io_errno = err; }
        return -1;
    }
    if (mo != NULL) { mo->stage = T6B_MARKER_STAGE_NONE; mo->io_errno = 0; mo->len = (long long)n; }
    return 0;
}

static int dead_letter_event(t6b_worker *w)
{
    char path[T6B_PATH_MAX];
    char line[T6B_DL_LINE_MAX];
    t6b_dl_rec rec;
    t6b_dl_out dl;
    t6b_marker_out mk;
    size_t n;
    int mrc;
    int rc;

    snprintf(path, sizeof(path), "%s/dead_letter.jsonl",
             (w->cfg.state_dir[0] != '\0') ? w->cfg.state_dir : T6B_STATE_DIR_DEFAULT);

    /* T7-10：先三态判断故障标记。只有"明确不存在"才允许继续追加；
     * "存在且匹配"拒绝追加；"存在但无法确认"同样拒绝（读失败 ≠ 没有标记）。 */
    memset(&mk, 0, sizeof(mk));
    mrc = dl_marker_probe(w, &mk);
    if (mrc != T6B_MARKER_ABSENT) {
        snprintf(w->st.dl_event_id, sizeof(w->st.dl_event_id), "%s", w->pend.event_id);
        w->st.dead_letter_failed = 1;
        w->st.dl_marker_stage = mk.stage;
        w->st.dl_marker_errno = mk.io_errno;
        snprintf(w->st.state, sizeof(w->st.state), "dead_letter_failed");
        if (mrc == T6B_MARKER_MATCH) {
            w->st.dl_marker_state = T6B_MARKER_STATE_PRESENT;
            always("dead-letter: refusing to append event %s again: unresolved fault marker "
                   "(%s/dead_letter.fault.json) from a previous rollback failure",
                   w->pend.event_id, (w->cfg.state_dir[0] != '\0') ? w->cfg.state_dir : T6B_STATE_DIR_DEFAULT);
        } else {
            w->st.dl_marker_state = T6B_MARKER_STATE_UNREADABLE;
            t6b_status_note_error(&w->st,
                                  "dead-letter fault marker exists but cannot be confirmed "
                                  "(stage=%s errno=%d len=%lld)",
                                  dl_marker_stage_name(mk.stage), mk.io_errno, mk.len);
            always("dead-letter: fault marker exists but CANNOT BE CONFIRMED "
                   "(stage=%s errno=%d len=%lld) -> treated as a fault: append refused, "
                   "offset NOT advanced, event %s stays pending; repair or remove the marker "
                   "by hand (it is never deleted automatically)",
                   dl_marker_stage_name(mk.stage), mk.io_errno, mk.len, w->pend.event_id);
        }
        return -5;
    }

    memset(&rec, 0, sizeof(rec));
    rec.ts_ms = wu_wall_ms();                 /* T7-08：墙钟（Epoch ms），不是 CLOCK_MONOTONIC */
    rec.event_id = w->pend.event_id;
    rec.event_id_len = strlen(w->pend.event_id);
    rec.seq = w->pend.seq;
    rec.attempts = w->pend_attempts;
    rec.error_class = w->ds.last_class;
    rec.error_class_len = strlen(w->ds.last_class);
    rec.error_bytes = (int)strlen(w->pend_error);

    n = t6b_dl_format(line, sizeof(line), &rec);
    if (n == 0) {
        /* 格式化放不下：宁可不落盘也不写坏行（不推进 offset，继续重试） */
        always("dead-letter: record for event %s does not fit in %d bytes; stays pending",
               w->pend.event_id, (int)sizeof(line));
        return -1;
    }

    memset(&dl, 0, sizeof(dl));
    rc = t6b_dl_append(path, line, n, &dl);

    if (rc == T6B_DL_E_ROLLBACK) {
        /* 文件尾部状态不确定：写故障标记（供重启后与人工处理），绝不重试追加 */
        w->dl_out = dl;
        snprintf(w->st.state, sizeof(w->st.state), "dead_letter_failed");
        w->st.dead_letter_failed = 1;
        snprintf(w->st.dl_event_id, sizeof(w->st.dl_event_id), "%s", w->pend.event_id);
        w->st.dl_io_stage = dl.io_stage;
        w->st.dl_io_errno = dl.io_errno;
        w->st.dl_rollback_stage = dl.rollback_stage;
        w->st.dl_rollback_errno = dl.rollback_errno;
        w->st.dl_pre_len = dl.pre_len;
        w->st.dl_cur_len = dl.cur_len;
        w->st.dl_cur_len_valid = dl.cur_len_valid;
        t6b_status_note_error(&w->st,
                              "dead-letter rollback failed: io_stage=%d io_errno=%d "
                              "rollback_stage=%d rollback_errno=%d pre_len=%lld cur_len=%lld",
                              dl.io_stage, dl.io_errno, dl.rollback_stage, dl.rollback_errno,
                              dl.pre_len, dl.cur_len);
        always("dead-letter: ROLLBACK FAILED for event %s (seq=%lu attempts=%d) "
               "io_stage=%d io_errno=%d rollback_stage=%d rollback_errno=%d "
               "file=%s pre_len=%lld cur_len=%lld(cur_len_valid=%d) "
               "-> persistent fault state; offset NOT advanced, append NOT retried",
               w->pend.event_id, w->pend.seq, w->pend_attempts,
               dl.io_stage, dl.io_errno, dl.rollback_stage, dl.rollback_errno,
               path, dl.pre_len, dl.cur_len, dl.cur_len_valid);
        if (dl_fault_marker_write(w, path, &dl, &mk) == 0) {
            w->st.dl_marker_state = T6B_MARKER_STATE_WRITTEN;
            always("dead-letter: fault marker written for event %s at %s "
                   "-> cross-restart protection ARMED (a restart will refuse to append it again)",
                   w->pend.event_id,
                   (w->cfg.state_dir[0] != '\0') ? w->cfg.state_dir : T6B_STATE_DIR_DEFAULT);
        } else {
            /* T7-10：写不进去就明说 —— 进程内闩锁仍然有效，但跨重启保护没建立 */
            w->st.dl_marker_state = T6B_MARKER_STATE_WRITE_FAILED;
            w->st.dl_marker_stage = mk.stage;
            w->st.dl_marker_errno = mk.io_errno;
            t6b_status_note_error(&w->st,
                                  "dead-letter fault marker write failed (stage=%s errno=%d): "
                                  "cross-restart protection NOT established",
                                  dl_marker_stage_name(mk.stage), mk.io_errno);
            always("dead-letter: FAULT MARKER WRITE FAILED for event %s (stage=%s errno=%d path=%s) "
                   "-> cross-restart protection NOT established. This process stays latched "
                   "(no further append, no offset advance); a restart would lose the guard, so "
                   "create/repair the marker by hand before restarting",
                   w->pend.event_id, dl_marker_stage_name(mk.stage), mk.io_errno,
                   (w->cfg.state_dir[0] != '\0') ? w->cfg.state_dir : T6B_STATE_DIR_DEFAULT);
        }
        return -5;
    }

    if (rc != T6B_DL_OK) {
        /* 已确认回滚（或根本没写进去）：可以安全重试同一条事件 */
        w->dl_out = dl;
        always("dead-letter: append(%s) failed io_stage=%d errno=%d; event %s stays pending "
               "(rolled back to pre_len=%lld, offset NOT advanced)",
               path, dl.io_stage, dl.io_errno, w->pend.event_id, dl.pre_len);
        return -1;
    }

    if (dl.repaired_bytes > 0)
        always("dead-letter: repaired %lld trailing byte(s) of an incomplete record in %s",
               dl.repaired_bytes, path);
    if (dl.close_failed)
        always("dead-letter: record for event %s is durable (fsync ok) but close() failed errno=%d; "
               "NOT retried (offset advances)",
               w->pend.event_id, dl.close_errno);

    if (commit_event(w) != 0) return -2;
    always("dead-letter: event %s skipped after %d attempts (%s); pipeline continues",
           w->pend.event_id, w->pend_attempts, w->ds.last_class);
    return 0;
}

#if defined(T6B_DL_TESTING) && defined(T6B_DL_TEST_ENV)
/*
 * T7-10 主机自检：故障标记可靠性（只在测试构建里存在，生产 ELF 无此符号）。
 * 用法：ai_worker.faultmodel.exe --marker-selftest <fixture_root>
 * 每个用例一个子目录，由测试脚本预先造好（含病理样本，例如把标记本身做成目录来模拟
 * "存在但读不出来"）。这里只做断言并打印，不创建目录、不碰设备。
 */
static int dl_mk_selftest(const char *root)
{
    static t6b_worker sw;
    static t6b_marker_out mk;
    static t6b_dl_out dl;
    static const struct { const char *dir; int expect; } probe_cases[] = {
        { "probe_absent",     T6B_MARKER_ABSENT  },
        { "probe_match",      T6B_MARKER_MATCH   },
        { "probe_foreign",    T6B_MARKER_ABSENT  },
        { "probe_unreadable", T6B_MARKER_UNKNOWN },
        { "probe_empty",      T6B_MARKER_UNKNOWN },
        { "probe_garbage",    T6B_MARKER_UNKNOWN }
    };
    static const struct { const char *dir; int stage; } write_cases[] = {
        { "write_ok",          T6B_MARKER_STAGE_NONE   },
        { "write_fail_open",   T6B_MARKER_STAGE_OPEN   },
        { "write_fail_rename", T6B_MARKER_STAGE_RENAME }
    };
    char path[T6B_PATH_MAX];
    int pass = 0;
    int failn = 0;
    int rc;
    int i;

    memset(&sw, 0, sizeof(sw));
    memset(&dl, 0, sizeof(dl));
    dl.io_stage = 2;              /* T6B_DL_STAGE_FSYNC */
    dl.io_errno = 5;
    dl.rollback_stage = 4;        /* T6B_DL_STAGE_TRUNC */
    dl.rollback_errno = 5;
    dl.pre_len = 99;
    dl.cur_len = 123;
    dl.cur_len_valid = 1;
    snprintf(sw.pend.event_id, sizeof(sw.pend.event_id), "%s", "e-mk");
    sw.pend.seq = 7;
    sw.pend_attempts = 4;

    printf("=== T7-10 fault marker selftest (root=%s) ===\n", root);

    /* [1] 读取三态 */
    for (i = 0; i < (int)(sizeof(probe_cases) / sizeof(probe_cases[0])); i++) {
        snprintf(sw.cfg.state_dir, sizeof(sw.cfg.state_dir), "%s/%s", root, probe_cases[i].dir);
        memset(&mk, 0, sizeof(mk));
        rc = dl_marker_probe(&sw, &mk);
        printf("[marker] probe %-16s -> %2d (expect %2d) stage=%s errno=%d len=%lld %s\n",
               probe_cases[i].dir, rc, probe_cases[i].expect,
               dl_marker_stage_name(mk.stage), mk.io_errno, mk.len,
               (rc == probe_cases[i].expect) ? "OK" : "MISMATCH");
        if (rc == probe_cases[i].expect) pass++; else failn++;
    }

    /* [2] 写入：成功必须能读回来（round trip），失败必须报出失败步骤且不留假标记 */
    for (i = 0; i < (int)(sizeof(write_cases) / sizeof(write_cases[0])); i++) {
        snprintf(sw.cfg.state_dir, sizeof(sw.cfg.state_dir), "%s/%s", root, write_cases[i].dir);
        memset(&mk, 0, sizeof(mk));
        rc = dl_fault_marker_write(&sw, "dead_letter.jsonl", &dl, &mk);
        printf("[marker] write %-16s -> %2d (expect %2d) stage=%s errno=%d len=%lld\n",
               write_cases[i].dir, rc, (write_cases[i].stage == T6B_MARKER_STAGE_NONE) ? 0 : -1,
               dl_marker_stage_name(mk.stage), mk.io_errno, mk.len);
        if (write_cases[i].stage == T6B_MARKER_STAGE_NONE) {
            int ok = (rc == 0);
            printf("[marker]   expect success/stage=none ... %s\n", ok ? "OK" : "MISMATCH");
            if (ok) pass++; else failn++;
            memset(&mk, 0, sizeof(mk));
            rc = dl_marker_probe(&sw, &mk);
            printf("[marker]   round-trip probe -> %d (expect %d, MATCH) ... %s\n",
                   rc, T6B_MARKER_MATCH, (rc == T6B_MARKER_MATCH) ? "OK" : "MISMATCH");
            if (rc == T6B_MARKER_MATCH) pass++; else failn++;
        } else {
            int ok = (rc == -1 && mk.stage == write_cases[i].stage);
            printf("[marker]   expect failure/stage=%s ... %s\n",
                   dl_marker_stage_name(write_cases[i].stage), ok ? "OK" : "MISMATCH");
            if (ok) pass++; else failn++;
            dl_fault_marker_path(&sw, path, sizeof(path));
            if (write_cases[i].stage == T6B_MARKER_STAGE_OPEN) {
                int absent = (wu_file_size(path) < 0);
                printf("[marker]   no fake marker file left ... %s\n", absent ? "OK" : "MISMATCH");
                if (absent) pass++; else failn++;
            }
        }
    }

    printf("RESULT: marker selftest pass=%d fail=%d\n", pass, failn);
    return (failn == 0) ? 0 : 1;
}
#endif

/* ---------------- 事件提交（Provider 成功之后） ---------------- */

/* 返回 0 = 已提交并落盘；
 *     -1 = 状态落盘失败（调用方必须停止消费，走 state_persist_recover）；
 *     -2 = 前缀指纹推进失败（读不回被跳过的字节）——致命，调用方必须退出（码 6）。 */
static int commit_event(t6b_worker *w)
{
    /* 先提交偏移与指纹：失败时计数不许前进（否则状态里会出现"处理了但没推进"的假象） */
    if (t6b_reader_commit(&w->rd) != 0) {
        w->st.io_errors++;
        snprintf(w->st.state, sizeof(w->st.state), "error");
        t6b_status_note_error(&w->st, "prefix hash update failed: %s", w->rd.last_error);
        always("prefix hash update failed (%s): offset NOT advanced; stopping consumption",
               w->rd.last_error);
        return -2;
    }
    w->pending_advances++;

    w->st.events_processed++;
    w->state.processed_total++;
    w->state.seq_last = w->pend.seq;
    snprintf(w->state.last_event_id, sizeof(w->state.last_event_id), "%s", w->pend.event_id);
    t6b_state_remember(&w->state, w->pend.event_id);

    w->st.last_seq = w->pend.seq;
    snprintf(w->st.last_event_id, sizeof(w->st.last_event_id), "%s", w->pend.event_id);
    wu_time_str(w->st.last_event_at, sizeof(w->st.last_event_at));
    w->last_activity_ms = wu_now_ms();

    if (w->pending_advances >= (w->cfg.state_sync_every > 0 ? w->cfg.state_sync_every : 1)) {
        return state_save(w, "sync");
    }
    return 0;
}

/* ---------------- 可选：把模型回答落盘（--reply-log） ---------------- */

/*
 * 默认关闭。开启后每次"已成功提交偏移"的回答追加一行 JSON 到该文件：
 *   {"event_id","seq","provider","model","http","latency_ms","reply_bytes","mock","text"}
 * 顺序刻意是"先提交偏移（durable），再写这一行"：
 *   - 崩溃可能丢掉最后一行回答，但绝不会把同一条事件处理两次；
 *   - 反过来（先写回答再提交）会产生重复回答。
 * 这一行只落在设备本地 0600 文件里；日志/状态文件一律不含回答正文。
 */
static void reply_log_append(t6b_worker *w, const t6b_reply *rep)
{
    static char line[2 * T6B_REPLY_TEXT_MAX + 512];
    static char esc[2 * T6B_REPLY_TEXT_MAX];
    int n;
    int fd;
    int text_ok;

    if (w->cfg.reply_log[0] == '\0' || rep == NULL) return;

    /* 回答必须是合法 UTF-8 才写正文（真实 Provider 已校验；Mock 的 argv 可能是任意字节）。
     * 不合法就只留长度与 text_valid=0：文件永远是可解析的 JSON。 */
    text_ok = (rep->text_bytes > 0 &&
               wu_utf8_validate(rep->text, (size_t)rep->text_bytes) == 0) ? 1 : 0;
    if (text_ok) wu_json_escape(esc, sizeof(esc), rep->text);
    else esc[0] = '\0';

    n = snprintf(line, sizeof(line),
                 "{\"event_id\":\"%s\",\"seq\":%lu,\"provider\":\"%s\",\"model\":\"%s\","
                 "\"http\":%d,\"latency_ms\":%lld,\"reply_bytes\":%d,\"mock\":%d,"
                 "\"text_valid\":%d,\"text\":\"%s\"}\n",
                 w->pend.event_id, w->pend.seq,
                 (w->prov.ops != NULL) ? w->prov.ops->name : "none",
                 w->prov_deepseek ? w->ds.cfg.model : "",
                 w->prov_deepseek ? w->ds.last_http_status : 0,
                 rep->latency_ms, rep->text_bytes, rep->mock, text_ok, esc);
    if (n <= 0 || (size_t)n >= sizeof(line)) {
        always("reply log line too long; reply for event %s not written", w->pend.event_id);
        return;
    }
    fd = wu_open_append(w->cfg.reply_log);
    if (fd < 0) {
        always("reply log open failed (%s); reply for event %s not written",
               w->cfg.reply_log, w->pend.event_id);
        return;
    }
    if (wu_write_all(fd, line, (size_t)n) != 0)
        always("reply log write failed (%s); reply for event %s may be incomplete",
               w->cfg.reply_log, w->pend.event_id);
    else
        (void)wu_fsync(fd);
    (void)wu_close(fd);
}

/* ---------------- T5-06D-P1：队列写入的故障注入开关 ----------------
 *
 * T6B_FAULT_TTSQ = create | write | fsync | rename | dirfsync
 *   create   打开 tmp 失败
 *   write    写 tmp 失败
 *   fsync    文件 fsync 失败
 *   rename   rename 到 queue 失败
 *   dirfsync 目录 fsync 失败（此时 queue/<id>.json 可能已经存在！）
 *
 * 和 consumer_state 的 T6B_FAULT_STATE 同一套路：只在这个进程里生效，
 * 不设置就完全走真实路径；测试靠它证明失败分支不会丢回答、也不会提交偏移。
 */
#define T6B_TTSQ_NONE     0
#define T6B_TTSQ_CREATE   1
#define T6B_TTSQ_WRITE    2
#define T6B_TTSQ_FSYNC    3
#define T6B_TTSQ_RENAME   4
#define T6B_TTSQ_DIRFSYNC 5

static int t6b_fault_ttsq(void)
{
    static int cached = -1;
    const char *v;

    if (cached >= 0) return cached;
    v = getenv("T6B_FAULT_TTSQ");
    cached = T6B_TTSQ_NONE;
    if (v == NULL || v[0] == '\0') return cached;
    if (strcmp(v, "create") == 0)         cached = T6B_TTSQ_CREATE;
    else if (strcmp(v, "write") == 0)     cached = T6B_TTSQ_WRITE;
    else if (strcmp(v, "fsync") == 0)     cached = T6B_TTSQ_FSYNC;
    else if (strcmp(v, "rename") == 0)    cached = T6B_TTSQ_RENAME;
    else if (strcmp(v, "dirfsync") == 0)  cached = T6B_TTSQ_DIRFSYNC;
    return cached;
}

/*
 * 检查幂等记录是否存在、是否为普通文件，以及所在目录是否已同步。
 *
 * 返回：
 *   1  普通文件存在，目录 fsync 成功；
 *   0  明确不存在（ENOENT / ENOTDIR）；
 *  -1  检查异常、非普通文件、符号链接或目录 fsync 失败。
 *
 * 注意：必须检查目录项本身，不能跟随符号链接。
 */
static int tts_existing_item_durable(const char *path, const char *dir,
                                     const char *stage, char *err, size_t errlen)
{
    struct stat st;

#ifdef _WIN32
    {
        DWORD attrs = GetFileAttributesA(path);

        if (attrs != INVALID_FILE_ATTRIBUTES) {
            if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
                if (err && errlen)
                    snprintf(err, errlen,
                             "existing %s item is a reparse point", stage);
                return -1;
            }
        }
    }

    if (stat(path, &st) != 0) {
        int saved_errno = errno;

        if (saved_errno == ENOENT || saved_errno == ENOTDIR)
            return 0;

        if (err && errlen)
            snprintf(err, errlen,
                     "cannot inspect existing %s item (errno=%d)",
                     stage, saved_errno);
        return -1;
    }
#else
    if (lstat(path, &st) != 0) {
        int saved_errno = errno;

        if (saved_errno == ENOENT || saved_errno == ENOTDIR)
            return 0;

        if (err && errlen)
            snprintf(err, errlen,
                     "cannot inspect existing %s item (errno=%d)",
                     stage, saved_errno);
        return -1;
    }
#endif

    if (!S_ISREG(st.st_mode)) {
        if (err && errlen)
            snprintf(err, errlen,
                     "existing %s item is not a regular file", stage);
        return -1;
    }

    if (t6b_fault_ttsq() == T6B_TTSQ_DIRFSYNC) {
        if (err && errlen)
            snprintf(err, errlen,
                     "injected dirfsync failure for %s", stage);
        return -1;
    }

    if (wu_fsync_dir(dir) != 0) {
        if (err && errlen)
            snprintf(err, errlen,
                     "directory fsync failed for %s", stage);
        return -1;
    }

    return 1;
}

/*
 * 把模型回答写入原厂 TTS 持久化队列。
 *
 * 返回：
 *   1 = 新条目已持久化入队；
 *   0 = 同 event_id 的条目已存在，且所在目录重新 fsync 成功（幂等命中）；
 *       *out_stage 记录命中的阶段（"queue"=排队待播 / "inflight"=正在播放 /
 *       "done"=已播完 / "failed"=已放弃），供会话控制中心区分等待语义
 *       （T8-13.2：只有 done/failed 才是"不会再有播放结束事件"，queue/inflight
 *       必须继续等待对应的播放状态）；
 *  -1 = 失败，调用方不得提交消费偏移。
 */
static int tts_enqueue(t6b_worker *w, const t6b_reply *rep, char *err, size_t errlen,
                       const char **out_stage)
{
    static char esc[2 * T6B_REPLY_TEXT_MAX + 64];
    static char body[2 * T6B_REPLY_TEXT_MAX + 256];

    char dir_queue[T6B_PATH_MAX], dir_inflight[T6B_PATH_MAX];
    char dir_done[T6B_PATH_MAX], dir_failed[T6B_PATH_MAX], dir_tmp[T6B_PATH_MAX];
    char path_item[T6B_PATH_MAX], path_tmp[T6B_PATH_MAX], path_done[T6B_PATH_MAX];
    char path_inflight[T6B_PATH_MAX], path_failed[T6B_PATH_MAX];

    const char *eid;
    const char *found_stage = NULL;
    int n, fd, found = 0, rc;
    long long t0 = wu_wall_ms();

    if (err && errlen) err[0] = '\0';
    if (w->cfg.tts_queue[0] == '\0' || rep == NULL) return 0;

    eid = w->pend.event_id;
    if (eid[0] == '\0' || strlen(eid) > T6B_TTS_ID_MAX) {
        if (err && errlen) snprintf(err, errlen, "event_id invalid");
        return -1;
    }

    for (n = 0; eid[n] != '\0'; n++) {
        char c = eid[n];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        if (!ok) {
            if (err && errlen) snprintf(err, errlen, "event_id has unsafe chars");
            return -1;
        }
    }

    if (rep->text_bytes <= 0 || rep->text_bytes > T6B_REPLY_TEXT_MAX) {
        if (err && errlen)
            snprintf(err, errlen, "reply size out of range (%d)", rep->text_bytes);
        return -1;
    }

    if (wu_utf8_validate(rep->text, (size_t)rep->text_bytes) != 0) {
        if (err && errlen) snprintf(err, errlen, "reply is not valid UTF-8");
        return -1;
    }

    snprintf(dir_queue, sizeof(dir_queue), "%s/queue", w->cfg.tts_queue);
    snprintf(dir_inflight, sizeof(dir_inflight), "%s/inflight", w->cfg.tts_queue);
    snprintf(dir_done, sizeof(dir_done), "%s/done", w->cfg.tts_queue);
    snprintf(dir_failed, sizeof(dir_failed), "%s/failed", w->cfg.tts_queue);
    snprintf(dir_tmp, sizeof(dir_tmp), "%s/tmp", w->cfg.tts_queue);

    if (wu_mkdir_p(w->cfg.tts_queue) != 0 ||
        wu_mkdir_p(dir_queue) != 0 ||
        wu_mkdir_p(dir_inflight) != 0 ||
        wu_mkdir_p(dir_done) != 0 ||
        wu_mkdir_p(dir_failed) != 0 ||
        wu_mkdir_p(dir_tmp) != 0) {
        if (err && errlen)
            snprintf(err, errlen, "cannot create TTS queue directories");
        return -1;
    }

    snprintf(path_item, sizeof(path_item), "%s/%s.json", dir_queue, eid);
    snprintf(path_tmp, sizeof(path_tmp), "%s/%s.json.tmp", dir_tmp, eid);
    snprintf(path_done, sizeof(path_done), "%s/%s.ok", dir_done, eid);
    snprintf(path_inflight, sizeof(path_inflight), "%s/%s.json", dir_inflight, eid);
    snprintf(path_failed, sizeof(path_failed), "%s/%s.json", dir_failed, eid);

    /*
     * 幂等检查：四个阶段逐一检查。
     * 任何一个阶段存在，都必须同步它自己的目录。
     * 多阶段同时存在属于状态异常，拒绝静默成功。
     */
    rc = tts_existing_item_durable(path_item, dir_queue, "queue", err, errlen);
    if (rc < 0) return -1;
    if (rc > 0) { found++; found_stage = "queue"; }

    rc = tts_existing_item_durable(path_inflight, dir_inflight, "inflight", err, errlen);
    if (rc < 0) return -1;
    if (rc > 0) { found++; found_stage = "inflight"; }

    rc = tts_existing_item_durable(path_done, dir_done, "done", err, errlen);
    if (rc < 0) return -1;
    if (rc > 0) { found++; found_stage = "done"; }

    rc = tts_existing_item_durable(path_failed, dir_failed, "failed", err, errlen);
    if (rc < 0) return -1;
    if (rc > 0) { found++; found_stage = "failed"; }

    if (found > 1) {
        if (err && errlen)
            snprintf(err, errlen, "event_id exists in multiple TTS queue stages");
        return -1;
    }

    if (found == 1) {
        logf_(&w->cfg, "TTS idempotent hit event=%s stage=%s dirfsync=ok",
              eid, found_stage);
        if (out_stage != NULL) *out_stage = found_stage;
        return 0;
    }

    wu_json_escape(esc, sizeof(esc), rep->text);
    n = snprintf(body, sizeof(body),
                 "{\"v\":1,\"event_id\":\"%s\",\"created_ms\":%lld,\"attempts\":0,"
                 "\"reply_bytes\":%d,\"text\":\"%s\"}\n",
                 eid, t0, rep->text_bytes, esc);

    if (n <= 0 || (size_t)n >= sizeof(body)) {
        if (err && errlen) snprintf(err, errlen, "queue item too long");
        return -1;
    }

    (void)wu_unlink(path_tmp);

    fd = (t6b_fault_ttsq() == T6B_TTSQ_CREATE) ? -1 : wu_open_excl(path_tmp);
    if (fd < 0) {
        if (err && errlen)
            snprintf(err, errlen, "open tmp failed (errno=%d)", errno);
        return -1;
    }

    if (t6b_fault_ttsq() == T6B_TTSQ_WRITE ||
        wu_write_all(fd, body, (size_t)n) != 0) {
        int saved_errno = errno;
        (void)wu_close(fd);
        (void)wu_unlink(path_tmp);
        if (err && errlen)
            snprintf(err, errlen, "write tmp failed (errno=%d)", saved_errno);
        return -1;
    }

    if (t6b_fault_ttsq() == T6B_TTSQ_FSYNC || wu_fsync(fd) != 0) {
        int saved_errno = errno;
        (void)wu_close(fd);
        (void)wu_unlink(path_tmp);
        if (err && errlen)
            snprintf(err, errlen, "fsync tmp failed (errno=%d)", saved_errno);
        return -1;
    }

    if (wu_close(fd) != 0) {
        int saved_errno = errno;
        (void)wu_unlink(path_tmp);
        if (err && errlen)
            snprintf(err, errlen, "close tmp failed (errno=%d)", saved_errno);
        return -1;
    }

    if (t6b_fault_ttsq() == T6B_TTSQ_RENAME ||
        wu_rename_replace(path_tmp, path_item) != 0) {
        int saved_errno = errno;
        (void)wu_unlink(path_tmp);
        if (err && errlen)
            snprintf(err, errlen, "rename into queue failed (errno=%d)", saved_errno);
        return -1;
    }

    /*
     * rename 已成功但目录 fsync 失败时，文件可能可见。
     * 返回失败，保留文件；下一次重试会走上面的幂等分支并重新 fsync。
     */
    if (t6b_fault_ttsq() == T6B_TTSQ_DIRFSYNC ||
        wu_fsync_dir(dir_queue) != 0) {
        if (err && errlen)
            snprintf(err, errlen, "queue directory fsync failed after rename");
        return -1;
    }

    return 1;
}

/* ---------------- T9-06: UI -> worker inbox (the submit channel) ---------------- */

/*
 * The UI drops <event_id>.json into a strictly validated inbox; we re-enqueue it through the
 * EXISTING durable path (tts_enqueue), so queue/, done/, journal, play.public.json and the
 * echo filter keep working exactly as before. Disabled unless --inbox is given, so a start
 * without the new flag behaves exactly like the accepted T8-15.6 worker.
 */
static ti_stats g_inbox_st;

/* T9-07: defined further down; the inbox path (below) also publishes an event */
static void aiw_ui_publish_turn(t6b_worker *w, const char *kind, const char *session,
                                const char *event_id, const char *user, const char *reply,
                                const char *route, const char *skill, int reply_bytes,
                                const char *status, const char *reason);
static void aiw_ui_publish_status(t6b_worker *w, int force);
static void aiw_text_turn(t6b_worker *w);
/* T9-08B-R2: the controlled stop (kind=stop). Defined next to tts_request_stop() further down;
 * declared here because the inbox callback below needs it. */
static int tts_request_stop_id(t6b_worker *w, const char *why, long tts_id);

/*
 * T9-07R1: one inbox request.
 *
 *   kind = "ask"  -> queue it for the AI turn pipeline (aiw_text_turn): the answer is produced
 *                    by the same provider + context + TTS queue the voice turns use, then
 *                    published as a "turn" event with the submitted text and the answer.
 *   kind = "say"  -> unchanged T9-06 semantics: the text goes straight into the TTS queue and
 *                    is spoken verbatim. Requests without a kind field land here, so nothing
 *                    written before this stage changes meaning.
 *   kind = "stop" -> T9-08B-R2, the ONE controlled stop path. The request names the tts_id it
 *                    wants stopped and carries no text; we write that target into the executor's
 *                    control file and only then acknowledge it. Nothing is queued, and no queue
 *                    item is cancelled here: the executor decides, because only it knows which
 *                    item is playing right now.
 */
static int aiw_inbox_enqueue(void *ctx, const char *event_id, const char *text,
                             int text_bytes, const char *kind, long tts_id,
                             const char *model_id, char *err, size_t errlen)
{
    t6b_worker *w = (t6b_worker *)ctx;
    t6b_reply rep;
    char saved_id[sizeof(w->pend.event_id)];
    const char *stage = NULL;
    int rc;

    if (w == NULL || event_id == NULL) return -1;

    /*
     * T9-08C: kind = "modeltest" -> App 的"测试连接"。
     * 用**真正回答用户的那条调用路径**发一次最小请求（同样的 adapter、同样的 key、同样的超时），
     * 所以"测试通过"就意味着真实回合也能通；失败原因原样回给 App（回执 + status 里的 last_test）。
     */
    if (kind != NULL && strcmp(kind, TI_KIND_MODELTEST) == 0) {
        char reason[MCALL_DETAIL_MAX + 64];
        int trc;

        if (!w->cfg.models_enabled) {
            if (err && errlen) snprintf(err, errlen, "model config is disabled (--no-models)");
            return -1;
        }
        reason[0] = '\0';
        trc = mp_test_connection(&w->mp, model_id != NULL ? model_id : "", reason, sizeof(reason));
        always("inbox modeltest: event=%s target=%s result=%s reason=%s",
               event_id, (model_id != NULL && model_id[0] != '\0') ? model_id : "(active)",
               trc == 0 ? "ok" : "failed", reason);
        if (trc != 0) {
            if (err && errlen) snprintf(err, errlen, "%s", reason);
            return -1;
        }
        return 0;
    }

    if (kind != NULL && strcmp(kind, TI_KIND_STOP) == 0) {
        if (tts_id <= 0 || tts_id > TI_MAX_TTS_ID) {
            if (err && errlen) snprintf(err, errlen, "stop requires a positive tts_id");
            return -1;
        }
        /* the executor only ever sees a stop that is really on disk, so the receipt cannot
         * claim success for a request that never reached it */
        if (tts_request_stop_id(w, "ui stop", tts_id) != 0) {
            if (err && errlen) snprintf(err, errlen, "cannot write the stop control file");
            return -1;
        }
        always("inbox stop accepted: event=%s target_tts_id=%ld", event_id, tts_id);
        return 0;   /* accepted: the executor will act on it during the current playback */
    }

    /*
     * T9-24: kind = "open" -> 让 root worker 代开一个"App 打不开"的原厂页面。
     * 背景：com.alibaba.genie.alarm.ui.AlarmListActivity 在 manifest 里既没有
     * android:exported 也没有 intent-filter，按规则等于 exported=false；shell/root
     * 用 am start 能开，普通应用（u0_a71）会被 SecurityException 拦住。
     * 这里只认白名单目标，绝不接受任意组件名或命令。
     */
    if (kind != NULL && strcmp(kind, TI_KIND_OPEN) == 0) {
        static const struct { const char *name; const char *comp; } opens[] = {
            { "alarm",    "com.alibaba.ailabs.genie.smartapp/com.alibaba.genie.alarm.ui.AlarmListActivity" },
            { "market",   "com.alibaba.ailabs.genie.smartapp/com.alibaba.ailabs.appbox.activity.MarketMainActivity" },
            { "settings", "com.android.settings/.Settings" }
        };
        const char *target = (text != NULL) ? text : "";
        size_t i;

        for (i = 0; i < sizeof(opens) / sizeof(opens[0]); i++) {
            const char *name = opens[i].name;
            pid_t pid;

            if (strncmp(target, name, strlen(name)) != 0) continue;
            {
                const char *argv[6];

                argv[0] = "am";
                argv[1] = "start";
                argv[2] = "-n";
                argv[3] = opens[i].comp;
                argv[4] = NULL;
                pid = wu_spawn("/system/bin/am", argv);
            }
            always("inbox open: target=%s comp=%s pid=%d", name, opens[i].comp, (int)pid);
            return (pid > 0) ? 0 : -1;
        }
        if (err && errlen) snprintf(err, errlen, "open target is not allow-listed");
        return -1;
    }

    if (text == NULL || text_bytes <= 0) return -1;
    if ((size_t)text_bytes >= sizeof(rep.text)) {
        if (err && errlen) snprintf(err, errlen, "text does not fit the reply buffer");
        return -1;
    }

    if (kind != NULL && strcmp(kind, TI_KIND_ASK) == 0) {
        int slot;

        if (w->txtq_count >= T6B_TXTQ) {
            if (err && errlen) snprintf(err, errlen,
                                        "AI turn queue is full (%d waiting)", T6B_TXTQ);
            return -1;
        }
        slot = (w->txtq_head + w->txtq_count) % T6B_TXTQ;
        snprintf(w->txtq[slot].event_id, sizeof(w->txtq[slot].event_id), "%s", event_id);
        memcpy(w->txtq[slot].text, text, (size_t)text_bytes);
        w->txtq[slot].text[text_bytes] = '\0';
        w->txtq[slot].text_bytes = text_bytes;
        w->txtq_count++;
        always("inbox ask queued: event=%s bytes=%d waiting=%d (answer comes from the provider)",
               event_id, text_bytes, w->txtq_count);
        return 0;   /* accepted: the AI turn will run in the worker loop */
    }

    memset(&rep, 0, sizeof(rep));
    memcpy(rep.text, text, (size_t)text_bytes);
    rep.text[text_bytes] = '\0';
    rep.text_bytes = text_bytes;

    snprintf(saved_id, sizeof(saved_id), "%s", w->pend.event_id);
    snprintf(w->pend.event_id, sizeof(w->pend.event_id), "%s", event_id);

    rc = tts_enqueue(w, &rep, err, errlen, &stage);

    snprintf(w->pend.event_id, sizeof(w->pend.event_id), "%s", saved_id);

    /* tts_enqueue: 1 = new item persisted, 0 = idempotent hit. ti_poll wants the opposite
     * convention (0 = queued now, 1 = already there), so map it here instead of guessing. */
    if (rc == 1) {
        /* T9-07: the UI can see its own submit in the product event stream too (one record
         * per accepted text, and none for an idempotent re-submit). */
        aiw_ui_publish_turn(w, "submit", "", event_id, text, NULL, "submit", "", 0, "ok", "");
        /* the device may hear what it just read out: register it so the echo filter cannot
         * mistake our own playback for a new user utterance */
        ef_note_enqueue(&w->ef, event_id, rep.text, wu_wall_ms());
        return 0;
    }
    if (rc == 0) return 1;
    return -1;
}

/*
 * T9-07R1: answer one queued UI text request through the SAME pipeline the voice turns use:
 * conv_context builds the messages (so a text question sees earlier voice and text turns),
 * the configured provider produces the answer, tts_enqueue hands it to the existing executor,
 * and only then is the turn published (user text + answer, one event_id).
 *
 * On failure nothing is invented: the turn is published with status="failed" and a short
 * reason, the UI shows it as a failure, no TTS is queued and the context is not touched.
 *
 * One request per call, and never while an ASR event is pending, so the existing single
 * threaded ordering (one request at a time) is preserved.
 */
static void aiw_text_turn(t6b_worker *w)
{
    t6b_txt t;
    t6b_reply rep;
    char merr[CV_ERR_MAX];
    char terr[96];
    char saved_id[sizeof(w->pend.event_id)];
    const char *stage = NULL;
    const char *sys;
    long long t0;
    int nmsg, rc, q;

    if (!w->cfg.inbox_enabled) return;
    if (w->txtq_count <= 0) return;
    if (w->have_pend) return;

    memset(&t, 0, sizeof(t));
    t = w->txtq[w->txtq_head];
    w->txtq_head = (w->txtq_head + 1) % T6B_TXTQ;
    w->txtq_count--;

    memset(&rep, 0, sizeof(rep));
    snprintf(saved_id, sizeof(saved_id), "%s", w->pend.event_id);
    snprintf(w->pend.event_id, sizeof(w->pend.event_id), "%s", t.event_id);
    t0 = wu_now_ms();

    sys = (w->cfg.deepseek.system_prompt[0] != '\0') ? w->cfg.deepseek.system_prompt
                                                    : T6B_DS_SYSTEM_PROMPT_DEFAULT;
    merr[0] = '\0';
    nmsg = cv_build_messages(&w->cv, sys, t.text, w->msg_json, sizeof(w->msg_json),
                             merr, sizeof(merr));
    if (nmsg <= 0) {
        w->st.provider_err++;
        w->txtq_failed++;
        t6b_status_note_error(&w->st, "text turn: context build failed");
        always("text turn FAILED: event=%s context build failed (%s) - no answer is faked",
               t.event_id, merr[0] != '\0' ? merr : "no messages");
        aiw_ui_publish_turn(w, "turn", "", t.event_id, t.text, NULL, "ai", "", 0,
                            "failed", "context build failed");
        snprintf(w->pend.event_id, sizeof(w->pend.event_id), "%s", saved_id);
        return;
    }

    rc = t6b_provider_complete_msgs(&w->prov, w->msg_json, t.text, &rep);
    if (rc != 0 || rep.status != T6B_P_OK || rep.text_bytes <= 0) {
        const char *why = (rep.message[0] != '\0') ? rep.message : "provider unavailable";
        if (rep.status == T6B_P_TIMEOUT) w->st.provider_timeout++;
        else                             w->st.provider_err++;
        w->txtq_failed++;
        t6b_status_note_error(&w->st, "text turn: %s", why);
        always("text turn FAILED: event=%s provider=%s %s took=%lldms "
               "(nothing queued, nothing faked)",
               t.event_id, w->prov.ops != NULL ? w->prov.ops->name : "none",
               why, wu_now_ms() - t0);
        aiw_ui_publish_turn(w, "turn", "", t.event_id, t.text, NULL, "ai", "", 0,
                            "failed", why);
        snprintf(w->pend.event_id, sizeof(w->pend.event_id), "%s", saved_id);
        return;
    }

    terr[0] = '\0';
    q = tts_enqueue(w, &rep, terr, sizeof(terr), &stage);
    if (q < 0) {
        w->st.tts_enqueue_failed++;
        w->txtq_failed++;
        t6b_status_note_error(&w->st, "text turn: tts enqueue failed: %s", terr);
        always("text turn FAILED: event=%s answer ready but tts enqueue failed (%s) "
               "- nothing is faked", t.event_id, terr);
        aiw_ui_publish_turn(w, "turn", "", t.event_id, t.text, NULL, "ai", "", 0,
                            "failed", "TTS queue rejected the answer");
        snprintf(w->pend.event_id, sizeof(w->pend.event_id), "%s", saved_id);
        return;
    }
    if (q > 0) w->st.tts_queued++;
    else       w->st.tts_skipped++;

    w->st.provider_ok++;
    w->txtq_answered++;
    /* the answer we just queued must not be mistaken for a new user utterance by the echo filter */
    ef_note_enqueue(&w->ef, t.event_id, rep.text, wu_wall_ms());
    /* the turn becomes part of the conversation history, exactly like a voice turn */
    if (w->cv.cfg.enabled && rep.text_bytes > 0) {
        int cvc = cv_commit_turn(&w->cv, t.text, rep.text);
        if (cvc == 0) {
            always("text turn: context commit event=%s turns=%d msgs=%d",
                   t.event_id, cv_turn_count(&w->cv), w->cv.count);
        }
    }
    always("text turn ok: event=%s provider=%s user_bytes=%d reply_bytes=%d ok=%d took=%lldms",
           t.event_id, w->prov.ops != NULL ? w->prov.ops->name : "none",
           t.text_bytes, rep.text_bytes, q > 0, wu_now_ms() - t0);
    aiw_ui_publish_turn(w, "turn", "", t.event_id, t.text, rep.text, "ai", "",
                        rep.text_bytes, "ok", "");
    snprintf(w->pend.event_id, sizeof(w->pend.event_id), "%s", saved_id);
}

/*
 * T9-22：合并两套配置里唯一真正分裂的地方 —— 密钥。
 *
 * 现状：models.json 有 api_key 字段，但 worker.conf 也有一份 api_key_file。
 * 网页上只填"地址 + 模型名"时 api_key 是空的，请求就会没有凭证；用户不得不把
 * key 再抄一遍。这里补上继承：models.json 没写 key 就沿用 worker.conf 的 key 文件。
 * 显式写了 api_key 的配置不受影响。
 */
static void aiw_model_inherit_key(t6b_worker *w)
{
    const char *kf;
    int i;

    if (w == NULL || !w->mp.active) return;
    kf = w->cfg.deepseek.api_key_file;
    if (kf == NULL || kf[0] == '\0') return;

    for (i = 0; i < w->mp.list.count && i < MC_MAX_MODELS; i++) {
        model_cfg *m = &w->mp.list.items[i];
        char kb[512];
        size_t kn = 0, a, b;

        if (strcmp(m->id, w->mp.info.id) != 0) continue;
        if (m->api_key[0] != '\0') return;          /* 已显式配置，不覆盖 */
        if (wu_read_file(kf, kb, sizeof(kb), &kn) != 0 || kn == 0) return;

        a = 0;
        b = kn;
        while (a < kn && (kb[a] == '\n' || kb[a] == '\r' || kb[a] == ' ' || kb[a] == '\t')) a++;
        while (b > a && (kb[b - 1] == '\n' || kb[b - 1] == '\r'
                         || kb[b - 1] == ' ' || kb[b - 1] == '\t')) b--;
        if (b <= a || (b - a) >= sizeof(m->api_key)) return;

        memcpy(m->api_key, kb + a, b - a);
        m->api_key[b - a] = '\0';
        always("model config: api_key empty in models.json -> inherited from %s (id=%s)",
               kf, m->id);
        return;
    }
}

/*
 * T9-08C：模型配置热加载。
 *
 * App 保存 models.json 后，下一个请求就该用新配置 —— 不重启 worker、不重编译。
 * 这里每拍检查一次文件（mtime+size），变了就重新读：
 *   - 首次配置好（启动时还没有可用配置）-> 直接把 provider 换成统一模型入口；
 *   - 换默认模型/换厂商    -> 下一次调用自动用新的（complete_msgs 每次都读当前配置）；
 *   - 配置被删空          -> 留在入口上，调用会明确返回 no_model，**不**悄悄退回 mock，
 *                            否则用户会以为"换了个模型"其实是在跟 mock 说话。
 */
static void aiw_model_poll(t6b_worker *w)
{
    int rc;

    if (!w->cfg.models_enabled) return;
    rc = mp_poll(&w->mp);
    if (rc < 0) {
        always("model config reload failed: %s (keeping the last working configuration)",
               w->mp.cfg_error[0] != '\0' ? w->mp.cfg_error : "unknown");
        return;
    }
    if (w->mp.active && !w->prov_models) {
        mp_provider_open(&w->prov, &w->mp);
        w->prov_models = 1;
        snprintf(w->st.provider, sizeof(w->st.provider), "%s",
                 w->prov.ops != NULL ? w->prov.ops->name : "models");
        always("model config became usable: provider switched to models (%s/%s)",
               w->mp.info.vendor, w->mp.info.model);
    }
    aiw_model_inherit_key(w);        /* T9-22：热重载后同样补齐 key */
    if (w->mp.active) {
        /* 状态里报告的"当前模型"必须跟真的在用的一致（热切换后不能还写着老模型名） */
        snprintf(w->st.provider, sizeof(w->st.provider), "%s",
                 w->prov.ops != NULL ? w->prov.ops->name : "models");
        snprintf(w->st.model, sizeof(w->st.model), "%s", w->mp.info.model);
    }
    if (rc > 0 && w->mp.active) {
        always("model config reloaded: id=%s vendor=%s model=%s label='%s' configs=%d",
               w->mp.info.id, w->mp.info.vendor, w->mp.info.model, w->mp.info.label,
               w->mp.list.count);
    }
}

/* one inbox scan; logged on change and at most every 3 s, so a noisy entry point cannot flood
 * the worker log (it did during T9-06 bring-up: one rejected file produced >1200 lines) */static void aiw_inbox_poll(t6b_worker *w)
{
    static long long last_log_ms = 0;
    static long long last_acc = -1, last_idem = -1;
    int handled;
    long long now;
    int changed;

    if (!w->cfg.inbox_enabled) return;
    handled = ti_poll(&w->cfg.inbox, &g_inbox_st, aiw_inbox_enqueue, w);
    if (handled <= 0) return;

    now = wu_wall_ms();
    changed = (g_inbox_st.accepted != last_acc) || (g_inbox_st.idempotent != last_idem);
    if (!changed && now - last_log_ms < 3000) return;

    last_log_ms = now;
    last_acc = g_inbox_st.accepted;
    last_idem = g_inbox_st.idempotent;
    always("inbox: handled=%d accepted=%lld idempotent=%lld rejected=%lld bad_name=%lld"
           " symlink=%lld empty_skipped=%lld stuck=%lld foreign_dropped=%lld"
           " pruned_rejected=%lld pruned_result=%lld tmp_cleaned=%lld stops=%lld%s%s",
           handled, g_inbox_st.accepted, g_inbox_st.idempotent, g_inbox_st.rejected,
           g_inbox_st.bad_name, g_inbox_st.nofollow, g_inbox_st.empty_skipped, g_inbox_st.stuck,
           g_inbox_st.foreign_dropped, g_inbox_st.pruned_rejected, g_inbox_st.pruned_result,
           g_inbox_st.tmp_cleaned, g_inbox_st.stop_accepted,
           g_inbox_st.last_reject[0] ? " last_reject=" : "", g_inbox_st.last_reject);
}

/* ---------------- T9-07：产品 UI 的只读事件/状态出口 ---------------- */

/*
 * 这一层只做两件事，且都是"只写、只读、不改行为"：
 *   1) 把每一轮的"用户说了什么 + 回答是什么"落成 <ui>/events/<seq>.json（原子发布）；
 *   2) 把可对外展示的状态子集刷新到 <ui>/status.public.json。
 *
 * 明确不在里面：API key、请求体、模型原文、上下文正文、任何权限放开。写失败只记计数，
 * 不影响播报、不推进消费偏移、不让主循环停下来。
 */

/* sc 状态 -> UI 的四个稳定档位。播报状态以 TTS 执行器发布的 play.public.json 为准，
 * 因为 sc 只在"我方入队"时进入 SPEAKING，而原厂的播报事实要以执行器为准。 */
static const char *aiw_dialog_state(const t6b_worker *w)
{
    if (w->play_playing) return "speaking";
    switch (w->sc.state) {
    case SC_WAKE_PENDING:
    case SC_LISTENING:   return "listening";
    case SC_PROCESSING:  return "thinking";
    case SC_SPEAKING:    return "speaking";
    case SC_INTERRUPTED: return "interrupted";
    default:             return "idle";
    }
}

static void aiw_ui_note_error(t6b_worker *w, const char *what)
{
    static long long last_log_ms = 0;
    long long now = wu_wall_ms();

    if (now - last_log_ms < 60000 && last_log_ms != 0) return;
    last_log_ms = now;
    always("ui events: %s (%s) published=%llu errors=%llu",
           what, w->ue.last_error[0] != '\0' ? w->ue.last_error : "?",
           w->ue.published, w->ue.publish_err);
}

static void aiw_ui_publish_turn(t6b_worker *w, const char *kind,
                                const char *session, const char *event_id,
                                const char *user, const char *reply,
                                const char *route, const char *skill, int reply_bytes,
                                const char *status, const char *reason)
{
    ue_turn t;

    if (!w->cfg.ui_events_enabled) return;
    memset(&t, 0, sizeof(t));
    t.kind = kind;
    t.session = session;
    t.event_id = event_id;
    t.user = user;
    t.reply = reply;
    t.route = route;
    t.skill = skill;
    t.reply_bytes = reply_bytes;
    t.status = status;
    t.reason = reason;
    if (ue_publish(&w->ue, &t) != 0) aiw_ui_note_error(w, "publish failed");
}

static void aiw_ui_publish_status(t6b_worker *w, int force)
{
    static char js[4096];
    static char err_esc[240];
    static char cls_esc[120];
    static char model_esc[160];
    static char sess_esc[160];
    static char ev_esc[200];
    static char prov_esc[48];
    static char m_id_esc[MC_ID_MAX * 2];
    static char m_vendor_esc[MC_VENDOR_MAX * 2];
    static char m_label_esc[MC_LABEL_MAX * 2];
    static char m_model_esc[MC_MODEL_MAX * 2];
    static char m_mode_esc[MC_MODE_MAX * 2];
    static char m_err_esc[MC_ERR_MAX * 2];
    static char m_cls_esc[MCALL_CLASS_MAX * 2];
    static char m_last_esc[MCALL_DETAIL_MAX * 2];
    static char m_tid_esc[MC_ID_MAX * 2];
    static char m_treason_esc[(MCALL_DETAIL_MAX + 64) * 2];
    long long now = wu_now_ms();
    int n;
    const char *ev = "";
    const char *sess = "";

    if (!w->cfg.ui_events_enabled) return;
    if (!force && now - w->last_ui_status_ms < (long long)w->cfg.ui_status_interval_ms) return;
    w->last_ui_status_ms = now;

    if (w->have_pend) {
        ev = w->pend.event_id;
        sess = w->pend.session_id;
    } else {
        ev = w->st.pending_event_id;
        sess = w->sc.session;
    }
    wu_json_escape(prov_esc, sizeof(prov_esc), w->st.provider);
    wu_json_escape(model_esc, sizeof(model_esc), w->st.model);
    wu_json_escape(err_esc, sizeof(err_esc), w->st.last_error);
    wu_json_escape(cls_esc, sizeof(cls_esc), w->st.last_error_class);
    wu_json_escape(sess_esc, sizeof(sess_esc), sess);
    wu_json_escape(ev_esc, sizeof(ev_esc), ev);
    /* T9-08C: 模型配置面板需要的东西（都是明文可见的配置值，key 不在其中） */
    wu_json_escape(m_id_esc, sizeof(m_id_esc), w->mp.info.id);
    wu_json_escape(m_vendor_esc, sizeof(m_vendor_esc), w->mp.info.vendor);
    wu_json_escape(m_label_esc, sizeof(m_label_esc), w->mp.info.label);
    wu_json_escape(m_model_esc, sizeof(m_model_esc), w->mp.info.model);
    wu_json_escape(m_mode_esc, sizeof(m_mode_esc), w->mp.info.api_mode);
    wu_json_escape(m_err_esc, sizeof(m_err_esc), w->mp.cfg_error);
    wu_json_escape(m_cls_esc, sizeof(m_cls_esc), w->mp.last_class);
    wu_json_escape(m_last_esc, sizeof(m_last_esc), w->mp.last_error);
    wu_json_escape(m_tid_esc, sizeof(m_tid_esc), w->mp.test_id);
    wu_json_escape(m_treason_esc, sizeof(m_treason_esc), w->mp.test_reason);

    n = snprintf(js, sizeof(js),
                 "{\"v\":1,\"ts\":\"%s\",\"ts_ms\":%lld,\"pid\":%lld,"
                 "\"worker\":\"%s\",\"uptime_ms\":%lld,\"event_id\":\"%s\","
                 "\"provider\":{\"name\":\"%s\",\"model\":\"%s\",\"mock\":%d,"
                 "\"ok\":%llu,\"err\":%llu,\"timeout\":%llu,\"last_http\":%d,"
                 "\"last_error\":\"%s\",\"last_class\":\"%s\","
                 "\"last_latency_ms\":%lld},"
                 "\"dialog\":{\"state\":\"%s\",\"sc\":\"%s\",\"round\":%d,"
                 "\"session\":\"%s\",\"listening\":%d,\"tap\":%d},"
                 "\"counters\":{\"events_processed\":%llu,\"tts_queued\":%llu,"
                 "\"inbox_accepted\":%lld,\"inbox_rejected\":%lld,\"inbox_stops\":%lld,"
                 "\"gate_released\":%llu,\"route_native\":%llu,"
                 "\"ui_published\":%llu,\"ui_errors\":%llu},"
                 "\"models\":{\"enabled\":%d,\"active\":%d,\"id\":\"%s\",\"vendor\":\"%s\","
                 "\"label\":\"%s\",\"model\":\"%s\",\"mode\":\"%s\",\"count\":%d,"
                 "\"reloads\":%lld,\"error\":\"%s\",\"calls\":%lu,\"ok\":%lu,\"err\":%lu,"
                 "\"timeout\":%lu,\"last_http\":%d,\"last_class\":\"%s\",\"last_error\":\"%s\","
                 "\"last_ms\":%lld,\"test\":{\"id\":\"%s\",\"ran\":%d,\"ok\":%d,\"ms\":%lld,"
                 "\"reason\":\"%s\"}},"
                 "\"registry\":{\"on\":%d,\"shadow\":%d,\"count\":%d,\"hash\":\"%08lx\","
                 "\"loaded\":%d,\"rejected\":%lu,\"hits\":%lu,\"diff\":%lu,\"snap_off\":%lu}}",
                 w->st.updated_at[0] != '\0' ? w->st.updated_at : "-", wu_wall_ms(),
                 wu_self_pid(),
                 w->st.state[0] != '\0' ? w->st.state : "starting",
                 (long long)((wu_wall_ms() >= w->wall_started_ms && w->wall_started_ms > 0)
                                 ? (wu_wall_ms() - w->wall_started_ms) : 0),
                 ev_esc,
                 prov_esc, model_esc, w->st.provider_mock,
                 w->st.provider_ok, w->st.provider_err, w->st.provider_timeout,
                 w->st.last_http_status, err_esc, cls_esc, w->st.last_provider_latency_ms,
                 aiw_dialog_state(w), sc_state_name(w->sc.state), w->sc.round,
                 sess_esc, w->sc.device_listening,
                 (w->tap_path[0] != '\0') ? 1 : 0,
                 w->st.events_processed, w->st.tts_queued,
                 g_inbox_st.accepted, g_inbox_st.rejected, g_inbox_st.stop_accepted,
                 w->st.gate_released, w->st.route_native,
                 w->ue.published, w->ue.publish_err,
                 w->cfg.models_enabled, w->mp.active,
                 m_id_esc, m_vendor_esc, m_label_esc, m_model_esc, m_mode_esc,
                 w->mp.list.count, (long long)w->mp.reloads, m_err_esc,
                 w->mp.calls, w->mp.ok, w->mp.err, w->mp.timeouts, w->mp.last_http,
                 m_cls_esc, m_last_esc, w->mp.last_latency_ms,
                 m_tid_esc, w->mp.test_ran, w->mp.test_ok, w->mp.test_ms, m_treason_esc,
                 w->reg_active, w->cfg.skill_registry_shadow, w->reg.count,
                 w->reg.rules_hash & 0xFFFFFFFFUL, w->reg.manifest_loaded,
                 w->reg.manifest_rejects, w->reg_hits, w->reg_diff, w->reg_snap_off);    if (n <= 0 || n >= (int)sizeof(js)) {
        aiw_ui_note_error(w, "status record too large");
        return;
    }
    if (ue_status_write(&w->ue, js, (size_t)n) != 0) aiw_ui_note_error(w, "status write failed");
}

/* ---------------- T8-14.1：自有技能调度（默认关闭） ---------------- */

/*
 * 只读探测：TTS 队列里是否已经有同一 event_id 的条目。
 *
 * 与 tts_enqueue() 的幂等检查不同，这里**不建目录、不 fsync、不写任何东西**：它跑在
 * "要不要执行技能"之前，只回答一个问题 —— 这句话是不是已经说过了。跨进程重扫
 * （重启后同一 event 被再次读出）命中时必须跳过技能执行，否则同一 event_id 会被
 * 重复执行、重复播报。
 *
 * 返回 1 = 已存在（*stage 指出阶段），0 = 不存在（含 tts_queue 未配置）。
 */
static int tts_probe_stage(const t6b_worker *w, const char *eid, const char **stage)
{
    static const char *const names[4] = { "queue", "inflight", "done", "failed" };
    static const char *const fmts[4] = { "queue/%s.json", "inflight/%s.json",
                                         "done/%s.ok", "failed/%s.json" };
    char tail[T6B_PATH_MAX];
    char path[T6B_PATH_MAX];
    struct stat st;
    int i;

    if (stage != NULL) *stage = NULL;
    if (w == NULL || eid == NULL || eid[0] == '\0') return 0;
    if (w->cfg.tts_queue[0] == '\0') return 0;

    for (i = 0; i < 4; i++) {
        if (snprintf(tail, sizeof(tail), fmts[i], eid) >= (int)sizeof(tail)) continue;
        if (snprintf(path, sizeof(path), "%s/%s", w->cfg.tts_queue, tail) >=
            (int)sizeof(path)) {
            continue;
        }
#ifdef _WIN32
        if (stat(path, &st) != 0) continue;
#else
        if (lstat(path, &st) != 0) continue;
#endif
        if (!S_ISREG(st.st_mode)) continue;
        if (stage != NULL) *stage = names[i];
        return 1;
    }
    return 0;
}

/*
 * 执行本轮 pend 绑定的技能，并把结果翻译成 Provider 回复结构 —— 这样"入队 + 幂等 +
 * 提交偏移 + 重试/死信"整条既有链路原样复用，不需要第二套播报/消费实现。
 *
 * 返回 0 = 成功（rep->status = T6B_P_OK，text/text_bytes 就绪）；
 *      -1 = 失败（rep->status = T6B_P_ERROR）—— 调用方按 Provider 失败处理：
 *           偏移不动、按退避重试、超限进死信；绝不当成成功，也不静默丢弃事件。
 */
/* 前置声明：音乐技能要写"别再自动开麦"截止时间（定义在文件后面，T9-26） */
static void aiw_write_listen_hold(t6b_worker *w, int hold_ms, long long now_ms);

/* ---------------- T9-25：音乐技能（自有原生播放器） ----------------
 *
 * 这个技能自己不碰音频：它把命令投给 App 的 MusicService，由那边解析直链、播放、
 * 显示封面与歌词。为什么用 am 而不是写文件再让 App 轮询：
 *   - MusicService 是本 APK 的 non-exported 服务，普通 uid 起不来，worker 是 root，
 *     `am start-foreground-service` 可以（真机实测通）；
 *   - 少一条协议、少一个轮询线程，命令是同步送达的。
 * 命令动词是白名单，歌名从原文里抽（ir_music_query），不接受任意参数拼进命令行。
 */
static int t9_music_am(const char *cmd, const char *arg)
{
    const char *argv[T9_MUSIC_ARGV_MAX];
    int n = t9_music_build_argv(cmd, arg, argv, T9_MUSIC_ARGV_MAX);

    if (n < 0) {
        always("music: argv build FAILED (cmd=%s arg=%s)", cmd != NULL ? cmd : "-",
               (arg != NULL && arg[0] != '\0') ? arg : "-");
        return -1;
    }
    return (wu_spawn("/system/bin/am", argv) > 0) ? 0 : -1;
}

/** 把播放界面顶到前台，用户能看见封面和歌词（失败不影响播放） */
static void t9_music_ui(void)
{
    const char *argv[] = { "am", "start", "-n", "com.tgz02.voice/.MusicActivity", NULL };

    (void)wu_spawn("/system/bin/am", argv);
}

static int t9_skill_music_exec(const t8_skill_req *req, t8_skill_result *res, void *ctx)
{
    t6b_worker *w = (t6b_worker *)ctx;
    const char *cmd;
    char q[192];
    int rc;

    if (res == NULL || req == NULL) return T8_SK_E_ARG;
    res->code = T8_SK_E_FAIL;
    res->message[0] = '\0';

    /* T9-26（用户要求）：点歌之后禁止原厂弹"续听"。
     * 续听 = 守卫替原厂 startTalk 再开一次麦，屏幕上会跳出"我在听"；歌都已经在放了，
     * 这时候再开麦既打断听歌、又容易把音乐声当命令。用与"停止/退出"同一把旋钮：
     * 写 listen_hold 截止时间（守卫读到就把自动续听丢掉），并撤掉排队中的续听请求。
     * 唤醒词不受影响 —— 用户想说话仍然喊"天猫精灵"。
     * 放在技能里而不是路由分支：自测入口也能覆盖，且语义就是"这个技能要放歌"。 */
    if (w != NULL) {
        aiw_write_listen_hold(w, 60000, wu_now_ms());
        w->native_relisten_due_ms = 0;
        w->native_rel_waiting = 0;
        always("skill music: no re-listen for 60s (music is playing; wake word still works)");
    }

    cmd = (req->argc > 0 && req->argv[0][0] != '\0') ? req->argv[0] : "play";

    if (strcmp(cmd, "play") == 0) {
        /* T9-40：模型抽出来的检索词优先（"我想听点适合睡觉的音乐" -> 睡前）；
         * 没有就回落到原文抽取（兼容老链路）。 */
        if (w != NULL && w->llm_query[0] != '\0') {
            snprintf(q, sizeof(q), "%s", w->llm_query);
            rc = t9_music_am("play", q);
            t9_music_ui();
            if (rc != 0) {
                snprintf(res->message, sizeof(res->message), "播放器叫不起来");
                always("skill music: play failed (am exec) q=%s (llm query)", q);
                return T8_SK_E_FAIL;
            }
            snprintf(res->message, sizeof(res->message), "好，播放%s", q);
            always("skill music: play q=%s (llm query)", q);
        } else if (ir_music_query(req->text, q, sizeof(q)) > 0) {
            rc = t9_music_am("play", q);
            t9_music_ui();
            if (rc != 0) {
                snprintf(res->message, sizeof(res->message), "播放器叫不起来");
                always("skill music: play failed (am exec) q=%s", q);
                return T8_SK_E_FAIL;
            }
            snprintf(res->message, sizeof(res->message), "好，播放%s", q);
            always("skill music: play q=%s", q);
        } else {
            rc = t9_music_am("playlist", "我喜欢");
            t9_music_ui();
            if (rc != 0) {
                snprintf(res->message, sizeof(res->message), "播放器叫不起来");
                return T8_SK_E_FAIL;
            }
            snprintf(res->message, sizeof(res->message), "好，放你的我喜欢");
            always("skill music: play (no query) -> playlist 我喜欢");
        }
    } else if (strcmp(cmd, "next") == 0) {
        if (t9_music_am("next", NULL) != 0) { snprintf(res->message, sizeof(res->message), "切不了歌"); return T8_SK_E_FAIL; }
        snprintf(res->message, sizeof(res->message), "换下一首");
    } else if (strcmp(cmd, "prev") == 0) {
        if (t9_music_am("prev", NULL) != 0) { snprintf(res->message, sizeof(res->message), "切不了歌"); return T8_SK_E_FAIL; }
        snprintf(res->message, sizeof(res->message), "上一首");
    } else if (strcmp(cmd, "pause") == 0) {
        if (t9_music_am("pause", NULL) != 0) { snprintf(res->message, sizeof(res->message), "停不下来"); return T8_SK_E_FAIL; }
        snprintf(res->message, sizeof(res->message), "暂停了");
    } else if (strcmp(cmd, "resume") == 0) {
        if (t9_music_am("resume", NULL) != 0) { snprintf(res->message, sizeof(res->message), "放不了"); return T8_SK_E_FAIL; }
        snprintf(res->message, sizeof(res->message), "接着放");
    } else {
        return T8_SK_E_ARG;
    }
    res->code = T8_SK_OK;
    return T8_SK_OK;
}

static int skill_run(t6b_worker *w, t6b_reply *rep)
{
    t8_skill_req req;
    t8_skill_result res;
    long long t0 = wu_now_ms();
    const char *name = t8_skill_name((t8_skill_id)w->pend_skill_id);
    int rc;

    memset(&req, 0, sizeof(req));
    memset(&res, 0, sizeof(res));
    t8_skill_req_init(&req, (t8_skill_id)w->pend_skill_id, w->pend.session_id);
    /* T9-16：把原文带进技能请求（闹钟时间解析用；其他技能不用） */
    snprintf(req.text, sizeof(req.text), "%s", w->pend_skill_text);
    /* T9-38：结构化参数（music.ctrl 的 play/pause/resume/next/prev）只来自 intent_route，
     * 绝不从自由文本现编。缺了这一步，"暂停"会被执行成"点歌"。 */
    if (w->pend_skill_arg[0] != '\0') {
        if (t8_skill_req_arg(&req, w->pend_skill_arg) != T8_SK_OK) {
            always("skill %s: arg rejected '%s' (argc=%d) -> running without it",
                   name, w->pend_skill_arg, req.argc);
        } else {
            always("skill %s: arg=%s", name, w->pend_skill_arg);
        }
    }
    rc = t8_skill_execute(&w->sk, &req, &res);
    t0 = wu_now_ms() - t0;

    snprintf(w->st.sk_last_skill, sizeof(w->st.sk_last_skill), "%s", name);

    if (rc == T8_SK_OK) {
        size_t n = strlen(res.message);

        if (n == 0 || n >= sizeof(rep->text)) {
            /* 技能"成功"但给不出可播报文本：不许当成功往 TTS 里塞空串 */
            snprintf(rep->message, sizeof(rep->message),
                     "skill %s returned empty/oversize message", name);
            snprintf(w->st.sk_last_result, sizeof(w->st.sk_last_result), "empty:%s", name);
            rep->status = T6B_P_ERROR;
            rep->code = T8_SK_E_FAIL;
            rep->text_bytes = 0;
            rep->text[0] = '\0';
            rep->latency_ms = t0;
            always("skill FAILED: skill=%s event=%s code=EMPTY_MESSAGE took=%lldms",
                   name, w->pend.event_id, t0);
            return -1;
        }
        memcpy(rep->text, res.message, n + 1);
        rep->text_bytes = (int)n;
        rep->status = T6B_P_OK;
        rep->code = 0;
        rep->latency_ms = t0;
        snprintf(w->st.sk_last_result, sizeof(w->st.sk_last_result), "ok:%s", name);
        always("skill ok: skill=%s event=%s code=OK took=%lldms reply_bytes=%d",
               name, w->pend.event_id, t0, rep->text_bytes);
        return 0;
    }

    rep->status = T6B_P_ERROR;
    rep->code = rc;
    rep->text_bytes = 0;
    rep->text[0] = '\0';
    rep->latency_ms = t0;
    snprintf(rep->message, sizeof(rep->message), "skill %s failed rc=%d", name, rc);
    snprintf(w->st.sk_last_result, sizeof(w->st.sk_last_result), "%s:%s",
             (rc == T8_SK_E_NOIMPL) ? "noimpl" : "fail", name);
    always("skill FAILED: skill=%s event=%s code=%d took=%lldms "
           "(offset NOT advanced, event kept for retry)",
           name, w->pend.event_id, rc, t0);
    return -1;
}

/* ---------------- T9-29 P0：统一技能注册表 ----------------
 *
 * 这一层只做三件事，且**都不改变生产行为**：
 *   1) 把编译期能力表登记起来（含 owner / 参数 / 执行白名单 / rules_hash）；
 *   2) 把"运行期真实开关"灌进去：既有 skill_*_enabled（conf）+ App 的 skills.public.json 快照；
 *   3) 在路由处做 Shadow 比对：注册表"如果接管"会选哪个技能，与现有引擎的结论是否一致。
 *
 * 注意：即便 skill_registry_shadow=0，P0 的构建也**不接管**（下面有显式拒绝），
 * 真正的接管随 P1（ownership）一起上线，避免"注册表先行、归属没跟上"造成双执行。
 */
static int aiw_registry_app_ids(const char *app, const char *out[4])
{
    out[0] = NULL;
    if (app == NULL) return 0;
    if (strcmp(app, "alarm") == 0) { out[0] = "alarm.set"; return 1; }
    if (strcmp(app, "music") == 0) { out[0] = "music.play"; out[1] = "music.ctrl"; return 2; }
    if (strcmp(app, "device") == 0) { out[0] = "device.status"; return 1; }
    return 0;   /* calendar：日程还没接语音，忽略 */
}

/* 读 App 下沉的技能开关快照：只能**关**，不能开（配置/编译期决定能开的范围） */
static void aiw_registry_apply_snapshot(t6b_worker *w)
{
    static char buf[2048];
    char path[T6B_PATH_MAX];
    char key[24];
    size_t len = 0;
    mj j;
    int seen = 0;

    if (w == NULL || !w->cfg.ui_events_enabled) return;
    snprintf(path, sizeof(path), "%s/snapshots/skills.public.json", w->cfg.ui_events_dir);
    if (wu_read_file(path, buf, sizeof(buf), &len) != 0 || len == 0) {
        always("registry: no App skill snapshot (%s) -> config defaults only", path);
        return;
    }
    mj_open(&j, buf, len);
    if (mj_obj_open(&j) != 0) {
        always("registry: App snapshot is not an object (ignored)");
        return;
    }
    while (mj_obj_next(&j, key, sizeof(key))) {
        if (strcmp(key, "skills") == 0) {
            if (mj_arr_open(&j) != 0) break;
            while (mj_arr_next(&j)) {
                char id[SK_ID_MAX] = "";
                int enabled = -1;
                const char *reg_ids[4];
                int n, k;

                if (mj_obj_open(&j) != 0) break;
                while (mj_obj_next(&j, key, sizeof(key))) {
                    if (strcmp(key, "id") == 0) {
                        size_t used = 0;

                        if (mj_str_value(&j, id, sizeof(id), &used) != 0) id[0] = '\0';
                    } else if (strcmp(key, "enabled") == 0) {
                        int c = mj_peek_c(&j);

                        if (c == 't' || c == 'f') { enabled = (c == 't'); (void)mj_skip(&j); }
                        else {
                            double d = 0.0;

                            if (mj_num_value(&j, &d) == 0) enabled = (d != 0.0);
                            else (void)mj_skip(&j);
                        }
                    } else {
                        (void)mj_skip(&j);
                    }
                }
                seen++;
                n = aiw_registry_app_ids(id, reg_ids);
                for (k = 0; k < n; k++) {
                    int idx = sk_registry_find(&w->reg, reg_ids[k]);

                    if (idx < 0) continue;
                    if (enabled == 0 && sk_registry_enabled(&w->reg, idx)) {
                        (void)sk_registry_set_enabled(&w->reg, idx, 0);
                        w->reg_snap_off++;
                        always("registry: App snapshot disabled %s (was on by config)", reg_ids[k]);
                    }
                }
            }
        } else {
            (void)mj_skip(&j);
        }
    }
    always("registry: App snapshot merged (%d entries, %lu skill(s) forced off)",
           seen, w->reg_snap_off);
}

/* 写一份注册表快照（状态文件旁边，供证据与排查；不含正文） */
static void aiw_registry_write_snapshot(t6b_worker *w)
{
    static char js[2048];
    char path[T6B_PATH_MAX], tmp[T6B_PATH_MAX];
    int n, fd;

    if (w == NULL || w->reg.count <= 0) return;
    n = sk_registry_dump_json(&w->reg, js, sizeof(js));
    if (n <= 0) {
        always("registry: snapshot dump failed (json too long)");
        return;
    }
    snprintf(path, sizeof(path), "%s/registry.public.json", w->cfg.state_dir);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    fd = wu_open_wo(tmp);
    if (fd < 0) {
        always("registry: snapshot open failed (errno=%d)", errno);
        return;
    }
    if (wu_write_all(fd, js, (size_t)n) != 0 || wu_fsync(fd) != 0) {
        always("registry: snapshot write failed");
        wu_close(fd);
        (void)wu_unlink(tmp);
        return;
    }
    (void)wu_close(fd);
#ifndef _WIN32
    (void)chmod(tmp, 0644);
#endif
    if (wu_rename_replace(tmp, path) != 0) {
        always("registry: snapshot rename failed");
        (void)wu_unlink(tmp);
        return;
    }
    always("registry: snapshot written %s (%d bytes)", path, n);
}

/* 把运行期真实开关灌进注册表。owner 的允许范围由 skill_registry_set_owner 决定
 * （time/alarm/music 可 factory<->local，device.status 可 local<->ai，其余归死）。 */
static void aiw_registry_apply_config(sk_registry *r, const t6b_config *c)
{
    #define SK_SET_ENABLE(idv, onv) do { \
        int i_ = sk_registry_find(r, idv); \
        if (i_ >= 0) (void)sk_registry_set_enabled(r, i_, (onv) ? 1 : 0); \
    } while (0)
    #define SK_SET_OWNER(idv, ownv) do { \
        int i_ = sk_registry_find(r, idv); \
        if (i_ >= 0 && sk_registry_set_owner(r, i_, ownv) != 0) \
            always("registry: owner switch rejected for %s", idv); \
    } while (0)

    if (r == NULL || c == NULL) return;
    SK_SET_ENABLE("music.play", c->skill_music_enabled && c->skill_dispatch);
    SK_SET_ENABLE("music.ctrl", c->skill_music_enabled && c->skill_dispatch);
    SK_SET_ENABLE("device.status", c->skill_device_status && c->skill_dispatch);
    SK_SET_ENABLE("time.query", c->skill_time_enabled && c->skill_dispatch);
    SK_SET_ENABLE("alarm.set", c->skill_alarm_enabled && c->skill_dispatch);

    SK_SET_OWNER("music.play", (c->skill_music_enabled && c->skill_dispatch) ? SK_OWN_LOCAL : SK_OWN_FACTORY);
    SK_SET_OWNER("music.ctrl", (c->skill_music_enabled && c->skill_dispatch) ? SK_OWN_LOCAL : SK_OWN_FACTORY);
    SK_SET_OWNER("device.status", (c->skill_device_status && c->skill_dispatch) ? SK_OWN_LOCAL : SK_OWN_AI);
    SK_SET_OWNER("time.query", (c->skill_time_enabled && c->skill_dispatch) ? SK_OWN_LOCAL : SK_OWN_FACTORY);
    SK_SET_OWNER("alarm.set", (c->skill_alarm_enabled && c->skill_dispatch) ? SK_OWN_LOCAL : SK_OWN_FACTORY);
    /* T9-40：factory 技能的"启用"只表示"目录里可见"，执行仍在原厂。enable_key 为空的
     * （volume.* / weather.query / screen.* / media.control / playback.stop / session.exit）
     * 默认常开 —— 否则模型看不到这些能力，也无法把它们映射回已验证的原厂链路。 */
    {
        int fi;
        for (fi = 0; fi < r->count; fi++) {
            const sk_desc *fd = sk_registry_at(r, fi);
            if (fd != NULL && fd->owner == SK_OWN_FACTORY && fd->enable_key == NULL)
                (void)sk_registry_set_enabled(r, fi, 1);
        }
    }
    #undef SK_SET_ENABLE
    #undef SK_SET_OWNER
}

/* 归属映射片段：{"volume":"factory",...,"music":"local","device_status":"local"}
 * 供 ownership.json 使用（hook 生效期只看这个，不看 mask）。 */
static int aiw_owner_json(const sk_registry *r, char *out, size_t cap)
{
    size_t o = 0;
    int it, n, first = 1;

    if (out == NULL || cap < 8) return -1;
    out[0] = '\0';
    n = snprintf(out, cap, "{");
    if (n < 0) return -1;
    o = (size_t)n;

    for (it = IR_VOLUME; it <= IR_MUSIC; it++) {
        const char *id = NULL;
        sk_owner own = sk_registry_owner_of_intent(r, (ir_intent)it, &id);

        n = snprintf(out + o, cap - o, "%s\"%s\":\"%s\"", first ? "" : ",",
                     ir_intent_name((ir_intent)it), sk_owner_name(own));
        if (n < 0 || (size_t)n >= cap - o) return -1;
        o += (size_t)n;
        first = 0;
    }
    n = snprintf(out + o, cap - o, "}");
    if (n < 0 || (size_t)n >= cap - o) return -1;
    return (int)(o + (size_t)n);
}

static void aiw_registry_init(t6b_worker *w)
{
    t6b_config *c;
    char path[T6B_PATH_MAX];
    char err[96];
    int rc, idx;

    if (w == NULL) return;
    c = &w->cfg;
    w->reg_active = 0;
    w->reg_err[0] = '\0';

    if (!c->skill_registry_enabled) {
        always("registry: DISABLED (skill_registry_enabled=0) -> behaviour is exactly T9-26");
        return;
    }
    if (sk_registry_init(&w->reg) != 0) {
        snprintf(w->reg_err, sizeof(w->reg_err), "table self-check failed");
        always("registry: init FAILED (table self-check) -> registry inert");
        return;
    }

    aiw_registry_apply_config(&w->reg, c);

    /* 清单：路径为空时用 <state_dir>/skills.json；不存在不是错误 */
    if (c->skills_manifest[0] != '\0') snprintf(path, sizeof(path), "%s", c->skills_manifest);
    else snprintf(path, sizeof(path), "%s/skills.json", c->state_dir);
    err[0] = '\0';
    rc = sk_manifest_load(&w->reg, path, err, sizeof(err));
    if (rc > 0) {
        int i;

        always("registry: manifest loaded %s (rejects=%lu params_ignored=%lu)",
               path, w->reg.manifest_rejects, sk_manifest_params_ignored(&w->reg));
        for (i = 0; i < w->reg.reject_count; i++) {
            always("registry: manifest REJECT id=%s reason=%s",
                   w->reg.reject_id[i], w->reg.reject_reason[i]);
        }
    } else if (rc == 0) {
        always("registry: no manifest at %s -> compile-time defaults", path);
    } else {
        snprintf(w->reg_err, sizeof(w->reg_err), "%s", err[0] != '\0' ? err : "manifest error");
        always("registry: manifest ERROR (%s) -> compile-time defaults kept",
               err[0] != '\0' ? err : "?");
    }

    aiw_registry_apply_snapshot(w);

    w->reg_active = 1;

    /* 启动日志：一眼能看出"谁归谁、谁开着"（这是 P0 的核心可观测性） */
    always("registry: enabled=1 shadow=%d count=%d rules_hash=%08lx manifest=%d reject=%lu "
           "owner_mask=0x%03x",
           c->skill_registry_shadow, w->reg.count,
           w->reg.rules_hash & 0xFFFFFFFFUL, w->reg.manifest_loaded,
           w->reg.manifest_rejects, sk_registry_factory_mask(&w->reg));
    {
        static const char *const watch[] = {
            "music.play", "music.ctrl", "device.status", "time.query", "alarm.set", NULL
        };
        int i;

        for (i = 0; watch[i] != NULL; i++) {
            idx = sk_registry_find(&w->reg, watch[i]);
            if (idx < 0) continue;
            always("registry: %-14s owner=%-7s on=%d",
                   watch[i], sk_owner_name(sk_registry_owner(&w->reg, idx)),
                   sk_registry_enabled(&w->reg, idx));
        }
    }
    if (!c->skill_registry_shadow) {
        /* P0 的自我保护：接管能力随 P1 上线前，shadow=0 也不生效。 */
        always("registry: shadow=0 requested, but THIS BUILD NEVER TAKES OVER "
               "(P0 delivers registry + shadow only; ownership lands in P1) -> shadow kept");
        c->skill_registry_shadow = 1;
    }
    aiw_registry_write_snapshot(w);

    /* ---- T9-29 P1：归属表（默认关；关着时连文件都不碰） ---- */
    if (c->skill_ownership_enabled) {
        char oj[512];
        char oerr[96];
        const char *dir = (c->ownership_dir[0] != '\0') ? c->ownership_dir : "/data/misc/tgz02";

        if (aiw_owner_json(&w->reg, oj, sizeof(oj)) <= 0) {
            always("ownership: cannot build the owner map -> ownership NOT started "
                   "(local skills stay on the pre-P1 path)");
        } else {
            oerr[0] = '\0';
            if (own_init(&w->own, dir, c->hook_build, w->reg.rules_hash,
                         sk_registry_factory_mask(&w->reg), oj, wu_now_ms(),
                         oerr, sizeof(oerr)) == 0) {
                w->own_on = 1;
                always("ownership: ACTIVE gen=%lld dir=%s activate_in=%dms lease=%dms owner=%s",
                       w->own.gen, dir, OWN_ACTIVATE_MS, OWN_LEASE_MS, oj);
            } else {
                w->own_on = 0;
                always("ownership: FAILED to write the table (%s) -> local skills will NOT "
                       "execute until this is fixed (I1: never double-execute)", oerr);
            }
        }
    } else {
        always("ownership: DISABLED (skill_ownership_enabled=0) -> no table, no ack, no gate");
    }
}

/* ---------------- Provider 调用与重试（P1-2） ---------------- */

/*
 * 一次尝试。返回值：
 *    0 = 成功（回答已入队（若启用）+ 已提交偏移并落盘）
 *   -1 = 本次失败，稍后重试（偏移不动、recent_ids 不动、成功计数不动）
 *        包括 P1-2 的"TTS 入队失败"：回答还没落到持久位置，绝不提交偏移
 *   -2 = 本次失败且已超过重试上限 -> 进入 error 状态，但仍继续重试，绝不跳过该事件
 *   -3 = Provider 成功但消费进度落盘失败（调用方必须停止消费）
 *   -4 = Provider 成功但前缀指纹推进失败（致命，调用方必须退出，码 6）
 */
static int provider_attempt(t6b_worker *w)
{
    t6b_reply rep;
    long long t0 = wu_now_ms();
    int rc;
    int nmsg = 0;
    char merr[CV_ERR_MAX];

    w->pend_attempts++;

    if (w->pend_silent) {
        /* T9-30：Hook 明确 pass（原厂会回答），而归属表说归 local —— 两侧不一致。
         * 这种情况下"说什么都是双答"，所以整条丢掉，只留一条错误级日志。 */
        int cr;

        always("ownership: event=%s dropped (hook passed; speaking would double-answer)",
               w->pend.event_id);
        (void)sc_on_request_result(&w->sc, w->pend.event_id, 1, wu_now_ms());
        cr = commit_event(w);
        if (cr == -2) return -4;
        if (cr != 0) return -3;
        return 0;
    }

    if (w->pend_refusal[0] != '\0') {
        /* T9-30：归属闸门拒绝了本地执行，且该意图归 local —— Hook 可能已经把原厂 NLU 丢了。
         * 这时唯一能保证"用户不是被静默无视"的办法就是**我们自己说一句**。
         * 走的是同一条 TTS 队列（幂等 + 偏移提交语义完全复用），不新开播报通道。 */
        memset(&rep, 0, sizeof(rep));
        snprintf(rep.text, sizeof(rep.text), "%s", w->pend_refusal);
        rep.text_bytes = (int)strlen(rep.text);
        rep.status = T6B_P_OK;
        rep.code = 0;
        rep.latency_ms = 0;
        nmsg = 0;
        always("ownership refusal to be spoken: event=%s reply_bytes=%d",
               w->pend.event_id, rep.text_bytes);
    } else if (w->pend_skill_id != 0) {
        /*
         * T8-14.1：本轮是自有技能请求 —— 不请求模型。
         * 执行前先做"这句话是不是已经说过了"的持久化探测：命中就直接终结并推进消费，
         * 既不重复执行技能，也不重复入队播报（重启后重扫同一 event 的安全网）。
         */
        const char *stage = NULL;

        memset(&rep, 0, sizeof(rep));
        if (tts_probe_stage(w, w->pend.event_id, &stage)) {
            w->st.sk_dedup++;
            always("skill skip (already enqueued stage=%s): event=%s skill=%s",
                   stage != NULL ? stage : "?", w->pend.event_id,
                   t8_skill_name((t8_skill_id)w->pend_skill_id));
            snprintf(w->st.sk_last_result, sizeof(w->st.sk_last_result), "dedup:%s",
                     t8_skill_name((t8_skill_id)w->pend_skill_id));
            /* 本轮不会再有播报事件 -> 会话请求在此终结（不伪造播放） */
            sc_on_request_result(&w->sc, w->pend.event_id, 1, wu_now_ms());
            {
                int cr = commit_event(w);
                if (cr == -2) return -4;
                if (cr != 0) return -3;
            }
            return 0;
        }
        (void)skill_run(w, &rep);
        nmsg = 0;
    } else {
        /* T7-01：先把"历史 + 本轮 user"拼成完整 messages 数组，再交给 Provider。
         * T7-03：system prompt 固定放在 messages[0]（不在历史里，因此不会被淘汰）；
         *        上下文关闭时 nmsg==1（只有本轮），行为与 T5-06C 完全一致。 */
        merr[0] = '\0';
        nmsg = cv_build_messages(&w->cv,
                                 (w->cfg.deepseek.system_prompt[0] != '\0')
                                     ? w->cfg.deepseek.system_prompt
                                     : T6B_DS_SYSTEM_PROMPT_DEFAULT,
                                 w->pend.text, w->msg_json, sizeof(w->msg_json),
                                 merr, sizeof(merr));
        if (nmsg <= 0) {
            w->st.provider_err++;
            snprintf(w->pend_error, sizeof(w->pend_error), "context build failed: %s",
                     merr[0] != '\0' ? merr : "no messages");
            t6b_status_note_error(&w->st, "context build failed: %s",
                                  merr[0] != '\0' ? merr : "no messages");
            return -1;
        }
        rc = t6b_provider_complete_msgs(&w->prov, w->msg_json, w->pend.text, &rep);

        if (rc != 0) {
            w->st.provider_err++;
            snprintf(w->pend_error, sizeof(w->pend_error), "%s", rep.message);
            t6b_status_note_error(&w->st, "provider unavailable: %s", rep.message);
            return -1;
        }
    }

    if (rep.status == T6B_P_OK) {
        /* T8-14.1：技能路径的"provider"就是技能本身，日志与计数器分开记，
         * 不让技能成功混进 provider_ok（否则观测上分不清是谁回答的） */
        int is_skill = (w->pend_skill_id != 0);
        const char *pname = is_skill ? "skill"
                                     : ((w->prov.ops != NULL) ? w->prov.ops->name : "none");

        if (is_skill) w->st.sk_ok++;
        else          w->st.provider_ok++;
        logf_(&w->cfg,
              "event id=%s seq=%lu pid=%lld text_bytes=%d -> provider=%s status=ok "
              "latency=%lldms reply_bytes=%d msgs=%d (attempt %d)",
              w->pend.event_id, w->pend.seq, w->pend.pid, w->pend.text_bytes,
              pname, rep.latency_ms, rep.text_bytes, nmsg, w->pend_attempts);
        if (w->prov_deepseek && !is_skill) {
            /* 真实调用的可核对事实：模型、HTTP 状态、curl 结果、耗时、响应字节数。
             * 不含 key、不含请求体、不含模型原文。 */
            always("deepseek ok: model=%s http=%d curl=%d latency=%lldms resp_bytes=%llu "
                   "reply_bytes=%d event=%s",
                   w->ds.cfg.model, w->ds.last_http_status, w->ds.last_curl_code,
                   w->ds.last_latency_ms, w->ds.last_resp_bytes, rep.text_bytes,
                   w->pend.event_id);
        }
        if (!is_skill) {
        /* T7-03：每轮可核对的请求结构（不含正文）：system 是否在首位、各角色条数 */
        always("request shape: event=%s system=1(role=system,bytes=%d) history_msgs=%d "
               "user_msgs=1 req_msgs=%d",
               w->pend.event_id,
               (int)strlen((w->cfg.deepseek.system_prompt[0] != '\0')
                               ? w->cfg.deepseek.system_prompt
                               : T6B_DS_SYSTEM_PROMPT_DEFAULT),
               (nmsg > 0) ? nmsg - 1 : 0, nmsg);
        }
        if (w->pend_stuck) {
            always("pending event cleared: id=%s after %d attempts; resuming normal pace",
                   w->pend.event_id, w->pend_attempts);
        }
        if (!is_skill) {
        /* T7-01：每轮可核对的请求规模（历史几条 + 本轮 1 条），mock/真实 Provider 都打 */
        always("provider reply: event=%s provider=%s req_msgs=%d history_msgs=%d "
               "latency=%lldms reply_bytes=%d",
               w->pend.event_id, pname, nmsg, (nmsg > 0) ? nmsg - 1 : 0,
               rep.latency_ms, rep.text_bytes);
        }
        w->pend_stuck = 0;
        w->pend_error[0] = '\0';
        {
            /* T5-06D：先把回答安全入队（按 event_id 幂等），再提交偏移。
             * 顺序是"先入队、后提交"，所以崩溃不会让已经回答过的内容无声无息消失。
             * P1-2：入队失败 = 这条回答还没有落到任何持久位置 → **不许提交偏移**，
             *       当前事件留在原地，走 Provider 重试/退避，回答会被重新请求。 */
            char terr[96];
            const char *stage = NULL;   /* T8-13.2：幂等命中的 TTS 阶段 */
            int q = tts_enqueue(w, &rep, terr, sizeof(terr), &stage);
            if (q > 0) {
                /* P1-2：tts_enqueue() 只负责持久化，成功计数由调用方记（1 = 新条目已落盘） */
                w->st.tts_queued++;
                always("tts queued: event=%s reply_bytes=%d queue=%s",
                       w->pend.event_id, rep.text_bytes, w->cfg.tts_queue);
                if (w->pend_skill_id != 0) {
                    always("skill tts queued: skill=%s event=%s",
                           t8_skill_name((t8_skill_id)w->pend_skill_id), w->pend.event_id);
                }
                /* T7-02：把"我刚让它播的文本"登记进回声过滤器的候选集 */
                ef_note_enqueue(&w->ef, w->pend.event_id, rep.text, wu_wall_ms());
                /* T7-04：回答已入队 = 会话进入 SPEAKING，播报结束后等用户追问 */
                (void)cs_on_queued(&w->cs, wu_now_ms());
                /* T8-13：真实事件 -> 会话控制中心（TTS 生命周期开始）。
                 * 情况 A：请求保持活动，等当前 request 对应的播放结束事件。
                 * T8-13.4：入口现在要求"当前活动请求本人"；归属不成立时返回 0，
                 * 只记一条可核对日志（播放本身由原厂 TtsExec 独立完成，不受影响）。 */
                if (!sc_on_tts_queued(&w->sc, w->pend.event_id, wu_now_ms())) {
                    always("tts queued but request NOT owned: event=%s state=%s active=%d "
                           "- state machine not promoted (playback unaffected)",
                           w->pend.event_id, sc_state_name(w->sc.state),
                           w->sc.request_active);
                }
            } else if (q == 0) {
                if (w->cfg.tts_queue[0] != '\0') {
                    w->st.tts_skipped++;
                    /* P1-2：幂等命中必须能在证据里看到（queue/inflight/done/failed 任一路径） */
                    always("tts skip (stage=%s): event=%s reply_bytes=%d queue=%s",
                           stage != NULL ? stage : "?",
                           w->pend.event_id, rep.text_bytes, w->cfg.tts_queue);
                    if (w->pend_skill_id != 0) w->st.sk_dedup++;
                    /* 幂等命中：这条回答本来就在队列/已播过，同样作为回声候选 */
                    ef_note_enqueue(&w->ef, w->pend.event_id, rep.text, wu_wall_ms());
                    /* T8-13.2 情况 C：幂等命中按阶段区分等待语义。
                     * done/failed = 该 event 不会再有播放结束事件 -> 请求终结
                     *               （成功语义，避免 request_active 永久挂着）；
                     * queue/inflight = TtsExec 稍后还会播并发布 playing/idle ->
                     *               进入 SPEAKING 并挂 5 倍安全截止，等真实播放事件推进。
                     * T8-13.4（审查发现的边界）：queue/inflight 原先只"保留等待"，既没有
                     * 进入 SPEAKING 也没有任何截止；而 sc_on_submit 给的 PROCESSING 没有
                     * 有效截止、sc_poll 也不处理 PROCESSING 超时 —— 一旦 TtsExec 不发布
                     * 对应播放事件，会话就永久停在 PROCESSING。这里接到与 q>0 相同的
                     * TTS 生命周期入口（SPEAKING + 5 倍安全截止），**不**当作已播放完成。 */
                    if (stage != NULL && (strcmp(stage, "done") == 0 ||
                                          strcmp(stage, "failed") == 0)) {
                        sc_on_request_result(&w->sc, w->pend.event_id, 1, wu_now_ms());
                    } else if (stage != NULL && (strcmp(stage, "queue") == 0 ||
                                                 strcmp(stage, "inflight") == 0)) {
                        /* 归属前置校验：必须是有活动请求、且 id 与本轮 pend 完全一致。
                         * 不一致时只记录异常，不推进状态、不伪造 SPEAKING。 */
                        if (!sc_request_owns(&w->sc, w->pend.event_id)) {
                            always("tts idempotent hit NOT owned (stage=%s): event=%s "
                                   "state=%s active=%d - staying put, no SPEAKING claimed",
                                   stage, w->pend.event_id,
                                   sc_state_name(w->sc.state), w->sc.request_active);
                        } else {
                            int acc = sc_on_tts_queued(&w->sc, w->pend.event_id, wu_now_ms());
                            always("tts idempotent hit (stage=%s): event=%s speaking=%d "
                                   "- waiting for real play event", stage,
                                   w->pend.event_id, acc);
                        }
                    } else {
                        /* stage 为空/未知：既不能猜"已播放"，也不能伪造 SPEAKING。
                         * 安全处理：按"本请求不会再有播放收尾"终结（回 LISTENING 并挂
                         * 关闭截止），把异常留在日志与错误计数里；若 TtsExec 之后确实
                         * 播了，其收尾事件会以 request_active=0 的迟到回调被过滤，不会
                         * 污染下一轮会话。 */
                        always("ANOMALY tts idempotent hit with unknown stage: event=%s "
                               "stage=%s - finalizing without claiming playback "
                               "(no fabricated SPEAKING)",
                               w->pend.event_id, stage != NULL ? stage : "(null)");
                        t6b_status_note_error(&w->st,
                                              "tts idempotent hit unknown stage: %s",
                                              stage != NULL ? stage : "(null)");
                        sc_on_request_result(&w->sc, w->pend.event_id, 1, wu_now_ms());
                    }
                }
            } else {
                w->st.tts_enqueue_failed++;
                t6b_status_note_error(&w->st, "tts enqueue failed: %s", terr);
                always("tts enqueue FAILED: event=%s reply_bytes=%d (%s); offset NOT advanced, "
                       "event kept and retried (no answer is dropped)",
                       w->pend.event_id, rep.text_bytes, terr);
                if (w->cfg.provider_retry_max > 0 && w->pend_attempts >= w->cfg.provider_retry_max) {
                    if (!w->pend_stuck) {
                        w->pend_stuck = 1;
                        snprintf(w->st.state, sizeof(w->st.state), "error");
                        always("event id=%s tts enqueue still failing after %d attempts (%s): "
                               "keeping it, no event will be skipped",
                               w->pend.event_id, w->pend_attempts, terr);
                    }
                    return -2;
                }
                return -1;
            }
        }
        if (w->cfg.tts_queue[0] == '\0') {
            /* 没有 TTS 队列 = 不会有播报：会话直接进入"等下一句"，避免卡在 SPEAKING */
            (void)cs_on_play_idle(&w->cs, wu_now_ms());
            /* T8-13.2 情况 B：Provider 成功但永远不会有播放事件 ->
             * 请求在此终结（sc 内部回 LISTENING 并挂超时窗口），绝不留下
             * request_active=1 卡在 PROCESSING。 */
            sc_on_request_result(&w->sc, w->pend.event_id, 1, wu_now_ms());
        }
        {
            int cr = commit_event(w);
            if (cr == -2) return -4;      /* 指纹推进失败：致命 */
            if (cr != 0) return -3;       /* 状态落盘失败 */
        }
        /*
         * T9-07：回答已入队、消费偏移已落盘 —— 现在把这轮"用户说了什么 + 回答是什么"
         * 发给产品 UI。放在偏移提交之后，所以正常运行时同一个 event_id 不会被发布两次；
         * 发布失败只记计数，不影响任何播报与消费语义。
         */
        aiw_ui_publish_turn(w, "turn", w->pend.session_id, w->pend.event_id,
                            w->pend.text, rep.text,
                            (w->pend_skill_id != 0) ? "skill" : "ai",
                            (w->pend_skill_id != 0)
                                ? t8_skill_name((t8_skill_id)w->pend_skill_id) : "",
                            rep.text_bytes, "ok", "");
        /*
         * T7-01：上下文提交放在"偏移已持久化"之后。
         *   - 只有走到这里才说明本轮真的成功了（Provider OK + 回答已入队 + 偏移已落盘）；
         *   - 放在偏移之后，是为了避免"提交失败 -> 重试同一条事件 -> 同一轮被追加两次"；
         *   - 崩溃窗口的代价只是这一轮不进历史，绝不会写进错误内容。
         */
        if (w->pend_skill_id == 0 && w->cv.cfg.enabled && rep.text_bytes > 0) {
            int cvc = cv_commit_turn(&w->cv, w->pend.text, rep.text);
            if (cvc == 0) {
                always("context commit: event=%s turns=%d msgs=%d file=%s",
                       w->pend.event_id, cv_turn_count(&w->cv), w->cv.count,
                       w->cv.cfg.file);
            } else if (cvc > 0) {
                always("context commit saved in memory only (write failed): event=%s msgs=%d "
                       "errors=%llu", w->pend.event_id, w->cv.count, w->cv.save_errors);
            } else {
                always("context commit rejected (invalid text): event=%s reply_bytes=%d",
                       w->pend.event_id, rep.text_bytes);
            }
        }
        reply_log_append(w, &rep);        /* 偏移已持久化，再记回答（宁可少一行，不重复） */
        return 0;
    }

    if (rep.status == T6B_P_TIMEOUT) {
        w->st.provider_timeout++;
        sc_note_timeout(&w->sc);          /* T8-13：请求超时计数（请求仍在重试，不迁移状态） */
        snprintf(w->pend_error, sizeof(w->pend_error), "%s", rep.message);
        t6b_status_note_error(&w->st, "provider timeout: %s", rep.message);
    } else {
        w->st.provider_err++;
        sc_note_timeout(&w->sc);          /* T8-13：请求失败计数 */
        snprintf(w->pend_error, sizeof(w->pend_error), "%s", rep.message);
        t6b_status_note_error(&w->st, "provider error: %s", rep.message);
    }

    logf_(&w->cfg,
          "event id=%s seq=%lu attempt %d failed: %s %s (offset NOT advanced, retrying)",
          w->pend.event_id, w->pend.seq, w->pend_attempts,
          t6b_pstatus_name(rep.status), rep.message);
    if (w->prov_deepseek) {
        always("deepseek failed: model=%s http=%d curl=%d class=%s latency=%lldms "
               "event=%s (offset NOT advanced)",
               w->ds.cfg.model, w->ds.last_http_status, w->ds.last_curl_code,
               w->ds.last_class, w->ds.last_latency_ms, w->pend.event_id);
    }

    if (w->cfg.provider_retry_max > 0 && w->pend_attempts >= w->cfg.provider_retry_max) {
        if (!w->pend_stuck) {
            w->pend_stuck = 1;
            snprintf(w->st.state, sizeof(w->st.state), "error");
            always("event id=%s stuck after %d attempts (%s)", w->pend.event_id,
                   w->pend_attempts, w->pend_error);
        }
        /* T7-06-R1：stuck 之后再给 EXTRA 次机会，仍失败就进死信并跳过，
         * 否则一个 503 会把后面所有事件（包括本地指令路由）一起堵死。 */
        if (w->cfg.provider_dead_letter &&
            w->pend_attempts >= w->cfg.provider_retry_max + T6B_DEAD_LETTER_EXTRA) {
            int drc = dead_letter_event(w);
            if (drc == 0) return -3;      /* 死信已落盘、偏移已提交：跳过该事件 */
            if (drc == -2) return -4;     /* 指纹推进失败：致命 */
            /* T7-09：-5 表示"写失败且回滚没确认"——绝不能当成可重试失败再写一次 */
            if (drc == -5) return -5;
            return -2;
        }
        return -2;
    }
    (void)t0;
    return -1;
}

static void schedule_retry(t6b_worker *w, int stuck)
{
    long long cap = (long long)(w->cfg.provider_backoff_max_ms > 0 ?
                                w->cfg.provider_backoff_max_ms : 2000);

    if (w->pend_backoff_ms <= 0)
        w->pend_backoff_ms = (w->cfg.provider_backoff_ms > 0 ? w->cfg.provider_backoff_ms : 200);
    else
        w->pend_backoff_ms *= 2;
    if (w->pend_backoff_ms > cap) w->pend_backoff_ms = cap;
    if (stuck && w->pend_backoff_ms < cap) w->pend_backoff_ms = cap;

    w->st.provider_retries++;
    w->pend_next_ms = wu_now_ms() + w->pend_backoff_ms;
}

/* ---------------- 主循环 ---------------- */

/* 提交一条"不需要 Provider 的记录"（重复/非法/超长），同时推进前缀指纹。
 * 0 = 可以继续；-1 = 致命（指纹推进失败），调用方必须带退出码 6 退出。 */
static int commit_skipped(t6b_worker *w, const char **exit_reason)
{
    if (t6b_reader_commit(&w->rd) != 0) {
        w->st.io_errors++;
        snprintf(w->st.state, sizeof(w->st.state), "error");
        t6b_status_note_error(&w->st, "prefix hash update failed: %s", w->rd.last_error);
        always("prefix hash update failed (%s): offset NOT advanced; stopping consumption",
               w->rd.last_error);
        *exit_reason = "identity_hash_failed";
        return -1;
    }
    w->pending_advances++;
    return 0;
}

/* ---------------- T7-04：路由 / 暂存门 / 会话 ---------------- */

static void tts_request_stop(t6b_worker *w, const char *why);
static void aiw_write_listen_hold(t6b_worker *w, int hold_ms, long long now_ms);
static void aiw_request_continuity(t6b_worker *w, long long now_ms, const char *why);

static int route_intent_enabled(const t6b_worker *w, ir_intent it)
{
    int bit = ir_route_bit(it);

    if (bit == 0) return 0;
    return (w->cfg.route_intents & bit) != 0;
}

/* UTF-8 安全截断：绝不把多字节字符切开（否则 text_chars 与上下文校验都会错） */
static void utf8_copy_trunc(char *dst, size_t cap, const char *src)
{
    size_t n;

    if (dst == NULL || cap == 0) return;
    if (src == NULL) { dst[0] = '\0'; return; }
    n = strlen(src);
    if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/*
 * 写"原厂放行"标记：TTS 守卫在 :core 里读它，用来判断某条原厂回答对应的是一条
 * route=native 的指令，于是放行而不是屏蔽。
 * 文件必须 0644（Worker 以 root 跑，:core 以 system 跑）；内容只有 session/意图，没有正文。
 *
 * T7-05：返回值必须可信。任一步失败（open/write/fsync/fchmod/rename/chmod/回读校验）
 * 都返回 -1，调用方据此**回退到 AI 回答**——绝不允许出现"Worker 以为放行了、
 * 守卫却把原厂回答拦掉"这种两边都没有回答的静默故障。
 * 返回值：0 = 标记已生效且回读一致；-1 = 失败（原因写在 st.route_publish_err）。
 */
static int route_publish(t6b_worker *w, const char *session, const char *event_id,
                         const ir_result *ir)
{
    char body[512];
    char tmp[T6B_PATH_MAX + 8];
    char esc_sess[(T6B_ID_MAX + 1) * 2];
    char esc_ev[(T6B_ID_MAX + 1) * 2];
    char check[64];
    char back[512];
    size_t back_len = 0;
    long long now = wu_wall_ms();
    long long seq;
    int fd;
    int n;
    int attempt;

    w->st.route_publish_err[0] = '\0';
    if (w->route_publish_path[0] == '\0') {
        /* 路由开着但标记路径为空 = 配置错误：不能"假装放行"，直接失败让调用方回退 */
        snprintf(w->st.route_publish_err, sizeof(w->st.route_publish_err), "no publish path");
        return -1;
    }

    seq = ++w->st.route_seq;
    wu_json_escape(esc_sess, sizeof(esc_sess), session);
    wu_json_escape(esc_ev, sizeof(esc_ev), event_id);
    n = snprintf(body, sizeof(body),
                 "{\"version\":2,\"seq\":%lld,\"wall_ms\":%lld,\"exp_ms\":%lld,"
                 "\"asr_session\":\"%s\",\"event_id\":\"%s\",\"intent\":\"%s\",\"rule\":\"%s\"}\n",
                 seq, now, now + T6B_ROUTE_SLACK_MS, esc_sess, esc_ev,
                 ir_intent_name(ir->intent), ir->rule);
    if (n < 0 || (size_t)n >= sizeof(body)) {
        snprintf(w->st.route_publish_err, sizeof(w->st.route_publish_err), "body too long");
        return -1;
    }
    snprintf(check, sizeof(check), "\"seq\":%lld", seq);
    snprintf(tmp, sizeof(tmp), "%s.tmp", w->route_publish_path);

    for (attempt = 1; attempt <= T7B_PUBLISH_TRIES; attempt++) {
        if (attempt > 1) {
            w->st.route_publish_retry++;
            (void)wu_sleep_ms(20);
        }
        if (attempt > 1) seq = w->st.route_seq;   /* 重试沿用同一个 seq，守卫不会看到跳号 */

        fd = wu_open_wo(tmp);
        if (fd < 0) {
            snprintf(w->st.route_publish_err, sizeof(w->st.route_publish_err),
                     "open tmp: %s", strerror(errno));
            continue;
        }
        if (wu_write_all(fd, body, (size_t)n) != 0) {
            snprintf(w->st.route_publish_err, sizeof(w->st.route_publish_err),
                     "write tmp: %s", strerror(errno));
            wu_close(fd);
            (void)wu_unlink(tmp);
            continue;
        }
        if (wu_fsync(fd) != 0) {
            snprintf(w->st.route_publish_err, sizeof(w->st.route_publish_err),
                     "fsync tmp: %s", strerror(errno));
            wu_close(fd);
            (void)wu_unlink(tmp);
            continue;
        }
#ifndef _WIN32
        /* 权限必须在 rename 之前设好：守卫是 system 用户，rename 之后再 chmod 存在
         * "短暂 0600" 的窗口，而且 chmod 失败时文件已经就位、错得更隐蔽。 */
        if (fchmod(fd, 0644) != 0) {
            snprintf(w->st.route_publish_err, sizeof(w->st.route_publish_err),
                     "fchmod tmp: %s", strerror(errno));
            wu_close(fd);
            (void)wu_unlink(tmp);
            continue;
        }
#endif
        if (wu_close(fd) != 0) {
            snprintf(w->st.route_publish_err, sizeof(w->st.route_publish_err),
                     "close tmp: %s", strerror(errno));
            (void)wu_unlink(tmp);
            continue;
        }
        if (wu_rename_replace(tmp, w->route_publish_path) != 0) {
            snprintf(w->st.route_publish_err, sizeof(w->st.route_publish_err),
                     "rename: %s", strerror(errno));
            (void)wu_unlink(tmp);
            continue;
        }
#ifndef _WIN32
        /* rename 之后按路径再确认一次：SELinux/挂载策略可能让 rename 成功但属性不对 */
        {
            struct stat sb;

            if (chmod(w->route_publish_path, 0644) != 0 ||
                stat(w->route_publish_path, &sb) != 0 ||
                (sb.st_mode & 0777) != 0644) {
                snprintf(w->st.route_publish_err, sizeof(w->st.route_publish_err),
                         "chmod/stat final: %s mode=%04o", strerror(errno),
                         (unsigned)((stat(w->route_publish_path, &sb) == 0) ?
                                    (sb.st_mode & 0777) : 0));
                continue;
            }
        }
#endif
        /* 回读校验：内容里必须能看到本次 seq —— 覆盖"写成功但被别的进程覆盖/清理"的情况 */
        back[0] = '\0';
        if (wu_read_file(w->route_publish_path, back, sizeof(back), &back_len) != 0 ||
            strstr(back, check) == NULL || strstr(back, esc_sess) == NULL) {
            snprintf(w->st.route_publish_err, sizeof(w->st.route_publish_err),
                     "verify readback failed (len=%d)", (int)back_len);
            continue;
        }
        w->st.route_publish_ok++;
        return 0;
    }

    w->st.route_publish_fail++;
    return -1;
}

static void uttq_push(t6b_worker *w, const ug_out *u, unsigned long seq)
{
    t6b_utt *slot;
    int idx;

    if (w->uttq_count >= T6B_UTT_QUEUE) {
        /* 正常语音下不会满（最多两条：一条旧的 + 一条新的）；真满了就丢最新的一条并计数，
         * 绝不覆盖还没处理的指令 */
        w->uttq_dropped++;
        always("utterance queue overflow (cap=%d): drop event=%s text_bytes=%d",
               T6B_UTT_QUEUE, u->first_event_id, (int)strlen(u->text));
        return;
    }
    idx = (w->uttq_head + w->uttq_count) % T6B_UTT_QUEUE;
    slot = &w->uttq[idx];
    memset(slot, 0, sizeof(*slot));
    utf8_copy_trunc(slot->text, sizeof(slot->text), u->text);
    snprintf(slot->event_id, sizeof(slot->event_id), "%s", u->first_event_id);
    snprintf(slot->session, sizeof(slot->session), "%s", u->session);
    slot->seq = seq;
    slot->merges = u->merges;
    slot->held_ms = u->held_ms;
    snprintf(slot->why, sizeof(slot->why), "%s", u->why);
    w->uttq_count++;
}

/*
 * 从暂存队列取一条"完整 utterance"，此时才做本地意图判定（T7-05）。
 * 返回 1 = 已按 route=native 交给原厂（不建 pend，不需要模型）；
 *      0 = 已建 pend（route=ai，等 Provider 处理）；
 *     -1 = 队列空。
 *
 * 为什么要等到这里才判定：ASR 经常把一句话拆成两条 final
 * （"音量调到" + "百分之十"）。如果在 ug_feed 之前就判定，第一段可能已经命中
 * 本地路由被提前提交，后半句就永远跟不上，用户听到的是"调音量到了百分之十"这种
 * 中间态。放到暂存门放出**完整 utterance**之后判定，才保证"一段话只判一次、
 * 只执行一次"，也不会出现原厂和 AI 双回答。
 */
/*
 * T8-14.1：这一条完整 utterance 要不要由自有技能接管。
 *
 * 三条同时成立才接管（否则一律返回 0，保持原厂路由/大模型原路）：
 *   1) skill_dispatch_enabled=1（默认关）；
 *   2) 意图位在 route_intents 里被启用，且参数完整（ir_complete）；
 *   3) 该意图能翻译成技能请求，且这个技能**已注册**（没注册的绝不在生产路径上产生 NOIMPL）。
 *
 * 返回技能 id（>0）= 接管；0 = 不接管。命中时同时把 t8_skill_req 填好给调用方。
 */
static int skill_claim_id(const t6b_worker *w, const char *session, const ir_result *ir,
                          int classified, t8_skill_req *out)
{
    t8_skill_req req;

    if (w == NULL || !w->cfg.skill_dispatch) return 0;
    if (!classified || ir == NULL || !ir->complete) return 0;
    /* T8-14.2：device.status 是"纯自有"意图，没有原厂 route 位，因此它的门槛不是
     * route_intents 而是自己的独立开关；开关关闭时整条判定直接不成立（回落 AI）。 */
    if (ir->intent == IR_DEVICE_STATUS) {
        if (!w->cfg.skill_device_status) return 0;
    } else if (ir->intent == IR_ALARM) {
        /* T9-16：闹钟走自有技能（无 route 位），开关独立于 route_intents */
        if (!w->cfg.skill_alarm_enabled) return 0;
    } else if (ir->intent == IR_MUSIC) {
        /* T9-25：音乐走自有播放器（无 route 位），开关独立于 route_intents */
        if (!w->cfg.skill_music_enabled) return 0;
    } else if (!route_intent_enabled(w, ir->intent)) {
        return 0;
    }
    if (!t8_skill_from_intent((int)ir->intent, ir->arg, session, &req)) return 0;
    if (req.id <= T8_SK_NONE || req.id >= T8_SK_MAX) return 0;
    if (w->sk.entry[req.id].exec == NULL) return 0;      /* 未注册：回落到原厂/AI */
    if (out != NULL) *out = req;
    return (int)req.id;
}

/* T9-30：这条意图要不要交给原厂（并写放行标记）。
 * 归属表生效时以 owner 为准（factory 才放行）；否则完全沿用旧逻辑，行为与 T9-26 一致。
 * 注意：Shadow 模式（reg_active 但没有 ownership）必须走旧逻辑 —— Shadow 的定义是不改行为。 */
static int aiw_route_to_factory(t6b_worker *w, ir_intent it, int classified)
{
    if (!classified) return 0;
    if (w->own_on && w->own.active) {
        const char *id = NULL;

        return (sk_registry_owner_of_intent(&w->reg, it, &id) == SK_OWN_FACTORY);
    }
    return w->cfg.route_native && route_intent_enabled(w, it);
}

/* ---------------- T9-40：大模型统一意图识别 ----------------
 *
 * 位置：ASR 文本 -> 这里 -> 结构化意图（intent / skill_id / 参数）-> 既有技能派发、归属闸门、
 * 原厂放行标记。模型只负责"听懂"，执行永远由本地注册表与技能回调完成。
 *
 * 三条不能破的线：
 *   1) 模型只能选注册表里存在且启用的 skill_id；owner 一律取自注册表，模型写的只进日志；
 *   2) 模型失败/超时/坏 JSON/未注册技能/非法参数：**不猜**，回兼容关键词路径；关键词也不认
 *      就落到 AI 回答或追问（T9-40 §5.5）；
 *   3) 这一层不产生任何执行动作，只产出路由结果。
 */

static void aiw_llm_ctx_note(t6b_worker *w, const char *text)
{
    int slot;

    if (w == NULL || text == NULL || text[0] == '\0') return;
    slot = w->llm_hist_next % 3;
    utf8_copy_trunc(w->llm_hist[slot], sizeof(w->llm_hist[slot]), text);
    w->llm_hist_next = (w->llm_hist_next + 1) % 3;
    if (w->llm_hist_n < 3) w->llm_hist_n++;
}

static int aiw_llm_ctx_render(const t6b_worker *w, char *out, size_t cap)
{
    size_t o = 0;
    int i, n, start, take;

    if (out == NULL || cap < 8) return 0;
    out[0] = '\0';
    if (w == NULL || w->cfg.llm_intent_max_ctx <= 0 || w->llm_hist_n <= 0) return 0;
    take = w->llm_hist_n;
    if (take > w->cfg.llm_intent_max_ctx) take = w->cfg.llm_intent_max_ctx;
    if (take > 3) take = 3;
    start = (w->llm_hist_next - take + 3) % 3;
    for (i = 0; i < take; i++) {
        const char *t = w->llm_hist[(start + i) % 3];

        n = snprintf(out + o, cap - o, "%s人: %s", o ? "\n" : "", t);
        if (n < 0 || (size_t)n >= cap - o) { out[o] = '\0'; return (int)o; }
        o += (size_t)n;
    }
    if (w->llm_last_skill[0] != '\0') {
        n = snprintf(out + o, cap - o, "\n上轮执行: %s", w->llm_last_skill);
        if (n > 0 && (size_t)n < cap - o) o += (size_t)n;
    }
    return (int)o;
}

/* 返回 0 = 没有模型结论（调用方保留关键词结果）
 *      1 = 有结论（ir/classified 已改写；skill_id=none 时 classified=0 交给 AI）
 *      2 = 要追问（pend_refusal 已写好一句话，不执行任何技能） */
static int aiw_llm_stage(t6b_worker *w, const t6b_utt *slot, ir_result *ir, int *classified)
{
    static char cat[LII_CATALOG_MAX];
    static char prompt[LII_PROMPT_MAX];
    static char esc[LII_PROMPT_MAX * 2];
    static char msgs[LII_PROMPT_MAX * 2 + 64];
    static char resp[4096];
    char hist[256];
    lii_result r;
    mcall_meta meta;
    size_t rlen = 0;
    long long t0;
    int rc, n;

    if (w == NULL || slot == NULL || ir == NULL || classified == NULL) return 0;
    if (!w->cfg.llm_intent_enabled && !w->cfg.llm_intent_shadow) return 0;
    if (w->reg.count <= 0) {
        always("llm intent: registry not initialised -> keyword path (model may not invent skills)");
        return 0;
    }
    if (sk_registry_catalog_text(&w->reg, cat, sizeof(cat)) < 0) {
        always("llm intent: catalog build failed -> keyword path");
        return 0;
    }
    (void)aiw_llm_ctx_render(w, hist, sizeof(hist));
    aiw_llm_ctx_note(w, slot->text);          /* 上下文总是记录，模型失败也一样 */
    if (lii_build_prompt(cat, hist, slot->text, prompt, sizeof(prompt)) < 0) {
        always("llm intent: prompt too long -> keyword path");
        return 0;
    }
    wu_json_escape(esc, sizeof(esc), prompt);
    n = snprintf(msgs, sizeof(msgs), "[{\"role\":\"user\",\"content\":\"%s\"}]", esc);
    if (n < 0 || (size_t)n >= sizeof(msgs)) {
        always("llm intent: message too long -> keyword path");
        return 0;
    }

    memset(&meta, 0, sizeof(meta));
    mcall_meta_init(&meta);
    t0 = wu_now_ms();
    rc = mp_send_text(&w->mp, msgs, resp, sizeof(resp), &rlen, &meta);
    t0 = wu_now_ms() - t0;
    w->llm_last_ms = t0;
    w->llm_calls++;

    if (rc != 0) {
        w->llm_fallback++;
        always("llm intent: event=%s model FAILED ms=%lld http=%d class=%s detail=%s "
               "-> keyword fallback (no guessing)", slot->event_id, t0, meta.http_status,
               meta.err_class[0] != '\0' ? meta.err_class : "-",
               meta.err_detail[0] != '\0' ? meta.err_detail : "-");
        return 0;
    }
    if (w->cfg.llm_intent_timeout_ms > 0 && t0 > w->cfg.llm_intent_timeout_ms) {
        w->llm_fallback++;
        always("llm intent: event=%s TOO SLOW ms=%lld budget=%dms -> keyword fallback",
               slot->event_id, t0, w->cfg.llm_intent_timeout_ms);
        return 0;
    }

    lii_parse(resp, &w->reg, w->cfg.llm_intent_min_conf, &r);
    if (!r.ok) {
        w->llm_reject++;
        always("llm intent: event=%s REJECT reason=%s skill=%s intent=%s ms=%lld "
               "-> keyword fallback (model output is not trusted)", slot->event_id,
               r.error, r.skill_id[0] != '\0' ? r.skill_id : "-",
               r.intent[0] != '\0' ? r.intent : "-", t0);
        return 0;
    }

    if (w->cfg.llm_intent_shadow && !w->cfg.llm_intent_enabled) {
        always("llm intent SHADOW: event=%s ms=%lld model_skill=%s model_intent=%s conf=%d "
               "clarify=%d keyword_intent=%s keyword_ruled=%d (behaviour unchanged)",
               slot->event_id, t0, r.skill_id, r.intent[0] != '\0' ? r.intent : "-",
               r.confidence_pm, r.need_clarify, ir_intent_name(ir->intent), *classified);
        return 0;
    }

    w->llm_ok++;
    if (r.need_clarify) {
        w->llm_clarify++;
        utf8_copy_trunc(w->pend_refusal, sizeof(w->pend_refusal), r.clarify);
        always("llm intent: event=%s CLARIFY conf=%d ms=%lld -> asking, nothing executed",
               slot->event_id, r.confidence_pm, t0);
        return 2;
    }
    if (strcmp(r.skill_id, "none") == 0) {
        *classified = 0;
        w->llm_last_skill[0] = '\0';
        always("llm intent: event=%s skill=none intent=%s conf=%d ms=%lld -> AI path",
               slot->event_id, r.intent[0] != '\0' ? r.intent : "-", r.confidence_pm, t0);
        return 1;
    }
    if (!lii_to_ir(&r, &w->reg, ir)) {
        w->llm_reject++;
        always("llm intent: event=%s REJECT cannot map skill=%s to a route (intent=%s) ms=%lld",
               slot->event_id, r.skill_id, r.intent[0] != '\0' ? r.intent : "-", t0);
        return 0;
    }
    *classified = 1;
    snprintf(w->llm_last_skill, sizeof(w->llm_last_skill), "%s", r.skill_id);
    if (r.query[0] != '\0') utf8_copy_trunc(w->llm_query, sizeof(w->llm_query), r.query);
    always("llm intent: event=%s skill=%s intent=%s rule=%s arg=%s query=%s conf=%d owner=%s "
           "(model_owner_ignored=%d) ms=%lld -> route=skill", slot->event_id, r.skill_id,
           r.intent[0] != '\0' ? r.intent : "-", ir->rule, ir->arg[0] != '\0' ? ir->arg : "-",
           r.query[0] != '\0' ? r.query : "-", r.confidence_pm, sk_owner_name(r.owner),
           r.model_owner_suggested, t0);
    return 1;
}

static int uttq_pop_to_pend(t6b_worker *w, long long now_ms)
{
    t6b_utt *slot;
    size_t n;
    ir_result ir;
    t8_skill_req sk_req;
    int classified;
    int sk_id = 0;

    if (w->uttq_count <= 0) return -1;
    slot = &w->uttq[w->uttq_head];
    w->uttq_head = (w->uttq_head + 1) % T6B_UTT_QUEUE;
    w->uttq_count--;

    /* T8-13.3 真机修复：session_text 移到路由判定之前 —— native 指令（time 等）
     * 也是真实会话事件，同样要被状态机看到（此前 native 路径 bypass 了状态机） */
    (void)sc_on_session_text(&w->sc, slot->session, slot->event_id, now_ms);

    /* ---- T8-14.1：自有技能优先（只在显式开启且技能已注册时接管） ---- */
    memset(&sk_req, 0, sizeof(sk_req));
    w->pend_refusal[0] = '\0';           /* T9-30：新事件先清掉上一条的拒绝话术 */
    w->pend_silent = 0;
    classified = ir_classify(slot->text, &ir);
    /* T9-40：大模型统一意图识别（主路径）。模型只给"理解结果"，执行仍在本地：
     * 它产出的仍是 ir（intent/rule/arg），后面 skill_claim_id / 归属闸门 / 放行标记
     * 一行都没变。返回 2 = 追问，此时不执行任何技能，只把话说出来。 */
    w->llm_query[0] = '\0';
    {
        /* T9-40 的**时序例外**：原厂能力（音量/天气/闹钟/关屏/播放控制）必须由原厂按它自己的
         * 时钟回答 —— 真机实测：模型要 3 秒，原厂 2 秒就把答案播了，守卫那时还没看到我们的
         * 放行标记，于是把原厂答案 DROP 掉（11:08:04 "没问题，音量调到30了" 被丢，音量没生效）。
         * 所以这一类保持既有快路径（关键词判定 -> 立刻发布行标记），模型只旁路观察；
         * 其余（本地技能 / AI 能力）全部走大模型主路径。 */
        const char *fid = NULL;
        int factory_first = 0;

        if (classified && w->reg_active &&
            sk_registry_owner_of_intent(&w->reg, ir.intent, &fid) == SK_OWN_FACTORY) {
            factory_first = 1;
        }
        if (factory_first) {
            sk_id = skill_claim_id(w, slot->session, &ir, classified, &sk_req);
            /* 只有模型真的开着时这条日志才有意义（"这次省掉了一次模型调用"）；
             * 关闭时一行都不打，日志里才能干净地看出"没有模型参与"。 */
            if (w->cfg.llm_intent_enabled || w->cfg.llm_intent_shadow) {
                w->llm_skipped_factory++;
                always("llm intent: event=%s skipped (factory-owned intent=%s rule=%s skill=%s) -> "
                       "fast native path keeps the factory answer on its own clock",
                       slot->event_id, ir_intent_name(ir.intent), ir.rule,
                       fid != NULL ? fid : "-");
            }
        } else if (aiw_llm_stage(w, slot, &ir, &classified) == 2) {
            sk_id = 0;
        } else {
            sk_id = skill_claim_id(w, slot->session, &ir, classified, &sk_req);
        }
    }

    /* T9-29 P1：归属闸门。归属表生效时必须先证明"hook 会 TAKE 且这一条归我"，
     * 否则不执行（I1 不双执行）。拒绝后不硬造回答：让后面的 native/AI 分支去接手，
     * 这与 T9_28 "不静默" 的要求一致。 */
    /* T9-40：大模型这次调用会把主循环阻塞 2-4 秒，心跳可能因此变旧，归属闸门的
     * "租约还剩 2 个心跳" 就会把这条指令拒掉（真机 11:00:14 why=lease）。执行前先续一次租，
     * 心跳本身有时间间隔保护，这里不会变成"每条都写盘"。 */
    if (w->own_on) (void)own_heartbeat(&w->own, now_ms);

    if (w->own_on && sk_id != 0) {
        const char *why = NULL;
        long long oms = wu_now_ms();

        if (!own_can_exec(&w->own, slot->event_id, oms, &why)) {
            const char *rid = NULL;
            sk_owner ow = sk_registry_owner_of_intent(&w->reg, ir.intent, &rid);

            w->own_gate_skip++;
            sk_id = 0;
            if (why != NULL && strcmp(why, "pass") == 0) {
                /* 表说归 local，Hook 却说 pass —— 两侧表不一致。保持"不双答"：
                 * 整条丢掉（原厂那边会回答），并把这件事记成错误级别日志。 */
                w->pend_silent = 1;
                always("ownership INCONSISTENT: event=%s owner=local but hook PASSED "
                       "(table mismatch?) -> dropping the event to avoid a double answer",
                       slot->event_id);
            } else if (ow == SK_OWN_LOCAL) {
                /* 关键：归属是 local 意味着 Hook 很可能已经 TAKE（原厂 NLU 已丢）。
                 * 我们这时不执行，就必须自己说一句 —— 否则就是静默丢指令（T9-30 §P1.6）。 */
                snprintf(w->pend_refusal, sizeof(w->pend_refusal),
                         "这个功能现在还没准备好，我暂时做不了，稍后再试");
                always("ownership GATE: event=%s rejected (%s) -> SPEAKING a refusal "
                       "(hook may have already dropped the factory NLU; silence is not allowed)",
                       slot->event_id, why != NULL ? why : "?");
            } else {
                always("ownership GATE: event=%s rejected (%s) -> fell through to %s",
                       slot->event_id, why != NULL ? why : "?", sk_owner_name(ow));
            }
            always("ownership chain: event=%s session=%s intent=%s owner=%s skill=%s gen=%lld "
                   "rules_hash=%08lx ack_state=%s why=%s",
                   slot->event_id, slot->session, ir_intent_name(ir.intent), sk_owner_name(ow),
                   rid != NULL ? rid : "-", w->own.gen, w->reg.rules_hash & 0xFFFFFFFFUL,
                   w->own.ack_state, why != NULL ? why : "?");
        }
    }
    /* T9-25：音乐技能没接管（开关关掉 / 没注册）时，把 IR_MUSIC 退回 IR_MEDIA。
     * 于是"播放/暂停/下一首"重新走上"放行给原厂"的老路径，行为与加音乐之前一致。
     * T9-31 修复：闸门已经决定"不执行并说出来"（pend_refusal）或"静默丢弃"（pend_silent）时，
     * 绝不能再转 native —— 那会变成"我们说一句 + 原厂再说一句"的双答。 */
    if (sk_id == 0 && !w->pend_silent && w->pend_refusal[0] == '\0' &&
        classified && ir.intent == IR_MUSIC) {
        ir.intent = IR_MEDIA;
        snprintf(ir.rule, sizeof(ir.rule), "%s", "music.fallback_media");
    }
    /* ---- T9-29 P0：注册表 Shadow 比对 ----
     * 只回答一个问题：注册表"如果接管"会选哪个技能？和现有引擎的结论一样吗？
     * 无论结果如何都不改变执行路径（本构建不具备接管能力，见 aiw_registry_init）。
     * 差异计数 reg_diff 就是 P1 要消掉的工作量，也是"归属与执行是否一致"的仪表。 */
    if (w->reg_active) {
        int ridx = sk_registry_claim(&w->reg, ir.intent, ir.arg);
        int reg_local = (ridx >= 0) && sk_registry_enabled(&w->reg, ridx) &&
                        (sk_registry_owner(&w->reg, ridx) == SK_OWN_LOCAL);
        int eng_local = (sk_id != 0);
        const char *rid = (ridx >= 0) ? sk_registry_at(&w->reg, ridx)->id : "-";

        if (reg_local && !eng_local) {
            w->reg_diff++;
            always("registry SHADOW diff(+reg): event=%s intent=%s arg=%s registry=%s "
                   "engine=none (shadow only, nothing changed)",
                   slot->event_id, ir_intent_name(ir.intent),
                   ir.arg[0] != '\0' ? ir.arg : "-", rid);
        } else if (!reg_local && eng_local) {
            w->reg_diff++;
            always("registry SHADOW diff(-reg): event=%s intent=%s engine=%s registry=none "
                   "(shadow only, nothing changed)",
                   slot->event_id, ir_intent_name(ir.intent),
                   t8_skill_name((t8_skill_id)sk_id));
        } else if (reg_local) {
            w->reg_hits++;
            if (ridx >= 0) w->reg.rt[ridx].claims++;
            always("registry SHADOW match: event=%s intent=%s skill=%s",
                   slot->event_id, ir_intent_name(ir.intent), rid);
        }
    }

    if (sk_id != 0) {
        /* 接管：本条不再写原厂放行标记、也不进大模型；由 pend 上的技能 id 决定执行者 */
        w->st.sk_claimed++;
        snprintf(w->st.sk_last_skill, sizeof(w->st.sk_last_skill), "%s",
                 t8_skill_name((t8_skill_id)sk_id));
        snprintf(w->st.sk_last_result, sizeof(w->st.sk_last_result), "claimed:%s",
                 t8_skill_name((t8_skill_id)sk_id));
        always("route=skill skill=%s event=%s session=%s rule=%s arg=%s "
               "(native routing skipped for this utterance)",
               t8_skill_name((t8_skill_id)sk_id), slot->event_id, slot->session,
               ir.rule, ir.arg[0] != '\0' ? ir.arg : "-");
    }

    /* ---- T7-05 ①：完整 utterance 到手，先看能不能交给原厂 ---- */
    if (sk_id == 0 && !w->pend_silent && w->pend_refusal[0] == '\0' &&
        aiw_route_to_factory(w, ir.intent, classified)) {
        /* T7-05-R1 ①：识别到意图 != 参数完整。
         * "音量调到百分之" 这种（数量被 ASR 截断）不允许写放行标记，否则原厂会按
         * 自己的理解把音量设成 100。改成交给模型澄清，并且**不**记入 last_native_text，
         * 免得后面那句完整的指令被当成重复吞掉。 */
        if (!ir.complete) {
            w->st.route_incomplete_ai++;
            snprintf(w->st.route_last, sizeof(w->st.route_last),
                     "route=ai (incomplete %s note=%s) event=%s session=%s",
                     ir_intent_name(ir.intent), ir.note[0] != '\0' ? ir.note : "-",
                     slot->event_id, slot->session);
            always("route=ai INCOMPLETE intent=%s rule=%s note=%s event=%s session=%s "
                   "text_bytes=%d (parameters not complete; ask the model instead of "
                   "executing a partial command)",
                   ir_intent_name(ir.intent), ir.rule,
                   ir.note[0] != '\0' ? ir.note : "-", slot->event_id, slot->session,
                   (int)strlen(slot->text));
        } else {
            /* T7-05-R2 ②：重复判定改成"事件身份"，不再用文本 + 时间窗。
             * 真机 537 条 asr_final 全量统计：event_id 0 条重复、session 每次识别
             * 一个、seq 单调。所以：
             *   event_id 相同 / (session+seq+文本) 相同 -> 同一条 final 重复投递；
             *   其余（含"文本一模一样但 event_id 不同"）一律执行。
             * 这样"用户连说两遍调大音量"、"播放周杰伦" -> "播放周杰伦的新歌" 都不会
             * 被吞；代价是原厂把同一句话重新识别成新 final 时会多答一次，报告里
             * 明确写明了这个限制。 */
            t7dup_key dk;
            t7dup_verdict dv;

            t7dup_key_set(&dk, slot->event_id, slot->session, slot->text, (long long)slot->seq);
            dv = t7dup_check(&w->dedup, &dk);
            if (dv != T7DUP_NEW) {
                w->st.route_dup_dropped++;
                always("route=native SKIP duplicate (%s): event=%s session=%s seq=%lu "
                       "intent=%s text_bytes=%d",
                       t7dup_verdict_name(dv), slot->event_id, slot->session, slot->seq,
                       ir_intent_name(ir.intent), (int)strlen(slot->text));
                t7dup_note(&w->dedup, &dk);
                return 1;
            }
            if (route_publish(w, slot->session, slot->event_id, &ir) == 0) {
                w->st.route_native++;
                t7dup_note(&w->dedup, &dk);
                /* T9-36：音量指令归原厂，播放器不再碰音量（提示文件已删除） */
                /* 下面三个字段只用于状态展示（去重已改成事件身份判定） */
                utf8_copy_trunc(w->last_native_text, sizeof(w->last_native_text), slot->text);
                w->last_native_ms = now_ms;
                w->last_native_intent = (int)ir.intent;
                switch (ir.intent) {
                case IR_VOLUME:     w->st.route_volume++; break;
                case IR_WEATHER:    w->st.route_weather++; break;
                case IR_SCREEN_OFF: w->st.route_screen_off++; break;
                case IR_SCREEN_ON:  w->st.route_screen_on++; break;
                case IR_MEDIA:      w->st.route_media++; break;
                case IR_STOP:       w->st.route_stop++; break;
                case IR_TIME:       w->st.route_time++; break;
                default: break;
                }
                if (ir.intent == IR_STOP) {
                    /* 打断类：先把声音停掉，再让原厂回一句 */
                    tts_request_stop(w, "route=native intent=stop");
                }
                /* T8-15：停止/退出 = 结束当前连续对话（下一句要重新唤醒）。
                 * 只收束我们自己的对话状态，原厂照常执行它的音量/媒体/退出动作。 */
                if (ir.intent == IR_STOP || ir.intent == IR_EXIT) {
                    /* T8-15.3：退出语不是一个对话轮次（否则 rounds_done 会比实际多 1）。 */
                    if (ir.intent == IR_EXIT) sc_note_exit_turn(&w->sc);
                    always("dialog end by voice: intent=%s (rounds_done=%d followup_rounds=%lu "
                           "followup_total=%lu exit_turns=%lu)",
                           ir_intent_name(ir.intent), w->sc.round, w->sc.followup_rounds,
                           w->sc.followup_rounds_total, w->sc.exit_turns);
                    sc_on_session_end(&w->sc,
                                      ir.intent == IR_EXIT ? "user exit (route=native exit)"
                                                           : "user stop (route=native stop)",
                                      now_ms);
                    /* T8-15.3：退出/停止必须压过自动续听 —— 写一个带截止时间的
                     * "别再开麦"标记，守卫读到就跳过自动触发。 */
                    aiw_write_listen_hold(w, ir.intent == IR_EXIT ? 60000 : 20000, now_ms);
                    /* T8-15.5：同时撤掉本机还在排队的续听请求 —— 否则"原厂指令 ->
                     * 1.2 s 后开麦"会在用户已经说了停止/退出之后才落地（迟到开麦）。
                     * 守卫侧还有 hold 兜底，这里是第一道闸。 */
                    if (w->native_relisten_due_ms > 0 || w->native_rel_waiting) {
                        always("native command: pending re-listen cancelled by %s "
                               "(due_in=%lld ms waiting=%d)",
                               ir_intent_name(ir.intent),
                               w->native_relisten_due_ms > 0
                                   ? w->native_relisten_due_ms - now_ms : -1,
                               w->native_rel_waiting);
                    }
                    w->native_relisten_due_ms = 0;
                    w->native_rel_waiting = 0;
                }
                snprintf(w->st.route_last, sizeof(w->st.route_last),
                         "route=native intent=%s rule=%s arg=%s session=%s seq=%lld",
                         ir_intent_name(ir.intent), ir.rule, ir.arg, slot->session,
                         w->st.route_seq);
                always("route=native intent=%s rule=%s arg=%s event=%s seq=%lu session=%s "
                       "text_bytes=%d merges=%d held_ms=%lld publish_seq=%lld "
                       "(factory answers; AI worker does not)",
                       ir_intent_name(ir.intent), ir.rule, ir.arg, slot->event_id, slot->seq,
                       slot->session, (int)strlen(slot->text), slot->merges, slot->held_ms,
                       w->st.route_seq);
                /* T9-17-R6（用户要求）：所有原厂指令都不再补续听。
                 * 续听 = startTalk，会把原厂正在播的答案打断：天气十几秒、音量/时间两三秒、
                 * 媒体播放直接切歌。用户明确要求「音量/时间/开关屏/放音乐都不要续听」，
                 * 所以这里统一不排队；要继续说就重新唤醒（原厂会话窗口本身不受影响）。 */
                always("native command (%s): no re-listen (it would cut the factory answer)",
                       ir_intent_name(ir.intent));
                return 1;
            } else {
                /* ---- T7-05 ②：标记没写成功 -> 不能静默跳过 AI，改走模型 ---- */
                w->st.route_fallback_ai++;
                always("route=native FALLBACK to ai: intent=%s event=%s session=%s reason=%s "
                       "(guard would drop the factory answer, so the model must answer)",
                       ir_intent_name(ir.intent), slot->event_id, slot->session,
                       w->st.route_publish_err[0] != '\0' ? w->st.route_publish_err : "publish failed");
            }
        }
    }

    memset(&w->pend, 0, sizeof(w->pend));
    w->pend.version = 1;
    snprintf(w->pend.rec, sizeof(w->pend.rec), "%s", "asr_final");
    snprintf(w->pend.event_type, sizeof(w->pend.event_type), "%s", "asr_final");
    snprintf(w->pend.event_id, sizeof(w->pend.event_id), "%s", slot->event_id);
    snprintf(w->pend.session_id, sizeof(w->pend.session_id), "%s", slot->session);
    snprintf(w->pend.text, sizeof(w->pend.text), "%s", slot->text);
    n = strlen(w->pend.text);
    w->pend.text_bytes = (int)n;
    w->pend.text_chars = wu_utf8_count(w->pend.text, n);
    w->pend.is_final = 1;
    w->pend.seq = slot->seq;
    w->pend.received_at_ms = now_ms;
    w->pend.recv_at_ms = now_ms;

    w->have_pend = 1;
    w->pend_attempts = 0;
    w->pend_stuck = 0;
    w->pend_backoff_ms = 0;
    w->pend_next_ms = 0;
    w->pend_error[0] = '\0';
    /* T8-14.1：本轮由谁执行（0 = Provider，>0 = 技能 id）。跨重试保留同一个值。 */
    w->pend_skill_id = sk_id;
    /* T9-16：闹钟技能需要原文做时间解析；其他技能 text 置空即可 */
    if (sk_id != 0) {
        snprintf(w->pend_skill_text, sizeof(w->pend_skill_text), "%s", slot->text);
    } else {
        w->pend_skill_text[0] = 0;
    }
    /* T9-38：技能的**结构化参数**必须一起带进 pend。真机 bug：music.ctrl 的
     * arg=pause/next/prev 只出现在日志里，skill_run() 重新建请求时丢掉了它，于是
     * "暂停"/"下一曲"全都退化成 "play"（放"我喜欢"歌单）。这里跨重试保留同一个值。 */
    if (sk_id != 0 && ir.arg[0] != '\0') {
        snprintf(w->pend_skill_arg, sizeof(w->pend_skill_arg), "%s", ir.arg);
    } else {
        w->pend_skill_arg[0] = 0;
    }

    /* T8-13：真实事件 -> 会话控制中心。route=ai 的 pend 建立即登记 AI 请求；
     * 若上一请求尚未终结，这里会打断并顶替（sc_on_submit 内部处理 stale）。 */
    (void)sc_on_submit(&w->sc, slot->event_id, now_ms);
    (void)cs_on_submit(&w->cs, now_ms);
    if (sk_id == 0) {
        w->st.route_ai++;
        snprintf(w->st.route_last, sizeof(w->st.route_last),
                 "route=ai event=%s session=%s merges=%d held_ms=%lld why=%s",
                 slot->event_id, slot->session, slot->merges, slot->held_ms, slot->why);
        always("route=ai event=%s seq=%lu session=%s merges=%d held_ms=%lld why=%s "
               "text_bytes=%d session_state=%s",
               slot->event_id, slot->seq, slot->session, slot->merges, slot->held_ms, slot->why,
               (int)n, cs_state_name(w->cs.state));
    } else {
        /* T8-14.1：技能请求不占 route.ai（那是"交给大模型"的计数），单独可观测 */
        snprintf(w->st.route_last, sizeof(w->st.route_last),
                 "route=skill event=%s session=%s skill=%s",
                 slot->event_id, slot->session, t8_skill_name((t8_skill_id)sk_id));
        always("route=skill event=%s seq=%lu session=%s skill=%s text_bytes=%d",
               slot->event_id, slot->seq, slot->session,
               t8_skill_name((t8_skill_id)sk_id), (int)n);
    }
    return 0;
}

/* 播报状态轮询：playing -> idle 时进入 WAIT_NEXT（连续对话的等待窗口） */
static void play_state_poll(t6b_worker *w, long long now_ms)
{
    char path[T6B_PATH_MAX];
    char buf[768];
    size_t len = 0;
    int playing;
    char ev[SC_ID_MAX];
    char outcome[32];
    int cs_listening_context;

    if (w->cfg.tts_queue[0] == '\0') return;

    join_path(path, sizeof(path), w->cfg.tts_queue, "play.public.json");
    if (wu_read_file(path, buf, sizeof(buf), &len) != 0) return;
    if (strstr(buf, "\"playing\"") != NULL) playing = 1;
    else if (strstr(buf, "\"idle\"") != NULL) playing = 0;
    else return;

    w->play_playing = playing;
    w->play_known = 1;

    cs_listening_context = (w->cs.state == CS_SPEAKING || w->cs.state == CS_PROCESSING);
    if (!playing && cs_listening_context) {
        (void)cs_on_play_idle(&w->cs, now_ms);
        if (w->cs.state == CS_WAIT_NEXT) {
            always("session: state=WAIT_NEXT turns=%d followups=%d wait=%dms "
                   "(follow-up works only if factory keeps the listen session alive)",
                   w->cs.turns, w->cs.followups, w->cfg.session.timeout_ms);
        }
    }
    /* T8-13.3 真机修复：sc 的事件归属自己判断，不依赖 cs 状态。
     * 此前这里的 cs-state 守卫会在 cs 先超时关闭（CLOSED）后把真实播放 idle
     * 挡在门外，sc 卡死在 SPEAKING。event_id 归属由 sc_on_play_state 负责。 */
    ev[0] = '\0';
    outcome[0] = '\0';
    (void)sc_json_str(buf, len, "event_id", ev, sizeof(ev));
    (void)sc_json_str(buf, len, "last_outcome", outcome, sizeof(outcome));
    (void)sc_on_play_state(&w->sc, playing, ev, outcome, now_ms);
}

static void gate_hold_flush(t6b_worker *w)
{
    char err[96];

    if (w->gate_hold_path[0] == '\0') return;
    err[0] = '\0';
    if (ug_hold_save(&w->ug, w->gate_hold_path, err, sizeof(err)) != 0) {
        always("gate hold save failed: %s", err[0] != '\0' ? err : "unknown");
    }
}

static void session_poll(t6b_worker *w, long long now_ms)
{
    int before = w->cs.state;

    (void)cs_poll(&w->cs, now_ms);
    if (before == CS_WAIT_NEXT && w->cs.state != CS_WAIT_NEXT) {
        always("session: state=%s (%s) turns=%d followups=%d (back to wake-word standby)",
               cs_state_name(w->cs.state), w->cs.last_detail, w->cs.turns, w->cs.followups);
    }
}

/* T8-15.3：把"别再自动开麦"的截止时间写给 native 守卫（libtg_ttsguard 的自动续听）。
 * 两边用的是同一个 CLOCK_MONOTONIC，所以直接写绝对毫秒。
 * 写失败只记日志、不改对话行为：守卫读不到就不拦，安全方向是"少开麦"而不是"多开麦"。 */
static void aiw_write_listen_hold(t6b_worker *w, int hold_ms, long long now_ms)
{
    char path[T6B_PATH_MAX];
    char buf[64];
    FILE *f;

    join_path(path, sizeof(path),
              (w->cfg.state_dir[0] != '\0') ? w->cfg.state_dir : T6B_STATE_DIR_DEFAULT,
              "listen_hold");
    snprintf(buf, sizeof(buf), "%lld\n", now_ms + (long long)hold_ms);
    f = fopen(path, "w");
    if (f == NULL) {
        always("listen hold: cannot write %s - native auto-listen will not be suppressed", path);
        return;
    }
    fputs(buf, f);
    fclose(f);
    always("listen hold: auto-listen suppressed for %d ms -> %s", hold_ms, path);
}

/* T8-15.6：开机作用域清理。
 * listen_hold 里存的是"CLOCK_MONOTONIC 毫秒 + 时长"，重启后单调时钟回零，上一开机的
 * 截止时间就变成一个几天后的未来值，守卫会把自动续听一直按 "stop/exit hold" 丢掉。
 * 守卫侧已按 tg_hold_value_stale() 忽略这种值；worker 启动时顺手把它删掉，让磁盘状态
 * 和现实一致（否则日志里永远躺着一条假 hold）。 */
static void aiw_clear_stale_hold(t6b_worker *w)
{
    char path[T6B_PATH_MAX];
    char buf[64];
    long long until = 0;
    FILE *f;

    join_path(path, sizeof(path),
              (w->cfg.state_dir[0] != '\0') ? w->cfg.state_dir : T6B_STATE_DIR_DEFAULT,
              "listen_hold");
    f = fopen(path, "r");
    if (f == NULL) return;
    if (fgets(buf, sizeof(buf), f) == NULL) {
        fclose(f);
        return;
    }
    fclose(f);
    until = strtoll(buf, NULL, 10);
    if (tg_hold_value_stale(until, wu_now_ms())) {
        if (unlink(path) == 0) {
            always("listen hold: removed stale expiry %lld (written before this boot)", until);
        }
    }
}

/* T8-15.3：向 native 守卫"请求开麦"（守卫轮询这个文件里的数字，变化即触发一次）。
 * 只写数字、不需要守卫回写，方向与 listen_hold 一致（worker 写 / 守卫读）。
 * T8-15.5：改成"临时文件 + rename"原子替换。旧的 fopen(...,"w") 会先把文件截断，
 * 守卫若正好读在截断与写入之间就会读到空文件；虽然守卫侧已经加了合法性校验，
 * 写侧也不该生产半截内容（双重保险，且 host 压测可证）。 */
static void aiw_request_continuity(t6b_worker *w, long long now_ms, const char *why)
{
    long long seq;

    w->native_relisten_requests++;
    /* 序号严格递增：同一毫秒内连发两次也必须是两个不同序号，否则守卫会把第二次当成重复请求 */
    seq = (now_ms > w->native_req_seq) ? now_ms : (w->native_req_seq + 1);
    w->native_req_seq = seq;
    w->native_rel_req_ms = now_ms;
    w->native_rel_waiting = 1;
    if (tg_req_write_atomic(T8_CONT_REQ_FILE, seq) != 0) {
        w->native_rel_waiting = 0;
        always("continuity request: cannot write %s - device will not re-listen (errno=%d)",
               T8_CONT_REQ_FILE, errno);
        return;
    }
    always("continuity request: seq=%lld sent (%s) n=%lu - waiting for factory session",
           seq, why, w->native_relisten_requests);
}

/* 让 TTS 执行器立刻停播（并作废 queue/inflight 里还没播的项）。
 * 机制是 T5-06D 就有的：TtsExec 每轮扫描 <tts_queue>/control/stop，见到就调原厂
 * stopTts(-1) 并跳过后续项。这里只负责把"该停了"这件事写下去。 */
static void tts_request_stop(t6b_worker *w, const char *why)
{
    char path[T6B_PATH_MAX];
    int fd;

    if (w->cfg.tts_queue[0] == '\0') return;
    join_path(path, sizeof(path), w->cfg.tts_queue, "control/stop");
    if (wu_file_size(path) >= 0) return;          /* 已经有未处理的 stop 请求，别重复写 */
    fd = wu_open_wo(path);
    if (fd < 0) {
        always("tts stop request failed (%s): %s", why != NULL ? why : "-", path);
        return;
    }
    if (wu_write_all(fd, why != NULL ? why : "stop", strlen(why != NULL ? why : "stop")) != 0) {
        wu_close(fd);
        wu_unlink(path);
        always("tts stop request write failed: %s", path);
        return;
    }
    wu_close(fd);
    always("tts stop requested (%s)", why != NULL ? why : "-");
}

/*
 * T9-08B-R2：受控停止（唯一入口，带目标 tts_id）。
 *
 * 用户按"停止播报"时 UI 只做一件事：往 Inbox 写 {"kind":"stop","tts_id":N}。UI 不再自己调
 * 原厂 method=5 —— 否则"让它停"就有两个互相独立的来源，执行器可能先看到原厂的 status=3
 * 而把这一条当成普通错误重播，这正是 T9-08B 的缺陷。停止的最终决定只发生在执行器里，
 * 因为只有它知道自己此刻在播哪一条。
 *
 * 这里负责把目标 id 落到 <tts_queue>/control/stop：
 *     stop_tts_id=<id>
 *     why=<原因>
 * 执行器在"当前条目的播放轮询"里读这个文件：id 匹配才调原厂 stopTts(id)，并把本条记成
 * stopped（终态、不重试）；不匹配就丢掉这条请求，绝不停错下一条。
 *
 * 返回 0 = 控制文件已落盘（可以给 UI 回成功回执），-1 = 写不下去（必须拒绝这个请求）。
 */
static int tts_request_stop_id(t6b_worker *w, const char *why, long tts_id)
{
    char path[T6B_PATH_MAX];
    char body[192];
    char whybuf[96];
    char existing[256];
    size_t n = 0, i, o = 0;
    int fd, len;

    if (w == NULL || w->cfg.tts_queue[0] == '\0') return -1;
    if (tts_id <= 0 || tts_id > TI_MAX_TTS_ID) return -1;
    join_path(path, sizeof(path), w->cfg.tts_queue, "control/stop");

    /* 原因字段进的是同一个文本文件：换行/回车一律压成空格，别让它在文件里造出第二行 */
    for (i = 0; why != NULL && why[i] != '\0' && o + 1 < sizeof(whybuf); i++) {
        char c = why[i];
        whybuf[o++] = (c == '\n' || c == '\r') ? ' ' : c;
    }
    whybuf[o] = '\0';
    if (o == 0) snprintf(whybuf, sizeof(whybuf), "%s", "ui stop");

    /*
     * 已经有一个未处理的停止请求时不要瞎覆盖：
     *   - 旧的是"全局停止"（文件里没有 stop_tts_id 行）→ 它已经涵盖本次请求，保持不动即算成功；
     *   - 旧的是"单条停止"（用户连按了几下）→ 以最新的目标覆盖，否则后一次按键会被前一次的
     *     目标挡住，最后一条永远等不到停止。
     */
    existing[0] = '\0';
    if (wu_read_file(path, existing, sizeof(existing), &n) == 0 && n > 0) {
        if (strstr(existing, "stop_tts_id=") == NULL) {
            always("tts stop: a global stop is already pending (id=%ld is covered by it)", tts_id);
            return 0;
        }
        (void)wu_unlink(path);
    }

    len = snprintf(body, sizeof(body), "stop_tts_id=%ld\nwhy=%s\n", tts_id, whybuf);
    if (len <= 0 || (size_t)len >= sizeof(body)) return -1;
    fd = wu_open_wo(path);
    if (fd < 0) {
        always("tts stop request failed (id=%ld): cannot open %s", tts_id, path);
        return -1;
    }
    if (wu_write_all(fd, body, (size_t)len) != 0) {
        wu_close(fd);
        (void)wu_unlink(path);
        always("tts stop request write failed (id=%ld): %s", tts_id, path);
        return -1;
    }
    wu_close(fd);
    always("tts stop requested id=%ld (%s)", tts_id, whybuf);
    return 0;
}

/* 播报中来了新的一句话：先打断当前播报（真人对话里用户插话优先），再正常走路由。 */
static void interrupt_if_speaking(t6b_worker *w)
{
    int playing = 0;

    if (w->cfg.tts_queue[0] == '\0') return;
    if (w->cs.state == CS_SPEAKING) playing = 1;
    if (!playing) {
        char path[T6B_PATH_MAX];
        char buf[768];
        size_t len = 0;

        join_path(path, sizeof(path), w->cfg.tts_queue, "play.public.json");
        if (wu_read_file(path, buf, sizeof(buf), &len) == 0 &&
            strstr(buf, "\"playing\"") != NULL) {
            playing = 1;
        }
    }
    if (!playing) return;
    w->st.interrupts++;
    always("interrupt: playback stopped for a new utterance (session_state=%s)",
           cs_state_name(w->cs.state));
    /* T8-13：真实事件 -> 会话控制中心（用户打断当前播报/处理） */
    sc_on_interrupt(&w->sc, wu_now_ms());
    tts_request_stop(w, "new utterance");
}

/*
 * T8-15：原厂会话事件观察（factory talk tap）。
 *
 * 只读 state_dir/factory_talk.log（由脚本侧的 logcat 生产者写入），从中取出原厂
 * SessionManager 自己打的真实日志行，喂给会话控制中心：
 *   onStartTalk   -> 唤醒成功（带 sessionId）：last_wake_ms/device_listening 变成真实值
 *   onListenStart -> 开始录音
 *   onStopTalk    -> 本轮 EOU（**不**结束对话，只说明这一轮录音停了）
 *
 * 边界：这是"读日志"，不是"注入回调"。tap 关闭、文件不存在、格式不认识时一律什么都不做
 * （状态机保持"未接入"语义：last_wake_ms/device_listening 为 0），绝不猜。
 */
static void factory_tap_poll(t6b_worker *w, long long now_ms)
{
    tt_event ev[TT_BATCH_MAX];
    char err[128];
    int n;
    int i;

    if (!w->cfg.factory_talk_tap || w->tap_path[0] == '\0') return;

    err[0] = '\0';
    n = tt_poll(&w->tap, w->tap_path, ev, TT_BATCH_MAX, err, sizeof(err));
    if (n < 0) {
        if (!w->tap_err_logged) {
            always("talk tap: not readable (%s) - device_listening stays unobserved", err);
            w->tap_err_logged = 1;
        }
        return;
    }
    if (w->tap_err_logged) {
        always("talk tap: readable again (%s)", w->tap_path);
        w->tap_err_logged = 0;
    }
    for (i = 0; i < n; i++) {
        switch (ev[i].kind) {
        case TT_EV_WAKE:
            if (w->native_rel_waiting && ev[i].wake_type == 1 &&
                now_ms - w->native_rel_req_ms <= 5000) {
                w->native_rel_waiting = 0;
                always("continuity request: CONFIRMED by factory session=%s (+%lld ms)",
                       ev[i].session, now_ms - w->native_rel_req_ms);
            }
            sc_on_factory_wake(&w->sc, ev[i].session, now_ms);
            always("factory wake (onStartTalk): session=%s wake_type=%d listening=%d round=%d",
                   ev[i].session[0] != '\0' ? ev[i].session : "?",
                   ev[i].wake_type, w->sc.device_listening, w->sc.round);
            break;
        case TT_EV_LISTEN_START:
            sc_on_factory_listen_start(&w->sc, now_ms);
            always("factory listen start (onListenStarted): listening=1 round=%d", w->sc.round);
            break;
        case TT_EV_TALK_STOP:
            sc_on_factory_talk_stop(&w->sc, now_ms);
            /* 注意口径：EOU 不是对话结束。续听窗口仍然有效，等下一句（若原厂续期）。 */
            always("factory stop talk (EOU round=%d reason=%d): listening=0, dialog stays open",
                   w->sc.round, ev[i].stop_reason);
            break;
        case TT_EV_LISTEN_STOP:
            sc_on_factory_talk_stop(&w->sc, now_ms);
            break;
        case TT_EV_EXIT_TALK:
            sc_on_factory_exit_talk(&w->sc, now_ms);
            always("factory exit talk (platform session closed, round=%d): dialog stays open, "
                   "relisten_armed=%d", w->sc.round, sc_is_relisten_armed(&w->sc));
            break;
        default:
            break;
        }
    }
}

/*
 * T8-15：会话生命周期一拍。
 *   1) sc_poll：FOLLOWUP/INTERRUPTED/LISTENING 到期 -> CLOSING -> IDLE；
 *   2) 对话收束（第一次看到 CLOSING）时做两件事：
 *      - ctx_valid 归零（上下文不再属于任何对话）；
 *      - 配置要求时清空 conv_context（默认不清：保持 T7-01 的跨唤醒上下文）。
 *   3) 每拍把 ctx_valid 与 conv_context 的真实内容对齐（有历史且对话未结束才算有效）。
 */
static void session_lifecycle_poll(t6b_worker *w, long long now_ms)
{
    int prev = w->sc_prev_state;
    int now;

    /* T8-15.3：原厂指令执行完之后补一次开麦请求。
     * 为什么必须在这里补：音量/静音/媒体这类指令是**原厂自己执行**的，我方不播 TTS，
     * 而 native 守卫的自动续听只认"我方 TTS 播完" —— 不补这一步，用户调完音量再说话
     * 就再也没有人开麦（真机复现过）。 */
    if (w->native_relisten_due_ms > 0 && now_ms >= w->native_relisten_due_ms) {
        w->native_relisten_due_ms = 0;
        if (w->cfg.continuous_dialog && w->sc.state != SC_IDLE && w->sc.state != SC_CLOSING) {
            aiw_request_continuity(w, now_ms, "after native command");
        } else {
            always("native command: dialog already closed - no re-listen requested");
        }
    }
    /* T8-15.4：请求是否真的换来了原厂一段新会话 —— 只看"发了 startTalk"不算数 */
    if (w->native_rel_waiting && now_ms - w->native_rel_req_ms > 5000) {
        w->native_rel_waiting = 0;
        always("continuity request: NOT confirmed within 5000 ms (guard deferred/dropped; "
               "see tgt log for req seq reason)");
    }

    (void)sc_poll(&w->sc, now_ms);
    now = w->sc.state;

    if (now != prev) {
        if (now == SC_CLOSING && prev != SC_CLOSING) {
            always("dialog closed: reason=%s rounds_done=%d followup_rounds=%lu "
                   "max_round=%d listening=%d followup_rounds_total=%lu exit_turns=%lu",
                   w->sc.end_reason[0] != '\0' ? w->sc.end_reason : "-",
                   w->sc.round, w->sc.followup_rounds, w->sc.max_round_seen,
                   w->sc.device_listening, w->sc.followup_rounds_total, w->sc.exit_turns);
            if (w->cfg.session_ctx_clear_on_close) {
                (void)cv_clear(&w->cv);
                w->st.context_messages = 0;
                w->st.context_turns = 0;
                always("context cleared at dialog close (session_ctx_clear_on_close=1)");
            }
        }
        w->sc_prev_state = now;
    }

    (void)sc_set_ctx_valid(&w->sc,
                           (now != SC_IDLE && now != SC_CLOSING) && w->cv.count > 0);
}

static int worker_loop(t6b_worker *w, const char **exit_reason)
{
    long long started = wu_now_ms();
    long long backoff_ms = 0;
    char err[192];

    *exit_reason = "unknown";
    w->last_activity_ms = started;

    while (!g_stop) {
        t6b_event ev;
        const char *reason = NULL;
        const char *field = NULL;
        int rc;

        /* 0) 运行上限：无论是否卡在重试里都必须生效（否则 --max-runtime-ms 会被重试饿死） */
        if (w->cfg.max_events > 0 && (long long)w->st.events_processed >= w->cfg.max_events) {
            *exit_reason = "max_events";
            return 0;
        }

        /* 0.5) T7-01：运行中清空上下文的请求（run_ai_worker.sh clear-context 写这个文件） */
        if (w->clear_path[0] != '\0' && wu_file_size(w->clear_path) >= 0) {
            (void)cv_clear(&w->cv);
            always("context cleared on request: file=%s (running worker, memory + file)",
                   w->cv.cfg.file);
            (void)wu_unlink(w->clear_path);
            w->st.context_messages = 0;
            w->st.context_turns = 0;
        }
        if (w->cfg.max_runtime_ms > 0 && wu_now_ms() - started >= w->cfg.max_runtime_ms) {
            *exit_reason = "max_runtime";
            return 0;
        }

        /* 0.8) T7-04：会话超时 / 播报状态 / 暂存门到期 / 待提交队列。
         *      顺序很重要：先让"到期的东西"进队列，再统一提交，保证同一句话只提一次。 */
        session_poll(w, wu_now_ms());
        play_state_poll(w, wu_now_ms());
        factory_tap_poll(w, wu_now_ms());          /* T8-15：原厂唤醒/EOU 事件（只读 tap） */
        session_lifecycle_poll(w, wu_now_ms());    /* T8-15：sc_poll + 对话收束后处理 */
        if (!w->have_pend) {
            ug_out ugo;

            if (ug_poll(&w->ug, wu_now_ms(), &ugo) == UG_RELEASE) {
                gate_hold_flush(w);
                uttq_push(w, &ugo, 0);
                snprintf(w->st.gate_last_detail, sizeof(w->st.gate_last_detail), "%s",
                         w->ug.last_detail);
                continue;
            }
            if (w->uttq_count > 0) {
                (void)uttq_pop_to_pend(w, wu_now_ms());
                continue;
            }
        }

        /* 1) 有待处理事件：先把它处理完（成功前不读下一条） */
        if (w->have_pend) {
            /* T7-09：死信回滚失败后的持久化故障状态。
             * 这里**不调用 provider_attempt**，因此不会再追加死信，也不会读下一条、不推进 offset。
             * 只周期刷新状态文件，等人工处理（处理方式见 DEPLOY/report：删 dead_letter.fault.json）。 */
            if (w->pend_dl_fault) {
                if (wu_now_ms() - w->last_status_ms >= w->cfg.status_interval_ms)
                    publish_status(w, "dead_letter_failed");
                (void)wu_sleep_ms(200);
                continue;
            }
            if (wu_now_ms() < w->pend_next_ms) {
                if (wu_now_ms() - w->last_status_ms >= w->cfg.status_interval_ms) {
                    publish_status(w, w->pend_stuck ? "error" : "running");
                }
                (void)wu_sleep_ms(20);
                continue;
            }
            rc = provider_attempt(w);
            if (rc == 0) {
                w->have_pend = 0;
                w->pend_attempts = 0;
                w->pend_backoff_ms = 0;
                w->pend_next_ms = 0;
                if (w->st.state_persist_failed == 0)
                    snprintf(w->st.state, sizeof(w->st.state), "running");
            } else if (rc == -1) {
                schedule_retry(w, 0);
            } else if (rc == -2) {
                schedule_retry(w, 1);
            } else if (rc == -3) {
                /* 死信已写、偏移已提交（dead_letter_event 内部做的）：清 pending 继续 */
                w->have_pend = 0;
                w->pend_attempts = 0;
                w->pend_backoff_ms = 0;
                w->pend_next_ms = 0;
                w->pend_stuck = 0;
                w->st.dead_lettered++;
                sc_on_request_result(&w->sc, w->pend.event_id, 0, wu_now_ms());
                snprintf(w->st.state, sizeof(w->st.state), "running");
            } else if (rc == -5) {
                /* T7-09：死信写失败且回滚未确认 —— 文件尾部状态不确定。
                 * 保持 pending、闩住追加、不推进 offset、不静默跳过；状态里留完整现场。 */
                w->pend_dl_fault = 1;
                w->pend_stuck = 1;
                /* T8-13.2：死信闩锁 = 该请求永久放弃。Worker 停止消费直到故障解除，
                 * 会话控制状态必须同步清理，绝不留下 request_active=1 的永久悬挂。 */
                sc_force_close(&w->sc, "dead_letter_failed latch", wu_now_ms());
                snprintf(w->st.state, sizeof(w->st.state), "dead_letter_failed");
                w->st.dead_letter_failed = 1;
                always("worker: persistent fault (dead_letter_failed) latched for event %s "
                       "seq=%lu; no further dead-letter append and no offset advance "
                       "until the fault marker is resolved",
                       w->pend.event_id, w->pend.seq);
                publish_status(w, "dead_letter_failed");
            } else if (rc == -4) {
                /* 指纹推进失败：偏移没有前进，必须停止消费（不许退化成只比 inode） */
                *exit_reason = "identity_hash_failed";
                return 6;
            } else {
                /* Provider 成功但进度没落盘：不许继续读下一条 */
                if (state_persist_recover(w) != 0) {
                    *exit_reason = "state_persist_failed";
                    return 5;
                }
                w->have_pend = 0;
                w->pend_attempts = 0;
                w->pend_backoff_ms = 0;
                w->pend_next_ms = 0;
                snprintf(w->st.state, sizeof(w->st.state), "running");
                w->st.state_persist_failed = 0;
            }
            continue;
        }

        /* 2) 读下一条记录 */
        err[0] = '\0';
        rc = t6b_reader_next(&w->rd, &ev, &reason, &field, err, sizeof(err));

        if (rc == 1) {
            backoff_ms = 0;
            w->st.lines_read++;

            if (t6b_state_has_recent(&w->state, ev.event_id)) {
                w->st.duplicates++;
                logf_(&w->cfg, "duplicate event_id=%s seq=%lu (skipped, counted)",
                      ev.event_id, ev.seq);
                if (commit_skipped(w, exit_reason) != 0) return 6;
            } else {
                w->st.events_accepted++;
                /* seq 缺口必须先记账：这条记录无论是被回声过滤、本地路由还是暂存门消费掉，
                 * seq 都已经"到达并处理"，不能再被算成缺口。 */
                gap_report(w, &ev);
                /* T7-02：播报回声 / 无指令过滤必须在建 pend 之前判定——
                 * 被丢弃的事件按"合法但不处理"提交偏移，绝不让它进入 Provider，
                 * 也不让它把上下文、TTS 队列再推一遍（否则就是自问自答）。 */
                {
                    int verdict = ef_check(&w->ef, ev.text, wu_wall_ms());
                    if (verdict != EF_KEEP) {
                        if (verdict == EF_DROP_ECHO) w->st.echo_dropped_echo++;
                        else w->st.echo_dropped_nocmd++;
                        always("echo filter: drop event=%s seq=%lu reason=%s (%s) text_bytes=%d",
                               ev.event_id, ev.seq, ef_reason_name(verdict),
                               w->ef.last_reason_text, ev.text_bytes);
                        if (commit_skipped(w, exit_reason) != 0) return 6;
                        continue;
                    }
                    w->st.echo_kept = w->ef.kept;
                    w->st.echo_seen = w->ef.seen;
                    w->st.echo_window_hits = w->ef.window_hits;
                    w->st.echo_kept_in_window = w->ef.kept_in_window;
                    if (w->ef.last_reason_text[0] != '\0') {
                        logf_(&w->cfg, "echo filter: keep event=%s seq=%lu (%s)",
                              ev.event_id, ev.seq, w->ef.last_reason_text);
                    }
                }
                /* T7-04：用户插话优先——播报中来了新指令，先停播再处理，
                 * 否则"暂停/停止"只能排队等在长回答后面（实测就是这样）。 */
                interrupt_if_speaking(w);

                /* T7-05：本地意图判定不再放在这里。
                 * ASR 会把一句话拆成两条 final（"音量调到" + "百分之十"），在这里判定等于
                 * 用半句话做路由决策。判定统一挪到 uttq_pop_to_pend()：只有暂存门放出
                 * 完整 utterance 之后才分类，一段话只判一次、只执行一次。 */

                /* T7-04 功能四：ASR 暂存门。
                 * 命中暂存时偏移立即提交（文本已经在内存 + 落盘槽里），
                 * 到期后由主循环 0.8 段取出，交给 uttq_pop_to_pend() 判定路由。 */
                {
                    ug_out ugo;
                    int g = ug_feed(&w->ug, ev.session_id, ev.event_id, ev.text,
                                    wu_now_ms(), &ugo);

                    w->st.gate_seen = w->ug.seen;
                    w->st.gate_held = w->ug.held;
                    w->st.gate_released = w->ug.released;
                    w->st.gate_merged = w->ug.merged;
                    w->st.gate_cross_merged = w->ug.cross_merged;
                    w->st.gate_dropped_dup = w->ug.dropped_dup;
                    w->st.gate_restored = w->ug.restored;
                    w->st.gate_fast_released = w->ug.fast_released;
                    snprintf(w->st.gate_last_detail, sizeof(w->st.gate_last_detail), "%s",
                             w->ug.last_detail);
                    gate_hold_flush(w);

                    if (g == UG_HELD) {
                        if (w->cfg.verbose) {
                            logf_(&w->cfg, "gate: hold event=%s session=%s (%s)",
                                  ev.event_id, ev.session_id, w->ug.last_detail);
                        }
                        if (commit_skipped(w, exit_reason) != 0) return 6;
                        continue;
                    }
                    if (g == UG_DROP) {
                        always("gate: drop fragment event=%s session=%s (%s)",
                               ev.event_id, ev.session_id, w->ug.last_detail);
                        if (commit_skipped(w, exit_reason) != 0) return 6;
                        continue;
                    }
                    /* UG_RELEASE：交出来的是（可能是合并后的）完整指令；
                     * 当前这条事件的文本已经被门吸收，所以偏移同样提交。 */
                    uttq_push(w, &ugo, ev.seq);
                    if (commit_skipped(w, exit_reason) != 0) return 6;
                    continue;
                }
            }
        } else if (rc == 0) {
            backoff_ms = 0;
        } else if (rc == -2) {
            snprintf(w->st.last_invalid, sizeof(w->st.last_invalid), "%s:%s",
                     reason != NULL ? reason : "invalid", field != NULL ? field : "-");
            always("skip invalid record at offset %lld: %s (field=%s)",
                   w->rd.off, reason != NULL ? reason : "invalid", field != NULL ? field : "-");
            if (commit_skipped(w, exit_reason) != 0) return 6;
        } else if (rc == -3) {
            always("skip oversize record at offset %lld (limit=%d bytes)",
                   w->rd.off, w->rd.max_record);
            if (commit_skipped(w, exit_reason) != 0) return 6;
        } else if (rc == -4) {
            /* 前缀指纹无法核对：不许当作"没变化"继续跑，直接停止 */
            snprintf(w->st.state, sizeof(w->st.state), "error");
            t6b_status_note_error(&w->st, "prefix verify failed: %s", err);
            always("prefix verify failed (%s): stopping consumption", err);
            *exit_reason = "identity_verify_failed";
            return 6;
        } else {
            t6b_status_note_error(&w->st, "events read error: %s", err);
            backoff_ms = (backoff_ms == 0) ? 200 : (backoff_ms * 2);
            if (backoff_ms > 2000) backoff_ms = 2000;
        }

        if (rc != -1 && w->pending_advances >=
                       (w->cfg.state_sync_every > 0 ? w->cfg.state_sync_every : 1)) {
            if (state_save(w, "sync") != 0) {
                if (state_persist_recover(w) != 0) {
                    *exit_reason = "state_persist_failed";
                    return 5;
                }
            }
        }

        if (wu_now_ms() - w->last_status_ms >= w->cfg.status_interval_ms) {
            publish_status(w, "running");
        }

        /* T9-06: the UI submit channel is serviced on every loop pass (no-op when disabled) */
        aiw_inbox_poll(w);
        /* T9-08C: pick up a model config the App just saved (no-op when unchanged) */
        aiw_model_poll(w);
        /* T9-29 P1: renew the ownership lease (no-op unless ownership is on and 2 s passed) */
        if (w->own_on) (void)own_heartbeat(&w->own, wu_now_ms());
        /* T9-07R1: answer one queued UI text question through the provider (no-op when idle) */
        aiw_text_turn(w);
        /* T9-07: refresh the UI status snapshot (throttled inside; no-op when disabled) */
        aiw_ui_publish_status(w, 0);
        /* T9-55: keep our own processes out of lmkd's first pick (needs root; no-op otherwise) */
        aiw_oom_pin_tick(wu_now_ms());
        /* T9-56: 内存吃紧时先放 page cache；平时每 5 分钟留一行内存水位 */
        aiw_mem_guard_tick(wu_now_ms());

        if (rc == 0) {
            if (w->cfg.idle_exit_ms > 0 && wu_now_ms() - w->last_activity_ms >= w->cfg.idle_exit_ms) {
                *exit_reason = "idle_timeout";
                return 0;
            }
            /* 无完整记录：睡一轮；被信号打断时尽快回到循环顶部 */
            (void)wu_sleep_ms((long long)(w->cfg.poll_ms > 0 ? w->cfg.poll_ms : 50));
        } else if (rc == -1) {
            (void)wu_sleep_ms(backoff_ms > 0 ? backoff_ms : 200);
        }
    }

    *exit_reason = "signal";
    return 0;
}

/* ---------------- 入口 ---------------- */

void t6b_config_defaults(t6b_config *c)
{
    if (c == NULL) return;
    memset(c, 0, sizeof(*c));
    snprintf(c->work_dir, sizeof(c->work_dir), "%s", T6B_WORK_DIR_DEFAULT);
    snprintf(c->state_dir, sizeof(c->state_dir), "%s", T6B_STATE_DIR_DEFAULT);
    snprintf(c->events_name, sizeof(c->events_name), "%s", T6B_EVENTS_NAME_DEFAULT);
    snprintf(c->provider_name, sizeof(c->provider_name), "%s", T6B_PROVIDER_MOCK);
    c->poll_ms = 200;
    c->status_interval_ms = 1000;
    c->max_record_bytes = T6B_REC_DEFAULT;
    c->state_sync_every = 1;
    c->idle_exit_ms = 0;
    c->max_events = 0;
    c->max_runtime_ms = 0;
    c->provider_retry_max = 5;
    c->provider_dead_letter = 1;
    c->provider_backoff_ms = 200;
    c->provider_backoff_max_ms = 2000;
    c->state_retry_ms = 100;
    c->state_fail_exit_ms = 3000;
    c->verbose = 0;
    snprintf(c->tts_queue, sizeof(c->tts_queue), "%s", T6B_TTS_QUEUE_DEFAULT);
    ti_cfg_defaults(&c->inbox);
    c->inbox_enabled = 0;
    /* T9-07：产品 UI 的事件出口默认关闭；打开时写到 T9-06 的 UI 根目录 */
    c->ui_events_enabled = 0;
    c->ui_events_dir[0] = '\0';
    c->ui_events_gid = 0;
    c->ui_events_max_files = UE_MAX_FILES;
    c->ui_status_interval_ms = 1000;
    /* T7-01：上下文默认关闭（= T5-06C 行为），打开时默认 3 轮完整对话 */
    c->context_enabled = 0;
    c->context_max_messages = CV_DEFAULT_MAX_MESSAGES;
    c->context_file[0] = '\0';
    c->conf_path[0] = '\0';
    c->clear_context = 0;
    /* T7-02：播报回声过滤默认打开（原厂回答屏蔽后只剩我方播报，回声只会污染对话） */
    c->echo_filter = 1;
    c->echo_no_command = 1;
    /* T7-04：本地意图路由默认打开（音量/天气/关屏/开屏/时间交给原厂，不进大模型） */
    c->route_native = 1;
    c->route_intents = T7B_ROUTE_ALL;
    /* T8-14.1：自有技能调度默认关闭 —— 关闭时所有现有行为逐字节不变 */
    c->skill_dispatch = 0;
    /* T8-14.2：device.status 默认关闭（总开关之外的第二道闸） */
    c->skill_device_status = 0;
    c->skill_alarm_enabled = 1;                    /* T9-16：默认开 */
    c->skill_music_enabled = 1;                    /* T9-25：默认开（自有原生播放器） */
    c->skill_time_enabled = 1;                     /* T9-19d：默认开；写 0 交回原厂播报 */
    /* T9-40：大模型统一意图识别默认关闭（关闭时关键词规则逐字节照旧）。
     * 打开后是主路径；shadow 只观察；置信度不足转追问。 */
    c->llm_intent_enabled = 0;
    c->llm_intent_shadow = 0;
    c->llm_intent_min_conf = 450;
    c->llm_intent_timeout_ms = 6000;
    c->llm_intent_max_ctx = 3;
    /* T9-23：模型配置只有一份（App 的 models.json）。为 1 时若 models.json 缺失/无效，
     * worker 明确失败退出，绝不静默退回 mock —— 否则用户会以为在用真模型。 */
    c->models_required = 1;
    /* T9-29 P0：统一技能注册表默认关闭（关闭时注册表连初始化都不参与判定），
     * 打开后先 Shadow：只统计"如果由注册表接管会走哪个技能"，不改生产路径。 */
    c->skill_registry_enabled = 0;
    c->skill_registry_shadow = 1;
    c->skills_manifest[0] = '\0';
    c->skill_ownership_enabled = 0;
    c->ownership_dir[0] = '\0';
    c->hook_build[0] = '\0';
    c->skill_battery_path[0] = '\0';
    /* T8-15：免唤醒连续对话默认打开（这是 T8-15 交付的语义本身；不动原厂任何东西）。
     * 语义：播报结束后装填续听窗口，窗口内到达的下一句算同一对话的下一轮。 */
    c->continuous_dialog = 1;
    c->continuous_relisten_ms = 12000;
    c->continuous_max_rounds = 8;
    c->session_ctx_clear_on_close = 0;
    /* T8-15：原厂会话事件观察默认关闭 —— 需要设备侧先起 logcat 生产者，且关闭时
     * 不改变任何既有行为（last_wake_ms / device_listening 保持 0，不冒充）。 */
    c->factory_talk_tap = 0;
    c->factory_talk_log[0] = '\0';
    /* T7-04：暂存门默认打开（半句话/修订合并），会话状态默认打开 */
    (void)ug_defaults(&c->gate);
    cs_defaults(&c->session);
    t6b_mock_defaults(&c->mock);
    t6b_ds_defaults(&c->deepseek);
    /* T9-08C：默认就读 App 的多厂商配置；文件不存在时自动退回 provider=（老行为） */
    c->models_enabled = 1;
    c->models_path[0] = '\0';
}

int t6b_config_check(const t6b_config *c, char *err, size_t errlen)
{
    if (c == NULL) return -1;
    if (c->work_dir[0] == '\0' || c->state_dir[0] == '\0') {
        if (err) snprintf(err, errlen, "work-dir/state-dir must not be empty");
        return -1;
    }
    if (c->events_name[0] == '\0' || strchr(c->events_name, '/') != NULL ||
        strchr(c->events_name, '\\') != NULL) {
        if (err) snprintf(err, errlen, "events-file must be a plain file name");
        return -1;
    }
    if (c->tts_queue[0] != '\0') {
        int abs_path = (c->tts_queue[0] == '/' || c->tts_queue[0] == '.');
#ifdef _WIN32
        /* 主机测试用 Windows 绝对路径（D:\...）；设备上永远走 POSIX 分支 */
        if (!abs_path && strlen(c->tts_queue) > 2 &&
            ((c->tts_queue[0] >= 'A' && c->tts_queue[0] <= 'Z') ||
             (c->tts_queue[0] >= 'a' && c->tts_queue[0] <= 'z')) &&
            c->tts_queue[1] == ':') {
            abs_path = 1;
        }
#endif
        if (!abs_path) {
            if (err) snprintf(err, errlen, "tts-queue-dir must be an absolute path");
            return -1;
        }
        if (strpbrk(c->tts_queue, "\r\n\t") != NULL) {
            if (err) snprintf(err, errlen, "tts-queue-dir must not contain control chars");
            return -1;
        }
        if (strlen(c->tts_queue) >= sizeof(c->tts_queue) - 16) {
            if (err) snprintf(err, errlen, "tts-queue-dir too long");
            return -1;
        }
    }
    if (c->poll_ms < 10 || c->poll_ms > 60000) {
        if (err) snprintf(err, errlen, "poll-ms out of range [10,60000]");
        return -1;
    }
    if (c->status_interval_ms < 100 || c->status_interval_ms > 600000) {
        if (err) snprintf(err, errlen, "status-every-ms out of range [100,600000]");
        return -1;
    }
    /* ---- T9-07：UI 事件出口（只在显式打开时校验；关闭时不改变任何既有行为） ---- */
    if (c->ui_events_enabled) {
        if (c->ui_events_dir[0] != '\0') {
            int abs_path = (c->ui_events_dir[0] == '/' || c->ui_events_dir[0] == '.');
#ifdef _WIN32
            if (!abs_path && strlen(c->ui_events_dir) > 2 &&
                c->ui_events_dir[1] == ':') {
                abs_path = 1;
            }
#endif
            if (!abs_path) {
                if (err) snprintf(err, errlen, "ui-events-dir must be an absolute path");
                return -1;
            }
            if (strpbrk(c->ui_events_dir, "\r\n\t") != NULL) {
                if (err) snprintf(err, errlen, "ui-events-dir must not contain control chars");
                return -1;
            }
            if (strlen(c->ui_events_dir) >= sizeof(c->ui_events_dir) - 24) {
                if (err) snprintf(err, errlen, "ui-events-dir too long");
                return -1;
            }
        }
        if (c->ui_events_gid < 0 || c->ui_events_gid > 99999) {
            if (err) snprintf(err, errlen, "ui-events-gid out of range [0,99999]");
            return -1;
        }
        if (c->ui_events_max_files < 8 || c->ui_events_max_files > 8192) {
            if (err) snprintf(err, errlen, "ui-events-max-files out of range [8,8192]");
            return -1;
        }
        if (c->ui_status_interval_ms < 200 || c->ui_status_interval_ms > 60000) {
            if (err) snprintf(err, errlen, "ui-status-every-ms out of range [200,60000]");
            return -1;
        }
    }
    if (c->max_record_bytes < 256 || c->max_record_bytes > T6B_READ_CHUNK) {
        if (err) snprintf(err, errlen, "max-record-bytes out of range [256,65536]");
        return -1;
    }
    if (c->state_sync_every < 1 || c->state_sync_every > 100000) {
        if (err) snprintf(err, errlen, "state-sync-every out of range [1,100000]");
        return -1;
    }
    if (c->provider_retry_max < 0 || c->provider_retry_max > 100000) {
        if (err) snprintf(err, errlen, "provider-retry-max out of range [0,100000]");
        return -1;
    }
    if (c->provider_backoff_ms < 1 || c->provider_backoff_ms > 60000 ||
        c->provider_backoff_max_ms < c->provider_backoff_ms ||
        c->provider_backoff_max_ms > 600000) {
        if (err) snprintf(err, errlen, "provider backoff out of range");
        return -1;
    }
    if (c->state_retry_ms < 1 || c->state_retry_ms > 60000) {
        if (err) snprintf(err, errlen, "state-retry-ms out of range [1,60000]");
        return -1;
    }
    if (c->state_fail_exit_ms < 0 || c->state_fail_exit_ms > 3600000) {
        if (err) snprintf(err, errlen, "state-fail-exit-ms out of range [0,3600000]");
        return -1;
    }
    /* ---- T7-01：上下文参数（缺失时用安全默认值，不让 Worker 起不来） ---- */
    if (c->context_max_messages <= 0) {
        /* 0/负数 = 用默认值，不报错 */
    } else if (c->context_max_messages < 2 || c->context_max_messages > CV_MAX_MESSAGES_CAP) {
        if (err) snprintf(err, errlen, "context-max-messages out of range [2,%d]",
                          CV_MAX_MESSAGES_CAP);
        return -1;
    }
    if (c->context_file[0] != '\0' && strpbrk(c->context_file, "\r\n\t") != NULL) {
        if (err) snprintf(err, errlen, "context-file must not contain control chars");
        return -1;
    }

    /* ---- provider 选择（T5-06C） ---- */
    if (strcmp(c->provider_name, T6B_PROVIDER_MOCK) == 0) return 0;
    if (strcmp(c->provider_name, T6B_PROVIDER_DEEPSEEK) != 0) {
        if (err) snprintf(err, errlen, "provider must be 'mock' or 'deepseek'");
        return -1;
    }
    if (c->deepseek.api_key_file[0] == '\0') {
        if (err) snprintf(err, errlen, "api-key-file must not be empty for provider=deepseek");
        return -1;
    }
    if (c->deepseek.model[0] == '\0') {
        if (err) snprintf(err, errlen, "deepseek-model must not be empty");
        return -1;
    }
    if (strlen(c->deepseek.model) > T6B_DS_MODEL_MAX) {
        if (err) snprintf(err, errlen, "deepseek-model too long (max %d)", T6B_DS_MODEL_MAX);
        return -1;
    }
    {
        char url[T6B_DS_URL_MAX];
        char uerr[96];
        if (t6b_ds_build_url(c->deepseek.base_url, url, sizeof(url), uerr, sizeof(uerr)) != 0) {
            if (err) snprintf(err, errlen, "deepseek-base-url invalid: %s", uerr);
            return -1;
        }
    }
    if (c->deepseek.connect_timeout_ms < 100 || c->deepseek.connect_timeout_ms > 120000) {
        if (err) snprintf(err, errlen, "deepseek-connect-timeout-ms out of range [100,120000]");
        return -1;
    }
    if (c->deepseek.total_timeout_ms < 100 || c->deepseek.total_timeout_ms > 600000) {
        if (err) snprintf(err, errlen, "deepseek-timeout-ms out of range [100,600000]");
        return -1;
    }
    if (c->deepseek.total_timeout_ms < c->deepseek.connect_timeout_ms) {
        if (err) snprintf(err, errlen, "deepseek-timeout-ms must be >= connect timeout");
        return -1;
    }
    if (c->deepseek.temperature < 0.0 || c->deepseek.temperature > 2.0) {
        if (err) snprintf(err, errlen, "temperature out of range [0.0,2.0]");
        return -1;
    }
    if (c->deepseek.max_tokens < 1 || c->deepseek.max_tokens > 8192) {
        if (err) snprintf(err, errlen, "max-tokens out of range [1,8192]");
        return -1;
    }
    /* T7-04 */
    if (c->route_intents < 0 || (c->route_intents & ~T7B_ROUTE_ALL) != 0) {
        if (err) snprintf(err, errlen, "route-intents mask out of range [0,%d]", T7B_ROUTE_ALL);
        return -1;
    }
    if (c->gate.debounce_ms < 0 || c->gate.debounce_ms > 10000) {
        if (err) snprintf(err, errlen, "gate-debounce-ms out of range [0,10000]");
        return -1;
    }
    if (c->gate.max_hold_ms < c->gate.debounce_ms || c->gate.max_hold_ms > 30000) {
        if (err) snprintf(err, errlen, "gate-max-hold-ms out of range [debounce,30000]");
        return -1;
    }
    if (c->gate.cross_session_ms < 0 || c->gate.cross_session_ms > 10000) {
        if (err) snprintf(err, errlen, "gate-cross-session-ms out of range [0,10000]");
        return -1;
    }
    if (c->session.timeout_ms < 1000 || c->session.timeout_ms > 600000) {
        if (err) snprintf(err, errlen, "session-timeout-ms out of range [1000,600000]");
        return -1;
    }
    return 0;
}

/* 初始化阶段（状态文件/文件身份/Provider 之前）就失败时，也要留下状态文件，
 * 否则运维只能看到一个退出码。 */
static void status_init_failure(t6b_worker *w, const char *reason, const char *detail)
{
    char err[192];

    w->st.pid = wu_self_pid();
    w->st.started_at_ms = wu_wall_ms();
    w->st.updated_at_ms = w->st.started_at_ms;
    wu_time_str(w->st.started_at, sizeof(w->st.started_at));
    wu_time_str(w->st.updated_at, sizeof(w->st.updated_at));
    snprintf(w->st.state, sizeof(w->st.state), "error");
    snprintf(w->st.exit_reason, sizeof(w->st.exit_reason), "%s", reason);
    snprintf(w->st.events_file, sizeof(w->st.events_file), "%s", w->events_path);
    snprintf(w->st.state_file, sizeof(w->st.state_file), "%s", w->state_path);
    snprintf(w->st.provider, sizeof(w->st.provider), "%s",
             w->cfg.provider_name[0] != '\0' ? w->cfg.provider_name : "none");
    if (strcmp(w->cfg.provider_name, T6B_PROVIDER_DEEPSEEK) == 0) {
        snprintf(w->st.model, sizeof(w->st.model), "%s", w->cfg.deepseek.model);
        w->st.provider_mock = 0;
    } else {
        w->st.model[0] = '\0';
        w->st.provider_mock = 1;
    }
    /* 报告磁盘上**仍然有效**的进度（不是 0）：身份核对失败时进度没有被改动 */
    w->st.offset = w->state.offset;
    w->st.dev = w->state.dev;
    w->st.ino = w->state.ino;
    w->st.prefix_hash = w->state.prefix_hash;
    w->st.prefix_hash_valid = w->state.have_prefix_hash;
    snprintf(w->st.last_error, sizeof(w->st.last_error), "%s", detail != NULL ? detail : "");
    err[0] = '\0';
    if (t6b_status_write(&w->st, w->status_path, err, sizeof(err)) != 0)
        always("status write failed: %s", err);
}

/* ---------------- T9-55: memory priority pin ----------------
 * This box is 985MB with ro.config.low_ram=true and the vendor voice stack keeps
 * ~195MB resident, so lmkd reaches "critical" and reaps adj=200 foreground
 * services - including this launcher (measured 2026-12-02 22:04, twice in 3s).
 *
 * Root can rewrite /proc/<pid>/oom_score_adj. Pinning the launcher and its
 * :backend process to ADJ_VISIBLE (100) puts them in the same tier as systemui /
 * genie; inside one tier lmkd picks by oom_score (~ RSS), so the fat vendor
 * stack goes first instead of us. The value is re-asserted every 5s because
 * ActivityManager rewrites it on process-state changes.
 */
#define AIW_OOM_PIN_ADJ        100
#define AIW_OOM_PIN_EVERY_MS   5000LL
#define AIW_PIN_APP            "com.tgz02.voice"

static int aiw_pin_one(const char *pid, const char *tag)
{
    char path[64], buf[16];
    int cur;
    FILE *f;

    snprintf(path, sizeof(path), "/proc/%s/oom_score_adj", pid);
    f = fopen(path, "r");
    if (f == NULL) return 0;
    if (fgets(buf, sizeof(buf), f) == NULL) { fclose(f); return 0; }
    fclose(f);
    cur = atoi(buf);
    if (cur <= AIW_OOM_PIN_ADJ) return 0;          /* already important enough */
    f = fopen(path, "w");
    if (f == NULL) {
        always("oom pin: cannot open %s for write (errno=%d)", path, errno);
        return -1;
    }
    fprintf(f, "%d\n", AIW_OOM_PIN_ADJ);
    fclose(f);
    always("oom pin: %s pid=%s adj %d -> %d", tag, pid, cur, AIW_OOM_PIN_ADJ);
    return 1;
}

/* ---------------- T9-56: memory guard + sampler ----------------
 * 2026-12-03 07:28:42 这台机器在 critical 压力下把 8 个进程一次性收了（连 systemui、
 * genie:core 都在名单里）—— 说明不是 lmkd 单独挑我们，而是整机真的没内存了。
 * 这里做两件事（都只在 root 下有效，失败只打日志）：
 *   1) 每 30s 看一次 /proc/meminfo；MemAvailable 低于阈值就把 page cache 放掉
 *      （/proc/sys/vm/drop_caches=3）—— 这台机器 Cached 常年 180MB 左右，
 *      放掉它比让 lmkd 杀进程温和得多；
 *   2) 每 5 分钟把 MemFree/MemAvailable/Cached 写一行日志，下次出事能直接看曲线。
 * 阈值默认 200MB，可用 /data/local/tmp/t8/mem_guard_kb 覆盖（测试用）。
 */
#define AIW_MEM_GUARD_EVERY_MS   30000LL
#define AIW_MEM_LOG_EVERY_MS     300000LL
#define AIW_MEM_GUARD_LOW_KB     120000L   /* 按 MemFree 守，lmkd 看的就是它 */

static void aiw_mem_read(long *avail, long *free_kb, long *cached)
{
    FILE *f = fopen("/proc/meminfo", "r");
    char key[32], unit[8];
    long val;

    if (avail) *avail = -1;
    if (free_kb) *free_kb = -1;
    if (cached) *cached = -1;
    if (f == NULL) return;
    while (fscanf(f, "%31s %ld %7s", key, &val, unit) == 3) {
        if (strcmp(key, "MemAvailable:") == 0) { if (avail) *avail = val; }
        else if (strcmp(key, "MemFree:") == 0) { if (free_kb) *free_kb = val; }
        else if (strcmp(key, "Cached:") == 0) { if (cached) *cached = val; }
    }
    fclose(f);
}

static long aiw_mem_guard_threshold(void)
{
    long v = AIW_MEM_GUARD_LOW_KB;
    FILE *f = fopen("/data/local/tmp/t8/mem_guard_kb", "r");
    if (f != NULL) {
        if (fscanf(f, "%ld", &v) != 1 || v < 1000) v = AIW_MEM_GUARD_LOW_KB;
        fclose(f);
    }
    return v;
}

static void aiw_mem_guard_tick(long long now)
{
    static long long last_check, last_log;
    long avail, freeb, cached;

    if (last_check == 0 || now - last_check >= AIW_MEM_GUARD_EVERY_MS) {
        last_check = now;
        aiw_mem_read(&avail, &freeb, &cached);
        if (freeb >= 0) {
            long th = aiw_mem_guard_threshold();
            if (freeb < th) {
                FILE *f = fopen("/proc/sys/vm/drop_caches", "w");
                if (f != NULL) {
                    fputs("3\n", f);
                    fclose(f);
                    aiw_mem_read(&avail, &freeb, &cached);
                    always("mem guard: MemFree below %ldk -> drop_caches, now free=%ldk avail=%ldk cached=%ldk",
                           th, freeb, avail, cached);
                } else {
                    always("mem guard: cannot write drop_caches (errno=%d)", errno);
                }
            }
        }
    }
    if (last_log == 0 || now - last_log >= AIW_MEM_LOG_EVERY_MS) {
        last_log = now;
        aiw_mem_read(&avail, &freeb, &cached);
        always("mem: free=%ldk avail=%ldk cached=%ldk", freeb, avail, cached);
    }
}

static void aiw_oom_pin_tick(long long now)
{    static long long last;
    DIR *d;
    struct dirent *e;
    size_t base = strlen(AIW_PIN_APP);

    if (last != 0 && now - last < AIW_OOM_PIN_EVERY_MS) return;
    last = now;
    d = opendir("/proc");
    if (d == NULL) return;
    while ((e = readdir(d)) != NULL) {
        char p[64], cmd[128];
        size_t n;
        FILE *f;

        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        snprintf(p, sizeof(p), "/proc/%s/cmdline", e->d_name);
        f = fopen(p, "r");
        if (f == NULL) continue;
        n = fread(cmd, 1, sizeof(cmd) - 1, f);
        fclose(f);
        if (n == 0) continue;
        cmd[n] = '\0';
        if (strncmp(cmd, AIW_PIN_APP, base) != 0) continue;
        if (cmd[base] == '\0') (void)aiw_pin_one(e->d_name, "ui");
        else if (strcmp(cmd + base, ":backend") == 0) (void)aiw_pin_one(e->d_name, "backend");
    }
    closedir(d);
}

int t6b_worker_run(const t6b_config *c, t6b_status *out)
{
    static t6b_worker w;
    char err[192];
    const char *exit_reason = NULL;
    int rc;
    int state_rc;

    if (c == NULL) return 4;
    memset(&w, 0, sizeof(w));
    w.cfg = *c;
    w.wall_started_ms = wu_wall_ms();
    w.rd.fd = -1;
    w.lock.fd = -1;
    t6b_state_init(&w.state);
    t6b_status_init(&w.st);
    t7dup_init(&w.dedup);
    snprintf(w.st.tts_queue, sizeof(w.st.tts_queue), "%s", c->tts_queue);
    t6b_gap_init(&w.gaps);

    join_path(w.events_path, sizeof(w.events_path), c->work_dir, c->events_name);
    join_path(w.state_path, sizeof(w.state_path), c->state_dir, T6B_STATE_FILE);
    join_path(w.status_path, sizeof(w.status_path), c->state_dir, T6B_STATUS_FILE);
    join_path(w.lock_path, sizeof(w.lock_path), c->state_dir, T6B_LOCK_NAME_DEFAULT);
    join_path(w.clear_path, sizeof(w.clear_path), c->state_dir, T6B_CONTEXT_CLEAR_NAME);

    if (wu_mkdir_p(c->state_dir) != 0) {
        always("cannot create state dir: %s", c->state_dir);
        return 4;
    }

    rc = lock_acquire(&w, err, sizeof(err));
    if (rc != 0) {
        always("%s", err);
        if (rc == 1 && out != NULL) {
            t6b_status_init(out);
            snprintf(out->tts_queue, sizeof(out->tts_queue), "%s", c->tts_queue);
            snprintf(out->state, sizeof(out->state), "refused");
            snprintf(out->exit_reason, sizeof(out->exit_reason), "already_running");
            out->pid = wu_self_pid();
        }
        return 3;
    }

    /* T9-07：产品 UI 的事件/状态出口（默认关闭；打开后只是多写两个文件，不是数据通路）。
     * 初始化失败不能拖垮 Worker：降级为"不发布"，并把原因写进日志与状态。 */
    if (c->ui_events_enabled) {
        const char *uedir = (c->ui_events_dir[0] != '\0') ? c->ui_events_dir
                                                          : "/data/local/tmp/t9_ui";
        if (ue_init(&w.ue, uedir, c->ui_events_gid, c->ui_events_max_files,
                    UE_MAX_TEXT) != 0) {
            always("ui events: NOT publishing - %s", w.ue.last_error);
            w.cfg.ui_events_enabled = 0;
        } else {
            always("ui events: dir=%s events=%s gid=%d perms=%s keep=%d seq=%lld",
                   uedir, w.ue.events_dir, w.ue.gid,
                   w.ue.gid_ok ? "0640 root:<gid> / 0750" : "0644 / 0755",
                   w.ue.max_files, w.ue.seq);
            aiw_ui_publish_status(&w, 1);
        }
    }

    /* T7-01：初始化对话上下文（独立模块）。文件损坏只留档清空，绝不影响启动。
     * 放在拿锁之后：--clear-context 与正在运行的 Worker 不会同时改这个文件。 */
    {
        cv_cfg cc;
        char cpath[T6B_PATH_MAX];

        memset(&cc, 0, sizeof(cc));
        if (c->context_file[0] != '\0') {
            snprintf(cpath, sizeof(cpath), "%s", c->context_file);
        } else {
            join_path(cpath, sizeof(cpath), c->state_dir, T6B_CONTEXT_NAME_DEFAULT);
        }
        cc.enabled = c->context_enabled ? 1 : 0;
        cc.max_messages = (c->context_max_messages > 0) ? c->context_max_messages
                                                       : CV_DEFAULT_MAX_MESSAGES;
        snprintf(cc.file, sizeof(cc.file), "%s", cpath);

        if (cv_init(&w.cv, &cc) != 0) {
            always("context init failed (running without history)");
            cc.enabled = 0;
            (void)cv_init(&w.cv, &cc);
        }

        if (c->clear_context) {
            (void)cv_clear(&w.cv);
            always("context cleared: file=%s", cc.file);
            lock_release(&w);
            return 0;
        }

        snprintf(w.st.context_file, sizeof(w.st.context_file), "%s", cc.file);
        w.st.context_enabled = cc.enabled;
        w.st.context_max_messages = cc.max_messages;
        w.st.context_messages = w.cv.count;
        w.st.context_turns = cv_turn_count(&w.cv);
        w.st.context_load_state = w.cv.last_load_state;
        always("context: enabled=%d max_msgs=%d restored_msgs=%d restored_turns=%d "
               "load=%s file=%s",
               cc.enabled, cc.max_messages, w.cv.count, cv_turn_count(&w.cv),
               (w.cv.last_load_state == CV_LOAD_OK) ? "restored" :
               (w.cv.last_load_state == CV_LOAD_ABSENT) ? "empty" :
               (w.cv.last_load_state == CV_LOAD_RECOVERED) ? "recovered" :
               (w.cv.last_load_state == CV_LOAD_DISABLED) ? "disabled" : "read_failed",
               cc.file);
        if (w.cv.last_load_state == CV_LOAD_RECOVERED ||
            w.cv.last_load_state == CV_LOAD_FAILED) {
            always("context: previous file unusable (%s); continuing with empty history",
                   w.cv.last_error);
        }
    }

    /* T7-03：统一 system prompt —— 固定放 messages[0]，不进历史、不参与淘汰 */
    always("system prompt: %d bytes, placed at messages[0] (role=system, outside context eviction)",
           (int)strlen((c->deepseek.system_prompt[0] != '\0')
                           ? c->deepseek.system_prompt
                           : T6B_DS_SYSTEM_PROMPT_DEFAULT));

    /* T7-02：初始化播报回声过滤（只依赖 TTS 执行器发布的播放状态文件） */
    {
        ef_config ec;
        char eerr[96];

        (void)ef_defaults(&ec);
        ec.enabled = c->echo_filter ? 1 : 0;
        ec.drop_nocmd = c->echo_no_command ? 1 : 0;
        eerr[0] = '\0';
        if (ef_init(&w.ef, &ec, c->tts_queue, eerr, sizeof(eerr)) != 0) {
            always("echo filter init failed (%s); running WITHOUT echo filtering", eerr);
            ec.enabled = 0;
            (void)ef_init(&w.ef, &ec, c->tts_queue, eerr, sizeof(eerr));
        }
        snprintf(w.st.echo_state_file, sizeof(w.st.echo_state_file), "%s", w.ef.state_path);
        always("echo filter: enabled=%d no_command=%d window=+%d/-%dms sim=%d%% state_file=%s",
               w.ef.cfg.enabled, w.ef.cfg.drop_nocmd, w.ef.cfg.before_ms, w.ef.cfg.after_ms,
               w.ef.cfg.sim_percent,
               w.ef.state_path[0] != '\0' ? w.ef.state_path : "(no tts queue)");
    }

    /* T7-04：暂存门（半句话/修订合并）与会话状态。暂存槽落盘在 state_dir；
     * 放行标记写进 work_dir（TTS 守卫要读，必须 0644 且目录可进入）。 */
    {
        ug_out ugo;

        join_path(w.gate_hold_path, sizeof(w.gate_hold_path), c->state_dir,
                  T6B_GATE_HOLD_NAME);
        join_path(w.route_publish_path, sizeof(w.route_publish_path), c->work_dir,
                  T6B_ROUTE_PUBLISH_NAME);
        if (!c->route_native) w.route_publish_path[0] = '\0';

        ug_init(&w.ug, &c->gate);
        /* T7-05：快路只对"当前真正启用的意图"生效，与 route_intents 保持同一份开关，
         * 免得出现"路由关了但门还在提前放行"的不一致。 */
        w.ug.cfg.fast_native = c->route_native ? 1 : 0;
        w.ug.cfg.fast_intents = (unsigned int)c->route_intents;
        cs_init(&w.cs, &c->session);
        /* T8-13：会话控制中心（与 cs_state 同启，配置共用 session_timeout_ms）。
         * T8-13.3 真机缺陷修复：此前写的是 sc_init(&w.sc, &w.sc.cfg) —— sc_init
         * 先 memset 整个 ctx 再从 c 拷贝 cfg，自引用等于把 cfg 清零（enabled=0），
         * 状态机在生产环境整体失效。修正：先 init 再覆盖配置字段。 */
        sc_init(&w.sc, NULL);
        w.sc.cfg.followup_timeout_ms = c->session.timeout_ms;
        /* T8-15：连续对话策略参数（对话 = 唤醒后的一串轮次） */
        w.sc.cfg.continuous  = c->continuous_dialog ? 1 : 0;
        w.sc.cfg.relisten_ms = c->continuous_relisten_ms;
        w.sc.cfg.max_rounds  = c->continuous_max_rounds;
        w.sc_prev_state = w.sc.state;
        /* T8-15：原厂会话事件观察（只读 tap 文件；关闭时保持"未接入"语义） */
        tt_init(&w.tap);
        w.tap_err_logged = 0;
        if (c->factory_talk_tap) {
            if (c->factory_talk_log[0] != '\0') {
                snprintf(w.tap_path, sizeof(w.tap_path), "%s", c->factory_talk_log);
            } else {
                join_path(w.tap_path, sizeof(w.tap_path), c->state_dir, "factory_talk.log");
            }
        } else {
            w.tap_path[0] = '\0';
        }

        /* T8-14.1：自有技能注册表。**只注册 time.query**（本轮唯一的真实闭环），
         * 其余技能保持未注册 = 永不接管，原厂音量/媒体/屏幕路径完全不变。
         * T9-19d（用户要求）：skill_time_enabled=0 时**不注册** time.query，
         * 于是 skill_claim_id 返回 0，这条命令落到 native 路由 —— 写放行标记、
         * 由原厂自己播报（中文、原厂音色），并且 native 路径一律不续听。 */
        t8_skill_registry_init(&w.sk);
        if (!c->skill_time_enabled) {
            always("skill: time.query NOT registered (skill_time_enabled=0) -> "
                   "time goes to the factory through the native route");
        } else if (t8_skill_register(&w.sk, T8_SK_TIME_QUERY, t8_skill_time_exec, NULL) != T8_SK_OK) {
            always("skill register failed: time.query (skill dispatch stays inert)");
        }
        /* T8-14.2：设备状态技能的数据源路径。battery_path 空 = 按候选列表自动探测；
         * 探测结果只影响"这项数据可不可读"，为 0 时技能会明确降级而不是编数字。 */
        t8_dev_defaults(&w.dev);
        if (c->skill_battery_path[0] != '\0') {
            snprintf(w.dev.battery_path, sizeof(w.dev.battery_path), "%s",
                     c->skill_battery_path);
        } else {
            (void)t8_dev_detect_battery(&w.dev);
        }
        if (t8_skill_register(&w.sk, T8_SK_DEVICE_STATUS, t8_skill_device_status_exec,
                              &w.dev) != T8_SK_OK) {
            always("skill register failed: device.status");
        }
        /* T9-16：自有闹钟技能（解析→写 alarm_request.public.json→App 注册响铃）。
         * ctx 指向 w.al，work_dir 在下面统一填充。 */
        t9_alarm_defaults(&w.al);
        /* T9-16 修正：请求 JSON 必须写到 **App 可见的快照目录**（ui_events_dir + /snapshots），
         * 不是 worker 的 work_dir——App 的 AlarmRequestMonitor 只监听 t9_ui/snapshots/。
         * 首次真机联调时写错了目录，导致语音建闹钟 App 收不到（界面看不到）。 */
        snprintf(w.al.work_dir, sizeof(w.al.work_dir), "%s/snapshots", c->ui_events_dir);
        if (!c->skill_alarm_enabled) {
            /* T9-19d（用户要求）：闹钟交回原厂 —— 不注册技能，IR_ALARM 现在有
             * route 位（0x100），hook 直接 PASS，原厂自己建闹钟并播报。 */
            always("skill: alarm.set NOT registered (skill_alarm_enabled=0) -> "
                   "alarms go back to the factory");
        } else if (t8_skill_register(&w.sk, T8_SK_ALARM_SET, t9_skill_alarm_exec,
                                     &w.al) != T8_SK_OK) {
            always("skill register failed: alarm.set");
        }
        /* T9-25：音乐技能（自有原生播放器）。关掉时 IR_MUSIC 退回 IR_MEDIA。 */
        if (!c->skill_music_enabled) {
            always("skill: music NOT registered (skill_music_enabled=0) -> playback "
                   "commands fall back to the factory through IR_MEDIA");
        } else if (t8_skill_register(&w.sk, T8_SK_MUSIC, t9_skill_music_exec, &w)
                   != T8_SK_OK) {
            always("skill register failed: music");
        }
        w.st.sk_enabled = c->skill_dispatch;
        snprintf(w.st.sk_last_skill, sizeof(w.st.sk_last_skill), "%s", "none");
        snprintf(w.st.sk_last_result, sizeof(w.st.sk_last_result), "%s", "none");

        /* T9-29 P0：统一技能注册表（默认关；打开后只 Shadow，不接管） */
        aiw_registry_init(&w);

        w.st.route_enabled = c->route_native;
        w.st.route_intents = c->route_intents;
        snprintf(w.st.route_publish_file, sizeof(w.st.route_publish_file), "%s",
                 w.route_publish_path);
        w.st.gate_enabled = w.ug.cfg.enabled;
        w.st.gate_debounce_ms = w.ug.cfg.debounce_ms;
        w.st.gate_max_hold_ms = w.ug.cfg.max_hold_ms;
        w.st.gate_cross_session = w.ug.cfg.cross_session;
        snprintf(w.st.gate_hold_file, sizeof(w.st.gate_hold_file), "%s", w.gate_hold_path);
        w.st.session_enabled = w.cs.cfg.enabled;
        w.st.session_timeout_ms = w.cs.cfg.timeout_ms;
        snprintf(w.st.session_state, sizeof(w.st.session_state), "%s",
                 cs_state_name(w.cs.state));

        always("route: enabled=%d intents=0x%02x (volume=%d weather=%d screen_off=%d "
               "time=%d screen_on=%d media=%d exit=%d) publish_file=%s",
               c->route_native, c->route_intents,
               (c->route_intents & T7B_ROUTE_VOLUME) ? 1 : 0,
               (c->route_intents & T7B_ROUTE_WEATHER) ? 1 : 0,
               (c->route_intents & T7B_ROUTE_SCREEN_OFF) ? 1 : 0,
               (c->route_intents & T7B_ROUTE_TIME) ? 1 : 0,
               (c->route_intents & T7B_ROUTE_SCREEN_ON) ? 1 : 0,
               (c->route_intents & T7B_ROUTE_MEDIA) ? 1 : 0,
               (c->route_intents & T7B_ROUTE_EXIT) ? 1 : 0,
               w.route_publish_path[0] != '\0' ? w.route_publish_path : "(disabled)");
        always("gate: enabled=%d debounce=%dms max_hold=%dms cross_session=%d(%dms) sim=%d%% "
               "hold_file=%s",
               w.ug.cfg.enabled, w.ug.cfg.debounce_ms, w.ug.cfg.max_hold_ms,
               w.ug.cfg.cross_session, w.ug.cfg.cross_session_ms, w.ug.cfg.revision_sim,
               w.gate_hold_path);
        always("session: enabled=%d timeout=%dms (follow-up window after playback)",
               w.cs.cfg.enabled, w.cs.cfg.timeout_ms);
        /* T8-15.6：开机作用域 —— 上一开机的 listen_hold 截止时间在这里清掉 */
        aiw_clear_stale_hold(&w);
        always("skill dispatch: enabled=%d registered=%d time_query=%d "
               "(off = native routing untouched)",
               c->skill_dispatch,
               (w.sk.entry[T8_SK_TIME_QUERY].exec != NULL) ? 1 : 0,
               (c->skill_dispatch && (c->route_intents & T7B_ROUTE_TIME)) ? 1 : 0);
        always("skill device.status: switch=%d battery=%s uptime=%s",
               c->skill_device_status,
               w.dev.battery_path[0] != '\0' ? w.dev.battery_path : "(unavailable)",
               w.dev.uptime_path[0] != '\0' ? w.dev.uptime_path : "(unavailable)");

        /* 上次退出时还有一句没交出去：恢复它（并立刻提交），绝不重复提交 */
        if (ug_hold_restore(&w.ug, w.gate_hold_path, wu_now_ms(), &ugo) == UG_HELD &&
            w.ug.have) {
            always("gate: restored pending utterance from %s (%s) event=%s session=%s "
                   "text_bytes=%d",
                   w.gate_hold_path, w.ug.last_detail, w.ug.event_id, w.ug.session,
                   (int)strlen(w.ug.text));
            w.st.gate_restored = w.ug.restored;
            snprintf(w.st.gate_last_detail, sizeof(w.st.gate_last_detail), "%s",
                     w.ug.last_detail);
        } else if (w.ug.expired_on_restore > 0) {
            always("gate: pending utterance on disk was too old and was dropped (%s)",
                   w.ug.last_detail);
        }
        w.st.gate_seen = w.ug.seen;
        w.st.gate_held = w.ug.held;
        w.st.gate_released = w.ug.released;
    }

    /* 读消费进度；损坏时留档并从头开始（绝不静默跳过未处理事件） */
    state_rc = t6b_state_load(&w.state, w.state_path, err, sizeof(err));
    if (state_rc == -2) {
        char backup[T6B_PATH_MAX + 32];
        char stamp[24];
        size_t k;
        wu_time_str(stamp, sizeof(stamp));
        for (k = 0; stamp[k] != '\0'; k++) {
            if (stamp[k] == ':' || stamp[k] == '-') stamp[k] = '_';
        }
        snprintf(backup, sizeof(backup), "%s.corrupt-%s", w.state_path, stamp);
        wu_rename_replace(w.state_path, backup);
        always("consumer state corrupted (%s); moved to %s; restarting from offset 0", err, backup);
        t6b_state_init(&w.state);
        w.st.state_errors++;
        t6b_status_note_error(&w.st, "state corrupted: %s", err);
    } else if (state_rc == -1) {
        always("consumer state read failed (%s); starting from offset 0", err);
        t6b_state_init(&w.state);
        t6b_status_note_error(&w.st, "consumer state read failed: %s", err);
    } else if (state_rc == 1) {
        always("no consumer state yet (first run); scanning events from offset 0");
    }

    /* 旧状态（version 1）没有前缀指纹：明确记录"即将有界重复"，不假装身份已验证 */
    if (state_rc == 0 && !w.state.have_prefix_hash && w.state.offset > 0) {
        always("state v1 has no prefix fingerprint (offset=%lld): cannot prove the file is the "
               "same one; rescanning from offset 0 and relying on recent_ids (%d ids) for "
               "bounded duplicates", w.state.offset, w.state.recent_n);
    }

    {
        int rrc = t6b_reader_init(&w.rd, w.events_path, w.state.offset, w.state.dev,
                                  w.state.ino, w.state.prefix_hash,
                                  w.state.have_prefix_hash, c->max_record_bytes,
                                  err, sizeof(err));
        if (rrc == -2) {
            always("reader init failed: prefix fingerprint cannot be verified (%s); "
                   "refusing to run without file identity", err);
            status_init_failure(&w, "identity_verify_failed", err);
            lock_release(&w);
            return 6;
        }
        if (rrc != 0) {
            always("reader init failed: %s", err);
            lock_release(&w);
            return 4;
        }
    }
    if (w.rd.identity_resets > 0) {
        always("events.jsonl content identity changed (saved offset was %lld, prefix fingerprint "
               "mismatch): rescanning from offset 0; recent_ids suppress duplicates",
               w.state.offset);
    } else if (w.rd.legacy_rescans > 0) {
        always("legacy state migrated: rescanning from offset 0 with prefix tracking enabled");
    } else if (w.rd.truncations > 0 || w.rd.replacements > 0) {
        always("events.jsonl changed while worker was down (%s); rescanning from offset 0",
               t6b_open_reason_name(w.rd.last_reason));
    }

    /*
     * T9-08C：先看 App 写的 models.json。
     *   - 里面有可用配置 -> 用统一模型入口（多厂商），provider= 这些老配置项被忽略；
     *   - 没有/坏了     -> 打到日志里，然后照旧回落到 provider=（mock/deepseek），
     *                      这样已有部署不会因为"App 还没配置模型"而停止工作。
     */
    if (c->models_enabled) {
        const char *mpath = (c->models_path[0] != '\0') ? c->models_path : T6B_MODELS_PATH_DEFAULT;
        char cerr[128];

        cerr[0] = '\0';
        if (tg_http_libcurl_init(cerr, sizeof(cerr)) != 0) {
            always("model config: libcurl unavailable (%s) - HTTP models will fail", cerr);
        } else {
            always("libcurl: dlopen ok, version=%s", tg_http_libcurl_version());
        }
        mp_init(&w.mp, mpath, tg_http_libcurl_xport(), NULL);
        if (mp_reload(&w.mp) >= 0 && w.mp.active) {
            aiw_model_inherit_key(&w);        /* T9-22：models.json 没写 key 就继承 */
            mp_provider_open(&w.prov, &w.mp);
            if (t6b_provider_init(&w.prov, err, sizeof(err)) != 0) {
                always("provider init failed (models): %s", err);
                status_init_failure(&w, "provider_init_failed", err);
                mp_provider_close(&w.prov);
                t6b_reader_free(&w.rd);
                lock_release(&w);
                return 4;
            }
            w.prov_models = 1;
            always("provider ready: models id=%s vendor=%s model=%s label='%s' base=%s "
                   "timeout=%dms conf=%s",
                   w.mp.info.id, w.mp.info.vendor, w.mp.info.model, w.mp.info.label,
                   w.mp.info.base_url, w.mp.info.timeout_ms, mpath);
            always("model config: %d configuration(s) loaded, default_id=%s",
                   w.mp.list.count, w.mp.list.default_id);
        } else {
            always("model config: %s has no usable model (%s) - falling back to provider=%s",
                   mpath, w.mp.cfg_error[0] != '\0' ? w.mp.cfg_error : "not readable",
                   c->provider_name);
        }
    }
    /* T9-23：模型配置唯一的来源是 App 的 models.json。worker.conf 不再承载
     * provider/base_url/model，所以这里不能再悄悄退回 mock —— 明确失败并给出指引。 */
    if (!w.prov_models && c->models_enabled && c->models_required) {
        always("no usable model: %s — worker.conf no longer carries a provider. "
               "Configure the model in 设置 → 大模型配置 (web page) so that %s exists.",
               w.mp.cfg_error[0] != '\0' ? w.mp.cfg_error : "models.json missing",
               (c->models_path[0] != '\0') ? c->models_path : T6B_MODELS_PATH_DEFAULT);
        status_init_failure(&w, "no_model", "models.json missing or invalid");
        t6b_reader_free(&w.rd);
        lock_release(&w);
        return 4;
    }
    /* Provider 选择（T5-06C）：mock = 零网络；deepseek = 真实 HTTPS。
     * 真实 Provider 初始化失败必须退出（退出码 4），绝不悄悄退回 mock。 */
    if (!w.prov_models && strcmp(c->provider_name, T6B_PROVIDER_DEEPSEEK) == 0) {
        if (t6b_ds_open(&w.prov, &w.ds, &c->deepseek) != 0) {
            always("provider setup failed (deepseek)");
            t6b_reader_free(&w.rd);
            lock_release(&w);
            return 4;
        }
        w.prov_deepseek = 1;
        if (t6b_provider_init(&w.prov, err, sizeof(err)) != 0) {
            always("provider init failed (deepseek): %s", err);
            status_init_failure(&w, "provider_init_failed", err);
            t6b_provider_fini(&w.prov);
            t6b_ds_close(&w.prov);
            t6b_reader_free(&w.rd);
            lock_release(&w);
            return 4;
        }
        always("provider ready: deepseek model=%s url=%s key_file=%s key_mode=%s",
               w.ds.cfg.model, w.ds.url, w.ds.cfg.api_key_file,
               w.ds.key_mode < 0 ? "unknown" : (w.ds.key_mode == 0600 ? "0600" : "NOT-0600"));
        if (w.ds.key_mode >= 0 && (w.ds.key_mode & 077) != 0) {
            always("WARNING: api key file mode is 0%o (group/other readable); "
                   "chmod 600 %s is recommended", w.ds.key_mode, w.ds.cfg.api_key_file);
        }
        if (strncmp(w.ds.url, "http://", 7) == 0) {
            always("WARNING: deepseek base url uses plain http (no TLS): %s", w.ds.url);
        }
        always("libcurl: dlopen ok, version=%s", t6b_ds_libcurl_version());
    } else if (!w.prov_models) {
        if (t6b_mock_open(&w.prov, &w.mock, &c->mock) != 0) {
            always("provider setup failed (mock)");
            t6b_reader_free(&w.rd);
            lock_release(&w);
            return 4;
        }
        if (t6b_provider_init(&w.prov, err, sizeof(err)) != 0) {
            always("provider init failed (mock): %s", err);
            t6b_reader_free(&w.rd);
            lock_release(&w);
            return 4;
        }
    }

    snprintf(w.st.state, sizeof(w.st.state), "running");
    w.st.pid = wu_self_pid();
    w.st.started_at_ms = wu_wall_ms();
    w.st.updated_at_ms = w.st.started_at_ms;
    wu_time_str(w.st.started_at, sizeof(w.st.started_at));
    wu_time_str(w.st.updated_at, sizeof(w.st.updated_at));
    snprintf(w.st.events_file, sizeof(w.st.events_file), "%s", w.events_path);
    snprintf(w.st.state_file, sizeof(w.st.state_file), "%s", w.state_path);
    snprintf(w.st.provider, sizeof(w.st.provider), "%s",
             w.prov.ops != NULL ? w.prov.ops->name : "none");
    w.st.provider_mock = (w.prov_deepseek || w.prov_models) ? 0 : 1;
    if (w.prov_deepseek) snprintf(w.st.model, sizeof(w.st.model), "%s", w.ds.cfg.model);
    else if (w.prov_models) snprintf(w.st.model, sizeof(w.st.model), "%s", w.mp.info.model);
    else w.st.model[0] = '\0';
    snprintf(w.st.exit_reason, sizeof(w.st.exit_reason), "running");

    always("start pid=%lld events=%s state=%s provider=%s offset=%lld (%s)",
           w.st.pid, w.events_path, w.state_path, w.st.provider, w.state.offset,
           w.prov_models ? "models config"
                         : (w.prov_deepseek ? "network enabled" : "mock only, no network"));
    publish_status(&w, "running");

    rc = worker_loop(&w, &exit_reason);

    snprintf(w.st.exit_reason, sizeof(w.st.exit_reason), "%s", exit_reason);

    /* 退出前的最后一次落盘：失败也不许假装成功 */
    if (state_save(&w, "exit") != 0) {
        w.st.state_errors++;
        w.st.state_persist_failed = 1;
        always("FINAL state save failed; progress on disk stays at the last successful offset");
        if (rc == 0 && (w.pending_advances > 0 || w.st.state_persist_failed)) {
            if (exit_reason != NULL && strcmp(exit_reason, "state_persist_failed") != 0)
                snprintf(w.st.exit_reason, sizeof(w.st.exit_reason), "state_persist_failed");
            rc = 5;
        }
    }
    publish_status(&w, rc == 5 ? "error" : "stopped");

    always("exit reason=%s processed=%llu duplicates=%llu invalid=%llu gaps=%llu resets=%llu "
           "provider_retries=%llu offset=%lld state_saves=%llu state_errors=%llu",
           w.st.exit_reason, w.st.events_processed, w.st.duplicates, w.st.invalid_lines,
           w.st.gaps, w.st.seq_resets, w.st.provider_retries, w.rd.off,
           w.st.state_saves, w.st.state_errors);
    always("file identity: reason=%s offset=%lld prefix_hash=%016llx resets=%llu legacy_rescans=%llu "
           "replacements=%llu truncations=%llu",
           t6b_open_reason_name(w.rd.last_reason), w.rd.off,
           t6b_reader_prefix_hash(&w.rd), w.rd.identity_resets, w.rd.legacy_rescans,
           w.rd.replacements, w.rd.truncations);

    if (w.have_pend)
        always("WARNING: event id=%s was still unprocessed at exit (%d attempts, offset kept at %lld)",
               w.pend.event_id, w.pend_attempts, w.rd.off);

    if (w.prov_deepseek) {
        always("provider summary: name=deepseek model=%s calls=%lu ok=%lu err=%lu timeout=%lu "
               "last_http=%d last_curl=%d last_class=%s last_latency=%lldms last_resp_bytes=%llu",
               w.ds.cfg.model, w.ds.calls, w.ds.ok, w.ds.err, w.ds.timeouts,
               w.ds.last_http_status, w.ds.last_curl_code, w.ds.last_class,
               w.ds.last_latency_ms, w.ds.last_resp_bytes);
    } else {
        always("provider summary: name=mock calls=%lu (no network)", w.mock.calls);
    }

    t6b_provider_fini(&w.prov);
    if (w.prov_deepseek) t6b_ds_close(&w.prov);
    else t6b_mock_close(&w.prov);
    t6b_reader_free(&w.rd);
    lock_release(&w);

    if (out != NULL) *out = w.st;
    return rc;
}

/* ---------------- main ---------------- */

/* T9-29 P0：注册表自测入口（不开麦、不消费事件、不执行技能）
 *
 * 用法：ai_worker --conf <worker.conf> --self-test-registry "播放周杰伦的晴天"
 *
 * 为什么要这个入口：注册表的价值在"归属与开关"，而这两样在真机上的组合（music 开、
 * time/alarm 关、App 快照可能又关一个）很难靠"说一句话看反应"验证。这个入口把
 * "这句话会被谁接、依据是什么"直接打印出来，真机和 host 走同一条代码路径。
 */
static int t929_self_test_registry(const t6b_config *c, const char *text)
{
    sk_registry r;
    ir_result ir;
    char path[T6B_PATH_MAX];
    char err[96];
    int hit, ridx;
    const char *id;

    if (c == NULL || text == NULL) return 2;
    if (sk_registry_init(&r) != 0) {
        printf("registry_init=FAILED(table self-check)\n");
        return 2;
    }
    aiw_registry_apply_config(&r, c);

    if (c->skills_manifest[0] != '\0') snprintf(path, sizeof(path), "%s", c->skills_manifest);
    else snprintf(path, sizeof(path), "%s/skills.json", c->state_dir);
    err[0] = '\0';
    (void)sk_manifest_load(&r, path, err, sizeof(err));

    printf("registry: count=%d rules_hash=%08lx manifest=%d rejects=%lu mask=0x%03x\n",
           r.count, r.rules_hash & 0xFFFFFFFFUL, r.manifest_loaded, r.manifest_rejects,
           sk_registry_factory_mask(&r));
    printf("manifest: path=%s result=%s\n", path,
           r.manifest_loaded ? "loaded" : (err[0] != '\0' ? err : "absent"));

    hit = ir_classify(text, &ir);
    printf("text=%s\nintent=%s\nrule=%s\narg=%s\ncomplete=%d\n",
           text, hit ? ir_intent_name(ir.intent) : "none", hit ? ir.rule : "-",
           hit ? ir.arg : "-", hit ? ir.complete : 0);
    if (!hit) {
        printf("claim=none(no-intent)\n");
        return 0;
    }
    ridx = sk_registry_claim(&r, ir.intent, ir.arg);
    if (ridx < 0) {
        printf("claim=none(unregistered-intent)\n");
        return 0;
    }
    id = sk_registry_at(&r, ridx)->id;
    printf("skill=%s\nowner=%s\non=%d\n",
           id, sk_owner_name(sk_registry_owner(&r, ridx)), sk_registry_enabled(&r, ridx));
    printf("decision=%s\n",
           (sk_registry_owner(&r, ridx) == SK_OWN_FACTORY) ? "PASS(factory-executes)"
                                                          : "TAKE(we-execute-or-model)");
    return 0;
}

static void usage(void)
{
    fprintf(stdout,
        "usage: ai_worker [options]\n"
        "  --work-dir DIR        events.jsonl directory (default %s)\n"
        "  --state-dir DIR       consumer state/lock/status directory (default %s)\n"
        "  --events-file NAME    event file name, no path separators (default %s)\n"
        "  --poll-ms N           idle poll interval (default 200)\n"
        "  --status-every-ms N   status file refresh interval (default 1000)\n"
        "  --max-record-bytes N  per-line limit (default 8192)\n"
        "  --state-sync-every N  persist consumer state every N records (default 1)\n"
        "  --idle-exit-ms N      exit after N ms without new data (0 = run forever)\n"
        "  --max-events N        exit after N processed events (0 = no limit)\n"
        "  --max-runtime-ms N    exit after N ms of runtime (0 = no limit)\n"
        "  --provider-retry-max N  retries before the event is reported stuck (default 5)\n"
        "  --provider-backoff-ms N first retry backoff (default 200)\n"
        "  --provider-backoff-max-ms N retry backoff cap (default 2000)\n"
        "  --state-retry-ms N    state persist retry interval (default 100)\n"
        "  --state-fail-exit-ms N give up consuming after N ms of failed persists (default 3000)\n"
        "  --provider mock|deepseek  provider implementation used when models.json is absent\n"
        "  --models PATH         T9-08C: multi-vendor model config written by the App\n"
        "                        (default /data/data/com.tgz02.voice/files/models.json)\n"
        "  --no-models           ignore the App model config, use --provider only\n"
        "  --api-key-file PATH   API key file (default %s), only for provider=deepseek\n"
        "  --deepseek-model M    model name (default %s)\n"
        "  --deepseek-base-url U base url (default %s); %s is appended once\n"
        "  --deepseek-connect-timeout-ms N  connect timeout (default %d)\n"
        "  --deepseek-timeout-ms N          total timeout (default %d)\n"
        "  --reply-log PATH      append each successful answer as one JSON line (default off)\n"
        "  --tts-queue-dir DIR   hand each successful answer to the factory TTS executor\n"
        "  --inbox DIR           T9-06: validated UI submit channel (<event_id>.json)\n"
        "  --inbox-result DIR    where accepted/refused requests are answered\n"
        "  --inbox-rejected DIR  where refused request files are parked\n"
        "  --inbox-queue-cap N   refuse when the accepted TTS queue already holds N items\n"
        "  --inbox-rate N        max accepted submissions per rate window\n"
        "  --inbox-allowed-uid N owner uid allowed to submit (repeatable)\n"
        "                        (local persistent queue, idempotent per event_id; default off)\n"
        "  --ui-events DIR       T9-07: publish read-only UI events + status under DIR\n"
        "                        (one file per turn, no key, no request body; default off)\n"
        "  --ui-events-gid N     group owner of the event files (the UI app's gid; 0 = root)\n"
        "  --ui-events-max-files N  keep at most N event files (default 512)\n"
        "  --ui-status-every-ms N   status.public.json refresh interval (default 1000)\n"
        "  --conf PATH           load provider/context settings from a key=value file\n"
        "                        (CLI options still win; no credential is stored there)\n"
        "  --temperature X       sampling temperature 0.0-2.0 (default %.1f)\n"
        "  --max-tokens N        completion limit (default %d)\n"
        "  --base-url U          alias of --deepseek-base-url\n"
        "  --model M             alias of --deepseek-model\n"
        "  --context 0|1         multi-turn context (default 0 = every turn independent)\n"
        "  --context-max-messages N  keep at most N messages, whole turns only (default %d)\n"
        "  --context-file PATH   context json (default <state-dir>/context.json)\n"
        "  --clear-context       delete the stored context and exit\n"
        "  --echo-filter 0|1     drop ASR events that echo our own TTS playback (default 1)\n"
        "  --echo-no-command 0|1 also drop events with no command left after wake/filler strip\n"
        "  --route-native 0|1    route factory base intents (volume/weather/screen/time) natively\n"
        "  --gate 0|1            hold ASR finals briefly and merge revisions (default 1)\n"
        "  --gate-debounce-ms N  continue-speaking window before submitting (default 450)\n"
        "  --gate-max-hold-ms N  hard cap on how long one utterance may be held (default 2500)\n"
        "  --gate-cross-session 0|1  merge a dangling utterance with the next session (default 1)\n"
        "  --gate-cross-session-ms N max gap for that merge (default 1200)\n"
        "  --session 0|1         track the conversation session state machine (default 1)\n"
        "  --session-timeout-ms N follow-up wait after playback ends (default 12000)\n"
        "  --system-prompt TEXT  system message put at messages[0] (empty = built-in default)\n"
        "  --system-prompt-file PATH  read the system message from a UTF-8 file\n"
        "                        (default 1; e.g. a bare wake word or a trailing '嗯')\n"
        "  --mock-reply TEXT     fixed mock reply text\n"
        "  --mock-delay-ms N     simulate provider latency\n"
        "  --mock-fail-from N    mock always fails from call N on\n"
        "  --mock-fail-times N   mock fails the first N calls, then succeeds\n"
        "  --mock-timeout-from N mock always times out from call N on\n"
        "  --verbose             per-event log lines\n"
        "  --help                this help\n"
        "\nexit codes: 0 ok, 2 usage, 3 already running, 4 init failed, 5 state persist failed,\n"
        "            6 file identity failed (prefix fingerprint cannot be verified/updated)\n",
        T6B_WORK_DIR_DEFAULT, T6B_STATE_DIR_DEFAULT, T6B_EVENTS_NAME_DEFAULT,
        T6B_DS_KEY_FILE_DEFAULT, T6B_DS_MODEL_DEFAULT, T6B_DS_BASE_URL_DEFAULT,
        T6B_DS_PATH_SUFFIX, T6B_DS_CONNECT_MS_DEFAULT, T6B_DS_TIMEOUT_MS_DEFAULT,
        T6B_DS_TEMP_DEFAULT, T6B_DS_MAX_TOKENS_DEFAULT, CV_DEFAULT_MAX_MESSAGES);
}

static int need_str(int argc, char **argv, int i, const char **out)
{
    if (i + 1 >= argc) return -1;
    *out = argv[i + 1];
    return 0;
}

int main(int argc, char **argv)
{
    t6b_config cfg;
    char err[192];
    int i;
    int rc;

    t6b_config_defaults(&cfg);

    /*
     * T7-01：先把 --conf 指定的配置文件加载进来（CLI 参数随后覆盖它）。
     * 顺序是"先扫一遍 --conf，再正常解析参数"，所以命令行里 --conf 写在前后都一样。
     */
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--conf") == 0 && i + 1 < argc) {
            char cerr[160];
            int applied = 0;

            cerr[0] = '\0';
            snprintf(cfg.conf_path, sizeof(cfg.conf_path), "%s", argv[i + 1]);
            if (wc_load(&cfg, cfg.conf_path, &applied, cerr, sizeof(cerr)) != 0) {
                fprintf(stderr, "config file error: %s (%s)\n", cerr, cfg.conf_path);
                return 2;
            }
            break;
        }
    }

#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);
#endif
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

#ifdef _WIN32
    _setmode(1, _O_BINARY);
#endif
    setvbuf(stdout, NULL, _IOLBF, 0);

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = NULL;

        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) { usage(); return 0; }
        else if (strcmp(a, "--verbose") == 0) { cfg.verbose = 1; continue; }
        else if (strcmp(a, "--self-test-music") == 0) {
            /* T9-25：离线/在线验证音乐链路（不经过 ASR，不需要说话）：
             * 分类 -> 抽歌名 -> 真的调 am 把命令投给 App 的 MusicService。
             * 用法：ai_worker --self-test-music "播放周杰伦的晴天" */
            t8_skill_req mreq;
            t8_skill_result mres;
            ir_result mir;
            char q[192];
            const char *txt = NULL;

            if (need_str(argc, argv, i, &txt)) goto bad;
            memset(&mir, 0, sizeof(mir));
            memset(&mreq, 0, sizeof(mreq));
            memset(&mres, 0, sizeof(mres));
            printf("text=%s\n", txt);
            if (!ir_classify(txt, &mir)) {
                printf("intent=(none)  -- would go to AI\n");
                return 0;
            }
            printf("intent=%s rule=%s arg=%s complete=%d\n",
                   ir_intent_name(mir.intent), mir.rule, mir.arg, mir.complete);
            if (mir.intent != IR_MUSIC) {
                printf("not a music intent\n");
                return 0;
            }
            q[0] = '\0';
            if (strcmp(mir.arg, "play") == 0) {
                if (ir_music_query(txt, q, sizeof(q)) > 0) printf("query=%s\n", q);
                else printf("query=(none) -> playlist 我喜欢\n");
            }
            t8_skill_req_init(&mreq, T8_SK_MUSIC, "selftest");
            snprintf(mreq.text, sizeof(mreq.text), "%s", txt);
            if (mir.arg[0] != '\0') (void)t8_skill_req_arg(&mreq, mir.arg);
            /* 给技能一个"只带默认配置"的 worker 上下文：这样自测也会真的写 listen_hold，
             * 和正式运行时走同一条"禁止续听"路径（否则自测是另一条代码路，验不出问题） */
            {
                t6b_worker *nw = (t6b_worker *)calloc(1, sizeof(t6b_worker));
                if (nw != NULL) {
                    t6b_config_defaults(&nw->cfg);
                    rc = t9_skill_music_exec(&mreq, &mres, nw);
                    free(nw);
                } else {
                    rc = t9_skill_music_exec(&mreq, &mres, NULL);
                }
            }
            printf("code=%d speech=%s\n", rc, mres.message);
            return 0;
        }
        else if (strcmp(a, "--self-test-token") == 0) {
            /* T9-29 P1：打印一条语音的决策令牌（调试/联调用，与 Hook 同一份实现）。
             * 用法：ai_worker --self-test-token <event_id> <gen> */
            char tok[OWN_TOK_MAX];

            if (i + 2 >= argc) goto bad;
            if (own_token(argv[i + 1], atoll(argv[i + 2]), tok, sizeof(tok)) != 0) {
                printf("token=FAILED\n");
                return 2;
            }
            printf("%s\n", tok);
            return 0;
        }
        else if (strcmp(a, "--self-test-registry") == 0) {
            /* T9-29 P0：注册表自测（归属/开关/Shadow 判定）。
             * 用法：ai_worker --conf <conf> --self-test-registry "播放周杰伦的晴天" */
            if (need_str(argc, argv, i, &v)) goto bad;
            return t929_self_test_registry(&cfg, v);
        }
        else if (strcmp(a, "--self-test-alarm") == 0) {
            /* T9-17：离线验证闹钟技能解析（标签/时间/话术），不进主循环、不碰设备。
             * 用法：ai_worker --self-test-alarm "5分钟后提醒我起床" */
            t9_alarm_ctx actx;
            t8_skill_req sreq;
            t8_skill_result sres;
            const char *txt = NULL;
            char jpath[256];
            FILE *jfp;

            if (need_str(argc, argv, i, &txt)) goto bad;
            memset(&actx, 0, sizeof(actx));
            t9_alarm_defaults(&actx);
            snprintf(actx.work_dir, sizeof(actx.work_dir), "%s", "/data/local/tmp/t9_17_selftest");
            (void)wu_mkdir_p(actx.work_dir);

            memset(&sreq, 0, sizeof(sreq));
            sreq.argc = 0;
            snprintf(sreq.session, sizeof(sreq.session), "%s", "selftest");
            snprintf(sreq.text, sizeof(sreq.text), "%s", txt);

            snprintf(jpath, sizeof(jpath), "%s/alarm_request.public.json", actx.work_dir);
            (void)wu_unlink(jpath);          /* 每次自测从干净状态开始 */

            memset(&sres, 0, sizeof(sres));
            rc = t9_skill_alarm_exec(&sreq, &sres, &actx);
            printf("text=%s\ncode=%d\nspeech=%s\n", txt, rc, sres.message);
            jfp = fopen(jpath, "r");
            if (jfp != NULL) {
                char jbuf[512];
                size_t jn = fread(jbuf, 1, sizeof(jbuf) - 1, jfp);
                jbuf[jn] = '\0';
                printf("json=%s\n", jbuf);
                fclose(jfp);
            } else {
                printf("json=(none)\n");
            }
            return 0;
        }
#if defined(T6B_DL_TESTING) && defined(T6B_DL_TEST_ENV)
        /* T7-10：测试构建专属入口（生产构建里这一整段都不存在，连字符串都没有） */
        else if (strcmp(a, "--marker-selftest") == 0) {
            if (need_str(argc, argv, i, &v)) goto bad;
            return dl_mk_selftest(v);
        }
#endif

        if (strcmp(a, "--work-dir") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.work_dir, sizeof(cfg.work_dir), "%s", v); i++; }
        else if (strcmp(a, "--state-dir") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.state_dir, sizeof(cfg.state_dir), "%s", v); i++; }
        else if (strcmp(a, "--events-file") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.events_name, sizeof(cfg.events_name), "%s", v); i++; }
        else if (strcmp(a, "--poll-ms") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.poll_ms = atoi(v); i++; }
        else if (strcmp(a, "--status-every-ms") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.status_interval_ms = atoi(v); i++; }
        else if (strcmp(a, "--max-record-bytes") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.max_record_bytes = atoi(v); i++; }
        else if (strcmp(a, "--state-sync-every") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.state_sync_every = atoi(v); i++; }
        else if (strcmp(a, "--idle-exit-ms") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.idle_exit_ms = atoll(v); i++; }
        else if (strcmp(a, "--max-events") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.max_events = atoll(v); i++; }
        else if (strcmp(a, "--max-runtime-ms") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.max_runtime_ms = atoll(v); i++; }
        else if (strcmp(a, "--provider-retry-max") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.provider_retry_max = atoi(v); i++; }
        else if (strcmp(a, "--provider-backoff-ms") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.provider_backoff_ms = atoi(v); i++; }
        else if (strcmp(a, "--provider-backoff-max-ms") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.provider_backoff_max_ms = atoi(v); i++; }
        else if (strcmp(a, "--state-retry-ms") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.state_retry_ms = atoi(v); i++; }
        else if (strcmp(a, "--state-fail-exit-ms") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.state_fail_exit_ms = atoll(v); i++; }
        else if (strcmp(a, "--mock-reply") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.mock.reply, sizeof(cfg.mock.reply), "%s", v); i++; }
        else if (strcmp(a, "--mock-delay-ms") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.mock.delay_ms = atoi(v); i++; }
        else if (strcmp(a, "--mock-fail-from") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.mock.fail_from_call = atoi(v); i++; }
        else if (strcmp(a, "--mock-fail-times") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.mock.fail_first_calls = atoi(v); i++; }
        else if (strcmp(a, "--mock-timeout-from") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.mock.timeout_from_call = atoi(v); i++; }
        else if (strcmp(a, "--models") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.models_path, sizeof(cfg.models_path), "%s", v); cfg.models_enabled = 1; i++; }
        else if (strcmp(a, "--no-models") == 0) { cfg.models_enabled = 0; continue; }
        else if (strcmp(a, "--provider") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.provider_name, sizeof(cfg.provider_name), "%s", v); i++; }
        else if (strcmp(a, "--api-key-file") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.deepseek.api_key_file, sizeof(cfg.deepseek.api_key_file), "%s", v); i++; }
        else if (strcmp(a, "--deepseek-model") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.deepseek.model, sizeof(cfg.deepseek.model), "%s", v); i++; }
        else if (strcmp(a, "--deepseek-base-url") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.deepseek.base_url, sizeof(cfg.deepseek.base_url), "%s", v); i++; }
        else if (strcmp(a, "--deepseek-connect-timeout-ms") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.deepseek.connect_timeout_ms = atoi(v); i++; }
        else if (strcmp(a, "--deepseek-timeout-ms") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.deepseek.total_timeout_ms = atoi(v); i++; }
        else if (strcmp(a, "--reply-log") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.reply_log, sizeof(cfg.reply_log), "%s", v); i++; }
        else if (strcmp(a, "--tts-queue-dir") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.tts_queue, sizeof(cfg.tts_queue), "%s", v); i++; }
        else if (strcmp(a, "--inbox") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.inbox.inbox_dir, sizeof(cfg.inbox.inbox_dir), "%s", v); cfg.inbox_enabled = 1; i++; }
        else if (strcmp(a, "--inbox-result") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.inbox.result_dir, sizeof(cfg.inbox.result_dir), "%s", v); i++; }
        else if (strcmp(a, "--inbox-rejected") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.inbox.rejected_dir, sizeof(cfg.inbox.rejected_dir), "%s", v); i++; }
        else if (strcmp(a, "--inbox-queue-cap") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.inbox.queue_cap = atoi(v); i++; }
        else if (strcmp(a, "--inbox-rate") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.inbox.rate_max = atoi(v); i++; }
        else if (strcmp(a, "--inbox-rate-window-ms") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.inbox.rate_window_ms = atoi(v); i++; }
        else if (strcmp(a, "--inbox-allowed-uid") == 0) { if (need_str(argc, argv, i, &v)) goto bad; if (cfg.inbox.allowed_count < TI_MAX_UIDS) { cfg.inbox.allowed_uids[cfg.inbox.allowed_count] = (unsigned int)strtoul(v, NULL, 10); cfg.inbox.allowed_count++; } i++; }
        else if (strcmp(a, "--inbox-no-uid-check") == 0) { cfg.inbox.enforce_uid = 0; continue; }
        else if (strcmp(a, "--inbox-scan-cap") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.inbox.max_scan_per_poll = atoi(v); i++; }
        else if (strcmp(a, "--inbox-rejected-max") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.inbox.rejected_max_files = atoi(v); i++; }
        else if (strcmp(a, "--inbox-result-max") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.inbox.result_max_files = atoi(v); i++; }
else if (strcmp(a, "--ui-events") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.ui_events_dir, sizeof(cfg.ui_events_dir), "%s", v); cfg.ui_events_enabled = 1; i++; }
else if (strcmp(a, "--ui-events-gid") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.ui_events_gid = atoi(v); i++; }
else if (strcmp(a, "--ui-events-max-files") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.ui_events_max_files = atoi(v); i++; }
else if (strcmp(a, "--ui-status-every-ms") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.ui_status_interval_ms = atoi(v); i++; }
        else if (strcmp(a, "--conf") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.conf_path, sizeof(cfg.conf_path), "%s", v); i++; }
        else if (strcmp(a, "--temperature") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.deepseek.temperature = atof(v); i++; }
        else if (strcmp(a, "--max-tokens") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.deepseek.max_tokens = atoi(v); i++; }
        else if (strcmp(a, "--thinking") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.deepseek.thinking, sizeof(cfg.deepseek.thinking), "%s", v); i++; }
        else if (strcmp(a, "--base-url") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.deepseek.base_url, sizeof(cfg.deepseek.base_url), "%s", v); i++; }
        else if (strcmp(a, "--model") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.deepseek.model, sizeof(cfg.deepseek.model), "%s", v); i++; }
        else if (strcmp(a, "--context") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.context_enabled = atoi(v) ? 1 : 0; i++; }
        else if (strcmp(a, "--context-max-messages") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.context_max_messages = atoi(v); i++; }
        else if (strcmp(a, "--context-file") == 0) { if (need_str(argc, argv, i, &v)) goto bad; snprintf(cfg.context_file, sizeof(cfg.context_file), "%s", v); i++; }
        else if (strcmp(a, "--clear-context") == 0) { cfg.clear_context = 1; continue; }
        else if (strcmp(a, "--echo-filter") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.echo_filter = (atoi(v) != 0); i++; }
        else if (strcmp(a, "--echo-no-command") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.echo_no_command = (atoi(v) != 0); i++; }
        else if (strcmp(a, "--route-native") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.route_native = (atoi(v) != 0); i++; }
        else if (strcmp(a, "--gate") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.gate.enabled = (atoi(v) != 0); i++; }
        else if (strcmp(a, "--gate-debounce-ms") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.gate.debounce_ms = atoi(v); i++; }
        else if (strcmp(a, "--gate-max-hold-ms") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.gate.max_hold_ms = atoi(v); i++; }
        else if (strcmp(a, "--gate-cross-session") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.gate.cross_session = (atoi(v) != 0); i++; }
        else if (strcmp(a, "--gate-cross-session-ms") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.gate.cross_session_ms = atoi(v); i++; }
        else if (strcmp(a, "--session") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.session.enabled = (atoi(v) != 0); i++; }
        else if (strcmp(a, "--session-timeout-ms") == 0) { if (need_str(argc, argv, i, &v)) goto bad; cfg.session.timeout_ms = atoi(v); i++; }
        else if (strcmp(a, "--system-prompt") == 0) {
            if (need_str(argc, argv, i, &v)) goto bad;
            snprintf(cfg.deepseek.system_prompt, sizeof(cfg.deepseek.system_prompt), "%s", v);
            i++;
        }
        else if (strcmp(a, "--system-prompt-file") == 0) {
            FILE *sf;
            size_t rn;
            if (need_str(argc, argv, i, &v)) goto bad;
            sf = fopen(v, "rb");
            if (sf == NULL) {
                fprintf(stderr, "cannot open --system-prompt-file %s\n", v);
                return 2;
            }
            rn = fread(cfg.deepseek.system_prompt, 1,
                       sizeof(cfg.deepseek.system_prompt) - 1, sf);
            fclose(sf);
            cfg.deepseek.system_prompt[rn] = '\0';
            while (rn > 0 && (cfg.deepseek.system_prompt[rn - 1] == '\n' ||
                              cfg.deepseek.system_prompt[rn - 1] == '\r')) {
                cfg.deepseek.system_prompt[--rn] = '\0';
            }
            i++;
        }
        else {
            fprintf(stderr, "unknown option: %s\n", a);
            usage();
            return 2;
        }
        continue;
bad:
        fprintf(stderr, "option needs a value: %s\n", a);
        usage();
        return 2;
    }

    if (cfg.inbox_enabled && cfg.tts_queue[0] != '\0') {
        /* the depth cap counts the accepted queue, so follow --tts-queue-dir */
        snprintf(cfg.inbox.queue_dir, sizeof(cfg.inbox.queue_dir), "%s/queue", cfg.tts_queue);
        snprintf(cfg.inbox.inflight_dir, sizeof(cfg.inbox.inflight_dir), "%s/inflight", cfg.tts_queue);
    }

    if (t6b_config_check(&cfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "config error: %s\n", err);
        return 2;
    }

    rc = t6b_worker_run(&cfg, NULL);
    if (rc == 3) {
        fprintf(stderr, "already running (flock held)\n");
        return 3;
    }
    if (rc == 4) {
        fprintf(stderr, "worker init failed\n");
        return 4;
    }
    if (rc == 5) {
        fprintf(stderr, "state persist failed; progress not durable\n");
        return 5;
    }
    if (rc == 6) {
        fprintf(stderr, "file identity failed; prefix fingerprint cannot be verified or updated\n");
        return 6;
    }
    return 0;
}
