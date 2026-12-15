package xyz.whcself.hermit;

import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;

/**
 * The engine, in this process.
 *
 * <p>{@code libhermit.so} is the C engine plus a thin JNI bridge. {@link
 * #request} runs the exact cst-webui/1 handler the desktop's {@code hermit
 * --web} would run, but against a connection that is a struct in memory:
 * no socket, no port, no token and no second process. That is deliberate —
 * a subprocess could die before printing its port, and loopback HTTP needs
 * cleartext traffic and leaves a port open to anything else on the device.
 *
 * <p>The page never sees any of this: {@code web/api.js} picks this bridge
 * when {@code window.Engine} exists and otherwise falls back to fetch().
 */
final class Engine {

    private static final String TAG = "Hermit";
    private static final String LIB = "hermit";

    private static boolean loaded;
    private static boolean started;

    /** Human-readable reason the engine could not start, for the UI. */
    static String lastError = "";

    private Engine() {}

    static boolean available() {
        if (loaded) return true;
        try {
            System.loadLibrary(LIB);
            loaded = true;
            return true;
        } catch (Throwable t) {
            // A device without the arm64 lib, or a broken install: the page's
            // transport check falls back to fetch() against nothing, so say
            // why instead of failing later with a blank screen.
            lastError = "加载引擎失败：" + t.getMessage();
            Log.e(TAG, lastError, t);
            return false;
        }
    }

    /**
     * Create the agent and the in-process session. Safe to call twice; the
     * second call is a no-op so a recreated Activity reuses the engine.
     */
    static synchronized boolean start(Context ctx) {
        if (started) return true;
        if (!available()) return false;
        try {
            /* The forge needs two things from the host before the engine
             * starts: a shell template to graft onto (there is no dist/ on a
             * phone) and a way to install what it forges (there is no adb).
             * Both are wired here, once, before the C side can ask. */
            nativeForgeSetup(stageShellTemplate(ctx), new ForgeInstall(ctx));
            boolean ok = nativeStart(
                    ctx.getFilesDir().getAbsolutePath() + "/workspace",
                    ctx.getFilesDir().getAbsolutePath(),
                    ctx.getCacheDir().getAbsolutePath());
            started = ok;
            if (!ok) lastError = "引擎启动被拒绝";
            return ok;
        } catch (Throwable t) {
            lastError = "引擎启动失败：" + t.getMessage();
            Log.e(TAG, lastError, t);
            return false;
        }
    }

    /**
     * Unpack the forge shell template that ships with this APK.
     *
     * <p>The template is a real APK (the declarative renderer, see
     * {@code scripts/build_shell.sh}); the forge patches and re-signs it, so
     * it has to exist as a file. On a desktop the probe looks beside the
     * binary and in {@code dist/} — neither exists inside an APK, which is
     * why the phone could forge nothing at all until this was here.
     *
     * @return the staged path, or "" when this build carries no template.
     */
    private static String stageShellTemplate(Context ctx) {
        String asset = "forge/forge-shell.apk";
        File out = new File(ctx.getFilesDir(), "forge-shell.apk");
        try (InputStream in = ctx.getAssets().open(asset)) {
            // Rewritten on every start: it is ~20 KiB, and a stale copy from
            // an older APK would forge apps with an older renderer.
            try (FileOutputStream os = new FileOutputStream(out)) {
                byte[] buf = new byte[16 * 1024];
                int n;
                while ((n = in.read(buf)) > 0) os.write(buf, 0, n);
            }
            return out.getAbsolutePath();
        } catch (Throwable t) {
            Log.w(TAG, "no forge shell template in this build", t);
            return "";
        }
    }

    static synchronized void stop() {
        if (!started) return;
        try {
            nativeStop();
        } catch (Throwable t) {
            Log.w(TAG, "nativeStop", t);
        }
        started = false;
    }

    static boolean isStarted() {
        return started;
    }

    /** True while a turn / exclusive webui op is in flight. */
    static boolean isBusy() {
        if (!started) return false;
        try {
            return nativeBusy() != 0;
        } catch (Throwable t) {
            return false;
        }
    }

    /**
     * Bare id of the open session, or "" when the engine is down. Used by the
     * FGS notification so a tap reopens the same transcript.
     */
    static String sessionId() {
        if (!started) return "";
        try {
            String id = nativeSessionId();
            return id != null ? id : "";
        } catch (Throwable t) {
            return "";
        }
    }

    /**
     * Switch the open transcript to {@code id} (no-op when already current).
     * Returns true when the store accepted the id.
     */
    static boolean switchSession(String id) {
        if (!started || id == null || id.isEmpty()) return false;
        try {
            return nativeSwitchSession(id) != 0;
        } catch (Throwable t) {
            Log.w(TAG, "switchSession " + id, t);
            return false;
        }
    }

    /** One cst-webui/1 request; JSON {status, ctype, body}. */
    static native String nativeRequest(String method, String path, String body);

    /** SSE frames emitted since the previous call; "" when idle. */
    static native String nativePoll();

    /** Hand the C side the shell template ("" for none) and the installer. */
    static native void nativeForgeSetup(String shellPath, Object installer);

    static native boolean nativeStart(String workspace, String home, String tmp);

    static native void nativeStop();

    static native int nativeBusy();

    static native void nativeCancel();

    static native String nativeSessionId();

    /** 1 when the session is open (or already was); 0 when missing. */
    static native int nativeSwitchSession(String id);

    /**
     * The bridge the page talks to: {@code window.Engine.request(...)}.
     * Every call is synchronous, which is fine because these handlers only
     * touch memory — the one slow path (a turn) returns 202 immediately and
     * streams through {@link #poll}.
     */
    static final class Bridge {

        private final Handler ui = new Handler(Looper.getMainLooper());
        private boolean stopped;

        @android.webkit.JavascriptInterface
        public String request(String method, String path, String body) {
            try {
                return nativeRequest(method, path, body == null ? "" : body);
            } catch (Throwable t) {
                Log.e(TAG, "request " + method + " " + path, t);
                return "{\"status\":500,\"ctype\":\"application/json\",\"body\":"
                        + "\"{\\\"error\\\":\\\"engine error\\\"}\"}";
            }
        }

        @android.webkit.JavascriptInterface
        public String poll() {
            try {
                return nativePoll();
            } catch (Throwable t) {
                Log.e(TAG, "poll", t);
                return "";
            }
        }

        @android.webkit.JavascriptInterface
        public boolean busy() {
            try {
                return nativeBusy() != 0;
            } catch (Throwable t) {
                return false;
            }
        }

        @android.webkit.JavascriptInterface
        public void cancel() {
            try {
                nativeCancel();
            } catch (Throwable t) {
                Log.w(TAG, "cancel", t);
            }
        }

        /** The page can ask to shut down (not used by the UI, kept for /quit). */
        @android.webkit.JavascriptInterface
        public void shutdown() {
            stopped = true;
            ui.post(() -> {
                // Context is not on the bridge; MainActivity stops the FGS
                // when it tears down. Stopping the engine here is enough for
                // /quit from a still-attached WebView.
                Engine.stop();
            });
        }
    }
}
