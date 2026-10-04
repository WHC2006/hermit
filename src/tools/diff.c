/* Line diff (Myers O(ND)) rendered like GNU `diff -u`. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cst_tools.h"
#include "cst_util.h"

#define DIFF_CONTEXT 3
/* Edit distance beyond this falls back to "replace the changed middle" so
 * the trace stays O(DMAX^2) ints. */
#define DIFF_DMAX 2000

typedef struct {
  const char *p;
  size_t n;
  int nl; /* line ended with '\n' */
  uint64_t h;
} dline_t;

typedef struct {
  char op; /* ' ', '-', '+' */
  const dline_t *l;
} dop_t;

static dline_t *split_lines(const char *s, size_t len, int *count) {
  int cap = 64, n = 0;
  dline_t *v = malloc((size_t)cap * sizeof(*v));
  if (!v)
    return NULL;
  size_t i = 0;
  while (i < len) {
    const char *nl = memchr(s + i, '\n', len - i);
    size_t e = nl ? (size_t)(nl - s) : len;
    if (n == cap) {
      cap *= 2;
      dline_t *nv = realloc(v, (size_t)cap * sizeof(*v));
      if (!nv) {
        free(v);
        return NULL;
      }
      v = nv;
    }
    v[n].p = s + i;
    v[n].n = e - i;
    v[n].nl = nl != NULL;
    v[n].h = cst_fnv1a64(CST_FNV_INIT, s + i, e - i) ^ (uint64_t)v[n].nl;
    n++;
    i = nl ? e + 1 : len;
  }
  *count = n;
  return v;
}

static int line_eq(const dline_t *a, const dline_t *b) {
  return a->h == b->h && a->n == b->n && a->nl == b->nl &&
         memcmp(a->p, b->p, a->n) == 0;
}

/* Middle section edit script into ops (appended). Returns 0 or -1 (oom). */
static int myers(const dline_t *a, int N, const dline_t *b, int M, dop_t *ops,
                 int *nops) {
  int dmax = N + M;
  if (dmax > DIFF_DMAX)
    dmax = DIFF_DMAX;
  int off = dmax + 1;
  int *V = calloc((size_t)(2 * dmax + 3), sizeof(int));
  int **trace = calloc((size_t)dmax + 1, sizeof(int *));
  if (!V || !trace) {
    free(V);
    free(trace);
    return -1;
  }
  int found = -1;
  for (int d = 0; d <= dmax && found < 0; d++) {
    for (int k = -d; k <= d; k += 2) {
      int x;
      if (k == -d || (k != d && V[off + k - 1] < V[off + k + 1]))
        x = V[off + k + 1];
      else
        x = V[off + k - 1] + 1;
      int y = x - k;
      while (x < N && y < M && line_eq(&a[x], &b[y])) {
        x++;
        y++;
      }
      V[off + k] = x;
      if (x >= N && y >= M) {
        found = d;
        break;
      }
    }
    trace[d] = malloc((size_t)(2 * d + 1) * sizeof(int));
    if (!trace[d]) {
      found = -2;
      break;
    }
    memcpy(trace[d], V + off - d, (size_t)(2 * d + 1) * sizeof(int));
  }

  int rc = 0;
  if (found < 0) {
    /* too different (or oom): delete the old middle, insert the new one */
    for (int i = 0; i < N; i++)
      ops[(*nops)++] = (dop_t){'-', &a[i]};
    for (int j = 0; j < M; j++)
      ops[(*nops)++] = (dop_t){'+', &b[j]};
  } else {
    /* backtrack into a reversed list */
    dop_t *rev = malloc((size_t)(N + M + 1) * sizeof(dop_t));
    if (!rev) {
      rc = -1;
    } else {
      int nr = 0, x = N, y = M;
      for (int d = found; d > 0; d--) {
        const int *P = trace[d - 1]; /* index k + (d-1) */
        int k = x - y;
        int pk;
        if (k == -d ||
            (k != d && P[k - 1 + (d - 1)] < P[k + 1 + (d - 1)]))
          pk = k + 1;
        else
          pk = k - 1;
        int px = P[pk + (d - 1)];
        int py = px - pk;
        while (x > px && y > py) {
          rev[nr++] = (dop_t){' ', &a[x - 1]};
          x--;
          y--;
        }
        if (x == px)
          rev[nr++] = (dop_t){'+', &b[y - 1]};
        else
          rev[nr++] = (dop_t){'-', &a[x - 1]};
        x = px;
        y = py;
      }
      while (x > 0 && y > 0) {
        rev[nr++] = (dop_t){' ', &a[x - 1]};
        x--;
        y--;
      }
      for (int i = nr - 1; i >= 0; i--)
        ops[(*nops)++] = rev[i];
      free(rev);
    }
  }
  for (int d = 0; d <= dmax; d++)
    free(trace[d]);
  free(trace);
  free(V);
  return rc;
}

/* Within each run of changes put deletions before insertions (GNU order). */
static void normalize_runs(dop_t *ops, int n, dop_t *tmp) {
  int i = 0;
  while (i < n) {
    if (ops[i].op == ' ') {
      i++;
      continue;
    }
    int j = i;
    while (j < n && ops[j].op != ' ')
      j++;
    int t = 0;
    for (int k = i; k < j; k++)
      if (ops[k].op == '-')
        tmp[t++] = ops[k];
    for (int k = i; k < j; k++)
      if (ops[k].op == '+')
        tmp[t++] = ops[k];
    memcpy(ops + i, tmp, (size_t)(j - i) * sizeof(dop_t));
    i = j;
  }
}

static void range(cst_buf_t *b, char sign, int before, int count) {
  int start = count == 0 ? before : before + 1;
  if (count == 1)
    cst_buf_printf(b, "%c%d", sign, start);
  else
    cst_buf_printf(b, "%c%d,%d", sign, start, count);
}

static void emit_line(cst_buf_t *b, const dop_t *o) {
  cst_buf_append(b, &o->op, 1);
  cst_buf_append(b, o->l->p, o->l->n);
  cst_buf_puts(b, "\n");
  if (!o->l->nl)
    cst_buf_puts(b, "\\ No newline at end of file\n");
}

char *cst_diff_unified(const char *label, const char *a, size_t alen,
                       const char *b, size_t blen) {
  int na = 0, nb = 0;
  dline_t *A = split_lines(a ? a : "", alen, &na);
  dline_t *B = split_lines(b ? b : "", blen, &nb);
  dop_t *ops = malloc((size_t)(na + nb + 1) * sizeof(dop_t));
  dop_t *tmp = malloc((size_t)(na + nb + 1) * sizeof(dop_t));
  char *res = NULL;
  if (!A || !B || !ops || !tmp)
    goto out;

  int p = 0;
  while (p < na && p < nb && line_eq(&A[p], &B[p]))
    p++;
  int s = 0;
  while (s < na - p && s < nb - p && line_eq(&A[na - 1 - s], &B[nb - 1 - s]))
    s++;
  int nops = 0;
  for (int i = 0; i < p; i++)
    ops[nops++] = (dop_t){' ', &A[i]};
  if (myers(A + p, na - p - s, B + p, nb - p - s, ops, &nops) != 0)
    goto out;
  for (int i = na - s; i < na; i++)
    ops[nops++] = (dop_t){' ', &A[i]};
  normalize_runs(ops, nops, tmp);

  cst_buf_t o = {0};
  int any = 0;
  int old_before = 0, new_before = 0; /* lines consumed before op i */
  int i = 0;
  while (i < nops) {
    if (ops[i].op == ' ') {
      old_before++;
      new_before++;
      i++;
      continue;
    }
    /* change at i: hunk starts DIFF_CONTEXT lines earlier */
    int start = i - DIFF_CONTEXT < 0 ? 0 : i - DIFF_CONTEXT;
    int back = i - start;
    int ob = old_before - back, nbf = new_before - back;
    int end = i;
    for (;;) {
      while (end < nops && ops[end].op != ' ')
        end++;
      int nx = end;
      while (nx < nops && ops[nx].op == ' ')
        nx++;
      if (nx < nops && nx - end <= 2 * DIFF_CONTEXT) {
        end = nx;
        continue;
      }
      end = end + DIFF_CONTEXT > nops ? nops : end + DIFF_CONTEXT;
      break;
    }
    int oc = 0, nc = 0;
    for (int k = start; k < end; k++) {
      if (ops[k].op != '+')
        oc++;
      if (ops[k].op != '-')
        nc++;
    }
    if (!any) {
      cst_buf_printf(&o, "--- a/%s\n+++ b/%s\n", label, label);
      any = 1;
    }
    cst_buf_puts(&o, "@@ ");
    range(&o, '-', ob, oc);
    cst_buf_puts(&o, " ");
    range(&o, '+', nbf, nc);
    cst_buf_puts(&o, " @@\n");
    for (int k = start; k < end; k++)
      emit_line(&o, &ops[k]);
    old_before = ob + oc;
    new_before = nbf + nc;
    i = end;
  }
  if (!o.buf)
    cst_buf_puts(&o, "");
  res = cst_buf_steal(&o);
out:
  free(A);
  free(B);
  free(ops);
  free(tmp);
  return res;
}
