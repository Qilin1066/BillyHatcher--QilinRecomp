package io.github.qilin1066.billy;

import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.List;

// The phone's compiled files kept between builds (ObjectCache) on a desktop JVM.
public final class ObjectCacheTest {
    static int checks;
    static void check(boolean value, String message) {
        ++checks;
        if (!value) throw new AssertionError(message);
    }
    static Path compiled(Path folder, String text) throws Exception {
        return Files.write(folder.resolve("chunk-0.o"), text.getBytes(StandardCharsets.UTF_8));
    }
    public static void main(String[] args) throws Exception {
        Path root = Files.createTempDirectory("objects");
        String a = ObjectCache.key(Arrays.asList("flags", "one")), b = ObjectCache.key(Arrays.asList("flags", "two"));
        check(a.length() == 64 && !a.equals(b) && a.equals(ObjectCache.key(Arrays.asList("flags", "one"))), "a key is its parts'");
        check(!ObjectCache.key(Arrays.asList("ab", "c")).equals(ObjectCache.key(Arrays.asList("a", "bc"))), "and where they end");
        ObjectCache first = new ObjectCache(root.resolve("game"));
        check(first.find(a) == null, "nothing kept yet");
        Path kept = first.keep(a, compiled(root, "object one"));
        check(Files.isRegularFile(kept) && !Files.exists(root.resolve("chunk-0.o")), "kept, and not twice");
        first.keep(b, compiled(root, "object two"));
        check(kept.equals(new ObjectCache(root.resolve("game")).find(a)), "found by the next build");
        ObjectCache next = new ObjectCache(root.resolve("game"));
        check(next.find(a) != null, "used again");
        next.trim();
        check(next.find(a) != null && next.find(b) == null, "what a whole build didn't use goes");
        Files.write(kept, "obj".getBytes(StandardCharsets.UTF_8));
        check(next.find(a) == null, "a file cut short is compiled again");
        check(Files.isRegularFile(next.keep(a, compiled(root, "object one"))) && next.find(a) != null, "and kept in its place");
        // A folder that can't be made: the build has its file all the same.
        Files.write(root.resolve("taken"), new byte[1]);
        Path object = compiled(root, "object three");
        check(object.equals(new ObjectCache(root.resolve("taken")).keep(b, object)) && Files.isRegularFile(object), "not kept, still there");
        System.out.println("Kept compiled files: " + checks + " checks passed");
    }
}
