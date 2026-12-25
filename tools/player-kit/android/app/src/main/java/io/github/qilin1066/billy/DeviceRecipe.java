package io.github.qilin1066.billy;

import android.content.Context;
import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import java.util.List;

final class DeviceRecipe {
    private DeviceRecipe() {}

    static File input(Context context) { return LauncherActivity.discFile(context); }
    static File identityFile(Context context) { return input(context); }
    static List<String> compilerFlags() { return List.of(); }

    static void checkDisc(Context context, Path work, File disc, java.util.concurrent.atomic.AtomicBoolean cancel)
            throws IOException, InterruptedException {
        // A refused disc is said in identify's own words (the wrong game, region or revision, and what
        // to do), from what it wrote to the build log, rather than only "Disc check failed (3)".
        File log = DeviceBuild.log(context);
        long before = log.length();
        try {
            DeviceBuild.run(context, work, "Disc check", List.of(DeviceBuild.tool(context, "qilin_lift").getPath(),
                "identify", disc.getPath(), "--json", "--build", "Billy Hatcher and the Giant Egg (USA)"), cancel);
        } catch (ImportCopy.Cancelled e) {
            throw e;  // the player's Cancel, not the disc's fault
        } catch (IOException e) {
            String said = null;
            try (RandomAccessFile in = new RandomAccessFile(log, "r")) {
                long from = Math.max(before, in.length() - 65536);
                byte[] tail = new byte[(int) Math.max(0, in.length() - from)];
                in.seek(from);
                in.readFully(tail);
                said = DiscCheck.message(new String(tail, StandardCharsets.UTF_8));
            } catch (IOException unread) {
                // (the log can't be read: the failure as it was)
            }
            if (said != null) throw new IOException(said, e);
            throw e;
        }
    }

    static void generate(Context context, File disc, Path kit, Path stage, Path output)
            throws IOException, InterruptedException {
        Path dol = stage.resolve("main.dol");
        DeviceBuild.runAgain(context, stage, "Disc extraction", List.of(DeviceBuild.tool(context, "qilin_disc").getPath(),
            "dol", disc.getPath(), dol.toString()), output);
        DeviceBuild.runAgain(context, stage, "Game recompiler", List.of(DeviceBuild.tool(context, "qilin_lift").getPath(),
            // --plans: the disc's own release's plan, or GEZE8P's moved to it by shape (as the desktop
            // kit's game.sh step.2): checkDisc takes a European or Japanese disc whose places are found.
            "lift", dol.toString(), "-o", output.toString(), "--plans", kit.resolve("plans").toString(),
            "--files", "96", "--movie-disc", disc.getPath()), output);
        DeviceBuild.runAgain(context, stage, "Audio recompiler", List.of(DeviceBuild.tool(context, "qilin_dsp").getPath(),
            "lift", dol.toString(), "-o", output.resolve("dsp_ucode.cpp").toString()), output);
    }
}
