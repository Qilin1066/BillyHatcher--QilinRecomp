package io.github.qilin1066.billy;

// The phone's disc check's message (DiscCheck) on a desktop JVM, from identify's own JSON.
public final class DiscCheckTest {
    static int checks;
    static void check(boolean value, String message) {
        ++checks;
        if (!value) throw new AssertionError(message);
    }
    public static void main(String[] args) {
        String wrong = "{\"ok\": false, \"title\": \"SUPER SMASH BROS. \\\"MELEE\\\"\", \"id\": \"GALE01\", \"version\": \"2\", "
            + "\"checked\": false, \"message\": \"This is SUPER SMASH BROS. \\\"MELEE\\\" (GALE01), another game. This download is for "
            + "Billy Hatcher and the Giant Egg (USA), disc GEZE8P revision 0.\"}\n";
        check(("This is SUPER SMASH BROS. \"MELEE\" (GALE01), another game. This download is for Billy Hatcher and the Giant Egg "
               + "(USA), disc GEZE8P revision 0.").equals(DiscCheck.message(wrong)), "the message, unescaped");
        check("a\\b/c\u00e9\nd".equals(DiscCheck.message("{\"message\": \"a\\\\b\\/c\\u00e9\\nd\"}")), "escapes");
        check("Second.".equals(DiscCheck.message("qilin: a line of its own\r\n{\"message\": \"First.\"}\r\n{\"ok\": false, \"message\": \"Second.\"}\r\n")),
              "the last answer, between other lines and Windows line ends");
        check(DiscCheck.message("") == null && DiscCheck.message(null) == null, "nothing said");
        check(DiscCheck.message("{\"ok\": false, \"message\": \"cut sho") == null, "a line cut short says nothing");
        check(DiscCheck.message("{\"message\": \"bad \\u12\"}") == null, "a bad escape says nothing");
        check(DiscCheck.message("{\"ok\": false, \"message\": \"\"}") == null, "an empty message says nothing");
        check(DiscCheck.message("error: \"message\": \"not JSON\"") == null, "only identify's object counts");
        String out = "unpacking /d/disc.importing into /d/disc.importing.image, this once\nqilin-disc: /d/disc.importing: ";
        check("This is a RAR archive, which isn't read here.".equals(DiscCheck.unpackProblem(out + "a RAR archive, which isn't read here\n", "/d/disc.importing", 1)), "not an image");
        check("This archive can't be used: it can't be unpacked: why.".equals(DiscCheck.unpackProblem(out + "it can't be unpacked: why\r\n", "/d/disc.importing", 1)), "a damaged archive");
        check(DiscCheck.unpackProblem("", "/d/disc.importing", 137).contains("(137)"), "a tool that said nothing");
        System.out.println("Disc check message: " + checks + " checks passed");
    }
}
