#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "cst_http.h"
#include "cst_util.h"
#include "os_compat.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HTTP_HDR_MAX 32768  /* one header block */
#define HTTP_LINE_MAX 8192  /* one header line */
#define HTTP_DEFAULT_BODY (1024 * 1024)
#define HTTP_DEFAULT_CONN 32
#define HTTP_IDLE_TIMEOUT 60000
#define HTTP_READ_TIMEOUT 15000

struct cst_http_server {
  os_socket_t listener;
  int port;
  pthread_t accept_th;
  int accept_started;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  /* Written by cst_http_stop() under mu, read by every connection thread
   * without it: volatile keeps the loop from caching a stale value. */
  volatile int stopping;
  int nconn;
  cst_http_conn_t *conns_first;
  cst_http_opts_t o;
  cst_http_route_t *routes;
  int nroutes;
};

struct cst_http_conn {
  cst_http_server_t *srv;
  os_socket_t sock;
  cst_http_req_t req;
  char rbuf[8192];
  size_t rlen, rpos;
  char *body;             /* owned while the request is served */
  char hdrs[HTTP_HDR_MAX]; /* header values are copied here */
  size_t hdrs_used;
  int sent;
  int streaming;
  int failed;
  int nreq;            /* requests served on this connection */
  int expect_continue; /* the client waits for "100 Continue" */
  int keep_alive_req;  /* what the client asked for */
  /* in-process call: no socket, and the response is collected here */
  int mem;
  cst_buf_t out;
  char *mem_ctype;
  int resp_status;
  cst_http_conn_t *prev, *next;
};

/* Path segments: reject ".." as a segment, not as a substring. The old
 * strstr() also refused legitimate names containing two dots ("a..b"). */
static int path_has_dotdot(const char *p) {
  while (*p) {
    while (*p == '/')
      p++;
    const char *e = p;
    while (*e && *e != '/')
      e++;
    if (e - p == 2 && p[0] == '.' && p[1] == '.')
      return 1;
    p = e;
  }
  return 0;
}

static const char *status_text(int code) {
  switch (code) {
  case 200: return "OK";
  case 201: return "Created";
  case 202: return "Accepted";
  case 204: return "No Content";
  case 302: return "Found";
  case 400: return "Bad Request";
  case 401: return "Unauthorized";
  case 403: return "Forbidden";
  case 404: return "Not Found";
  case 405: return "Method Not Allowed";
  case 409: return "Conflict";
  case 411: return "Length Required";
  case 413: return "Payload Too Large";
  case 415: return "Unsupported Media Type";
  case 429: return "Too Many Requests";
  case 500: return "Internal Server Error";
  case 503: return "Service Unavailable";
  default: return "Error";
  }
}

/* --- reading -------------------------------------------------------------- */

/* deadline: os_now_ms() value; the whole read must be done by then, so a
 * client trickling one byte at a time cannot hold the thread forever. */
static int fill(cst_http_conn_t *c, double deadline) {
  if (c->rpos < c->rlen)
    return 1;
  double left = deadline - os_now_ms();
  if (left <= 0)
    return -2;
  long r = os_net_recv(c->sock, c->rbuf, sizeof(c->rbuf), (int)left + 1);
  if (r <= 0)
    return (int)r; /* 0 eof, -1 error, -2 timeout */
  c->rpos = 0;
  c->rlen = (size_t)r;
  return 1;
}

#define RD_TOO_LONG (-3)

static int rd_line(cst_http_conn_t *c, char *out, size_t cap, double deadline) {
  size_t n = 0;
  for (;;) {
    int rc = fill(c, deadline);
    if (rc <= 0)
      return rc;
    while (c->rpos < c->rlen) {
      char ch = c->rbuf[c->rpos++];
      if (ch == '\n') {
        if (n && out[n - 1] == '\r')
          n--;
        out[n] = 0;
        return 1;
      }
      if (n + 2 >= cap)
        return RD_TOO_LONG;
      out[n++] = ch;
    }
  }
}

/* Exactly n bytes, using what the read buffer already holds. malloc'd. */
static char *rd_body(cst_http_conn_t *c, size_t n, int timeout_ms) {
  char *buf = malloc(n + 1);
  if (!buf)
    return NULL;
  /* One deadline for the whole body, like the header path: a client that
   * trickles a byte per timeout window would otherwise hold a connection
   * thread for as long as it likes (32 of those exhaust the server, and the
   * public "/" route needs no token). */
  double deadline = timeout_ms > 0 ? os_now_ms() + timeout_ms : 0;
  size_t got = 0;
  while (got < n) {
    if (c->rpos < c->rlen) {
      size_t take = c->rlen - c->rpos;
      if (take > n - got)
        take = n - got;
      memcpy(buf + got, c->rbuf + c->rpos, take);
      c->rpos += take;
      got += take;
      continue;
    }
    int left = timeout_ms;
    if (deadline > 0) {
      double rest = deadline - os_now_ms();
      if (rest <= 0) {
        free(buf);
        return NULL;
      }
      left = rest > timeout_ms ? timeout_ms : (int)rest + 1;
    }
    long r = os_net_recv(c->sock, c->rbuf, sizeof(c->rbuf), left);
    if (r <= 0) {
      free(buf);
      return NULL;
    }
    c->rpos = 0;
    c->rlen = (size_t)r;
  }
  buf[n] = 0;
  return buf;
}

/* -1 when the input encodes a NUL (out then holds what came before it). */
static int url_decode(const char *in, char *out, size_t cap, int plus_space) {
  size_t o = 0;
  for (const char *p = in; *p && o + 1 < cap; p++) {
    if (*p == '%' && p[1] && p[2]) {
      int hi = p[1] >= '0' && p[1] <= '9'   ? p[1] - '0'
               : p[1] >= 'a' && p[1] <= 'f' ? p[1] - 'a' + 10
               : p[1] >= 'A' && p[1] <= 'F' ? p[1] - 'A' + 10
                                            : -1;
      int lo = p[2] >= '0' && p[2] <= '9'   ? p[2] - '0'
               : p[2] >= 'a' && p[2] <= 'f' ? p[2] - 'a' + 10
               : p[2] >= 'A' && p[2] <= 'F' ? p[2] - 'A' + 10
                                            : -1;
      if (hi >= 0 && lo >= 0) {
        char ch = (char)((hi << 4) | lo);
        if (ch == 0) {
          out[o] = 0;
          return -1;
        }
        out[o++] = ch;
        p += 2;
        continue;
      }
    }
    out[o++] = (*p == '+' && plus_space) ? ' ' : *p;
  }
  out[o] = 0;
  return 0;
}

/* Comma-separated header tokens, compared without case ("Close"). */
static int has_token(const char *val, const char *tok) {
  size_t n = strlen(tok);
  for (const char *p = val; p && *p;) {
    while (*p == ' ' || *p == '\t' || *p == ',')
      p++;
    size_t i = 0;
    while (i < n && p[i] && (p[i] | 0x20) == (tok[i] | 0x20))
      i++;
    if (i == n && (p[i] == 0 || p[i] == ',' || p[i] == ' ' || p[i] == '\t'))
      return 1;
    p = strchr(p, ',');
  }
  return 0;
}

static int key_is(const char *line, const char *key) {
  size_t n = strlen(key);
  for (size_t i = 0; i < n; i++) {
    char a = line[i], b = key[i];
    if (a >= 'A' && a <= 'Z')
      a = (char)(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z')
      b = (char)(b - 'A' + 'a');
    if (a != b || !a)
      return 0;
  }
  return line[n] == ':';
}

/* Copy a header value into the connection (they must not point into the
 * line buffer, which is reused for the next header). */
static const char *store_str(cst_http_conn_t *c, const char *val) {
  size_t n = strlen(val);
  if (c->hdrs_used + n + 1 > sizeof(c->hdrs))
    return NULL;
  char *dst = c->hdrs + c->hdrs_used;
  memcpy(dst, val, n + 1);
  c->hdrs_used += n + 1;
  return dst;
}

/* 1 = parsed, 0 = the client went away or waited too long, -1 = malformed. */
static int read_request(cst_http_conn_t *c, size_t *want_body) {
  cst_http_server_t *s = c->srv;
  char line[HTTP_LINE_MAX];
  cst_http_req_t *r = &c->req;
  int first = c->nreq == 0; /* a keep-alive pause gets the idle timeout */
  memset(r, 0, sizeof(*r));
  c->hdrs_used = 0;
  c->expect_continue = 0;
  *want_body = 0;
  int rc = rd_line(c, line, sizeof(line),
                   os_now_ms() + (first ? s->o.read_timeout_ms
                                        : s->o.idle_timeout_ms));
  if (rc == RD_TOO_LONG)
    return -1;
  if (rc <= 0)
    return 0;
  char *sp1 = strchr(line, ' ');
  if (!sp1)
    return -1;
  *sp1 = 0;
  char *target = sp1 + 1;
  char *version = strchr(target, ' ');
  if (version) {
    *version++ = 0;
  } else {
    version = (char *)"HTTP/1.0";
  }
  if (!line[0] || strlen(line) >= sizeof(r->method))
    return -1;
  snprintf(r->method, sizeof(r->method), "%s", line);
  r->keep_alive = strncmp(version, "HTTP/1.", 7) == 0 &&
                  version[7] >= '1' && version[7] <= '9';
  /* absolute-form ("http://host/path") is legal: keep the path */
  if (target[0] != '/') {
    char *scheme = strstr(target, "://");
    target = scheme ? strchr(scheme + 3, '/') : NULL;
  }
  if (!target || target[0] != '/')
    return -1;
  {
    char raw[sizeof(r->path)];
    snprintf(raw, sizeof(raw), "%s", target);
    char *q = strchr(raw, '?');
    if (q) {
      *q = 0;
      snprintf(r->query, sizeof(r->query), "%s", q + 1);
    }
    if (url_decode(raw, r->path, sizeof(r->path), 0) != 0)
      return -1;
    size_t plen = strlen(r->path);
    if (plen == 0 || path_has_dotdot(r->path))
      return -1;
  }
  size_t hdr_bytes = 0;
  size_t content_length = 0;
  int have_length = 0;
  double deadline = os_now_ms() + s->o.read_timeout_ms;
  for (;;) {
    rc = rd_line(c, line, sizeof(line), deadline);
    if (rc <= 0)
      return -1;
    if (!line[0])
      break;
    hdr_bytes += strlen(line) + 2;
    if (hdr_bytes > HTTP_HDR_MAX)
      return -1;
    const char *colon = strchr(line, ':');
    if (!colon)
      return -1;
    const char *val = colon + 1;
    while (*val == ' ' || *val == '\t')
      val++;
    if (key_is(line, "content-length")) {
      /* digits only, and one value: "5x" or two lengths would let the
       * rest of the body run as a second request behind a proxy */
      char *end = NULL;
      errno = 0;
      unsigned long long v = strtoull(val, &end, 10);
      while (end && (*end == ' ' || *end == '\t'))
        end++;
      if (*val < '0' || *val > '9' || !end || *end || errno == ERANGE ||
          v > (unsigned long long)SIZE_MAX ||
          (have_length && content_length != (size_t)v))
        return -1;
      content_length = (size_t)v;
      have_length = 1;
    } else if (key_is(line, "transfer-encoding")) {
      return -1; /* chunked request bodies are not supported */
    } else if (key_is(line, "connection")) {
      if (has_token(val, "close"))
        r->keep_alive = 0;
      else if (has_token(val, "keep-alive"))
        r->keep_alive = 1;
    } else if (key_is(line, "expect")) {
      /* answered once auth and the size cap have passed */
      c->expect_continue = has_token(val, "100-continue");
    } else if (key_is(line, "authorization")) {
      r->authorization = store_str(c, val);
    } else if (key_is(line, "cookie")) {
      r->cookie = store_str(c, val);
    } else if (key_is(line, "origin")) {
      r->origin = store_str(c, val);
    } else if (key_is(line, "host")) {
      r->host = store_str(c, val);
    } else if (key_is(line, "content-type")) {
      r->content_type = store_str(c, val);
    } else if (key_is(line, "user-agent")) {
      r->user_agent = store_str(c, val);
    } else if (key_is(line, "last-event-id")) {
      r->last_event_id = store_str(c, val);
    }
  }
  if (have_length)
    *want_body = content_length;
  else if (strcmp(r->method, "POST") == 0)
    /* No Content-Length means no body (RFC 9112 6.3): curl -X POST sends
     * exactly that, and the zero-body endpoints (cancel, undo, quit) would
     * otherwise be unreachable from a hand-written client. Bytes that
     * follow are not ours to guess at, so the connection ends here. */
    r->keep_alive = 0;
  return 1;
}

/* --- writing -------------------------------------------------------------- */

static int send_head(cst_http_conn_t *c, int status, const char *ctype,
                     size_t len, int chunked) {
  if (c->mem) {
    /* No wire to format for: the caller reads status/ctype/body directly.
     * A streaming response cannot be collected, so it is refused. */
    if (chunked)
      return -1;
    free(c->mem_ctype);
    c->mem_ctype = strdup(ctype ? ctype : "text/plain");
    c->out.len = 0;
    return 0;
  }
  cst_buf_t out = {0};
  cst_buf_printf(&out, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\n",
                 status, status_text(status), ctype ? ctype : "text/plain");
  cst_buf_puts(&out, "Cache-Control: no-store\r\n");
  cst_buf_puts(&out, c->req.keep_alive ? "Connection: keep-alive\r\n"
                                       : "Connection: close\r\n");
  if (chunked) {
    cst_buf_puts(&out, "Transfer-Encoding: chunked\r\n");
  } else {
    cst_buf_printf(&out, "Content-Length: %zu\r\n", len);
  }
  cst_buf_puts(&out, "\r\n");
  int rc = out.buf ? os_net_send_all(c->sock, out.buf, out.len, 0) : -1;
  cst_buf_free(&out);
  return rc;
}

int cst_http_send(cst_http_conn_t *c, int status, const char *ctype,
                  const void *body, size_t n) {
  if (!c || c->sent)
    return -1;
  c->sent = 1;
  if (c->mem) {
    if (send_head(c, status, ctype, n, 0) != 0) {
      c->failed = 1;
      return -1;
    }
    c->resp_status = status;
    if (n && cst_buf_append(&c->out, body, n) != 0) {
      c->failed = 1;
      return -1;
    }
    return 0;
  }
  if (send_head(c, status, ctype, n, 0) != 0) {
    c->failed = 1;
    return -1;
  }
  if (n && os_net_send_all(c->sock, body, n, 0) != 0) {
    c->failed = 1;
    return -1;
  }
  return 0;
}

int cst_http_send_str(cst_http_conn_t *c, int status, const char *ctype,
                      const char *s) {
  return cst_http_send(c, status, ctype, s ? s : "", s ? strlen(s) : 0);
}

int cst_http_send_json(cst_http_conn_t *c, int status, const char *json) {
  return cst_http_send_str(c, status, "application/json; charset=utf-8",
                           json ? json : "null");
}

int cst_http_send_err(cst_http_conn_t *c, int status, const char *msg) {
  cst_buf_t b = {0};
  cst_buf_puts(&b, "{\"error\":\"");
  for (const char *p = msg ? msg : "error"; *p; p++) {
    if (*p == '"' || *p == '\\')
      cst_buf_printf(&b, "\\%c", *p);
    else if ((unsigned char)*p < 0x20)
      cst_buf_printf(&b, "\\u%04x", (unsigned char)*p);
    else
      cst_buf_append(&b, p, 1);
  }
  cst_buf_puts(&b, "\"}");
  int rc = cst_http_send_json(c, status, b.buf);
  cst_buf_free(&b);
  return rc;
}

int cst_http_sent(const cst_http_conn_t *c) { return c ? c->sent : 0; }

int cst_http_stream_begin(cst_http_conn_t *c, const char *ctype) {
  if (!c || c->sent)
    return -1;
  c->sent = 1;
  c->streaming = 1;
  if (send_head(c, 200, ctype, 0, 1) != 0) {
    c->failed = 1;
    return -1;
  }
  return 0;
}

int cst_http_stream_write(cst_http_conn_t *c, const void *data, size_t n) {
  if (!c || !c->streaming || c->failed)
    return -1;
  if (n == 0)
    return 0;
  cst_buf_t b = {0};
  cst_buf_printf(&b, "%zx\r\n", n);
  cst_buf_append(&b, data, n);
  cst_buf_puts(&b, "\r\n");
  int rc = b.buf ? os_net_send_all(c->sock, b.buf, b.len, 0) : -1;
  cst_buf_free(&b);
  if (rc != 0)
    c->failed = 1;
  return rc;
}

int cst_http_stream_end(cst_http_conn_t *c) {
  if (!c || !c->streaming)
    return -1;
  c->streaming = 0;
  if (c->failed)
    return -1;
  const char *end = "0\r\n\r\n";
  if (os_net_send_all(c->sock, end, strlen(end), 0) != 0) {
    c->failed = 1;
    return -1;
  }
  return 0;
}

const cst_http_req_t *cst_http_request(cst_http_conn_t *c) {
  return c ? &c->req : NULL;
}

int cst_http_query(const cst_http_req_t *req, const char *key, char *out,
                   size_t out_sz) {
  if (!req || !key || !out || out_sz == 0)
    return -1;
  size_t klen = strlen(key);
  const char *p = req->query;
  while (p && *p) {
    const char *amp = strchr(p, '&');
    size_t seg = amp ? (size_t)(amp - p) : strlen(p);
    const char *eq = memchr(p, '=', seg);
    size_t name_len = eq ? (size_t)(eq - p) : seg;
    if (name_len == klen && strncmp(p, key, klen) == 0) {
      char raw[1024];
      size_t vlen = eq ? seg - name_len - 1 : 0;
      if (vlen >= sizeof(raw))
        vlen = sizeof(raw) - 1;
      if (eq)
        memcpy(raw, eq + 1, vlen);
      raw[vlen] = 0;
      url_decode(raw, out, out_sz, 1);
      return 0;
    }
    p = amp ? amp + 1 : NULL;
  }
  return -1;
}

/* --- connections ---------------------------------------------------------- */

static const cst_http_route_t *find_route(const cst_http_server_t *s,
                                          const cst_http_req_t *req) {
  const cst_http_route_t *fallback = NULL;
  for (int i = 0; i < s->nroutes; i++) {
    const cst_http_route_t *r = &s->routes[i];
    if (strcmp(r->method, "*") != 0 && strcmp(r->method, req->method) != 0)
      continue;
    if (strcmp(r->path, "*") == 0) {
      fallback = r;
      continue;
    }
    if (strcmp(r->path, req->path) == 0)
      return r;
  }
  return fallback;
}

/* Route, auth and the size cap are settled before the body is read: an
 * unauthenticated client must not make us buffer 32 MiB. */
static void serve(cst_http_server_t *s, cst_http_conn_t *c, size_t want) {
  const cst_http_route_t *route = find_route(s, &c->req);
  size_t cap = route && route->max_body ? route->max_body : s->o.max_body;
  if (want > 0)
    c->req.keep_alive = 0; /* until the body is read, the stream is ours */
  if (!route) {
    cst_http_send_err(c, 404, "not found");
    return;
  }
  if (route->auth && s->o.auth && s->o.auth(&c->req, s->o.auth_ud) != 0) {
    cst_http_send_err(c, 401, "unauthorized");
    return;
  }
  if (want > cap) {
    cst_http_send_err(c, 413, "request body too large");
    return;
  }
  if (want > 0) {
    if (c->expect_continue) {
      const char *cont = "HTTP/1.1 100 Continue\r\n\r\n";
      os_net_send_all(c->sock, cont, strlen(cont), 5000);
    }
    char *body = rd_body(c, want, s->o.read_timeout_ms);
    if (!body) {
      c->failed = 1;
      return;
    }
    c->body = body;
    c->req.body = body;
    c->req.body_len = want;
    c->req.keep_alive = c->keep_alive_req;
  }
  int rc = route->fn(c, route->ud);
  if (!c->sent)
    cst_http_send_err(c, rc == 0 ? 500 : 404,
                      rc == 0 ? "handler sent no response" : "not found");
}

static void *conn_main(void *arg) {
  cst_http_conn_t *c = arg;
  cst_http_server_t *s = c->srv;
  for (;;) {
    size_t want = 0;
    int rc = read_request(c, &want);
    if (rc < 0) {
      /* malformed (bad request line, traversal, unsupported transfer
       * encoding): say so instead of closing silently */
      c->sent = 0;
      c->req.keep_alive = 0;
      cst_http_send_err(c, 400, "malformed request");
      break;
    }
    if (rc == 0)
      break;
    c->nreq++;
    c->sent = 0;
    c->streaming = 0;
    c->keep_alive_req = c->req.keep_alive;
    serve(s, c, want);
    if (s->o.on_log) {
      char line[512];
      snprintf(line, sizeof(line), "%s %.480s -> %d", c->req.method, c->req.path,
               c->failed ? 499 : (c->sent ? 200 : 500));
      s->o.on_log(line, s->o.log_ud);
    }
    free(c->body);
    c->body = NULL;
    c->req.body = NULL;
    c->req.body_len = 0;
    c->req.authorization = c->req.cookie = c->req.origin = NULL;
    c->req.host = c->req.content_type = c->req.user_agent = NULL;
    c->req.last_event_id = NULL;
    if (!c->req.keep_alive || s->stopping || c->failed)
      break;
  }
  /* unlink first: stop() shuts down every listed socket, and a closed fd
   * number may already belong to someone else */
  pthread_mutex_lock(&s->mu);
  if (c->prev)
    c->prev->next = c->next;
  else
    s->conns_first = c->next;
  if (c->next)
    c->next->prev = c->prev;
  pthread_mutex_unlock(&s->mu);
  os_net_shutdown(c->sock);
  os_net_close(c->sock);
  free(c);
  pthread_mutex_lock(&s->mu);
  s->nconn--;
  pthread_cond_broadcast(&s->cv);
  pthread_mutex_unlock(&s->mu);
  return NULL;
}

static void *accept_main(void *arg) {
  cst_http_server_t *s = arg;
  while (!s->stopping) {
    int timed_out = 0;
    os_socket_t sock = os_net_accept(s->listener, 500, &timed_out);
    if (sock == OS_SOCKET_BAD) {
      if (!timed_out) { /* EMFILE and friends: the listener stays readable */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100000000;
        if (ts.tv_nsec >= 1000000000) {
          ts.tv_sec++;
          ts.tv_nsec -= 1000000000;
        }
        pthread_mutex_lock(&s->mu);
        if (!s->stopping)
          pthread_cond_timedwait(&s->cv, &s->mu, &ts);
        pthread_mutex_unlock(&s->mu);
      }
      continue;
    }
    if (s->stopping) {
      os_net_close(sock);
      break;
    }
    pthread_mutex_lock(&s->mu);
    int over = s->nconn >= s->o.max_conn;
    if (!over)
      s->nconn++;
    pthread_mutex_unlock(&s->mu);
    if (over) {
      const char *busy = "HTTP/1.1 503 Service Unavailable\r\n"
                         "Content-Length: 0\r\nConnection: close\r\n\r\n";
      os_net_send_all(sock, busy, strlen(busy), 2000);
      os_net_close(sock);
      continue;
    }
    cst_http_conn_t *c = calloc(1, sizeof(*c));
    if (!c) {
      pthread_mutex_lock(&s->mu);
      s->nconn--;
      pthread_cond_broadcast(&s->cv);
      pthread_mutex_unlock(&s->mu);
      os_net_close(sock);
      continue;
    }
    c->srv = s;
    c->sock = sock;
    pthread_mutex_lock(&s->mu);
    c->next = s->conns_first;
    if (c->next)
      c->next->prev = c;
    s->conns_first = c;
    pthread_mutex_unlock(&s->mu);
    pthread_t th;
    if (pthread_create(&th, NULL, conn_main, c) != 0) {
      pthread_mutex_lock(&s->mu);
      s->conns_first = c->next;
      if (c->next)
        c->next->prev = NULL;
      s->nconn--;
      pthread_cond_broadcast(&s->cv);
      pthread_mutex_unlock(&s->mu);
      os_net_close(sock);
      free(c);
      continue;
    }
    pthread_detach(th);
  }
  return NULL;
}

int cst_http_call(cst_http_server_t *s, const cst_http_reqin_t *in,
                  cst_http_resp_t *resp) {
  if (!s || !in || !resp || !in->method || !in->path)
    return -1;
  memset(resp, 0, sizeof(*resp));
  cst_http_conn_t c;
  memset(&c, 0, sizeof(c));
  c.srv = s;
  c.mem = 1;
  c.nreq = 1;
  cst_http_req_t *r = &c.req;
  snprintf(r->method, sizeof(r->method), "%s", in->method);
  /* path + optional query, decoded the way read_request() does it */
  {
    char raw[sizeof(r->path)];
    snprintf(raw, sizeof(raw), "%s", in->path);
    char *q = strchr(raw, '?');
    if (q) {
      *q = 0;
      snprintf(r->query, sizeof(r->query), "%s", q + 1);
    }
    if (url_decode(raw, r->path, sizeof(r->path), 0) != 0)
      return -1;
    if (!r->path[0] || strstr(r->path, ".."))
      return -1;
  }
  r->body = in->body ? in->body : "";
  r->body_len = in->body ? (in->body_len ? in->body_len : strlen(in->body)) : 0;
  r->authorization = in->authorization;
  r->origin = in->origin;
  r->host = in->host;
  r->content_type = in->content_type;
  r->keep_alive = 0;

  const cst_http_route_t *route = find_route(s, r);
  if (!route)
    return -1;
  size_t cap = route->max_body ? route->max_body : s->o.max_body;
  if (r->body_len > cap) {
    cst_http_send_err(&c, 413, "request body too large");
  } else if (route->auth && s->o.auth && s->o.auth(r, s->o.auth_ud) != 0) {
    cst_http_send_err(&c, 401, "unauthorized");
  } else {
    int rc = route->fn(&c, route->ud);
    if (!c.sent)
      cst_http_send_err(&c, rc == 0 ? 500 : 404,
                        rc == 0 ? "handler sent no response" : "not found");
  }
  if (!c.sent)
    return -1; /* a streaming handler: not collectable */
  resp->status = c.resp_status ? c.resp_status : 200;
  resp->ctype = c.mem_ctype ? c.mem_ctype : strdup("text/plain");
  c.mem_ctype = NULL;
  /* Always hand back a NUL-terminated buffer, even for an empty body. */
  if (c.out.buf) {
    resp->body = c.out.buf;
    resp->body_len = c.out.len;
    c.out.buf = NULL;
  } else {
    resp->body = strdup("");
    resp->body_len = 0;
  }
  cst_buf_free(&c.out);
  return 0;
}

void cst_http_resp_free(cst_http_resp_t *resp) {
  if (!resp)
    return;
  free(resp->ctype);
  free(resp->body);
  resp->ctype = resp->body = NULL;
  resp->body_len = 0;
}

/* Build a server that never listens: routes, auth hook and handlers only,
 * for a host that calls cst_http_call() in-process. */
cst_http_server_t *cst_http_embedded(const cst_http_opts_t *o) {
  if (!o)
    return NULL;
  cst_http_server_t *s = calloc(1, sizeof(*s));
  if (!s)
    return NULL;
  s->o = *o;
  s->o.max_body = o->max_body ? o->max_body : HTTP_DEFAULT_BODY;
  s->o.max_conn = o->max_conn ? o->max_conn : HTTP_DEFAULT_CONN;
  if (o->nroutes > 0) {
    s->routes = calloc((size_t)o->nroutes, sizeof(*s->routes));
    if (!s->routes) {
      free(s);
      return NULL;
    }
    memcpy(s->routes, o->routes, (size_t)o->nroutes * sizeof(*s->routes));
    s->nroutes = o->nroutes;
  }
  pthread_mutex_init(&s->mu, NULL);
  pthread_cond_init(&s->cv, NULL);
  s->listener = OS_SOCKET_BAD;
  return s;
}

cst_http_server_t *cst_http_start(const cst_http_opts_t *o, char *err,
                                  size_t err_sz) {
  if (!o)
    return NULL;
  if (os_net_init() != 0) {
    if (err)
      snprintf(err, err_sz, "network init failed");
    return NULL;
  }
  cst_http_server_t *s = calloc(1, sizeof(*s));
  if (!s)
    return NULL;
  s->o = *o;
  s->o.max_body = o->max_body ? o->max_body : HTTP_DEFAULT_BODY;
  s->o.max_conn = o->max_conn ? o->max_conn : HTTP_DEFAULT_CONN;
  if (!s->o.read_timeout_ms)
    s->o.read_timeout_ms = HTTP_READ_TIMEOUT;
  if (!s->o.idle_timeout_ms)
    s->o.idle_timeout_ms = HTTP_IDLE_TIMEOUT;
  if (o->nroutes > 0) {
    s->routes = calloc((size_t)o->nroutes, sizeof(*s->routes));
    if (!s->routes) {
      free(s);
      return NULL;
    }
    memcpy(s->routes, o->routes, (size_t)o->nroutes * sizeof(*s->routes));
    s->nroutes = o->nroutes;
  }
  pthread_mutex_init(&s->mu, NULL);
  pthread_cond_init(&s->cv, NULL);
  s->listener = os_net_listen(o->host, o->port, err, err_sz);
  if (s->listener == OS_SOCKET_BAD) {
    free(s->routes);
    free(s);
    return NULL;
  }
  s->port = os_net_port(s->listener);
  if (pthread_create(&s->accept_th, NULL, accept_main, s) != 0) {
    os_net_close(s->listener);
    free(s->routes);
    free(s);
    if (err)
      snprintf(err, err_sz, "cannot start the accept thread");
    return NULL;
  }
  s->accept_started = 1;
  return s;
}

int cst_http_port(const cst_http_server_t *s) { return s ? s->port : 0; }

int cst_http_stopping(const cst_http_server_t *s) {
  return s ? s->stopping : 1;
}

int cst_http_stop(cst_http_server_t *s) {
  if (!s)
    return 0;
  pthread_mutex_lock(&s->mu);
  s->stopping = 1;
  for (cst_http_conn_t *c = s->conns_first; c; c = c->next)
    os_net_shutdown(c->sock);
  pthread_mutex_unlock(&s->mu);
  os_net_shutdown(s->listener);
  if (s->accept_started) {
    pthread_join(s->accept_th, NULL);
    s->accept_started = 0;
  }
  /* Handler threads own their connection until they return; the shutdown
   * above is what wakes them. Bounded wait so free() stays safe. */
  pthread_mutex_lock(&s->mu);
  for (int i = 0; i < 300 && s->nconn > 0; i++) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 100000000; /* 100 ms */
    if (ts.tv_nsec >= 1000000000) {
      ts.tv_sec++;
      ts.tv_nsec -= 1000000000;
    }
    pthread_cond_timedwait(&s->cv, &s->mu, &ts);
  }
  int left = s->nconn;
  pthread_mutex_unlock(&s->mu);
  os_net_close(s->listener);
  return left;
}

void cst_http_free(cst_http_server_t *s) {
  if (!s)
    return;
  pthread_mutex_lock(&s->mu);
  int left = s->nconn;
  pthread_mutex_unlock(&s->mu);
  if (left > 0)
    return; /* a handler still runs on it (see stop()): leak, not crash */
  pthread_mutex_destroy(&s->mu);
  pthread_cond_destroy(&s->cv);
  free(s->routes);
  free(s);
}
