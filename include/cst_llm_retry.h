#ifndef CST_LLM_RETRY_H
#define CST_LLM_RETRY_H

#include <stddef.h>

/* Retry pacing for provider rate limits (HTTP 429).
 *
 * A 429 from a gateway like TokenHub means "you spent your tokens-per-minute
 * budget": retrying a 20K-token request after one second just burns another
 * 20K against the same window, so the naive exponential backoff in the old
 * code failed the whole turn. These helpers keep two things separate:
 *   - the wait after a rejection: honour Retry-After when the gateway sends
 *     one, otherwise back off exponentially with a bounded jitter;
 *   - the client-side budget: a sliding 60 s window of the tokens the last
 *     requests spent, so a request waits instead of tripping the limit.
 * Everything here is pure except cst_tpm_* which only holds a counter. */

/* Parse a Retry-After header value: delta-seconds ("30", "1.5") or an
 * HTTP-date. Returns milliseconds, 0 when the value is unusable, and caps at
 * CST_RETRY_AFTER_MAX_MS. */
#define CST_RETRY_AFTER_MAX_MS 600000L /* 10 min */
long cst_retry_after_ms(const char *value);

/* Wait before retry number `attempt` (0-based). Honours retry_after_ms when
 * non-zero, else 2s << attempt capped at CST_RETRY_BACKOFF_MAX_MS, plus up to
 * `jitter_ms` of pseudo-random extra so a fleet of workers does not resync.
 * `jitter` is supplied by the caller (tests pass a fixed value). */
#define CST_RETRY_BACKOFF_BASE_MS 2000L
#define CST_RETRY_BACKOFF_MAX_MS 120000L /* 2 min */
long cst_retry_backoff_ms(int attempt, long retry_after_ms, unsigned jitter);

/* Variant of cst_retry_after_ms that also reports whether a valid header was
 * present: distinguishes "Retry-After: 0" (present, retry now, 0 ms) and an
 * HTTP-date in the past (present, 0 ms) from a missing/garbage header. */
long cst_retry_after_parse(const char *value, int *present);

/* Backoff honouring an explicit Retry-After even when its delay is 0 ms.
 * When has_retry_after == 0, behaves exactly like cst_retry_backoff_ms. */
long cst_retry_backoff_ms_ex(int attempt, long retry_after_ms,
                             int has_retry_after, unsigned jitter);

/* How many times a 429 may be retried within one LLM call. Read from
 * HERMIT_RETRY_429; default 6, clamped to [1, 20]. */
int cst_retry_429_default(void);

/* Total seconds spent waiting across `n` 429 retries with no Retry-After,
 * i.e. the 2s,4s,8s,... curve. For the final error message. */
long cst_retry_429_total_s(int n);

/* --- tokens-per-minute pacer -------------------------------------------- */

#define CST_TPM_SLOTS 64

typedef struct {
  double ts_ms[CST_TPM_SLOTS];
  long tokens[CST_TPM_SLOTS];
  int head;   /* oldest entry */
  int count;  /* entries in use */
  long budget; /* tokens per 60 s; 0 = pacing off */
} cst_tpm_t;

/* Budget from HERMIT_TPM (or CST_TPM); 0 or unset = off. */
long cst_tpm_budget_from_env(void);

void cst_tpm_init(cst_tpm_t *t, long budget);
/* Tokens recorded in the last 60 s ending at now_ms. */
long cst_tpm_used(const cst_tpm_t *t, double now_ms);
/* Milliseconds to wait before `want` more tokens fit the budget, or 0. */
long cst_tpm_wait_ms(const cst_tpm_t *t, long want, double now_ms);
/* Record a finished request: its tokens count against the next 60 s. */
void cst_tpm_record(cst_tpm_t *t, long tokens, double now_ms);

/* --- adaptive pacing learned from 429s ----------------------------------
 *
 * Off until the gateway actually refuses a request: the client never guesses
 * a limit it has not hit. A 429 says "the last minute of traffic did not
 * fit", so that minute -- the requests and tokens already accepted -- becomes
 * the learned ceiling, and the retry waits for room inside it instead of
 * resending into a saturated window. Traffic that keeps succeeding relaxes
 * the ceiling again (~3% per answered request), so one bad minute does not
 * throttle the rest of the process. */

#define CST_ADAPT_SLOTS 64

typedef struct {
  double ts_ms[CST_ADAPT_SLOTS];
  long tokens[CST_ADAPT_SLOTS];
  int head;
  int count;
  long rpm;     /* learned requests/min ceiling, 0 = not learned */
  long tpm;     /* learned tokens/min ceiling, 0 = not learned */
  int active;   /* 1 once a 429 armed the governor */
  int refused;  /* 429s folded in, for status text */
} cst_adapt_t;

void cst_adapt_init(cst_adapt_t *a);
/* One finished attempt and what it spent (0 for a refusal, which still
 * occupied the gateway's request budget). Also relaxes on success. */
void cst_adapt_request(cst_adapt_t *a, long tokens, double now_ms);
/* Fold a 429 into the ceiling and arm pacing. Never loosens it. */
void cst_adapt_on_429(cst_adapt_t *a, double now_ms);
/* Ms to wait before sending `want` tokens, 0 while inside the ceiling. */
long cst_adapt_wait_ms(const cst_adapt_t *a, long want, double now_ms);
/* Learned ceilings for status text; either may stay 0 (unknown). */
void cst_adapt_limits(const cst_adapt_t *a, long *rpm, long *tpm);

#endif
