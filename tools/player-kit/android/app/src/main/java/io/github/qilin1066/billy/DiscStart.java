package io.github.qilin1066.billy;

import java.io.IOException;
import java.io.InputStream;
import java.io.PushbackInputStream;
import java.nio.charset.StandardCharsets;

// Which game a GameCube or Wii disc image is, by its first bytes: another game's was copied whole, a gigabyte or
// more, and only then refused. An image that doesn't say it there (.gcz, .zip, .7z) goes on, and is checked after.
final class DiscStart {
    private static final int LOOKED_AT = 0x8020;

    private DiscStart() {}

    // The same stream, whole, or the refusal of another game's disc. `codes`: the first three letters of this app's games.
    static InputStream checked(InputStream in, String app, String... codes) throws IOException {
        if (in == null) return null;
        PushbackInputStream whole = new PushbackInputStream(in, LOOKED_AT);
        byte[] first = new byte[LOOKED_AT];
        int have = 0;
        for (int n; have < first.length && (n = whole.read(first, have, first.length - have)) != -1;) have += n;
        whole.unread(first, 0, have);
        String id = gameId(first, have);
        if (id == null) return whole;
        for (String code : codes) if (id.startsWith(code)) return whole;
        throw new IOException("This is another game's disc (" + id + "). This app plays " + app + ": choose its disc image.");
    }

    // The disc's six letters ("GALE01"), or null.
    static String gameId(byte[] first, int have) {
        int at = starts(first, 0, 'W', 'I', 'A', 1) || starts(first, 0, 'R', 'V', 'Z', 1) ? 0x58
            : starts(first, 0, 'C', 'I', 'S', 'O') ? (first[8] == 1 ? 0x8000 : -1)
            : starts(first, 0, 'W', 'B', 'F', 'S') ? 0x200 : 0;
        if (at < 0 || have < at + 0x20) return null;
        // (The words every GameCube and every Wii disc has in its header.)
        if (!starts(first, at + 0x1C, 0xC2, 0x33, 0x9F, 0x3D) && !starts(first, at + 0x18, 0x5D, 0x1C, 0x9E, 0xA3)) return null;
        for (int i = at; i < at + 6; ++i)
            if (!(first[i] >= 'A' && first[i] <= 'Z' || first[i] >= '0' && first[i] <= '9')) return null;
        return new String(first, at, 6, StandardCharsets.US_ASCII);
    }

    private static boolean starts(byte[] data, int at, int... bytes) {
        for (int i = 0; i < bytes.length; ++i)
            if ((data[at + i] & 0xFF) != bytes[i]) return false;
        return true;
    }
}
