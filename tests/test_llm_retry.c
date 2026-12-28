#define _POSIX_C_SOURCE 200809L

#include "cst_llm_retry.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cst_test_util.h"

/* Pacing for provider 429s: Retry-After parsing, bounded exponential
 * backoff, and the client-side TPM window. The behaviour these pin down is
 * exactly what failed against TokenHub: a 20K-token request retried after
 * one second just spends the same per-minute budget again. */

static int nfail;

#define EXPECT(cond, msg)                                                      \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

static void test_retry_after(void) {
  EXPECT(cst_retry_after_ms("30") == 30000, "30 -> 30s");
  EXPECT(cst_retry_after_ms(" 12 ") == 12000, "whitespace tolerated");
  EXPECT(cst_retry_after_ms("1.5") == 1500, "fractional seconds");
  EXPECT(cst_retry_after_ms("0") == 0, "zero means no wait");
  EXPECT(cst_retry_after_ms("-5") == 0, "negative rejected");
  EXPECT(cst_retry_after_ms("") == 0, "empty");
  EXPECT(cst_retry_after_ms(NULL) == 0, "NULL");
  EXPECT(cst_retry_after_ms("soon") == 0, "garbage");
  EXPECT(cst_retry_after_ms("999999") == CST_RETRY_AFTER_MAX_MS, "capped");

  /* HTTP-date in the future: the relative distance, not the absolute time. */
  time_t now = time(NULL);
  time_t later = now + 90;
  struct tm tm;
  gmtime_r(&later, &tm);
  char buf[64];
  strftime(buf, sizeof(buf), "%a, %d %b %Y %H:%M:%S GMT", &tm);
  long ms = cst_retry_after_ms(buf);
  EXPECT(ms >= 88000 && ms <= 92000, "RFC1123 date within the minute");

  /* A date in the past has already elapsed. */
  struct tm past;
  time_t earlier = now - 60;
  gmtime_r(&earlier, &past);
  strftime(buf, sizeof(buf), "%a, %d %b %Y %H:%M:%S GMT", &past);
  EXPECT(cst_retry_after_ms(buf) == 0, "past date means retry now");
}

static void test_backoff(void) {
  /* No Retry-After: 2s, 4s, 8s, ... capped, plus caller-supplied jitter. */
  EXPECT(cst_retry_backoff_ms(0, 0, 0) == 2000, "attempt 0 = 2s");
  EXPECT(cst_retry_backoff_ms(1, 0, 0) == 4000, "attempt 1 = 4s");
  EXPECT(cst_retry_backoff_ms(2, 0, 0) == 8000, "attempt 2 = 8s");
  EXPECT(cst_retry_backoff_ms(3, 0, 0) == 16000, "attempt 3 = 16s");
  EXPECT(cst_retry_backoff_ms(20, 0, 0) == CST_RETRY_BACKOFF_MAX_MS,
         "capped at the max");
  EXPECT(cst_retry_backoff_ms(-3, 0, 0) == 2000, "negative attempt clamps");
  EXPECT(cst_retry_backoff_ms(1, 0, 250) == 4250, "jitter is added");

  /* Retry-After wins over the exponential curve, but stays bounded. */
  EXPECT(cst_retry_backoff_ms(0, 45000, 0) == 45000, "Retry-After wins");
  EXPECT(cst_retry_backoff_ms(0, 45000, 100) == 45100, "jittered");
  EXPECT(cst_retry_backoff_ms(5, 900000, 0) == CST_RETRY_AFTER_MAX_MS,
         "Retry-After capped");

  /* Six 429 retries with 2s,4s,... in the worst case stay under 10 minutes. */
  long total = 0;
  for (int i = 0; i < 6; i++)
    total += cst_retry_backoff_ms(i, 0, 0);
  EXPECT(total == 2000 + 4000 + 8000 + 16000 + 32000 + 64000, "budget");
}

static void test_tpm(void) {
  cst_tpm_t t;
  cst_tpm_init(&t, 1000);
  EXPECT(cst_tpm_used(&t, 0) == 0, "empty window");
  EXPECT(cst_tpm_wait_ms(&t, 400, 0) == 0, "fits");

  cst_tpm_record(&t, 600, 1000.0);
  EXPECT(cst_tpm_used(&t, 1000) == 600, "recorded");
  EXPECT(cst_tpm_wait_ms(&t, 400, 1000) == 0, "600 + 400 = 1000 fits");
  EXPECT(cst_tpm_wait_ms(&t, 401, 1000) > 0, "over budget waits");
  /* The wait ends when the oldest entry leaves the 60 s window. */
  long wait = cst_tpm_wait_ms(&t, 401, 1000);
  EXPECT(wait >= 59900 && wait <= 60500, "waits out the rest of the window");

  cst_tpm_record(&t, 500, 2000.0);
  EXPECT(cst_tpm_used(&t, 2000) == 1100, "sums the window");
  EXPECT(cst_tpm_used(&t, 61000) == 500, "old entry expired");
  EXPECT(cst_tpm_used(&t, 62000) == 0, "all expired");

  /* A request bigger than the whole budget is let through: waiting a full
   * window would not help, and the agent must still be able to make progress
   * (the provider decides, we do not hard-fail). */
  cst_tpm_init(&t, 100);
  EXPECT(cst_tpm_wait_ms(&t, 500, 0) == 0, "oversized request passes");

  /* Pacing off by default. */
  cst_tpm_init(&t, 0);
  cst_tpm_record(&t, 100000, 0);
  EXPECT(cst_tpm_used(&t, 0) == 0, "no budget = no bookkeeping");
  EXPECT(cst_tpm_wait_ms(&t, 100000, 0) == 0, "no budget = no wait");
}

static void test_env_defaults(void) {
  /* Whatever the environment says, the retry count stays in a sane range. */
  int n = cst_retry_429_default();
  EXPECT(n >= 1 && n <= 20, "retry count clamped");
}

/* The adaptive governor must stay inert until the gateway actually refuses
 * us: guessing a limit before a 429 would slow every healthy run down. */
static void test_adapt(void) {
  cst_adapt_t a;
  cst_adapt_init(&a);
  EXPECT(cst_adapt_wait_ms(&a, 100000, 0) == 0, "no 429, no pacing");
  cst_adapt_request(&a, 10000, 0);
  cst_adapt_request(&a, 10000, 20000);
  cst_adapt_request(&a, 10000, 40000);
  EXPECT(cst_adapt_wait_ms(&a, 10000, 40000) == 0, "still inert with traffic");

  /* Refused at 41s: the three accepted requests are the ceiling. The refusal
   * itself is not accepted traffic, so it never widens the window. */
  cst_adapt_on_429(&a, 41000);
  long rpm = 0, tpm = 0;
  cst_adapt_limits(&a, &rpm, &tpm);
  EXPECT(rpm == 3, "learned requests/min from the accepted window");
  EXPECT(tpm == 27000, "learned tokens/min = 90% of accepted tokens");

  /* Spacing after the learned rpm: 66s / 3 = 22s since the last send. */
  long w = cst_adapt_wait_ms(&a, 1000, 41000);
  EXPECT(w > 20000 && w <= 21200, "paces the next request to the rpm");

  /* Small request once the minute turns over: only the spacing applies. */
  w = cst_adapt_wait_ms(&a, 1000, 60000);
  EXPECT(w > 1900 && w <= 2100, "spacing decays as the window moves");

  /* A request that would blow the learned token ceiling waits for the oldest
   * entry to expire rather than resending into the same window. */
  w = cst_adapt_wait_ms(&a, 10000, 60000);
  EXPECT(w >= 19000, "waits for token room");

  /* Success relaxes the ceiling again; a fresh 429 only tightens it. */
  cst_adapt_t b;
  cst_adapt_init(&b);
  cst_adapt_request(&b, 50000, 0);
  cst_adapt_request(&b, 50000, 500);
  cst_adapt_on_429(&b, 1000);
  long r1 = 0;
  cst_adapt_limits(&b, &r1, NULL);
  EXPECT(r1 == 2, "two accepted requests learned as 2 rpm");
  for (int i = 0; i < 40; i++)
    cst_adapt_request(&b, 1000, 2000 + i * 300);
  long r2 = 0;
  cst_adapt_limits(&b, &r2, NULL);
  EXPECT(r2 > r1, "answered requests relax the ceiling");
  cst_adapt_on_429(&b, 20000);
  long r3 = 0;
  cst_adapt_limits(&b, &r3, NULL);
  EXPECT(r3 <= r2, "a new 429 never loosens it");

  /* A single refusal says nothing about the request rate, so no rpm pacing
   * can be derived from it -- only the token ceiling. */
  cst_adapt_t c;
  cst_adapt_init(&c);
  cst_adapt_request(&c, 50000, 0);
  cst_adapt_on_429(&c, 1000);
  long crpm = 0, ctpm = 0;
  cst_adapt_limits(&c, &crpm, &ctpm);
  EXPECT(crpm == 0, "one sample does not set an rpm ceiling");
  EXPECT(ctpm == 45000, "the token ceiling is still learned");
}

static void test_parse_and_backoff_ex(void) {
  int present = -1;
  EXPECT(cst_retry_after_parse("0", &present) == 0 && present == 1,
         "RA 0 -> 0 ms, present");
  EXPECT(cst_retry_after_parse("0.0", &present) == 0 && present == 1,
         "RA 0.0 -> 0 ms, present");
  EXPECT(cst_retry_after_parse("0.5", &present) == 500 && present == 1,
         "RA 0.5 -> 500 ms");
  EXPECT(cst_retry_after_parse("1.5", &present) == 1500 && present == 1,
         "RA 1.5 -> 1500 ms");
  time_t past = time(NULL) - 60;
  struct tm tm;
  gmtime_r(&past, &tm);
  char buf[64];
  strftime(buf, sizeof(buf), "%a, %d %b %Y %H:%M:%S GMT", &tm);
  EXPECT(cst_retry_after_parse(buf, &present) == 0 && present == 1,
         "past HTTP-date -> 0 ms but present");
  EXPECT(cst_retry_after_parse("-5", &present) == 0 && present == 0,
         "negative rejected with present=0");
  EXPECT(cst_retry_after_parse("soon", &present) == 0 && present == 0,
         "garbage rejected with present=0");
  EXPECT(cst_retry_after_parse(NULL, &present) == 0 && present == 0,
         "NULL rejected with present=0");
  EXPECT(cst_retry_after_parse("999999", &present) == CST_RETRY_AFTER_MAX_MS &&
             present == 1,
         "huge value capped at 600000");

  EXPECT(cst_retry_backoff_ms_ex(0, 0, 1, 250) == 0, "has RA, ms=0 -> no wait");
  EXPECT(cst_retry_backoff_ms_ex(0, 45000, 1, 100) == 45100,
         "has RA, ms=45000 -> 45100 with jitter");
  EXPECT(cst_retry_backoff_ms_ex(2, 0, 0, 250) == 8250,
         "no RA -> exponential curve with jitter");
}

int main(void) {
  test_retry_after();
  test_backoff();
  test_parse_and_backoff_ex();
  test_tpm();
  test_env_defaults();
  test_adapt();
  if (nfail) {
    fprintf(stderr, "test_llm_retry: %d failed\n", nfail);
    return 1;
  }
  printf("test_llm_retry: OK\n");
  return 0;
}
