package xyz.whcself.cstagent;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.IBinder;
import android.os.PowerManager;

/**
 * The service that keeps a turn running while the app is not on screen.
 *
 * A phone freezes an app it cannot see (and may kill it), so a turn that takes
 * minutes -- a build, a long web fetch, a provider that thinks -- dies in the
 * pocket. While one is going, AgentCore::send() starts this service through
 * app::holdForeground(); being a foreground service makes the process one
 * Android does not touch, and the partial wake lock keeps the CPU awake with
 * the screen off. turnFinished() stops it again (app::releaseForeground()), so
 * the permanent notification exists exactly as long as the work does.
 *
 * Started with an explicit component (AndroidTools.cpp builds the Intent), no
 * intent filter: nothing outside the app can start it.
 */
public class CstService extends Service {
    /** Same channel the notification_send tool uses: one place in settings. */
    private static final String CHANNEL_ID = "cst-agent";
    private static final int NOTE_ID = 2;
    private static final String ACTION_STOP = "xyz.whcself.cstagent.STOP";
    /** A turn that runs longer than this is stuck; the lock must not outlive it. */
    private static final long WAKE_LOCK_TIMEOUT_MS = 30 * 60 * 1000L;

    private PowerManager.WakeLock wake;

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent != null && ACTION_STOP.equals(intent.getAction())) {
            stopEverything();
            return START_NOT_STICKY;
        }
        String text = intent == null ? null : intent.getStringExtra("text");
        try {
            startForeground(NOTE_ID, buildNote(text));
        } catch (Throwable t) {
            /* Android 12+ refuses a foreground start from the background: the
             * turn then simply runs without the protection rather than not at
             * all. Nothing to show the user here -- the turn's own result is
             * what matters. */
            stopSelf();
            return START_NOT_STICKY;
        }
        acquireWake();
        return START_NOT_STICKY;
    }

    @Override
    public void onDestroy() {
        releaseWake();
        super.onDestroy();
    }

    private void stopEverything() {
        releaseWake();
        if (Build.VERSION.SDK_INT >= 24)
            stopForeground(STOP_FOREGROUND_REMOVE);
        else
            stopForeground(true);
        stopSelf();
    }

    private void acquireWake() {
        try {
            if (wake == null) {
                PowerManager pm =
                        (PowerManager) getSystemService(Context.POWER_SERVICE);
                if (pm == null)
                    return;
                wake = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK,
                                      "cst-agent:turn");
                wake.setReferenceCounted(false);
            }
            wake.acquire(WAKE_LOCK_TIMEOUT_MS);
        } catch (Throwable ignored) {
            /* no wake lock: the turn still runs while the screen is on */
        }
    }

    private void releaseWake() {
        try {
            if (wake != null && wake.isHeld())
                wake.release();
        } catch (Throwable ignored) {
        }
    }

    /** "the agent is working: <first line of the prompt>", tapping opens it. */
    private Notification buildNote(String text) {
        Context ctx = getApplicationContext();
        NotificationManager manager =
                (NotificationManager) ctx.getSystemService(Context.NOTIFICATION_SERVICE);
        if (manager != null && Build.VERSION.SDK_INT >= 26) {
            NotificationChannel channel = new NotificationChannel(
                    CHANNEL_ID, "CST-agent", NotificationManager.IMPORTANCE_LOW);
            channel.setDescription("A turn is running");
            manager.createNotificationChannel(channel);
        }
        Notification.Builder builder = Build.VERSION.SDK_INT >= 26
                ? new Notification.Builder(ctx, CHANNEL_ID)
                : new Notification.Builder(ctx);
        builder.setContentTitle("CST-agent is working")
                .setSmallIcon(smallIcon())
                .setOngoing(true)
                .setShowWhen(false);
        if (text != null && !text.isEmpty())
            builder.setContentText(text);
        Intent open = ctx.getPackageManager().getLaunchIntentForPackage(ctx.getPackageName());
        if (open != null) {
            open.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TOP);
            builder.setContentIntent(PendingIntent.getActivity(ctx, 0, open,
                    PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT));
        }
        return builder.build();
    }

    /** A framework drawable first (the same order the tool uses), then the app's. */
    private int smallIcon() {
        int icon = getResources().getIdentifier("ic_dialog_info", "drawable", "android");
        if (icon == 0)
            icon = getResources().getIdentifier("stat_notify_chat", "drawable", "android");
        if (icon == 0)
            icon = getApplicationInfo().icon;
        return icon;
    }
}
