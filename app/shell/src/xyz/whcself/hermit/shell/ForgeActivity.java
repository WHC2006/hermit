package xyz.whcself.hermit.shell;

import android.app.Activity;
import android.content.SharedPreferences;
import android.os.Build;
import android.os.Bundle;
import android.util.Log;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.widget.FrameLayout;

import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;

/**
 * The one Activity of a forged app.
 *
 * <p>It owns no UI of its own: it reads {@code assets/forge/spec.json} — the
 * document the forge grafted in — and hands the {@code screen} inside it to
 * {@link ForgeRenderer}. The {@code state} object in the same document is the
 * starting value of the app's data, and every change the renderer makes to it
 * is written back to SharedPreferences, so a forged app keeps its contents
 * across launches without any code of its own.
 *
 * <p>The package name of this file is fixed: {@code xyz.whcself.hermit.shell}.
 * The manifest's package attribute is what the forge rewrites, so the Java
 * class name here and the {@code android:name=".ForgeActivity"} in the shell
 * manifest must stay in sync; a rename of this file is a change to
 * {@code app/shell/AndroidManifest.xml} too.
 */
public class ForgeActivity extends Activity {

    private static final String TAG = "Forge";
    private static final String PREFS = "forge-state";

    private JSONObject spec;
    private JSONObject state;
    private ForgeRenderer renderer;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        goFullscreen();
        try {
            spec = new JSONObject(readAsset("forge/spec.json"));
        } catch (Exception e) {
            Log.e(TAG, "spec unreadable", e);
            spec = new JSONObject();
        }
        state = loadState();

        FrameLayout root = new FrameLayout(this);
        root.setLayoutParams(new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        setContentView(root);
        absorbImeInsets(root);

        renderer = new ForgeRenderer(this, spec, state, this::persist);
        renderer.renderInto(root);
    }

    /**
     * Hide the status and navigation bars.
     *
     * <p>A forged app is a self-contained thing — a calculator, a timer, a
     * control panel — and a system bar on top of it is the phone's chrome,
     * not the app's. The spec already draws whatever header it wants, so the
     * clock and battery strip above it is one more line of pixels doing
     * nothing.
     *
     * <p>{@code BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE} is the part that makes
     * this safe: an edge swipe brings the bars back for a few seconds, so the
     * app can be left full-screen without taking the device's own navigation
     * away.
     */
    private void goFullscreen() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            /* The window's own getInsetsController() dereferences a DecorView
             * that does not exist until a content view is installed, so it is
             * taken from getDecorView() — which installs it — instead. */
            WindowInsetsController c = getWindow().getDecorView().getWindowInsetsController();
            if (c != null) {
                c.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
                c.setSystemBarsBehavior(
                        WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
            getWindow().setDecorFitsSystemWindows(false);
        } else {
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
     * Keep the keyboard from covering the screen instead of hiding under it,
     * and keep the app clear of the bars while they are showing.
     *
     * <p>A forged app is edge-to-edge on targetSdk 35, where
     * {@code adjustResize} stops shrinking the window: the IME arrives as an
     * inset and the window content would be covered rather than moved. Padding
     * the root by the IME's height gives the renderer a shorter area to lay
     * out in, so the button the user just tapped and the field they are typing
     * in both stay above the keyboard.
     *
     * <p>The system bars are hidden (see {@link #goFullscreen}), but they come
     * back as a translucent overlay for a few seconds when the user swipes
     * from an edge. While they are there the spec's own header would sit
     * underneath them, so the same listener adds their insets on top. The IME
     * is taller than the bar it covers, so the two are combined with
     * {@code max()} rather than added: a keyboard already covers the
     * navigation bar.
     *
     * <p>Padding is enough here because the children are ordinary views and a
     * FrameLayout lays them out inside its padding box. The Hermit WebView
     * cannot use the same trick — its viewport is the view's box, not its
     * content box — so {@code MainActivity} shrinks the box with a margin
     * instead.
     */
    private void absorbImeInsets(final FrameLayout root) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return; // no getInsets on 24-29
        root.setOnApplyWindowInsetsListener((v, insets) -> {
            android.graphics.Insets bars =
                    insets.getInsets(WindowInsets.Type.systemBars());
            int ime = insets.getInsets(WindowInsets.Type.ime()).bottom;
            v.setPadding(bars.left, bars.top, bars.right, Math.max(bars.bottom, ime));
            return insets;
        });
        root.requestApplyInsets();
    }

    @Override
    protected void onPause() {
        super.onPause();
        // A background tree has nothing to repaint, and a Handler left
        // running would keep the whole view hierarchy alive behind the
        // lock screen. The clock stops here and picks up the missing
        // milliseconds on the way back in (see resumeClock).
        if (renderer != null) renderer.pauseClock();
        if (renderer != null) renderer.pauseDevice();
        persist();
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (renderer != null) renderer.resumeClock();
    }

    private JSONObject loadState() {
        JSONObject fallback = spec.optJSONObject("state");
        String saved = getSharedPreferences(PREFS, MODE_PRIVATE).getString("json", null);
        if (saved == null) return fallback == null ? new JSONObject() : fallback;
        try {
            return new JSONObject(saved);
        } catch (Exception e) {
            // A half-written or hand-edited file must not brick the app.
            Log.w(TAG, "state unreadable, using the spec's", e);
            return fallback == null ? new JSONObject() : fallback;
        }
    }

    private void persist() {
        if (state == null) return;
        SharedPreferences.Editor ed =
                getSharedPreferences(PREFS, MODE_PRIVATE).edit();
        ed.putString("json", state.toString());
        ed.apply();
    }

    private String readAsset(String path) throws IOException {
        try (InputStream in = getAssets().open(path)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[8192];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            return out.toString("UTF-8");
        }
    }
}
