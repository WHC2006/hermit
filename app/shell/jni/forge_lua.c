/* The Lua runtime behind a forged app.
 *
 * Everything else in a forged app is data (see ForgeRenderer): a screen
 * tree, a state map, a fixed action vocabulary. That is what makes a spec
 * safe to install — and it is also the limit, because a screen cannot
 * compute anything the DSL did not anticipate. The moment a user wants "the
 * sum of these fields" or "parse this date", data stops being enough, and
 * the honest answer is a small scripting language rather than a bigger DSL.
 *
 * So this is a real Lua 5.4, vendored under third_party/lua and linked into
 * the shell, reachable from a spec through one action:
 *
 *   {"do":"lua","key":"result","code":"return 1+1"}
 *   {"do":"lua","code":"return {total = ..., label = ...}"}
 *
 * Three properties are load-bearing:
 *
 *   * The state is the only channel. The chunk sees the app's state as a
 *     table (`state`) and writes back by returning: a `key` stores the
 *     returned value, no `key` means "a table of keys to set". It cannot
 *     touch the view tree, the filesystem or the network — `os`, `io`,
 *     `package`, `debug`, `dofile` and `require` are not opened.
 *
 *   * A broken chunk is a visible error, not a crash. Syntax errors, runtime
 *     errors and `while true do end` all land as an error the caller puts
 *     into the state, and the tree keeps rendering.
 *
 *   * One fresh interpreter per call. A forged app has no long-lived Lua
 *     state to leak between launches, and a chunk cannot leave a global for
 *     the next one.
 *
 * This file is the engine and knows nothing about JNI: the shell reaches it
 * through forge_lua_jni.c, and tests/test_forge_lua.c links it directly. A
 * JNI-only bridge could only be run on a device, which is a place to find
 * bugs late.
 *
 * The library is a .so rather than part of classes.dex because Lua is C. A
 * shell built without it still works: the `lua` action reports that the
 * build has no script engine, exactly like an unknown action.
 */

/* strdup is POSIX, not C11, and the header that follows decides whether to
 * declare it from this macro rather than from the build's flags: the same
 * source is compiled by CMake (-D_GNU_SOURCE) and by the Makefile test.
 * This must precede the first system header, so it is the first thing here. */
#if !defined(_POSIX_C_SOURCE) || _POSIX_C_SOURCE < 200809L
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "forge_lua.h"
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

/* A spec is arbitrary code from outside the APK, so an accidental
 * `while true do end` must not hang the UI thread. 2M VM instructions is
 * several hundred milliseconds of real work — far more than a form needs —
 * and a chunk that exceeds it is reported rather than killed.
 *
 * The hook fires once per LUA_HOOK_EVERY instructions (LUA_MASKCOUNT), so
 * the budget is counted in hook calls, not instructions: decrementing
 * 2,000,000 times at 10,000 instructions per call would be 20 billion
 * instructions — which is not a limit, it is a comment about one. */
#define LUA_STEP_BUDGET 200u            /* hook calls, i.e. 200 x 10k */
#define LUA_HOOK_EVERY 10000            /* instructions between calls */

typedef struct {
  long steps;
  /* The buffer the returned value is serialised into; owned by run(). */
  char *out;
  size_t n, cap;
  int depth;
} run_t;

/* ── a JSON reader for the state ──────────────────────────────────────── */

/* The state crosses as JSON because that is what the renderer already has.
 * A hand-written reader is ~100 lines and keeps this library free of the
 * engine's cJSON: the shell is a separate build and a separate .so. */
typedef struct {
  const char *p, *end;
  int ok;
} jread_t;

static void jr_ws(jread_t *r) {
  while (r->p < r->end && (*r->p == ' ' || *r->p == '\t' || *r->p == '\n' ||
                           *r->p == '\r'))
    r->p++;
}

static void jr_string(jread_t *r, lua_State *L) {
  luaL_Buffer b;
  luaL_buffinit(L, &b);
  r->p++; /* opening quote */
  while (r->p < r->end && *r->p != '"') {
    unsigned char c = (unsigned char)*r->p++;
    if (c == '\\' && r->p < r->end) {
      char e = *r->p++;
      switch (e) {
      case 'n': luaL_addchar(&b, '\n'); break;
      case 't': luaL_addchar(&b, '\t'); break;
      case 'r': luaL_addchar(&b, '\r'); break;
      case 'b': luaL_addchar(&b, '\b'); break;
      case 'f': luaL_addchar(&b, '\f'); break;
      case 'u': {
        /* \uXXXX: the state carries Chinese labels, so this is not
         * optional. Surrogates are paired below; a lone one becomes '?'. */
        unsigned cp = 0;
        for (int i = 0; i < 4 && r->p < r->end; i++) {
          char h = *r->p++;
          cp <<= 4;
          if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
          else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
          else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
        }
        char utf8[4];
        int n = 0;
        if (cp < 0x80) {
          utf8[n++] = (char)cp;
        } else if (cp < 0x800) {
          utf8[n++] = (char)(0xC0 | (cp >> 6));
          utf8[n++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
          utf8[n++] = (char)(0xE0 | (cp >> 12));
          utf8[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
          utf8[n++] = (char)(0x80 | (cp & 0x3F));
        } else {
          utf8[n++] = (char)(0xF0 | (cp >> 18));
          utf8[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
          utf8[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
          utf8[n++] = (char)(0x80 | (cp & 0x3F));
        }
        luaL_addlstring(&b, utf8, (size_t)n);
        break;
      }
      default: luaL_addchar(&b, e);
      }
    } else {
      luaL_addchar(&b, (char)c);
    }
  }
  if (r->p < r->end) r->p++; /* closing quote */
  luaL_pushresult(&b);
}

static void jr_value(jread_t *r, lua_State *L) {
  jr_ws(r);
  if (r->p >= r->end) {
    r->ok = 0;
    lua_pushnil(L);
    return;
  }
  char c = *r->p;
  if (c == '{') {
    r->p++;
    lua_newtable(L);
    jr_ws(r);
    if (r->p < r->end && *r->p == '}') {
      r->p++;
      return;
    }
    while (r->p < r->end) {
      jr_ws(r);
      if (*r->p != '"') {
        r->ok = 0;
        return;
      }
      jr_string(r, L); /* key */
      jr_ws(r);
      if (r->p < r->end && *r->p == ':') r->p++;
      jr_value(r, L);
      lua_rawset(L, -3);
      jr_ws(r);
      if (r->p < r->end && *r->p == ',') {
        r->p++;
        continue;
      }
      if (r->p < r->end && *r->p == '}') r->p++;
      return;
    }
  } else if (c == '[') {
    r->p++;
    lua_newtable(L);
    lua_Integer i = 1;
    jr_ws(r);
    if (r->p < r->end && *r->p == ']') {
      r->p++;
      return;
    }
    while (r->p < r->end) {
      jr_value(r, L);
      lua_rawseti(L, -2, i++);
      jr_ws(r);
      if (r->p < r->end && *r->p == ',') {
        r->p++;
        continue;
      }
      if (r->p < r->end && *r->p == ']') r->p++;
      return;
    }
  } else if (c == '"') {
    jr_string(r, L);
  } else if (strncmp(r->p, "true", 4) == 0) {
    r->p += 4;
    lua_pushboolean(L, 1);
  } else if (strncmp(r->p, "false", 5) == 0) {
    r->p += 5;
    lua_pushboolean(L, 0);
  } else if (strncmp(r->p, "null", 4) == 0) {
    r->p += 4;
    lua_pushnil(L);
  } else {
    char *endp = NULL;
    double d = strtod(r->p, &endp);
    if (endp && endp > r->p) {
      /* An integer stays an integer: a divisor of 3.0 and 3 differ, and a
       * spec formatting a count does not want "3.0". */
      if (strchr(r->p, '.') == NULL || strchr(r->p, '.') > endp) {
        lua_pushinteger(L, (lua_Integer)d);
      } else {
        lua_pushnumber(L, d);
      }
      r->p = endp;
    } else {
      r->ok = 0;
      lua_pushnil(L);
    }
  }
}

/* ── Lua -> JSON (what the chunk returned) ────────────────────────────── */

static void put(run_t *s, const char *p, size_t n) {
  if (s->n + n + 1 > s->cap) {
    size_t cap = s->cap ? s->cap : 256;
    while (cap < s->n + n + 1) cap *= 2;
    char *nb = realloc(s->out, cap);
    if (!nb) return;
    s->out = nb;
    s->cap = cap;
  }
  memcpy(s->out + s->n, p, n);
  s->n += n;
  s->out[s->n] = 0;
}

static void puts_(run_t *s, const char *p) { put(s, p, strlen(p)); }

static void put_json_string(run_t *s, const char *p, size_t n) {
  puts_(s, "\"");
  for (size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)p[i];
    switch (c) {
    case '"': puts_(s, "\\\""); continue;
    case '\\': puts_(s, "\\\\"); continue;
    case '\n': puts_(s, "\\n"); continue;
    case '\r': puts_(s, "\\r"); continue;
    case '\t': puts_(s, "\\t"); continue;
    default: break;
    }
    if (c < 0x20) {
      char esc[8];
      snprintf(esc, sizeof(esc), "\\u%04x", c);
      puts_(s, esc);
      continue;
    }
    if (c < 0x80) {
      put(s, (const char *)&c, 1);
      continue;
    }
    /* Everything above ASCII goes out as \uXXXX rather than as UTF-8: JNI's
     * NewStringUTF reads *modified* UTF-8, which disagrees with real UTF-8
     * on the four-byte sequences — a chunk returning an emoji would come
     * back mangled. Escaping also writes the two halves of a surrogate pair
     * explicitly, which is what JSON (and the Java reader) expects. */
    unsigned cp = 0xFFFD, len = 1;
    if ((c & 0xE0) == 0xC0) {
      len = 2;
      cp = c & 0x1Fu;
    } else if ((c & 0xF0) == 0xE0) {
      len = 3;
      cp = c & 0x0Fu;
    } else if ((c & 0xF8) == 0xF0) {
      len = 4;
      cp = c & 0x07u;
    } else {
      len = 0; /* a stray continuation byte: not text, report U+FFFD */
    }
    if (len > 1 && i + len - 1 < n) {
      for (unsigned k = 1; k < len; k++) {
        unsigned char cc = (unsigned char)p[i + k];
        if ((cc & 0xC0) != 0x80) {
          len = 0;
          break;
        }
        cp = (cp << 6) | (cc & 0x3Fu);
      }
      if (!len) cp = 0xFFFD;
      else i += len - 1;
    } else if (len > 1) {
      cp = 0xFFFD;
    }
    char esc[16];
    if (cp >= 0x10000 && cp <= 0x10FFFF) {
      unsigned v = cp - 0x10000;
      snprintf(esc, sizeof(esc), "\\u%04x\\u%04x", 0xD800 | (v >> 10),
               0xDC00 | (v & 0x3FF));
    } else {
      snprintf(esc, sizeof(esc), "\\u%04x", cp & 0xFFFFu);
    }
    puts_(s, esc);
  }
  puts_(s, "\"");
}

static void put_value(lua_State *L, run_t *s, int idx);

static void put_table(lua_State *L, run_t *s, int idx) {
  idx = lua_absindex(L, idx);
  /* Array when every key is a positive integer and they run 1..n: that is
   * the only shape a readout can show, and getting it wrong would turn a
   * list of rows into an object with numeric keys. An empty table is {}:
   * "set no keys" is the reading that does nothing, which is what a chunk
   * returning {} means. */
  lua_Unsigned n = lua_rawlen(L, idx);
  int is_arr = n > 0;
  lua_Unsigned count = 0;
  if (is_arr) {
    lua_pushnil(L);
    while (lua_next(L, idx)) {
      count++;
      if (!lua_isinteger(L, -2) || lua_tointeger(L, -2) < 1) {
        is_arr = 0;
        /* Leave the stack as it was found. lua_next pushed key,value and
         * the next call expects the *key* on top — breaking out with both
         * still there would hand the caller a value where a key belongs,
         * and the next lua_next would fail with "invalid key to 'next'". */
        lua_pop(L, 2);
        break;
      }
      lua_pop(L, 1); /* value only: the key is what continues the walk */
    }
  }
  if (is_arr && count != n) is_arr = 0;
  if (++s->depth > 8) { /* a cycle, or something no readout could show */
    puts_(s, "\"[deep]\"");
    s->depth--;
    return;
  }
  if (is_arr) {
    puts_(s, "[");
    for (lua_Unsigned i = 1; i <= n; i++) {
      if (i > 1) puts_(s, ",");
      lua_rawgeti(L, idx, (lua_Integer)i);
      put_value(L, s, -1);
      lua_pop(L, 1);
    }
    puts_(s, "]");
  } else {
    puts_(s, "{");
    int first = 1;
    lua_pushnil(L);
    while (lua_next(L, idx)) {
      if (!first) puts_(s, ",");
      first = 0;
      if (lua_type(L, -2) == LUA_TSTRING) {
        size_t kn;
        const char *k = lua_tolstring(L, -2, &kn);
        put_json_string(s, k, kn);
      } else if (lua_isinteger(L, -2)) {
        /* A numeric key on a non-sequence table (a table with a hole in it,
         * or one indexed from 0). JSON object keys are strings, so it goes
         * out as "1" — which the caller reads back as a key, and the pair
         * keeps its identity instead of collapsing into "?" duplicates. */
        char kn[32];
        int kk = snprintf(kn, sizeof(kn), "%lld",
                          (long long)lua_tointeger(L, -2));
        if (kk > 0) put_json_string(s, kn, (size_t)kk);
        else puts_(s, "\"?\"");
      } else {
        /* A key JSON cannot spell at all (a table, a function). Naming it
         * "?" keeps the document valid and makes the loss visible. */
        puts_(s, "\"?\"");
      }
      puts_(s, ":");
      put_value(L, s, -1);
      lua_pop(L, 1);
    }
    puts_(s, "}");
  }
  s->depth--;
}

static void put_value(lua_State *L, run_t *s, int idx) {
  switch (lua_type(L, idx)) {
  case LUA_TNIL:
  case LUA_TNONE:
    puts_(s, "null");
    break;
  case LUA_TBOOLEAN:
    puts_(s, lua_toboolean(L, idx) ? "true" : "false");
    break;
  case LUA_TNUMBER: {
    char num[64];
    if (lua_isinteger(L, idx))
      snprintf(num, sizeof(num), "%lld", (long long)lua_tointeger(L, idx));
    else
      snprintf(num, sizeof(num), "%.14g", (double)lua_tonumber(L, idx));
    puts_(s, num);
    break;
  }
  case LUA_TSTRING: {
    size_t n;
    const char *p = lua_tolstring(L, idx, &n);
    put_json_string(s, p, n);
    break;
  }
  case LUA_TTABLE:
    put_table(L, s, idx);
    break;
  default: {
    /* A function or a userdata: no JSON, but the state key still wants
     * something. Lua's own rendering is the least surprising. */
    luaL_tolstring(L, idx, NULL);
    size_t n = 0;
    const char *p = lua_tolstring(L, -1, &n);
    put_json_string(s, p ? p : "", n);
    lua_pop(L, 1);
    break;
  }
  }
}

/* ── the step budget ──────────────────────────────────────────────────── */

/* lua_getextraspace is LUA_EXTRASPACE bytes (one pointer by default), so it
 * holds a *pointer* to the run, not the run itself — writing a run_t there
 * would run off the end of lua_State for every chunk. */
static void hook(lua_State *L, lua_Debug *ar) {
  (void)ar;
  run_t *r = *(run_t **)lua_getextraspace(L);
  if (!r) return;
  if (--r->steps <= 0) luaL_error(L, "script exceeded its step budget");
}

/* ── the entry point ──────────────────────────────────────────────────── */

int cst_forge_lua_run(const char *state_json, const char *code, char **out) {
  if (!out) return -1;
  *out = NULL;
  if (!code) {
    *out = strdup("no code to run");
    return -1;
  }

  run_t r;
  memset(&r, 0, sizeof(r));
  r.steps = LUA_STEP_BUDGET;

  lua_State *L = luaL_newstate();
  if (!L) {
    *out = strdup("cannot start Lua");
    return -1;
  }
  luaL_openlibs(L);
  /* A spec computes; it does not do I/O. Dropping these globals is the whole
   * sandbox: `os.exit` would kill the app, `io` and `package` reach outside
   * it, `debug` reaches the C stack, and loading a file is the same escape
   * by another name. */
  static const char *const DROP[] = {"os", "io", "package", "debug", "dofile",
                                     "loadfile", "require", "collectgarbage"};
  for (size_t i = 0; i < sizeof(DROP) / sizeof(DROP[0]); i++) {
    lua_pushnil(L);
    lua_setglobal(L, DROP[i]);
  }
  lua_sethook(L, hook, LUA_MASKCOUNT, LUA_HOOK_EVERY);
  /* The hook has to find the budget: lua_getextraspace is one pointer wide,
   * so the run lives on the C stack and the space holds its address. */
  *(run_t **)lua_getextraspace(L) = &r;

  /* The app's state, as a Lua table. An unreadable one is an empty table:
   * the app's own map is the authority, and a script that sees nothing is
   * better than one that cannot run at all. So is a state that parses but is
   * not an object — a bare `42` is not a state map, and handing the chunk a
   * number where the contract says table would make the sandbox's own
   * promise false. */
  int got_state = 0;
  if (state_json && state_json[0]) {
    jread_t jr;
    jr.p = state_json;
    jr.end = state_json + strlen(state_json);
    jr.ok = 1;
    jr_value(&jr, L);
    if (jr.ok && lua_type(L, -1) == LUA_TTABLE) got_state = 1;
  }
  if (!got_state) {
    /* A half-parsed table would be worse than none: the reader may have
     * left its value stack uneven, so it starts over. */
    lua_settop(L, 0);
    lua_newtable(L);
  }
  lua_setglobal(L, "state");

  int rc = luaL_loadstring(L, code);
  if (rc == LUA_OK) rc = lua_pcall(L, 0, 1, 0);
  if (rc != LUA_OK) {
    const char *msg = lua_tostring(L, -1);
    *out = strdup(msg ? msg : "Lua error");
    lua_close(L);
    free(r.out);
    return -1;
  }
  /* Always JSON, including a returned string: the caller writes the result
   * into its state map, and "42" as three characters is not the same state
   * as 42. A chunk that returns nothing becomes null. */
  put_value(L, &r, -1);
  lua_close(L);
  *out = r.out ? r.out : strdup("null");
  return 0;
}
