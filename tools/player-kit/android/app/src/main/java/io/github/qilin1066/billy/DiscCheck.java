package io.github.qilin1066.billy;

// What `qilin identify --json` said of a disc (recomp/src/identify.cpp's to_json: one object on a
// line, "message" its last field), for the player when the disc is refused: "This is ..., another
// game." rather than only "Disc check failed (3)". No Android classes, so a desktop JVM tests it
// (tools/tests/android/DiscCheckTest.java).
final class DiscCheck {
    private DiscCheck() {}

    // Why `qilin-disc unpack` couldn't unpack `archive`, from its output: "qilin-disc: <archive>: <why>".
    static String unpackProblem(String output, String archive, int code) {
        String start = "qilin-disc: " + archive + ": ", found = null;
        for (String line : output.split("[\r\n]+")) if (line.startsWith(start)) found = line.substring(start.length());
        if (found == null) return "The disc check failed (" + code + "). See the build log.";
        if (found.startsWith("a ") || found.startsWith("one part ")) return "This is " + found + ".";
        return "This archive can't be used: " + found + ".";
    }

    // The message of the last identify answer in `output` (the program's lines, other text
    // around them), or null if there is none.
    static String message(String output) {
        if (output == null) return null;
        String found = null;
        for (String line : output.split("\r?\n")) {
            int at = line.indexOf("\"message\": \"");
            if (!line.startsWith("{") || at < 0) continue;
            String text = unescape(line, at + "\"message\": \"".length());
            if (text != null && !text.isEmpty()) found = text;
        }
        return found;
    }

    // A JSON string's text from `from` (just after its opening quote) to its closing quote.
    private static String unescape(String line, int from) {
        StringBuilder out = new StringBuilder();
        for (int i = from; i < line.length(); ++i) {
            char c = line.charAt(i);
            if (c == '"') return out.toString();
            if (c != '\\') { out.append(c); continue; }
            if (++i >= line.length()) return null;
            char e = line.charAt(i);
            switch (e) {
                case 'n': out.append('\n'); break;
                case 't': out.append('\t'); break;
                case 'r': out.append('\r'); break;
                case 'b': out.append('\b'); break;
                case 'f': out.append('\f'); break;
                case 'u':
                    if (i + 4 >= line.length()) return null;
                    try {
                        out.append((char) Integer.parseInt(line.substring(i + 1, i + 5), 16));
                    } catch (NumberFormatException bad) {
                        return null;
                    }
                    i += 4;
                    break;
                default: out.append(e);  // \" \\ \/
            }
        }
        return null;  // (no closing quote: cut short)
    }
}
