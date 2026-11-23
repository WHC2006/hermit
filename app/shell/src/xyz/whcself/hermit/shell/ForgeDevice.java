package xyz.whcself.hermit.shell;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.os.BatteryManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.provider.Settings;
import android.util.Log;

import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * The device, as a forged app sees it.
 *
 * <p>A spec is data and cannot run code, which is the property that makes a
 * forged app safe to install. It does not follow that the app must be blind:
 * everything below is a <em>named</em> capability that a spec asks for by
 * key, and the renderer decides whether to grant it. The vocabulary is
 * deliberately small and read-mostly — a spec cannot open a socket, read a
 * file or reach a contact — but it can follow a timer to the millisecond, use
 * the phone's own sensors, and fetch a URL.
 *
 * <p>Two rules the implementation keeps:
 *
 * <ul>
 *   <li>Nothing here throws into the renderer. An absent sensor, a denied
 *       permission, a dead network: each is a value in the state, because a
 *       spec has no way to handle an exception and a blank screen is the
 *       worst report.
 *   <li>Nothing here blocks the main thread. Sensors arrive on their own
 *       thread; HTTP runs on a single background executor. The result is
 *       written to state and the tree is repainted — never touched from the
 *       worker.
 * </ul>
 *
 * <p>Values land in the app's state under a key the spec names, so a spec
 * reads them exactly like a button writes them: {@code {battery}},
 * {@code {px}}, {@code {fetch}}.
 */
final class ForgeDevice {

    private static final String TAG = "Forge";
    /** At most one sensor repaint per second.
     *
     * <p>The platform's SENSOR_DELAY_UI is ~15Hz and every event would be a
     * tree repaint: the main looper would never be idle, the battery would
     * pay for a value no eye can read, and a screen reader (or any
     * accessibility client — including `uiautomator dump`, which is how this
     * is tested) would never see a settled window. One hertz is what a
     * two-decimal readout can actually show.</p> */
    private static final long SENSOR_MIN_INTERVAL_MS = 1000;

    private final Activity ctx;
    private final SensorManager sensors;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final ExecutorService net = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "forge-net");
        t.setDaemon(true);
        return t;
    });
    private final AtomicBoolean fetching = new AtomicBoolean();

    ForgeDevice(Activity ctx) {
        this.ctx = ctx;
        this.sensors = (SensorManager) ctx.getSystemService(Context.SENSOR_SERVICE);
    }

    // ── a one-shot read ───────────────────────────────────────────────

    /**
     * One value of a named source, as a string, or "" when it is not
     * available. Called from an action, so it must be fast: everything here
     * is a system-service lookup, not a callback.
     */
    String read(String what) {
        switch (what) {
            case "battery": {
                BatteryManager bm =
                        (BatteryManager) ctx.getSystemService(Context.BATTERY_SERVICE);
                return bm == null ? "" : String.valueOf(bm.getIntProperty(
                        BatteryManager.BATTERY_PROPERTY_CAPACITY));
            }
            case "charging": {
                BatteryManager bm =
                        (BatteryManager) ctx.getSystemService(Context.BATTERY_SERVICE);
                return bm == null ? "" : String.valueOf(bm.isCharging());
            }
            case "network": {
                ConnectivityManager cm = (ConnectivityManager)
                        ctx.getSystemService(Context.CONNECTIVITY_SERVICE);
                if (cm == null) return "";
                Network n = cm.getActiveNetwork();
                NetworkCapabilities c = n == null ? null : cm.getNetworkCapabilities(n);
                if (c == null) return "none";
                if (c.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) return "wifi";
                if (c.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) return "cell";
                if (c.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)) return "ethernet";
                return "other";
            }
            case "model":
                return Build.MODEL == null ? "" : Build.MODEL;
            case "device":
                return Build.DEVICE == null ? "" : Build.DEVICE;
            case "sdk":
                return String.valueOf(Build.VERSION.SDK_INT);
            case "locale":
                return Locale.getDefault().toString();
            case "time":
                // Wall-clock milliseconds: a spec that needs a date can
                // format it with {time:s} and the rest of the DSL.
                return String.valueOf(System.currentTimeMillis());
            case "uptime":
                return String.valueOf(android.os.SystemClock.elapsedRealtime());
            case "screenOn":
                return String.valueOf(isScreenOn());
            case "rotation":
                return String.valueOf(ctx.getWindowManager().getDefaultDisplay().getRotation());
            case "brightness": {
                try {
                    int v = Settings.System.getInt(ctx.getContentResolver(),
                            Settings.System.SCREEN_BRIGHTNESS);
                    // 0-255 is the platform's own range; percent is what a
                    // spec can show without a second scale.
                    return String.valueOf(Math.round(v * 100f / 255f));
                } catch (Exception e) {
                    return "";
                }
            }
            default:
                return "";
        }
    }

    private boolean isScreenOn() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.KITKAT_WATCH) {
            android.os.PowerManager pm =
                    (android.os.PowerManager) ctx.getSystemService(Context.POWER_SERVICE);
            return pm != null && pm.isInteractive();
        }
        return true;
    }

    // ── sensors ──────────────────────────────────────────────────────

    /** A sensor's current value, in its own units, as a string. "x,y,z" for
     *  the vector sensors, one number for the rest. "" when the device has
     *  no such sensor, which is a normal answer on a tablet. */
    String sensorOnce(String type) {
        int t = sensorType(type);
        if (t == 0) return "";
        float[] v = lastValue.get(t);
        if (v == null) return "";
        return format(v, type);
    }

    /** The latest value of every sensor ever watched, so a spec that reads
     *  one before its first event gets "" instead of a stall. */
    private final java.util.Map<Integer, float[]> lastValue = new java.util.HashMap<>();
    /** One listener per sensor type: a screen can show a light reading and an
     *  accelerometer at the same time, and a second watch of the same type
     *  must not register a second listener. */
    private final java.util.Map<Integer, SensorEventListener> watching =
            new java.util.HashMap<>();

    /** Start delivering `type` into state key `into`. Registering the same
     *  type twice is a no-op: a spec rebuilds its tree on every action and
     *  must not add a listener per frame. */
    void watchSensor(final String type, final String into, final Runnable onChange) {
        final int t = sensorType(type);
        if (t == 0 || sensors == null) {
            put(into, "unavailable", onChange);
            return;
        }
        final Sensor s = sensors.getDefaultSensor(t);
        if (s == null) {
            put(into, "unavailable", onChange);
            return;
        }
        if (watching.containsKey(t)) return;
        SensorEventListener l = new SensorEventListener() {
            /** The last string this sensor produced, and when: a sensor
             *  fires 50-200 times a second and every event would repaint the
             *  whole readout, keep the main looper from ever going idle and
             *  burn battery for a value no eye can read. */
            private String last = "";
            private long lastAt;

            @Override public void onSensorChanged(SensorEvent e) {
                final String text = format(e.values.clone(), type);
                long now = SystemClock.elapsedRealtime();
                if (text.equals(last) || now - lastAt < SENSOR_MIN_INTERVAL_MS)
                    return;
                last = text;
                lastAt = now;
                lastValue.put(t, e.values.clone());
                // The sensor thread is not the UI thread: post the state
                // write and the repaint together, so the view is only ever
                // touched from the main looper.
                ui.post(() -> put(into, text, onChange));
            }
            @Override public void onAccuracyChanged(Sensor s, int a) {}
        };
        watching.put(t, l);
        sensors.registerListener(l, s, SensorManager.SENSOR_DELAY_UI);
    }

    void stopSensors() {
        if (sensors != null)
            for (SensorEventListener l : watching.values()) sensors.unregisterListener(l);
        watching.clear();
    }

    private static int sensorType(String name) {
        switch (name) {
            case "accelerometer": return Sensor.TYPE_ACCELEROMETER;
            case "gyroscope": return Sensor.TYPE_GYROSCOPE;
            case "magnetometer": return Sensor.TYPE_MAGNETIC_FIELD;
            case "light": return Sensor.TYPE_LIGHT;
            case "proximity": return Sensor.TYPE_PROXIMITY;
            case "pressure": return Sensor.TYPE_PRESSURE;
            case "humidity": return Sensor.TYPE_RELATIVE_HUMIDITY;
            case "temperature": return Sensor.TYPE_AMBIENT_TEMPERATURE;
            case "step": return Sensor.TYPE_STEP_COUNTER;
            case "gravity": return Sensor.TYPE_GRAVITY;
            case "rotation": return Sensor.TYPE_ROTATION_VECTOR;
            default: return 0;
        }
    }

    private static String format(float[] v, String type) {
        if (v.length >= 3)
            return String.format(Locale.US, "%.2f,%.2f,%.2f", v[0], v[1], v[2]);
        if (v.length == 1) return String.format(Locale.US, "%.2f", v[0]);
        return "";
    }

    // ── effects ─────────────────────────────────────────────────────

    void vibrate(int ms) {
        Vibrator vb = (Vibrator) ctx.getSystemService(Context.VIBRATOR_SERVICE);
        if (vb == null || !vb.hasVibrator()) return;
        int n = Math.max(1, Math.min(ms, 5000));
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O)
            vb.vibrate(VibrationEffect.createOneShot(n, VibrationEffect.DEFAULT_AMPLITUDE));
        else vb.vibrate(n);
    }

    // ── network ─────────────────────────────────────────────────────

    /**
     * GET a URL and write the body into `into`, then repaint.
     *
     * <p>This is the one capability that turns a forged app into something
     * that can talk to the world, and it is also the one that can hang: the
     * request runs on its own thread with a hard timeout, and the reply is
     * written with a post — never by touching the tree from the worker. A
     * failing request writes "error: ..." rather than leaving the last
     * answer on screen, because a stale value is worse than a visible
     * failure.
     */
    void fetch(final String url, final String into, final Runnable onChange) {
        if (!fetching.compareAndSet(false, true)) {
            put(into, "busy", onChange);
            return;
        }
        net.execute(() -> {
            String result;
            HttpURLConnection c = null;
            try {
                c = (HttpURLConnection) new URL(url).openConnection();
                c.setConnectTimeout(8000);
                c.setReadTimeout(8000);
                c.setRequestProperty("User-Agent", "hermit-forge");
                int code = c.getResponseCode();
                InputStream in = code >= 400 ? c.getErrorStream() : c.getInputStream();
                StringBuilder sb = new StringBuilder();
                if (in != null) {
                    try (InputStream is = in) {
                        ByteArrayOutputStream buf = new ByteArrayOutputStream();
                        byte[] b = new byte[8192];
                        int n;
                        while ((n = is.read(b)) > 0) buf.write(b, 0, n);
                        sb.append(buf.toString("UTF-8"));
                    }
                }
                // A spec has no string functions, so the cap is what keeps
                // a 20MB page from bloating SharedPreferences: the first
                // 2000 characters are what a readout can show anyway.
                String body = sb.toString();
                result = code >= 400 ? "error: HTTP " + code
                        : body.length() > 2000 ? body.substring(0, 2000) : body;
            } catch (Exception e) {
                result = "error: " + e.getMessage();
            } finally {
                if (c != null) c.disconnect();
                fetching.set(false);
            }
            final String out = result;
            ui.post(() -> put(into, out, onChange));
        });
    }

    // ── plumbing ────────────────────────────────────────────────────

    /** Write one value into state and repaint — the only way a capability
     *  reports back. */
    private void put(String key, String value, Runnable onChange) {
        if (key == null || key.isEmpty()) return;
        try {
            state.put(key, value);
        } catch (Exception e) {
            Log.w(TAG, "device value for " + key, e);
            return;
        }
        if (onChange != null) onChange.run();
    }

    /** The app's state object, set by the renderer: a capability writes into
     *  the same map the spec reads from, so there is one source of truth. */
    private JSONObject state = new JSONObject();

    void bind(JSONObject s) {
        if (s != null) state = s;
    }

    /** Whether the app is currently allowed to install packages — used by
     *  the install action to explain itself instead of failing silently. */
    static boolean canInstall(Context ctx) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return true;
        return ctx.getPackageManager().canRequestPackageInstalls();
    }

    /** Ask the system for the install permission. It is a Settings screen,
     *  not a dialog: there is no callback, so the app says "go and allow
     *  it" and the user comes back. */
    void requestInstallPermission() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return;
        try {
            Intent i = new Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                    android.net.Uri.parse("package:" + ctx.getPackageName()));
            i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            ctx.startActivity(i);
        } catch (Exception e) {
            Log.w(TAG, "no unknown-apps settings", e);
        }
    }
}
