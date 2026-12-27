package io.github.qilin1066.billy;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Insets;
import android.graphics.Paint;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowInsets;

// The touch controller over the game (TouchLayout), drawn and fed with the
// view's fingers; what it holds goes to the game's first controller port
// (billyhatcher/src/android_touch.cpp).
final class TouchControls extends View {
    private final boolean enabled, buzz;  // (buzz: a tick at each press)
    private int felt;
    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private Insets safe = Insets.NONE;
    private TouchLayout layout;
    private boolean menu;
    // A controller is in use: nothing is drawn until the screen is touched again.
    private boolean idle;
    // The player's own size and strength of the controls (LauncherActivity's sliders), as parts of the usual.
    private final float size, opacity;
    TouchControls(Context context, boolean enabled, int sizePercent, int opacityPercent, boolean buzz) {
        super(context); this.enabled=enabled; this.buzz=buzz;
        size=Math.max(50,Math.min(150,sizePercent))/100f; opacity=Math.max(20,Math.min(100,opacityPercent))/100f;
        setContentDescription("Game controls and settings");
        setFocusable(false);
        setVisibility(enabled ? VISIBLE : INVISIBLE);
    }
    private String places;

    void setPlaces(String value) { places = value; }

    private void rebuild() {
        release();
        if (getWidth() <= 0 || getHeight() <= 0) return;
        layout = new TouchLayout(getWidth(),getHeight(),getResources().getDisplayMetrics().density,safe.left,safe.top,safe.right,safe.bottom,size);
        layout.applyPlaces(places);
        layout.mode(enabled,menu);
    }
    // A controller in use: the controls step aside, unless a finger is on them now.
    void controllerUsed() {
        if (idle || !enabled || (layout != null && layout.holding())) return;
        idle=true; invalidate();
    }
    @Override public WindowInsets onApplyWindowInsets(WindowInsets insets) {
        safe=insets.getInsets(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
        rebuild(); return super.onApplyWindowInsets(insets);
    }
    @Override protected void onSizeChanged(int w, int h, int oldw, int oldh) { super.onSizeChanged(w,h,oldw,oldh); rebuild(); }
    private void send() {
        int held = layout == null ? 0 : layout.held;
        if (buzz && (held & ~felt) != 0) performHapticFeedback(android.view.HapticFeedbackConstants.VIRTUAL_KEY);
        felt = held;
        if (layout == null) GameActivity.nativeTouch(0,0,0,0,0);
        else GameActivity.nativeTouch(layout.held,layout.stickX,layout.stickY,layout.cameraX,layout.cameraY);
    }
    void release() { if (layout != null) layout.clear(); send(); invalidate(); }
    void setState(boolean open) {
        if (menu == open) return;
        menu=open; release();
        // A separate Android Settings button stays visible. Making this
        // layer invisible also lets new fingers reach SDL's menu surface
        // even if another finger was holding the stick.
        setVisibility(enabled && !open ? VISIBLE : INVISIBLE);
        if (layout != null) layout.mode(enabled,open);
    }
    @Override public boolean onTouchEvent(MotionEvent event) {
        if (layout == null) return false;
        layout.mode(enabled,menu);
        int action=event.getActionMasked(), at=event.getActionIndex();
        if (action == MotionEvent.ACTION_DOWN) idle=false;  // (and the touch is taken as ever)
        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN) {
            // The gesture's first finger is taken even off the controls (a thumb resting on the left
            // half beside the stick): Android sends a gesture's later fingers only to the view that
            // took its first, so declining it left every button and the stick dead until that
            // finger lifted. The layer is shown only while the controls are (invisible with the
            // menu open or touch off), so nothing else wanted that finger.
            layout.down(event.getPointerId(at),event.getX(at),event.getY(at));
        } else if (action == MotionEvent.ACTION_MOVE) {
            for (int i=0;i<event.getPointerCount();++i) layout.move(event.getPointerId(i),event.getX(i),event.getY(i));
        } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP) {
            layout.move(event.getPointerId(at),event.getX(at),event.getY(at));
            layout.up(event.getPointerId(at));
            if (action == MotionEvent.ACTION_UP) performClick();
        } else if (action == MotionEvent.ACTION_CANCEL) layout.clear();
        send(); invalidate(); return true;
    }
    @Override public boolean performClick() { super.performClick(); return true; }
    private int shade(int alpha, int red, int green, int blue) { return Color.argb(Math.round(alpha*opacity),red,green,blue); }
    private void circle(Canvas canvas, float x, float y, float radius, int fill) {
        paint.setStyle(Paint.Style.FILL); paint.setColor(fill);
        canvas.drawCircle(x,y,radius,paint);
        paint.setStyle(Paint.Style.STROKE); paint.setStrokeWidth(1.5f*layout.scale); paint.setColor(shade(210,240,240,245));
        canvas.drawCircle(x,y,radius,paint);
    }
    // The buttons' labels in the player's language, looked up once each.
    private final java.util.Map<String, String> words = new java.util.HashMap<>();
    private String word(String label) { return words.computeIfAbsent(label, text -> Say.it(getContext(), text)); }
    private void button(Canvas canvas, TouchLayout.Button b, boolean pressed) {
        String label = word(b.label);
        // A green and B red, as on the controller; the rest grey.
        int fill = pressed ? shade(215,70,145,110)
            : b.code == TouchLayout.A ? shade(170,30,110,75)
            : b.code == TouchLayout.B ? shade(170,130,40,40) : shade(145,24,28,35);
        circle(canvas,b.x,b.y,b.radius,fill);
        paint.setStyle(Paint.Style.FILL); paint.setColor(shade(230,240,240,245));
        paint.setTextAlign(Paint.Align.CENTER); paint.setTextSize(b.radius*.6f);
        float width=paint.measureText(label);
        if (width > b.radius*1.5f) paint.setTextSize(paint.getTextSize()*b.radius*1.5f/width);
        canvas.drawText(label,b.x,b.y-(paint.ascent()+paint.descent())/2,paint);
    }
    private void knob(Canvas canvas, float x, float y) {
        paint.setStyle(Paint.Style.FILL); paint.setColor(shade(200,220,225,235));
        canvas.drawCircle(x,y,25*layout.scale,paint);
    }
    @Override protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        if (layout == null || !enabled || layout.menu || idle) return;
        circle(canvas,layout.stick.x,layout.stick.y,layout.stick.radius,shade(145,24,28,35));
        knob(canvas,layout.stick.x+layout.stickX/100f*layout.stick.radius*.6f,layout.stick.y-layout.stickY/100f*layout.stick.radius*.6f);
        for (TouchLayout.Button b : layout.buttons) button(canvas,b,(layout.held & b.code) != 0);
        float[] drag=layout.cameraDrag();
        if (drag != null) {  // the camera's stick where its finger went down
            circle(canvas,drag[0],drag[1],layout.camera.radius,shade(90,24,28,35));
            knob(canvas,drag[0]+layout.cameraX/100f*layout.camera.radius,drag[1]-layout.cameraY/100f*layout.camera.radius);
        }
    }
    @Override protected void onDetachedFromWindow() { release(); super.onDetachedFromWindow(); }
}
