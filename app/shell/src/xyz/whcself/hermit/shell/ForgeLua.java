package xyz.whcself.hermit.shell;

/**
 * The Lua runtime a spec reaches through its {@code lua} action.
 *
 * <p>Everything else in a forged app is data — a screen tree, a state map, a
 * fixed action vocabulary — and that is what makes a spec safe to install. It
 * is also the limit: a screen cannot compute anything the DSL did not
 * anticipate. This class is the one door onto real code, and it is a narrow
 * one: a chunk sees the app's state as a table and writes back by returning,
 * nothing else (see {@code app/shell/jni/forge_lua.c} for the sandbox).
 *
 * <p>libforge_lua.so is packaged beside libhermit.so. A shell built without it
 * — the library is its own CMake target — still works: {@link #available()}
 * is false and the action reports that the build has no script engine,
 * exactly like an unknown action. That is deliberate, because a missing
 * library is a packaging mistake, not a reason to take the app down.
 */
final class ForgeLua {

    private static final boolean AVAILABLE = load();

    private static boolean load() {
        try {
            System.loadLibrary("forge_lua");
            return true;
        } catch (Throwable t) {
            // UnsatisfiedLinkError when the .so is absent, and no reason to
            // distinguish: either way the action cannot run.
            android.util.Log.w("Forge", "no Lua runtime: " + t.getMessage());
            return false;
        }
    }

    private ForgeLua() {}

    /** Whether this build has a script engine at all. */
    static boolean available() {
        return AVAILABLE;
    }

    /**
     * Run {@code code} with {@code stateJson} as the {@code state} table.
     *
     * @return a string result as itself, anything else as its JSON, and a
     *         chunk that failed as {@code "error: ..."} — never null, so the
     *         caller can put it straight into the state.
     */
    static String run(String stateJson, String code) {
        if (!AVAILABLE) return "error: this build has no Lua runtime";
        try {
            return nativeRun(stateJson == null ? "{}" : stateJson, code);
        } catch (Throwable t) {
            // A JNI crash is not something a spec can cause, but an
            // OutOfMemoryError from a huge chunk is: report it as an error
            // in the state rather than letting it reach the main thread.
            return "error: " + (t.getMessage() == null ? "Lua failed" : t.getMessage());
        }
    }

    private static native String nativeRun(String stateJson, String code);
}
