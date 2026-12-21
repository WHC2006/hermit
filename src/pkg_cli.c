/* Desktop CLI entry for `.hmpk` packages: `hermit package ...` / `pkg`. */
#include "cJSON.h"
#include "cst_modes.h"
#include "cst_pkg.h"
#include "cst_version.h"

#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#else
#include <io.h>
#define isatty _isatty
#define fileno _fileno
#endif

static void pkg_usage(FILE *out) {
  fprintf(out,
          "Usage: hermit package <command> [options]\n"
          "  inspect <file|url> [--json]            validate and print manifest\n"
          "  validate <file|url>                    validate and print sha256\n"
          "  install <file|url> [--sha256 HEX] [--yes]\n"
          "                                         confirm and install a package\n"
          "  update <id|file|url> [--sha256 HEX] [--yes]\n"
          "  list                                   list installed packages\n"
          "  enable <id> | disable <id>             enable or disable a package\n"
          "  remove <id> [--purge]                  uninstall a package\n"
          "  reload                                 reload enabled packages\n"
          "  modes                                  list builtin and package modes\n"
          "  run [<id>] <command> [args...]          run a package command\n"
          "  build <dir> -o <out.hmpk>              package a directory\n");
}

static int is_url(const char *s) {
  return s && (strncmp(s, "https://", 8) == 0 || strncmp(s, "http://", 7) == 0);
}

typedef struct {
  unsigned char *buf;
  size_t len;
  int too_big;
} dl_t;

static size_t dl_write(char *ptr, size_t size, size_t nmemb, void *ud) {
  dl_t *d = ud;
  size_t n = size * nmemb;
  if (d->len + n > CST_PKG_MAX_BYTES) {
    d->too_big = 1;
    return 0;
  }
  unsigned char *nb = realloc(d->buf, d->len + n);
  if (!nb)
    return 0;
  d->buf = nb;
  memcpy(d->buf + d->len, ptr, n);
  d->len += n;
  return n;
}

static int fetch(const char *src, unsigned char **out, size_t *out_len,
                 char *err, size_t err_sz) {
  *out = NULL;
  *out_len = 0;
  if (!is_url(src)) {
    FILE *f = fopen(src, "rb");
    if (!f) {
      snprintf(err, err_sz, "cannot open %.200s", src);
      return -1;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
      fclose(f);
      snprintf(err, err_sz, "cannot read %.200s", src);
      return -1;
    }
    long n = ftell(f);
    rewind(f);
    if (n < 0 || (size_t)n > CST_PKG_MAX_BYTES) {
      fclose(f);
      snprintf(err, err_sz, "package too large");
      return -1;
    }
    unsigned char *b = malloc((size_t)n + 1);
    if (!b) {
      fclose(f);
      snprintf(err, err_sz, "out of memory");
      return -1;
    }
    size_t got = fread(b, 1, (size_t)n, f);
    fclose(f);
    if (got != (size_t)n) {
      free(b);
      snprintf(err, err_sz, "cannot read %.200s", src);
      return -1;
    }
    *out = b;
    *out_len = got;
    return 0;
  }
  CURL *curl = curl_easy_init();
  if (!curl) {
    snprintf(err, err_sz, "curl init failed");
    return -1;
  }
  dl_t d = {0};
  char ua[64];
  snprintf(ua, sizeof(ua), "hermit/%s", CST_VERSION);
  curl_easy_setopt(curl, CURLOPT_URL, src);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, ua);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
  curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, dl_write);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &d);
  CURLcode rc = curl_easy_perform(curl);
  long code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
  curl_easy_cleanup(curl);
  if (rc != CURLE_OK || (code && (code < 200 || code >= 300)) || d.too_big) {
    free(d.buf);
    snprintf(err, err_sz, "%s",
             d.too_big ? "package too large" : "download failed");
    return -1;
  }
  *out = d.buf;
  *out_len = d.len;
  return 0;
}

static void print_json_pretty(const char *json) {
  cJSON *o = cJSON_Parse(json);
  if (!o) {
    printf("%s\n", json);
    return;
  }
  char *p = cJSON_Print(o);
  if (p)
    printf("%s\n", p);
  free(p);
  cJSON_Delete(o);
}

int cst_pkg_cli_main(int argc, char **argv) {
  if (argc < 1) {
    pkg_usage(stderr);
    return 2;
  }
  const char *cmd = argv[0];
  char err[CST_PKG_ERR_LEN] = "";
  if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0 ||
      strcmp(cmd, "help") == 0) {
    pkg_usage(stdout);
    return 0;
  }
  if (strcmp(cmd, "list") == 0) {
    cst_pkg_info_t v[CST_PKG_MAX];
    int n = cst_pkg_list(v, CST_PKG_MAX);
    if (n == 0) {
      printf("No packages installed.\n");
      return 0;
    }
    for (int i = 0; i < n; i++)
      printf("%-5s %-28s %-10s %s\n", v[i].enabled ? "on" : "off", v[i].id,
             v[i].version, v[i].name);
    return 0;
  }
  if (strcmp(cmd, "inspect") == 0 || strcmp(cmd, "validate") == 0) {
    if (argc < 2) {
      fprintf(stderr, "package %s: missing file or URL\n", cmd);
      return 2;
    }
    unsigned char *data = NULL;
    size_t len = 0;
    if (fetch(argv[1], &data, &len, err, sizeof(err)) != 0) {
      fprintf(stderr, "package %s: %s\n", cmd, err);
      return 1;
    }
    char sha[65] = "";
    if (strcmp(cmd, "inspect") == 0) {
      char *js = cst_pkg_inspect_json(data, len, err, sizeof(err));
      free(data);
      if (!js) {
        fprintf(stderr, "package inspect: %s\n", err);
        return 1;
      }
      print_json_pretty(js);
      free(js);
    } else {
      int rc = cst_pkg_validate(data, len, sha, err, sizeof(err));
      free(data);
      if (rc != 0) {
        fprintf(stderr, "package validate: %s\n", err);
        return 1;
      }
      printf("ok sha256=%s\n", sha);
    }
    return 0;
  }
  if (strcmp(cmd, "install") == 0 || strcmp(cmd, "update") == 0) {
    if (argc < 2) {
      fprintf(stderr, "package %s: missing file or URL\n", cmd);
      return 2;
    }
    const char *src = argv[1];
    const char *sha = NULL;
    int yes = 0;
    for (int i = 2; i < argc; i++) {
      if (strcmp(argv[i], "--yes") == 0 || strcmp(argv[i], "-y") == 0)
        yes = 1;
      else if (strcmp(argv[i], "--sha256") == 0 && i + 1 < argc)
        sha = argv[++i];
    }
    unsigned char *data = NULL;
    size_t len = 0;
    if (fetch(src, &data, &len, err, sizeof(err)) != 0) {
      fprintf(stderr, "package %s: %s\n", cmd, err);
      return 1;
    }
    char *js = cst_pkg_inspect_json(data, len, err, sizeof(err));
    if (!js) {
      free(data);
      fprintf(stderr, "package %s: %s\n", cmd, err);
      return 1;
    }
    if (!yes) {
      printf("Package preview:\n");
      print_json_pretty(js);
      free(js);
      if (!isatty(0)) {
        free(data);
        fprintf(stderr, "confirmation required: pass --yes with --sha256\n");
        return 1;
      }
      printf("Install this package? [y/N] ");
      fflush(stdout);
      char ans[16] = "";
      if (!fgets(ans, sizeof(ans), stdin) || (ans[0] != 'y' && ans[0] != 'Y')) {
        free(data);
        printf("cancelled\n");
        return 1;
      }
    } else {
      free(js);
    }
    int rc = cst_pkg_install_bytes(data, len, src, sha, 1, err, sizeof(err));
    free(data);
    if (rc != 0) {
      fprintf(stderr, "package %s: %s\n", cmd, err);
      return 1;
    }
    printf("installed %s\n", src);
    return 0;
  }
  if (strcmp(cmd, "enable") == 0 || strcmp(cmd, "disable") == 0) {
    if (argc < 2) {
      fprintf(stderr, "package %s: missing package id\n", cmd);
      return 2;
    }
    if (cst_pkg_enable(argv[1], strcmp(cmd, "enable") == 0, err,
                       sizeof(err)) != 0) {
      fprintf(stderr, "package %s: %s\n", cmd, err);
      return 1;
    }
    printf("%s %s\n", cmd, argv[1]);
    return 0;
  }
  if (strcmp(cmd, "remove") == 0) {
    if (argc < 2) {
      fprintf(stderr, "package remove: missing package id\n");
      return 2;
    }
    int purge = 0;
    for (int i = 2; i < argc; i++)
      if (strcmp(argv[i], "--purge") == 0)
        purge = 1;
    if (cst_pkg_remove(argv[1], purge, err, sizeof(err)) != 0) {
      fprintf(stderr, "package remove: %s\n", err);
      return 1;
    }
    printf("removed %s\n", argv[1]);
    return 0;
  }
  if (strcmp(cmd, "reload") == 0) {
    cst_pkg_reload();
    printf("reloaded\n");
    return 0;
  }
  if (strcmp(cmd, "modes") == 0) {
    cst_pkg_reload();
    int n = cst_modes_count();
    for (int i = 0; i < n; i++) {
      const cst_mode_info_t *m = cst_modes_at(i);
      if (!m)
        continue;
      printf("%s %-14s %-12s %s\n", m->builtin ? "builtin" : "package",
             m->id, m->source[0] ? m->source : "-",
             m->desc[0] ? m->desc : "");
    }
    return 0;
  }
  if (strcmp(cmd, "run") == 0) {
    if (argc < 2) {
      fprintf(stderr, "usage: hermit package run [<id>] <command> [args...]\n");
      return 2;
    }
    cst_pkg_reload();
    const char *pkg_id = NULL;
    int name_i = 1;
    cst_pkg_info_t v[CST_PKG_MAX];
    int n = cst_pkg_list(v, CST_PKG_MAX);
    for (int i = 0; i < n; i++) {
      if (strcmp(v[i].id, argv[1]) == 0 && argc >= 3) {
        pkg_id = argv[1];
        name_i = 2;
        break;
      }
    }
    char *out = NULL;
    if (cst_pkg_run_command(pkg_id, argv[name_i], argc - name_i - 1,
                            argv + name_i + 1, &out, err, sizeof(err)) != 0) {
      fprintf(stderr, "package run: %s\n", err);
      return 1;
    }
    if (out)
      printf("%s%s", out, out[0] && out[strlen(out) - 1] == '\n' ? "" : "\n");
    free(out);
    return 0;
  }
  if (strcmp(cmd, "build") == 0) {
    if (argc < 4) {
      fprintf(stderr, "usage: hermit package build <dir> -o <out.hmpk>\n");
      return 2;
    }
    const char *dir = argv[1], *out = NULL;
    for (int i = 2; i < argc; i++)
      if ((strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--output") == 0) &&
          i + 1 < argc)
        out = argv[++i];
    if (!out) {
      fprintf(stderr, "package build: missing -o <out.hmpk>\n");
      return 2;
    }
    if (cst_pkg_build_dir(dir, out, err, sizeof(err)) != 0) {
      fprintf(stderr, "package build: %s\n", err);
      return 1;
    }
    printf("wrote %s\n", out);
    return 0;
  }
  fprintf(stderr, "package: unknown command '%s'\n", cmd);
  pkg_usage(stderr);
  return 2;
}
