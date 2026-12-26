package io.github.qilin1066.billy;

import android.app.ActivityManager;
import android.content.Context;
import java.io.BufferedInputStream;
import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.channels.FileLock;
import java.nio.channels.OverlappingFileLockException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorCompletionService;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;
import java.util.function.Consumer;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

final class DeviceBuild {
    // The CPU the app's libraries were installed for: ARM64 on a phone, x86_64 in CI's emulator
    // (the self-test APK). Everything the build compiles and links is for that CPU.
    private static final boolean X86_64 = System.getProperty("os.arch", "").contains("x86_64");
    private static final String TRIPLE = X86_64 ? "x86_64-linux-android" : "aarch64-linux-android";
    private static final String PLATFORM = TRIPLE + "33";
    // At most this many compilers at once: a phone's small cores and its heat gain little past that.
    private static final int MAX_COMPILERS = 6;

    private DeviceBuild() {}

    static File tool(Context context, String name) {
        return new File(context.getApplicationInfo().nativeLibraryDir, "lib" + name + ".so");
    }

    static boolean installed(Context context) { return context.getPackageName().endsWith(".device"); }

    static File log(Context context) { return new File(context.getFilesDir(), "device-build.log"); }

    private static Path work(Context context) {
        return context.getDir("recompile", Context.MODE_PRIVATE).toPath();
    }

    static File library(Context context) { return work(context).resolve("libmain.so").toFile(); }

    private static String kitId(Context context) {
        return Long.toString(new File(context.getApplicationInfo().sourceDir).lastModified());
    }

    private static String inputId(Context context) {
        File disc = DeviceRecipe.identityFile(context);
        return kitId(context) + ":" + disc.length() + ":" + disc.lastModified();
    }

    private static String readText(Path file) throws IOException {
        return new String(Files.readAllBytes(file), StandardCharsets.UTF_8);
    }

    private static void writeText(Path file, String contents) throws IOException {
        Files.write(file, contents.getBytes(StandardCharsets.UTF_8));
    }

    static boolean ready(Context context) {
        if (!installed(context)) return true;
        return Durable.whole(library(context).toPath(), work(context).resolve("complete"), inputId(context));
    }

    private static void unpack(Context context, Path kit) throws IOException {
        Path marker = kit.resolve("apk-version");
        String version = kitId(context);
        if (Files.isRegularFile(marker) && readText(marker).equals(version)) return;
        clearJob(kit);  // (an earlier version's files too, or a half-unpacked kit's)
        Files.createDirectories(kit);
        try (ZipInputStream zip = new ZipInputStream(new BufferedInputStream(
                context.getAssets().open("device-kit.zip")))) {
            for (ZipEntry entry = zip.getNextEntry(); entry != null; entry = zip.getNextEntry()) {
                Path output = kit.resolve(entry.getName()).normalize();
                if (!output.startsWith(kit)) throw new IOException("Invalid path in the compiler kit");
                if (entry.isDirectory()) Files.createDirectories(output);
                else {
                    Files.createDirectories(output.getParent());
                    Files.copy(zip, output, StandardCopyOption.REPLACE_EXISTING);
                }
            }
        }
        writeText(kit.resolve("compiler-id"), compilerId(context, kit));
        writeText(marker, version);
    }

    // What the compiled files depend on besides themselves: the compiler, and every header it may read,
    // by their contents (an app update that brings the same ones keeps the files).
    private static String compilerId(Context context, Path kit) throws IOException {
        List<String> parts = new ArrayList<>(List.of(ObjectCache.digest(tool(context, "qilin_clang").toPath())));
        for (String folder : List.of("include", "clang/include", "sysroot/usr/include")) {
            List<Path> headers;
            try (Stream<Path> found = Files.walk(kit.resolve(folder))) {
                headers = found.filter(Files::isRegularFile).sorted().collect(Collectors.toList());
            }
            for (Path header : headers) {
                parts.add(kit.relativize(header).toString());
                parts.add(ObjectCache.digest(header));
            }
        }
        return ObjectCache.key(parts);
    }

    static void run(Context context, Path directory, String stage, List<String> args)
            throws IOException, InterruptedException {
        run(context, directory, stage, args, null);
    }

    // As run, stopped when `cancel` is set (looked at every 200 ms): the program is ended and
    // ImportCopy.Cancelled thrown. The disc check of a large compressed image reads all of it.
    static void run(Context context, Path directory, String stage, List<String> args,
                    java.util.concurrent.atomic.AtomicBoolean cancel) throws IOException, InterruptedException {
        long before = log(context).length();
        int code = start(context, directory, args, null, cancel);
        if (code == 0) return;
        IOException failed = toolFailed(context, stage, code, logSince(context, before));
        if (code == Durable.KILLED) throw new Durable.Killed(failed.getMessage());
        throw failed;
    }

    // As run, for the long steps beside the compilers: one that Android ends for want of memory is started again (Durable).
    // `into`: the folder it writes its files to, or null.
    static void runAgain(Context context, Path directory, String stage, List<String> args, Path into)
            throws IOException, InterruptedException {
        Durable.again(stage, into, line -> appendLog(context, line), () -> run(context, directory, stage, args));
    }

    // What the build log says from a place on (its last 64 KB at most).
    private static String logSince(Context context, long from) throws IOException {
        try (java.io.RandomAccessFile file = new java.io.RandomAccessFile(log(context), "r")) {
            long start = Math.max(from, file.length() - 65536);
            byte[] text = new byte[(int) Math.max(0, file.length() - start)];
            file.seek(start);
            file.readFully(text);
            return new String(text, StandardCharsets.UTF_8);
        }
    }

    private static IOException toolFailed(Context context, String what, int code, String said) {
        return new IOException(ImportCopy.toolProblem(what, code, work(context).toFile().getUsableSpace(), said));
    }

    // One file compiled; false if Android ended the compiler for want of memory.
    private static boolean compileOne(Context context, Path stage, String name, List<String> command)
            throws IOException, InterruptedException {
        // Each compiler's words in a file of its own, then in the build log: several write at once.
        Path output = stage.resolve(name + ".txt");
        int code = start(context, stage, command, output.toFile(), null);
        String said = readText(output);
        if (!said.isEmpty()) appendLog(context, name + ": " + said + "\n");
        if (ImportCopy.killed(code)) return false;
        if (code != 0) throw toolFailed(context, "Compiling " + name, code, said);
        return true;
    }

    static synchronized void appendLog(Context context, String text) throws IOException {
        Files.write(log(context).toPath(), text.getBytes(StandardCharsets.UTF_8),
            StandardOpenOption.CREATE, StandardOpenOption.APPEND);
    }

    // The program's exit code, its output appended to the build log, or written to `output` if given.
    private static int start(Context context, Path directory, List<String> args, File output,
                             java.util.concurrent.atomic.AtomicBoolean cancel) throws IOException, InterruptedException {
        // The self-test APK runs each program under its tracer (selftest-trace.c): a call the system
        // call filter refuses is named in the log, and x86_64's older calls are made as their newer ones.
        File tracer = tool(context, "qilin_trace");
        if (BuildConfig.DEBUG && tracer.exists()) {
            List<String> traced = new ArrayList<>(args);
            traced.add(0, tracer.getPath());
            args = traced;
        }
        ProcessBuilder process = new ProcessBuilder(args);
        process.directory(directory.toFile());
        process.environment().put("TMPDIR", directory.toString());
        // An app has no home folder; zig's compiler wants one, and its caches, somewhere it can write.
        String home = context.getFilesDir().getPath();
        process.environment().put("HOME", home);
        process.environment().put("ZIG_GLOBAL_CACHE_DIR", home + "/zig-cache");
        process.environment().put("ZIG_LOCAL_CACHE_DIR", home + "/zig-cache");
        process.redirectErrorStream(true);
        process.redirectOutput(output != null ? ProcessBuilder.Redirect.to(output) : ProcessBuilder.Redirect.appendTo(log(context)));
        Process child = process.start();
        try {
            if (cancel != null) {
                while (!child.waitFor(200, java.util.concurrent.TimeUnit.MILLISECONDS)) {
                    if (cancel.get()) {
                        child.destroyForcibly();
                        child.waitFor();
                        throw new ImportCopy.Cancelled();
                    }
                }
            }
            return child.waitFor();
        } catch (InterruptedException e) {
            child.destroyForcibly();
            // The job's folder and the build's lock stay until the program has ended: a build begun at once met its files.
            for (;;) {
                try {
                    child.waitFor();
                    break;
                } catch (InterruptedException repeated) {
                    e.addSuppressed(repeated);
                }
            }
            throw e;
        }
    }

    static void checkDisc(Context context, File disc) throws IOException, InterruptedException {
        DeviceRecipe.checkDisc(context, work(context), disc, null);
    }

    // The check of a disc image being imported, which the player's Cancel stops.
    static void checkDisc(Context context, File disc, java.util.concurrent.atomic.AtomicBoolean cancel)
            throws IOException, InterruptedException {
        DeviceRecipe.checkDisc(context, work(context), disc, cancel);
    }

    // A disc image in an archive that can't be read in place (.7z, .xz, ...) is unpacked once, here:
    // `disc` is then the image itself. Any other stays as it is. The player's Cancel stops it.
    static void unpackDisc(Context context, File disc, java.util.concurrent.atomic.AtomicBoolean cancel)
            throws IOException, InterruptedException {
        File image = new File(disc.getPath() + ".image");
        Path said = work(context).resolve("unpack.txt");
        try {
            Files.deleteIfExists(image.toPath());
            int code = start(context, work(context), List.of(tool(context, "qilin_disc").getPath(), "unpack", disc.getPath(), image.getPath()),
                said.toFile(), cancel);
            String text = readText(said);
            appendLog(context, text);
            if (code == 0) {
                Durable.force(image.toPath());
                Files.move(image.toPath(), disc.toPath(), StandardCopyOption.REPLACE_EXISTING);
            }
            else if (code != 3) throw new IOException(DiscCheck.unpackProblem(text, disc.getPath(), code));  // (3: it needs none)
        } finally {
            Files.deleteIfExists(said);
            Files.deleteIfExists(image.toPath());
        }
    }

    interface LockedOperation {
        void run() throws IOException, InterruptedException;
    }

    private static void withBuildLock(Path root, LockedOperation operation) throws IOException, InterruptedException {
        try (FileChannel channel = FileChannel.open(root.resolve("build.lock"),
                StandardOpenOption.CREATE, StandardOpenOption.WRITE);
             FileLock lock = channel.tryLock()) {
            if (lock == null) throw new IOException("A build is already running.");
            operation.run();
        } catch (OverlappingFileLockException e) {
            throw new IOException("A build is already running.", e);
        }
    }

    static void build(Context context, Consumer<String> progress) throws IOException, InterruptedException {
        Path root = work(context);
        withBuildLock(root, () -> buildLocked(context, root, progress));
    }

    private static void clearJob(Path stage) throws IOException {
        if (!Files.isDirectory(stage)) return;
        try (Stream<Path> files = Files.walk(stage)) {
            for (Path file : files.sorted(java.util.Comparator.reverseOrder()).collect(Collectors.toList()))
                Files.deleteIfExists(file);
        }
    }

    // Takes the disc's copy and the build off this device, to free its storage. The saves (files/qilin)
    // stay, and the disc chosen again finds them. (A game still open keeps what it has open.)
    static void removeGame(Context context) throws IOException, InterruptedException {
        Path root = work(context);
        withBuildLock(root, () -> {
            Files.deleteIfExists(root.resolve("complete"));
            Files.deleteIfExists(library(context).toPath());
            clearJob(root.resolve("job"));
            clearJob(root.resolve("objects"));
            Files.deleteIfExists(LauncherActivity.discFile(context).toPath());
        });
    }

    // The memory the compilers may take: what Android can still give before it starts closing apps (this one among them).
    private static CompileRoom compileRoom(Context context) {
        ActivityManager.MemoryInfo memory = new ActivityManager.MemoryInfo();
        context.getSystemService(ActivityManager.class).getMemoryInfo(memory);
        return new CompileRoom(memory.availMem - memory.threshold);
    }

    // The generated code compiled and linked with the runtime into libmain.so in the stage folder:
    // the same steps for the game and for the self-test (which keeps nothing: cache is null).
    private static Path compileAndLink(Context context, Path kit, Path stage, Path generated, ObjectCache cache, Consumer<String> progress)
            throws IOException, InterruptedException {
        List<Path> sources;
        try (Stream<Path> entries = Files.list(generated)) {
            sources = entries.filter(file -> file.toString().endsWith(".cpp")).sorted()
                .collect(Collectors.toList());
        }
        if (sources.size() < 2) throw new IOException("The recompiler did not generate game code.");
        String clang = tool(context, "qilin_clang").getPath();
        Path include = kit.resolve("sysroot/usr/include");
        // Several at a time, the largest first, as many as the cores and the free memory allow (one
        // compiler takes what its file's size says: CompileRoom).
        String[] objects = new String[sources.size()], keys = new String[sources.size()];
        List<Integer> order = new ArrayList<>();
        List<String> flags = new ArrayList<>(List.of("--target=" + PLATFORM,
            "-std=c++23", "-O2", "-DNDEBUG", "-fPIC", "-ffp-contract=off", "-w", "-nostdinc"));
        flags.addAll(DeviceRecipe.compilerFlags());
        List<String> common = new ArrayList<>(flags);
        if (cache != null) {
            common.add(readText(kit.resolve("compiler-id")));
            try (Stream<Path> entries = Files.list(generated)) {
                for (Path header : entries.filter(file -> file.toString().endsWith(".hpp")).sorted().collect(Collectors.toList())) {
                    common.add(header.getFileName().toString());
                    common.add(ObjectCache.digest(header));
                }
            }
        }
        for (int i = 0; i < sources.size(); ++i) {
            if (cache != null) {
                List<String> parts = new ArrayList<>(common);
                parts.add(sources.get(i).getFileName().toString());
                parts.add(ObjectCache.digest(sources.get(i)));
                keys[i] = ObjectCache.key(parts);
                Path kept = cache.find(keys[i]);
                if (kept != null) {
                    objects[i] = kept.toString();
                    continue;
                }
            }
            order.add(i);
        }
        final int kept = sources.size() - order.size();
        order.sort(java.util.Comparator.comparingLong((Integer i) -> -sources.get(i).toFile().length()));
        final CompileRoom room = compileRoom(context);
        final int jobs = order.isEmpty() ? 1 : room.atOnce(sources.get(order.get(order.size() / 2)).toFile().length(),
            Math.min(Math.min(MAX_COMPILERS, order.size()), Runtime.getRuntime().availableProcessors()));
        appendLog(context, "\nCompiling " + order.size() + " files, " + jobs + " at a time (" + kept + " kept from an earlier build)\n");
        progress.accept("Compiling " + kept + " of " + sources.size() + " files…");
        ExecutorService pool = Executors.newFixedThreadPool(jobs);
        try {
            // (Each says -1, or which file it was that Android ended the compiler of.)
            ExecutorCompletionService<Integer> compiles = new ExecutorCompletionService<>(pool);
            List<Integer> again = new ArrayList<>();
            List<List<String>> commands = new ArrayList<>(java.util.Collections.nCopies(sources.size(), null));
            for (int i : order) {
                String object = stage.resolve("chunk-" + i + ".o").toString();
                objects[i] = object;
                List<String> compile = new ArrayList<>(List.of(clang, "clang"));
                compile.addAll(flags);
                compile.addAll(List.of("-isystem", include.resolve("c++/v1").toString(),
                    "-isystem", kit.resolve("clang/include").toString(),
                    "-isystem", include.resolve(TRIPLE).toString(), "-isystem", include.toString(),
                    "-I", kit.resolve("include").toString(), "-I", generated.toString()));
                compile.addAll(List.of("-c", sources.get(i).toString(), "-o", object));
                String name = sources.get(i).getFileName().toString();
                commands.set(i, compile);
                compiles.submit(() -> {
                    int taken = room.enter(sources.get(i).toFile().length());
                    boolean whole = true;
                    try {
                        whole = compileOne(context, stage, name, compile);
                    } finally {
                        room.leave(taken, !whole);
                    }
                    if (!whole) return i;
                    if (cache != null) objects[i] = cache.keep(keys[i], new java.io.File(object).toPath()).toString();
                    return -1;
                });
            }
            int done = kept;
            for (int ended = 0; ended < order.size(); ++ended) {
                try {
                    int stopped = compiles.take().get();
                    if (stopped >= 0) {
                        again.add(stopped);
                        continue;
                    }
                } catch (ExecutionException e) {
                    if (e.getCause() instanceof IOException) throw (IOException) e.getCause();
                    throw new IOException("Compiling the game failed: " + e.getCause(), e);
                }
                progress.accept("Compiling " + ++done + " of " + sources.size() + " files…");
            }
            // Those whose compiler Android ended, beside the others, for want of memory: one at a time.
            for (int i : again) {
                String name = sources.get(i).getFileName().toString();
                appendLog(context, "\n" + name + ": its compiler was ended for want of memory; again on its own\n");
                if (!compileOne(context, stage, name, commands.get(i))) throw toolFailed(context, "Compiling " + name, 128 + 9, "");
                if (cache != null) objects[i] = cache.keep(keys[i], new java.io.File(objects[i]).toPath()).toString();
                progress.accept("Compiling " + ++done + " of " + sources.size() + " files…");
            }
        } finally {
            // (After a failure: the compilers still running are ended, start's InterruptedException,
            // before the stage folder they write to is cleared.)
            pool.shutdownNow();
            pool.awaitTermination(10, TimeUnit.SECONDS);
        }
        progress.accept("Linking the game runtime…");
        Path abiLib = kit.resolve("sysroot/usr/lib").resolve(TRIPLE);
        Path apiLib = abiLib.resolve("33");
        Path output = stage.resolve("libmain.so");
        List<String> link = new ArrayList<>(List.of(clang, "ld.lld", "-m", X86_64 ? "elf_x86_64" : "aarch64linux",
            "-shared", "--no-undefined", "--eh-frame-hdr"));
        if (!X86_64) link.add("--fix-cortex-a53-843419");
        link.addAll(List.of("-z", "now", "-z", "relro", "-z", "max-page-size=16384", "-soname", "libmain.so",
            "-o", output.toString(), apiLib.resolve("crtbegin_so.o").toString()));
        link.addAll(List.of(objects));
        link.addAll(List.of("--whole-archive", kit.resolve("runtime.a").toString(),
            "--no-whole-archive", "-L" + apiLib, "-L" + abiLib,
            "-landroid", "-llog", "-lOpenSLES", "--start-group", "-l:libc++_static.a",
            "-l:libc++abi.a", "-l:libunwind.a", kit.resolve("builtins.a").toString(),
            "--end-group", "-ldl", "-lm", "-lc", apiLib.resolve("crtend_so.o").toString()));
        runAgain(context, stage, "Native linker", link, null);
        return output;
    }

    // A tiny GameCube disc image made from nothing of any game, as make-test-disc.py writes one: a
    // header, an apploader without code, `dol` at 0x4000 and a file system table of one file.
    static byte[] standInDisc(byte[] dol) {
        final int dolAt = 0x4000, fstAt = 0x8000, fileAt = 0x9000;
        byte[] disc = new byte[0x10000];
        ByteBuffer b = ByteBuffer.wrap(disc);
        System.arraycopy("GQLE01".getBytes(StandardCharsets.US_ASCII), 0, disc, 0, 6);
        b.putInt(0x1C, 0xC2339F3D);
        byte[] name = "QILIN STAND-IN".getBytes(StandardCharsets.US_ASCII);
        System.arraycopy(name, 0, disc, 0x20, name.length);
        byte[] date = "2026/01/01".getBytes(StandardCharsets.US_ASCII);
        System.arraycopy(date, 0, disc, 0x2440, date.length);
        System.arraycopy(dol, 0, disc, dolAt, dol.length);
        // The root and one file, "a.bin", then its name.
        b.putInt(fstAt, 0x01000000).putInt(fstAt + 4, 0).putInt(fstAt + 8, 2);
        b.putInt(fstAt + 12, 0).putInt(fstAt + 16, fileAt).putInt(fstAt + 20, 4);
        byte[] names = "a.bin\0".getBytes(StandardCharsets.US_ASCII);
        System.arraycopy(names, 0, disc, fstAt + 24, names.length);
        int fstSize = (24 + names.length + 3) & ~3;
        System.arraycopy("QLN\n".getBytes(StandardCharsets.US_ASCII), 0, disc, fileAt, 4);
        b.putInt(0x420, dolAt).putInt(0x424, fstAt).putInt(0x428, fstSize).putInt(0x42C, fstSize);
        return disc;
    }

    // The toolchain on this device, end to end, on a program that isn't the game: the recompilers,
    // the compiler and the linker, as a build runs them. CI runs it in an emulator (a debug APK,
    // LauncherActivity's qilin.selftest extra); no game data is needed.
    static void selfTest(Context context, Consumer<String> progress) throws IOException, InterruptedException {
        Path root = work(context);
        withBuildLock(root, () -> {
            writeText(log(context).toPath(), "Self-test\n");
            Path kit = root.resolve("kit");
            unpack(context, kit);
            Path stage = root.resolve("selftest");
            clearJob(stage);
            Files.createDirectory(stage);
            try {
                // The compiler on its own first, from this app's process (Android's system call
                // filter applies to it, not to a debugging shell's).
                run(context, stage, "Self-test compiler version", List.of(tool(context, "qilin_clang").getPath(), "version"));
                // A DOL of one function at its entry point, 0x80003100: li r3,0 ; blr.
                byte[] dol = new byte[0x108];
                ByteBuffer header = ByteBuffer.wrap(dol);
                header.putInt(0x00, 0x100).putInt(0x48, 0x80003100).putInt(0x90, 8).putInt(0xE0, 0x80003100);
                header.putInt(0x100, 0x38600000).putInt(0x104, 0x4E800020);
                // On a stand-in disc (tools/player-kit/make-test-disc.py's layout) and read out of it by the
                // bundled disc reader, as a build's first step reads the player's disc: the reader is
                // checked on the device too, not only the compilers.
                Path disc = stage.resolve("stand-in.iso");
                Files.write(disc, standInDisc(dol));
                Path program = stage.resolve("main.dol");
                run(context, stage, "Self-test disc reader", List.of(tool(context, "qilin_disc").getPath(),
                    "dol", disc.toString(), program.toString()));
                if (!java.util.Arrays.equals(Files.readAllBytes(program), dol))
                    throw new IOException("The disc reader read a different main.dol from the stand-in disc.");
                // The DSP's: one instruction, ret.
                Path words = stage.resolve("dsp.txt");
                writeText(words, "0x02DF\n");
                Path generated = Files.createDirectory(stage.resolve("generated"));
                run(context, stage, "Self-test recompiler", List.of(tool(context, "qilin_lift").getPath(),
                    "lift", program.toString(), "-o", generated.toString()));
                run(context, stage, "Self-test audio recompiler", List.of(tool(context, "qilin_dsp").getPath(),
                    "lift", "--words", words.toString(), "-o", generated.resolve("dsp_ucode.cpp").toString()));
                Path output = compileAndLink(context, kit, stage, generated, null, progress);
                if (Files.size(output) == 0) throw new IOException("The self-test linked an empty library.");
            } finally {
                clearJob(stage);
            }
        });
    }

    private static void buildLocked(Context context, Path root, Consumer<String> progress)
            throws IOException, InterruptedException {
        Path kit = root.resolve("kit");
        Path done = root.resolve("complete");
        String input = inputId(context);
        writeText(log(context).toPath(), "Preparing the game on this device\n");
        progress.accept("Preparing compiler files…");
        unpack(context, kit);
        File disc = DeviceRecipe.input(context);
        checkDisc(context, disc);
        Path stage = root.resolve("job");
        clearJob(stage);
        Files.createDirectory(stage);
        try {
            Path generated = Files.createDirectory(stage.resolve("generated"));
            progress.accept("Recompiling your game image…");
            DeviceRecipe.generate(context, disc, kit, stage, generated);
            ObjectCache cache = new ObjectCache(root.resolve("objects"));
            Path output;
            try {
                output = compileAndLink(context, kit, stage, generated, cache, progress);
            } catch (IOException e) {
                // The compiler's files are unpacked again for the next try: some may be damaged (a phone that
                // went off just after they were written), and nothing else would ever replace them.
                Files.deleteIfExists(kit.resolve("apk-version"));
                throw e;
            }
            if (!input.equals(inputId(context))) throw new IOException("The game image changed during compilation.");
            if (Files.size(output) == 0 || !output.toFile().setReadOnly())
                throw new IOException("Could not make the game runtime read-only.");
            // On the storage before the receipt that vouches for it: a phone that went off just after the
            // build could keep the receipt and a cut library, "Ready" and never starting.
            Durable.force(output);
            String receipt = Durable.receipt(input, output);
            // The receipt goes first: a library without one is built again, never taken for the new one.
            Files.deleteIfExists(done);
            Files.move(output, library(context).toPath(), StandardCopyOption.REPLACE_EXISTING,
                StandardCopyOption.ATOMIC_MOVE);
            writeText(done, receipt);
            cache.trim();
        } finally {
            clearJob(stage);
        }
    }
}
