package io.github.qilin1066.billy;

import java.io.EOFException;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.stream.Stream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipException;
import java.util.zip.ZipOutputStream;

// The launcher's saves zip (Export saves, Import saves): the app's qilin/ folder (the memory cards,
// the previous saves and the settings) as qilin/... entries. Plain Java, no Android classes:
// tools/tests/android/SaveArchiveTest.java runs it on a desktop JVM.
final class SaveArchive {
    private SaveArchive() {}

    static final String PREFIX = "qilin/";

    // What an export leaves out: logs, the pipeline cache (rebuilt by itself), pictures, texture packs
    // (gigabytes, perhaps) and what only a running game uses.
    static boolean kept(String name, boolean folder) {
        if (folder) return !name.equals("captures") && !name.equals("screenshots") && !name.equals("textures");
        return !name.endsWith(".log") && !name.startsWith("pipelines.") && !name.startsWith("pipelines-") && !name.equals("billy.lock") && !name.equals("billy.starting")
            && !name.equals("restore-save.txt");
    }

    static void write(File folder, OutputStream out) throws IOException {
        try (ZipOutputStream zip = new ZipOutputStream(out)) {
            add(folder, PREFIX, zip, new byte[65536]);
        }
    }
    private static void add(File folder, String prefix, ZipOutputStream out, byte[] buffer) throws IOException {
        File[] entries = folder.listFiles();
        if (entries == null) return;
        java.util.Arrays.sort(entries);
        for (File entry : entries) {
            String name = entry.getName();
            if (entry.isDirectory()) {
                if (kept(name, true)) add(entry, prefix + name + "/", out, buffer);
                continue;
            }
            if (!entry.isFile() || !kept(name, false)) continue;
            out.putNextEntry(new ZipEntry(prefix + name));
            try (InputStream in = new FileInputStream(entry)) {
                for (int n; (n = in.read(buffer)) != -1;) out.write(buffer, 0, n);
            }
            out.closeEntry();
        }
    }

    // Where an entry goes under `root` (the folder holding qilin/), or null for a name an export
    // never writes: outside qilin/, a path that climbs out (..), an absolute one, empty parts.
    static Path target(Path root, String name) {
        if (!name.startsWith(PREFIX) || name.contains("\\") || name.indexOf('\0') >= 0) return null;
        for (String part : name.split("/", -1))
            if (part.isEmpty() || part.equals(".") || part.equals("..")) return null;
        Path base = root.toAbsolutePath().normalize(), out = base.resolve(name).normalize();
        return out.startsWith(base.resolve("qilin")) && !out.equals(base.resolve("qilin")) ? out : null;
    }
    // A file an export leaves out (a log, the cache, a capture): not restored if a zip has one.
    static boolean leftOut(String name) {
        String[] parts = name.split("/");
        for (int i = 0; i < parts.length; ++i)
            if (!kept(parts[i], i < parts.length - 1)) return true;
        return false;
    }

    // An exported zip read back into `root`: every entry unpacked into a staging folder first, so a
    // damaged or foreign file changes nothing; then each file moved over the one it replaces (put). Files
    // the zip doesn't hold are left as they are. Returns how many files were restored.
    static int restore(InputStream in, Path root) throws IOException {
        Path staging = root.resolve(STAGING);
        clear(staging);
        java.util.Set<Path> files = new java.util.LinkedHashSet<>();  // (a name twice: the last one)
        try {
            try (WholeZip zip = new WholeZip(in)) {
                byte[] buffer = new byte[65536];
                for (ZipEntry entry = zip.getNextEntry(); entry != null; entry = zip.getNextEntry()) {
                    if (entry.isDirectory()) continue;
                    Path out = target(root, entry.getName());
                    if (out == null) throw new IOException("This isn't a saves file exported by this app.");
                    if (leftOut(entry.getName())) continue;
                    Path relative = root.toAbsolutePath().normalize().relativize(out);
                    Path staged = staging.resolve(relative);
                    Files.createDirectories(staged.getParent());
                    try (OutputStream file = Files.newOutputStream(staged)) {
                        for (int n; (n = zip.read(buffer)) != -1;) file.write(buffer, 0, n);
                    }
                    files.add(relative);
                }
                zip.check();
            } catch (EOFException | IllegalArgumentException | ZipException e) {  // (the second: a name in no encoding it knows)
                throw new IOException("The saves file can't be read: it is damaged, or wasn't copied whole.", e);
            }
            if (files.isEmpty()) throw new IOException("This saves file holds no saves.");
            put(root, staging, files);
            return files.size();
        } finally {
            clear(staging);
        }
    }

    private static final String STAGING = "qilin.restoring", REPLACED = "qilin.replaced", BEFORE = "qilin.before-import";

    // Each of `files` moved from `staging` to its place. Everything that
    // stands there is copied before anything is replaced, and all of it is put back if one fails (a full
    // phone, a folder in a save's place); after a restore the copies stay in qilin.before-import until
    // the next one.
    private static void put(Path root, Path staging, java.util.Set<Path> files) throws IOException {
        Path replaced = root.resolve(REPLACED);
        clear(replaced);
        java.util.ArrayDeque<Path> moved = new java.util.ArrayDeque<>();
        try {
            for (Path relative : files) {
                if (Files.isDirectory(root.resolve(relative))) throw new IOException("A folder stands where the file " + relative + " goes.");
                copyAside(root, replaced, relative);
            }
            for (Path relative : files) {
                Path destination = root.resolve(relative);
                Files.createDirectories(destination.getParent());
                moved.push(relative);
                Files.move(staging.resolve(relative), destination, StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
            }
        } catch (IOException e) {
            for (Path relative : moved) {
                Path destination = root.resolve(relative), before = replaced.resolve(relative);
                try {  // (one that can't be put back doesn't keep the others from it)
                    if (Files.exists(before)) Files.move(before, destination, StandardCopyOption.REPLACE_EXISTING);
                    else Files.deleteIfExists(destination);
                } catch (IOException again) {
                    e.addSuppressed(again);
                }
            }
            if (e.getSuppressed().length == 0) clear(replaced);  // (else the copies are all there is of them)
            throw e;
        }
        clear(root.resolve(BEFORE));
        if (Files.exists(replaced)) Files.move(replaced, root.resolve(BEFORE));
    }
    // A copy, so that the save stays in its place whatever happens; false where there is none.
    private static boolean copyAside(Path root, Path replaced, Path relative) throws IOException {
        Path file = root.resolve(relative), copy = replaced.resolve(relative);
        if (!Files.isRegularFile(file)) return false;
        Files.createDirectories(copy.getParent());
        Files.copy(file, copy);
        return true;
    }

    private static void clear(Path folder) throws IOException {
        if (!Files.exists(folder)) return;
        try (Stream<Path> all = Files.walk(folder)) {
            for (Path p : (Iterable<Path>) all.sorted(java.util.Comparator.reverseOrder())::iterator) Files.delete(p);
        }
    }
}
