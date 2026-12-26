package io.github.qilin1066.billy;

import java.util.ArrayDeque;
import java.util.Deque;

// How many of the game's files are compiled at once: as many as fit in the memory the phone has to spare, each
// counted by its own size (a few are several times as large as most). No Android
// classes, so that a desktop JVM tests it (tools/tests/android/CompileRoomTest.java).
final class CompileRoom {
    private int room;      // MB
    private int used = 0;
    private final Deque<Object> waiting = new ArrayDeque<>();  // in turn: a large file isn't passed by small ones

    CompileRoom(long spareBytes) { room = (int) Math.max(0, Math.min(1 << 20, spareBytes >> 20)); }

    // What one compiler takes at its peak, in MB, with headroom. Measured for ARM64 with the kit's flags on this
    // project's lifted code: 456 MB for a file of 2.6 MB, 205 MB for 1.6 MB.
    static int need(long sourceBytes) { return (int) Math.min(1 << 20, 100 + sourceBytes / 5_500); }

    // How many files of a typical size fit at once, at least one and at most `most`.
    synchronized int atOnce(long typicalBytes, int most) { return Math.max(1, Math.min(most, room / need(typicalBytes))); }

    // Waits until there is room for a file's compiler (one that needs more than there is runs alone), and gives what
    // it counts for (leave's).
    synchronized int enter(long sourceBytes) throws InterruptedException {
        final int need = need(sourceBytes);
        final Object turn = new Object();
        waiting.add(turn);
        try {
            while (waiting.peek() != turn || used > 0 && used + need > room) wait();
        } finally {
            waiting.remove(turn);
            notifyAll();
        }
        used += need;
        return need;
    }

    // Its compiler has ended. Where Android ended it for want of memory there was less than it said: what this one
    // counted for is given up, and fewer run at once from then on.
    synchronized void leave(int taken, boolean killed) {
        used -= taken;
        if (killed) room = Math.max(0, room - taken);
        notifyAll();
    }
}
