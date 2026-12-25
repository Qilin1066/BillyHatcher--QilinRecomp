package io.github.qilin1066.billy;

import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.function.LongConsumer;

// Copying the chosen disc image into the app, and what to tell the player when that fails. No
// Android classes, so a desktop JVM tests it (tools/tests/android/ImportCopyTest.java).
final class ImportCopy {
    private ImportCopy() {}

    // The player's Cancel: the copy stops at its next block, and the caller removes the partial file.
    static final class Cancelled extends IOException {
        private static final long serialVersionUID = 1L;
        Cancelled() { super("The copy was stopped. Nothing was changed."); }
    }

    // All of `in` into `out`, `progress` told the bytes copied so far each 8 MB (and at the end).
    // `size` is what the provider says the file holds (-1: not said): a stream that ends before
    // it (a cloud drive losing its connection reads as a short file, not an error), or runs on
    // past it, is refused rather than kept as a damaged disc.
    static long copy(InputStream in, OutputStream out, long size, AtomicBoolean cancel, LongConsumer progress) throws IOException {
        byte[] buffer = new byte[1024 * 1024];
        long copied = 0, shown = -1;
        int n;
        for (;;) {
            if (cancel != null && cancel.get()) throw new Cancelled();
            n = in.read(buffer);
            if (n == -1) break;
            if (n == 0) continue;
            try {
                out.write(buffer, 0, n);
            } catch (IOException e) {
                throw explainWrite(e);
            }
            copied += n;
            long step = copied >> 23;
            if (step != shown) {
                shown = step;
                if (progress != null) progress.accept(copied);
            }
        }
        if (cancel != null && cancel.get()) throw new Cancelled();
        if (size > 0 && copied < size)
            throw new IOException("The copy stopped after " + (copied >> 20) + " of " + (size >> 20)
                + " MB. If the image is on a cloud drive, download it to the phone first, then choose it again.");
        if (size > 0 && copied > size)
            throw new IOException("The file grew while it was copied (" + (copied >> 20) + " MB, not the " + (size >> 20)
                + " MB it was): if it is still being downloaded or written, wait until that has finished, then choose it again.");
        return copied;
    }

    // "Preparing your game… 120 of 1400 MB copied".
    static String progressText(long copied, long size) {
        long mb = copied >> 20;
        return size > 0 ? "Preparing your game… " + mb + " of " + (size >> 20) + " MB copied" : "Preparing your game… " + mb + " MB copied";
    }

    // Whether there is room for `size` bytes with `free` usable (either -1 or 0: not known, so not refused).
    static String spaceProblem(long size, long free) {
        if (size <= 0 || free <= 0 || size <= free) return null;
        return "This phone has " + (free >> 20) + " MB free, and the game image needs " + (size >> 20)
            + " MB. Free some space, then choose it again.";
    }

    // Whether `e` (or what caused it) is the storage being full: ENOSPC, or a quota's EDQUOT.
    static boolean outOfSpace(Throwable e) {
        for (int depth = 0; e != null && depth < 8; e = e.getCause(), ++depth) {
            String text = String.valueOf(e.getMessage());
            if (text.contains("ENOSPC") || text.contains("No space left") || text.contains("EDQUOT") || text.contains("quota exceeded"))
                return true;
        }
        return false;
    }

    // A full storage said as such: the system's "write failed: ENOSPC (No space left on device)"
    // told the player nothing they could act on.
    static IOException explainWrite(IOException e) {
        if (outOfSpace(e))
            return new IOException("The phone ran out of space while copying the game image. Free some space "
                + "(the copy needs as much as the image itself), then choose it again.", e);
        return e;
    }

    // Whether a tool's exit code is Android ending it (SIGKILL): memory ran short.
    static boolean killed(int code) { return code == 128 + 9; }

    // What to say of a build's tool that failed. `free`: the bytes left where it writes, `said`: its own words.
    // (Either tells of a full storage: a tool that removes its unfinished file leaves room again, and one that
    // Android ended says nothing at all.)
    static String toolProblem(String what, int code, long free, String said) {
        if (free >= 0 && free < (32L << 20) || said.contains("No space left") || said.contains("NoSpaceLeft")) return what + " failed: No space left on device";  // (buildProblem's words then)
        if (killed(code))
            return what + " was stopped by Android: the phone ran out of memory. Close other apps, then tap Build game again: "
                + "what is already compiled is kept.";
        return what + " failed (" + code + "). See the build log.";
    }

    // The same for the build (unpacking the compiler, writing the game's code): what to do about it.
    static String buildProblem(Exception e) {
        if (outOfSpace(e))
            return "The phone ran out of space while building the game. Free some space (the build needs room for its "
                + "compiler and the game's code besides the game image), then tap Build game again.";
        String message = e.getMessage();
        return message != null && !message.isEmpty() ? message : e.toString();
    }

    // What the player is told when choosing the image failed: the copy's own words where it has
    // some, else plain ones for the provider's refusals (a revoked or expired permission comes as a
    // SecurityException with a "Permission Denial" text meant for developers; a file deleted or
    // moved since it was chosen as a FileNotFoundException).
    static String explain(Exception e) {
        if (e instanceof Cancelled) return e.getMessage();
        if (e instanceof SecurityException)
            return "Android didn't let the app read that file (its permission may have run out). Choose it again; if it is "
                + "in another app's storage, copy it to Downloads first.";
        if (e instanceof FileNotFoundException)
            return "The chosen file can't be opened: it may have been moved or deleted since it was chosen. Choose it again.";
        if (e instanceof IOException) {
            IOException explained = explainWrite((IOException) e);
            if (explained != e) return explained.getMessage();
        }
        if (LostSource.is(e)) return LostSource.TEXT;
        String message = e.getMessage();
        return message != null && !message.isEmpty() ? message : e.toString();
    }
}
