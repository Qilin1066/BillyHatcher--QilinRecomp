package io.github.qilin1066.billy;

import android.app.Activity;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Insets;
import android.graphics.Paint;
import android.os.Bundle;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.Spinner;
import android.widget.TextView;

public final class ArrangeActivity extends Activity {
    static final String PLACES = "io.github.qilin1066.billy.touchPlaces";
    private SharedPreferences preferences;
    private Preview preview;
    private Spinner controlList;
    private String places;
    private int size;

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        preferences = getSharedPreferences("controls", MODE_PRIVATE);
        places = preferences.getString("touch-places", null);
        size = preferences.getInt("touchSize", 100);
        size = Math.max(50, Math.min(150, size));
        FrameLayout screen = new FrameLayout(this);
        screen.setBackgroundColor(Color.rgb(40, 52, 60));
        preview = new Preview();
        screen.addView(preview, new FrameLayout.LayoutParams(-1, -1));

        LinearLayout toolbar = new LinearLayout(this);
        toolbar.setGravity(Gravity.CENTER);
        controlList = new Spinner(this);
        controlList.setContentDescription(getString(R.string.touch_place_prompt));
        controlList.setOnItemSelectedListener(new android.widget.AdapterView.OnItemSelectedListener() {
            @Override public void onItemSelected(android.widget.AdapterView<?> parent, View item, int position, long id) {
                preview.invalidate();
            }
            @Override public void onNothingSelected(android.widget.AdapterView<?> parent) {}
        });
        toolbar.addView(controlList);
        Button reset = new Button(this);
        reset.setText(R.string.reset_touch_places);
        reset.setOnClickListener(v -> {
            preferences.edit().remove("touch-places").apply();
            places = null;
            preview.rebuild();
        });
        toolbar.addView(reset);
        Button done = new Button(this);
        done.setText(R.string.finish_touch_places);
        done.setOnClickListener(v -> finish());
        toolbar.addView(done);
        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.VERTICAL);
        header.setGravity(Gravity.CENTER_HORIZONTAL);
        header.addView(toolbar);
        TextView instruction = new TextView(this);
        instruction.setText(R.string.touch_place_prompt);
        instruction.setTextColor(Color.WHITE);
        header.addView(instruction);
        screen.addView(header, new FrameLayout.LayoutParams(-2, -2, Gravity.TOP | Gravity.CENTER_HORIZONTAL));
        header.setOnApplyWindowInsetsListener((view, insets) -> {
            view.setPadding(0, insets.getInsets(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout()).top, 0, 0);
            return insets;
        });
        setContentView(screen);
        getWindow().setDecorFitsSystemWindows(false);
        getWindow().getAttributes().layoutInDisplayCutoutMode = android.view.WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        WindowInsetsController bars = screen.getWindowInsetsController();
        if (bars != null) {
            bars.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            bars.hide(WindowInsets.Type.systemBars());
        }
    }

    private final class Preview extends View {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private Insets safe = Insets.NONE;
        private TouchLayout layout;
        private TouchLayout.Button[] controls = new TouchLayout.Button[0];
        private TouchLayout.Button dragging;
        private int finger = -1;

        Preview() {
            super(ArrangeActivity.this);
            setContentDescription(getString(R.string.touch_place_prompt));
        }

        @Override public WindowInsets onApplyWindowInsets(WindowInsets insets) {
            safe = insets.getInsets(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            rebuild();
            return insets;
        }
        @Override protected void onSizeChanged(int width, int height, int oldWidth, int oldHeight) { rebuild(); }

        private void rebuild() {
            if (getWidth() <= safe.left + safe.right || getHeight() <= safe.top + safe.bottom) return;
            dragging = null;
            finger = -1;
            layout = new TouchLayout(getWidth(), getHeight(), getResources().getDisplayMetrics().density,
                safe.left, safe.top, safe.right, safe.bottom, size / 100f);
            layout.applyPlaces(places);
            controls = layout.movableButtons();
            int previous = controlList.getSelectedItemPosition();
            String[] labels = new String[controls.length];
            for (int i = 0; i < controls.length; ++i) labels[i] = label(controls[i]);
            ArrayAdapter<String> adapter = new ArrayAdapter<>(ArrangeActivity.this, android.R.layout.simple_spinner_item, labels);
            adapter.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
            controlList.setAdapter(adapter);
            if (previous >= 0 && previous < controls.length) controlList.setSelection(previous);
            invalidate();
        }

        private String label(TouchLayout.Button button) {
            if (button == layout.stick && button.label.isEmpty()) return getString(R.string.touch_stick_name);
            return button.label;
        }

        @Override protected void onDraw(Canvas canvas) {
            canvas.drawColor(Color.rgb(40, 52, 60));
            int selected = controlList.getSelectedItemPosition();
            paint.setTextAlign(Paint.Align.CENTER);
            for (int i = 0; i < controls.length; ++i) {
                TouchLayout.Button button = controls[i];
                paint.setColor(i == selected ? Color.rgb(35, 115, 142) : Color.rgb(65, 78, 87));
                canvas.drawCircle(button.x, button.y, button.radius, paint);
                paint.setColor(Color.WHITE);
                paint.setTextSize(Math.max(12, button.radius * .48f));
                canvas.drawText(label(button), button.x, button.y - (paint.ascent() + paint.descent()) / 2, paint);
            }
        }

        @Override public boolean onTouchEvent(MotionEvent event) {
            int action = event.getActionMasked();
            if (layout == null) return false;
            if (action == MotionEvent.ACTION_DOWN) {
                int selected = controlList.getSelectedItemPosition();
                if (selected < 0 || selected >= controls.length) return false;
                finger = event.getPointerId(0);
                dragging = controls[selected];
            }
            if (dragging == null) return false;
            if (action == MotionEvent.ACTION_CANCEL) {
                rebuild();
                return true;
            }
            int index = event.findPointerIndex(finger);
            if (index < 0) return true;
            if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_MOVE ||
                ((action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP) && event.getActionIndex() == index)) {
                layout.moveButton(dragging, event.getX(index), event.getY(index));
                invalidate();
                if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP) {
                    places = layout.placesWith(places, dragging);
                    preferences.edit().putString("touch-places", places).apply();
                    dragging = null;
                    finger = -1;
                    performClick();
                }
            }
            return true;
        }

        @Override public boolean performClick() { super.performClick(); return true; }
    }
}
