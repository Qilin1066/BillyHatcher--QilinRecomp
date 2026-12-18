package io.github.qilin1066.billy;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.content.pm.FeatureInfo;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.os.Bundle;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;

public final class LauncherActivity extends Activity {
    private static final int IMPORT = 1, EXPORT_LOG = 2;
    private Button play, choose, log;
    private boolean copying;
    // A disc image being copied in, by this process (the copy's thread outlives the activity when
    // the player goes back and opens the app again meanwhile).
    private static final java.util.concurrent.atomic.AtomicBoolean importing = new java.util.concurrent.atomic.AtomicBoolean();
    private TextView status;
    static File discFile(Context c) {
        File dir = c.getExternalFilesDir(null);
        return new File(dir != null ? dir : c.getFilesDir(), "disc.iso");
    }
    private boolean hasVulkan13() {
        for (FeatureInfo f : getPackageManager().getSystemAvailableFeatures())
            if (PackageManager.FEATURE_VULKAN_HARDWARE_VERSION.equals(f.name) && f.version >= 0x00403000) return true;
        return false;
    }
    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        LinearLayout view = new LinearLayout(this);
        view.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(20 * getResources().getDisplayMetrics().density);
        view.setPadding(pad, pad, pad, pad);
        TextView title = new TextView(this);
        title.setText("Billy Hatcher"); title.setTextSize(28);
        title.setTypeface(null, android.graphics.Typeface.BOLD); view.addView(title);
        TextView notice = new TextView(this);
        notice.setText("Experimental Android build\nAndroid 13+ · ARM64 · Vulkan 1.3");
        notice.setTextSize(14); notice.setPadding(0, 8, 0, pad); view.addView(notice);
        status = new TextView(this); status.setTextSize(18);
        status.setTypeface(null, android.graphics.Typeface.BOLD); view.addView(status);
        TextView instruction = new TextView(this);
        instruction.setText(DeviceBuild.installed(this)
            ? "Choose your own USA game image. The app will copy it and build the game on this device."
            : "Choose the same USA game image you used on your PC. It is saved on this phone, so allow space for a full copy.");
        instruction.setPadding(0, 8, 0, 12); view.addView(instruction);
        choose = new Button(this); choose.setAllCaps(false); view.addView(choose);
        choose.setOnClickListener(v -> {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT).setType("*/*").addCategory(Intent.CATEGORY_OPENABLE);
            startActivityForResult(i, IMPORT);
        });
        play = new Button(this); play.setText("Play"); play.setAllCaps(false); view.addView(play);
        play.setOnClickListener(v -> {
            if (DeviceBuild.ready(this)) startActivity(new Intent(this, GameActivity.class));
            else buildGame();
        });
        android.content.SharedPreferences preferences = getSharedPreferences("controls", MODE_PRIVATE);
        CheckBox touch = new CheckBox(this); touch.setText("Use touch controls");
        touch.setChecked(preferences.getBoolean("touch", true)); view.addView(touch);
        touch.setOnCheckedChangeListener((button, checked) -> preferences.edit().putBoolean("touch", checked).apply());
        Button help = new Button(this); help.setText("Controls & setup help"); help.setAllCaps(false); view.addView(help);
        help.setOnClickListener(v -> message("Playing Billy Hatcher",
            "Game image: choose your own USA GEZE8P revision 0 ISO, GCM or CISO (European GEZP8P and Japanese GEZJ8P revision 0 untested), the same one used to create this app. Convert RVZ/WIA to ISO with Dolphin on your PC first.\n\n"
            + "Touch controls: the stick at the bottom left moves Billy. A, B, X and Y sit as on a GameCube controller at the bottom right, with Z above them; L and R are at the sides and Start at the top. Drag anywhere else on the right half to turn the camera (the C-stick).\n\n"
            + "Tap Settings in-game for the touch-operated settings menu.\n\n"
            + "Switch off touch controls to use a controller. Settings stays available either way.\n\n"
            + "Reset and restoring a save close the app. Open it again to restart. Device testing is still needed."));
        log = new Button(this); log.setText("Save troubleshooting log"); log.setAllCaps(false); view.addView(log);
        log.setOnClickListener(v -> {
            if (!logFile().isFile()) { message("No log yet", "Build or start the game first."); return; }
            startActivityForResult(new Intent(Intent.ACTION_CREATE_DOCUMENT).setType("text/plain")
                .addCategory(Intent.CATEGORY_OPENABLE).putExtra(Intent.EXTRA_TITLE, logFile().getName()), EXPORT_LOG);
        });
        android.widget.ScrollView scroll = new android.widget.ScrollView(this);
        scroll.addView(view); setContentView(scroll);
        // A copy cut short by the app being closed or killed leaves its partial file, as large as the
        // disc image: deleted, unless this process is still copying.
        if (!importing.get()) new File(discFile(this).getParentFile(), "disc.importing").delete();
        update();
        // CI's check of the toolchain in an emulator (a debug APK only): see DeviceBuild.selfTest.
        // Once per launch: not again when the activity is recreated (a rotation, say).
        if (BuildConfig.DEBUG && state == null && getIntent().getBooleanExtra("qilin.selftest", false)) selfTest();
    }
    private void selfTest() {
        copying = true; update();
        new Thread(() -> {
            String result;
            try {
                DeviceBuild.selfTest(this, value -> runOnUiThread(() -> status.setText(value)));
                result = "SELFTEST OK\n";
            } catch (Exception e) {
                result = "SELFTEST FAILED: " + e + "\n";
            }
            try {
                Files.write(DeviceBuild.log(this).toPath(), result.getBytes(java.nio.charset.StandardCharsets.UTF_8),
                    java.nio.file.StandardOpenOption.CREATE, java.nio.file.StandardOpenOption.APPEND);
            } catch (java.io.IOException ignored) {}
            String shown = result.trim();
            runOnUiThread(() -> { copying = false; update(); status.setText(shown); });
        }, "self-test").start();
    }
    private File logFile() {
        File game = new File(getFilesDir(), "qilin/billy/billy.log");
        return !DeviceBuild.installed(this) || game.isFile() && DeviceBuild.ready(this)
            ? game : DeviceBuild.log(this);
    }
    private void update() {
        choose.setEnabled(!copying); log.setEnabled(!copying);
        if (copying) { play.setEnabled(false); return; }
        boolean supported = hasVulkan13();
        boolean imported = discFile(this).isFile();
        boolean ready = imported && DeviceBuild.ready(this);
        status.setText(!supported ? "This device needs a Vulkan 1.3 driver to play."
            : ready ? "Ready to play" : imported ? "Ready to build your game" : "Choose your game to get started");
        choose.setText(discFile(this).isFile() ? "Change game image" : "Choose game image");
        play.setText(DeviceBuild.installed(this) && !ready ? "Build game" : "Play");
        play.setEnabled(supported && imported);
    }
    private void buildGame() {
        copying = true;
        update();
        new Thread(() -> {
            try {
                DeviceBuild.build(this, value -> runOnUiThread(() -> status.setText(value)));
                runOnUiThread(() -> { copying = false; update(); });
            } catch (Exception e) {
                runOnUiThread(() -> {
                    copying = false;
                    update();
                    message("Could not build the game", e.getMessage());
                });
            }
        }, "device-build").start();
    }
    private void message(String title, String text) {
        new AlertDialog.Builder(this).setTitle(title).setMessage(text).setPositiveButton("OK", null).show();
    }
    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (result != RESULT_OK || data == null || data.getData() == null) return;
        if (copying) return;
        if (request == IMPORT && !importing.compareAndSet(false, true)) {
            message("A copy is under way", "The game image chosen before is still being copied. Wait for it to finish, then choose again.");
            return;
        }
        Uri uri = data.getData();
        copying = true; update();
        status.setText(request == IMPORT ? "Copying disc image…" : "Exporting log…");
        new Thread(() -> {
            File temporary = new File(discFile(this).getParentFile(), "disc.importing");
            try {
                if (request == IMPORT) {
                    try (InputStream in = getContentResolver().openInputStream(uri);
                         OutputStream out = new FileOutputStream(temporary)) {
                        if (in == null) throw new java.io.IOException("Cannot open the selected file.");
                        byte[] buffer = new byte[1024 * 1024]; int n; long copied = 0, shown = -1;
                        while ((n = in.read(buffer)) != -1) {
                            out.write(buffer, 0, n); copied += n;
                            long mb = copied / (1024 * 1024);
                            if (mb / 8 != shown) {
                                shown = mb / 8;
                                runOnUiThread(() -> status.setText("Preparing your game… " + mb + " MB copied"));
                            }
                        }
                    }
                    if (DeviceBuild.installed(this)) DeviceBuild.checkDisc(this, temporary);
                    Files.move(temporary.toPath(), discFile(this).toPath(), StandardCopyOption.REPLACE_EXISTING);
                } else if (request == EXPORT_LOG) {
                    try (InputStream in = new FileInputStream(logFile());
                         OutputStream out = getContentResolver().openOutputStream(uri)) {
                        if (out == null) throw new java.io.IOException("Cannot write the log.");
                        byte[] buffer = new byte[65536]; int n;
                        while ((n = in.read(buffer)) != -1) out.write(buffer, 0, n);
                    }
                }
                if (request == IMPORT) importing.set(false);
                runOnUiThread(() -> { copying = false; update(); });
            } catch (Exception e) {
                if (request == IMPORT) temporary.delete();
                if (request == IMPORT) importing.set(false);
                // (The exception's own words, as the build's: "This is ..., another game." rather than "java.io.IOException: ...")
                String why = e.getMessage() != null && !e.getMessage().isEmpty() ? e.getMessage() : e.toString();
                runOnUiThread(() -> { copying = false; update(); message(request == IMPORT ? "Could not use this game image" : "Could not save the log", why); });
            }
        }, "disc-copy").start();
    }
}
