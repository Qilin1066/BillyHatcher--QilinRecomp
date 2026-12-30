package io.github.qilin1066.billy;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.ApplicationExitInfo;
import android.content.ActivityNotFoundException;
import android.content.Context;
import android.content.Intent;
import android.content.pm.FeatureInfo;
import android.content.pm.PackageManager;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.OpenableColumns;
import android.view.WindowManager;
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
    private static final int IMPORT = 1, EXPORT_LOG = 2, EXPORT_SAVES = 3, IMPORT_SAVES = 4;
    private Button play, choose, log, stop, saves, restore, remove;
    // A disc image being copied in, by this process (the copy's thread outlives the activity when
    // the player goes back and opens the app again meanwhile).
    private static final java.util.concurrent.atomic.AtomicBoolean importing = new java.util.concurrent.atomic.AtomicBoolean();
    // The player's Cancel for that copy: it stops at its next block and its partial file is removed.
    private static final java.util.concurrent.atomic.AtomicBoolean stopImport = new java.util.concurrent.atomic.AtomicBoolean();
    // The build's thread while one runs, and whether the player has stopped it (main thread sets both).
    private static Thread building;
    private static volatile boolean stopBuild;
    private static boolean shown;
    private boolean resumed;
    private TextView status;
    // A copy, build or self-test runs on its own thread and can outlast this screen (Android
    // re-creates it for a change it doesn't take in place, or the player leaves and comes back):
    // its state is the process's, and its progress and result go to whichever screen is shown
    // then (main thread only). Before, the result went to the closed screen and the new one
    // offered Build game and Choose game image again while the first build still ran.
    private static boolean busy;
    private static String busyStatus = "";
    private static String[] pendingMessage;  // {title, text}: a result that came while no screen was shown
    private static LauncherActivity current;
    private static final Handler main = new Handler(Looper.getMainLooper());
    private static void progress(String text) {
        main.post(() -> {
            busyStatus = text;
            WorkService.say(text);
            if (current != null && busy) current.status.setText(Say.it(current, text));
        });
    }
    private static void finished(String title, String text) {
        main.post(() -> {
            String done = building != null ? "Ready to play" : "Finished";
            busy = false;
            busyStatus = "";
            building = null;
            WorkService.end();
            if (context != null) WorkNote.end(context.getFilesDir());
            // Built, or stopped by an error, while the player was in another app: said there too.
            if (!shown && !stopBuild && !stopImport.get() && context != null)
                WorkService.done(context, title != null ? title : "Billy Hatcher", title != null ? text : done);
            if (current == null) {
                if (title != null) pendingMessage = new String[] {title, text};
                return;
            }
            current.update();
            if (title != null) current.message(title, text);
        });
    }
    private static Context context;  // the application's (never this screen's), once work has begun
    private void start(String text) {
        context = getApplicationContext();
        busy = true;
        busyStatus = text;
        update();
    }
    // A copy or a build goes on while the player is in another app or the screen is off (WorkService), and says so.
    private void keepGoing(String text) {
        if (checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED)
            requestPermissions(new String[] {android.Manifest.permission.POST_NOTIFICATIONS}, 1);
        WorkService.begin(getApplicationContext(), text);
        WorkNote.begin(getFilesDir(), building != null ? WorkNote.BUILD : WorkNote.COPY);
    }
    // Android's own screens for choosing a file: a few devices have none.
    private void pick(Intent intent, int request) {
        try {
            startActivityForResult(intent, request);
        } catch (ActivityNotFoundException e) {
            message("No file picker", "This device has no app to choose files with. Install a file manager that can, then try again.");
        }
    }
    // The game's reset (or a save restore) ends the game's process after writing this file
    // (billyhatcher/src/restart.cpp): the launcher opens the game again when it is in front again.
    static File restartMarker(Context c) { return new File(c.getFilesDir(), "restart-game"); }
    static File discFile(Context c) {
        File dir = c.getExternalFilesDir(null);
        return new File(dir != null ? dir : c.getFilesDir(), "disc.iso");
    }
    // An image being copied in (disc.importing), and what unpacking it left when it was stopped.
    private static void clearIncoming(Context c) {
        File[] left = discFile(c).getParentFile().listFiles((folder, name) -> name.startsWith("disc.importing"));
        if (left != null) for (File file : left) file.delete();
    }
    private int vulkanVersion() {
        int best = 0;
        for (FeatureInfo f : getPackageManager().getSystemAvailableFeatures())
            if (PackageManager.FEATURE_VULKAN_HARDWARE_VERSION.equals(f.name)) best = Math.max(best, f.version);
        return best;
    }
    // A slider for a percentage of the touch controls' looks (100: as they come), with its value in words.
    private void percent(LinearLayout view, android.content.SharedPreferences preferences, String key, String name, int least, int most) {
        TextView words = new TextView(this); view.addView(words);
        android.widget.SeekBar bar = new android.widget.SeekBar(this); bar.setContentDescription(Say.it(this, name)); view.addView(bar);
        int now = Math.max(least, Math.min(most, preferences.getInt(key, 100)));
        words.setText(Say.it(LauncherActivity.this, name + ": " + now + "%"));
        bar.setMax((most - least) / 5); bar.setProgress((now - least) / 5);
        bar.setOnSeekBarChangeListener(new android.widget.SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(android.widget.SeekBar b, int step, boolean byPlayer) {
                words.setText(Say.it(LauncherActivity.this, name + ": " + (least + step * 5) + "%"));
                if (byPlayer) preferences.edit().putInt(key, least + step * 5).apply();
            }
            @Override public void onStartTrackingTouch(android.widget.SeekBar b) {}
            @Override public void onStopTrackingTouch(android.widget.SeekBar b) {}
        });
    }
    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        current = this;
        LinearLayout view = new LinearLayout(this);
        view.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(20 * getResources().getDisplayMetrics().density);
        view.setPadding(pad, pad, pad, pad);
        TextView title = new TextView(this);
        title.setText(Say.it(this, "Billy Hatcher")); title.setTextSize(28);
        title.setTypeface(null, android.graphics.Typeface.BOLD); view.addView(title);
        TextView notice = new TextView(this);
        notice.setText(Say.it(this, "Experimental Android build\nAndroid 13+ · ARM64 · Vulkan 1.3"));
        notice.setTextSize(14); notice.setPadding(0, 8, 0, pad); view.addView(notice);
        status = new TextView(this); status.setTextSize(18);
        status.setTypeface(null, android.graphics.Typeface.BOLD); view.addView(status);
        TextView instruction = new TextView(this);
        instruction.setText(Say.it(this, DeviceBuild.installed(this)
            ? "Choose your own USA game image. The app will copy it and build the game on this device."
            : "Choose the same USA game image you used on your PC. It is saved on this phone, so allow space for a full copy."));
        instruction.setPadding(0, 8, 0, 12); view.addView(instruction);
        choose = new Button(this); choose.setAllCaps(false); view.addView(choose);
        choose.setOnClickListener(v -> {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT).setType("*/*").addCategory(Intent.CATEGORY_OPENABLE);
            pick(i, IMPORT);
        });
        // A copy of a large image from a slow drive takes minutes: it can be stopped, and nothing changes.
        stop = new Button(this); stop.setText(Say.it(this, "Cancel copy")); stop.setAllCaps(false); view.addView(stop);
        stop.setOnClickListener(v -> {
            if (importing.get()) stopImport.set(true);
            else if (building != null) {
                stopBuild = true;
                building.interrupt();  // (its compilers are ended; what is compiled is kept)
            } else return;
            stop.setEnabled(false);
            progress("Stopping…");
        });
        play = new Button(this); play.setText(Say.it(this, "Play")); play.setAllCaps(false); view.addView(play);
        play.setOnClickListener(v -> {
            if (DeviceBuild.ready(this)) startGame(80);
            else buildGame();
        });
        android.content.SharedPreferences preferences = getSharedPreferences("controls", MODE_PRIVATE);
        CheckBox touch = new CheckBox(this); touch.setText(Say.it(this, "Use touch controls"));
        touch.setChecked(preferences.getBoolean("touch", true)); view.addView(touch);
        touch.setOnCheckedChangeListener((button, checked) -> preferences.edit().putBoolean("touch", checked).apply());
        percent(view, preferences, "touchSize", "Size of the touch controls", 50, 150);
        percent(view, preferences, "touchOpacity", "Strength of the touch controls", 20, 100);
        Button arrange = new Button(this);
        arrange.setText(R.string.arrange_touch_controls);
        arrange.setAllCaps(false);
        arrange.setOnClickListener(v -> startActivity(new Intent(this, ArrangeActivity.class)));
        view.addView(arrange);
        CheckBox buzz = new CheckBox(this); buzz.setText(Say.it(this, "Feel each press"));
        buzz.setChecked(preferences.getBoolean("touchBuzz", false)); view.addView(buzz);
        buzz.setOnCheckedChangeListener((button, checked) -> preferences.edit().putBoolean("touchBuzz", checked).apply());
        Button help = new Button(this); help.setText(Say.it(this, "Controls & setup help")); help.setAllCaps(false); view.addView(help);
        help.setOnClickListener(v -> message("Playing Billy Hatcher",
            (DeviceBuild.installed(this)
              ? "Game image: choose your own GEZE8P, GEZP8P or GEZJ8P image (ISO, GCM, CISO, GCZ, RVZ or WIA, or a ZIP or 7Z with one in it) and tap Build game. USA revision 0 is verified. The app copies it, so it needs that much free space. The build goes on while you use another app or the screen is off, and a notification says when it is done; stopped halfway, it goes on from there.\n\n"
              : "Game image: choose the disc image used to create this app (ISO, GCM, CISO, GCZ, RVZ or WIA).\n\n")
            + "Touch controls: the stick at the bottom left moves Billy. A, B, X and Y sit as on a GameCube controller at the bottom right, with Z above them; L and R are at the sides and Start at the top. Drag anywhere else on the right half to turn the camera (the C-stick).\n\n"
            + "Tap Settings in-game for the touch-operated settings menu.\n\n"
            + "With a controller in use the touch controls disappear until you touch the screen again; they can be switched off as well. Settings stays available either way.\n\n"
            + "Android's Back opens and closes the settings menu (Quit the game is there). The game's reset and restoring a save close the game for a moment and open it again."));
        log = new Button(this); log.setText(Say.it(this, "Save troubleshooting log")); log.setAllCaps(false); view.addView(log);
        log.setOnClickListener(v -> {
            if (!logFile().isFile()) { message("No log yet", "Build or start the game first."); return; }
            pick(new Intent(Intent.ACTION_CREATE_DOCUMENT).setType("text/plain")
                .addCategory(Intent.CATEGORY_OPENABLE).putExtra(Intent.EXTRA_TITLE, logFile().getName()), EXPORT_LOG);
        });
        // The saves (the memory cards, the previous saves and the settings) in one zip the player keeps:
        // uninstalling the app, or a new phone, lost them all.
        saves = new Button(this); saves.setText(Say.it(this, "Export saves")); saves.setAllCaps(false); view.addView(saves);
        saves.setOnClickListener(v -> {
            if (!saveFolder(this).isDirectory()) { message("No saves yet", "Play the game first."); return; }
            pick(new Intent(Intent.ACTION_CREATE_DOCUMENT).setType("application/zip")
                .addCategory(Intent.CATEGORY_OPENABLE).putExtra(Intent.EXTRA_TITLE, "billy-hatcher-saves.zip"), EXPORT_SAVES);
        });
        restore = new Button(this); restore.setText(Say.it(this, "Import saves")); restore.setAllCaps(false); view.addView(restore);
        restore.setOnClickListener(v -> new AlertDialog.Builder(this).setTitle(Say.it(this, "Import saves"))
            .setMessage(Say.it(this, "Replace this phone's saves with those in a saves zip exported by this app? Saves the zip doesn't hold are kept. "
                + "Quit the game first if it is open (Settings, Quit)."))
            .setNegativeButton(Say.it(this, "Cancel"), null)
            .setPositiveButton(Say.it(this, "Choose the zip"), (dialog, which) -> pick(new Intent(Intent.ACTION_OPEN_DOCUMENT)
                .setType("application/zip").addCategory(Intent.CATEGORY_OPENABLE), IMPORT_SAVES))
            .show());
        // The disc's copy and the build take gigabytes: they can be taken off the device, the saves kept.
        remove = new Button(this); remove.setText(Say.it(this, "Remove the game from this device…")); remove.setAllCaps(false); view.addView(remove);
        remove.setOnClickListener(v -> {
            long mb = (discFile(this).length() + DeviceBuild.library(this).length()) >> 20;
            new AlertDialog.Builder(this).setTitle(Say.it(this, "Remove the game?"))
                .setMessage(Say.it(this, "The disc image's copy and the build are taken off this device (about " + mb + " MB). The saves are kept: "
                    + "choose the disc image again to play on where you were."))
                .setNegativeButton(Say.it(this, "Cancel"), null).setPositiveButton(Say.it(this, "Remove"), (dialog, which) -> removeGame()).show();
        });
        android.widget.ScrollView scroll = new android.widget.ScrollView(this);
        scroll.addView(view); setContentView(scroll);
        // Android 15 draws apps under the status bar, the navigation bar and a camera's cut-out.
        scroll.setOnApplyWindowInsetsListener((v, insets) -> {
            android.graphics.Insets bars = insets.getInsets(
                android.view.WindowInsets.Type.systemBars() | android.view.WindowInsets.Type.displayCutout());
            v.setPadding(bars.left, bars.top, bars.right, bars.bottom);
            return android.view.WindowInsets.CONSUMED;
        });
        if (android.os.Build.VERSION.SDK_INT >= 35) {  // the bars' own icons, dark on this light screen
            int dark = android.view.WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                | android.view.WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
            getWindow().getInsetsController().setSystemBarsAppearance(dark, dark);
        }
        // A copy cut short by the app being closed or killed leaves its partial file, as large as the
        // disc image: deleted, unless this process is still copying.
        if (!importing.get()) clearIncoming(this);
        update();
        // A copy or a build that the app was ended in the middle of.
        if (!busy && pendingMessage == null) pendingMessage = WorkNote.left(getFilesDir());
        if (pendingMessage != null) {
            String[] m = pendingMessage;
            pendingMessage = null;
            message(m[0], m[1]);
        }
        // CI's check of the toolchain in an emulator (a debug APK only): see DeviceBuild.selfTest.
        // Once per launch: not again when the activity is recreated (a rotation, say).
        if (BuildConfig.DEBUG && state == null && getIntent().getBooleanExtra("qilin.selftest", false)) selfTest();
    }
    @Override protected void onStart() {
        super.onStart();
        shown = true;
        WorkService.seen(this);
    }
    @Override protected void onStop() {
        if (current == this) shown = false;
        super.onStop();
    }
    @Override protected void onPause() {
        play.removeCallbacks(waiting);
        resumed = false;
        super.onPause();
    }
    // A game that has just stopped by itself, said once.
    private void tellGameExit() {
        if (!resumed) return;
        java.util.List<ApplicationExitInfo> runs = GameExit.last(this);
        if (runs.isEmpty()) return;
        ApplicationExitInfo run = runs.get(0);
        android.content.SharedPreferences seen = getSharedPreferences("launcher", MODE_PRIVATE);
        if (run.getTimestamp() <= seen.getLong("exit", 0)) return;
        seen.edit().putLong("exit", run.getTimestamp()).apply();
        String text = GameExit.text(run.getReason(), run.getStatus(), run.getImportance());
        if (!text.isEmpty() && System.currentTimeMillis() - run.getTimestamp() < 10 * 60 * 1000) message("The game stopped", text);
    }
    @Override protected void onResume() {
        super.onResume();
        current = this;
        resumed = true;
        main.postDelayed(this::tellGameExit, 1000);  // (Android notes a process's end a moment after it)
        // Back from the game's process after its reset: the game again, not this screen.
        if (!busy && restartMarker(this).delete() && DeviceBuild.ready(this) && discFile(this).isFile())
            startGame(80);
        else update();
    }
    private Runnable waiting;  // for the last game's end

    // The game just left takes some seconds to end (its save is written last), and one started in its process
    // meanwhile ended with it: that end is waited for, eight seconds at most.
    // Play is off from here: a second tap before the game's screen came up started a second game activity,
    // which SDL refuses by ending the process, the first game with it.
    private void startGame(int looks) {
        waiting = null;
        if (busy) return;
        play.setEnabled(false);
        if (looks > 0 && gameRunning()) {
            status.setText(Say.it(this, "The last game is still ending…"));
            waiting = () -> startGame(looks - 1);
            play.postDelayed(waiting, 100);
            return;
        }
        startActivity(new Intent(this, GameActivity.class));
    }
    // The game's own process, there until it has ended.
    private boolean gameRunning() {
        java.util.List<android.app.ActivityManager.RunningAppProcessInfo> all =
            getSystemService(android.app.ActivityManager.class).getRunningAppProcesses();
        return all != null && all.stream().anyMatch(p -> p.processName.endsWith(":game"));
    }
    @Override protected void onDestroy() {
        if (current == this) current = null;
        super.onDestroy();
    }
    private void selfTest() {
        if (busy) return;
        start("Self-test…");
        Context app = getApplicationContext();
        new Thread(() -> {
            String result;
            try {
                DeviceBuild.selfTest(app, LauncherActivity::progress);
                result = "SELFTEST OK\n";
            } catch (Exception e) {
                result = "SELFTEST FAILED: " + e + "\n";
            }
            try {
                Files.write(DeviceBuild.log(app).toPath(), result.getBytes(java.nio.charset.StandardCharsets.UTF_8),
                    java.nio.file.StandardOpenOption.CREATE, java.nio.file.StandardOpenOption.APPEND);
            } catch (java.io.IOException ignored) {}
            String shown = result.trim();
            main.post(() -> { busy = false; busyStatus = ""; if (current != null) { current.update(); current.status.setText(Say.it(this, shown)); } });
        }, "self-test").start();
    }
    private static File saveFolder(Context c) { return new File(c.getFilesDir(), "qilin"); }
    private File logFile() {
        File game = new File(getFilesDir(), "qilin/billy/billy.log");
        return !DeviceBuild.installed(this) || game.isFile() && DeviceBuild.ready(this)
            ? game : DeviceBuild.log(this);
    }
    // The game was built here and its disc's copy is on the shared storage, which Android doesn't give now. The app
    // asked for the disc again, as if it had never been there.
    private boolean storageAway() {
        return getExternalFilesDir(null) == null && DeviceBuild.library(this).isFile();
    }
    static final String STORAGE_AWAY = "The device's storage isn't available right now, and the game is on it. If this stays so, restart the device.";
    private void update() {
        // The screen stays on while a copy or build runs in front of the player; behind another app, or
        // with the screen switched off, WorkService keeps it going.
        if (busy) getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        else getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        choose.setEnabled(!busy); log.setEnabled(!busy); saves.setEnabled(!busy); restore.setEnabled(!busy); remove.setEnabled(!busy);
        remove.setVisibility(discFile(this).isFile() ? android.view.View.VISIBLE : android.view.View.GONE);
        boolean copying = busy && importing.get(), builds = busy && building != null;
        stop.setText(Say.it(this, builds ? "Stop build" : "Cancel copy"));
        stop.setVisibility(copying || builds ? android.view.View.VISIBLE : android.view.View.GONE);
        stop.setEnabled(copying && !stopImport.get() || builds && !stopBuild);
        if (busy) { play.setEnabled(false); status.setText(Say.it(this, busyStatus)); return; }
        int vulkan = vulkanVersion();
        boolean supported = VulkanSupport.enough(vulkan);
        boolean imported = discFile(this).isFile();
        boolean ready = imported && DeviceBuild.ready(this), away = !imported && storageAway();
        if (away) choose.setEnabled(false);
        status.setText(Say.it(this, !supported ? VulkanSupport.status(vulkan)
            : ready ? "Ready to play" : imported ? "Ready to build your game" : away ? STORAGE_AWAY : "Choose your game to get started"));
        choose.setText(Say.it(this, discFile(this).isFile() ? "Change game image" : "Choose game image"));
        play.setText(Say.it(this, DeviceBuild.installed(this) && !ready ? "Build game" : "Play"));
        play.setEnabled(supported && imported);
    }
    private void removeGame() {
        if (busy) return;
        Context app = getApplicationContext();
        stopBuild = false;
        stopImport.set(false);
        start("Removing the game…");
        new Thread(() -> {
            try {
                DeviceBuild.removeGame(app);
                finished(null, null);
            } catch (Exception e) {
                finished("Could not remove the game", said(e));
            }
        }, "game-remove").start();
    }
    private void buildGame() {
        if (busy) return;
        Context app = getApplicationContext();
        stopBuild = false;
        stopImport.set(false);
        building = new Thread(() -> {
            try {
                DeviceBuild.build(app, LauncherActivity::progress);
                finished(null, null);
            } catch (Exception e) {
                if (stopBuild) finished("Build stopped", "What is already compiled is kept: tap Build game to go on from there.");
                else finished("Could not build the game", ImportCopy.buildProblem(e));
            }
        }, "device-build");
        start("Starting the build…");
        keepGoing("Starting the build…");
        building.start();
    }
    // An exception's own words ("This is ..., another game.") rather than "java.io.IOException: ...".
    private static String said(Exception e) {
        return e.getMessage() != null && !e.getMessage().isEmpty() ? e.getMessage() : e.toString();
    }
    // The bytes a copy may take: Android also gives an app what it can clear of other apps' caches.
    private static long freeSpace(Context context, File folder) {
        long now = folder.getUsableSpace();
        try {
            android.os.storage.StorageManager storage = context.getSystemService(android.os.storage.StorageManager.class);
            return Math.max(now, storage.getAllocatableBytes(storage.getUuidForPath(folder)));
        } catch (java.io.IOException | RuntimeException e) {
            return now;
        }
    }
    private static void makeRoom(Context context, File folder, long bytes) {
        if (bytes <= folder.getUsableSpace()) return;
        try {
            android.os.storage.StorageManager storage = context.getSystemService(android.os.storage.StorageManager.class);
            storage.allocateBytes(storage.getUuidForPath(folder), bytes);
        } catch (java.io.IOException | RuntimeException ignored) {}  // (the copy says so if it doesn't fit)
    }
    // The picked file's size, as its provider tells it (-1: not told).
    private static long selectedSize(Context context, Uri uri) {
        try (Cursor c = context.getContentResolver().query(uri, new String[] {OpenableColumns.SIZE}, null, null, null)) {
            if (c != null && c.moveToFirst() && !c.isNull(0)) return c.getLong(0);
        } catch (RuntimeException ignored) {}
        return -1;
    }
    private void message(String title, String text) {
        // A build or copy can end after Android has closed this screen: no dialog on a closed screen.
        if (isFinishing() || isDestroyed()) return;
        new AlertDialog.Builder(this).setTitle(Say.it(this, title)).setMessage(Say.it(this, text)).setPositiveButton("OK", null).show();
    }
    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (result != RESULT_OK || data == null || data.getData() == null) return;
        if (busy || request < IMPORT || request > IMPORT_SAVES) return;
        if (request == IMPORT && !importing.compareAndSet(false, true)) {
            message("A copy is under way", "The game image chosen before is still being copied. Wait for it to finish, then choose again.");
            return;
        }
        Uri uri = data.getData();
        if (request == IMPORT) stopImport.set(false);
        start(request == IMPORT ? "Copying disc image…" : request == EXPORT_SAVES ? "Exporting saves…"
              : request == IMPORT_SAVES ? "Importing saves…" : "Exporting log…");
        if (request == IMPORT) keepGoing("Copying disc image…");
        Context app = getApplicationContext();
        File log = logFile();
        new Thread(() -> {
            File temporary = new File(discFile(app).getParentFile(), "disc.importing");
            String done = null;
            try {
                if (request == IMPORT) {
                    // The whole image is copied before the old one goes: it must fit beside it.
                    // Said before the copy rather than after filling the phone (and ending in "ENOSPC").
                    long size = selectedSize(app, uri), free = freeSpace(app, temporary.getParentFile());
                    String space = ImportCopy.spaceProblem(size, free);
                    if (space != null) throw new java.io.IOException(space);
                    makeRoom(app, temporary.getParentFile(), size);
                    try (InputStream in = DiscStart.checked(app.getContentResolver().openInputStream(uri),
                             "Billy Hatcher and the Giant Egg", "GEZ");
                         FileOutputStream out = new FileOutputStream(temporary)) {
                        if (in == null) throw new java.io.IOException("Cannot open the selected file.");
                        ImportCopy.copy(in, out, size, stopImport, copied -> progress(ImportCopy.progressText(copied, size)));
                        // On the storage before it replaces the old image: a phone switched off just after
                        // the move kept neither whole.
                        out.getFD().sync();
                    }
                    if (DeviceBuild.installed(app)) {
                        progress("Unpacking the disc image…");
                        DeviceBuild.unpackDisc(app, temporary, stopImport);
                        progress("Checking your game image…");
                        // Cancel stops the check too (identify reads the whole image), at once.
                        DeviceBuild.checkDisc(app, temporary, stopImport);
                    }
                    // Cancel pressed during the check: the old image stays, as for one during the copy.
                    if (stopImport.get()) throw new ImportCopy.Cancelled();
                    Files.move(temporary.toPath(), discFile(app).toPath(), StandardCopyOption.REPLACE_EXISTING);
                } else if (request == EXPORT_SAVES) {
                    try (OutputStream out = app.getContentResolver().openOutputStream(uri, "wt")) {
                        if (out == null) throw new java.io.IOException("Cannot write the saves' file.");
                        SaveArchive.write(saveFolder(app), out);
                    }
                } else if (request == IMPORT_SAVES) {
                    // A game just left still wrote its last save, over the one restored.
                    if (!DeviceBuild.endGameProcess(app)) throw new java.io.IOException("The last game is still closing. Try again in a moment.");
                    try (InputStream in = app.getContentResolver().openInputStream(uri)) {
                        if (in == null) throw new java.io.IOException("Cannot read the saves' file.");
                        int restored = SaveArchive.restore(in, app.getFilesDir().toPath());
                        done = restored + (restored == 1 ? " file" : " files") + " restored. The game uses them the next time it starts.";
                    }
                } else {
                    try (InputStream in = new FileInputStream(log);
                         // "wt": some providers open "w" without truncating, so a shorter log over a
                         // longer file kept the old one's tail.
                         OutputStream out = app.getContentResolver().openOutputStream(uri, "wt")) {
                        if (out == null) throw new java.io.IOException("Cannot write the log.");
                        byte[] buffer = new byte[65536]; int n;
                        while ((n = in.read(buffer)) != -1) out.write(buffer, 0, n);
                    }
                }
                if (request == IMPORT) importing.set(false);
                finished(done != null ? "Saves imported" : null, done);
            } catch (Exception e) {
                if (request == IMPORT) clearIncoming(app);
                if (request == IMPORT) importing.set(false);
                if (e instanceof ImportCopy.Cancelled) finished("Copy stopped", e.getMessage());
                else finished(request == IMPORT ? "Could not use this game image" : request == EXPORT_SAVES ? "Could not export the saves"
                              : request == IMPORT_SAVES ? "Could not import the saves" : "Could not save the log",
                              request == IMPORT ? ImportCopy.explain(e) : said(e));
            }
        }, "disc-copy").start();
    }
}
