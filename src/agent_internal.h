#ifndef CST_AGENT_INTERNAL_H
#define CST_AGENT_INTERNAL_H

/* Declarations shared between the translation units the agent loop was split
 * into (agent_loop.c, prompt_build.c, ...). Nothing here is part of the
 * library's public surface: include/cst_agent.h stays the contract. */

#include "cst_agent.h"
#include "cst_attach.h"
#include "cst_metrics.h"
#include "cst_perms.h"
#include "mm_tool.h"
#include "ctl.h"
#include "cst_util.h"
#include "os_compat.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* AGENTS.md text injected into the prompt, capped (shared by the prompt
 * builder and the note that reports a change). */
#define PROJECT_NOTES_MAX (16 * 1024)

/* Session keeps tool output up to this size; the wire cap is separate. */
#define TOOL_OUT_CAP (48 * 1024)
#define READ_FP_MAX 256
#define FAIL_FP_MAX 32
#define PAR_MAX_DEFAULT 8
#define PAR_MAX_HARD 16
#define MAX_CTL_RETRIES 3

/* The agent, one tool call, and one model step of a turn. Shared by every TU
 * of the loop; see include/cst_agent.h for the opaque cst_agent_t. */
typedef struct {
  uint64_t hash;
  unsigned epoch;
} read_fp_t;

/* One staged attachment for the next user message. deferred=1 means the
 * source file has only been probed: its bytes are still on disk and are
 * copied at send time, after re-checking existence and magic. */
typedef struct {
  int deferred; /* 0 stored, 1 source path, 2 in-memory bytes */
  char source_path[OS_PATH_MAX];
  cst_attach_source_t source;
  char *data; /* deferred==2: bytes owned until send */
  size_t data_len;
  cst_attachment_t att;
} pending_attach_t;

struct cst_agent {
  cst_agent_config_t cfg;
  cst_session_t *session;
  cst_metrics_t *metrics;
  volatile int cancel;
  unsigned write_epoch;
  read_fp_t reads[READ_FP_MAX];
  int nreads;
  /* this user turn: failing calls (hash -> count) and applied writes */
  struct {
    uint64_t hash;
    int count;
  } fails[FAIL_FP_MAX];
  int nfails;
  read_fp_t writes[FAIL_FP_MAX];
  int nwrites;
  int turn_no;
  int cur_step; /* step number attached to messages as they are persisted */
  char *notes; /* AGENTS.md text, or NULL */
  char *todo;  /* latest todo_write list, or NULL */
  char undo_tag[64];
  long last_prompt_tokens;
  cst_perms_t *perms;
  /* Images/files the user picked for the next turn (owned; consumed on send).
   * Path-picked files stay deferred until the turn begins. */
  pending_attach_t *pending;
  int npending, cappending;
  /* Prefix cache: the request is the frozen system prompt + tools snapshot
   * followed by the session, which only grows until a rebase. */
  cst_model_caps_t caps;
  char caps_model[128];
  char *tools_json;  /* frozen tools[] (owned) */
  uint64_t tools_sig; /* tool settings it was built from */
  int win_start;      /* first session message still sent (chunked window) */
  uint64_t *prev_hash; /* per-message hashes of the previous request */
  int nprev, capprev;
  uint64_t prev_tools;
  char prev_model[128];
  int rebased;     /* the session was compacted since the last request */
  int prefix_off;  /* DeepSeek refused prefix completion */
  int hints_off;   /* the provider refused cache hints (HTTP 400) */
  int images_off;  /* the provider refused a request with images (HTTP 400) */
  char images_off_model[128]; /* ...for this model */
  /* The model turned out to need the Responses wire (it refused function
   * tools + reasoning_effort on /chat/completions). Learned per model, so it
   * is forgotten when the session switches to another one. */
  int api_style_off;
  char api_style_model[128];
  /* This model refused "xhigh" as a thinking level (Gemini: "Thinking level
   * XHIGH is not supported for this model"). Learned per model, so switching
   * to a newer one tries the level the user asked for again. */
  int effort_high_only;
  char effort_high_model[128];
  /* Completion cap this turn actually sends. Starts at cfg.max_tokens, or at
   * CST_DEFAULT_MAX_TOKENS when the gateway cannot answer without one; grows
   * while the provider proves it was the cap, not the model, that stopped the
   * reply (reasoning_tokens == cap, or finish_reason "length"). */
  int cap_tokens;
  int cap_grows;   /* this turn may raise cap_tokens on a cut-off reply */
  char cache_key[128];
  cst_usage_t usage, turn_usage;
  /* Plugin-suggested next-turn CoT (request-only). Set from turn_end
   * `next_cot`; consumed as a nudge when no higher-priority core nudge
   * applies. Never persisted in the session. Sized for
   * CST_PLUGIN_NEXT_COT_MAX plus an optional "[system] " prefix. */
  char plugin_next_cot[448];
  /* after_answer retry effort override; restored when the turn ends. */
  char hook_effort[16];
  int executed_any; /* this user turn: at least one tool actually executed */
};

typedef enum {
  PC_OK = 0,
  PC_DENIED,
  PC_DUP,
  PC_UNKNOWN,
  PC_INVALID
} pc_status_t;

typedef struct {
  ctl_tool_call_t call; /* owns arg values */
  char *raw_args;       /* native: arguments string as streamed */
  /* native: provider's opaque per-call blob, echoed back on replay (Gemini's
   * extra_content.thought_signature). NULL when the provider sent none. */
  char *extra;
  int invalid;
  int done;
  int exit_code;
  pc_status_t status;
  char *output;
  size_t output_len;
  cst_attachment_t *attach; /* images the tool produced (owned) */
  int nattach;
  const char *origin; /* native / ctl / xml */
  double t_open, t_ready, t_exec_start, t_exec_end;
} pcall_t;

typedef struct {
  cst_agent_t *a;
  const cst_agent_hooks_t *hooks;
  cst_protocol_t proto;
  int step;
  unsigned long revision;
  int final_pass;
  double t0;
  double started_at_ms; /* epoch ms when this step's first request began */
  double ttft_ms;       /* first byte of the step, -1 until reported */
  int have_ttft;
  cst_buf_t text; /* confirmed answer text (no tool syntax) */
  cst_buf_t raw;  /* visible stream with tool syntax, think stripped */
  cst_buf_t think; /* reasoning, kept for providers that want it back */
  size_t raw_mark;
  int in_think;
  int native_opened; /* a native tool call started streaming */
  int cont;          /* prefix continuations done in this step */
  int prefix_break;  /* first message that differs from the last request */
  const char *prefix_reason;
  char tagbuf[16];
  size_t taglen;
  ctl_parser_t *ctl;
  mm_scan_t *mm;
  pcall_t *calls;
  int ncalls;
  int cap;
  int n_native;
  int saw_ready;
  volatile int stop;
  int parse_error;
  char perr[256];
  double native_open_t[64];
  double ctl_open_t;
} turn_t;

/* Bumped when the frozen system prompt's shape changes: sessions written by
 * an older version get a new system message (a one-time cache miss). */
#define PROMPT_VERSION 8

/* The state the frozen system prompt was written in, so a later change can be
 * reported as a note instead of rewriting the prompt. */
typedef struct {
  int plan;
  int ro, del, paused; /* runtime read-only / delegation / pause flags */
  char approval[96];
  char mode[16];
  char branch[128];
  char day[16];
  char notes[24]; /* hash of project notes, "" = none */
  char idx[40];   /* "%llx:%llx" hashes of skills / subagent indexes */
  unsigned long parl_rev; /* shared parliament context revision */
} pstate_t;

/* --- request_build.c ----------------------------------------------------- */

/* One request's messages plus the strings it owns. */
typedef struct {
  cst_message_t *msgs;
  int n;
  int ntail; /* trailing request-only messages (nudge, prefix) */
  char **owned;
  int nowned;
} req_msgs_t;

void agent_req_msgs_free(req_msgs_t *r);
/* Record an owned string on the request (freed with it). */
char *agent_req_own(req_msgs_t *r, char *s);
/* The frozen tools[] JSON for this agent (rebuilt when tool settings change). */
const char *agent_tools_json(cst_agent_t *a);
void agent_reset_prefix_state(cst_agent_t *a);
/* The request for this step: frozen system prompt + window + nudge/prefix. */
long agent_approx_tokens(cst_agent_t *a, int start, int n);
int agent_build_request_msgs(cst_agent_t *a, cst_protocol_t proto,
                             const char *nudge, req_msgs_t *r);
/* Fill an llm request from the agent's config and the built messages. */
void agent_fill_request(cst_agent_t *a, cst_llm_request_t *req,
                        const req_msgs_t *rm, cst_protocol_t proto);
/* Compare this request with the previous one (prefix-cache telemetry). */
void agent_check_prefix(cst_agent_t *a, turn_t *t, const req_msgs_t *r,
                        const char *tools_json);
/* Count one response into the session/turn totals; returns its cost or -1. */
double agent_account(cst_agent_t *a, const cst_llm_stats_t *st);
int agent_images_blocked(const cst_agent_t *a);
uint64_t agent_tools_sig(const cst_agent_t *a);
uint64_t agent_hash_str(uint64_t h, const char *s);
int agent_msgs_have_images(const req_msgs_t *r);
void agent_push_prefix(req_msgs_t *r, const char *text);
void agent_beta_base(const char *base, char *out, size_t n);
/* A tool result frame in the text protocols' "result <id> exit=<n> ..." form. */
char *agent_result_frame(const char *id, int exit_code, const char *body,
                         size_t n, size_t cap);
/* cst_message_is_note's local alias, kept where the frames are built. */
int cst_message_is_note(const cst_message_t *m);
#define msg_is_note cst_message_is_note

/* --- frozen prompt (agent_loop.c) ---------------------------------------- */

/* The session's system prompt for this agent's current state (plugin
 * `prompt` hooks applied; needs a non-const agent to run them). */
char *agent_frozen_prompt(cst_agent_t *a, pstate_t *st);
/* The system message's meta_json for a given prompt state. */
char *agent_system_meta(const cst_agent_t *a, const pstate_t *s);
/* Skip leading ASCII whitespace. */
const char *agent_trim_left(const char *s);

/* --- prompt_build.c ------------------------------------------------------ */

/* "/mode general" (cst_mode_name covers "" and unknown values). */
int agent_math_mode(const cst_agent_config_t *cfg);
/* Current branch from .git/HEAD of the workspace or a parent directory. */
void agent_git_branch(const char *ws, char *out, size_t n);
/* Today's date as YYYY-MM-DD, local time. */
void agent_today(char *out, size_t n);
/* Human-readable approval mode, as written into the prompt and the notes. */
const char *agent_approval_desc(const cst_agent_config_t *cfg);

#ifdef __cplusplus
}
#endif

#endif
