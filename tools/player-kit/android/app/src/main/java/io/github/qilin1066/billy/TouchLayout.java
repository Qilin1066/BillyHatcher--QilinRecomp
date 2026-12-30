package io.github.qilin1066.billy;

import java.util.HashMap;
import java.util.Map;

// Geometry and multi-pointer input without Android dependencies: the same
// implementation is exercised by the desktop JVM tests (tools/tests/android).
// The GameCube controller as the desktop game maps it (settings.cpp's
// default_controls), laid out for a 3D platformer: the stick at the bottom
// left; A, with B, X and Y around it as on the controller, at the bottom
// right and Z above them; L and R at the sides below the Settings button;
// Start at the top. A finger put down anywhere else on the right half is the
// C-stick (the camera): dragging it from where it went down tilts the stick.
final class TouchLayout {
    static final int STICK = -1, CAMERA = -2;
    // The SDK's PAD_BUTTON_* bits (billyhatcher/src/input.hpp).
    static final int Z = 0x10, R = 0x20, L = 0x40, A = 0x100, B = 0x200, X = 0x400, Y = 0x800, START = 0x1000;
    static final class Button {
        final String label;
        final int code;
        float x, y;
        final float radius;
        Button(String label, int code, float x, float y, float radius) {
            this.label = label; this.code = code; this.x = x; this.y = y; this.radius = radius;
        }
        boolean contains(float px, float py) { return (px-x)*(px-x)+(py-y)*(py-y) <= radius*radius; }
    }
    private static final class Pointer {
        final Button button;
        final float startX, startY;
        float x, y;
        Pointer(Button button, float x, float y) { this.button = button; startX = x; startY = y; this.x = x; this.y = y; }
    }
    // A window narrower than the controls' usual size asks for (split screen, a window upright): the same scale made
    // them half a thumb wide. Android advises 48 dp for one, so there they keep that and stand closer together.
    private static final float NARROW = .7f;
    final float scale;
    private final float areaLeft, areaTop, areaWidth, areaHeight, density;
    final Button stick, camera;
    final Button[] buttons;
    private final float cameraLeft;  // camera drags start right of this
    private final Map<Integer, Pointer> pointers = new HashMap<>();
    boolean menu, enabled;
    int held, stickX, stickY, cameraX, cameraY;
    TouchLayout(float width, float height, float density, float left, float top, float right, float bottom) {
        this(width,height,density,left,top,right,bottom,1f);
    }
    // `size`: the player's own, as a part of the usual. Larger only as far as Z stays clear of R.
    TouchLayout(float width, float height, float density, float left, float top, float right, float bottom, float size) {
        this.density = density;
        areaLeft = left;
        areaTop = top;
        areaWidth = width - left - right;
        areaHeight = height - top - bottom;
        float w = width-left-right, h = height-top-bottom, edge = height-bottom, end = width-right;
        float fit = Math.min(w/800, h/420);
        boolean narrow = fit > 0 && fit < NARROW*density;
        // (Narrow: a dp, times the player's size, as far as 340 by 290 of them fit.)
        float u = Math.min(density*size, Math.min(w/340, h/290));
        scale = narrow ? .76f*u : Math.min(density*1.1f*size, fit*Math.min(size,1.15f));
        if (narrow) {
            // Each in dp from its corner; L and R at the sides above the rest, Settings in the corner over R.
            stick = new Button("Move", STICK, left+64*u, edge-64*u, 56*u);
            buttons = new Button[] {
                new Button("A", A, end-86*u, edge-80*u, 30*u),
                new Button("B", B, end-140*u, edge-44*u, 24*u),
                new Button("X", X, end-30*u, edge-88*u, 24*u),
                new Button("Y", Y, end-92*u, edge-142*u, 24*u),
                new Button("Z", Z, end-34*u, edge-146*u, 24*u),
                new Button("L", L, left+30*u, edge-200*u, 24*u),
                new Button("R", R, end-30*u, edge-200*u, 24*u),
                new Button("Start", START, left+w/2, top+32*u, 24*u)
            };
        } else {
            float margin = 20*scale, face = 28*scale;
            stick = new Button("Move", STICK, left+96*scale, edge-104*scale, 74*scale);
            // A at the middle of the face buttons, as on the controller: B below
            // and left of it, X to its right, Y above.
            float ax = end-margin-face-80*scale, ay = edge-margin-face-30*scale;
            // L and R clear of GameActivity's Settings button (48 dp from 8 dp down).
            float shoulderY = top+Math.max(100*scale, 64*density+30*scale);
            buttons = new Button[] {
                new Button("A", A, ax, ay, 38*scale),
                new Button("B", B, ax-80*scale, ay+30*scale, face),
                new Button("X", X, ax+80*scale, ay-10*scale, face),
                new Button("Y", Y, ax-10*scale, ay-80*scale, face),
                new Button("Z", Z, ax+70*scale, ay-110*scale, 24*scale),
                new Button("L", L, left+margin+30*scale, shoulderY, 30*scale),
                new Button("R", R, end-margin-30*scale, shoulderY, 30*scale),
                new Button("Start", START, left+w/2, top+margin+24*scale, 24*scale)
            };
        }
        // Its radius: how far a camera drag goes for the C-stick's whole tilt.
        camera = new Button("Camera", CAMERA, 0, 0, 60*scale);
        cameraLeft = left+w/2;
    }
    // Store each centre relative to the usable screen, independent of density and orientation.
    Button[] movableButtons() {
        Button[] fixed = {stick};
        Button[] all = java.util.Arrays.copyOf(buttons, buttons.length + fixed.length);
        System.arraycopy(fixed, 0, all, buttons.length, fixed.length);
        return all;
    }

    private static String placeKey(Button button) { return Integer.toString(button.code); }

    void applyPlaces(String places) {
        if (places == null || places.isEmpty() || areaWidth <= 0 || areaHeight <= 0) return;
        Button[] controls = movableButtons();
        for (String item : places.split(";")) {
            int equals = item.indexOf('='), comma = item.indexOf(',', equals + 1);
            if (equals < 0 || comma < 0) continue;
            try {
                float x = Float.parseFloat(item.substring(equals + 1, comma));
                float y = Float.parseFloat(item.substring(comma + 1));
                if (!Float.isFinite(x) || !Float.isFinite(y) || x < 0 || y < 0 || x > 1 || y > 1) continue;
                String key = item.substring(0, equals);
                for (Button control : controls)
                    if (placeKey(control).equals(key)) moveButton(control, areaLeft + x * areaWidth, areaTop + y * areaHeight);
            } catch (NumberFormatException ignored) {
                // An unreadable position leaves the normal placement in use.
            }
        }
    }

    private static float inside(float coordinate, float start, float length, float radius) {
        if (length < radius * 2) return start + length / 2;
        return Math.max(start + radius, Math.min(start + length - radius, coordinate));
    }

    void moveButton(Button control, float x, float y) {
        control.x = inside(x, areaLeft, areaWidth, control.radius);
        control.y = inside(y, areaTop, areaHeight, control.radius);
        // Clear of the game's Settings button (GameActivity: 96 x 48 dp, 8 dp down and 12 dp in from the top right),
        // which lies over the controls and took their touches: beside it or under it, whichever is nearer.
        float r = control.radius + 1, beside = areaLeft + areaWidth - 108 * density - r, under = areaTop + 56 * density + r;
        if (control.x <= beside || control.y >= under) return;
        boolean left = beside - r >= areaLeft, down = under + r <= areaTop + areaHeight;
        if (left && (!down || control.x - beside <= under - control.y)) control.x = beside;
        else if (down) control.y = under;
    }

    String placesWith(String places, Button control) {
        if (areaWidth <= 0 || areaHeight <= 0) return places;
        String key = placeKey(control) + "=";
        StringBuilder updated = new StringBuilder();
        if (places != null)
            for (String item : places.split(";"))
                if (!item.isEmpty() && !item.startsWith(key)) updated.append(item).append(';');
        return updated.append(key).append((control.x - areaLeft) / areaWidth).append(',')
            .append((control.y - areaTop) / areaHeight).append(';').toString();
    }

    void mode(boolean enabled, boolean menu) {
        if (this.enabled != enabled || this.menu != menu) clear();
        this.enabled = enabled; this.menu = menu;
    }
    boolean down(int id, float x, float y) {
        Button found = null;
        if (enabled && !menu) {
            if (stick.contains(x,y) && pointers.values().stream().noneMatch(p -> p.button == stick)) found = stick;
            for (Button b : buttons) if (b.contains(x,y)) found = b;
            if (found == null && x >= cameraLeft && pointers.values().stream().noneMatch(p -> p.button == camera)) found = camera;
        }
        if (found == null) return false;
        pointers.put(id,new Pointer(found,x,y)); sample(); return true;
    }
    void move(int id, float x, float y) {
        Pointer p = pointers.get(id);
        if (p != null) { p.x=x; p.y=y; sample(); }
    }
    void up(int id) {
        pointers.remove(id);
        sample();
    }
    boolean holding() { return !pointers.isEmpty(); }
    void clear() { pointers.clear(); held=stickX=stickY=cameraX=cameraY=0; }
    // The camera drag as {from x, from y, finger x, finger y}, for drawing; null without one.
    float[] cameraDrag() {
        for (Pointer p : pointers.values()) if (p.button == camera) return new float[] {p.startX,p.startY,p.x,p.y};
        return null;
    }
    // -100..100 each way, within a circle (a diagonal is no further than straight).
    private static int[] tilt(float dx, float dy, float range) {
        float x=dx/range, y=-dy/range;
        float length=(float)Math.sqrt(x*x+y*y), divisor=Math.max(1,length);
        return new int[] { Math.round(x/divisor*100), Math.round(y/divisor*100) };
    }
    private void sample() {
        held=stickX=stickY=cameraX=cameraY=0;
        for (Pointer p : pointers.values()) {
            if (p.button == stick) {
                int[] t=tilt(p.x-stick.x,p.y-stick.y,stick.radius);
                stickX=t[0]; stickY=t[1];
            } else if (p.button == camera) {
                int[] t=tilt(p.x-p.startX,p.y-p.startY,camera.radius);
                cameraX=t[0]; cameraY=t[1];
            } else if (p.button.contains(p.x,p.y)) held |= p.button.code;
        }
    }
}
