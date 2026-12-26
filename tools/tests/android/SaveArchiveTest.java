package io.github.qilin1066.billy;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

// The launcher's saves zip (SaveArchive.java), exported and imported, on a desktop JVM
// (android_touch_test.py runs it).
public final class SaveArchiveTest {
    private static int failures;
    private static void check(boolean ok, String what) {
        System.out.println((ok ? "ok " : "FAIL ") + what);
        if (!ok) ++failures;
    }
    private static void put(Path file, String text) throws IOException {
        Files.createDirectories(file.getParent());
        Files.write(file, text.getBytes(StandardCharsets.UTF_8));
    }
    private static String read(Path file) throws IOException {
        return new String(Files.readAllBytes(file), StandardCharsets.UTF_8);
    }
    private static byte[] zip(String... namesAndTexts) throws IOException {
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        try (ZipOutputStream zip = new ZipOutputStream(bytes)) {
            for (int i = 0; i < namesAndTexts.length; i += 2) {
                zip.putNextEntry(new ZipEntry(namesAndTexts[i]));
                zip.write(namesAndTexts[i + 1].getBytes(StandardCharsets.UTF_8));
                zip.closeEntry();
            }
        }
        return bytes.toByteArray();
    }
    private static boolean refused(byte[] archive, Path root) {
        try {
            SaveArchive.restore(new ByteArrayInputStream(archive), root);
            return false;
        } catch (IOException e) {
            return true;
        }
    }
    public static void main(String[] args) throws Exception {
        Path phone = Files.createTempDirectory("saves-phone"), other = Files.createTempDirectory("saves-other");
        put(phone.resolve("qilin/billy/card-a/save.gci"), "progress");
        put(phone.resolve("qilin/billy/save-backups/old.gci"), "history");
        put(phone.resolve("qilin/billy/billy.ini"), "touch=1");
        put(phone.resolve("qilin/billy/billy.log"), "log");
        put(phone.resolve("qilin/billy/pipelines.bin"), "cache");
        put(phone.resolve("qilin/billy/captures/shot.png"), "png");
        put(phone.resolve("qilin/billy/textures/load/big.dds"), "pack");
        put(phone.resolve("qilin/billy/billy.lock"), "");
        ByteArrayOutputStream exported = new ByteArrayOutputStream();
        SaveArchive.write(phone.resolve("qilin").toFile(), exported);

        // Another phone with an older save and a file the zip doesn't hold.
        put(other.resolve("qilin/billy/card-a/save.gci"), "older");
        put(other.resolve("qilin/billy/keep.txt"), "kept");
        int restored = SaveArchive.restore(new ByteArrayInputStream(exported.toByteArray()), other);
        check(restored == 3, "the saves, their history and settings restored: " + restored);
        check(read(other.resolve("qilin/billy/card-a/save.gci")).equals("progress"), "a save replaces the older one");
        check(read(other.resolve("qilin/billy/save-backups/old.gci")).equals("history"), "the previous saves come too");
        check(read(other.resolve("qilin/billy/keep.txt")).equals("kept"), "a file the zip doesn't hold is kept");
        check(!Files.exists(other.resolve("qilin/billy/billy.log")) && !Files.exists(other.resolve("qilin/billy/pipelines.bin"))
              && !Files.exists(other.resolve("qilin/billy/captures")), "logs, the pipeline cache and captures are never exported");
        check(!Files.exists(other.resolve("qilin.restoring")), "no staging folder left behind");
        check(!Files.exists(other.resolve("qilin/billy/textures")) && !Files.exists(other.resolve("qilin/billy/billy.lock")),
              "texture packs and the running game's lock stay behind");
        check(read(other.resolve("qilin.before-import/qilin/billy/card-a/save.gci")).equals("older"), "the save replaced is kept beside");

        // A file that can't be put in its place: a folder has its name, or a file stands where its folder goes.
        Path stuck = Files.createTempDirectory("saves-stuck");
        put(stuck.resolve("qilin/a.bin"), "mine");
        put(stuck.resolve("qilin/folder/inside"), "x");
        put(stuck.resolve("qilin/file"), "y");
        for (String last : new String[] {"qilin/folder", "qilin/file/save.bin"})
            check(refused(zip("qilin/a.bin", "theirs", "qilin/new.bin", "n", last, "z"), stuck) && read(stuck.resolve("qilin/a.bin")).equals("mine")
                  && !Files.exists(stuck.resolve("qilin/new.bin")) && read(stuck.resolve("qilin/folder/inside")).equals("x")
                  && read(stuck.resolve("qilin/file")).equals("y"), "an import that fails at " + last + " changes nothing");

        // Anything but an export of this app's is refused, and changes nothing.
        check(refused(zip("../evil.so", "x"), other) && !Files.exists(other.getParent().resolve("evil.so")), "a path out of the folder is refused");
        check(refused(zip("qilin/../../evil", "x"), other), "a path that climbs out of qilin/ is refused");
        check(refused(zip("lib/libmain.so", "x"), other), "a file outside qilin/ is refused");
        check(refused(zip("qilin/billy/card-a/save.gci", "new", "other/x", "y"), other)
              && read(other.resolve("qilin/billy/card-a/save.gci")).equals("progress"), "a refused zip leaves the saves as they were");
        check(refused(zip(), other), "an empty zip is refused");
        check(refused("not a zip".getBytes(StandardCharsets.UTF_8), other), "a file that isn't a zip is refused");
        // Cut off anywhere before its list of files: also exactly between two files, where no file is cut (WholeZip).
        byte[] whole = zip("qilin/billy/a.bin", "new a", "qilin/billy/b.bin", "new b");
        int list = new String(whole, StandardCharsets.ISO_8859_1).indexOf("PK\1\2"), taken = 0;
        Path cut = other.resolve("cut");
        for (int size = 1; size <= list; ++size) if (!refused(java.util.Arrays.copyOf(whole, size), cut)) ++taken;
        check(taken == 0 && !Files.exists(cut.resolve("qilin/billy/a.bin")), "a zip cut off anywhere is refused, and nothing changed (" + taken + " taken)");
        check(!refused(whole, cut) && read(cut.resolve("qilin/billy/b.bin")).equals("new b"), "... and the whole one restored");
        byte[] odd = zip("qilin/billy/\u00e9.bin", "x");
        for (int i = 0; i < odd.length; ++i) if (odd[i] == (byte) 0xC3 || odd[i] == (byte) 0xA9) odd[i] = (byte) 0xFF;
        check(refused(odd, cut), "a name in no encoding it knows is refused, not an unexpected error");
        check(SaveArchive.target(other, "qilin") == null && SaveArchive.target(other, "qilin/a\\b") == null
              && SaveArchive.target(other, "qilin//a") == null && SaveArchive.target(other, "qilin/a/") == null,
              "the folder itself, backslashes and empty parts have no target");
        check(SaveArchive.leftOut("qilin/billy/x.log") && SaveArchive.leftOut("qilin/billy/captures/a.png")
              && !SaveArchive.leftOut("qilin/billy/card-a/save.gci"), "a log or capture in a zip is skipped, not restored");
        check(SaveArchive.restore(new ByteArrayInputStream(zip("qilin/b/save.bin", "s", "qilin/b/b.log", "l")), other) == 1
              && !Files.exists(other.resolve("qilin/b/b.log")), "a zip with a log restores the rest");
        if (failures != 0) throw new AssertionError(failures + " save archive checks failed");
    }
}
