package xyz.whcself.hermit;

import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageInstaller;
import android.net.Uri;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.util.Log;
import android.widget.Toast;

import java.io.File;
import java.io.FileInputStream;
import java.io.InputStream;
import java.io.OutputStream;

/**
 * Installs a forged APK through the platform's own installer.
 *
 * <p>This exists because the engine's install path cannot work on Android:
 * {@code cst_forge_cli_install()} spawns {@code adb} on a desktop, and there
 * is no adb inside the app's sandbox — the app <em>is</em> the device side.
 * The C library therefore takes a host callback (see
 * {@code cst_forge_set_installer}), and this is that callback.
 *
 * <p>It is deliberately <b>not</b> {@code ACTION_VIEW} on a
 * {@code content://} URI: that opens the "open with" chooser, because on a
 * tablet a dozen apps claim the APK MIME type. A {@link PackageInstaller}
 * session goes straight to the system installer's confirmation dialog, which
 * is the one thing that can actually install.
 *
 * <p>What happens after that belongs to the platform. On a first install the
 * device asks whether this app may install unknown apps; that is the owner's
 * decision, not something an app can skip, so {@link #install} reports "handed
 * over" rather than "done" and the result arrives later at
 * {@link ForgeInstallResult}.
 */
final class ForgeInstall {

    private static final String TAG = "Hermit";

    private final Context ctx;
    private final Handler ui = new Handler(Looper.getMainLooper());

    ForgeInstall(Context ctx) {
        this.ctx = ctx;
    }

    /**
     * Called from the engine's thread (not the main thread) with the APK's
     * path. Returns 0 when the installer was started.
     */
    int install(String apkPath) {
        File src = new File(apkPath == null ? "" : apkPath);
        if (!src.isFile()) {
            Log.w(TAG, "forge install: no such APK " + apkPath);
            return 1;
        }
        // Android 8+ gates installs behind a per-app permission that only
        // Settings can grant. Asking for it opens the right screen; the user
        // comes back and taps 安装 again.
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O
                && !ctx.getPackageManager().canRequestPackageInstalls()) {
            ui.post(() -> {
                Toast.makeText(ctx, "请先允许 Hermit 安装应用", Toast.LENGTH_LONG).show();
                try {
                    Intent i = new Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                            Uri.parse("package:" + ctx.getPackageName()));
                    i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                    ctx.startActivity(i);
                } catch (Exception e) {
                    Log.w(TAG, "no unknown-apps settings", e);
                }
            });
            return 1;
        }
        try {
            PackageInstaller pi = ctx.getPackageManager().getPackageInstaller();
            PackageInstaller.SessionParams p =
                    new PackageInstaller.SessionParams(
                            PackageInstaller.SessionParams.MODE_FULL_INSTALL);
            int id = pi.createSession(p);
            try (PackageInstaller.Session s = pi.openSession(id)) {
                try (InputStream in = new FileInputStream(src);
                     OutputStream out = s.openWrite("forge.apk", 0, src.length())) {
                    byte[] buf = new byte[16 * 1024];
                    int n;
                    while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
                }
                s.commit(PendingIntent.getBroadcast(ctx, id,
                        new Intent(ctx, ForgeInstallResult.class)
                                .setAction(ForgeInstallResult.ACTION),
                        PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_MUTABLE)
                        .getIntentSender());
            }
            return 0;
        } catch (Exception e) {
            Log.w(TAG, "forge install: the installer refused " + apkPath, e);
            ui.post(() -> Toast.makeText(ctx, "安装失败：" + e.getMessage(),
                    Toast.LENGTH_LONG).show());
            return 1;
        }
    }
}
