package io.github.qilin1066.billy;

// The Android touch controller's layout and fingers (TouchLayout) on a desktop JVM.
public final class TouchLayoutTest {
    static int checks;
    static void check(boolean value, String message) {
        ++checks;
        if (!value) throw new AssertionError(message);
    }
    static TouchLayout.Button button(TouchLayout l, int code) {
        TouchLayout.Button found = null;
        for (TouchLayout.Button b : l.buttons) if (b.code == code) { check(found == null, "one button for " + code); found = b; }
        if (found == null) throw new AssertionError("missing button " + code);
        return found;
    }
    public static void main(String[] args) {
        TouchLayout custom = new TouchLayout(1920, 1080, 3, 40, 0, 0, 24);
        TouchLayout.Button movable = custom.stick;
        float oldX = movable.x;
        custom.applyPlaces("malformed=NaN,0.2;");
        check(movable.x == oldX, "invalid saved positions leave the usual place");
        custom.moveButton(movable, 960, 480);
        String savedPosition = custom.placesWith(null, movable);
        TouchLayout restored = new TouchLayout(1920, 1080, 3, 40, 0, 0, 24);
        restored.applyPlaces(savedPosition);
        check(Math.abs(restored.stick.x - 960) < .01f && Math.abs(restored.stick.y - 480) < .01f,
            "saved positions use the same layout as gameplay");
        restored.moveButton(restored.stick, -50, -50);
        check(restored.stick.x - restored.stick.radius >= 39.99f && restored.stick.y - restored.stick.radius >= -.01f,
            "moved controls stay inside display insets");
        // The Settings button lies over the top right corner: a control put there took no touches.
        for (float[] at : new float[][] {{1920,0},{1700,0},{1920,200},{1560,100}}) {
            restored.moveButton(restored.stick, at[0], at[1]);
            check(restored.stick.x + restored.stick.radius < 1920-108*3 || restored.stick.y - restored.stick.radius > 56*3,
                "a moved control stays clear of Settings");
            check(restored.stick.x + restored.stick.radius <= 1920 && restored.stick.y + restored.stick.radius <= 1080-24, "and inside");
        }

        TouchLayout l=new TouchLayout(1920,1080,3,40,0,0,24);
        l.mode(true,false);
        TouchLayout.Button a=button(l,TouchLayout.A), b=button(l,TouchLayout.B), x=button(l,TouchLayout.X), y=button(l,TouchLayout.Y);
        TouchLayout.Button z=button(l,TouchLayout.Z), lt=button(l,TouchLayout.L), rt=button(l,TouchLayout.R), start=button(l,TouchLayout.START);
        check(l.buttons.length == 8, "the desktop pad's buttons, no D-pad");
        for (TouchLayout.Button o : new TouchLayout.Button[] {b,x,y}) check(o.radius < a.radius, "A is the largest face button, as on the controller");
        check(b.x < a.x && b.y > a.y && x.x > a.x && y.y < a.y, "B below left of A, X to its right, Y above");
        check(lt.x < l.stick.x && rt.x > a.x && start.y < y.y, "L and R at the sides, Start at the top");
        float freeX=40+(1920-40)*.7f, freeY=1056*.45f;
        for (TouchLayout.Button o : l.buttons) check(!o.contains(freeX,freeY), "the camera test's place is free of buttons");

        check(l.down(10,l.stick.x,l.stick.y), "a finger on the stick takes it");
        l.move(10,l.stick.x+l.stick.radius*2,l.stick.y);
        check(l.stickX == 100 && l.stickY == 0, "dragging beyond the stick clamps its range");
        check(l.down(21,a.x,a.y) && l.down(37,freeX,freeY), "other fingers can hold A and turn the camera together");
        l.move(37,freeX,freeY-l.camera.radius/2);
        check(l.held == TouchLayout.A && l.stickX == 100 && l.cameraX == 0 && l.cameraY == 50, "moving, jumping and the camera at once");
        float[] drag=l.cameraDrag();
        check(drag != null && drag[0] == freeX && drag[1] == freeY, "the camera's stick is where its finger went down");
        check(!l.down(38,freeX+10,freeY+10), "a second camera finger is not taken");
        l.move(37,freeX-l.camera.radius*3,freeY+l.camera.radius*3);
        check(l.cameraX < 0 && l.cameraY < 0 && Math.hypot(l.cameraX,l.cameraY) <= 101, "a long camera drag keeps a circular range");
        l.up(37); check(l.cameraX == 0 && l.cameraY == 0 && l.cameraDrag() == null && l.held == TouchLayout.A, "letting the camera go centres it");
        l.down(99,b.x,b.y);
        check(l.held == (TouchLayout.A|TouchLayout.B), "A and B held together");
        l.up(21); check(l.held == TouchLayout.B && l.stickX == 100, "letting A go keeps the other fingers");
        l.move(99,b.x,b.y+b.radius*3); check(l.held == 0, "dragging off a button lets it go");
        l.move(99,b.x,b.y); check(l.held == TouchLayout.B, "dragging back onto a held button presses it again");
        l.up(99);
        check(l.down(50,z.x,z.y) && l.down(51,lt.x,lt.y) && l.down(52,rt.x,rt.y) && l.down(53,start.x,start.y),
              "Z, L, R and Start each have a place of their own");
        check(l.held == (TouchLayout.Z|TouchLayout.L|TouchLayout.R|TouchLayout.START), "and can be held together");
        for (TouchLayout.Button o : l.buttons) check(!o.contains(500,500), "the left half's test place is free of buttons");
        check(!l.stick.contains(500,500) && !l.down(60,500,500) && l.cameraDrag() == null, "the left half off the stick is no camera");
        l.mode(true,true); check(l.held == 0 && l.stickX == 0 && l.cameraX == 0, "opening the settings menu lets every finger go");
        check(!l.down(1,a.x,a.y), "the controls don't take the menu's touches at A");
        check(!l.down(2,freeX,freeY), "nor in the camera's space");
        check(!l.down(3,l.stick.x,l.stick.y), "nor at the stick");
        l.mode(false,false);
        check(!l.down(4,a.x,a.y) && !l.down(5,freeX,freeY), "the launcher's switch turns every control off");
        l.clear(); check(l.held == 0 && l.stickX == 0 && l.stickY == 0 && l.cameraY == 0, "cancel or the background can't leave anything held");

        for (int[] size : new int[][] {{1280,720,2},{1920,1080,3},{2560,1600,2},{800,480,1},{2400,1080,3}}) for (float chosen : new float[] {1f,.5f,1.25f,1.5f}) {
            float left=32, top=16, right=24, bottom=16;
            l=new TouchLayout(size[0],size[1],size[2],left,top,right,bottom,chosen);
            for (TouchLayout.Button o : l.buttons) {
                check(o.x-o.radius >= left && o.x+o.radius <= size[0]-right && o.y-o.radius >= top && o.y+o.radius <= size[1]-bottom,
                      "buttons stay in the safe area");
                for (TouchLayout.Button p : l.buttons) if (o != p)
                    check(Math.hypot(o.x-p.x,o.y-p.y) > o.radius+p.radius, "button hit areas do not overlap");
                check(Math.hypot(o.x-l.stick.x,o.y-l.stick.y) > o.radius+l.stick.radius, "buttons do not overlap the stick");
            }
            TouchLayout.Button r=button(l,TouchLayout.R);
            check(r.y-r.radius >= top+56*size[2], "R is below the Settings button");
            check(!l.holding(), "no finger on the controls yet");
            l.mode(true,false);
            l.down(1,l.stick.x,l.stick.y); l.move(1,l.stick.x+l.stick.radius,l.stick.y-l.stick.radius);
            check(l.stickX > 0 && l.stickY > 0 && Math.hypot(l.stickX,l.stickY) <= 101, "a diagonal keeps the stick's circular range");
        }
        // Half a screen and windows upright: every control a thumb wide (48 dp), apart, inside and clear of Settings.
        for (int[] window : new int[][] {{400,360},{360,800},{340,340},{420,700},{380,336},{500,420}}) for (float density : new float[] {1.5f,2,3.5f}) {
            l=new TouchLayout(window[0]*density,window[1]*density,density,0,0,0,0,1);
            l.mode(true,false);
            java.util.List<TouchLayout.Button> narrow=new java.util.ArrayList<>(java.util.Arrays.asList(l.buttons));
            narrow.add(l.stick);
            for (TouchLayout.Button spot : narrow) {
                check(spot.radius*2 >= 47.4f*density,"a thumb wide in a narrow window: " + spot.label);
                check(spot.x-spot.radius >= 0 && spot.x+spot.radius <= window[0]*density && spot.y-spot.radius >= 0 && spot.y+spot.radius <= window[1]*density,"inside a narrow window: " + spot.label);
                check(spot.x+spot.radius < (window[0]-108)*density || spot.y-spot.radius > 56*density,"clear of Settings in a narrow window: " + spot.label);
                for (TouchLayout.Button other : narrow) if (spot != other)
                    check(Math.hypot(spot.x-other.x,spot.y-other.y) > spot.radius+other.radius,"apart in a narrow window: " + spot.label + " " + other.label);
            }
        }
        check(new TouchLayout(800,720,2,0,0,0,0,.6f).stick.radius < new TouchLayout(800,720,2,0,0,0,0,1).stick.radius,"the player's size counts in a narrow window too");
        System.out.println("Touch layout: " + checks + " checks passed");
    }
}
