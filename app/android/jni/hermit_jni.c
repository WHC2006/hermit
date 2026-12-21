/* JNI bridge: the engine as a normal Android library, no child process and
 * no loopback HTTP.
 *
 * The shell (app/android/.../MainActivity.java) loads libhermit.so, creates
 * an agent once, and talks to it through two calls:
 *
 *   nativeRequest(method, path, body) -> JSON {status, ctype, body}
 *   nativePoll(cursor)                -> SSE frames, "" when idle
 *
 * cst_webui_request() runs the very same cst-webui/1 handlers the HTTP
 * server would, against a connection that is a struct in memory, so the
 * page and the engine are one process. That removes the two fragile parts
 * of the earlier shell: a subprocess that could die before printing its
 * port, and cleartext traffic over 127.0.0.1.
 *
 * Everything here is a thin translation layer; the knowledge stays in C and
 * in web/, which is what the desktop already uses. */

#include <jni.h>
#include <stdlib.h>
#include <string.h>

#include "cst_agent.h"
#include "cst_ext.h"
#include "cst_forge.h"
#include "cst_http.h"
#include "cst_webui.h"

/* One process, one engine: the Activity is singleInstance and the session is
 * a singleton on the C side too. */
static cst_agent_t *g_agent;
static cst_webui_ctx_t *g_web;
static char g_workspace[1024];
static unsigned long long g_cursor;

/* ── the forge's two platform holes ───────────────────────────────────
 *
 * Forging is pure C. *Finding* the shell template and *installing* the
 * result are not: a desktop probe stats dist/ and a desktop install spawns
 * adb, and neither exists inside an APK. So the host hands both in before
 * the engine starts (Engine.start -> nativeForgeSetup).
 *
 * The installer is a global ref to a ForgeInstall instance; its method is
 * called from whatever thread the HTTP handler runs on, so the JNIEnv comes
 * from the VM instead of being assumed. */
static JavaVM *g_vm;
static jobject g_installer_obj; /* a global ref to ForgeInstall */
static jmethodID g_installer_mid;

static void throw_illegal(JNIEnv *env, const char *msg) {
  jclass cls = (*env)->FindClass(env, "java/lang/IllegalStateException");
  if (cls)
    (*env)->ThrowNew(env, cls, msg ? msg : "hermit: engine error");
}

/* Copy a Java string into malloc'd UTF-8; NULL for NULL. */
static char *jstr_dup(JNIEnv *env, jstring s) {
  if (!s)
    return NULL;
  const char *p = (*env)->GetStringUTFChars(env, s, NULL);
  if (!p)
    return NULL;
  char *dup = strdup(p);
  (*env)->ReleaseStringUTFChars(env, s, p);
  return dup;
}

/** The host's install path, called by cst_forge_cli_install() in place of
 *  adb. 0 when the platform installer was started. */
static int host_install(const char *apk, const char *serial, void *ud) {
  (void)serial; /* the platform installer has no notion of a device */
  (void)ud;
  if (!g_vm || !g_installer_obj || !g_installer_mid)
    return -1;
  JNIEnv *env = NULL;
  int attached = 0;
  jint st = (*g_vm)->GetEnv(g_vm, (void **)&env, JNI_VERSION_1_6);
  if (st == JNI_EDETACHED) {
    if ((*g_vm)->AttachCurrentThread(g_vm, &env, NULL) != JNI_OK)
      return -1;
    attached = 1;
  } else if (st != JNI_OK) {
    return -1;
  }
  int rc = -1;
  jstring jpath = (*env)->NewStringUTF(env, apk);
  if (jpath) {
    rc = (*env)->CallIntMethod(env, g_installer_obj, g_installer_mid, jpath);
    (*env)->DeleteLocalRef(env, jpath);
    if ((*env)->ExceptionCheck(env)) {
      (*env)->ExceptionDescribe(env);
      (*env)->ExceptionClear(env);
      rc = -1;
    }
  }
  if (attached)
    (*g_vm)->DetachCurrentThread(g_vm);
  return rc == 0 ? 0 : -1;
}

/* JSON-escape into a cst_buf-free string; returns malloc'd. */
static char *json_quote(const char *s, size_t n) {
  /* worst case every byte becomes \u00XX */
  char *out = malloc(n * 6 + 3);
  if (!out)
    return NULL;
  size_t o = 0;
  out[o++] = '"';
  for (size_t i = 0; i < n; i++) {
    unsigned char ch = (unsigned char)s[i];
    switch (ch) {
    case '"': out[o++] = '\\'; out[o++] = '"'; break;
    case '\\': out[o++] = '\\'; out[o++] = '\\'; break;
    case '\n': out[o++] = '\\'; out[o++] = 'n'; break;
    case '\r': out[o++] = '\\'; out[o++] = 'r'; break;
    case '\t': out[o++] = '\\'; out[o++] = 't'; break;
    default:
      if (ch < 0x20) {
        o += (size_t)snprintf(out + o, 7, "\\u%04x", ch);
      } else {
        out[o++] = (char)ch; /* UTF-8 passes through */
      }
    }
  }
  out[o++] = '"';
  out[o] = 0;
  return out;
}

/* Base64 decode for image uploads: the bridge carries text, so web/api.js
 * sends {b64:"..."} where the browser would send raw bytes. */
static int b64val(int ch) {
  if (ch >= 'A' && ch <= 'Z') return ch - 'A';
  if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
  if (ch >= '0' && ch <= '9') return ch - '0' + 52;
  if (ch == '+' || ch == '-') return 62;
  if (ch == '/' || ch == '_') return 63;
  return -1;
}

/* malloc'd bytes, NULL when the input is not base64. */
static unsigned char *b64decode(const char *s, size_t n, size_t *out_len) {
  unsigned char *out = malloc(n / 4 * 3 + 4);
  if (!out)
    return NULL;
  size_t o = 0;
  int acc = 0, bits = 0;
  for (size_t i = 0; i < n; i++) {
    if (s[i] == '=' || s[i] == '\n' || s[i] == '\r' || s[i] == ' ')
      continue;
    int v = b64val((unsigned char)s[i]);
    if (v < 0) {
      free(out);
      return NULL;
    }
    acc = (acc << 6) | v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out[o++] = (unsigned char)((acc >> bits) & 0xff);
    }
  }
  *out_len = o;
  return out;
}

/* {"b64":"..."} -> the decoded bytes; NULL when it is not that shape. */
static char *unwrap_b64(const char *body, size_t *out_len) {
  const char *p = strstr(body, "\"b64\"");
  if (!p)
    return NULL;
  p = strchr(p, ':');
  if (!p)
    return NULL;
  p++;
  while (*p == ' ' || *p == '\t')
    p++;
  if (*p != '"')
    return NULL;
  p++;
  const char *end = strchr(p, '"');
  if (!end)
    return NULL;
  return (char *)b64decode(p, (size_t)(end - p), out_len);
}

/* Build the {status, ctype, body} reply the Java side parses as JSON. */
static jstring reply_json(JNIEnv *env, int status, const char *ctype,
                          const char *body, size_t len) {
  char *qctype = json_quote(ctype ? ctype : "", ctype ? strlen(ctype) : 0);
  char *qbody = json_quote(body ? body : "", len);
  if (!qctype || !qbody) {
    free(qctype);
    free(qbody);
    return NULL;
  }
  size_t cap = strlen(qctype) + len * 6 + 128;
  char *out = malloc(cap);
  if (!out) {
    free(qctype);
    free(qbody);
    return NULL;
  }
  snprintf(out, cap, "{\"status\":%d,\"ctype\":%s,\"body\":%s}", status,
           qctype, qbody);
  free(qctype);
  free(qbody);
  jstring result = (*env)->NewStringUTF(env, out);
  free(out);
  return result;
}

JNIEXPORT void JNICALL
Java_xyz_whcself_hermit_Engine_nativeForgeSetup(JNIEnv *env, jclass cls,
                                                jstring shell,
                                                jobject installer) {
  (void)cls;
  (*env)->GetJavaVM(env, &g_vm);

  char *path = jstr_dup(env, shell);
  if (path && path[0]) {
    /* The env var is how the C probe finds a template that is not beside
     * the binary. Setting it here means every later caller — /api/forge,
     * the forge_app tool, the TUI command — sees the same template. */
    setenv("HERMIT_FORGE_SHELL", path, 1);
  }
  free(path);

  if (g_installer_obj) {
    (*env)->DeleteGlobalRef(env, g_installer_obj);
    g_installer_obj = NULL;
  }
  g_installer_mid = NULL;
  if (!installer)
    return;
  jclass k = (*env)->GetObjectClass(env, installer);
  if (!k)
    return;
  g_installer_mid = (*env)->GetMethodID(env, k, "install", "(Ljava/lang/String;)I");
  (*env)->DeleteLocalRef(env, k);
  if (!g_installer_mid) {
    /* A wrong signature is a build error, not a runtime one. Clearing it
     * here leaves the engine on adb, which at least fails loudly. */
    (*env)->ExceptionClear(env);
    return;
  }
  g_installer_obj = (*env)->NewGlobalRef(env, installer);
  cst_forge_set_installer(host_install, NULL);
}

JNIEXPORT jboolean JNICALL
Java_xyz_whcself_hermit_Engine_nativeStart(JNIEnv *env, jclass cls,
                                           jstring workspace, jstring home,
                                           jstring tmp) {
  (void)cls;
  char *ws = jstr_dup(env, workspace);
  char *hm = jstr_dup(env, home);
  char *tp = jstr_dup(env, tmp);
  if (!ws) {
    free(hm);
    free(tp);
    throw_illegal(env, "no workspace");
    return JNI_FALSE;
  }
  snprintf(g_workspace, sizeof(g_workspace), "%s", ws);
  /* libcurl looks for the CA bundle through the environment; Android keeps
   * it in /system/etc/security/cacerts. os_compat already points curl there,
   * but HOME must be writable for the config dir and the model cache. */
  if (hm && hm[0])
    setenv("HOME", hm, 1);
  if (tp && tp[0])
    setenv("TMPDIR", tp, 1);
  free(hm);
  free(tp);

  cst_agent_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  snprintf(cfg.workspace_root, sizeof(cfg.workspace_root), "%s", g_workspace);
  snprintf(cfg.mode, sizeof(cfg.mode), "coding");
  cfg.max_steps = CST_DEFAULT_MAX_STEPS;

  /* Ask the C side for the defaults the CLI would compute: provider, model,
   * api_base, effort all come from settings.json + providers.toml, so the
   * phone behaves exactly like the desktop for the same account. */
  cst_agent_config_defaults(&cfg);
  /* Load installed `.hmpk` packages/modes and legacy extensions before the
   * agent is created so package tools/hooks/modes are available at startup. */
  cst_extensions_load(&cfg, NULL, 0);

  g_agent = cst_agent_create(&cfg);
  free(ws);
  if (!g_agent) {
    throw_illegal(env, "cannot create the engine (workspace?)");
    return JNI_FALSE;
  }
  cst_webui_opts_t o;
  memset(&o, 0, sizeof(o));
  char err[256] = "";
  g_web = cst_webui_open(g_agent, &o, err, sizeof(err));
  if (!g_web) {
    cst_agent_destroy(g_agent);
    g_agent = NULL;
    throw_illegal(env, err[0] ? err : "cannot open the webui session");
    return JNI_FALSE;
  }
  g_cursor = 0;
  return JNI_TRUE;
}

JNIEXPORT void JNICALL
Java_xyz_whcself_hermit_Engine_nativeStop(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  if (g_web) {
    cst_webui_close(g_web);
    g_web = NULL;
  }
  if (g_agent) {
    cst_agent_destroy(g_agent);
    g_agent = NULL;
  }
  g_cursor = 0;
}

JNIEXPORT jstring JNICALL
Java_xyz_whcself_hermit_Engine_nativeRequest(JNIEnv *env, jclass cls,
                                             jstring method, jstring path,
                                             jstring body) {
  (void)cls;
  if (!g_web) {
    throw_illegal(env, "engine is not running");
    return NULL;
  }
  char *m = jstr_dup(env, method);
  char *p = jstr_dup(env, path);
  char *b = jstr_dup(env, body);
  if (!m || !p) {
    free(m);
    free(p);
    free(b);
    throw_illegal(env, "bad request");
    return NULL;
  }
  cst_http_reqin_t in;
  memset(&in, 0, sizeof(in));
  in.method = m;
  in.path = p;
  in.body = b ? b : "";
  in.body_len = b ? strlen(b) : 0;
  /* No host header: an in-process caller is already inside the process, so
   * the loopback/DNS-rebinding checks in wui_auth() do not apply. */

  /* An image upload arrives as {"b64":"..."}: hand the handler the raw
   * bytes the browser would have posted. */
  char *img = NULL;
  size_t img_len = 0;
  if (b && strncmp(m, "POST", 4) == 0 && strstr(p, "/api/attach") &&
      (img = unwrap_b64(b, &img_len)) != NULL) {
    in.body = img;
    in.body_len = img_len;
  }

  cst_http_resp_t resp;
  int rc = cst_webui_request(g_web, &in, &resp);
  jstring out;
  if (rc == 0) {
    out = reply_json(env, resp.status, resp.ctype, resp.body, resp.body_len);
    cst_webui_response_free(&resp);
  } else {
    /* the route exists but is streaming (or the engine is gone) */
    out = reply_json(env, 404, "application/json", "{\"error\":\"not found\"}",
                     24);
  }
  free(img);
  free(m);
  free(p);
  free(b);
  if (!out)
    throw_illegal(env, "out of memory");
  return out;
}

/* SSE frames since cursor, as one string ("" when idle). */
JNIEXPORT jstring JNICALL
Java_xyz_whcself_hermit_Engine_nativePoll(JNIEnv *env, jclass cls) {
  (void)cls;
  if (!g_web)
    return (*env)->NewStringUTF(env, "");
  size_t cap = 1024 * 1024;
  char *buf = malloc(cap);
  if (!buf)
    return (*env)->NewStringUTF(env, "");
  size_t n = cst_webui_poll(g_web, &g_cursor, buf, cap);
  jstring out = n ? (*env)->NewStringUTF(env, buf) : (*env)->NewStringUTF(env, "");
  free(buf);
  return out;
}

JNIEXPORT jint JNICALL
Java_xyz_whcself_hermit_Engine_nativeBusy(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  return g_web ? cst_webui_busy(g_web) : 0;
}

JNIEXPORT void JNICALL
Java_xyz_whcself_hermit_Engine_nativeCancel(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  if (g_web)
    cst_webui_cancel(g_web);
}

/* Bare id of the open session — the FGS notification deep-link target. */
JNIEXPORT jstring JNICALL
Java_xyz_whcself_hermit_Engine_nativeSessionId(JNIEnv *env, jclass cls) {
  (void)cls;
  char id[128];
  id[0] = 0;
  if (g_agent)
    cst_agent_session_id(g_agent, id, sizeof(id));
  return (*env)->NewStringUTF(env, id);
}

/* Switch the open transcript; 1 when the id is open (or already was). */
JNIEXPORT jint JNICALL
Java_xyz_whcself_hermit_Engine_nativeSwitchSession(JNIEnv *env, jclass cls,
                                                   jstring jid) {
  (void)cls;
  if (!g_agent || !jid)
    return 0;
  const char *id = (*env)->GetStringUTFChars(env, jid, NULL);
  if (!id)
    return 0;
  int rc = cst_agent_switch_session(g_agent, id);
  (*env)->ReleaseStringUTFChars(env, jid, id);
  return rc == 0 ? 1 : 0;
}
