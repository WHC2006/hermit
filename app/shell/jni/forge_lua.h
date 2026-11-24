#ifndef CST_FORGE_LUA_H
#define CST_FORGE_LUA_H

/* A real Lua, for the apps the forge produces.
 *
 * Everything else in a forged app is data: a screen tree, a state map, a
 * fixed action vocabulary. That is what makes a spec safe to install, and it
 * is also the limit — a screen cannot compute anything the DSL did not
 * anticipate. This is the one door onto code, and it is deliberately narrow.
 *
 * The state is the only channel:
 *
 *   * in:  the app's state map, as JSON, becomes the global table `state`
 *   * out: the chunk's return value, as JSON
 *
 * There is no filesystem, no network, no `os`, and no long-lived interpreter
 * (see forge_lua.c for the sandbox and the step budget). A chunk that fails
 * comes back as an error string rather than taking the app down.
 *
 * This header is the C API because a JNI-only bridge could only be tested on
 * a device; app/shell/jni/forge_lua_jni.c is the thin wrapper the shell
 * actually loads, and tests/test_forge_lua.c exercises this directly.
 */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Run `code` with `state_json` as the `state` table.
 *
 * `state_json` may be NULL or "" (an empty table). On success returns 0 and
 * `*out` is a malloc'd JSON text of the returned value (`"null"` when the
 * chunk returns nothing); on failure returns -1 and `*out` is a malloc'd
 * message with no prefix. `*out` is never NULL on either path, so a caller
 * cannot leak an unset pointer. The caller frees it.
 */
int cst_forge_lua_run(const char *state_json, const char *code, char **out);

#ifdef __cplusplus
}
#endif

#endif /* CST_FORGE_LUA_H */
