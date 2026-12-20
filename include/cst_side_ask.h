#ifndef CST_SIDE_ASK_H
#define CST_SIDE_ASK_H

/* Side ask (旁问): a read-only fork of the main session context.
 * Shared by WebUI (/api/side_ask/…) and the TUI split pane. */

#include "cst_agent.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cst_side_ask cst_side_ask_t;

/* Stable role prompt for the inspector agent. */
const char *cst_side_ask_role_prompt(void);

/* Fork main's recent transcript into a new read-only child agent.
 * On success returns an owned handle; on failure NULL and fills err. */
cst_side_ask_t *cst_side_ask_start(cst_agent_t *main, char *err, size_t err_sz);

/* Cancel in-flight turn (if any), destroy the child, remove its jsonl. */
void cst_side_ask_discard(cst_side_ask_t **sa);

const char *cst_side_ask_id(const cst_side_ask_t *sa);
cst_agent_t *cst_side_ask_agent(cst_side_ask_t *sa);
int cst_side_ask_busy(const cst_side_ask_t *sa);
int cst_side_ask_live(const cst_side_ask_t *sa);
const char *cst_side_ask_answer(const cst_side_ask_t *sa);
/* Locked strdup of the captured answer; caller frees. NULL if empty. */
char *cst_side_ask_dup_answer(const cst_side_ask_t *sa);
/* Messages seeded from main before the first 旁问 turn. */
int cst_side_ask_seed_count(const cst_side_ask_t *sa);
/* Build JSON array of post-seed user/assistant dialogue turns (owned string). */
char *cst_side_ask_dialogue_json(cst_side_ask_t *sa);

/* Mark busy/live around a caller-driven turn thread. */
int cst_side_ask_begin_turn(cst_side_ask_t *sa, char *err, size_t err_sz);
void cst_side_ask_end_turn(cst_side_ask_t *sa);
void cst_side_ask_set_live(cst_side_ask_t *sa, int live);
/* Wait until live==0 (after cancel). */
void cst_side_ask_wait_idle(cst_side_ask_t *sa);

/* Capture last assistant prose into sa->answer (call after a finished turn). */
void cst_side_ask_capture_answer(cst_side_ask_t *sa);

/* Append an explicit inject note onto the main session transcript.
 * text may be NULL to use the last captured answer. Returns 0 / -1. */
int cst_side_ask_inject(cst_agent_t *main, const char *side_id, const char *text,
                        char *err, size_t err_sz);

#ifdef __cplusplus
}
#endif

#endif /* CST_SIDE_ASK_H */
