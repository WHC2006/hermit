package xyz.whcself.hermit;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;

/**
 * Keeps the single-process engine alive while a long turn or job runs.
 *
 * <p>The Activity owns the WebView only. When the user leaves mid-turn, this
 * foreground service holds the process and shows a notification that opens
 * the current session again. After the work finishes with the Activity
 * destroyed, the service stops the engine; the next cold start resumes from
 * disk via the store's current session pointer.
 *
 * <p>Pressing Home while the Activity stays in the back stack does
 * <em>not</em> stop the engine — only a finished Activity (or an explicit
 * stop) does, so the WebView is never left talking to a dead JNI session.
 */
public final class HermitService extends Service {

    static final String EXTRA_SESSION_ID = "xyz.whcself.hermit.SESSION_ID";

    private static final String TAG = "Hermit";
    private static final String CHANNEL_ID = "hermit_engine";
    private static final int NOTIF_ID = 1;
    /** Idle + Activity destroyed before releasing the engine. */
    private static final long IDLE_STOP_MS = 5_000L;

    private static final String ACTION_START = "xyz.whcself.hermit.action.START";
    private static final String ACTION_STOP = "xyz.whcself.hermit.action.STOP";
    private static final String ACTION_REFRESH = "xyz.whcself.hermit.action.REFRESH";

    /** True between MainActivity onCreate and onDestroy. */
    private static volatile boolean activityAlive;
    /** True while MainActivity is started (not stopped). */
    private static volatile boolean uiVisible;

    private final Handler handler = new Handler(Looper.getMainLooper());
    private final Runnable tick = this::onTick;
    private boolean foreground;
    private long idleDestroyedAt;

    static void setActivityAlive(boolean alive) {
        activityAlive = alive;
    }

    static void setUiVisible(boolean visible) {
        uiVisible = visible;
    }

    static void ensureRunning(Context ctx) {
        Intent i = new Intent(ctx, HermitService.class).setAction(ACTION_START);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            ctx.startForegroundService(i);
        } else {
            ctx.startService(i);
        }
    }

    static void refresh(Context ctx) {
        Intent i = new Intent(ctx, HermitService.class).setAction(ACTION_REFRESH);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            ctx.startForegroundService(i);
        } else {
            ctx.startService(i);
        }
    }

    /** Remove the FGS notification without stopping the engine. */
    static void stop(Context ctx) {
        ctx.stopService(new Intent(ctx, HermitService.class).setAction(ACTION_STOP));
    }

    @Override
    public void onCreate() {
        super.onCreate();
        ensureChannel();
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        String action = intent != null ? intent.getAction() : ACTION_START;
        if (ACTION_STOP.equals(action)) {
            handler.removeCallbacks(tick);
            stopForegroundCompat();
            stopSelf();
            return START_NOT_STICKY;
        }
        promoteForeground();
        idleDestroyedAt = 0;
        handler.removeCallbacks(tick);
        handler.post(tick);
        return START_STICKY;
    }

    @Override
    public void onDestroy() {
        handler.removeCallbacks(tick);
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    private void onTick() {
        boolean busy = Engine.isBusy();
        updateNotification(busy);
        /* Only release the engine once the Activity is gone. Home must not
         * kill JNI under a still-living WebView. */
        if (!busy && !activityAlive) {
            long now = SystemClock.uptimeMillis();
            if (idleDestroyedAt == 0) idleDestroyedAt = now;
            if (now - idleDestroyedAt >= IDLE_STOP_MS) {
                Log.i(TAG, "FGS: idle after Activity destroyed; releasing engine");
                Engine.stop();
                stopForegroundCompat();
                stopSelf();
                return;
            }
        } else {
            idleDestroyedAt = 0;
        }
        handler.postDelayed(tick, busy ? 1_500L : 2_000L);
    }

    private void promoteForeground() {
        Notification n = buildNotification(Engine.isBusy());
        if (Build.VERSION.SDK_INT >= 34) {
            startForeground(NOTIF_ID, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC);
        } else {
            startForeground(NOTIF_ID, n);
        }
        foreground = true;
    }

    private void stopForegroundCompat() {
        if (!foreground) return;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N) {
            stopForeground(STOP_FOREGROUND_REMOVE);
        } else {
            stopForeground(true);
        }
        foreground = false;
    }

    private void updateNotification(boolean busy) {
        NotificationManager nm = (NotificationManager) getSystemService(NOTIFICATION_SERVICE);
        if (nm != null) nm.notify(NOTIF_ID, buildNotification(busy));
    }

    private Notification buildNotification(boolean busy) {
        String sessionId = Engine.sessionId();
        String title = getString(R.string.fgs_title);
        String text = busy
                ? getString(R.string.fgs_text_busy)
                : getString(R.string.fgs_text_idle);

        Intent open = new Intent(this, MainActivity.class)
                .setAction(Intent.ACTION_MAIN)
                .addCategory(Intent.CATEGORY_LAUNCHER)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                        | Intent.FLAG_ACTIVITY_SINGLE_TOP
                        | Intent.FLAG_ACTIVITY_CLEAR_TOP);
        if (sessionId != null && !sessionId.isEmpty()) {
            open.putExtra(EXTRA_SESSION_ID, sessionId);
        }
        int piFlags = PendingIntent.FLAG_UPDATE_CURRENT;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
            piFlags |= PendingIntent.FLAG_IMMUTABLE;
        }
        PendingIntent content = PendingIntent.getActivity(this, 0, open, piFlags);

        Notification.Builder b;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            b = new Notification.Builder(this, CHANNEL_ID);
        } else {
            b = new Notification.Builder(this);
        }
        b.setContentTitle(title)
                .setContentText(text)
                .setSmallIcon(R.drawable.ic_stat_hermit)
                .setContentIntent(content)
                .setOngoing(true)
                .setOnlyAlertOnce(true)
                .setCategory(Notification.CATEGORY_SERVICE);
        if (sessionId != null && !sessionId.isEmpty()) {
            b.setSubText(sessionId.length() > 8 ? sessionId.substring(0, 8) : sessionId);
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP) {
            b.setVisibility(Notification.VISIBILITY_PUBLIC);
        }
        /* Hint when the UI is already up so the shade is less noisy mid-use. */
        if (uiVisible && !busy && Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            b.setContentText(getString(R.string.fgs_text_idle));
        }
        return b.build();
    }

    private void ensureChannel() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return;
        NotificationManager nm = (NotificationManager) getSystemService(NOTIFICATION_SERVICE);
        if (nm == null) return;
        NotificationChannel ch = new NotificationChannel(
                CHANNEL_ID,
                getString(R.string.fgs_channel_name),
                NotificationManager.IMPORTANCE_LOW);
        ch.setDescription(getString(R.string.fgs_channel_desc));
        ch.setShowBadge(false);
        nm.createNotificationChannel(ch);
    }
}
