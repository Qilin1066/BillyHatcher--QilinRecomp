package io.github.qilin1066.billy;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicLong;

// The phone's disc image copy (ImportCopy) on a desktop JVM: Cancel, a short or growing stream,
// a full storage and the provider's refusals said plainly.
public final class ImportCopyTest {
    static int checks;
    static void check(boolean value, String message) {
        ++checks;
        if (!value) throw new AssertionError(message);
    }
    interface Body { void run() throws Exception; }
    static Exception thrown(Body body) {
        try {
            body.run();
        } catch (Exception e) {
            return e;
        }
        return null;
    }
    public static void main(String[] args) throws Exception {
        byte[] image = new byte[20 << 20];
        for (int i = 0; i < image.length; ++i) image[i] = (byte) (i * 31 + (i >> 11));

        // A whole copy: every byte, progress each 8 MB and at the start.
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        AtomicLong last = new AtomicLong(-1);
        AtomicLong calls = new AtomicLong();
        long copied = ImportCopy.copy(new ByteArrayInputStream(image), out, image.length, new AtomicBoolean(), n -> { last.set(n); calls.incrementAndGet(); });
        check(copied == image.length && java.util.Arrays.equals(out.toByteArray(), image), "the whole image, unchanged");
        check(calls.get() == 3 && last.get() >= 16 << 20, "progress at 0, 8 and 16 MB, not each block: " + calls.get());

        // Cancel: stops at the next block, saying nothing was changed.
        AtomicBoolean cancel = new AtomicBoolean();
        ByteArrayOutputStream partial = new ByteArrayOutputStream();
        Exception stopped = thrown(() -> ImportCopy.copy(new ByteArrayInputStream(image), partial, image.length, cancel, n -> {
            if (n >= 1 << 20) cancel.set(true);
        }));
        check(stopped instanceof ImportCopy.Cancelled, "Cancel stops the copy: " + stopped);
        check(partial.size() < image.length, "stopped before the end");
        check(ImportCopy.explain(stopped).contains("Nothing was changed"), "Cancel's own words");
        AtomicBoolean already = new AtomicBoolean(true);
        check(thrown(() -> ImportCopy.copy(new ByteArrayInputStream(new byte[0]), new ByteArrayOutputStream(), -1, already, null))
              instanceof ImportCopy.Cancelled, "a copy cancelled before it starts (or as it ends) is not kept");

        // A stream that ends early, or runs past the size the provider gave.
        Exception shorter = thrown(() -> ImportCopy.copy(new ByteArrayInputStream(image, 0, 5 << 20), new ByteArrayOutputStream(),
                                                         image.length, null, null));
        check(shorter != null && shorter.getMessage().contains("stopped after 5 of 20 MB"), "a cut-short stream: " + shorter);
        Exception longer = thrown(() -> ImportCopy.copy(new ByteArrayInputStream(image), new ByteArrayOutputStream(), 4 << 20, null, null));
        check(longer != null && longer.getMessage().contains("grew"), "a stream past its size: " + longer);
        check(thrown(() -> ImportCopy.copy(new ByteArrayInputStream(image), new ByteArrayOutputStream(), -1, null, null)) == null,
              "no size said: whatever comes is taken");

        // A provider whose read gives 0 bytes now and then is waited for, not taken as the end.
        InputStream stutter = new InputStream() {
            int at, calls;
            @Override public int read() { return at < 100 ? image[at++] & 0xFF : -1; }
            @Override public int read(byte[] b, int off, int len) {
                if (++calls % 2 == 1) return 0;
                if (at >= 100) return -1;
                b[off] = image[at++];
                return 1;
            }
        };
        check(ImportCopy.copy(stutter, new ByteArrayOutputStream(), 100, null, null) == 100, "zero-byte reads");

        // The storage filling up: said as such.
        OutputStream full = new OutputStream() {
            @Override public void write(int b) throws IOException { throw new IOException("write failed: ENOSPC (No space left on device)"); }
        };
        Exception noSpace = thrown(() -> ImportCopy.copy(new ByteArrayInputStream(image), full, image.length, null, null));
        check(noSpace != null && noSpace.getMessage().contains("ran out of space"), "ENOSPC: " + noSpace);
        check(ImportCopy.explain(new IOException("sync failed: ENOSPC")).contains("ran out of space"), "ENOSPC at the sync");
        check(ImportCopy.spaceProblem(10L << 30, 2L << 30).contains("2048 MB free"), "too little room, said first");
        check(ImportCopy.spaceProblem(1L << 30, 2L << 30) == null && ImportCopy.spaceProblem(-1, 0) == null
              && ImportCopy.spaceProblem(1L << 30, 0) == null, "room, or not known: no refusal");

        // The build's own: a full storage said with what to do, other failures in their own words.
        check(ImportCopy.buildProblem(new IOException("unpack", new IOException("write failed: ENOSPC (No space left on device)")))
              .contains("Build game again"), "ENOSPC under another exception");
        check(ImportCopy.buildProblem(new IOException("Compile failed (1). See the build log.")).equals("Compile failed (1). See the build log."),
              "a failed step in its own words");

        // The provider's refusals.
        check(ImportCopy.explain(new SecurityException("Permission Denial: opening provider com.x")).contains("didn't let the app read"),
              "a permission that ran out");
        check(ImportCopy.explain(new FileNotFoundException("/document/1234")).contains("moved or deleted"), "a file gone since");
        check(ImportCopy.explain(new IOException("This is another game.")).equals("This is another game."), "the check's own words");
        check(ImportCopy.explain(new IOException()).contains("IOException"), "no words: the exception's name");

        check(ImportCopy.progressText(120L << 20, 1400L << 20).equals("Preparing your game… 120 of 1400 MB copied"), "progress, size known");
        check(ImportCopy.progressText(3L << 20, -1).equals("Preparing your game… 3 MB copied"), "progress, size unknown");
        // The build's own tools: a full storage, a compiler Android ended, an error of theirs.
        check(ImportCopy.buildProblem(new IOException(ImportCopy.toolProblem("Compiling a", 1, 5 << 20, ""))).contains("ran out of space"), "a tool on a full storage");
        check(ImportCopy.killed(137) && !ImportCopy.killed(1) && ImportCopy.toolProblem("Compiling a", 137, 1L << 30, "").contains("memory"), "a tool Android ended");
        check(ImportCopy.toolProblem("Compiling a", 1, -1, "").equals("Compiling a failed (1). See the build log."), "a tool's own error");
        System.out.println("Disc image copy: " + checks + " checks passed");
    }
}
