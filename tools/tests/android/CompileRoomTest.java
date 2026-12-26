package io.github.qilin1066.billy;

import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

// The phone's compilers and its memory (CompileRoom) on a desktop JVM.
public final class CompileRoomTest {
    static int checks;
    static void check(boolean value, String message) {
        ++checks;
        if (!value) throw new AssertionError(message);
    }
    static Thread enters(CompileRoom room, long size, AtomicInteger taken, CountDownLatch in) {
        Thread thread = new Thread(() -> {
            try {
                taken.set(room.enter(size));
                in.countDown();
            } catch (InterruptedException e) {
                taken.set(-1);
            }
        });
        thread.setDaemon(true);
        thread.start();
        return thread;
    }
    static void waits(Thread thread) throws Exception {
        for (int i = 0; thread.getState() != Thread.State.WAITING; ++i) {
            check(i < 5000, "it waits");
            Thread.sleep(1);
        }
    }
    public static void main(String[] args) throws Exception {
        final long small = 1_100_000, large = 5_700_000;
        check(CompileRoom.need(small) < CompileRoom.need(large), "a larger file needs more");
        check(new CompileRoom(0).atOnce(small, 6) == 1 && new CompileRoom(-5).atOnce(small, 6) == 1, "always one");
        check(new CompileRoom(8L << 30).atOnce(small, 6) == 6 && new CompileRoom(Long.MAX_VALUE).atOnce(small, 4) == 4, "no more than asked for");
        check(new CompileRoom(2L << 30).atOnce(small, 6) == 6 && new CompileRoom(1L << 30).atOnce(small, 6) == 3, "as many as fit");

        // One at a time where nothing fits, and the next only when it is through.
        CompileRoom none = new CompileRoom(0);
        int first = none.enter(large);
        AtomicInteger taken = new AtomicInteger();
        CountDownLatch in = new CountDownLatch(1);
        waits(enters(none, small, taken, in));
        check(in.getCount() == 1, "the second waits");
        none.leave(first, true);
        check(in.await(10, TimeUnit.SECONDS), "and follows, also after one that was ended");
        none.leave(taken.get(), false);

        // In turn: a large file that waits isn't passed by a small one that would fit.
        CompileRoom room = new CompileRoom((long) (CompileRoom.need(large) + CompileRoom.need(small)) << 20);
        int a = room.enter(large);
        AtomicInteger b = new AtomicInteger(), c = new AtomicInteger();
        CountDownLatch bIn = new CountDownLatch(1), cIn = new CountDownLatch(1);
        waits(enters(room, large, b, bIn));
        Thread third = enters(room, small, c, cIn);
        waits(third);
        check(bIn.getCount() == 1 && cIn.getCount() == 1, "both wait");
        room.leave(a, false);
        check(bIn.await(10, TimeUnit.SECONDS) && cIn.await(10, TimeUnit.SECONDS), "both fit");

        // One ended for want of memory: its room is gone, and one stopped while it waits holds up nobody.
        room.leave(c.get(), false);
        room.leave(b.get(), true);
        check(room.atOnce(small, 6) == 1, "fewer from then on");
        a = room.enter(small);
        AtomicInteger d = new AtomicInteger(), e = new AtomicInteger();
        CountDownLatch dIn = new CountDownLatch(1), eIn = new CountDownLatch(1);
        Thread stopped = enters(room, small, d, dIn);
        waits(stopped);
        waits(enters(room, small, e, eIn));
        stopped.interrupt();
        stopped.join(10_000);
        check(d.get() == -1, "stopped");
        room.leave(a, false);
        check(eIn.await(10, TimeUnit.SECONDS), "the next has its turn");
        System.out.println("Compilers and memory: " + checks + " checks passed");
    }
}
