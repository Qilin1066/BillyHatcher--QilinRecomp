// Public settings entry points must reject embedded string terminators.
void test_cross_game_settings() {
    billy::Settings settings;
    std::string error;
    for (bool quoted : {false, true}) {
        std::string text = "[display]\ngpu = ";
        if (quoted) text += '"';
        text += "adapter"; text += char(0); text += "suffix";
        if (quoted) text += '"';
        text += '\n';
        if (billy::parse_settings(text, settings, error)) { ++g_failures; std::fprintf(stderr, "accepted NUL in GPU setting\n"); }
    }
    settings.scale = 0;
    if (billy::render_scale(settings, std::numeric_limits<int>::max()) != 8) { ++g_failures; std::fprintf(stderr, "render scale overflows on a large height\n"); }
}
