package io.github.qilin1066.billy;

import android.content.Context;
import java.io.File;
import java.io.IOException;
import java.nio.file.Path;
import java.util.List;

final class DeviceRecipe {
    private DeviceRecipe() {}

    static File input(Context context) { return LauncherActivity.discFile(context); }
    static File identityFile(Context context) { return input(context); }
    static List<String> compilerFlags() { return List.of(); }

    static void checkDisc(Context context, Path work, File disc) throws IOException, InterruptedException {
        DeviceBuild.run(context, work, "Disc check", List.of(DeviceBuild.tool(context, "qilin_lift").getPath(),
            "identify", disc.getPath(), "--json", "--build", "Billy Hatcher and the Giant Egg (USA)"));
    }

    static void generate(Context context, File disc, Path kit, Path stage, Path output)
            throws IOException, InterruptedException {
        Path dol = stage.resolve("main.dol");
        DeviceBuild.run(context, stage, "Disc extraction", List.of(DeviceBuild.tool(context, "qilin_disc").getPath(),
            "dol", disc.getPath(), dol.toString()));
        DeviceBuild.run(context, stage, "Game recompiler", List.of(DeviceBuild.tool(context, "qilin_lift").getPath(),
            // --plans: the disc's own release's plan, or GEZE8P's moved to it by shape (as the desktop
            // kit's game.sh step.2): checkDisc takes a European or Japanese disc whose places are found.
            "lift", dol.toString(), "-o", output.toString(), "--plans", kit.resolve("plans").toString(),
            "--files", "96", "--movie-disc", disc.getPath()));
        DeviceBuild.run(context, stage, "Audio recompiler", List.of(DeviceBuild.tool(context, "qilin_dsp").getPath(),
            "lift", dol.toString(), "-o", output.resolve("dsp_ucode.cpp").toString()));
    }
}
