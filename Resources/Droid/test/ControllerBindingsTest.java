package org.umineko_project.onscripter_ru;

import static org.junit.Assert.assertEquals;

import org.junit.Test;

import java.util.Arrays;
import java.util.Map;

/**
 * The pad-map string handed to the engine. A wrong one does not fail loudly:
 * the engine skips entries it cannot read and the player's bindings just do
 * not apply, so the format is pinned here.
 */
public class ControllerBindingsTest {
    @Test
    public void untouchedBindingsPassNothing() {
        assertEquals("", ControllerBindings.toPadMap(ControllerBindings.defaults()));
    }

    @Test
    public void rebindingMovesTheActionOffItsOldButton() {
        Map<String, String> bindings = ControllerBindings.defaults();
        ControllerBindings.bind(bindings, "x", "menu");
        // Start held menu by default; the new button replaces it, not joins it.
        assertEquals("x:menu,start:none", ControllerBindings.toPadMap(bindings));
        assertEquals(Arrays.asList("x"), ControllerBindings.buttonsFor(bindings, "menu"));
    }

    @Test
    public void bindingADefaultBackIsNotWritten() {
        Map<String, String> bindings = ControllerBindings.defaults();
        ControllerBindings.bind(bindings, "a", "advance");
        assertEquals("", ControllerBindings.toPadMap(bindings));
    }

    @Test
    public void everyActionNameIsOneTheEngineKnows() {
        // Must match INPUT_ACTION_NAMES in Engine/Core/InputAction.hpp.
        java.util.List<String> engine = Arrays.asList("none", "advance", "back", "menu", "jump",
                "backlog", "up", "down", "left", "right", "pageup", "pagedown", "skip", "auto",
                "mute", "screenshot", "fullscreen", "fps");
        for (String action : ControllerBindings.ACTIONS) {
            assertEquals(action + " is not an engine action", true, engine.contains(action));
        }
    }
}
