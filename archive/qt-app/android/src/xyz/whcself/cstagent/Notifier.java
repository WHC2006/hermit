package xyz.whcself.cstagent;

import android.app.Notification;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;

/**
 * The notification behind the engine's notification_send tool.
 *
 * It lives in Java because a Java exception is invisible to C++ by the time
 * Qt's JNI wrapper is done with the call: Notification.Builder.build() can
 * throw (a small icon Android refuses, a channel it does not know) and the
 * JNI call then simply returns null -- the tool could only say "failed, no
 * exception detail" on a device where the phone's own shade never saw
 * anything. Catching it here turns the failure into the line the tool shows.
 *
 * Called from app/src/platform/android/AndroidTools.cpp through QJniObject.
 * androiddeployqt copies this file with the rest of the package source
 * (QT_ANDROID_PACKAGE_SOURCE_DIR, app/android/) and Qt's Gradle template adds
 * "src" to java.srcDirs, so no build script change is needed for a file
 * added here.
 */
public final class Notifier {
    private Notifier() {}

    /**
     * Post one notification. An empty channelId means an API below 26, which
     * has no channels. Returns "" when it went out, the Java failure
     * otherwise (class name and message), so the tool result can name it.
     */
    public static String post(Context ctx, String channelId, String title,
                              String text, int iconId, Intent tap, int id) {
        try {
            Notification.Builder builder = channelId == null || channelId.isEmpty()
                    ? new Notification.Builder(ctx)
                    : new Notification.Builder(ctx, channelId);
            builder.setContentTitle(title).setContentText(text).setSmallIcon(iconId);
            if (tap != null) {
                tap.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                        | Intent.FLAG_ACTIVITY_CLEAR_TOP);
                PendingIntent pending = PendingIntent.getActivity(
                        ctx, 0, tap,
                        PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
                builder.setContentIntent(pending);
            }
            NotificationManager manager = (NotificationManager)
                    ctx.getSystemService(Context.NOTIFICATION_SERVICE);
            if (manager == null)
                return "no NotificationManager";
            manager.notify(id, builder.build());
            return "";
        } catch (Throwable t) {
            String message = t.getMessage();
            return t.getClass().getSimpleName()
                    + (message == null || message.isEmpty() ? "" : ": " + message);
        }
    }
}
