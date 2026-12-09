// A failed audio driver must leave the game playable and permit a later retry.
#include "qilin/host/audio.hpp"
#include <SDL3/SDL.h>
#include <cstdio>
#include <string>

namespace { struct AudioFailure {}; }
namespace qilin::host {
[[noreturn]] void die(const char*, ...) { throw AudioFailure{}; }
}

int main() {
    using qilin::host::AudioOut;
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "qilin-no-such-driver", SDL_HINT_OVERRIDE);
    try {
        { AudioOut silent; if (silent.device_name() != "none") return 1; }
        if (SDL_WasInit(SDL_INIT_AUDIO)) return 1;
        {
            AudioOut recovering;
            SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy", SDL_HINT_OVERRIDE);
            std::string note;
            for (unsigned i = 0; i < 9 && recovering.device_name() == "none"; ++i) {
                SDL_Delay(500);
                note = recovering.keep_playing();
            }
            if (recovering.device_name() == "none") { std::fprintf(stderr,"sound output never retried subsystem initialization\n"); return 1; }
            // Logged as a device that came, not as "none" that stopped.
            if (note.find("a device is connected: now on") == std::string::npos) {
                std::fprintf(stderr, "the recovery was logged as \"%s\"\n", note.c_str());
                return 1;
            }
        }
        if (SDL_WasInit(SDL_INIT_AUDIO)) { std::fprintf(stderr,"audio subsystem reference leaked after recovery\n"); return 1; }
    } catch (const AudioFailure&) {
        std::fprintf(stderr,"audio initialization stopped the game\n"); return 1;
    }
    SDL_Quit();
    return 0;
}
