/**
 *  ControllerBindings.java
 *  ONScripter-NEW
 *
 *  Which controller button performs which game action, as the player set it
 *  in the settings screen, and the pad-map option that hands it to the engine.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

package org.umineko_project.onscripter_ru;

import android.content.Context;
import android.content.SharedPreferences;
import android.view.InputDevice;
import android.view.KeyEvent;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * Controller bindings for the engine's InputActions.
 *
 * The engine owns the defaults (JoystickController::transGamepadButton in
 * Engine/Components/Joystick.cpp); DEFAULTS below mirrors them so the settings
 * screen can show what a button does before the player has changed anything.
 * Only the differences from the defaults are stored and passed on, as the
 * named pad-map option ("x:menu,y:none"), which the engine lays over its own
 * table. So a binding the player never touched keeps following the engine,
 * and an empty map means "engine defaults".
 *
 * Buttons are SDL's gamepad button names, which are positional: "a" is the
 * bottom face button whatever is printed on it. The directions are not
 * rebindable, and neither are the triggers, which SDL reports on Android as
 * misc1 and an unnamed button rather than as triggers.
 */
final class ControllerBindings {
    private static final String PREFS = "controller";
    private static final String KEY_MAP = "pad_map";

    /** The rebindable buttons, in the order the settings screen lists them. */
    static final String[] BUTTONS = {
        "a", "b", "x", "y", "leftshoulder", "rightshoulder",
        "leftstick", "rightstick", "start", "back", "guide",
    };

    /** The actions a button can be bound to, in display order. Names match InputAction. */
    static final String[] ACTIONS = {
        "advance", "back", "menu", "jump", "backlog", "skip", "auto", "mute", "screenshot",
    };

    /** Mirrors the engine's default gamepad table. */
    private static final Map<String, String> DEFAULTS = new LinkedHashMap<>();

    static {
        DEFAULTS.put("a", "advance");
        DEFAULTS.put("b", "back");
        DEFAULTS.put("x", "jump");
        DEFAULTS.put("y", "backlog");
        DEFAULTS.put("leftshoulder", "auto");
        DEFAULTS.put("rightshoulder", "skip");
        DEFAULTS.put("leftstick", "none");
        DEFAULTS.put("rightstick", "none");
        DEFAULTS.put("start", "menu");
        DEFAULTS.put("back", "mute");
        DEFAULTS.put("guide", "screenshot");
    }

    private ControllerBindings() {
    }

    /** The engine's defaults, as a map the caller may change. */
    static Map<String, String> defaults() {
        return new LinkedHashMap<>(DEFAULTS);
    }

    /** Every rebindable button and what it does now, defaults filled in. */
    static Map<String, String> load(Context context) {
        Map<String, String> bindings = defaults();
        String stored = prefs(context).getString(KEY_MAP, "");
        for (String entry : stored.split(",")) {
            int colon = entry.indexOf(':');
            if (colon <= 0) {
                continue;
            }
            String button = entry.substring(0, colon);
            if (bindings.containsKey(button)) {
                bindings.put(button, entry.substring(colon + 1));
            }
        }
        return bindings;
    }

    /** Stores only what differs from the defaults. */
    static void save(Context context, Map<String, String> bindings) {
        prefs(context).edit().putString(KEY_MAP, toPadMap(bindings)).apply();
    }

    static void reset(Context context) {
        prefs(context).edit().remove(KEY_MAP).apply();
    }

    /**
     * Binds a button to an action. The action's other buttons are unbound, so
     * the player's choice replaces the old button rather than adding a second.
     */
    static void bind(Map<String, String> bindings, String button, String action) {
        for (Map.Entry<String, String> entry : bindings.entrySet()) {
            if (entry.getValue().equals(action)) {
                entry.setValue("none");
            }
        }
        bindings.put(button, action);
    }

    /** The buttons bound to an action, in BUTTONS order. */
    static List<String> buttonsFor(Map<String, String> bindings, String action) {
        List<String> buttons = new ArrayList<>();
        for (String button : BUTTONS) {
            if (action.equals(bindings.get(button))) {
                buttons.add(button);
            }
        }
        return buttons;
    }

    /** The pad-map option value for the engine; empty when nothing was changed. */
    static String toPadMap(Map<String, String> bindings) {
        StringBuilder map = new StringBuilder();
        for (String button : BUTTONS) {
            String action = bindings.get(button);
            if (action == null || action.equals(DEFAULTS.get(button))) {
                continue;
            }
            if (map.length() > 0) {
                map.append(',');
            }
            map.append(button).append(':').append(action);
        }
        return map.toString();
    }

    /** What the launcher passes: the stored differences, or empty. */
    static String padMap(Context context) {
        return toPadMap(load(context));
    }

    /**
     * The SDL button an Android key code is, or null when it is not one of the
     * rebindable buttons. Mirrors keycode_to_SDL in SDL's Android joystick
     * driver, so the button pressed here is the button the engine will see.
     */
    static String buttonForKeyCode(int keyCode) {
        switch (keyCode) {
            case KeyEvent.KEYCODE_BUTTON_A:
            case KeyEvent.KEYCODE_DPAD_CENTER:
                return "a";
            case KeyEvent.KEYCODE_BUTTON_B:
                return "b";
            case KeyEvent.KEYCODE_BUTTON_X:
                return "x";
            case KeyEvent.KEYCODE_BUTTON_Y:
                return "y";
            case KeyEvent.KEYCODE_BUTTON_L1:
                return "leftshoulder";
            case KeyEvent.KEYCODE_BUTTON_R1:
                return "rightshoulder";
            case KeyEvent.KEYCODE_BUTTON_THUMBL:
                return "leftstick";
            case KeyEvent.KEYCODE_BUTTON_THUMBR:
                return "rightstick";
            case KeyEvent.KEYCODE_MENU:
            case KeyEvent.KEYCODE_BUTTON_START:
                return "start";
            case KeyEvent.KEYCODE_BACK:
            case KeyEvent.KEYCODE_BUTTON_SELECT:
                return "back";
            case KeyEvent.KEYCODE_BUTTON_MODE:
                return "guide";
            default:
                return null;
        }
    }

    /** The Android key codes that are this SDL button; the inverse of buttonForKeyCode. */
    static int[] keyCodesFor(String button) {
        switch (button) {
            case "a":
                return new int[] {KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_DPAD_CENTER};
            case "b":
                return new int[] {KeyEvent.KEYCODE_BUTTON_B};
            case "x":
                return new int[] {KeyEvent.KEYCODE_BUTTON_X};
            case "y":
                return new int[] {KeyEvent.KEYCODE_BUTTON_Y};
            case "leftshoulder":
                return new int[] {KeyEvent.KEYCODE_BUTTON_L1};
            case "rightshoulder":
                return new int[] {KeyEvent.KEYCODE_BUTTON_R1};
            case "leftstick":
                return new int[] {KeyEvent.KEYCODE_BUTTON_THUMBL};
            case "rightstick":
                return new int[] {KeyEvent.KEYCODE_BUTTON_THUMBR};
            case "start":
                return new int[] {KeyEvent.KEYCODE_BUTTON_START, KeyEvent.KEYCODE_MENU};
            case "back":
                return new int[] {KeyEvent.KEYCODE_BUTTON_SELECT, KeyEvent.KEYCODE_BACK};
            case "guide":
                return new int[] {KeyEvent.KEYCODE_BUTTON_MODE};
            default:
                return new int[0];
        }
    }

    /**
     * The rebindable buttons the connected controllers have, asked of each
     * device (InputDevice.hasKeys, from its key layout), or null when no
     * controller is connected and there is nothing to ask. A pad without stick
     * clicks, say, leaves leftstick and rightstick out, and an action bound
     * only to those has no button on it.
     */
    static Set<String> availableButtons() {
        Set<String> available = null;
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice device = InputDevice.getDevice(id);
            if (device == null || device.isVirtual() || !isController(device)) {
                continue;
            }
            if (available == null) {
                available = new LinkedHashSet<>();
            }
            for (String button : BUTTONS) {
                for (boolean has : device.hasKeys(keyCodesFor(button))) {
                    if (has) {
                        available.add(button);
                        break;
                    }
                }
            }
        }
        return available;
    }

    /** Controller families, for naming buttons the way they are printed. */
    enum Family { XBOX, PLAYSTATION, NINTENDO }

    private static final int VENDOR_MICROSOFT = 0x045e;
    private static final int VENDOR_SONY = 0x054c;
    private static final int VENDOR_NINTENDO = 0x057e;

    /**
     * The family of the first connected controller, from its USB vendor id.
     * Anything else, and no controller at all, counts as Xbox: most generic
     * pads copy its layout and names.
     */
    static Family family() {
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice device = InputDevice.getDevice(id);
            if (device == null || device.isVirtual() || !isController(device)) {
                continue;
            }
            switch (device.getVendorId()) {
                case VENDOR_SONY:
                    return Family.PLAYSTATION;
                case VENDOR_NINTENDO:
                    return Family.NINTENDO;
                default:
                    return Family.XBOX;
            }
        }
        return Family.XBOX;
    }

    /** The position of a button in BUTTONS, which the label arrays follow. */
    static int indexOf(String button) {
        for (int i = 0; i < BUTTONS.length; i++) {
            if (BUTTONS[i].equals(button)) {
                return i;
            }
        }
        return -1;
    }

    /**
     * Whether a key event came from a controller rather than the phone.
     *
     * Controller buttons arrive with the gamepad source. A bare joystick bit is
     * not enough: phones carry sensors that claim it -- a Redmi's fingerprint
     * reader reports itself as KEYBOARD | JOYSTICK.
     */
    static boolean isFromController(KeyEvent event) {
        return (event.getSource() & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD;
    }

    /** Names of the controllers connected now, for the settings screen. */
    static List<String> connectedControllers() {
        List<String> names = new ArrayList<>();
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice device = InputDevice.getDevice(id);
            if (device == null || device.isVirtual()) {
                continue;
            }
            if (isController(device)) {
                names.add(device.getName());
            }
        }
        return names;
    }

    /**
     * A gamepad, or a joystick with at least two axes. The second half admits
     * stick-only devices without admitting the fingerprint reader, which
     * claims the joystick source but has no axes at all.
     */
    private static boolean isController(InputDevice device) {
        int sources = device.getSources();
        if ((sources & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD) {
            return true;
        }
        if ((sources & InputDevice.SOURCE_JOYSTICK) != InputDevice.SOURCE_JOYSTICK) {
            return false;
        }
        int axes = 0;
        for (InputDevice.MotionRange range : device.getMotionRanges()) {
            if ((range.getSource() & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK) {
                axes++;
            }
        }
        return axes >= 2;
    }

    private static SharedPreferences prefs(Context context) {
        return context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }
}
