// Settings files use a dot decimal separator regardless of the player's locale.
void test_settings_locale() {
    const std::string previous = std::setlocale(LC_NUMERIC, nullptr);
    bool exercised = false;
    for (const char* name : {"German_Germany.1252", "de_DE.UTF-8"}) {
        if (!std::setlocale(LC_NUMERIC, name)) continue;
        exercised = true;
        billy::Settings value;
        std::string error;
        if (!billy::parse_settings("[display]\ntexture_lod_bias = -0.5\n", value, error) || value.lod_bias != -2) {
            std::fprintf(stderr, "LOD bias depends on the numeric locale: %s\n", error.c_str());
            ++g_failures;
        }
    }
    std::setlocale(LC_NUMERIC, previous.c_str());
    if (!exercised) std::fprintf(stderr, "No comma-decimal locale available; locale regression skipped\n");
}
