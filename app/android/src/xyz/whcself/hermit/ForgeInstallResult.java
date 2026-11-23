package xyz.whcself.hermit;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageInstaller;
import android.util.Log;
import android.widget.Toast;

/**
 * The other half of {@link ForgeInstall}: the platform reports the outcome
 * of a session here.
 *
 * <p>A {@link PackageInstaller} commit is asynchronous and the reply arrives
 * as a broadcast, whether or not this app is in the foreground — the
 * user may have gone to the launcher while the confirmation dialog was up.
 * Without a receiver the result would go into the void and a failed install
 * would look exactly like a successful one.
 *
 * <p>The receiver is not exported (a manifest receiver with an explicit
 * component is only reachable from inside the app), and it only reports: it
 * has no state to corrupt.
 */
public class ForgeInstallResult extends BroadcastReceiver {

    static final String ACTION = "xyz.whcself.hermit.FORGE_INSTALL_RESULT";
    private static final String TAG = "Hermit";

    @Override
    public void onReceive(Context ctx, Intent intent) {
        if (intent == null) return;
        int status = intent.getIntExtra(PackageInstaller.EXTRA_STATUS,
                PackageInstaller.STATUS_FAILURE);
        String pkg = intent.getStringExtra(PackageInstaller.EXTRA_PACKAGE_NAME);
        if (status == PackageInstaller.STATUS_PENDING_USER_ACTION) {
            // The platform wants the user to confirm (or to allow installs
            // from this app). It hands over the intent that does it, and
            // that intent is an Activity: it has to be started from the
            // main thread with NEW_TASK.
            Intent confirm = intent.getParcelableExtra(Intent.EXTRA_INTENT);
            if (confirm != null) {
                confirm.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                try {
                    ctx.startActivity(confirm);
                } catch (Exception e) {
                    Log.w(TAG, "no installer confirmation", e);
                }
            }
            return;
        }
        String msg = intent.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE);
        if (status == PackageInstaller.STATUS_SUCCESS) {
            Log.i(TAG, "forge install: " + pkg + " installed");
            Toast.makeText(ctx, "已安装 " + (pkg == null ? "" : pkg), Toast.LENGTH_SHORT)
                    .show();
        } else {
            Log.w(TAG, "forge install: " + pkg + " failed: " + msg);
            Toast.makeText(ctx, "安装失败：" + (msg == null ? "未知原因" : msg),
                    Toast.LENGTH_LONG).show();
        }
    }
}
