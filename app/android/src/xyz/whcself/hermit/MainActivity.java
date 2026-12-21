package xyz.whcself.hermit;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.ClipData;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Bundle;
import android.net.Uri;
import android.provider.OpenableColumns;
import android.util.Base64;
import android.util.Log;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.webkit.ConsoleMessage;
import android.webkit.WebChromeClient;
import android.webkit.ValueCallback;
import android.webkit.WebResourceRequest;
import android.webkit.WebResourceResponse;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.FrameLayout;
import android.widget.Toast;
import org.json.JSONArray;
import org.json.JSONObject;

import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.HashMap;
import java.util.Iterator;
import java.util.Map;

/**
 * Hermit on Android: one process, one WebView, no server.
 *
 * <p>The engine is a shared library ({@code libhermit.so}) loaded through
 * {@link Engine}, and the page calls it through a JavaScript bridge. The
 * static assets come from the APK's assets and are served to the WebView by
 * {@link WebViewClient#shouldInterceptRequest} against an in-memory map, so
 * {@code http://hermit.local/} is a name, not a socket: nothing is listening
 * and no traffic leaves the process.
 *
 * <p>The earlier design ran the engine as a subprocess and pointed the
 * WebView at its loopback port. It had three failure modes this one does
 * not: the child could die before printing its URL (blank screen), the port
 * could be taken, and cleartext loopback HTTP had to be enabled for the
 * whole app. In-process, the only failure left is the library not loading,
 * which is reported in the page.
 *
 * <p>The engine outlives this Activity when a turn is still running: a
 * {@link HermitService} foreground notification keeps the process, and a
 * tap on it returns here with the open session. Destroying the Activity
 * therefore does <em>not</em> always call {@link Engine#stop()}.
 */
public class MainActivity extends Activity {

    private static final String TAG = "Hermit";
    /** A name for the page's origin; no socket resolves it. */
    private static final String ORIGIN = "http://hermit.local/";
    private static final String ASSET_ROOT = "web";
    private static final int FILE_CHOOSER_REQUEST = 1001;
    private static final int NOTIF_PERM_REQUEST = 1002;

    private WebView web;
    private final Map<String, byte[]> assets = new HashMap<>();
    private final Map<String, String> types = new HashMap<>();

    /** The WebView's <input type=file> callback. A WebView does NOT open a
     *  file picker on its own: without onShowFileChooser the attach button
     *  is dead on Android. SAF needs no storage permission. */
    private ValueCallback<Uri[]> filePathCallback;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        HermitService.setActivityAlive(true);
        HermitService.setUiVisible(true);
        goFullscreen();
        maybeRequestNotificationPermission();

        web = new WebView(this);
        web.setLayoutParams(new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        // Hardware keyboards only deliver key events (Ctrl+P, Ctrl+`, Shift+Tab…)
        // to the WebView when it can take focus. Without this the page works by
        // touch but ignores a Bluetooth / dock keyboard until an input is tapped.
        web.setFocusable(true);
        web.setFocusableInTouchMode(true);
        setContentView(web);
        absorbImeInsets(web);
        web.requestFocus();

        WebSettings s = web.getSettings();
        s.setJavaScriptEnabled(true);
        s.setDomStorageEnabled(true);      // the front end remembers theme/layout
        s.setLoadWithOverviewMode(true);
        s.setUseWideViewPort(true);
        s.setSupportZoom(false);

        // The bridge: window.Engine.request(...) / .poll()
        web.addJavascriptInterface(new Engine.Bridge(), "Engine");
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.KITKAT) {
            WebView.setWebContentsDebuggingEnabled(true);
        }

        loadAssets();

        web.setWebViewClient(new WebViewClient() {
            @Override
            public WebResourceResponse shouldInterceptRequest(WebView view, WebResourceRequest req) {
                if (req == null || req.getUrl() == null) return null;
                String host = req.getUrl().getHost();
                if (host == null || !host.endsWith("hermit.local")) return null;
                String path = req.getUrl().getPath();
                path = mapShellPath(path);
                String name = path.startsWith("/") ? path.substring(1) : path;
                byte[] body = assets.get(name);
                if (body == null) {
                    // Answer here rather than returning null: a null sends the
                    // WebView to the network for a name that does not resolve,
                    // which reads as a dead page instead of a missing file.
                    return new WebResourceResponse("text/plain", "UTF-8", 404,
                            "Not Found", java.util.Collections.emptyMap(),
                            new ByteArrayInputStream(new byte[0]));
                }
                String type = types.get(name);
                return new WebResourceResponse(
                        type != null ? type : "application/octet-stream",
                        "UTF-8",
                        new ByteArrayInputStream(body));
            }

            /**
             * A link to anything that is not this page's own origin goes to
             * the platform, not into the WebView.
             *
             * <p>Without this, tapping the release page in the update sheet
             * would replace the app with a page it cannot come back from
             * usefully: no address bar, no close, and the back button lands
             * on a half-loaded document instead of the app. An
             * {@code ACTION_VIEW} intent is the one exit a WebView has, and
             * the browser (or Play Store / F-Droid) already knows how to
             * deal with a release URL.
             */
            @Override
            public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest req) {
                if (req == null || req.getUrl() == null) return false;
                String host = req.getUrl().getHost();
                if (host != null && host.endsWith("hermit.local")) return false;
                try {
                    startActivity(new Intent(Intent.ACTION_VIEW, req.getUrl()));
                } catch (Exception e) {
                    // No browser installed: keep the app usable and say why
                    // instead of showing a blank document.
                    Log.w(TAG, "no handler for " + req.getUrl() + ": " + e.getMessage());
                }
                return true;
            }
        });
        web.setWebChromeClient(new WebChromeClient() {
            @Override
            public boolean onConsoleMessage(ConsoleMessage m) {
                Log.i(TAG, "js: " + m.message() + " @" + m.lineNumber());
                return true;
            }

            @Override
            public boolean onShowFileChooser(WebView view,
                    ValueCallback<Uri[]> callback, FileChooserParams params) {
                if (filePathCallback != null) filePathCallback.onReceiveValue(null);
                filePathCallback = callback;
                // Accept both images and documents: the page's attach button
                // lets the kernel validate what arrived (image / PDF / text).
                Intent pick = new Intent(Intent.ACTION_GET_CONTENT).setType("*/*");
                pick.addCategory(Intent.CATEGORY_OPENABLE);
                pick.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
                try {
                    startActivityForResult(Intent.createChooser(pick, "选择文件或图片"),
                            FILE_CHOOSER_REQUEST);
                } catch (Exception e) {
                    filePathCallback.onReceiveValue(null);
                    filePathCallback = null;
                    Log.w(TAG, "no file picker: " + e.getMessage());
                }
                return true;
            }
        });

        if (!Engine.start(this)) {
            // Say it in the page, not in logcat only: a blank screen with a
            // working back button is the worst possible report.
            String msg = Engine.lastError.isEmpty() ? "引擎未能启动" : Engine.lastError;
            web.loadDataWithBaseURL(ORIGIN,
                    "<meta name=viewport content='width=device-width'>"
                            + "<body style='font:16px system-ui;background:#191919;color:#e8e8e8;"
                            + "padding:32px;line-height:1.6'><h2>Hermit</h2><p>" + msg + "</p>",
                    "text/html", "UTF-8", null);
            return;
        }
        // FGS starts with the engine so a mid-turn leave keeps the process.
        HermitService.ensureRunning(this);
        applySessionIntent(getIntent());
        web.loadUrl(ORIGIN);
        handleHmpkIntent(getIntent());
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        applySessionIntent(intent);
        if (handleHmpkIntent(intent)) return;
        // Page already up: nudge it to refetch the open session after a
        // notification tap that switched transcripts under it.
        if (web != null && Engine.isStarted()) {
            web.evaluateJavascript(
                    "(function(){try{if(window.__hermitResume)window.__hermitResume();"
                            + "else if(window.location)window.location.reload();}catch(e){}})()",
                    null);
        }
    }

    /** Largest `.hmpk` we accept from an intent/SAF picker (matches the core
     *  package limit; base64 of 32 MiB stays well inside a Java string). */
    private static final int HMPK_MAX = 32 * 1024 * 1024;

    private static byte[] readLimited(InputStream in, int limit) throws IOException {
        if (in == null) return null;
        try {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[16 * 1024];
            int n, total = 0;
            while ((n = in.read(buf)) > 0) {
                total += n;
                if (total > limit) return null;
                out.write(buf, 0, n);
            }
            return out.toByteArray();
        } finally {
            try { in.close(); } catch (IOException ignored) {}
        }
    }

    private static boolean containsAscii(byte[] hay, byte[] needle) {
        outer:
        for (int i = 0; i + needle.length <= hay.length; i++) {
            for (int j = 0; j < needle.length; j++) {
                if (hay[i + j] != needle[j]) continue outer;
            }
            return true;
        }
        return false;
    }

    /** Sniff ZIP magic + hmpk.json even when the incoming MIME is wrong. */
    private static boolean looksLikeHmpk(byte[] b) {
        if (b == null || b.length < 22) return false;
        if (b[0] != 'P' || b[1] != 'K' || b[2] != 3 || b[3] != 4) return false;
        return containsAscii(b, "hmpk.json".getBytes(StandardCharsets.US_ASCII));
    }

    private String displayName(Uri uri) {
        try {
            android.database.Cursor cur = getContentResolver().query(
                    uri, new String[] { OpenableColumns.DISPLAY_NAME },
                    null, null, null);
            if (cur != null) {
                try {
                    if (cur.moveToFirst()) {
                        String n = cur.getString(0);
                        if (n != null && !n.isEmpty()) return n;
                    }
                } finally {
                    cur.close();
                }
            }
        } catch (Exception ignored) {}
        String seg = uri.getLastPathSegment();
        return seg != null && !seg.isEmpty() ? seg : "upload.hmpk";
    }

    private static String jsonError(String raw) {
        try {
            JSONObject o = new JSONObject(raw);
            if (o.has("error")) return o.optString("error");
            JSONObject body = new JSONObject(o.optString("body", "{}"));
            if (body.has("error")) return body.optString("error");
        } catch (Exception ignored) {}
        return "无效的 .hmpk 包";
    }

    /** Parse ACTION_VIEW / ACTION_SEND, stage via the engine, and show a
     *  permission-confirmation sheet. Returns true if the intent carried a
     *  package URI (handled or rejected with a dialog). */
    private boolean handleHmpkIntent(Intent intent) {
        if (intent == null || !Engine.isStarted()) return false;
        String action = intent.getAction();
        Uri uri = null;
        if (Intent.ACTION_VIEW.equals(action)) {
            uri = intent.getData();
        } else if (Intent.ACTION_SEND.equals(action)) {
            uri = intent.getParcelableExtra(Intent.EXTRA_STREAM);
            if (uri == null) {
                ClipData clip = intent.getClipData();
                if (clip != null && clip.getItemCount() > 0)
                    uri = clip.getItemAt(0).getUri();
            }
        }
        if (uri == null) return false;
        final String name = displayName(uri);
        byte[] bytes;
        try {
            bytes = readLimited(getContentResolver().openInputStream(uri), HMPK_MAX);
        } catch (Exception e) {
            Log.w(TAG, "read hmpk failed: " + e.getMessage());
            bytes = null;
        }
        if (bytes == null) {
            new AlertDialog.Builder(this)
                    .setTitle("无法读取扩展包")
                    .setMessage("读取失败，或文件超过 32 MiB 限制。")
                    .setPositiveButton("好", null)
                    .show();
            return true;
        }
        if (!looksLikeHmpk(bytes)) {
            new AlertDialog.Builder(this)
                    .setTitle("无法识别")
                    .setMessage("这不是有效的 Hermit 扩展包（需要 ZIP 根目录包含 hmpk.json）。")
                    .setPositiveButton("好", null)
                    .show();
            return true;
        }
        String b64 = Base64.encodeToString(bytes, Base64.NO_WRAP);
        String req = "{\"b64\":\"" + b64 + "\"}";
        final String raw;
        try {
            raw = Engine.nativeRequest("POST",
                    "/api/packages/inspect?name=" + Uri.encode(name), req);
        } catch (Throwable t) {
            Log.e(TAG, "inspect hmpk failed", t);
            new AlertDialog.Builder(this)
                    .setTitle("无法检查扩展包")
                    .setMessage(String.valueOf(t.getMessage()))
                    .setPositiveButton("好", null)
                    .show();
            return true;
        }
        final JSONObject preview;
        final String token;
        try {
            JSONObject outer = new JSONObject(raw);
            int status = outer.optInt("status", 500);
            JSONObject body = new JSONObject(outer.optString("body", "{}"));
            if (status < 200 || status >= 300) {
                new AlertDialog.Builder(this)
                        .setTitle("扩展包无效")
                        .setMessage(body.optString("error", "校验失败"))
                        .setPositiveButton("好", null)
                        .show();
                return true;
            }
            preview = body;
            token = body.optString("token", "");
            if (!body.optBoolean("staged", false) || token.isEmpty()) {
                new AlertDialog.Builder(this)
                        .setTitle("扩展包无效")
                        .setMessage("未能暂存该扩展包。")
                        .setPositiveButton("好", null)
                        .show();
                return true;
            }
        } catch (Exception e) {
            Log.w(TAG, "bad inspect reply: " + e.getMessage());
            new AlertDialog.Builder(this)
                    .setTitle("扩展包无效")
                    .setMessage(jsonError(raw))
                    .setPositiveButton("好", null)
                    .show();
            return true;
        }
        showInstallSheet(preview, token);
        return true;
    }

    private void showInstallSheet(final JSONObject p, final String token) {
        StringBuilder msg = new StringBuilder();
        String id = p.optString("id", "");
        String pname = p.optString("name", id);
        String ver = p.optString("version", "");
        msg.append(pname).append("  v").append(ver).append("\n");
        msg.append("ID: ").append(id).append("\n");
        String author = p.optString("author", "");
        if (!author.isEmpty()) msg.append("作者: ").append(author).append("\n");
        String license = p.optString("license", "");
        if (!license.isEmpty()) msg.append("许可: ").append(license).append("\n");
        String desc = p.optString("description", "");
        if (!desc.isEmpty()) msg.append("\n").append(desc).append("\n");
        JSONObject c = p.optJSONObject("contributes");
        if (c != null) {
            StringBuilder cs = new StringBuilder();
            int n;
            if ((n = count(c, "tools")) > 0) cs.append(" · ").append(n).append(" 工具");
            if ((n = count(c, "skills")) > 0) cs.append(" · ").append(n).append(" 技能");
            if ((n = count(c, "hooks")) > 0) cs.append(" · ").append(n).append(" 钩子");
            if ((n = count(c, "prompts")) > 0) cs.append(" · ").append(n).append(" 提示词");
            if ((n = count(c, "modes")) > 0) cs.append(" · ").append(n).append(" 模式");
            if ((n = count(c, "commands")) > 0) cs.append(" · ").append(n).append(" 命令");
            if (cs.length() > 0) msg.append("包含:").append(cs).append("\n");
        }
        JSONObject rt = p.optJSONObject("runtime");
        if (rt != null && rt.has("engine")) {
            msg.append("运行时: ").append(rt.optString("engine", "lua"));
            if (rt.has("available") && !rt.optBoolean("available", true))
                msg.append("（当前不可用）");
            msg.append("\n");
        }
        JSONArray perms = p.optJSONArray("permissions");
        msg.append("\n权限:\n");
        if (perms != null && perms.length() > 0) {
            for (int i = 0; i < perms.length(); i++) {
                msg.append("  • ").append(perms.optString(i, "")).append("\n");
            }
        } else {
            msg.append("  （未声明额外权限，默认沙箱）\n");
        }
        JSONArray conflicts = p.optJSONArray("conflicts");
        if (conflicts != null && conflicts.length() > 0) {
            msg.append("\n冲突:\n");
            for (int i = 0; i < conflicts.length(); i++) {
                msg.append("  ⚠ ").append(conflicts.optString(i, "")).append("\n");
            }
        }
        msg.append("\n确认前不会执行任何脚本。");
        new AlertDialog.Builder(this)
                .setTitle("安装扩展包？")
                .setMessage(msg.toString())
                .setNegativeButton("取消", null)
                .setPositiveButton("确认安装", (d, which) -> doInstall(token, id))
                .show();
    }

    private static int count(JSONObject o, String key) {
        JSONArray a = o.optJSONArray(key);
        return a != null ? a.length() : 0;
    }

    private void doInstall(String token, String id) {
        try {
            String raw = Engine.nativeRequest("POST", "/api/packages/install",
                    "{\"token\":\"" + token + "\",\"yes\":true}");
            JSONObject outer = new JSONObject(raw);
            int status = outer.optInt("status", 500);
            if (status < 200 || status >= 300) {
                String err = "安装失败";
                try {
                    JSONObject body = new JSONObject(outer.optString("body", "{}"));
                    err = body.optString("error", err);
                } catch (Exception ignored) {}
                new AlertDialog.Builder(this)
                        .setTitle("安装失败")
                        .setMessage(err)
                        .setPositiveButton("好", null)
                        .show();
                return;
            }
            Toast.makeText(this, "已安装扩展包 " + id, Toast.LENGTH_LONG).show();
            if (web != null) {
                web.evaluateJavascript(
                        "(function(){try{window.dispatchEvent(new Event('hermit:packages-changed'));}catch(e){}})()",
                        null);
            }
        } catch (Exception e) {
            Log.e(TAG, "install hmpk failed", e);
            new AlertDialog.Builder(this)
                    .setTitle("安装失败")
                    .setMessage(String.valueOf(e.getMessage()))
                    .setPositiveButton("好", null)
                    .show();
        }
    }

    @Override
    protected void onStart() {
        super.onStart();
        HermitService.setUiVisible(true);
        if (Engine.isStarted()) HermitService.ensureRunning(this);
    }

    @Override
    protected void onStop() {
        // Home / overview: Activity stays alive, so the engine stays too.
        // Only a finished Activity lets HermitService release the engine.
        HermitService.setUiVisible(false);
        if (Engine.isBusy()) HermitService.refresh(this);
        super.onStop();
    }

    /**
     * Open the session named by a notification tap (or a cold-start extra).
     * No-op when the id is empty or already current; disk resume still
     * covers a hard process kill via the store's current pointer.
     */
    private void applySessionIntent(Intent intent) {
        if (intent == null || !Engine.isStarted()) return;
        String id = intent.getStringExtra(HermitService.EXTRA_SESSION_ID);
        if (id == null || id.isEmpty()) return;
        if (id.equals(Engine.sessionId())) return;
        if (Engine.switchSession(id)) {
            Log.i(TAG, "opened session from notification: " + id);
            HermitService.refresh(this);
        } else {
            Log.w(TAG, "notification session missing: " + id);
        }
    }

    private void maybeRequestNotificationPermission() {
        if (Build.VERSION.SDK_INT < 33) return;
        if (checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS)
                == PackageManager.PERMISSION_GRANTED) {
            return;
        }
        requestPermissions(
                new String[] { Manifest.permission.POST_NOTIFICATIONS },
                NOTIF_PERM_REQUEST);
    }

    /**
     * Draw under the status and navigation bars, and hide them.
     *
     * <p>The phone build has always been edge-to-edge (targetSdk 35 forces
     * it), so the page already owns the pixels behind the system bars. What
     * was missing is the other half: the bars themselves. A tablet has room
     * for them, but they still eat a 45px strip and cut the top of the page
     * with a clock the app does not need — the top bar already says where it
     * is.
     *
     * <p>{@code BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE} keeps them reachable:
     * a swipe from an edge brings a translucent bar back for a few seconds,
     * which is how a full-screen Android app is supposed to behave. Without
     * it there would be no way to see the clock or reach the navigation
     * gesture, and the app would look stuck rather than full-screen.
     *
     * <p>The IME is not a system bar: {@code Type.ime()} is excluded here and
     * handled by {@link #absorbImeInsets}, because keyboard visibility also
     * changes the layout height and must not be permanently suppressed.
     */
    private void goFullscreen() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            /* getWindow().getInsetsController() dereferences the window's
             * DecorView, which does not exist until something installs a
             * content view — calling it first is a NullPointerException on
             * a real device, and a crash before the first frame. getDecorView()
             * installs it, so this form works whenever it is called. */
            WindowInsetsController c = getWindow().getDecorView().getWindowInsetsController();
            if (c != null) {
                c.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
                c.setSystemBarsBehavior(
                        WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
            // The window itself must lay out behind the bars for the hide to
            // mean "the page gets those pixels" rather than "a black strip".
            getWindow().setDecorFitsSystemWindows(false);
        } else {
            // API 24-29: the old flags, both of them. LAYOUT_STABLE keeps the
            // first frame from jumping when the bars animate away.
            getWindow().getDecorView().setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
        }
    }

    /**
     * Turn the soft keyboard into a shorter WebView, not a panned page.
     *
     * <p>From targetSdk 35 Android forces edge-to-edge, and in that mode
     * {@code adjustResize} no longer shrinks the window: the IME reports
     * itself as an inset and nothing else happens, so the page keeps its full
     * height and the WebView pans it up instead — the top of the app (the
     * header, the first message) slides off the display while the input the
     * user tapped is still under the keyboard. Measured on the test tablet:
     * {@code innerHeight} stayed 853 while {@code visualViewport} became
     * {top: 271, height: 582}.
     *
     * <p>Shortening the WebView's <em>box</em> by the IME's height is what the
     * page needs: {@code innerHeight} then reports "the area not covered by
     * the keyboard", the composer stays visible and nothing pans. A bottom
     * margin does that without resizing the parent, so the layout pass the
     * change triggers cannot feed back into another inset dispatch. Padding
     * would not do: the viewport is the view's box, not its content box, so
     * the page kept its full height with a dead strip underneath.
     *
     * <p>Only the IME is taken. The system bars stay the page's business: it
     * already draws them with {@code env(safe-area-inset-*)}, and subtracting
     * them here too would leave a strip of dead space under the composer
     * whenever the keyboard is closed.
     */
    private void absorbImeInsets(final View view) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return; // no getInsets on 24-29
        view.setOnApplyWindowInsetsListener((v, insets) -> {
            int ime = insets.getInsets(WindowInsets.Type.ime()).bottom;
            ViewGroup.LayoutParams lp = v.getLayoutParams();
            if (lp instanceof ViewGroup.MarginLayoutParams) {
                ViewGroup.MarginLayoutParams mlp = (ViewGroup.MarginLayoutParams) lp;
                if (mlp.bottomMargin != ime) {
                    mlp.bottomMargin = ime;
                    v.setLayoutParams(mlp);
                }
            }
            return insets;
        });
        view.requestApplyInsets();
    }

    /**
     * Match desktop webui routing: default {@code /} is UI Next.
     * 1.4.6 APKs already shipped {@code ui-next.*} under assets/web but still
     * mapped {@code /} → {@code index.html}, so the WebView looked "old".
     */
    private String mapShellPath(String path) {
        if (path == null || path.isEmpty() || path.equals("/")
                || path.equals("/ui-next") || path.equals("/ui-next/")) {
            return "/ui-next.html";
        }
        return path;
    }

    /** Read the page into memory once: a WebView asset fetch would otherwise
     * hit the APK for every file on every launch. The list comes from the APK
     * itself, not a hardcoded array — adding a module to web/ must not require
     * remembering to edit this file (a missing one is a blank screen). */
    private void loadAssets() {
        try {
            String[] all = getAssets().list(ASSET_ROOT);
            for (String name : all == null ? new String[0] : all) {
                String type = ctypeOf(name);
                if (type == null) continue; // not a page asset
                // Not new byte[in.available()]: an asset's size is a hint, and a
                // short read would leave the tail zero-filled — a truncated script
                // nobody notices until the page comes up blank.
                try (InputStream in = getAssets().open(ASSET_ROOT + "/" + name);
                     java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream()) {
                    byte[] buf = new byte[16 * 1024];
                    int n;
                    while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
                    assets.put(name, out.toByteArray());
                    types.put(name, type);
                }
            }
            Log.i(TAG, "page assets: " + assets.size());
        } catch (IOException e) {
            Log.e(TAG, "cannot list " + ASSET_ROOT, e);
        }
    }

    /** The content type, or null for a file the page never fetches. */
    private static String ctypeOf(String name) {
        if (name.endsWith(".html")) return "text/html";
        if (name.endsWith(".js")) return "text/javascript";
        if (name.endsWith(".css")) return "text/css";
        if (name.endsWith(".svg")) return "image/svg+xml";
        if (name.endsWith(".json")) return "application/json";
        if (name.endsWith(".png")) return "image/png";
        if (name.endsWith(".woff2")) return "font/woff2";
        return null;
    }

    /** Hand the chosen image URIs back to the page's <input type=file>, so
     *  the same uploadFiles() path runs on Android and in a browser. */
    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode != FILE_CHOOSER_REQUEST || filePathCallback == null) return;
        Uri[] result = null;
        if (resultCode == RESULT_OK && data != null) {
            if (data.getClipData() != null) {
                int n = data.getClipData().getItemCount();
                result = new Uri[n];
                for (int i = 0; i < n; i++) result[i] = data.getClipData().getItemAt(i).getUri();
            } else if (data.getData() != null) {
                result = new Uri[] { data.getData() };
            }
        }
        filePathCallback.onReceiveValue(result);
        filePathCallback = null;
    }

    @Override
    public void onBackPressed() {
        if (web != null && web.canGoBack()) {
            web.goBack();
        } else {
            super.onBackPressed();
        }
    }

    @Override
    protected void onDestroy() {
        if (filePathCallback != null) {
            filePathCallback.onReceiveValue(null);
            filePathCallback = null;
        }
        if (web != null) {
            web.removeJavascriptInterface("Engine");
            web.destroy();
            web = null;
        }
        HermitService.setActivityAlive(false);
        HermitService.setUiVisible(false);
        if (isFinishing()) {
            if (Engine.isBusy()) {
                // Long turn / job: keep the process via FGS. A notification
                // tap recreates this Activity against the same Engine.
                HermitService.refresh(this);
                Log.i(TAG, "Activity finishing while busy; engine kept by FGS");
            } else {
                HermitService.stop(this);
                Engine.stop();
            }
        }
        super.onDestroy();
    }
}
