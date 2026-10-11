package xyz.whcself.cstagent;

import android.content.ActivityNotFoundException;
import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.provider.OpenableColumns;
import android.provider.Settings;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;

/* What the user picks in the system file chooser comes back as a content://
 * URI, and the engine opens files by path -- so the bytes are copied into the
 * app's own directory first. That copy needs no permission at all (the grant
 * travels with the URI), which is what makes picking work on a phone that
 * grants nothing else.
 *
 * The "all files access" below is a different thing: it is what lets the
 * engine read /sdcard by path afterwards (a model that opens a file the user
 * names rather than picks). Android 11+ has no runtime dialog for it -- only
 * the Settings screen -- so it is a request, not a demand: everything works
 * without it, one file at a time.
 *
 * Qt swallows a Java exception (it comes back as a null object), so every
 * method catches its own and answers with a reason instead.
 */
public final class AttachFile {
    private AttachFile() {}

    private static final long MAX_BYTES = 256L * 1024 * 1024;

    public static boolean isContent(String s) {
        return s != null && s.startsWith("content:");
    }

    /* content://<uri> -> the path of a copy inside destDir; "" when the string
     * is already a path; "error: ..." when the copy failed. */
    public static String materialize(Context ctx, String pathOrUri, String destDir) {
        if (pathOrUri == null || pathOrUri.isEmpty())
            return "error: no file was picked";
        if (!isContent(pathOrUri))
            return "";
        try {
            if (ctx == null)
                return "error: no Android context";
            final Uri uri = Uri.parse(pathOrUri);
            String name = displayName(ctx, uri);
            if (name == null || name.trim().isEmpty())
                name = uri.getLastPathSegment();
            name = sanitize(name);
            File dir = new File(destDir);
            if (!dir.isDirectory() && !dir.mkdirs())
                return "error: cannot use " + destDir;
            File out = unique(dir, name);
            final ContentResolver cr = ctx.getContentResolver();
            final InputStream in = cr.openInputStream(uri);
            if (in == null)
                return "error: the picker gave no data for that file";
            long total = 0;
            try {
                final OutputStream os = new FileOutputStream(out);
                try {
                    final byte[] buf = new byte[64 * 1024];
                    int n;
                    while ((n = in.read(buf)) > 0) {
                        total += n;
                        if (total > MAX_BYTES) {
                            os.close();
                            in.close();
                            out.delete();
                            return "error: that file is larger than 256 MB";
                        }
                        os.write(buf, 0, n);
                    }
                } finally {
                    os.close();
                }
            } finally {
                in.close();
            }
            if (total == 0) {
                out.delete();
                return "error: that file is empty";
            }
            return out.getAbsolutePath();
        } catch (Throwable t) {
            return "error: cannot read the picked file: " + t;
        }
    }

    /* Android 11+ keeps "all files access" in a special app-op; older systems
     * have no such gate. */
    public static boolean hasAllFilesAccess(Context ctx) {
        try {
            if (Build.VERSION.SDK_INT < 30)
                return true;
            return Environment.isExternalStorageManager();
        } catch (Throwable t) {
            return false;
        }
    }

    /* The Settings screen Android requires for it. "" when it was opened. */
    public static String requestAllFilesAccess(Context ctx) {
        try {
            if (Build.VERSION.SDK_INT < 30 || ctx == null)
                return "";
            if (Environment.isExternalStorageManager())
                return "";
            final Intent intent = new Intent(
                    Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                    Uri.parse("package:" + ctx.getPackageName()));
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            try {
                ctx.startActivity(intent);
            } catch (ActivityNotFoundException notFound) {
                final Intent all = new Intent(
                        Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION);
                all.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                ctx.startActivity(all);
            }
            return "";
        } catch (Throwable t) {
            return "cannot open the storage settings: " + t;
        }
    }

    private static String displayName(Context ctx, Uri uri) {
        Cursor c = null;
        try {
            c = ctx.getContentResolver().query(uri,
                    new String[] { OpenableColumns.DISPLAY_NAME }, null, null,
                    null);
            if (c != null && c.moveToFirst()) {
                final int i = c.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                if (i >= 0)
                    return c.getString(i);
            }
        } catch (Throwable ignored) {
            /* fall back to the last path segment */
        } finally {
            if (c != null)
                c.close();
        }
        return null;
    }

    /* A plain file name: no separators, no traversal, no control bytes. */
    private static String sanitize(String name) {
        if (name == null || name.isEmpty())
            return "picked.bin";
        final StringBuilder b = new StringBuilder();
        for (int i = 0; i < name.length() && b.length() < 120; i++) {
            final char ch = name.charAt(i);
            if (ch == '/' || ch == '\\' || ch < 0x20)
                b.append('_');
            else
                b.append(ch);
        }
        String s = b.toString();
        while (s.startsWith("."))
            s = s.substring(1);
        if (s.isEmpty())
            return "picked.bin";
        return s;
    }

    private static File unique(File dir, String name) {
        File f = new File(dir, name);
        if (!f.exists())
            return f;
        final int dot = name.lastIndexOf('.');
        final String stem = dot > 0 ? name.substring(0, dot) : name;
        final String ext = dot > 0 ? name.substring(dot) : "";
        for (int i = 2; i < 1000; i++) {
            f = new File(dir, stem + "-" + i + ext);
            if (!f.exists())
                return f;
        }
        return f;
    }
}
