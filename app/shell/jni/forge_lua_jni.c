/* The JNI edge of the Lua runtime.
 *
 * Everything interesting is in forge_lua.c; this file exists only because
 * Java cannot call a plain C function. It is deliberately the whole of the
 * JNI surface: two strings in, one string out, no objects to keep alive.
 *
 * The reply is the engine's JSON as-is on success, and "error: ..." on
 * failure, so the renderer can tell the two apart with startsWith and does
 * not need a third return channel.
 *
 * The strings cross as *modified* UTF-8 (JNI's format), which is why
 * forge_lua.c escapes everything above ASCII as \uXXXX: a chunk returning an
 * emoji would otherwise be mangled by NewStringUTF.
 */

#include <jni.h>
#include <stdlib.h>
#include <string.h>

#include "forge_lua.h"

JNIEXPORT jstring JNICALL
Java_xyz_whcself_hermit_shell_ForgeLua_nativeRun(JNIEnv *env, jclass cls,
                                                 jstring stateJson,
                                                 jstring code) {
  (void)cls;
  const char *state = stateJson ? (*env)->GetStringUTFChars(env, stateJson, NULL)
                                : NULL;
  const char *src = code ? (*env)->GetStringUTFChars(env, code, NULL) : NULL;
  if (code && !src) {
    if (state) (*env)->ReleaseStringUTFChars(env, stateJson, state);
    return (*env)->NewStringUTF(env, "error: unreadable chunk");
  }

  char *res = NULL;
  int rc = cst_forge_lua_run(state, src, &res);
  if (state) (*env)->ReleaseStringUTFChars(env, stateJson, state);
  if (src) (*env)->ReleaseStringUTFChars(env, code, src);

  jstring out;
  if (rc == 0) {
    out = (*env)->NewStringUTF(env, res ? res : "null");
  } else {
    /* Two allocations in a row and no way to fail gracefully: prefixing in
     * C keeps the "error: " contract without a Java-side allocation. */
    size_t n = res ? strlen(res) : 0;
    char *msg = malloc(n + 8);
    if (msg) {
      memcpy(msg, "error: ", 7);
      if (n) memcpy(msg + 7, res, n);
      msg[n + 7] = 0;
      out = (*env)->NewStringUTF(env, msg);
      free(msg);
    } else {
      out = (*env)->NewStringUTF(env, "error: Lua failed");
    }
  }
  free(res);
  return out;
}
