#define _POSIX_C_SOURCE 200809L

#include "cst_llm_retry.h"
#include "os_compat.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TPM_WINDOW_MS 60000.0

static int mon_index(const char *m) {
  static const char *const N[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                  "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  for (int i = 0; i < 12; i++)
    if (strncmp(m, N[i], 3) == 0 && (m[3] == 0 || !isalpha((unsigned char)m[3])))
      return i;
  return -1;
}

/* Days since 1970-01-01 for a civil date (Howard Hinnant's algorithm).
 * Portable: MinGW has no timegm, and strptime is POSIX-only. */
static long days_from_civil(long y, int m, int d) {
  y -= m <= 2;
  long era = (y >= 0 ? y : y - 399) / 400;
  long yoe = y - era * 400;
  long doy = (153L * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + doe - 719468;
}

/* "Wed, 21 Oct 2015 07:28:00 GMT" (RFC 1123), the rfc850 and asctime forms.
 * Returns -1 when the value is not an HTTP date. */
static long http_date_epoch(const char *v) {
  char wd[16] = {0}, mon[16] = {0};
  int d = 0, y = 0, hh = 0, mm = 0, ss = 0;
  /* RFC 1123 / asctime: both have a named month. rfc850 uses "21-Oct-15". */
  if (sscanf(v, "%15[^,], %d %15s %d %d:%d:%d", wd, &d, mon, &y, &hh, &mm,
             &ss) == 7 ||
      sscanf(v, "%15[^,], %d-%15[^-]-%d %d:%d:%d", wd, &d, mon, &y, &hh, &mm,
             &ss) == 7 ||
      sscanf(v, "%15s %15s %d %d:%d:%d %d", wd, mon, &d, &hh, &mm, &ss, &y) ==
          7) {
    int m = mon_index(mon);
    if (m < 0)
      return -1;
    if (y < 100) /* two-digit year: rfc850, "within 50 years" */
      y += 2000;
    return days_from_civil(y, m + 1, d) * 86400L +
           (long)hh * 3600 + (long)mm * 60 + ss;
  }
  return -1;
}

/* "30", "30.5", or an HTTP-date ("Wed, 21 Oct 2015 07:28:00 GMT"). */
long cst_retry_after_parse(const char *value, int *present) {
  if (present)
    *present = 0;
  if (!value || !value[0])
    return 0;
  while (*value == ' ' || *value == '\t')
    value++;
  /* Numeric: delta-seconds, possibly fractional. */
  if (isdigit((unsigned char)value[0])) {
    char *end = NULL;
    double sec = strtod(value, &end);
    if (end == value || !(sec >= 0))
      return 0;
    double ms = sec * 1000.0;
    if (ms < 0)
      ms = 0;
    if (ms > (double)CST_RETRY_AFTER_MAX_MS)
      ms = CST_RETRY_AFTER_MAX_MS;
    if (present)
      *present = 1;
    return (long)ms;
  }
  /* HTTP-date: only the relative distance matters, so parse it as UTC. */
  long when = http_date_epoch(value);
  if (when < 0)
    return 0;
  double ms = ((double)when - (double)time(NULL)) * 1000.0;
  if (ms < 0)
    ms = 0;
  if (ms > (double)CST_RETRY_AFTER_MAX_MS)
    ms = CST_RETRY_AFTER_MAX_MS;
  if (present)
    *present = 1;
  return (long)ms;
}

long cst_retry_after_ms(const char *value) {
  return cst_retry_after_parse(value, NULL);
}

long cst_retry_backoff_ms_ex(int attempt, long retry_after_ms,
                             int has_retry_after, unsigned jitter) {
  if (has_retry_after) {
    if (retry_after_ms <= 0)
      return 0;
    long ms = retry_after_ms + (long)(jitter % 1000u);
    return ms > CST_RETRY_AFTER_MAX_MS ? CST_RETRY_AFTER_MAX_MS : ms;
  }
  return cst_retry_backoff_ms(attempt, 0, jitter);
}

long cst_retry_backoff_ms(int attempt, long retry_after_ms, unsigned jitter) {
  if (retry_after_ms > 0) {
    long ms = retry_after_ms + (long)(jitter % 1000u); /* avoid thundering herd */
    return ms > CST_RETRY_AFTER_MAX_MS ? CST_RETRY_AFTER_MAX_MS : ms;
  }
  if (attempt < 0)
    attempt = 0;
  long base = CST_RETRY_BACKOFF_BASE_MS;
  for (int i = 0; i < attempt && base < CST_RETRY_BACKOFF_MAX_MS; i++)
    base <<= 1;
  if (base > CST_RETRY_BACKOFF_MAX_MS)
    base = CST_RETRY_BACKOFF_MAX_MS;
  return base + (long)(jitter % 1000u);
}

int cst_retry_429_default(void) {
  const char *e = hermit_getenv("RETRY_429");
  int n = e && e[0] ? atoi(e) : 6;
  if (n < 1)
    n = 1;
  if (n > 20)
    n = 20;
  return n;
}

long cst_retry_429_total_s(int n) {
  long ms = 0;
  for (int i = 0; i < n; i++)
    ms += cst_retry_backoff_ms(i, 0, 0);
  return ms / 1000;
}

/* --- tokens-per-minute pacer -------------------------------------------- */

long cst_tpm_budget_from_env(void) {
  const char *e = hermit_getenv("TPM");
  if (!e || !e[0])
    return 0;
  long v = atol(e);
  return v > 0 ? v : 0;
}

void cst_tpm_init(cst_tpm_t *t, long budget) {
  if (!t)
    return;
  memset(t, 0, sizeof(*t));
  t->budget = budget > 0 ? budget : 0;
}

/* Drop entries that fell out of the window; the ring is ordered by time. */
static void tpm_expire(cst_tpm_t *t, double now_ms) {
  while (t->count > 0) {
    double ts = t->ts_ms[t->head];
    if (now_ms - ts < TPM_WINDOW_MS)
      break;
    t->head = (t->head + 1) % CST_TPM_SLOTS;
    t->count--;
  }
}

long cst_tpm_used(const cst_tpm_t *t, double now_ms) {
  if (!t || t->budget <= 0)
    return 0;
  cst_tpm_t copy = *t;
  tpm_expire(&copy, now_ms);
  long sum = 0;
  for (int i = 0; i < copy.count; i++)
    sum += copy.tokens[(copy.head + i) % CST_TPM_SLOTS];
  return sum;
}

long cst_tpm_wait_ms(const cst_tpm_t *t, long want, double now_ms) {
  if (!t || t->budget <= 0 || want <= 0)
    return 0;
  cst_tpm_t copy = *t;
  tpm_expire(&copy, now_ms);
  long used = 0;
  for (int i = 0; i < copy.count; i++)
    used += copy.tokens[(copy.head + i) % CST_TPM_SLOTS];
  if (used + want <= t->budget)
    return 0;
  /* Wait for enough of the oldest entries to expire that `want` fits. */
  long need = used + want - t->budget;
  long freed = 0;
  for (int i = 0; i < copy.count; i++) {
    int idx = (copy.head + i) % CST_TPM_SLOTS;
    freed += copy.tokens[idx];
    if (freed >= need) {
      double ready = copy.ts_ms[idx] + TPM_WINDOW_MS;
      double ms = ready - now_ms;
      return ms > 0 ? (long)ms + 50 : 0;
    }
  }
  /* Even dropping everything does not fit: the request alone is over budget.
   * Waiting a full window is pointless, so let it through. */
  return 0;
}

void cst_tpm_record(cst_tpm_t *t, long tokens, double now_ms) {
  if (!t || t->budget <= 0 || tokens <= 0)
    return;
  tpm_expire(t, now_ms);
  if (t->count == CST_TPM_SLOTS) {
    /* Window is full and still inside 60 s: fold into the newest slot. */
    int idx = (t->head + t->count - 1) % CST_TPM_SLOTS;
    t->tokens[idx] += tokens;
    t->ts_ms[idx] = now_ms;
    return;
  }
  int idx = (t->head + t->count) % CST_TPM_SLOTS;
  t->ts_ms[idx] = now_ms;
  t->tokens[idx] = tokens;
  t->count++;
}

/* --- adaptive pacing learned from 429s ---------------------------------- */

static void adapt_expire(cst_adapt_t *a, double now_ms) {
  while (a->count > 0) {
    double ts = a->ts_ms[a->head];
    if (now_ms - ts < TPM_WINDOW_MS)
      break;
    a->head = (a->head + 1) % CST_ADAPT_SLOTS;
    a->count--;
  }
}

static long adapt_sum(const cst_adapt_t *a) {
  long sum = 0;
  for (int i = 0; i < a->count; i++)
    sum += a->tokens[(a->head + i) % CST_ADAPT_SLOTS];
  return sum;
}

void cst_adapt_init(cst_adapt_t *a) {
  if (!a)
    return;
  memset(a, 0, sizeof(*a));
}

void cst_adapt_request(cst_adapt_t *a, long tokens, double now_ms) {
  if (!a)
    return;
  if (tokens < 0)
    tokens = 0;
  adapt_expire(a, now_ms);
  if (a->count == CST_ADAPT_SLOTS) {
    /* Still inside the minute: keep the newest slot as the live one. */
    int last = (a->head + a->count - 1) % CST_ADAPT_SLOTS;
    a->ts_ms[last] = now_ms;
    a->tokens[last] += tokens;
  } else {
    int idx = (a->head + a->count) % CST_ADAPT_SLOTS;
    a->ts_ms[idx] = now_ms;
    a->tokens[idx] = tokens;
    a->count++;
  }
  /* An answered request is evidence the ceiling is not the wall: loosen it
   * a little (~3% per request), so a single 429 does not slow the process
   * down for its whole lifetime. A new 429 tightens it again. */
  if (a->active) {
    if (a->rpm > 0)
      a->rpm += (a->rpm + 31) / 32;
    if (a->tpm > 0)
      a->tpm += (a->tpm + 31) / 32;
  }
}

void cst_adapt_on_429(cst_adapt_t *a, double now_ms) {
  if (!a)
    return;
  adapt_expire(a, now_ms);
  /* Only refusals call this, never the refused request itself: the window
   * holds traffic the gateway accepted, and that is a usable per-minute
   * ceiling -- pace just under it. */
  long reqs = a->count;
  long tokens = adapt_sum(a);
  /* One accepted request says nothing about rate: it may be a token ceiling
   * or a cold window. Two do establish a request rate. */
  if (reqs >= 2) {
    long rpm = reqs;
    if (a->rpm == 0 || rpm < a->rpm)
      a->rpm = rpm;
  }
  if (tokens > 0) {
    long tpm = tokens * 9 / 10;
    if (tpm < 1000)
      tpm = 1000;
    if (a->tpm == 0 || tpm < a->tpm)
      a->tpm = tpm;
  }
  a->active = 1;
  a->refused++;
}

long cst_adapt_wait_ms(const cst_adapt_t *a, long want, double now_ms) {
  if (!a || !a->active)
    return 0;
  cst_adapt_t copy = *a;
  adapt_expire(&copy, now_ms);
  long wait = 0;
  /* Spacing: one request per 66 s/rpm, measured from the previous send. */
  if (copy.rpm > 0 && copy.count > 0) {
    int last = (copy.head + copy.count - 1) % CST_ADAPT_SLOTS;
    double ready = copy.ts_ms[last] + 66000.0 / (double)copy.rpm;
    if (ready - now_ms > (double)wait)
      wait = (long)(ready - now_ms) + 10;
  }
  /* Tokens: the same sliding-window maths as the explicit HERMIT_TPM pacer,
   * but against the ceiling the gateway taught us. */
  if (copy.tpm > 0 && want > 0) {
    long budget = copy.tpm * 9 / 10;
    if (budget < 1000)
      budget = 1000;
    long used = adapt_sum(&copy);
    if (used + want > budget) {
      long need = used + want - budget;
      long freed = 0;
      for (int i = 0; i < copy.count; i++) {
        int idx = (copy.head + i) % CST_ADAPT_SLOTS;
        freed += copy.tokens[idx];
        if (freed >= need) {
          double ready = copy.ts_ms[idx] + TPM_WINDOW_MS - now_ms;
          if (ready > (double)wait)
            wait = (long)ready + 50;
          break;
        }
      }
    }
  }
  return wait;
}

void cst_adapt_limits(const cst_adapt_t *a, long *rpm, long *tpm) {
  if (rpm)
    *rpm = a ? a->rpm : 0;
  if (tpm)
    *tpm = a ? a->tpm : 0;
}
