// thread_priority.hpp's way to the desktop: SDL's, which finds RealtimeKit or its portal. (Apart, as this needs SDL.)
#include "qilin/host/thread_priority.hpp"

#include <SDL3/SDL_platform_defines.h>
#if defined(SDL_PLATFORM_LINUX)
#include <SDL3/SDL_system.h>
#endif

namespace qilin::host {

void raise_through_desktop() {
#if defined(SDL_PLATFORM_LINUX)
    set_desktop_raise([](int64_t thread, int nice) { return SDL_SetLinuxThreadPriority(thread, nice); });
#endif
}

}  // namespace qilin::host
