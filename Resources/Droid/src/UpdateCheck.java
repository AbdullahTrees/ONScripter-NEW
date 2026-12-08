/**
 *  UpdateCheck.java
 *  ONScripter-NEW
 *
 *  Weekly look at the latest GitHub release, and the prompt it raises.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

package org.umineko_project.onscripter_ru;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;

import com.google.android.material.dialog.MaterialAlertDialogBuilder;

import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;

/**
 * Android users install the APK by hand, so they fall behind releases that a
 * store would have pushed. This asks GitHub for the latest release at most once
 * a week and, when there is a newer one, offers the download page.
 *
 * Everything here is Java. The engine is not involved and does not need to be:
 * the check runs on its own thread and the prompt is an ordinary dialog over
 * the game canvas, which does not pause the activity or disturb the surface.
 *
 * Nothing is installed by this class. The prompt opens the release page in a
 * browser and the system installer takes over, so the app needs no install
 * permission and cannot fail halfway through replacing itself. In-app
 * installation would need REQUEST_INSTALL_PACKAGES, the user's "install unknown
 * apps" grant, and a signing-certificate check -- Android refuses an update
 * signed with a different key, so a self-signed build would fail at the end of
 * a download rather than at the start.
 */
final class UpdateCheck {
    private static final String C = "UpdateCheck";

    private static final String PREFS = "update";
    private static final String KEY_ENABLED = "enabled";
    private static final String KEY_LAST_CHECK = "last_check_ms";
    private static final String KEY_LAST_RESULT = "last_result_tag";

    private static final long WEEK_MS = 7L * 24 * 60 * 60 * 1000;
    private static final int TIMEOUT_MS = 15000;
    /** A release body is free text; keep the dialog from becoming a document. */
    private static final int MAX_NOTES_CHARS = 2000;

    private UpdateCheck() {
    }

    /** What a finished check found, or null when there is nothing newer. */
    static final class Release {
        final String version;
        final String notes;
        final String pageUrl;

        Release(String version, String notes, String pageUrl) {
            this.version = version;
            this.notes = notes;
            this.pageUrl = pageUrl;
        }
    }

    static boolean isEnabled(Context context) {
        return prefs(context).getBoolean(KEY_ENABLED, true);
    }

    static void setEnabled(Context context, boolean enabled) {
        prefs(context).edit().putBoolean(KEY_ENABLED, enabled).apply();
        Diag.i(C, "update check " + (enabled ? "enabled" : "disabled"));
    }

    /** Human-readable state for the settings screen. */
    static long lastCheckMillis(Context context) {
        return prefs(context).getLong(KEY_LAST_CHECK, 0);
    }

    /**
     * Run a check if one is due, then hand any newer release to {@code onFound}
     * on the main thread. Does nothing at all when the check is switched off,
     * when one ran within the last seven days, or on a debug build.
     *
     * <p>A debug build is skipped because it carries a development version name
     * that need not compare sensibly against a release tag, and because the APK
     * it would be offered cannot install over it anyway.
     */
    static void maybeCheck(Context context, java.util.function.Consumer<Release> onFound) {
        if (BuildConfig.DEBUG) {
            Diag.i(C, "debug build, skipping update check");
            return;
        }
        if (!isEnabled(context)) {
            Diag.i(C, "update check is switched off");
            return;
        }
        long since = System.currentTimeMillis() - lastCheckMillis(context);
        if (since < WEEK_MS) {
            Diag.i(C, "checked " + (since / (60 * 60 * 1000)) + "h ago, not due");
            return;
        }
        checkNow(context, onFound);
    }

    /**
     * Check regardless of when the last one ran. This is what the settings
     * screen's button calls; it still records the time, so an explicit check
     * also postpones the next automatic one.
     */
    static void checkNow(Context context, java.util.function.Consumer<Release> onFound) {
        Context app = context.getApplicationContext();
        new Thread(() -> {
            Release found = fetch(app);
            new Handler(Looper.getMainLooper()).post(() -> onFound.accept(found));
        }, "update-check").start();
    }

    /**
     * Ask GitHub for the latest release. Returns null for "nothing newer" and
     * for every failure alike: a check that cannot reach the network is not an
     * event the player needs told about, it just waits for the next window.
     */
    private static Release fetch(Context context) {
        HttpURLConnection connection = null;
        try {
            URL url = new URL("https://api.github.com/repos/"
                    + BuildConfig.UPDATE_REPO + "/releases/latest");
            connection = (HttpURLConnection) url.openConnection();
            connection.setConnectTimeout(TIMEOUT_MS);
            connection.setReadTimeout(TIMEOUT_MS);
            connection.setRequestProperty("Accept", "application/vnd.github+json");
            // GitHub wants a User-Agent. It identifies the app, nothing about
            // the device or the person running it.
            connection.setRequestProperty("User-Agent", "ONScripter-NEW-update-check");

            int status = connection.getResponseCode();
            if (status != HttpURLConnection.HTTP_OK) {
                Diag.w(C, "release API returned " + status);
                return null;
            }

            StringBuilder body = new StringBuilder();
            try (BufferedReader reader = new BufferedReader(
                    new InputStreamReader(connection.getInputStream(), StandardCharsets.UTF_8))) {
                String line;
                while ((line = reader.readLine()) != null) {
                    body.append(line).append('\n');
                }
            }

            JSONObject release = new JSONObject(body.toString());
            String tag = release.optString("tag_name", "");
            String notes = release.optString("body", "");
            String page = release.optString("html_url", "");
            if (tag.isEmpty() || page.isEmpty()) {
                Diag.w(C, "release API gave no tag or page URL");
                return null;
            }

            // Record the time whatever the verdict: a reachable server that
            // says "you are current" is a completed check.
            prefs(context).edit()
                    .putLong(KEY_LAST_CHECK, System.currentTimeMillis())
                    .putString(KEY_LAST_RESULT, tag)
                    .apply();

            String latest = stripTagPrefix(tag);
            String installed = BuildConfig.VERSION_NAME;
            if (compareVersions(latest, installed) <= 0) {
                Diag.i(C, "installed " + installed + " is current against " + latest);
                return null;
            }

            Diag.i(C, "update available: " + installed + " -> " + latest);
            return new Release(latest, trimNotes(notes), page);
        } catch (Exception e) {
            // Any failure -- no network, DNS, TLS, malformed JSON -- is the
            // same outcome: wait for the next window.
            Diag.w(C, "update check failed: " + e, e);
            return null;
        } finally {
            if (connection != null) {
                connection.disconnect();
            }
        }
    }

    /** Release tags are written `v1.10`; versionName is not. */
    private static String stripTagPrefix(String tag) {
        String trimmed = tag.trim();
        if (!trimmed.isEmpty() && (trimmed.charAt(0) == 'v' || trimmed.charAt(0) == 'V')) {
            return trimmed.substring(1);
        }
        return trimmed;
    }

    /**
     * Compare dotted versions a part at a time, as numbers.
     *
     * A string comparison gets this wrong in the one case that matters: "1.10"
     * sorts before "1.9" because '1' < '9'. Anything that is not a number
     * compares as zero rather than throwing, so a tag like `1.11-rc1` is
     * treated as 1.11 instead of failing the check outright.
     *
     * @return negative when {@code left} is older, positive when newer, zero when equal.
     */
    static int compareVersions(String left, String right) {
        String[] l = left.split("[.\\-+]");
        String[] r = right.split("[.\\-+]");
        int parts = Math.max(l.length, r.length);
        for (int i = 0; i < parts; i++) {
            int a = i < l.length ? parseOrZero(l[i]) : 0;
            int b = i < r.length ? parseOrZero(r[i]) : 0;
            if (a != b) {
                return a < b ? -1 : 1;
            }
        }
        return 0;
    }

    private static int parseOrZero(String part) {
        try {
            return Integer.parseInt(part.trim());
        } catch (NumberFormatException e) {
            return 0;
        }
    }

    private static String trimNotes(String notes) {
        String text = notes == null ? "" : notes.trim();
        if (text.length() <= MAX_NOTES_CHARS) {
            return text;
        }
        return text.substring(0, MAX_NOTES_CHARS).trim() + "\n…";
    }

    /**
     * Show the prompt over whatever the activity is drawing, game canvas
     * included. A dialog is a window of its own, so the activity is not paused
     * and the engine keeps its surface; the player loses input to the game
     * while it is up and gets it straight back on dismiss.
     */
    static void showPrompt(Activity activity, Release release) {
        if (activity.isFinishing() || activity.isDestroyed()) {
            return;
        }
        CharSequence body = release.notes.isEmpty()
                ? activity.getString(R.string.update_body_fallback)
                : release.notes;

        new MaterialAlertDialogBuilder(activity)
                .setTitle(activity.getString(R.string.update_title, release.version))
                .setMessage(body)
                .setPositiveButton(R.string.update_now, (dialog, which) -> openPage(activity, release))
                .setNegativeButton(R.string.update_later, null)
                .show();
    }

    private static void openPage(Activity activity, Release release) {
        Intent intent = new Intent(Intent.ACTION_VIEW, Uri.parse(release.pageUrl));
        intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        try {
            activity.startActivity(intent);
        } catch (android.content.ActivityNotFoundException e) {
            Diag.w(C, "no browser to open " + release.pageUrl, e);
        }
    }

    private static SharedPreferences prefs(Context context) {
        return context.getApplicationContext().getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }
}
