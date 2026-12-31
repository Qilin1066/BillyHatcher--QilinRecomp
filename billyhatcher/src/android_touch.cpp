// Android's touch controller between the app's UI thread (JNI, below) and the
// game (android_touch.hpp). Its state is one word, written whole and read
// whole: the buttons, then the stick and the C-stick, a byte an axis.
#include "android_touch.hpp"
#include "touch.hpp"
#include <algorithm>
#include <atomic>
#include <cstdint>
#if defined(QILIN_ANDROID)
#include <jni.h>

#include "qilin/host/display.hpp"
#endif

namespace billy::android_touch {
namespace {
std::atomic<uint64_t> g_input{0};
// The buttons touched since the guest last read them: a tap whose touch and lift both come
// between two PADReads (the UI thread's events arrive in batches) was gone by the read.
std::atomic<uint16_t> g_taps{0};
std::atomic<bool> g_enabled{false}, g_resumed{false}, g_blocked{true}, g_settings{false}, g_request{false};
uint64_t axis(int value, unsigned shift) { return uint64_t{uint8_t(int8_t(std::clamp(value, -100, 100)))} << shift; }
}  // namespace
void apply(GcPad& pad) {
    if (!g_enabled.load(std::memory_order_acquire) || !g_resumed.load() || g_blocked.load()) {
        g_taps.store(0, std::memory_order_relaxed);  // (a tap the game isn't given isn't kept for later)
        return;
    }
    const uint64_t word = g_input.load(std::memory_order_acquire);
    const uint16_t buttons = uint16_t(uint16_t(word) | g_taps.exchange(0, std::memory_order_acq_rel));
    const GcPad touch{true, buttons, int8_t(word >> 16), int8_t(word >> 24), int8_t(word >> 32), int8_t(word >> 40), 0, 0};
    pad = compose_touch(pad, touch);
}
void update_ui(bool settings, bool blocked) {
    g_settings.store(settings);
    g_blocked.store(blocked || g_request.load());
    if (settings) g_input.store(0), g_taps.store(0);
}
bool take_menu_request() { return g_request.exchange(false); }
// (A finger resting on a stick within its centre, which the game reads as the centre, isn't held:
// it kept the game from its controls after the menu until the thumb was lifted.)
bool manual_held() {
    if (!g_enabled.load()) return false;
    const uint64_t word = g_input.load();
    int8_t x = int8_t(word >> 16), y = int8_t(word >> 24), c_x = int8_t(word >> 32), c_y = int8_t(word >> 40);
    touch_stick(x, y);
    touch_stick(c_x, c_y, 85.0f);
    return uint16_t(word) != 0 || x || y || c_x || c_y;
}
void set_input(int buttons, int x, int y, int c_x, int c_y) {
    const uint16_t before = uint16_t(g_input.load(std::memory_order_relaxed));
    if (const uint16_t pressed = uint16_t(uint16_t(buttons) & ~before)) g_taps.fetch_or(pressed, std::memory_order_acq_rel);
    g_input.store(uint64_t{uint16_t(buttons)} | axis(x, 16) | axis(y, 24) | axis(c_x, 32) | axis(c_y, 40), std::memory_order_release);
}
void configure(bool touch) {
    g_input.store(0), g_taps.store(0);
    g_enabled.store(touch, std::memory_order_release);
}
void set_resumed(bool resumed) {
    g_input.store(0), g_taps.store(0);
    g_resumed.store(resumed);
}
bool settings_open() { return g_settings.load(); }
bool enabled() { return g_enabled.load(std::memory_order_relaxed); }
void request_menu() {
    g_input.store(0), g_taps.store(0);
    g_blocked.store(true);
    g_request.store(true);
}
}  // namespace billy::android_touch

#if defined(QILIN_ANDROID)
// GameActivity's native methods (tools/player-kit/android).
extern "C" {
JNIEXPORT void JNICALL Java_io_github_qilin1066_billy_GameActivity_nativeTouch(JNIEnv*, jclass, jint buttons, jint x, jint y, jint c_x,
                                                                              jint c_y) {
    billy::android_touch::set_input(buttons, x, y, c_x, c_y);
}
JNIEXPORT void JNICALL Java_io_github_qilin1066_billy_GameActivity_nativeConfigure(JNIEnv*, jclass, jboolean touch) {
    billy::android_touch::configure(touch);
}
JNIEXPORT void JNICALL Java_io_github_qilin1066_billy_GameActivity_nativeResumed(JNIEnv*, jclass, jboolean resumed) {
    billy::android_touch::set_resumed(resumed);
}
JNIEXPORT jint JNICALL Java_io_github_qilin1066_billy_GameActivity_nativeUiState(JNIEnv*, jclass) {
    return billy::android_touch::settings_open() ? 1 : 0;
}
JNIEXPORT void JNICALL Java_io_github_qilin1066_billy_GameActivity_nativeSurface(JNIEnv*, jclass) {
    qilin::host::surface_replaced();
}
JNIEXPORT void JNICALL Java_io_github_qilin1066_billy_GameActivity_nativeSettings(JNIEnv*, jclass) {
    billy::android_touch::request_menu();
}
}
#endif
