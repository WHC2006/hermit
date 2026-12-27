#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "cst_agent.h"
#include "os_compat.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <termios.h>
#include <unistd.h>
#endif

/* Config dir via os_compat: $XDG_CONFIG_HOME/cst-agent (~/.config/cst-agent)
 * or %APPDATA%\cst-agent */

static int credentials_path(char *out, size_t n) {
  char dir[OS_PATH_MAX];
  if (os_config_dir(dir, sizeof(dir)) != 0)
    return -1;
  return os_path_join(out, n, dir, "credentials");
}

static void chomp(char *s) {
  size_t len = strlen(s);
  while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' ||
                     s[len - 1] == ' ' || s[len - 1] == '\t'))
    s[--len] = 0;
}

static int same_base(const char *a, const char *b) {
  size_t la = strlen(a), lb = strlen(b);
  while (la > 0 && a[la - 1] == '/')
    la--;
  while (lb > 0 && b[lb - 1] == '/')
    lb--;
  return la == lb && strncmp(a, b, la) == 0;
}

int cst_creds_load(const char *provider, char *out, size_t out_sz) {
  if (!provider || !provider[0] || !out || out_sz < 2)
    return -1;
  out[0] = 0;
  char path[OS_PATH_MAX];
  if (credentials_path(path, sizeof(path)) != 0)
    return -1;
  FILE *fp = fopen(path, "rb");
  if (!fp)
    return -1;
  char want[64];
  snprintf(want, sizeof(want), "%s.api_key=", provider);
  size_t wl = strlen(want);
  /* Old single-key files ("api_key=" + "api_base=") belong to the provider
   * whose base URL matches; without a base they were MiniMax keys. */
  char legacy_key[1024] = "", legacy_base[1024] = "";
  char line[1024];
  int found = 0;
  while (fgets(line, sizeof(line), fp)) {
    chomp(line);
    if (strncmp(line, want, wl) == 0 && line[wl]) {
      snprintf(out, out_sz, "%s", line + wl);
      found = 1;
      break;
    }
    if (strncmp(line, "api_key=", 8) == 0)
      snprintf(legacy_key, sizeof(legacy_key), "%s", line + 8);
    else if (strncmp(line, "api_base=", 9) == 0)
      snprintf(legacy_base, sizeof(legacy_base), "%s", line + 9);
  }
  fclose(fp);
  if (found)
    return 0;
  if (legacy_key[0]) {
    const cst_provider_t *p = cst_provider_find(provider);
    int match = p && (legacy_base[0] ? same_base(legacy_base, p->api_base)
                                     : strcmp(provider, "minimax") == 0);
    if (match && strlen(legacy_key) < out_sz) {
      snprintf(out, out_sz, "%s", legacy_key);
      return 0;
    }
  }
  return -1;
}

int cst_creds_save(const char *provider, const char *key) {
  if (!provider || !provider[0] || !key || !key[0] || strchr(key, '\n'))
    return -1;
  char dir[OS_PATH_MAX], path[OS_PATH_MAX], tmp[OS_PATH_MAX + 8];
  if (os_config_dir(dir, sizeof(dir)) != 0 || os_mkdir_p(dir, 0700) != 0 ||
      credentials_path(path, sizeof(path)) != 0)
    return -1;
  if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
    return -1;

  char want[64];
  snprintf(want, sizeof(want), "%s.api_key=", provider);
  size_t wl = strlen(want);

#ifdef _WIN32
  FILE *out = fopen(tmp, "wb");
  if (out)
    (void)os_chmod_private(tmp); /* label before the key is written */
#else
  /* never exists world-readable, even briefly */
  int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  FILE *out = fd >= 0 ? fdopen(fd, "w") : NULL;
  if (!out && fd >= 0)
    close(fd);
#endif
  if (!out)
    return -1;
  FILE *in = fopen(path, "rb");
  if (in) {
    char line[1024];
    while (fgets(line, sizeof(line), in)) {
      if (strncmp(line, want, wl) != 0)
        fputs(line, out);
    }
    fclose(in);
  }
  fprintf(out, "%s%s\n", want, key);
  if (fclose(out) != 0) {
    remove(tmp);
    return -1;
  }
  if (os_rename_replace(tmp, path) != 0) {
    remove(tmp);
    return -1;
  }
  (void)os_chmod_private(path);
  return 0;
}

/* A provider is sometimes known by a second, older key variable. Gemini keys
 * are handed out by AI Studio as GEMINI_API_KEY, but GOOGLE_API_KEY is what a
 * Google Cloud shell already exports, so accept it as the same secret. */
static const char *key_env_alias(const char *provider) {
  if (provider && strcmp(provider, "gemini") == 0)
    return "GOOGLE_API_KEY";
  return NULL;
}

/* Non-interactive shells and desktop launchers never source ~/.bashrc (and
 * many .bashrc files return early for non-interactive shells anyway), so a
 * key exported there — e.g. WorkBuddy's exported WORKBUDDY_KEY — is missing
 * from getenv(). Read a simple `export KEY=...` assignment from ~/.bashrc as
 * a last-resort fallback without executing shell code. */
static int key_from_bashrc(const char *key_env, char *out, size_t out_sz) {
#ifdef _WIN32
  (void)key_env;
  (void)out;
  (void)out_sz;
  return -1;
#else
  const char *home = getenv("HOME");
  if (!home || !home[0] || !key_env || !key_env[0])
    return -1;
  char path[OS_PATH_MAX];
  if (snprintf(path, sizeof(path), "%s/.bashrc", home) >= (int)sizeof(path))
    return -1;
  FILE *fp = fopen(path, "rb");
  if (!fp)
    return -1;
  size_t kl = strlen(key_env);
  char line[2048];
  int found = 0;
  while (fgets(line, sizeof(line), fp)) {
    const char *p = line;
    while (*p == ' ' || *p == '\t')
      p++;
    if (*p == '#')
      continue;
    if (strncmp(p, "export", 6) == 0 && (p[6] == ' ' || p[6] == '\t')) {
      p += 6;
      while (*p == ' ' || *p == '\t')
        p++;
    }
    if (strncmp(p, key_env, kl) != 0)
      continue;
    const char *v = p + kl;
    while (*v == ' ' || *v == '\t')
      v++;
    if (*v != '=')
      continue;
    v++;
    while (*v == ' ' || *v == '\t')
      v++;
    char val[1024];
    size_t n = 0;
    if (*v == '"' || *v == '\'') {
      char q = *v++;
      while (*v && *v != q && *v != '\n' && n + 1 < sizeof(val))
        val[n++] = *v++;
      if (*v != q)
        continue; /* unterminated quote */
    } else {
      while (*v && *v != ' ' && *v != '\t' && *v != '\r' && *v != '\n' &&
             *v != '#' && *v != ';' && n + 1 < sizeof(val))
        val[n++] = *v++;
    }
    val[n] = 0;
    if (n > 0 && n < out_sz) {
      memcpy(out, val, n + 1);
      found = 1; /* keep scanning so the last assignment wins, like bash */
    }
  }
  fclose(fp);
  return found ? 0 : -1;
#endif
}

int cst_creds_resolve(const char *provider, char *out, size_t out_sz,
                      const char **from) {
  if (from)
    *from = NULL;
  if (cst_creds_load(provider, out, out_sz) == 0 && out[0]) {
    if (from)
      *from = "saved";
    return 0;
  }
  const cst_provider_t *p = cst_provider_find(provider);
  if (p && p->key_env && p->key_env[0]) {
    char alt[96];
    const char *env = NULL;
    /* HERMIT_<KEY_ENV> then bare KEY_ENV then CST_<KEY_ENV>. */
    if (snprintf(alt, sizeof(alt), "HERMIT_%s", p->key_env) < (int)sizeof(alt))
      env = getenv(alt);
    if ((!env || !env[0]))
      env = getenv(p->key_env);
    if ((!env || !env[0]) &&
        snprintf(alt, sizeof(alt), "CST_%s", p->key_env) < (int)sizeof(alt))
      env = getenv(alt);
    if (env && env[0]) {
      snprintf(out, out_sz, "%s", env);
      if (from)
        *from = p->key_env;
      return 0;
    }
    if (key_from_bashrc(p->key_env, out, out_sz) == 0) {
      if (from)
        *from = p->key_env;
      return 0;
    }
  }
  {
    const char *alias = key_env_alias(p ? p->name : provider);
    const char *env = alias ? getenv(alias) : NULL;
    if (env && env[0]) {
      snprintf(out, out_sz, "%s", env);
      if (from)
        *from = alias;
      return 0;
    }
  }
  out[0] = 0;
  return -1;
}

int cst_prompt_secret(const char *prompt, char *out, size_t out_sz) {
  if (!out || out_sz < 2)
    return -1;
  out[0] = 0;
  fprintf(stderr, "%s", prompt && prompt[0] ? prompt : "Secret: ");
  fflush(stderr);
#ifdef _WIN32
  HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
  DWORD old_mode = 0;
  int tty = GetConsoleMode(hin, &old_mode) != 0;
  if (tty)
    SetConsoleMode(hin, old_mode & ~(DWORD)ENABLE_ECHO_INPUT);
#else
  struct termios old, quiet;
  int tty = isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &old) == 0;
  if (tty) {
    quiet = old;
    quiet.c_lflag &= ~(tcflag_t)ECHO;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet);
  }
#endif
  char *got = fgets(out, (int)out_sz, stdin);
  if (tty) {
#ifdef _WIN32
    SetConsoleMode(hin, old_mode);
#else
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
#endif
    fputc('\n', stderr);
  }
  if (!got) {
    out[0] = 0;
    return -1;
  }
  chomp(out);
  return out[0] ? 0 : -1;
}

int cst_creds_prompt_console(const char *provider, char *out, size_t out_sz) {
  char prompt[128];
  snprintf(prompt, sizeof(prompt),
           "API key for %s (input hidden, saved to the config dir): ",
           provider ? provider : "?");
  return cst_prompt_secret(prompt, out, out_sz);
}
