#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "cst_clipboard.h"
#include "cst_attach.h"
#include "os_compat.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <strings.h>
#include <unistd.h>
#if defined(__linux__)
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <poll.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#endif
#endif

#include <stdarg.h>

static void set_err(char *err, size_t err_sz, const char *fmt, ...) {
  if (!err || !err_sz)
    return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(err, err_sz, fmt, ap);
  va_end(ap);
}

#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__linux__)
/* PATH lookup without shelling out: cheap enough for a capability probe. */
static int on_path(const char *name) {
  const char *path = getenv("PATH");
  if (!path)
    return 0;
  for (const char *p = path;;) {
    const char *colon = strchr(p, ':');
    size_t len = colon ? (size_t)(colon - p) : strlen(p);
    char cand[4096];
    if (len + strlen(name) + 2 < sizeof(cand)) {
      if (len == 0)
        snprintf(cand, sizeof(cand), "./%s", name);
      else
        snprintf(cand, sizeof(cand), "%.*s/%s", (int)len, p, name);
      if (access(cand, X_OK) == 0)
        return 1;
    }
    if (!colon)
      break;
    p = colon + 1;
  }
  return 0;
}
#endif

static int clip_type_ok(const char *s, size_t n) {
  if (n < 7 || n > 63)
    return 0;
  static const char pre[] = "image/";
  for (size_t i = 0; i < 6; i++)
    if (tolower((unsigned char)s[i]) != pre[i])
      return 0;
  for (size_t i = 0; i < n; i++)
    if (!isalnum((unsigned char)s[i]) && !strchr("/.+-", s[i]))
      return 0;
  return 1;
}

static int clip_mime_eq(const char *s, size_t n, const char *lit) {
  size_t ln = strlen(lit);
  if (n != ln)
    return 0;
  for (size_t i = 0; i < n; i++)
    if (tolower((unsigned char)s[i]) != tolower((unsigned char)lit[i]))
      return 0;
  return 1;
}

/* Rank a raster image MIME offered by a clipboard helper: PNG first, then
 * JPEG, WebP, GIF, BMP. Unsupported types (SVG, TIFF, ...) are ignored so a
 * placeholder entry never hides a usable PNG. */
static int clip_image_rank(const char *s, size_t n) {
  static const char *const types[] = {"image/png", "image/jpeg",
                                      "image/webp", "image/gif",
                                      "image/bmp"};
  for (int i = 0; i < 5; i++)
    if (clip_mime_eq(s, n, types[i]))
      return i;
  return -1;
}

int cst_clipboard_pick_image_type(const char *list, size_t len, char *out,
                                  size_t out_sz) {
  if (!out || !out_sz)
    return -1;
  out[0] = 0;
  if (!list || !len)
    return -1;
  int best = 99;
  size_t i = 0;
  while (i < len) {
    size_t j = i;
    while (j < len && list[j] != '\n' && list[j] != '\r')
      j++;
    if (clip_type_ok(list + i, j - i)) {
      int r = clip_image_rank(list + i, j - i);
      if (r >= 0 && r < best) {
        best = r;
        snprintf(out, out_sz, "%.*s", (int)(j - i), list + i);
        if (r == 0)
          break;
      }
    }
    i = j + 1;
  }
  return out[0] ? 0 : -1;
}

int cst_clipboard_available(char *why, size_t why_sz) {
  if (why && why_sz)
    why[0] = 0;
#ifdef _WIN32
  return 0; /* the Win32 clipboard API is always there */
#elif defined(__APPLE__)
  return 0; /* pbpaste / pbcopy ship with the OS */
#elif defined(__linux__)
  const char *wl = getenv("WAYLAND_DISPLAY");
  const char *x = getenv("DISPLAY");
  if ((wl && *wl) || (x && *x))
    return 0; /* native Wayland/X11 reader is built in */
  if (why && why_sz)
    snprintf(why, why_sz, "no clipboard here (no Wayland or X11 display)");
  return -1;
#else
  static const char *const helpers[] = {"wl-paste", "wl-copy", "xclip", NULL};
  for (int i = 0; helpers[i]; i++)
    if (on_path(helpers[i]))
      return 0;
  if (why && why_sz)
    snprintf(why, why_sz,
             "no clipboard helper on PATH (install wl-clipboard or xclip)");
  return -1;
#endif
}

static void put_le32(unsigned char *p, unsigned long v) {
  p[0] = (unsigned char)(v & 0xff);
  p[1] = (unsigned char)((v >> 8) & 0xff);
  p[2] = (unsigned char)((v >> 16) & 0xff);
  p[3] = (unsigned char)((v >> 24) & 0xff);
}

static void put_be32(unsigned char *p, unsigned long v) {
  p[0] = (unsigned char)((v >> 24) & 0xff);
  p[1] = (unsigned char)((v >> 16) & 0xff);
  p[2] = (unsigned char)((v >> 8) & 0xff);
  p[3] = (unsigned char)(v & 0xff);
}

static unsigned long get_le32(const unsigned char *p) {
  return (unsigned long)p[0] | (unsigned long)p[1] << 8 |
         (unsigned long)p[2] << 16 | (unsigned long)p[3] << 24;
}

static unsigned long crc32_update(unsigned long crc, const unsigned char *p,
                                  size_t n) {
  static unsigned long table[256];
  static int ready;
  if (!ready) {
    for (unsigned long i = 0; i < 256; i++) {
      unsigned long c = i;
      for (int k = 0; k < 8; k++)
        c = c & 1 ? 0xedb88320UL ^ (c >> 1) : c >> 1;
      table[i] = c;
    }
    ready = 1;
  }
  crc ^= 0xffffffffUL;
  for (size_t i = 0; i < n; i++)
    crc = table[(crc ^ p[i]) & 0xff] ^ (crc >> 8);
  return crc ^ 0xffffffffUL;
}

static unsigned char *png_chunk(unsigned char *o, const char *type,
                                const unsigned char *data, size_t n) {
  put_be32(o, (unsigned long)n);
  memcpy(o + 4, type, 4);
  if (n)
    memcpy(o + 8, data, n);
  put_be32(o + 8 + n, crc32_update(0, o + 4, n + 4));
  return o + 12 + n;
}

/* RGB rows (filter byte 0 each) in stored deflate blocks: no compressor in
 * the tree, and clipboard screenshots stay well under the attach cap. */
static char *png_from_raw(const unsigned char *raw, size_t raw_n, long w,
                          long h, size_t *n) {
  size_t blocks = raw_n / 65535 + 1;
  size_t z_n = 2 + raw_n + blocks * 5 + 4;
  size_t total = 8 + (12 + 13) + (12 + z_n) + 12;
  unsigned char *out = malloc(total);
  unsigned char *z = malloc(z_n);
  if (!out || !z) {
    free(out);
    free(z);
    return NULL;
  }
  unsigned char *q = z;
  *q++ = 0x78;
  *q++ = 0x01;
  unsigned long a = 1, b = 0;
  size_t left = raw_n, pos = 0;
  do {
    size_t len = left > 65535 ? 65535 : left;
    *q++ = left == len ? 1 : 0;
    q[0] = (unsigned char)(len & 0xff);
    q[1] = (unsigned char)(len >> 8);
    q[2] = (unsigned char)(~len & 0xff);
    q[3] = (unsigned char)((~len >> 8) & 0xff);
    q += 4;
    memcpy(q, raw + pos, len);
    for (size_t i = 0; i < len; i++) {
      a = (a + raw[pos + i]) % 65521;
      b = (b + a) % 65521;
    }
    q += len;
    pos += len;
    left -= len;
  } while (left);
  put_be32(q, b << 16 | a);
  q += 4;

  unsigned char ihdr[13];
  put_be32(ihdr, (unsigned long)w);
  put_be32(ihdr + 4, (unsigned long)h);
  ihdr[8] = 8; /* bit depth */
  ihdr[9] = 2; /* RGB */
  ihdr[10] = ihdr[11] = ihdr[12] = 0;
  unsigned char *o = out;
  memcpy(o, "\x89PNG\r\n\x1a\n", 8);
  o = png_chunk(o + 8, "IHDR", ihdr, sizeof(ihdr));
  o = png_chunk(o, "IDAT", z, (size_t)(q - z));
  o = png_chunk(o, "IEND", NULL, 0);
  free(z);
  *n = (size_t)(o - out);
  return (char *)out;
}

/* CF_DIB is a BMP without its 14-byte file header; the pixel offset depends
 * on the header size, BI_BITFIELDS masks and the color table. */
char *cst_dib_to_image(const void *dib_v, size_t sz, size_t *n) {
  const unsigned char *dib = dib_v;
  if (!dib || sz < 40)
    return NULL;
  unsigned long hsize = get_le32(dib);
  long w = (long)(int)get_le32(dib + 4);
  long hh = (long)(int)get_le32(dib + 8);
  unsigned bits = (unsigned)(dib[14] | dib[15] << 8);
  unsigned long comp = get_le32(dib + 16);
  unsigned long used = get_le32(dib + 32);
  if (hsize < 40 || hsize > sz)
    return NULL;
  size_t off = hsize;
  if (hsize == 40 && comp == 3 /* BI_BITFIELDS */)
    off += 12;
  size_t colors = used;
  if (!colors && bits <= 8)
    colors = (size_t)1 << bits;
  if (colors > 256)
    return NULL;
  off += colors * 4;
  if (off > sz)
    return NULL;

  long h = hh < 0 ? -hh : hh;
  if ((bits == 24 || bits == 32) && (comp == 0 || comp == 3) && w > 0 &&
      h > 0 && w <= 32768 && h <= 32768) {
    size_t stride = ((size_t)w * bits / 8 + 3) & ~(size_t)3;
    size_t raw_n = (size_t)h * (1 + (size_t)w * 3);
    if (stride * (size_t)h <= sz - off && raw_n < CST_ATTACH_MAX_BYTES) {
      unsigned char *raw = malloc(raw_n);
      if (!raw)
        return NULL;
      size_t bpp = bits / 8;
      for (long y = 0; y < h; y++) {
        long src_y = hh > 0 ? h - 1 - y : y; /* positive height = bottom-up */
        const unsigned char *s = dib + off + (size_t)src_y * stride;
        unsigned char *d = raw + (size_t)y * (1 + (size_t)w * 3);
        *d++ = 0;
        for (long x = 0; x < w; x++, s += bpp) {
          *d++ = s[2];
          *d++ = s[1];
          *d++ = s[0];
        }
      }
      char *png = png_from_raw(raw, raw_n, w, h, n);
      free(raw);
      return png;
    }
  }

  char *out = malloc(14 + sz);
  if (!out)
    return NULL;
  unsigned char *hd = (unsigned char *)out;
  hd[0] = 'B';
  hd[1] = 'M';
  put_le32(hd + 2, (unsigned long)(14 + sz));
  put_le32(hd + 6, 0);
  put_le32(hd + 10, (unsigned long)(14 + off));
  memcpy(out + 14, dib, sz);
  *n = 14 + sz;
  return out;
}

#ifdef _WIN32

int cst_clipboard_image(char **data, size_t *n, char *err, size_t err_sz) {
  *data = NULL;
  *n = 0;
  UINT png = RegisterClipboardFormatA("PNG");
  if (!OpenClipboard(NULL)) {
    set_err(err, err_sz, "could not open the clipboard");
    return -1;
  }
  HANDLE h = NULL;
  int is_png = 0;
  if (png && IsClipboardFormatAvailable(png)) {
    h = GetClipboardData(png);
    is_png = 1;
  } else if (IsClipboardFormatAvailable(CF_DIB)) {
    h = GetClipboardData(CF_DIB);
  }
  const unsigned char *p = h ? GlobalLock(h) : NULL;
  if (!p) {
    CloseClipboard();
    set_err(err, err_sz, "no image on the clipboard");
    return -1;
  }
  size_t sz = (size_t)GlobalSize(h);
  char *out = NULL;
  if (sz > CST_ATTACH_MAX_BYTES) {
    set_err(err, err_sz, "clipboard image is too large");
  } else if (is_png) {
    out = malloc(sz ? sz : 1);
    if (out) {
      memcpy(out, p, sz);
      *n = sz;
    }
  } else {
    out = cst_dib_to_image(p, sz, n);
    if (!out)
      set_err(err, err_sz, "clipboard bitmap is malformed");
  }
  GlobalUnlock(h);
  CloseClipboard();
  if (!out)
    return -1;
  *data = out;
  return 0;
}

#else

/* Runs cmd (stderr already redirected by the caller); 127 = not installed. */
static int run_bytes(const char *cmd, char **data, size_t *n) {
  os_run_result_t r;
  memset(&r, 0, sizeof(r));
  if (os_run_shell_c(NULL, cmd, CST_ATTACH_MAX_BYTES + 1, &r) != 0) {
    os_run_result_free(&r);
    return -1;
  }
  if (r.exit_code != 0 || r.out_len == 0) {
    int code = r.exit_code == 127 ? 127 : -1;
    os_run_result_free(&r);
    return code;
  }
  *data = r.out;
  *n = r.out_len;
  return 0;
}

static int via_lister(const char *list_cmd, const char *get_fmt,
                      const char *tool, char **data, size_t *n, char *err,
                      size_t err_sz) {
  char *types = NULL;
  size_t tn = 0;
  int rc = run_bytes(list_cmd, &types, &tn);
  if (rc == 127) {
    char msg[96];
    snprintf(msg, sizeof(msg), "reading the clipboard needs %s", tool);
    set_err(err, err_sz, msg);
    return -1;
  }
  char type[64];
  int ok = rc == 0 &&
           cst_clipboard_pick_image_type(types, tn, type, sizeof(type)) == 0;
  free(types);
  if (!ok) {
    set_err(err, err_sz, "no image on the clipboard");
    return -1;
  }
  char cmd[256];
  snprintf(cmd, sizeof(cmd), get_fmt, type);
  if (run_bytes(cmd, data, n) != 0) {
    set_err(err, err_sz, "could not read the clipboard image");
    return -1;
  }
  return 0;
}

#if defined(__linux__)
/* --- Linux native clipboard readers --------------------------------------
 * No libwayland / libX11 dependency: speak the wire protocols directly over
 * the Unix sockets so static musl builds work without wl-clipboard/xclip. */
static uint32_t clip_le32(const unsigned char *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}
static uint16_t clip_le16(const unsigned char *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint16_t clip_be16(const unsigned char *p) {
  return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}
static void clip_put_le32(unsigned char *p, uint32_t v) {
  p[0] = (unsigned char)v;
  p[1] = (unsigned char)(v >> 8);
  p[2] = (unsigned char)(v >> 16);
  p[3] = (unsigned char)(v >> 24);
}
static void clip_put_le16(unsigned char *p, uint16_t v) {
  p[0] = (unsigned char)v;
  p[1] = (unsigned char)(v >> 8);
}

static int clip_poll(int fd, short ev, double deadline) {
  for (;;) {
    double left = deadline - os_now_ms();
    if (left <= 0)
      return -1;
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = ev;
    pfd.revents = 0;
    int r = poll(&pfd, 1, (int)left + 1);
    if (r > 0)
      return (pfd.revents & (ev | POLLERR | POLLHUP)) ? 0 : -1;
    if (r < 0 && errno == EINTR)
      continue;
    return -1;
  }
}

static int clip_send_all(int fd, const void *buf, size_t n, double deadline) {
  const unsigned char *p = buf;
  size_t off = 0;
  while (off < n) {
    if (clip_poll(fd, POLLOUT, deadline) != 0)
      return -1;
    ssize_t w = send(fd, p + off, n - off, 0);
    if (w > 0) {
      off += (size_t)w;
      continue;
    }
    if (w < 0 && errno == EINTR)
      continue;
    return -1;
  }
  return 0;
}

static int clip_read_full(int fd, void *buf, size_t n, double deadline) {
  unsigned char *p = buf;
  size_t off = 0;
  while (off < n) {
    if (clip_poll(fd, POLLIN, deadline) != 0)
      return -1;
    ssize_t r = recv(fd, p + off, n - off, 0);
    if (r > 0) {
      off += (size_t)r;
      continue;
    }
    if (r < 0 && errno == EINTR)
      continue;
    return -1;
  }
  return 0;
}

static int clip_read_fd(int fd, size_t max, char **out, size_t *outn,
                        double deadline) {
  *out = NULL;
  *outn = 0;
  size_t cap = 0, len = 0;
  char *buf = NULL;
  for (;;) {
    if (clip_poll(fd, POLLIN, deadline) != 0)
      break;
    char tmp[65536];
    ssize_t r = read(fd, tmp, sizeof(tmp));
    if (r > 0) {
      if (len + (size_t)r > max) {
        free(buf);
        return -1;
      }
      if (len + (size_t)r + 1 > cap) {
        size_t nc = cap ? cap : 65536;
        while (nc < len + (size_t)r + 1)
          nc *= 2;
        char *nb = realloc(buf, nc);
        if (!nb) {
          free(buf);
          return -1;
        }
        buf = nb;
        cap = nc;
      }
      memcpy(buf + len, tmp, (size_t)r);
      len += (size_t)r;
      continue;
    }
    if (r < 0 && errno == EINTR)
      continue;
    break; /* EOF or error */
  }
  if (!buf) {
    buf = malloc(1);
    if (!buf)
      return -1;
  }
  buf[len] = 0;
  *out = buf;
  *outn = len;
  return 0;
}

/* --- Wayland data-control (zwlr_data_control_manager_v1 / ext_...) -------- */
typedef struct {
  unsigned char b[2048];
  size_t n;
  uint16_t op;
} wl_msg_t;
typedef struct {
  uint32_t obj;
  uint16_t op;
  unsigned char body[65536];
  size_t len;
} wl_event_t;
typedef struct {
  uint32_t id;
  int used;
  int nmimes;
  char mimes[32][64];
} wl_offer_t;
typedef struct {
  int fd;
  uint32_t next_id;
  uint32_t registry_id, seat_id, manager_id, device_id;
  int manager_bound, manager_pref; /* 2 = zwlr, 1 = ext */
  uint32_t selection_id;
  int selection_seen;
  wl_offer_t offers[32];
} wl_client_t;

static void wl_msg_init(wl_msg_t *m, uint32_t obj, uint16_t op) {
  memset(m->b, 0, 8);
  clip_put_le32(m->b, obj);
  m->n = 8;
  m->op = op;
}
static void wl_msg_u32(wl_msg_t *m, uint32_t v) {
  if (m->n + 4 > sizeof(m->b))
    return;
  clip_put_le32(m->b + m->n, v);
  m->n += 4;
}
static void wl_msg_str(wl_msg_t *m, const char *s) {
  size_t sl = strlen(s) + 1;
  if (m->n + 4 + sl + 3 > sizeof(m->b))
    return;
  clip_put_le32(m->b + m->n, (uint32_t)sl);
  m->n += 4;
  memcpy(m->b + m->n, s, sl);
  m->n += sl;
  while (m->n & 3)
    m->b[m->n++] = 0;
}
static int wl_msg_send(wl_client_t *w, wl_msg_t *m) {
  clip_put_le32(m->b + 4, ((uint32_t)m->n << 16) | (uint32_t)m->op);
  return clip_send_all(w->fd, m->b, m->n, os_now_ms() + 3000.0);
}
static int wl_send_receive(wl_client_t *w, uint32_t offer, const char *mime,
                           int fd) {
  wl_msg_t m;
  wl_msg_init(&m, offer, 0); /* wl_data_offer.receive(mime, fd) */
  wl_msg_str(&m, mime);
  clip_put_le32(m.b + 4, ((uint32_t)m.n << 16) | 0u);
  struct iovec iov;
  iov.iov_base = m.b;
  iov.iov_len = m.n;
  char cbuf[CMSG_SPACE(sizeof(int))];
  memset(cbuf, 0, sizeof(cbuf));
  struct msghdr mh;
  memset(&mh, 0, sizeof(mh));
  mh.msg_iov = &iov;
  mh.msg_iovlen = 1;
  mh.msg_control = cbuf;
  mh.msg_controllen = sizeof(cbuf);
  struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
  cm->cmsg_level = SOL_SOCKET;
  cm->cmsg_type = SCM_RIGHTS;
  cm->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(cm), &fd, sizeof(int));
#ifdef MSG_NOSIGNAL
  int flags = MSG_NOSIGNAL;
#else
  int flags = 0;
#endif
  ssize_t s = sendmsg(w->fd, &mh, flags);
  return s == (ssize_t)m.n ? 0 : -1;
}

static int wl_parse_str(const unsigned char *body, size_t len, size_t *off,
                        char *out, size_t out_sz) {
  if (*off + 4 > len)
    return -1;
  uint32_t sl = clip_le32(body + *off);
  *off += 4;
  if (!sl || sl > len - *off)
    return -1;
  size_t adv = ((size_t)sl + 3) & ~(size_t)3;
  if (adv > len - *off)
    return -1;
  size_t copy = sl;
  if (copy && body[*off + copy - 1] == 0)
    copy--;
  if (copy >= out_sz)
    copy = out_sz - 1;
  memcpy(out, body + *off, copy);
  out[copy] = 0;
  *off += adv;
  return 0;
}

static int wl_offer_index(wl_client_t *w, uint32_t id) {
  for (int i = 0; i < 32; i++)
    if (w->offers[i].used && w->offers[i].id == id)
      return i;
  return -1;
}
static int wl_offer_add(wl_client_t *w, uint32_t id) {
  for (int i = 0; i < 32; i++)
    if (!w->offers[i].used) {
      memset(&w->offers[i], 0, sizeof(w->offers[i]));
      w->offers[i].used = 1;
      w->offers[i].id = id;
      return i;
    }
  return -1;
}

static void wl_bind(wl_client_t *w, uint32_t name, const char *iface,
                    uint32_t ver, uint32_t new_id) {
  wl_msg_t m;
  wl_msg_init(&m, w->registry_id, 0); /* wl_registry.bind */
  wl_msg_u32(&m, name);
  wl_msg_str(&m, iface);
  wl_msg_u32(&m, ver);
  wl_msg_u32(&m, new_id);
  wl_msg_send(w, &m);
}

static void wl_dispatch(wl_client_t *w, const wl_event_t *ev) {
  if (ev->obj == w->registry_id && ev->op == 0) {
    size_t off = 0;
    if (ev->len < 4)
      return;
    uint32_t name = clip_le32(ev->body);
    off = 4;
    char iface[128];
    if (wl_parse_str(ev->body, ev->len, &off, iface, sizeof(iface)) != 0)
      return;
    if (off + 4 > ev->len)
      return;
    uint32_t ver = clip_le32(ev->body + off);
    if (strcmp(iface, "wl_seat") == 0 && !w->seat_id) {
      w->seat_id = w->next_id++;
      wl_bind(w, name, iface, ver < 1 ? ver : 1, w->seat_id);
    } else if (strcmp(iface, "zwlr_data_control_manager_v1") == 0) {
      if (!w->manager_bound || w->manager_pref < 2) {
        w->manager_id = w->next_id++;
        w->manager_pref = 2;
        w->manager_bound = 1;
        wl_bind(w, name, iface, 1, w->manager_id);
      }
    } else if (strcmp(iface, "ext_data_control_manager_v1") == 0) {
      if (!w->manager_bound) {
        w->manager_id = w->next_id++;
        w->manager_pref = 1;
        w->manager_bound = 1;
        wl_bind(w, name, iface, 1, w->manager_id);
      }
    }
    return;
  }
  if (w->device_id && ev->obj == w->device_id) {
    if (ev->op == 0 && ev->len >= 4) { /* data_offer(new_id) */
      uint32_t id = clip_le32(ev->body);
      wl_offer_add(w, id);
    } else if (ev->op == 1) { /* selection(offer) */
      uint32_t id = ev->len >= 4 ? clip_le32(ev->body) : 0;
      w->selection_id = id;
      w->selection_seen = 1;
    }
    return;
  }
  int oi = wl_offer_index(w, ev->obj);
  if (oi >= 0 && ev->op == 0) { /* offer(mime_type) */
    size_t off = 0;
    char mime[64];
    if (wl_parse_str(ev->body, ev->len, &off, mime, sizeof(mime)) == 0 &&
        w->offers[oi].nmimes < 32)
      snprintf(w->offers[oi].mimes[w->offers[oi].nmimes++],
               sizeof(w->offers[oi].mimes[0]), "%s", mime);
  }
}

static int wl_read_event(wl_client_t *w, wl_event_t *ev, double deadline) {
  unsigned char h[8];
  if (clip_read_full(w->fd, h, 8, deadline) != 0)
    return -1;
  uint32_t word = clip_le32(h + 4);
  uint32_t sz = word >> 16;
  ev->obj = clip_le32(h);
  ev->op = (uint16_t)(word & 0xffff);
  if (sz < 8 || sz - 8 > sizeof(ev->body))
    return -1;
  ev->len = sz - 8;
  if (ev->len && clip_read_full(w->fd, ev->body, ev->len, deadline) != 0)
    return -1;
  return 0;
}

static int wl_roundtrip(wl_client_t *w, double timeout_ms) {
  uint32_t cb = w->next_id++;
  wl_msg_t m;
  wl_msg_init(&m, 1, 0); /* wl_display.sync(new_id) */
  wl_msg_u32(&m, cb);
  if (wl_msg_send(w, &m) != 0)
    return -1;
  double deadline = os_now_ms() + timeout_ms;
  while (os_now_ms() < deadline) {
    wl_event_t ev;
    if (wl_read_event(w, &ev, deadline) != 0)
      return -1;
    if (ev.obj == cb && ev.op == 0) /* wl_callback.done */
      return 0;
    wl_dispatch(w, &ev);
  }
  return -1;
}

static int wl_connect(wl_client_t *w) {
  memset(w, 0, sizeof(*w));
  w->fd = -1;
  w->next_id = 2;
  const char *wd = getenv("WAYLAND_DISPLAY");
  if (!wd || !*wd)
    wd = "wayland-0";
  char path[4096];
  if (wd[0] == '/') {
    snprintf(path, sizeof(path), "%s", wd);
  } else {
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (!xdg || !*xdg)
      return -1;
    snprintf(path, sizeof(path), "%s/%s", xdg, wd);
  }
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  if (strlen(path) >= sizeof(addr.sun_path))
    return -1;
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return -1;
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    close(fd);
    return -1;
  }
  w->fd = fd;
  w->registry_id = w->next_id++;
  wl_msg_t m;
  wl_msg_init(&m, 1, 1); /* wl_display.get_registry(new_id) */
  wl_msg_u32(&m, w->registry_id);
  if (wl_msg_send(w, &m) != 0 || wl_roundtrip(w, 2000.0) != 0)
    goto fail;
  if (!w->seat_id || !w->manager_id)
    goto fail;
  w->device_id = w->next_id++;
  wl_msg_init(&m, w->manager_id, 1); /* get_data_device(new_id, seat) */
  wl_msg_u32(&m, w->device_id);
  wl_msg_u32(&m, w->seat_id);
  if (wl_msg_send(w, &m) != 0 || wl_roundtrip(w, 2000.0) != 0)
    goto fail;
  if (w->selection_id) {
    int oi = wl_offer_index(w, w->selection_id);
    if (oi >= 0 && w->offers[oi].nmimes == 0)
      (void)wl_roundtrip(w, 300.0);
  }
  return 0;
fail:
  if (w->fd >= 0)
    close(w->fd);
  w->fd = -1;
  return -1;
}

static int wl_receive(wl_client_t *w, uint32_t offer, const char *mime,
                      size_t max, char **data, size_t *n) {
  int p[2];
  if (pipe(p) != 0)
    return -1;
  fcntl(p[0], F_SETFD, FD_CLOEXEC);
  fcntl(p[1], F_SETFD, FD_CLOEXEC);
  int rc = -1;
  if (wl_send_receive(w, offer, mime, p[1]) == 0) {
    close(p[1]);
    p[1] = -1;
    if (clip_read_fd(p[0], max, data, n, os_now_ms() + 3000.0) == 0 && *n > 0)
      rc = 0;
  }
  if (p[1] >= 0)
    close(p[1]);
  close(p[0]);
  return rc;
}

static int wl_offer_has(const wl_offer_t *o, const char *mime) {
  for (int i = 0; i < o->nmimes; i++)
    if (strcasecmp(o->mimes[i], mime) == 0)
      return 1;
  return 0;
}

/* 1 = success, 0 = Wayland protocol unavailable, -1 = no supported data. */
static int clip_wl_read(int want_image, char **data, size_t *n, char *err,
                        size_t err_sz) {
  wl_client_t w;
  if (wl_connect(&w) != 0) {
    set_err(err, err_sz, "Wayland clipboard protocol unavailable");
    return 0;
  }
  *data = NULL;
  *n = 0;
  int rc = -1;
  const char *missing = want_image ? "no image on the clipboard"
                                   : "no text on the clipboard";
  if (!w.selection_seen || !w.selection_id) {
    set_err(err, err_sz, "%s", missing);
    goto done;
  }
  int oi = wl_offer_index(&w, w.selection_id);
  if (oi < 0) {
    set_err(err, err_sz, "%s", missing);
    goto done;
  }
  const wl_offer_t *o = &w.offers[oi];
  if (want_image) {
    static const char *const mimes[] = {"image/png", "image/jpeg", "image/webp",
                                        "image/gif", "image/bmp", NULL};
    int any_image = 0;
    for (int i = 0; i < o->nmimes; i++)
      if (strncasecmp(o->mimes[i], "image/", 6) == 0)
        any_image = 1;
    int read_fail = 0;
    for (int i = 0; mimes[i]; i++) {
      if (!wl_offer_has(o, mimes[i]))
        continue;
      char *buf = NULL;
      size_t bn = 0;
      if (wl_receive(&w, o->id, mimes[i], CST_ATTACH_MAX_BYTES, &buf, &bn) !=
          0) {
        read_fail = 1;
        continue;
      }
      char mime[32];
      if (bn && cst_attach_sniff(buf, bn, mime, sizeof(mime)) == 0) {
        *data = buf;
        *n = bn;
        rc = 1;
        break;
      }
      free(buf);
      read_fail = 1;
    }
    if (rc != 1)
      set_err(err, err_sz, "%s",
              read_fail      ? "could not read the clipboard image"
              : any_image    ? "clipboard image format is not supported"
                             : missing);
  } else {
    static const char *const mimes[] = {"text/plain;charset=utf-8",
                                        "UTF8_STRING", "text/plain", "STRING",
                                        NULL};
    int read_fail = 0;
    for (int i = 0; mimes[i]; i++) {
      if (!wl_offer_has(o, mimes[i]))
        continue;
      char *buf = NULL;
      size_t bn = 0;
      if (wl_receive(&w, o->id, mimes[i], CST_CLIPBOARD_TEXT_MAX, &buf, &bn) ==
              0 &&
          bn > 0) {
        *data = buf;
        *n = bn;
        rc = 1;
        break;
      }
      free(buf);
      read_fail = 1;
    }
    if (rc != 1)
      set_err(err, err_sz, "%s", read_fail ? "could not read clipboard text"
                                           : missing);
  }
done:
  close(w.fd);
  return rc;
}

/* --- X11 selection reader ------------------------------------------------ */
typedef struct {
  int fd;
  uint32_t rid_base, rid_mask, rid_next;
  uint32_t root, win;
} x11_t;

static int x11_parse_display(const char *disp, char *host, size_t host_sz,
                             int *dnum) {
  const char *colon = strrchr(disp, ':');
  if (!colon || !colon[1] || colon[1] < '0' || colon[1] > '9')
    return -1;
  size_t hl = (size_t)(colon - disp);
  if (hl == 0 || (hl == 4 && strncasecmp(disp, "unix", 4) == 0)) {
    host[0] = 0;
  } else {
    if (hl >= host_sz)
      return -1;
    memcpy(host, disp, hl);
    host[hl] = 0;
  }
  *dnum = atoi(colon + 1);
  return 0;
}

static int x11_cookie(const char *dnum, const char *host, unsigned char *out,
                      size_t out_sz, size_t *out_n) {
  *out_n = 0;
  const char *xa = getenv("XAUTHORITY");
  char path[4096];
  if (xa && *xa) {
    snprintf(path, sizeof(path), "%s", xa);
  } else {
    const char *home = getenv("HOME");
    if (!home || !*home)
      return -1;
    snprintf(path, sizeof(path), "%s/.Xauthority", home);
  }
  FILE *f = fopen(path, "rb");
  if (!f)
    return -1;
  unsigned char *buf = malloc(65536);
  if (!buf) {
    fclose(f);
    return -1;
  }
  size_t n = fread(buf, 1, 65536, f);
  fclose(f);
  char hostname[256] = "";
  gethostname(hostname, sizeof(hostname) - 1);
  size_t o = 0, best_len = 0;
  int best = -1;
  unsigned char best_data[256];
  while (o + 2 <= n) {
    uint16_t fam = clip_be16(buf + o);
    o += 2;
    const unsigned char *fields[4];
    uint16_t lens[4];
    int ok = 1;
    for (int i = 0; i < 4; i++) {
      if (o + 2 > n) {
        ok = 0;
        break;
      }
      lens[i] = clip_be16(buf + o);
      o += 2;
      if (o + lens[i] > n) {
        ok = 0;
        break;
      }
      fields[i] = buf + o;
      o += lens[i];
    }
    if (!ok)
      break;
    const unsigned char *addr = fields[0], *num = fields[1],
                        *name = fields[2], *data = fields[3];
    uint16_t alen = lens[0], nlen = lens[1], namelen = lens[2],
             dlen = lens[3];
    if (namelen != 18 || memcmp(name, "MIT-MAGIC-COOKIE-1", 18) != 0)
      continue;
    if (nlen && (nlen != strlen(dnum) || memcmp(num, dnum, nlen) != 0))
      continue;
    int score = 0;
    if (fam == 256) { /* FamilyLocal */
      if (alen == strlen(hostname) && memcmp(addr, hostname, alen) == 0)
        score = 3;
      else if (alen == 0 ||
               (alen == 9 && memcmp(addr, "localhost", 9) == 0))
        score = 2;
      else
        score = 1;
    } else if (fam == 65535) {
      score = 2;
    } else if (fam == 0) { /* FamilyInternet */
      if (host[0] && alen == strlen(host) && memcmp(addr, host, alen) == 0)
        score = 3;
      else if (!host[0])
        score = 1;
    } else {
      continue;
    }
    if (score > best && dlen <= sizeof(best_data)) {
      best = score;
      best_len = dlen;
      memcpy(best_data, data, dlen);
    }
  }
  free(buf);
  if (best < 0)
    return -1;
  if (best_len > out_sz)
    best_len = out_sz;
  memcpy(out, best_data, best_len);
  *out_n = best_len;
  return 0;
}

static int x11_socket(const char *host, int dnum) {
  if (!host[0]) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "/tmp/.X11-unix/X%d", dnum);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
      return -1;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0)
      return fd;
    /* Some servers also listen on the abstract namespace. */
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = 0;
    snprintf(addr.sun_path + 1, sizeof(addr.sun_path) - 1,
             "/tmp/.X11-unix/X%d", dnum);
    socklen_t alen =
        (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 +
                    strlen(addr.sun_path + 1));
    if (connect(fd, (struct sockaddr *)&addr, alen) == 0)
      return fd;
    close(fd);
    return -1;
  }
  char port[32];
  snprintf(port, sizeof(port), "%d", 6000 + dnum);
  struct addrinfo hints, *res = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(host, port, &hints, &res) != 0)
    return -1;
  int fd = -1;
  for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
    fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
    if (fd < 0)
      continue;
    if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
      break;
    close(fd);
    fd = -1;
  }
  freeaddrinfo(res);
  return fd;
}

static int x11_send_req(x11_t *x, const unsigned char *req, size_t n) {
  return clip_send_all(x->fd, req, n, os_now_ms() + 2000.0);
}

static int x11_read_packet(x11_t *x, unsigned char head[32],
                           unsigned char **extra, size_t *elen,
                           double deadline) {
  *extra = NULL;
  *elen = 0;
  if (clip_read_full(x->fd, head, 32, deadline) != 0)
    return -1;
  if (head[0] == 1 || head[0] == 35) {
    size_t el = (size_t)clip_le32(head + 4) * 4;
    if (el > (64u << 20))
      return -1;
    if (el) {
      unsigned char *p = malloc(el);
      if (!p)
        return -1;
      if (clip_read_full(x->fd, p, el, deadline) != 0) {
        free(p);
        return -1;
      }
      *extra = p;
      *elen = el;
    }
  }
  return 0;
}

static int x11_wait_reply(x11_t *x, unsigned char head[32],
                          unsigned char **extra, size_t *elen,
                          double deadline) {
  for (;;) {
    if (x11_read_packet(x, head, extra, elen, deadline) != 0)
      return -1;
    if (head[0] == 0) {
      free(*extra);
      *extra = NULL;
      *elen = 0;
      return -1;
    }
    if (head[0] == 1)
      return 0;
    free(*extra);
    *extra = NULL;
    *elen = 0;
  }
}

static int x11_intern(x11_t *x, const char *name, int only, uint32_t *atom,
                      double deadline) {
  size_t nl = strlen(name);
  size_t pad = (nl + 3) & ~(size_t)3;
  if (4 + 4 + pad > 512)
    return -1;
  unsigned char req[512];
  memset(req, 0, 4 + 4 + pad);
  req[0] = 16;
  req[1] = only ? 1 : 0;
  clip_put_le16(req + 2, (uint16_t)(2 + pad / 4));
  clip_put_le16(req + 4, (uint16_t)nl);
  memcpy(req + 8, name, nl);
  if (x11_send_req(x, req, 4 + 4 + pad) != 0)
    return -1;
  unsigned char head[32], *extra = NULL;
  size_t elen = 0;
  if (x11_wait_reply(x, head, &extra, &elen, deadline) != 0)
    return -1;
  free(extra);
  *atom = clip_le32(head + 8);
  return 0;
}

static uint32_t x11_new_id(x11_t *x) {
  uint32_t v = x->rid_next++;
  return x->rid_base | (v & x->rid_mask);
}

static int x11_make_window(x11_t *x) {
  uint32_t w = x11_new_id(x);
  unsigned char req[32];
  memset(req, 0, sizeof(req));
  req[0] = 1; /* CreateWindow */
  clip_put_le16(req + 2, 8);
  clip_put_le32(req + 4, w);
  clip_put_le32(req + 8, x->root);
  clip_put_le32(req + 12, 0);              /* x = y = 0 */
  clip_put_le32(req + 16, (1u << 16) | 1u); /* width = height = 1 */
  clip_put_le32(req + 20, 1u << 16);        /* border 0, class InputOutput */
  clip_put_le32(req + 24, 0);               /* visual CopyFromParent */
  clip_put_le32(req + 28, 0);               /* no value list */
  if (x11_send_req(x, req, 32) != 0)
    return -1;
  /* Select PropertyChangeMask so INCR transfers can be followed. */
  unsigned char ca[16];
  memset(ca, 0, sizeof(ca));
  ca[0] = 2; /* ChangeWindowAttributes */
  clip_put_le16(ca + 2, 4);
  clip_put_le32(ca + 4, w);
  clip_put_le32(ca + 8, 0x00000800u);  /* CWEventMask */
  clip_put_le32(ca + 12, 0x00400000u); /* PropertyChangeMask */
  if (x11_send_req(x, ca, 16) != 0)
    return -1;
  x->win = w;
  return 0;
}

static int x11_connect(x11_t *x, char *why, size_t why_sz) {
  memset(x, 0, sizeof(*x));
  x->fd = -1;
  const char *disp = getenv("DISPLAY");
  if (!disp || !*disp) {
    snprintf(why, why_sz, "no DISPLAY");
    return -1;
  }
  char host[256];
  int dnum = 0;
  if (x11_parse_display(disp, host, sizeof(host), &dnum) != 0) {
    snprintf(why, why_sz, "cannot parse DISPLAY");
    return -1;
  }
  int fd = x11_socket(host, dnum);
  if (fd < 0) {
    snprintf(why, why_sz, "cannot connect to X11 display %.120s", disp);
    return -1;
  }
  x->fd = fd;
  char dstr[32];
  snprintf(dstr, sizeof(dstr), "%d", dnum);
  unsigned char cookie[256];
  size_t clen = 0;
  int have = x11_cookie(dstr, host, cookie, sizeof(cookie), &clen) == 0;
  unsigned char req[12 + 256 + 256];
  memset(req, 0, sizeof(req));
  const char *aname = "MIT-MAGIC-COOKIE-1";
  size_t anlen = have ? 18 : 0;
  req[0] = 0x6c; /* little-endian */
  clip_put_le16(req + 2, 11);
  clip_put_le16(req + 4, 0);
  clip_put_le16(req + 6, (uint16_t)anlen);
  clip_put_le16(req + 8, (uint16_t)(have ? clen : 0));
  size_t off = 12;
  if (anlen) {
    memcpy(req + off, aname, anlen);
    off += anlen;
    while (off & 3)
      req[off++] = 0;
  }
  if (have && clen) {
    memcpy(req + off, cookie, clen);
    off += clen;
    while (off & 3)
      req[off++] = 0;
  }
  if (clip_send_all(fd, req, off, os_now_ms() + 2000.0) != 0)
    goto fail;
  unsigned char h[8];
  if (clip_read_full(fd, h, 8, os_now_ms() + 2000.0) != 0)
    goto fail;
  size_t extra_len = (size_t)clip_le16(h + 6) * 4;
  unsigned char *extra = NULL;
  if (extra_len) {
    extra = malloc(extra_len);
    if (!extra)
      goto fail;
    if (clip_read_full(fd, extra, extra_len, os_now_ms() + 2000.0) != 0) {
      free(extra);
      goto fail;
    }
  }
  if (h[0] != 1 || !extra || extra_len < 32) {
    free(extra);
    snprintf(why, why_sz, "X11 connection refused");
    goto fail;
  }
  x->rid_base = clip_le32(extra + 4);
  x->rid_mask = clip_le32(extra + 8);
  uint16_t vendor_len = clip_le16(extra + 16);
  uint8_t num_formats = extra[21];
  size_t p = 32 + (((size_t)vendor_len + 3) & ~(size_t)3) +
             (size_t)num_formats * 8;
  if (p + 4 > extra_len) {
    free(extra);
    snprintf(why, why_sz, "X11 setup reply is short");
    goto fail;
  }
  x->root = clip_le32(extra + p);
  free(extra);
  if (!x->root) {
    snprintf(why, why_sz, "X11 setup has no screens");
    goto fail;
  }
  x->rid_next = 1;
  if (x11_make_window(x) != 0) {
    snprintf(why, why_sz, "X11 window setup failed");
    goto fail;
  }
  return 0;
fail:
  if (x->fd >= 0)
    close(x->fd);
  x->fd = -1;
  return -1;
}

/* Convert a selection into property prop; *prop_out is 0 when refused. */
static int x11_convert(x11_t *x, uint32_t sel, uint32_t target, uint32_t prop,
                       uint32_t *prop_out, double deadline) {
  unsigned char req[24];
  memset(req, 0, sizeof(req));
  req[0] = 24; /* ConvertSelection */
  clip_put_le16(req + 2, 6);
  clip_put_le32(req + 4, x->win);
  clip_put_le32(req + 8, sel);
  clip_put_le32(req + 12, target);
  clip_put_le32(req + 16, prop);
  clip_put_le32(req + 20, 0); /* CurrentTime */
  if (x11_send_req(x, req, 24) != 0)
    return -1;
  for (;;) {
    unsigned char head[32], *extra = NULL;
    size_t elen = 0;
    if (x11_read_packet(x, head, &extra, &elen, deadline) != 0)
      return -1;
    free(extra);
    if (head[0] == 0)
      return -1;
    if (head[0] == 31) { /* SelectionNotify */
      uint32_t rwin = clip_le32(head + 8), evsel = clip_le32(head + 12),
               p = clip_le32(head + 20);
      if (rwin == x->win && evsel == sel) {
        *prop_out = p;
        return 0;
      }
    }
  }
}

static int x11_get_prop(x11_t *x, uint32_t prop, int del, uint32_t offset,
                        uint32_t long_len, unsigned char head[32],
                        unsigned char **extra, size_t *elen, double deadline) {
  unsigned char req[24];
  memset(req, 0, sizeof(req));
  req[0] = 20; /* GetProperty */
  req[1] = del ? 1 : 0;
  clip_put_le16(req + 2, 6);
  clip_put_le32(req + 4, x->win);
  clip_put_le32(req + 8, prop);
  clip_put_le32(req + 12, 0); /* AnyPropertyType */
  clip_put_le32(req + 16, offset);
  clip_put_le32(req + 20, long_len);
  if (x11_send_req(x, req, 24) != 0)
    return -1;
  return x11_wait_reply(x, head, extra, elen, deadline);
}

static int x11_wait_notify(x11_t *x, uint32_t prop, double deadline) {
  for (;;) {
    unsigned char head[32], *extra = NULL;
    size_t elen = 0;
    if (x11_read_packet(x, head, &extra, &elen, deadline) != 0)
      return -1;
    free(extra);
    if (head[0] == 0)
      return -1;
    if (head[0] == 28) { /* PropertyNotify */
      uint32_t w = clip_le32(head + 4), atom = clip_le32(head + 8);
      if (w == x->win && atom == prop && head[16] == 0)
        return 0;
    }
  }
}

static int x11_append(char **acc, size_t *accn, size_t *cap,
                      const unsigned char *data, size_t n, size_t max) {
  if (n > max - *accn)
    return -1;
  if (*accn + n + 1 > *cap) {
    size_t nc = *cap ? *cap : 16384;
    while (nc < *accn + n + 1)
      nc *= 2;
    char *nb = realloc(*acc, nc);
    if (!nb)
      return -1;
    *acc = nb;
    *cap = nc;
  }
  memcpy(*acc + *accn, data, n);
  *accn += n;
  (*acc)[*accn] = 0;
  return 0;
}

/* 2 = data read, 0 = failed/no property. INCR transfers are followed. */
static int x11_fetch_prop(x11_t *x, uint32_t prop, uint32_t atom_incr,
                          size_t max, int *is_incr, char **data, size_t *n,
                          double deadline) {
  *data = NULL;
  *n = 0;
  *is_incr = 0;
  uint32_t long_len = (uint32_t)((max + 3) / 4 + 4);
  uint32_t offset = 0;
  int first = 1;
  char *acc = NULL;
  size_t accn = 0, cap = 0;
  for (;;) {
    unsigned char head[32], *extra = NULL;
    size_t elen = 0;
    if (x11_get_prop(x, prop, 1, offset, long_len, head, &extra, &elen,
                     deadline) != 0) {
      free(acc);
      return 0;
    }
    uint32_t ptype = clip_le32(head + 8);
    uint32_t bytes_after = clip_le32(head + 12);
    uint32_t vlen = clip_le32(head + 16);
    int fmt = head[1];
    size_t actual = fmt == 32 ? (size_t)vlen * 4
                    : fmt == 16 ? (size_t)vlen * 2
                                : (size_t)vlen;
    if (extra && actual > elen)
      actual = elen;
    if (!fmt)
      actual = 0;
    if (first) {
      first = 0;
      if (ptype == atom_incr && atom_incr) {
        free(extra);
        *is_incr = 1;
        for (;;) {
          if (x11_wait_notify(x, prop, deadline) != 0) {
            free(acc);
            return 0;
          }
          unsigned char ch[32], *ce = NULL;
          size_t clen = 0;
          if (x11_get_prop(x, prop, 1, 0, long_len, ch, &ce, &clen,
                           deadline) != 0) {
            free(acc);
            return 0;
          }
          uint32_t cvlen = clip_le32(ch + 16);
          int cfmt = ch[1];
          size_t cact = cfmt == 32 ? (size_t)cvlen * 4
                        : cfmt == 16 ? (size_t)cvlen * 2
                                     : (size_t)cvlen;
          if (ce && cact > clen)
            cact = clen;
          if (!cfmt)
            cact = 0;
          if (cact == 0) {
            free(ce);
            break;
          }
          if (x11_append(&acc, &accn, &cap, ce, cact, max) != 0) {
            free(ce);
            free(acc);
            return 0;
          }
          free(ce);
        }
        if (!acc) {
          acc = malloc(1);
          if (!acc)
            return 0;
          acc[0] = 0;
        }
        *data = acc;
        *n = accn;
        return 2;
      }
    }
    if (actual > 0 && x11_append(&acc, &accn, &cap, extra, actual, max) != 0) {
      free(extra);
      free(acc);
      return 0;
    }
    free(extra);
    if (bytes_after == 0) {
      if (!acc) {
        acc = malloc(1);
        if (!acc)
          return 0;
        acc[0] = 0;
      }
      *data = acc;
      *n = accn;
      return 2;
    }
    offset += (uint32_t)((actual + 3) / 4);
  }
}

static int clip_x11_read(int want_image, char **data, size_t *n, char *err,
                         size_t err_sz) {
  x11_t x;
  char why[256] = "";
  if (x11_connect(&x, why, sizeof(why)) != 0) {
    set_err(err, err_sz, "X11 clipboard unavailable: %s", why);
    return 0;
  }
  *data = NULL;
  *n = 0;
  int rc = -1;
  double deadline = os_now_ms() + 2500.0;
  uint32_t sel = 0, prop = 0, atom_incr = 0;
  if (x11_intern(&x, "CLIPBOARD", 0, &sel, deadline) != 0 || !sel ||
      x11_intern(&x, "HERMIT_CLIPBOARD", 0, &prop, deadline) != 0 || !prop) {
    set_err(err, err_sz, "could not set up an X11 clipboard request");
    goto done;
  }
  (void)x11_intern(&x, "INCR", 0, &atom_incr, deadline);
  static const char *const imgs[] = {"image/png", "image/jpeg", "image/webp",
                                     "image/gif", "image/bmp", NULL};
  static const char *const texts[] = {"UTF8_STRING",
                                      "text/plain;charset=utf-8", "text/plain",
                                      "STRING", NULL};
  const char *const *targets = want_image ? imgs : texts;
  const char *missing =
      want_image ? "no image on the clipboard" : "no text on the clipboard";
  int read_fail = 0;
  for (int i = 0; targets[i]; i++) {
    if (os_now_ms() >= deadline)
      break;
    uint32_t target = 0;
    if (x11_intern(&x, targets[i], 0, &target, deadline) != 0 || !target)
      continue;
    uint32_t got = 0;
    if (x11_convert(&x, sel, target, prop, &got, deadline) != 0) {
      read_fail = 1;
      break;
    }
    if (got == 0)
      continue; /* refused: try the next target type */
    char *buf = NULL;
    size_t bn = 0;
    int incr = 0;
    int r = x11_fetch_prop(&x, prop, atom_incr,
                           want_image ? CST_ATTACH_MAX_BYTES
                                      : CST_CLIPBOARD_TEXT_MAX,
                           &incr, &buf, &bn, deadline);
    if (r == 2 && bn > 0) {
      if (want_image) {
        char mm[32];
        if (cst_attach_sniff(buf, bn, mm, sizeof(mm)) == 0) {
          *data = buf;
          *n = bn;
          rc = 1;
          break;
        }
      } else {
        *data = buf;
        *n = bn;
        rc = 1;
        break;
      }
    }
    free(buf);
    read_fail = 1;
  }
  if (rc != 1)
    set_err(err, err_sz, "%s",
            read_fail ? (want_image ? "could not read the clipboard image"
                                    : "could not read clipboard text")
                      : missing);
done:
  close(x.fd);
  return rc;
}

#endif /* __linux__ */

#ifdef __APPLE__
static int mac_image(char **data, size_t *n, char *err, size_t err_sz) {
  int rc = run_bytes("pngpaste - 2>/dev/null", data, n);
  if (rc == 0)
    return 0;
  char path[1024];
  int fd = os_mkstemp(path, sizeof(path), "cst-clip");
  if (fd < 0) {
    set_err(err, err_sz, "could not create a temp file");
    return -1;
  }
  close(fd);
  char cmd[1600];
  snprintf(cmd, sizeof(cmd),
           "osascript -e 'set f to open for access (POSIX file \"%s\") with "
           "write permission' -e 'set eof f to 0' -e 'write (the clipboard as "
           "\xc2\xabclass PNGf\xc2\xbb) to f' -e 'close access f' "
           ">/dev/null 2>&1",
           path);
  os_run_result_t r;
  memset(&r, 0, sizeof(r));
  int ran = os_run_shell_c(NULL, cmd, 4096, &r);
  int code = r.exit_code;
  os_run_result_free(&r);
  char *buf = NULL;
  size_t len = 0;
  if (ran == 0 && code == 0) {
    FILE *f = fopen(path, "rb");
    if (f) {
      char chunk[65536];
      size_t got;
      while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0 &&
             len <= CST_ATTACH_MAX_BYTES) {
        char *nb = realloc(buf, len + got);
        if (!nb)
          break;
        buf = nb;
        memcpy(buf + len, chunk, got);
        len += got;
      }
      fclose(f);
    }
  }
  remove(path);
  if (!buf || !len) {
    free(buf);
    set_err(err, err_sz, "no image on the clipboard");
    return -1;
  }
  *data = buf;
  *n = len;
  return 0;
}
#endif

int cst_clipboard_image(char **data, size_t *n, char *err, size_t err_sz) {
  *data = NULL;
  *n = 0;
#ifdef __APPLE__
  return mac_image(data, n, err, err_sz);
#elif defined(__linux__)
  const char *wl = getenv("WAYLAND_DISPLAY");
  const char *x = getenv("DISPLAY");
  int native = 0; /* 0 unavailable, -1 protocol said no supported data */
  char nerr[256] = "";
  if (wl && *wl) {
    int r = clip_wl_read(1, data, n, nerr, sizeof(nerr));
    if (r == 1)
      return 0;
    if (r == -1)
      native = -1;
  }
  if (x && *x) {
    char e2[256] = "";
    int r = clip_x11_read(1, data, n, e2, sizeof(e2));
    if (r == 1)
      return 0;
    if (r == -1 && native == 0) {
      native = -1;
      set_err(nerr, sizeof(nerr), "%s", e2);
    }
  }
  if (native == -1) {
    set_err(err, err_sz, "%s", nerr);
    return -1;
  }
  if (!(wl && *wl) && !(x && *x)) {
    set_err(err, err_sz, "no clipboard here (no Wayland or X11 display)");
    return -1;
  }
  /* Native paths unavailable (no compositor protocol and no X server):
   * fall back to external helpers if they are installed. */
  char e1[256] = "", e2[256] = "";
  int wl_missing = 0, x_missing = 0;
  if (wl && *wl) {
    int r = via_lister("wl-paste --list-types 2>/dev/null",
                       "wl-paste --no-newline --type '%s' 2>/dev/null",
                       "wl-clipboard (wl-paste)", data, n, e1, sizeof(e1));
    if (r == 0)
      return 0;
    wl_missing = strstr(e1, "needs ") != NULL;
  }
  if (x && *x) {
    int r = via_lister("xclip -selection clipboard -t TARGETS -o 2>/dev/null",
                       "xclip -selection clipboard -t '%s' -o 2>/dev/null",
                       "xclip", data, n, e2, sizeof(e2));
    if (r == 0)
      return 0;
    x_missing = strstr(e2, "needs ") != NULL;
  }
  if (e1[0] && !wl_missing)
    set_err(err, err_sz, "%s", e1);
  else if (e2[0] && !x_missing)
    set_err(err, err_sz, "%s", e2);
  else if (wl_missing && x_missing)
    set_err(err, err_sz,
            "reading the clipboard needs wl-clipboard or xclip");
  else if (e1[0])
    set_err(err, err_sz, "%s", e1);
  else if (e2[0])
    set_err(err, err_sz, "%s", e2);
  else
    set_err(err, err_sz,
            "reading the clipboard needs wl-clipboard or xclip");
  return -1;
#else
  const char *wl = getenv("WAYLAND_DISPLAY");
  if (wl && *wl)
    return via_lister("wl-paste --list-types 2>/dev/null",
                      "wl-paste --no-newline --type '%s' 2>/dev/null",
                      "wl-clipboard (wl-paste)", data, n, err, err_sz);
  const char *x = getenv("DISPLAY");
  if (x && *x)
    return via_lister("xclip -selection clipboard -t TARGETS -o 2>/dev/null",
                      "xclip -selection clipboard -t '%s' -o 2>/dev/null",
                      "xclip", data, n, err, err_sz);
  set_err(err, err_sz, "no clipboard here (no Wayland or X11 display)");
  return -1;
#endif
}

#endif

/* --- text clipboard ------------------------------------------------------ */

#ifdef _WIN32

int cst_clipboard_text(char **data, size_t *n, char *err, size_t err_sz) {
  *data = NULL;
  *n = 0;
  if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !OpenClipboard(NULL)) {
    set_err(err, err_sz, "no text on the clipboard");
    return -1;
  }
  HANDLE h = GetClipboardData(CF_UNICODETEXT);
  const wchar_t *w = h ? GlobalLock(h) : NULL;
  if (!w) {
    if (h)
      GlobalUnlock(h);
    CloseClipboard();
    set_err(err, err_sz, "no text on the clipboard");
    return -1;
  }
  char *utf8 = os_wide_to_utf8(w);
  size_t len = utf8 ? strlen(utf8) : 0;
  GlobalUnlock(h);
  CloseClipboard();
  if (!utf8 || !len) {
    free(utf8);
    set_err(err, err_sz, "no text on the clipboard");
    return -1;
  }
  if (len > CST_CLIPBOARD_TEXT_MAX) {
    free(utf8);
    set_err(err, err_sz, "clipboard text is too large");
    return -1;
  }
  *data = utf8;
  *n = len;
  return 0;
}

int cst_clipboard_set_text(const char *text, size_t n, char *err,
                           size_t err_sz) {
  if (!text || os_clipboard_set(text, n) != 0) {
    set_err(err, err_sz, "could not put text on the clipboard");
    return -1;
  }
  return 0;
}

#else

/* stdout of a clipboard reader, capped and NUL-terminated. */
static int clip_read(const char *cmd, const char *tool, char **data, size_t *n,
                     char *err, size_t err_sz) {
  os_run_result_t r;
  memset(&r, 0, sizeof(r));
  if (os_run_shell_c(NULL, cmd, CST_CLIPBOARD_TEXT_MAX + 1, &r) != 0) {
    os_run_result_free(&r);
    set_err(err, err_sz, "could not read the clipboard");
    return -1;
  }
  if (r.exit_code != 0 || r.out_len == 0) {
    int missing = r.exit_code == 127;
    os_run_result_free(&r);
    if (missing) {
      char msg[96];
      snprintf(msg, sizeof(msg), "reading the clipboard needs %s", tool);
      set_err(err, err_sz, msg);
    } else {
      set_err(err, err_sz, "no text on the clipboard");
    }
    return -1;
  }
  if (r.out_len > CST_CLIPBOARD_TEXT_MAX) {
    os_run_result_free(&r);
    set_err(err, err_sz, "clipboard text is too large");
    return -1;
  }
  char *copy = malloc(r.out_len + 1);
  if (!copy) {
    os_run_result_free(&r);
    set_err(err, err_sz, "out of memory");
    return -1;
  }
  memcpy(copy, r.out, r.out_len);
  copy[r.out_len] = 0;
  os_run_result_free(&r);
  *data = copy;
  *n = r.out_len;
  return 0;
}

int cst_clipboard_text(char **data, size_t *n, char *err, size_t err_sz) {
  *data = NULL;
  *n = 0;
#ifdef __APPLE__
  return clip_read("pbpaste 2>/dev/null", "pbpaste", data, n, err, err_sz);
#elif defined(__linux__)
  const char *wl = getenv("WAYLAND_DISPLAY");
  const char *x = getenv("DISPLAY");
  int native = 0;
  char nerr[256] = "";
  if (wl && *wl) {
    int r = clip_wl_read(0, data, n, nerr, sizeof(nerr));
    if (r == 1)
      return 0;
    if (r == -1)
      native = -1;
  }
  if (x && *x) {
    char e2[256] = "";
    int r = clip_x11_read(0, data, n, e2, sizeof(e2));
    if (r == 1)
      return 0;
    if (r == -1 && native == 0) {
      native = -1;
      set_err(nerr, sizeof(nerr), "%s", e2);
    }
  }
  if (native == -1) {
    set_err(err, err_sz, "%s", nerr);
    return -1;
  }
  if (!(wl && *wl) && !(x && *x)) {
    set_err(err, err_sz, "no clipboard here (no Wayland or X11 display)");
    return -1;
  }
  char e1[256] = "", e2[256] = "";
  int wl_missing = 0, x_missing = 0;
  if (wl && *wl) {
    int r = clip_read("wl-paste --type text/plain --no-newline 2>/dev/null",
                      "wl-clipboard (wl-paste)", data, n, e1, sizeof(e1));
    if (r == 0)
      return 0;
    wl_missing = strstr(e1, "needs ") != NULL;
  }
  if (x && *x) {
    int r = clip_read("xclip -selection clipboard -o 2>/dev/null", "xclip",
                      data, n, e2, sizeof(e2));
    if (r == 0)
      return 0;
    x_missing = strstr(e2, "needs ") != NULL;
  }
  if (e1[0] && !wl_missing)
    set_err(err, err_sz, "%s", e1);
  else if (e2[0] && !x_missing)
    set_err(err, err_sz, "%s", e2);
  else if (wl_missing && x_missing)
    set_err(err, err_sz,
            "reading the clipboard needs wl-clipboard or xclip");
  else if (e1[0])
    set_err(err, err_sz, "%s", e1);
  else if (e2[0])
    set_err(err, err_sz, "%s", e2);
  else
    set_err(err, err_sz,
            "reading the clipboard needs wl-clipboard or xclip");
  return -1;
#else
  const char *wl = getenv("WAYLAND_DISPLAY");
  if (wl && *wl)
    return clip_read("wl-paste --type text/plain --no-newline 2>/dev/null",
                     "wl-clipboard (wl-paste)", data, n, err, err_sz);
  const char *x = getenv("DISPLAY");
  if (x && *x)
    return clip_read("xclip -selection clipboard -o 2>/dev/null", "xclip",
                     data, n, err, err_sz);
  set_err(err, err_sz, "no clipboard here (no Wayland or X11 display)");
  return -1;
#endif
}

int cst_clipboard_set_text(const char *text, size_t n, char *err,
                           size_t err_sz) {
  if (!text)
    return -1;
  if (n > CST_CLIPBOARD_TEXT_MAX) {
    set_err(err, err_sz, "text is too large for the clipboard");
    return -1;
  }
  const char *fmt = NULL, *tool = NULL;
#ifdef __APPLE__
  fmt = "pbcopy < '%s'";
  tool = "pbcopy";
#else
  if (getenv("WAYLAND_DISPLAY")) {
    fmt = "wl-copy < '%s'";
    tool = "wl-clipboard (wl-copy)";
  } else if (getenv("DISPLAY")) {
    fmt = "xclip -selection clipboard -i < '%s'";
    tool = "xclip";
  }
#endif
  if (!fmt) {
    set_err(err, err_sz, "no clipboard here (no Wayland or X11 display)");
    return -1;
  }
  char tmp[OS_PATH_MAX];
  int fd = os_mkstemp(tmp, sizeof(tmp), "cst-clip");
  if (fd < 0) {
    set_err(err, err_sz, "could not create a temporary file");
    return -1;
  }
  FILE *fp = fdopen(fd, "wb");
  int ok = fp && fwrite(text, 1, n, fp) == n && fclose(fp) == 0;
  if (!ok) {
    if (fp)
      fclose(fp);
    remove(tmp);
    set_err(err, err_sz, "could not write the text");
    return -1;
  }
  char cmd[OS_PATH_MAX + 64];
  snprintf(cmd, sizeof(cmd), fmt, tmp);
  os_run_result_t r;
  memset(&r, 0, sizeof(r));
  int rc = os_run_shell_c(NULL, cmd, 4096, &r);
  int code = r.exit_code;
  os_run_result_free(&r);
  remove(tmp);
  if (rc != 0 || code != 0) {
    char msg[96];
    snprintf(msg, sizeof(msg), "writing the clipboard needs %s", tool);
    set_err(err, err_sz, msg);
    return -1;
  }
  return 0;
}

#endif

static int hexval(int c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  return -1;
}

/* file://[host]/path -> /path, percent-decoded; 0 on success. */
static int from_file_uri(char *s) {
  const char *p = s + 7;
  const char *slash = strchr(p, '/');
  if (!slash)
    return -1;
  if (slash != p && !(slash - p == 9 && strncmp(p, "localhost", 9) == 0))
    return -1;
  char *o = s;
  for (const char *q = slash; *q; q++) {
    if (*q == '%' && hexval(q[1]) >= 0 && hexval(q[2]) >= 0) {
      *o++ = (char)(hexval(q[1]) * 16 + hexval(q[2]));
      q += 2;
    } else {
      *o++ = *q;
    }
  }
  *o = 0;
#ifdef _WIN32
  if (s[0] == '/' && isalpha((unsigned char)s[1]) && s[2] == ':')
    memmove(s, s + 1, strlen(s));
#endif
  return s[0] ? 0 : -1;
}

static int is_space(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

int cst_paste_paths(const char *text, size_t len,
                    char out[][CST_PASTE_PATH_MAX], int max) {
  int n = 0;
  size_t i = 0;
  while (i < len) {
    while (i < len && is_space(text[i]))
      i++;
    if (i >= len)
      break;
    if (n >= max)
      return -1;
    char *tok = out[n];
    size_t k = 0;
    char q = 0;
    while (i < len) {
      char c = text[i];
      if (!c)
        return -1;
      if (q) {
        if (c == q) {
          q = 0;
          i++;
          continue;
        }
      } else {
        if (c == '\'' || c == '"') {
          q = c;
          i++;
          continue;
        }
        if (is_space(c))
          break;
#ifndef _WIN32
        if (c == '\\' && i + 1 < len)
          c = text[++i];
#endif
      }
      if (k + 1 >= CST_PASTE_PATH_MAX)
        return -1;
      tok[k++] = c;
      i++;
    }
    if (q || !k)
      return -1;
    tok[k] = 0;
    if (strncmp(tok, "file://", 7) == 0 && from_file_uri(tok) != 0)
      return -1;
    n++;
  }
  return n > 0 ? n : -1;
}
