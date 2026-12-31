package io.github.qilin1066.billy;

import android.app.GameManager;
import android.os.PowerManager;
import org.libsdl.app.SDLActivity;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.graphics.Insets;
import android.graphics.Color;
import android.graphics.Rect;
import android.content.res.ColorStateList;
import android.hardware.display.DisplayManager;
import android.view.InputDevice;
import android.view.Display;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.widget.Button;
import android.widget.RelativeLayout;

// The game: SDL's activity, with the touch controller over it and a Settings
// button for the settings menu (billyhatcher/src/android_touch.cpp's JNI side).
public final class GameActivity extends SDLActivity {
    // How long the game is given to end in when Android closes its screen (onDestroy).
    static final long EXIT_WAIT_MS = 5000;
    static native void nativeTouch(int buttons, int x, int y, int cameraX, int cameraY);
    static native void nativeConfigure(boolean touch);
    static native void nativeResumed(boolean resumed);
    static native int nativeUiState();
    static native void nativeSettings();
    static native void nativeSurface();
    private TouchControls controls;
    private Button settings;
    private final Handler handler = new Handler(Looper.getMainLooper());
    // The game's word (main.cpp): the pictures a second it shows, 0 for as many as the screen does. The screen's own rate
    // then follows where it can do so unseen: 60 pictures a second on a screen at 90 come unevenly, and one at 120 only
    // empties the battery.
    private static final int PICTURE_RATE=0x8001;
    private int pictureRate;
    private void askPictureRate() {
        Surface surface=mSurface.getHolder().getSurface();
        if (surface.isValid()) surface.setFrameRate(pictureRate,Surface.FRAME_RATE_COMPATIBILITY_DEFAULT);
    }
    @Override protected boolean onUnhandledMessage(int command,Object value) {
        if (command!=PICTURE_RATE || !(value instanceof Integer)) return false;
        pictureRate=(Integer)value;
        if (mSurface!=null) askPictureRate();
        return true;
    }
    // SDL reads the screen's rate only when the surface changes, and the game times its frames by it.
    private float screenRate;
    private final DisplayManager.DisplayListener screens=new DisplayManager.DisplayListener() {
        @Override public void onDisplayAdded(int display) {}
        @Override public void onDisplayRemoved(int display) {}
        @Override public void onDisplayChanged(int display) {
            Display screen=getDisplay();
            if (screen==null || screen.getDisplayId()!=display || mSurface==null) return;
            float rate=screen.getRefreshRate();
            Rect picture=mSurface.getHolder().getSurfaceFrame(), whole=getWindowManager().getMaximumWindowMetrics().getBounds();
            if (Math.abs(rate-screenRate)<0.5f || picture.isEmpty() || !mSurface.getHolder().getSurface().isValid()) return;
            screenRate=rate;
            nativeSetScreenResolution(picture.width(),picture.height(),whole.width(),whole.height(),
                getResources().getConfiguration().densityDpi/160f,rate);
            onNativeResize();
        }
    };
    // Asked by the game every few seconds (main.cpp): the phone's battery saver is on, or the player chose Android's battery
    // mode for this game. The answer is the last look's, so that the game never waits for the system's.
    private volatile boolean powerSaved;
    public boolean savesPower() {
        runOnUiThread(this::lookAtPower);
        return powerSaved;
    }
    private void lookAtPower() {
        PowerManager power = getSystemService(PowerManager.class);
        GameManager games = getSystemService(GameManager.class);
        powerSaved = power != null && power.isPowerSaveMode() || games != null && games.getGameMode() == GameManager.GAME_MODE_BATTERY;
    }
    private final Runnable refresh = new Runnable() {
        @Override public void run() {
            if (controls == null || isFinishing()) return;
            boolean open = (nativeUiState() & 1) != 0;
            controls.setState(open);
            String caption = Say.it(GameActivity.this, open ? "Close" : "Settings");
            if (!caption.contentEquals(settings.getText())) settings.setText(caption);
            handler.postDelayed(this,33);
        }
    };
    @Override protected void onCreate(Bundle state) {
        // (Where a disc image in a .7z and the like is unpacked: disc/src/container.hpp. Before the game's code runs.)
        try {
            android.system.Os.setenv("BILLY_DISC_CACHE", new java.io.File(getCacheDir(), "discs").getPath(), true);
        } catch (android.system.ErrnoException ignored) {}
        super.onCreate(state);
        if (stale) {
            if (isTaskRoot()) startActivity(new android.content.Intent(this, LauncherActivity.class));
            finish();
            return;
        }
        if (mLayout == null) return;
        android.content.SharedPreferences chosen = getSharedPreferences("controls", MODE_PRIVATE);
        boolean enabled = chosen.getBoolean("touch", true);
        nativeConfigure(enabled);
        lookAtPower();
        controls = new TouchControls(this, enabled, chosen.getInt("touchSize", 100), chosen.getInt("touchOpacity", 100), chosen.getBoolean("touchBuzz", false));
        controls.setPlaces(chosen.getString("touch-places", null));
        if (mSurface!=null) mSurface.getHolder().addCallback(new SurfaceHolder.Callback() {
            // A new one after each time away, SDL's window on it already (its callback was there first). SDL's own events
            // don't say it for sure: a pause and its end within one of the game's frames cancel each other out.
            @Override public void surfaceCreated(SurfaceHolder holder) {
                askPictureRate();
                try {
                    nativeSurface();
                } catch (UnsatisfiedLinkError e) {
                    android.util.Log.w("billy", "the game isn't told of a new surface: it was built by an older app");
                }
            }
            @Override public void surfaceChanged(SurfaceHolder holder,int format,int width,int height) {}
            @Override public void surfaceDestroyed(SurfaceHolder holder) {}
        });
        mLayout.addView(controls, new ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        float density=getResources().getDisplayMetrics().density;
        settings=new Button(this); settings.setText(Say.it(this, "Settings")); settings.setAllCaps(false); settings.setTextSize(12);
        settings.setFocusable(false); settings.setTextColor(Color.WHITE);
        settings.setBackgroundTintList(ColorStateList.valueOf(Color.argb(185,24,28,35)));
        RelativeLayout.LayoutParams position=new RelativeLayout.LayoutParams(Math.round(96*density),Math.round(48*density));
        position.addRule(RelativeLayout.ALIGN_PARENT_TOP); position.addRule(RelativeLayout.ALIGN_PARENT_RIGHT);
        position.topMargin=Math.round(8*density); position.rightMargin=Math.round(12*density);
        mLayout.addView(settings,position);
        settings.setOnClickListener(view -> openSettings());
        settings.setOnApplyWindowInsetsListener((view,insets) -> {
            Insets safe=insets.getInsets(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            RelativeLayout.LayoutParams p=(RelativeLayout.LayoutParams)view.getLayoutParams();
            p.topMargin=safe.top+Math.round(8*density); p.rightMargin=safe.right+Math.round(12*density);
            view.setLayoutParams(p); return insets;
        });
    }
    @Override protected void onResume() {
        super.onResume();
        if (controls != null) {
            resumed = true;
            nativeResumed(true);
            handler.post(refresh);
            getSystemService(DisplayManager.class).registerDisplayListener(screens, handler);
        }
    }
    @Override protected void onPause() {
        resumed = false;
        handler.removeCallbacks(refresh);
        getSystemService(DisplayManager.class).unregisterDisplayListener(screens);
        if (controls != null) { controls.release(); nativeResumed(false); }
        super.onPause();
    }
    @Override protected void onDestroy() {
        // The game is told to end and given EXIT_WAIT_MS to do so (a save under way) before SDL's
        // onDestroy, which waits 1 s only and then frees what a running SDL thread would use.
        Thread game = mSDLThread;
        if (isFinishing() && !mBrokenLibraries && game != null && game.isAlive()) {
            nativeSendQuit();
            try {
                game.join(EXIT_WAIT_MS);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
            if (!game.isAlive()) mSDLThread = null;  // (SDL's onDestroy then doesn't tell it again)
        }
        super.onDestroy();
        // The game's own process (the manifest's :game, both APKs): SDL runs its main once per
        // process, so the next Play starts a fresh one.
        if (isFinishing()) android.os.Process.killProcess(android.os.Process.myPid());
    }
    // Back (the edge swipe, easy to make by accident mid-jump) opens or closes the settings menu,
    // which pauses the game and has Quit the game, instead of closing the game at once, unsaved
    // progress and all. SDL's surface holds the focus and takes Back as a key of its own
    // (SDLActivity.handleKeyEvent: onBackPressed never came): it is taken here first, on its
    // release. A controller's Back stays the game's button, and a mouse's (a right click on some
    // devices) SDL's. With the game not started (SDL failed), Back closes as before.
    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        if (event.getAction() == KeyEvent.ACTION_DOWN) playedHere();
        if (controls != null && event.getAction() == KeyEvent.ACTION_DOWN && fromController(event.getSource())) controls.controllerUsed();
        if (event.getKeyCode() == KeyEvent.KEYCODE_BACK && controls != null && !isFinishing() && navigationBack(event)) {
            if (event.getAction() == KeyEvent.ACTION_UP && !event.isCanceled()) openSettings();
            return true;
        }
        return super.dispatchKeyEvent(event);
    }
    // A controller's left stick or cross pad pushed well over (a resting stick's drift isn't play): the
    // touch controls step aside until the next touch. (Not its triggers or right stick: on some
    // controllers those rest at an end, not in the middle.)
    private static final int[] CONTROLLER_AXES = { MotionEvent.AXIS_X, MotionEvent.AXIS_Y, MotionEvent.AXIS_HAT_X, MotionEvent.AXIS_HAT_Y };
    @Override public boolean dispatchGenericMotionEvent(MotionEvent event) {
        if (controls != null && event.getActionMasked() == MotionEvent.ACTION_MOVE && fromController(event.getSource()))
            for (int axis : CONTROLLER_AXES)
                if (Math.abs(event.getAxisValue(axis)) > 0.5f) { playedHere(); controls.controllerUsed(); break; }
        return super.dispatchGenericMotionEvent(event);
    }
    // Played while another window has the focus (Focus).
    @Override public boolean dispatchTouchEvent(MotionEvent event) {
        int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN) playedHere();
        return super.dispatchTouchEvent(event);
    }
    private boolean resumed;
    private final Focus focus = new Focus();
    @Override public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        focus.system(hasFocus);
    }
    private void playedHere() {
        if (!resumed || !focus.input()) return;
        android.util.Log.i("billy", "played while another window has the focus: the game goes on");
        nativeFocusChanged(true);
    }
    // A gamepad or a joystick (not a keyboard: a phone's own volume keys are one).
    private static boolean fromController(int source) {
        return (source & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
            || (source & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
    }
    private static boolean navigationBack(KeyEvent event) {
        int source = event.getSource();
        return !org.libsdl.app.SDLControllerManager.isDeviceSDLJoystick(event.getDeviceId())
            && (source & InputDevice.SOURCE_GAMEPAD) != InputDevice.SOURCE_GAMEPAD
            && (source & InputDevice.SOURCE_JOYSTICK) != InputDevice.SOURCE_JOYSTICK
            && (source & InputDevice.SOURCE_MOUSE) != InputDevice.SOURCE_MOUSE;
    }
    // (Kept for a Back that reaches the activity some other way.)
    @Override public void onBackPressed() {
        if (controls == null || isFinishing()) { super.onBackPressed(); return; }
        openSettings();
    }
    private void openSettings() {
        controls.release();
        nativeSettings();
    }
    @Override protected String[] getLibraries() { return new String[] { "main" }; }
    // Opened again from the recent apps after the game was removed, or after an update that needs a new build: there is
    // nothing to start, and the app's own screen says what to do.
    private boolean stale;

    @Override public void loadLibraries() {
        stale = !DeviceBuild.ready(this);
        if (stale) throw new UnsatisfiedLinkError("The game has to be built first.");  // (SDL starts nothing then)
        if (DeviceBuild.installed(this)) System.load(getMainSharedObject());
        else super.loadLibraries();
    }
    @Override protected String getMainSharedObject() {
        return DeviceBuild.installed(this) ? DeviceBuild.library(this).getAbsolutePath() : super.getMainSharedObject();
    }
    @Override protected String[] getArguments() {
        return new String[] { LauncherActivity.discFile(this).getAbsolutePath() };
    }
}
