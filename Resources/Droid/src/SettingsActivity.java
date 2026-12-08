/**
 *  SettingsActivity.java
 *  ONScripter-NEW
 *
 *  The Android-only options, and the version the app is running.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

package org.umineko_project.onscripter_ru;

import android.content.Intent;
import android.os.Bundle;
import android.widget.TextView;

import androidx.appcompat.app.AppCompatActivity;

import com.google.android.material.button.MaterialButton;
import com.google.android.material.materialswitch.MaterialSwitch;

import java.io.File;
import java.text.DateFormat;
import java.util.Date;

/**
 * Settings that belong to the Java layer rather than to the game.
 *
 * The game's own options live in its Config menu and are the same on every
 * platform; this screen is only for what Android adds. It opens as an activity
 * over whatever was in front, so the engine sees the same pause it sees when
 * the app is backgrounded, global data included.
 *
 * Three ways in, none of which costs anything on screen -- the engine owns the
 * whole canvas and modern Android has no menu key:
 * <ul>
 *   <li>Long-press the launcher icon ("Settings" shortcut). Works while the
 *       game is not in front.</li>
 *   <li>Settings &gt; Apps &gt; ONScripter-NEW, via the APPLICATION_PREFERENCES
 *       intent filter. Costs nothing, but few people look there.</li>
 *   <li>One finger held still on the game canvas for five seconds (see
 *       TouchInput). Three fingers are taken by OEM screenshot gestures on
 *       OnePlus and OPPO, and the edges belong to the system's back and
 *       navigation gestures.</li>
 * </ul>
 */
public class SettingsActivity extends AppCompatActivity {
    private static final String C = "SettingsActivity";

    private MaterialSwitch mUpdateSwitch;
    private MaterialButton mCheckNow;
    private TextView mUpdateStatus;
    private TextView mGameFolder;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Diag.i(C, "onCreate");
        setContentView(R.layout.activity_settings);

        TextView version = findViewById(R.id.settings_version);
        version.setText(getString(R.string.settings_version, BuildConfig.VERSION_NAME,
                BuildConfig.VERSION_CODE));

        mUpdateSwitch = findViewById(R.id.update_enabled);
        mCheckNow = findViewById(R.id.update_check_now);
        mUpdateStatus = findViewById(R.id.update_status);

        mUpdateSwitch.setChecked(UpdateCheck.isEnabled(this));
        mUpdateSwitch.setOnCheckedChangeListener((button, checked) -> {
            UpdateCheck.setEnabled(this, checked);
            refreshUpdateState();
        });

        mCheckNow.setOnClickListener(v -> checkNow());

        mGameFolder = findViewById(R.id.game_folder);
        MaterialButton changeFolder = findViewById(R.id.change_folder);
        changeFolder.setOnClickListener(v -> {
            Intent intent = new Intent(this, SetupActivity.class);
            intent.setAction(SetupActivity.ACTION_RECONFIGURE);
            startActivity(intent);
        });

        refreshUpdateState();
    }

    @Override
    protected void onResume() {
        super.onResume();
        // Here rather than in onCreate: "Change game folder" leaves this screen
        // for SetupActivity, and the path should be the new one on the way back.
        File root = GameStorage.getConfiguredRoot(this);
        if (root != null) {
            mGameFolder.setText(root.getAbsolutePath());
        } else {
            mGameFolder.setText(R.string.settings_no_game_folder);
        }
    }

    private void checkNow() {
        mCheckNow.setEnabled(false);
        mUpdateStatus.setText(R.string.update_checking);
        UpdateCheck.checkNow(this, release -> {
            mCheckNow.setEnabled(true);
            if (isFinishing() || isDestroyed()) {
                return;
            }
            if (release == null) {
                // Either current or unreachable; the distinction is not worth a
                // second message, and the stored time says when it last worked.
                mUpdateStatus.setText(R.string.update_none);
                return;
            }
            refreshUpdateState();
            UpdateCheck.showPrompt(this, release);
        });
    }

    private void refreshUpdateState() {
        mCheckNow.setEnabled(true);
        if (!UpdateCheck.isEnabled(this)) {
            // The switch is the privacy switch too: every check tells GitHub
            // this device's IP address.
            mUpdateStatus.setText(R.string.update_disabled);
            return;
        }
        long last = UpdateCheck.lastCheckMillis(this);
        if (last == 0) {
            mUpdateStatus.setText(R.string.update_never_checked);
            return;
        }
        String when = DateFormat.getDateTimeInstance(DateFormat.MEDIUM, DateFormat.SHORT)
                .format(new Date(last));
        mUpdateStatus.setText(getString(R.string.update_last_checked, when));
    }
}
