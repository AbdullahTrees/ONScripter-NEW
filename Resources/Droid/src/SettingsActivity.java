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
import android.hardware.input.InputManager;
import android.os.Bundle;
import android.view.KeyEvent;
import android.view.LayoutInflater;
import android.view.View;
import android.view.ViewGroup;
import android.widget.TextView;

import androidx.appcompat.app.AlertDialog;
import androidx.appcompat.app.AppCompatActivity;

import com.google.android.material.button.MaterialButton;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.materialswitch.MaterialSwitch;

import java.io.File;
import java.text.DateFormat;
import java.util.Date;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * Settings that belong to the Java layer rather than to the game: the update
 * check, controller bindings (see ControllerBindings) and the game folder.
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
    private TextView mControllerConnected;
    private ViewGroup mBindingRows;
    /** Shown only with a controller connected: nothing can be bound without one. */
    private View[] mControllerOnly;
    private Map<String, String> mBindings;
    private InputManager mInputManager;

    /** Keeps "Connected:" true while the screen is open and pads come and go. */
    private final InputManager.InputDeviceListener mDeviceListener =
            new InputManager.InputDeviceListener() {
                @Override
                public void onInputDeviceAdded(int deviceId) {
                    refreshController();
                }

                @Override
                public void onInputDeviceRemoved(int deviceId) {
                    refreshController();
                }

                @Override
                public void onInputDeviceChanged(int deviceId) {
                    refreshController();
                }
            };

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

        mControllerConnected = findViewById(R.id.controller_connected);
        mBindingRows = findViewById(R.id.controller_bindings);
        mInputManager = getSystemService(InputManager.class);
        mBindings = ControllerBindings.load(this);
        refreshBindings();
        MaterialButton resetBindings = findViewById(R.id.controller_reset);
        mControllerOnly = new View[] {
            findViewById(R.id.controller_explanation), mBindingRows, resetBindings,
        };
        resetBindings.setOnClickListener(v -> {
            ControllerBindings.reset(this);
            mBindings = ControllerBindings.load(this);
            refreshBindings();
        });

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
    protected void onPause() {
        if (mInputManager != null) {
            mInputManager.unregisterInputDeviceListener(mDeviceListener);
        }
        super.onPause();
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (mInputManager != null) {
            mInputManager.registerInputDeviceListener(mDeviceListener, null);
        }
        refreshController();
        // Here rather than in onCreate: "Change game folder" leaves this screen
        // for SetupActivity, and the path should be the new one on the way back.
        File root = GameStorage.getConfiguredRoot(this);
        if (root != null) {
            mGameFolder.setText(root.getAbsolutePath());
        } else {
            mGameFolder.setText(R.string.settings_no_game_folder);
        }
    }

    private void refreshController() {
        List<String> names = ControllerBindings.connectedControllers();
        for (View view : mControllerOnly) {
            view.setVisibility(names.isEmpty() ? View.GONE : View.VISIBLE);
        }
        if (names.isEmpty()) {
            mControllerConnected.setText(R.string.controller_none);
        } else {
            mControllerConnected.setText(getString(R.string.controller_connected,
                    String.join(", ", names)));
        }
        // What a binding shows depends on which buttons this controller has.
        refreshBindings();
    }

    /**
     * One row per action, showing the buttons bound to it. With a controller
     * connected, only buttons it actually has are shown: an action bound to a
     * button the pad lacks reads "Not set" until the player picks another.
     */
    private void refreshBindings() {
        mBindingRows.removeAllViews();
        Set<String> available = ControllerBindings.availableButtons();
        String[] labels = buttonLabels();
        LayoutInflater inflater = LayoutInflater.from(this);
        for (String action : ControllerBindings.ACTIONS) {
            View row = inflater.inflate(R.layout.item_binding, mBindingRows, false);
            ((TextView) row.findViewById(R.id.binding_action)).setText(actionLabel(action));

            List<String> buttons = ControllerBindings.buttonsFor(mBindings, action);
            StringBuilder shown = new StringBuilder();
            for (String button : buttons) {
                if (available != null && !available.contains(button)) {
                    continue;
                }
                if (shown.length() > 0) {
                    shown.append(", ");
                }
                shown.append(buttonLabel(button, labels));
            }
            ((TextView) row.findViewById(R.id.binding_button)).setText(
                    shown.length() > 0 ? shown.toString() : getString(R.string.controller_unbound));

            row.setOnClickListener(v -> askForButton(action));
            mBindingRows.addView(row);
        }
    }

    /**
     * Waits for a controller button and binds it to the action.
     *
     * Only presses from a controller count, so the phone's own Back still
     * closes the dialog. The D-pad is left alone, both because it is not
     * rebindable and so a controller can still reach Cancel and Clear.
     */
    private void askForButton(String action) {
        AlertDialog dialog = new MaterialAlertDialogBuilder(this)
                .setTitle(getString(R.string.controller_press_title, getString(actionLabel(action))))
                .setMessage(R.string.controller_press_body)
                .setNegativeButton(R.string.controller_cancel, null)
                .setNeutralButton(R.string.controller_unbind, (d, which) -> {
                    for (String button : ControllerBindings.buttonsFor(mBindings, action)) {
                        mBindings.put(button, "none");
                    }
                    ControllerBindings.save(this, mBindings);
                    refreshBindings();
                })
                .create();
        dialog.setOnKeyListener((d, keyCode, event) -> {
            if (!ControllerBindings.isFromController(event)) {
                return false;
            }
            String button = ControllerBindings.buttonForKeyCode(keyCode);
            if (button == null) {
                if (isDpad(keyCode)) {
                    // Left to the dialog, so a controller can reach Cancel and Clear.
                    return false;
                }
                // A trigger or a button SDL has no name for: say so rather
                // than appear to ignore the press.
                if (event.getAction() == KeyEvent.ACTION_UP) {
                    ((AlertDialog) d).setMessage(getString(R.string.controller_press_unknown));
                }
                return true;
            }
            // Bind on the release, so the press that started this is not seen
            // by whatever is focused once the dialog closes.
            if (event.getAction() == KeyEvent.ACTION_UP) {
                Diag.i(C, "controller: " + button + " -> " + action);
                ControllerBindings.bind(mBindings, button, action);
                ControllerBindings.save(this, mBindings);
                refreshBindings();
                d.dismiss();
            }
            return true;
        });
        dialog.show();
    }

    private static boolean isDpad(int keyCode) {
        return keyCode == KeyEvent.KEYCODE_DPAD_UP || keyCode == KeyEvent.KEYCODE_DPAD_DOWN
                || keyCode == KeyEvent.KEYCODE_DPAD_LEFT || keyCode == KeyEvent.KEYCODE_DPAD_RIGHT;
    }

    private static int actionLabel(String action) {
        switch (action) {
            case "advance":
                return R.string.action_advance;
            case "back":
                return R.string.action_back;
            case "menu":
                return R.string.action_menu;
            case "jump":
                return R.string.action_jump;
            case "backlog":
                return R.string.action_backlog;
            case "skip":
                return R.string.action_skip;
            case "auto":
                return R.string.action_auto;
            case "mute":
                return R.string.action_mute;
            default:
                return R.string.action_screenshot;
        }
    }

    /** A button's name as printed on the connected controller. */
    private String buttonLabel(String button, String[] labels) {
        int index = ControllerBindings.indexOf(button);
        return index >= 0 && index < labels.length ? labels[index] : button;
    }

    private String[] buttonLabels() {
        switch (ControllerBindings.family()) {
            case PLAYSTATION:
                return getResources().getStringArray(R.array.buttons_playstation);
            case NINTENDO:
                return getResources().getStringArray(R.array.buttons_nintendo);
            default:
                return getResources().getStringArray(R.array.buttons_xbox);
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
