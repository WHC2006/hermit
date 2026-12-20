/* Concurrent hist mutation smoke: reproduces the TUI race where the turn
 * worker appends to a block body while the UI thread reallocs the block
 * array (push_system_line / blocks_push). With a recursive mutex around
 * both sides the loop must stay clean; without it this reliably UAF/SIGSEGV
 * under load.
 *
 * Build: make tests/test_tui_hist_race && ./tests/test_tui_hist_race
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define N_ITERS 20000
#define INIT_CAP 4

typedef struct {
  char *body;
  int rev;
} fake_block_t;

typedef struct {
  fake_block_t *items;
  int n, cap;
} fake_blocks_t;

static pthread_mutex_t mu;
static fake_blocks_t hist;
static volatile int stop;
static volatile int think_idx = -1;
static int nfail;

static void fail(const char *m) {
  fprintf(stderr, "FAIL: %s\n", m);
  nfail++;
}

static fake_block_t *blocks_push(fake_blocks_t *bs) {
  if (bs->n >= bs->cap) {
    int nc = bs->cap ? bs->cap * 2 : INIT_CAP;
    fake_block_t *ni = realloc(bs->items, (size_t)nc * sizeof(*ni));
    if (!ni)
      return NULL;
    memset(ni + bs->cap, 0, (size_t)(nc - bs->cap) * sizeof(*ni));
    bs->items = ni;
    bs->cap = nc;
  }
  fake_block_t *b = &bs->items[bs->n++];
  memset(b, 0, sizeof(*b));
  return b;
}

static void block_append(fake_block_t *b, const char *s, size_t n) {
  size_t old = b->body ? strlen(b->body) : 0;
  char *nb = realloc(b->body, old + n + 1);
  if (!nb)
    return;
  memcpy(nb + old, s, n);
  nb[old + n] = 0;
  b->body = nb;
  b->rev++;
}

/* Worker: hold a stable index and append — same shape as on_think_delta. */
static void *worker(void *arg) {
  (void)arg;
  const char chunk[] = "abcdefghij";
  while (!stop) {
    pthread_mutex_lock(&mu);
    if (think_idx < 0) {
      fake_block_t *b = blocks_push(&hist);
      if (b) {
        b->body = strdup("");
        think_idx = hist.n - 1;
      }
    }
    if (think_idx >= 0 && think_idx < hist.n)
      block_append(&hist.items[think_idx], chunk, sizeof(chunk) - 1);
    pthread_mutex_unlock(&mu);
    /* A tight re-lock loop starves the UI thread on musl/futex; a short
     * sleep lets the 20k pushes finish so the test exercises the race. */
    usleep(50);
  }
  return NULL;
}

/* UI: push system lines that force realloc of the items array. */
static void *ui(void *arg) {
  (void)arg;
  for (int i = 0; i < N_ITERS; i++) {
    pthread_mutex_lock(&mu);
    fake_block_t *b = blocks_push(&hist);
    if (b) {
      char tmp[64];
      snprintf(tmp, sizeof(tmp), "sys-%d", i);
      b->body = strdup(tmp);
    }
    pthread_mutex_unlock(&mu);
  }
  stop = 1;
  return NULL;
}

int main(void) {
  pthread_mutexattr_t ma;
  pthread_mutexattr_init(&ma);
  pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(&mu, &ma);
  pthread_mutexattr_destroy(&ma);
  memset(&hist, 0, sizeof(hist));
  hist.cap = INIT_CAP;
  hist.items = calloc((size_t)hist.cap, sizeof(*hist.items));
  if (!hist.items) {
    fail("oom");
    return 1;
  }

  pthread_t tw, tu;
  if (pthread_create(&tw, NULL, worker, NULL) != 0 ||
      pthread_create(&tu, NULL, ui, NULL) != 0) {
    fail("pthread_create");
    return 1;
  }
  pthread_join(tu, NULL);
  pthread_join(tw, NULL);

  /* Sanity: every block still has a live body pointer. */
  for (int i = 0; i < hist.n; i++) {
    if (!hist.items[i].body) {
      fail("null body after race");
      break;
    }
    free(hist.items[i].body);
  }
  free(hist.items);
  pthread_mutex_destroy(&mu);

  if (nfail) {
    fprintf(stderr, "test_tui_hist_race: %d failed\n", nfail);
    return 1;
  }
  printf("test_tui_hist_race: OK (%d pushes, think_idx=%d)\n", hist.n,
         think_idx);
  return 0;
}
