package org.umineko_project.onscripter_ru;

import android.os.Handler;
import android.os.Looper;
import android.view.MotionEvent;
import android.view.VelocityTracker;
import android.view.ViewConfiguration;

import org.libsdl.app.SDLActivity;

/**
 * Translates Android touch gestures into the input the engine actually consumes
 * on this platform.
 *
 * Plain taps already work without this class: the engine groups finger events
 * itself and reads the count as a mouse button, so a two-finger tap is a
 * right-click on its own. What it cannot do under SDL3 is gestures -- the
 * multi-gesture branch of ONScripter::touchEvent opens with
 * "#if defined(ONS_USE_SDL3) return false;", leaving two-finger scrolling and
 * the multi-finger swipes as dead code. This class adds those, and a
 * one-finger hold that opens the app's own settings screen.
 *
 * Which events reach the engine at all is the part that constrains the design.
 * Its dispatch switch in Event.cpp is split:
 *
 *     #if defined(IOS) || defined(DROID)
 *         case SDL_FINGERDOWN / SDL_FINGERUP  -> touchEvent
 *     #else
 *         case SDL_MOUSEBUTTONDOWN / UP       -> mousePressEvent
 *         case SDL_MOUSEWHEEL                 -> mouseScrollEvent
 *     #endif
 *
 * On Android the mouse-button and wheel cases are not compiled. Synthesising
 * mouse buttons therefore does nothing at all, however well-formed they are.
 * SDL_MOUSEMOTION sits outside that #if and is handled on every platform.
 *
 * So this class drives three paths deliberately:
 *
 *   - A tap goes through onNativeTouch as one finger, because where it lands
 *     decides what it presses.
 *
 *   - Everything else that is not a position is an action: Back, the menu,
 *     jump to line, paging, skip and auto go through nativeAction, which the
 *     engine runs exactly as it runs a controller button bound to the same
 *     action. These used to be impersonations -- a right-click was two fake
 *     finger-ups inside the engine's 80 ms grouping window, skip was a held
 *     Alt+S -- and each depended on an engine detail that was never meant as
 *     an interface.
 *
 *   - Scrolling goes through onNativeMouse as ACTION_SCROLL, which SDL turns
 *     into a real SDL_MOUSEWHEEL. The engine's wheel case had to be compiled on
 *     Android for that to arrive, and with it comes mouseScrollEvent, which
 *     animates scrollable sprites and opens the backlog. Arrow keys could do
 *     neither: they step the hovered element one whole entry at a time. The
 *     wheel carries a float under SDL3, so a drag sends fractions of a tick and
 *     scrolls by the distance the finger actually moved.
 *
 *   - Position goes through onNativeMouse as ACTION_MOVE. mouseButtonDecision
 *     resolves a left click against `hoveringButton`, which only mouseMoveEvent
 *     updates, so a click without a preceding motion lands on no button at all.
 *
 * Right-click is not optional in this game: it opens the menus, and the
 * file-verification screen accepts nothing else -- its left-click exit is
 * commented out in the script.
 */
final class TouchInput {
    private static final String C = "TouchInput";

    // Mirrors the ACTION_* constants in SDL's Android backend.
    private static final int SDL_ACTION_DOWN = 0;
    private static final int SDL_ACTION_UP = 1;
    private static final int SDL_ACTION_MOVE = 2;
    // SDL's Android backend reads the raw MotionEvent action here, and turns
    // ACTION_SCROLL into SDL_MOUSEWHEEL with the x/y axes as the wheel deltas.
    private static final int SDL_ACTION_SCROLL = MotionEvent.ACTION_SCROLL;

    // A tap is still a real one-finger touch, because where it lands decides
    // what it presses. Everything else is an action (see nativeAction).
    private static final int FINGERS_LEFT = 1;

    // Mirrors InputAction in Engine/Core/InputAction.hpp. The values cross JNI
    // as plain ints; that enum only ever appends.
    private static final int ACTION_BACK = 2;
    private static final int ACTION_MENU = 3;
    private static final int ACTION_JUMP_TO_LINE = 4;
    private static final int ACTION_PAGE_UP = 10;
    private static final int ACTION_PAGE_DOWN = 11;
    private static final int ACTION_SKIP = 12;
    private static final int ACTION_AUTO = 13;

    /**
     * Held still for this long with one finger opens the app's settings.
     *
     * Five seconds, because the screen is a reading surface: a thumb rests
     * on it, a hand grips the edge of it, and nothing a player does on purpose
     * in a novel involves holding one finger still that long. It used to be a
     * 400 ms right-click, which duplicated the two-finger tap and System Back
     * and opened the menu whenever a press lingered.
     *
     * Guarded against accidents four ways, all in this class:
     *   - held still: past the touch slop it is a drag and the hold is off;
     *   - one finger throughout: a second finger turns it into a two-finger
     *     gesture and the hold is off;
     *   - not from the edge: a press that starts within HOLD_EDGE_DP of the
     *     surface edge never arms, since that is where a gripping hand rests;
     *   - an abandoned hold does nothing: lifting after ABANDONED_HOLD_MS but
     *     before the hold fires is not a tap, so a resting thumb lifted at
     *     two seconds does not advance the text, and a player who changes
     *     their mind can just let go.
     * What it opens is harmless to reach by mistake: Back returns to the game
     * exactly where it was, and the release that follows is swallowed so no
     * click lands behind it.
     */
    private static final long SETTINGS_HOLD_MS = 5000;

    /** A one-finger press held this long without firing is no longer a tap. */
    private static final long ABANDONED_HOLD_MS = 1000;

    /** A press that starts this close to the surface edge cannot open settings. */
    private static final float HOLD_EDGE_DP = 48f;

    /**
     * Held still for this long with two fingers is the backlog's jump-to-line.
     *
     * Longer than a tap, because it has to outlast the window in
     * which two fingers landing slightly apart in time still read as a
     * two-finger tap, and because nothing should fire it by accident while the
     * user is settling into a scroll.
     *
     * Two fingers, rather than the three the middle click normally takes,
     * because OnePlus and OPPO claim every touch of three or more for their own
     * gestures (see the class notes on ACTION_CANCEL). The three-finger tap is
     * unchanged and stays the primary route on the systems that deliver it.
     */
    private static final long TWO_LONG_PRESS_MS = 800;

    /**
     * How far a one-finger press may wander and still count as a tap.
     *
     * The touch slop is a drag's threshold, not a tap's: at 8 dp it is about
     * 1.3 mm, less than a thumb wobbles on a button it is pressing. Past it the
     * gesture became a ONE_DRAG and the release clicked nothing at all, so a
     * tap that slid 2 mm was silently discarded. A one-finger drag that scrolls
     * nothing has no other meaning, so the release is still a click as long as
     * it lands within one Android touch target (48 dp) of where it started.
     */
    private static final float TAP_DRIFT_DP = 48f;

    /**
     * The backlog's scrollbar arrows, as fractions of the game canvas.
     *
     * The engine cannot hit-test these for us: it holds a pointer to the
     * scrollbar's thumb sprite and nothing else, so the track and these two
     * arrows -- drawn by the script -- have no rect to ask it for. The positions
     * were measured off the running backlog and converted to canvas fractions,
     * which keeps them right at any screen size because the script's coordinate
     * space is fixed. The mapping back to the surface mirrors the engine's own:
     * largest whole-script scale that fits, centred, letterboxed.
     *
     * Far larger than the arrows they cover -- the drawn glyphs are about
     * eighteen script pixels tall, hopeless to hit with a finger. They can afford
     * to be, because nothing outside the backlog ever consults them: the boxes
     * only exist while the engine reports a scrollbar on screen. The right-hand
     * strip they occupy is clear of the backlog's text and of its button row.
     */
    private static final float ARROW_X_MIN = 0.895f;
    private static final float ARROW_X_MAX = 1.000f;
    private static final float ARROW_UP_Y_MIN = 0.120f;
    private static final float ARROW_UP_Y_MAX = 0.330f;
    private static final float ARROW_DOWN_Y_MIN = 0.670f;
    private static final float ARROW_DOWN_Y_MAX = 0.880f;

    // Mirrors ONScripter::InputContext. All seven bits, so the log line a gesture
    // writes names the screen it fired on; keeping the mirror complete is also
    // what stops the next gate being written against a bit that does not exist.
    private static final int CONTEXT_NOVEL = 1 << 0;
    private static final int CONTEXT_BACKLOG = 1 << 1;
    private static final int CONTEXT_PAGED = 1 << 2;
    private static final int CONTEXT_MENU = 1 << 3;
    private static final int CONTEXT_TEXT = 1 << 4;
    private static final int CONTEXT_BUSY = 1 << 5;
    private static final int CONTEXT_SETTINGS = 1 << 6;

    /** Held this long on an arrow before it starts repeating. */
    private static final long PAGE_REPEAT_DELAY_MS = 450;
    /** And a page every this often after that. */
    private static final long PAGE_REPEAT_INTERVAL_MS = 130;

    /** Aspect the engine letterboxes the script canvas to inside the surface. */
    private static final float CANVAS_ASPECT = 16f / 9f;

    /** A multi-finger touch shorter than this, that did not move, is a tap. */
    private static final long TAP_MS = 300;
    /**
     * Finger travel that equals one wheel tick.
     *
     * The engine multiplies a tick by mouse_scroll_mul, which is -100 on this
     * platform, so a hundred pixels of finger per tick makes the content follow
     * the finger roughly one to one. The sign is what puts the content under the
     * finger rather than against it.
     */
    private static final float SCROLL_PX_PER_TICK = 100f;
    /** Below this there is nothing worth sending; it only inflates the event rate. */
    private static final float SCROLL_MIN_EMIT_PX = 3f;

    /** Lifting slower than this is a stop, not a throw. */
    private static final float FLING_MIN_VELOCITY = 250f;
    /** Below this the glide is over. */
    private static final float FLING_STOP_VELOCITY = 50f;
    /**
     * Velocity retained per frame. 0.94 at 16 ms leaves about a second of glide,
     * and carries roughly a quarter of a second of travel at the speed the finger
     * left at.
     */
    private static final float FLING_FRICTION = 0.94f;
    private static final long FLING_FRAME_MS = 16;

    private enum State {
        IDLE,
        /** One finger down, not yet committed to a tap or a drag. */
        ONE_PENDING,
        /** One finger down and moving. */
        ONE_DRAG,
        TWO,
        THREE,
        /** Gesture resolved; ignore the rest until all fingers lift. */
        SPENT,
    }

    /**
     * What the recogniser needs from its host: the SDL surface geometry, since
     * events arrive in screen space, and the one action that is not a click.
     */
    interface SurfaceMapper {
        float toSurfaceX(float rawX);

        float toSurfaceY(float rawY);

        int surfaceWidth();

        int surfaceHeight();

        /**
         * Open the Android settings screen, and confirm the gesture by feel:
         * nothing is drawn on the canvas to say it fired. The host does this
         * because it owns the system services; this class has no Context.
         */
        void openSettings();
    }

    private final SurfaceMapper mapper;
    private final Handler handler = new Handler(Looper.getMainLooper());
    // Not final: setMetrics refreshes them when the display density changes.
    private int touchSlop;
    private int swipeThreshold;
    private float tapDrift;
    private float holdEdge;

    private State state = State.IDLE;
    private int touchDeviceId;

    private float startX, startY;
    private long startTime;
    private float lastScrollY;
    private VelocityTracker velocity;
    /** +1 while an up arrow is held, -1 for down, 0 when neither is. */
    private int pageDirection;
    /** Cleared if the engine turns out not to carry the scrollbar query. */
    private static boolean queryAvailable = true;
    /** Cleared if the engine turns out not to carry nativeAction. */
    private static boolean actionAvailable = true;
    /** Pixels per second still to be spent on the glide; positive is downward. */
    private float flingVelocity;
    /**
     * The input context when the fingers went down. A glide belongs to the
     * screen it was thrown on: a drag down in the novel opens the backlog
     * mid-gesture, and the momentum left over would otherwise scroll it.
     */
    private int gestureContext;
    private boolean multiMoved;
    /**
     * Set once a one-finger drag has sent a wheel event, which only happens in
     * the backlog. A drag that scrolled is a scroll, so its release is not also
     * a click.
     */
    private boolean singleScrolled;
    /**
     * Set once two fingers travel past the slop: true commits the touch to a
     * horizontal swipe, false to vertical scrolling. Until then it is neither.
     */
    private boolean axisLocked;
    private boolean horizontal;
    /** Fingers down at the last pointer-down, for the log. */
    private int fingers;

    private final Runnable longPress = () -> {
        if (state != State.ONE_PENDING) {
            return;
        }
        Diag.i(C, "gesture: long press -> Android settings" + ctxSuffix(gestureContext));
        state = State.SPENT;
        openSettings();
    };

    /**
     * Two fingers held still: the backlog's jump-to-line, without three fingers.
     * Nothing anywhere else; the settings screen moved to the one-finger hold.
     */
    private final Runnable twoLongPress = () -> {
        if (state != State.TWO || multiMoved) {
            return;
        }
        if ((gestureContext & CONTEXT_BACKLOG) != 0) {
            Diag.i(C, "gesture: two-finger long press -> jump to line" + ctxSuffix(gestureContext));
            actionAt(ACTION_JUMP_TO_LINE, startX, startY);
        }
        state = State.SPENT;
    };

    /** Keeps paging while an arrow stays held. */
    private final Runnable pageRepeat = new Runnable() {
        @Override
        public void run() {
            if (pageDirection == 0) {
                return;
            }
            sendPage(pageDirection);
            handler.postDelayed(this, PAGE_REPEAT_INTERVAL_MS);
        }
    };

    /**
     * Keeps scrolling after the fingers leave, losing speed each frame.
     *
     * The engine does not do this for us. mouseScrollEvent animates each scroll
     * over 100 ms, which smooths one wheel notch but ends the moment the events
     * stop, so a flick would otherwise halt dead under the finger.
     *
     * Overriding a scroll still in flight loses nothing: addSpriteProperty folds
     * the unspent remainder of the previous change into the new one when the
     * value is relative, so a 16 ms cadence accumulates exactly.
     */
    private final Runnable fling = new Runnable() {
        @Override
        public void run() {
            if (SDLActivity.mBrokenLibraries
                    || SDLActivity.mCurrentNativeState != SDLActivity.NativeState.RESUMED) {
                flingVelocity = 0;
                return;
            }
            if (inputContext() != gestureContext) {
                // The screen changed under the glide -- scrolled off the end of
                // the backlog and closed it, say. Wheel events mean something
                // else there.
                Diag.i(C, "gesture: fling stopped, screen changed");
                flingVelocity = 0;
                return;
            }
            wheel(flingVelocity * FLING_FRAME_MS / 1000f / SCROLL_PX_PER_TICK);
            flingVelocity *= FLING_FRICTION;
            if (Math.abs(flingVelocity) >= FLING_STOP_VELOCITY) {
                handler.postDelayed(this, FLING_FRAME_MS);
            }
        }
    };

    TouchInput(ViewConfiguration config, float density, SurfaceMapper mapper) {
        this.mapper = mapper;
        setMetrics(config, density);
    }

    /**
     * Sets the thresholds that depend on the display density. Called again
     * when the density changes under a running game (Settings > Display size),
     * which the activity handles itself rather than being recreated.
     */
    void setMetrics(ViewConfiguration config, float density) {
        touchSlop = config.getScaledTouchSlop();
        // Deliberately larger than the tap slop: several fingers drift more than
        // one, and a swipe should not fire while the user is still deciding.
        swipeThreshold = config.getScaledTouchSlop() * 6;
        tapDrift = TAP_DRIFT_DP * density;
        holdEdge = HOLD_EDGE_DP * density;
    }

    /**
     * Feeds one event through the recogniser.
     *
     * @return true when the event was handled and must not reach SDL's own
     * touch listener, which would otherwise deliver the same finger twice.
     */
    boolean onTouch(MotionEvent event) {
        if (SDLActivity.mBrokenLibraries
                || SDLActivity.mCurrentNativeState != SDLActivity.NativeState.RESUMED) {
            // The engine is not listening yet; leave the event alone.
            return false;
        }

        if (velocity == null) {
            velocity = VelocityTracker.obtain();
        }
        touchDeviceId = event.getDeviceId();
        float x = mapper.toSurfaceX(event.getRawX());
        float y = mapper.toSurfaceY(event.getRawY());

        switch (event.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                beginSingle(event, x, y);
                break;
            case MotionEvent.ACTION_POINTER_DOWN:
                beginMulti(event);
                break;
            case MotionEvent.ACTION_MOVE:
                move(event, x, y);
                break;
            case MotionEvent.ACTION_POINTER_UP:
                resolveMulti(event);
                break;
            case MotionEvent.ACTION_UP:
                endSingle(event, x, y);
                break;
            case MotionEvent.ACTION_CANCEL:
                // The system takes a touch away when one of its own gestures
                // claims it -- OEM three-finger screenshots, for one. Say so, or
                // the gesture just appears not to work.
                if (state != State.IDLE && state != State.SPENT) {
                    Diag.i(C, "gesture: " + state + " (" + fingers
                            + " fingers) cancelled by the system" + ctxSuffix(gestureContext));
                }
                cancel();
                break;
            default:
                break;
        }
        return true;
    }

    /** Drops any gesture in progress. Call when the activity loses the surface. */
    void reset() {
        cancel();
        // VelocityTracker instances come from a shared pool; hand this one back
        // rather than holding it across a surface loss. beginMulti re-obtains.
        if (velocity != null) {
            velocity.recycle();
            velocity = null;
        }
    }

    /**
     * Plays a system Back press into the game as a right-click.
     *
     * Right-click is what the script already treats as "back", and it is
     * context-sensitive without anyone having to ask what screen is showing.
     * mouseButtonDecision only acts on one when
     * `(rmode_flag && WAIT_TEXT_MODE) || WAIT_BUTTON_MODE | WAIT_RCLICK_MODE`,
     * so the same press opens the menu during the novel, steps out of a
     * submenu, and does nothing at the title screen or mid-effect.
     *
     * Escape is not a substitute. It reaches the same buttonState of -1 but by
     * a different route, bypassing that gate, and from a scene it jumps
     * straight to the title screen.
     *
     * @return true when the press was delivered to the engine. False means the
     * engine was not listening; the caller decides what Back should mean then.
     */
    boolean systemBack() {
        if (SDLActivity.mBrokenLibraries
                || SDLActivity.mCurrentNativeState != SDLActivity.NativeState.RESUMED) {
            return false;
        }

        // A Back press arriving mid-gesture would otherwise interleave with it.
        cancel();

        Diag.i(C, "system back -> back");
        action(ACTION_BACK);
        return true;
    }

    // --- gesture phases -----------------------------------------------------

    private void beginSingle(MotionEvent event, float x, float y) {
        cancelLongPress();
        // Touching the screen stops a glide, the way it does everywhere else.
        stopFling();
        state = State.ONE_PENDING;
        startX = x;
        startY = y;
        startTime = event.getEventTime();
        multiMoved = false;
        singleScrolled = false;
        lastScrollY = y;
        fingers = 1;
        gestureContext = inputContext();
        velocity.clear();
        velocity.addMovement(event);

        if ((gestureContext & CONTEXT_BACKLOG) != 0) {
            int arrow = arrowAt(x, y);
            if (arrow != 0) {
                // One page now, then repeat while the finger stays down. Marking
                // the gesture spent stops the release firing a left click and
                // stops the hold opening settings out from under the repeat.
                //
                // Safe to take the press over only because the engine confirmed
                // the backlog is what is waiting for input. Everywhere else this
                // branch is skipped and the gesture runs as it always did.
                //
                // A whole page, rather than the single line the script's own arrow
                // buttons scroll -- those still work, and are still a line a tap.
                Diag.i(C, "gesture: scrollbar arrow -> page " + (arrow > 0 ? "up" : "down")
                        + ctxSuffix(gestureContext));
                pageDirection = arrow;
                sendPage(arrow);
                handler.postDelayed(pageRepeat, PAGE_REPEAT_DELAY_MS);
                state = State.SPENT;
                return;
            }
        }

        // Move the cursor immediately so anything under the finger is hovered
        // before a tap resolves.
        motion(x, y);
        if (x >= holdEdge && y >= holdEdge
                && x <= mapper.surfaceWidth() - holdEdge
                && y <= mapper.surfaceHeight() - holdEdge) {
            handler.postDelayed(longPress, SETTINGS_HOLD_MS);
        }
    }

    private void beginMulti(MotionEvent event) {
        cancelLongPress();
        stopFling();

        velocity.clear();
        velocity.addMovement(event);

        int count = event.getPointerCount();
        fingers = count;
        state = count >= 3 ? State.THREE : State.TWO;
        float[] centre = centroid(event);
        startX = centre[0];
        startY = centre[1];
        startTime = event.getEventTime();
        lastScrollY = centre[1];
        multiMoved = false;
        singleScrolled = false;
        axisLocked = false;
        horizontal = false;
        gestureContext = inputContext();

        // Restart the clock on the second finger, so two fingers that land a
        // few milliseconds apart do not shorten the hold they have to survive.
        cancelTwoLongPress();
        if (state == State.TWO) {
            handler.postDelayed(twoLongPress, TWO_LONG_PRESS_MS);
        }
    }

    private void move(MotionEvent event, float x, float y) {
        velocity.addMovement(event);
        switch (state) {
            case ONE_PENDING:
                if (Math.hypot(x - startX, y - startY) <= touchSlop) {
                    return;
                }
                cancelLongPress();
                state = State.ONE_DRAG;
                motion(x, y);
                dragScroll(y);
                break;

            case ONE_DRAG:
                motion(x, y);
                dragScroll(y);
                break;

            case TWO: {
                float[] centre = centroid(event);
                if (Math.abs(centre[0] - startX) > touchSlop
                        || Math.abs(centre[1] - startY) > touchSlop) {
                    // Moving at all ends the hold; it is a scroll or a swipe now.
                    cancelTwoLongPress();
                }
                if (!axisLocked && (Math.abs(centre[0] - startX) > touchSlop
                        || Math.abs(centre[1] - startY) > touchSlop)) {
                    // Commit to one axis, so a sideways swipe neither scrolls
                    // nor resolves as a two-finger tap.
                    axisLocked = true;
                    horizontal = Math.abs(centre[0] - startX) > Math.abs(centre[1] - startY);
                    multiMoved = true;
                }
                if (!axisLocked || horizontal) {
                    break;
                }
                float dy = centre[1] - lastScrollY;
                if (Math.abs(dy) >= SCROLL_MIN_EMIT_PX) {
                    // Dragging down scrolls the content down, which is a wheel
                    // *up* -- the direction every touchscreen uses, and the one
                    // the engine reads as "open the backlog" in text mode.
                    wheel(dy / SCROLL_PX_PER_TICK);
                    lastScrollY = centre[1];
                }
                break;
            }

            case THREE: {
                float[] centre = centroid(event);
                if (Math.abs(centre[0] - startX) > touchSlop
                        || Math.abs(centre[1] - startY) > touchSlop) {
                    multiMoved = true;
                }
                break;
            }

            default:
                break;
        }
    }

    private void resolveMulti(MotionEvent event) {
        long held = event.getEventTime() - startTime;
        cancelTwoLongPress();

        if (state == State.TWO && horizontal) {
            float[] centre = centroid(event);
            swipe(centre[0] - startX);
        } else if (state == State.TWO && !multiMoved && held < TAP_MS) {
            Diag.i(C, "gesture: two-finger tap -> menu" + ctxSuffix(gestureContext));
            action(ACTION_MENU);
        } else if (state == State.THREE && !multiMoved && held < TAP_MS
                && (gestureContext & CONTEXT_BACKLOG) != 0) {
            // The backlog wants a middle click, which jumps the story to the line
            // under the finger -- its own help text says as much. Elsewhere a
            // three-finger tap does nothing: skip has the two-finger swipe.
            Diag.i(C, "gesture: three-finger tap -> jump to line" + ctxSuffix(gestureContext));
            actionAt(ACTION_JUMP_TO_LINE, startX, startY);
        } else if (state == State.TWO && multiMoved) {
            startFling(event);
        } else if (state == State.THREE) {
            // Only a quick, still tap means anything with three fingers.
            Diag.i(C, "gesture: " + fingers + "-finger touch ignored, held " + held + " ms"
                    + (multiMoved ? ", moved" : ""));
        }

        if (state != State.IDLE) {
            // One gesture per touch sequence. Without this, lifting fingers one
            // at a time re-enters TWO and fires a spurious right click.
            state = State.SPENT;
        }
    }

    private void endSingle(MotionEvent event, float x, float y) {
        cancelLongPress();
        cancelTwoLongPress();
        // No stopFling here. A two-finger fling starts at the first finger's
        // ACTION_POINTER_UP, so this ACTION_UP for the last finger arrives a few
        // milliseconds into the glide; stopping it here killed every fling. A new
        // touch still stops the glide, in beginSingle and beginMulti.
        stopPaging();
        long held = event.getEventTime() - startTime;
        if ((state == State.ONE_PENDING || state == State.ONE_DRAG) && !singleScrolled
                && held >= ABANDONED_HOLD_MS) {
            // A press held this long was a resting thumb or a settings hold let
            // go early. Neither meant to click what was under it.
            Diag.i(C, "gesture: hold abandoned after " + held + " ms -> nothing"
                    + ctxSuffix(gestureContext));
        } else if (state == State.ONE_PENDING) {
            Diag.i(C, "gesture: tap -> left click" + ctxSuffix(gestureContext));
            click(FINGERS_LEFT, x, y);
        } else if (state == State.ONE_DRAG && singleScrolled) {
            startFling(event);
        } else if (state == State.ONE_DRAG
                && Math.hypot(x - startX, y - startY) <= tapDrift) {
            // A press that wandered past the drag slop but stayed inside one
            // touch target, and scrolled nothing on the way. There is nothing
            // else a still one-finger drag means here, and dropping it silently
            // is what made firm taps look like they had not registered.
            Diag.i(C, "gesture: tap (drifted) -> left click" + ctxSuffix(gestureContext));
            click(FINGERS_LEFT, x, y);
        }
        state = State.IDLE;
    }

    private void cancel() {
        cancelLongPress();
        cancelTwoLongPress();
        stopFling();
        stopPaging();
        state = State.IDLE;
    }

    /**
     * Throws the scroll at the speed the fingers were moving when they left.
     *
     * Averaged over the pointers that are staying down, skipping the one being
     * lifted -- that one is already decelerating against the glass and reports a
     * speed the user did not intend.
     */
    private void startFling(MotionEvent event) {
        if (velocity == null) {
            return;
        }
        velocity.addMovement(event);
        velocity.computeCurrentVelocity(1000);

        int skip = event.getActionMasked() == MotionEvent.ACTION_POINTER_UP
                ? event.getActionIndex() : -1;
        float sum = 0;
        int n = 0;
        for (int i = 0; i < event.getPointerCount(); i++) {
            if (i == skip) {
                continue;
            }
            sum += velocity.getYVelocity(event.getPointerId(i));
            n++;
        }
        if (n == 0) {
            return;
        }

        float v = sum / n;
        if (Math.abs(v) < FLING_MIN_VELOCITY) {
            return;
        }
        if (inputContext() != gestureContext) {
            // The drag itself changed the screen: a drag down in the novel is a
            // wheel up, which opens the backlog. That drag is done; throwing its
            // momentum at the backlog would scroll it on its own.
            Diag.i(C, "gesture: fling dropped, screen changed during the drag"
                    + ctxSuffix(gestureContext));
            return;
        }

        Diag.i(C, "gesture: " + (state == State.ONE_DRAG ? "one" : "two") + "-finger fling"
                + " -> scroll at " + (int) v + " px/s" + ctxSuffix(gestureContext));
        flingVelocity = v;
        handler.postDelayed(fling, FLING_FRAME_MS);
    }

    private void stopFling() {
        handler.removeCallbacks(fling);
        flingVelocity = 0;
    }

    /**
     * Scrolls the backlog with one finger.
     *
     * Only there. Everywhere else a one-finger drag means nothing, and its
     * release is a click (see endSingle); in the backlog scrolling is plainly
     * what a drag is for, and two fingers were the only way to do it.
     *
     * The direction and the scale are the two-finger path's, so a drag moves
     * the same distance whichever way it is made.
     */
    private void dragScroll(float y) {
        if ((gestureContext & CONTEXT_BACKLOG) == 0) {
            return;
        }
        float dy = y - lastScrollY;
        if (Math.abs(dy) < SCROLL_MIN_EMIT_PX) {
            return;
        }
        wheel(dy / SCROLL_PX_PER_TICK);
        lastScrollY = y;
        singleScrolled = true;
    }

    private void cancelTwoLongPress() {
        handler.removeCallbacks(twoLongPress);
    }

    /** Names the screen a gesture fired on, for the log. */
    private static String ctxSuffix(int context) {
        StringBuilder names = new StringBuilder();
        if ((context & CONTEXT_NOVEL) != 0) {
            names.append(" novel");
        }
        if ((context & CONTEXT_BACKLOG) != 0) {
            names.append(" backlog");
        }
        if ((context & CONTEXT_PAGED) != 0) {
            names.append(" paged");
        }
        if ((context & CONTEXT_MENU) != 0) {
            names.append(" menu");
        }
        if ((context & CONTEXT_TEXT) != 0) {
            names.append(" text");
        }
        if ((context & CONTEXT_BUSY) != 0) {
            names.append(" busy");
        }
        if ((context & CONTEXT_SETTINGS) != 0) {
            names.append(" settings");
        }
        return " [ctx" + (names.length() == 0 ? " none" : names) + "]";
    }

    private void stopPaging() {
        handler.removeCallbacks(pageRepeat);
        pageDirection = 0;
    }

    /**
     * Which input context the script is waiting in.
     *
     * The only thing the engine tells Java about what is on screen, and it has to
     * exist: every other JNI entry point runs the other way, Java calling in.
     * Without it a gesture bound to a screen region would have to fire
     * everywhere, which is wrong outside the one screen it means something on.
     *
     * Costs the engine three loads and a store per frame, because it reads the
     * get*_flag set the script had already raised rather than inspecting the
     * scene. Each of those is raised in exactly one place in wh.txt, which is
     * what makes them an identity rather than a hint.
     */
    private int inputContext() {
        if (!queryAvailable
                || SDLActivity.mBrokenLibraries
                || SDLActivity.mCurrentNativeState != SDLActivity.NativeState.RESUMED) {
            return 0;
        }
        try {
            return nativeInputContext();
        } catch (UnsatisfiedLinkError e) {
            // An engine built without the query. Stop asking and leave input alone.
            Diag.w(C, "engine has no input-context query; region gestures disabled", e);
            queryAvailable = false;
            return 0;
        }
    }

    /**
     * The bits, for reference, since every test below reads gestureContext
     * rather than asking again mid-gesture:
     *
     *   CONTEXT_BACKLOG  getmclick, which wh.txt raises only in *log_button_loop
     *   CONTEXT_NOVEL    the novel's own click-wait: gettab, only in *text_cwlp
     *   CONTEXT_PAGED    getpageup, raised by screens that want paging
     *   CONTEXT_MENU     WAIT_BUTTON_MODE: buttons are live
     *   CONTEXT_TEXT     WAIT_TEXT_MODE: text is being shown or waited on
     *   CONTEXT_BUSY     the engine is not idle
     */
    private static native int nativeInputContext();

    /**
     * Which scrollbar arrow, if any, sits under this point.
     *
     * @return +1 for the up arrow, -1 for the down arrow, 0 for anywhere else.
     */
    private int arrowAt(float x, float y) {
        int sw = mapper.surfaceWidth();
        int sh = mapper.surfaceHeight();
        if (sw <= 0 || sh <= 0) {
            return 0;
        }

        // The engine fits the canvas inside the surface and letterboxes the rest,
        // so the game does not start at the surface's left edge on a tall screen.
        float canvasW = sw;
        float canvasH = sh;
        if (sw > sh * CANVAS_ASPECT) {
            canvasW = sh * CANVAS_ASPECT;
        } else {
            canvasH = sw / CANVAS_ASPECT;
        }
        float originX = (sw - canvasW) / 2f;
        float originY = (sh - canvasH) / 2f;

        float fx = (x - originX) / canvasW;
        float fy = (y - originY) / canvasH;

        if (fx < ARROW_X_MIN || fx > ARROW_X_MAX) {
            return 0;
        }
        if (fy >= ARROW_UP_Y_MIN && fy <= ARROW_UP_Y_MAX) {
            return 1;
        }
        if (fy >= ARROW_DOWN_Y_MIN && fy <= ARROW_DOWN_Y_MAX) {
            return -1;
        }
        return 0;
    }

    /**
     * Pages the backlog.
     *
     * Page Up and Page Down are what the backlog's own help text tells the reader
     * to use, and the engine routes them through getpageup_flag and
     * getpagedown_flag. Those are only set while a screen wants paging, so a
     * press that lands here outside the backlog reaches an engine that ignores it.
     */
    private void sendPage(int direction) {
        action(direction > 0 ? ACTION_PAGE_UP : ACTION_PAGE_DOWN);
    }


    /**
     * A sideways two-finger swipe: right skips, left toggles auto mode.
     *
     * The directions are the SDL2 handler's, which used three fingers. Two,
     * because OnePlus and OPPO cancel every three-finger touch for their own
     * gestures, so three-finger swipes never reached the game there. Its
     * vertical swipes are not carried over: vertical is scrolling, a two-finger
     * drag down already opens the backlog, and the Tab its swipe down sent means
     * "jump to the next chapter" in this script's click-wait.
     *
     * Both are actions: the engine runs the same skip and auto a key or a
     * controller button runs, without this class pretending to hold Alt+S.
     */
    private void swipe(float dx) {
        if (Math.abs(dx) < swipeThreshold) {
            Diag.i(C, "gesture: two-finger swipe too short (" + (int) dx + " px, needs "
                    + swipeThreshold + ")");
            return;
        }
        // Skip and auto are things to do to a story being read. They used to
        // fire on every screen -- a swipe in Config toggled auto mode behind the
        // menu -- so they are now bound to the screen the fingers went down on.
        if ((gestureContext & (CONTEXT_NOVEL | CONTEXT_TEXT)) == 0) {
            Diag.i(C, "gesture: two-finger swipe ignored, not reading"
                    + ctxSuffix(gestureContext));
            return;
        }
        if (dx > 0) {
            Diag.i(C, "gesture: two-finger swipe right -> skip" + ctxSuffix(gestureContext));
            action(ACTION_SKIP);
        } else {
            Diag.i(C, "gesture: two-finger swipe left -> auto" + ctxSuffix(gestureContext));
            action(ACTION_AUTO);
        }
    }

    // --- event emission -----------------------------------------------------

    /**
     * A click is `fingers` simultaneous touches down and up at the same spot,
     * preceded by a motion so the engine knows what is under the cursor.
     *
     * The release is what carries the button: the engine acts on the finger-up.
     */
    /**
     * Hand the gesture to the host.
     *
     * Through a method rather than straight from the runnable: {@code mapper} is
     * a blank final assigned in the constructor, and javac will not let a field
     * initialiser read it even from a lambda that cannot run until long after.
     */
    private void openSettings() {
        mapper.openSettings();
    }

    private void click(int fingers, float x, float y) {
        motion(x, y);
        for (int i = 0; i < fingers; i++) {
            finger(i, SDL_ACTION_DOWN, x, y);
        }
        for (int i = 0; i < fingers; i++) {
            finger(i, SDL_ACTION_UP, x, y);
        }
    }

    private void finger(int pointerId, int action, float x, float y) {
        int w = mapper.surfaceWidth();
        int h = mapper.surfaceHeight();
        if (w <= 0 || h <= 0) {
            return;
        }
        // SDL expects normalised coordinates for touch, unlike mouse events.
        SDLActivity.onNativeTouch(touchDeviceId, pointerId, action, x / w, y / h, 1.0f);
    }

    private void motion(float x, float y) {
        SDLActivity.onNativeMouse(0, SDL_ACTION_MOVE, x, y, false);
    }

    /** Sends a wheel movement, in ticks, fractions included. */
    private void wheel(float ticks) {
        SDLActivity.onNativeMouse(0, SDL_ACTION_SCROLL, 0f, ticks, false);
    }

    /**
     * Asks the engine for an action: a press, then a release, as a key would
     * send. The engine runs it through the same route a controller button
     * bound to it takes, so a gesture never has to impersonate a key or a
     * group of fingers.
     */
    private void action(int action) {
        if (!actionAvailable) {
            return;
        }
        try {
            nativeAction(action, true);
            nativeAction(action, false);
        } catch (UnsatisfiedLinkError e) {
            Diag.w(C, "engine has no action entry point; gestures other than taps disabled", e);
            actionAvailable = false;
        }
    }

    /**
     * An action that acts on what is under the finger: the pointer moves there
     * first, so the engine hovers the line or button, then the action follows.
     * Both travel through SDL's queue, in that order.
     */
    private void actionAt(int action, float x, float y) {
        motion(x, y);
        action(action);
    }

    private static native void nativeAction(int action, boolean down);

    // --- helpers ------------------------------------------------------------

    private void cancelLongPress() {
        handler.removeCallbacks(longPress);
    }

    /**
     * Average of the active pointers, skipping the one being lifted so a release
     * does not drag the centre sideways just as the gesture resolves.
     */
    private float[] centroid(MotionEvent event) {
        int skip = event.getActionMasked() == MotionEvent.ACTION_POINTER_UP
                ? event.getActionIndex() : -1;
        float sx = 0, sy = 0;
        int n = 0;
        for (int i = 0; i < event.getPointerCount(); i++) {
            if (i == skip) {
                continue;
            }
            sx += mapper.toSurfaceX(event.getRawX(i));
            sy += mapper.toSurfaceY(event.getRawY(i));
            n++;
        }
        if (n == 0) {
            return new float[] { startX, startY };
        }
        return new float[] { sx / n, sy / n };
    }
}
