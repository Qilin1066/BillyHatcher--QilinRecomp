// Whether an Android phone or tablet, or an iPad, should do less: the player asked it to save its battery (the system's
// battery saver, or Android's battery mode for this game: GameActivity.java's savesPower), or it is so hot that the system
// takes its clocks down. False elsewhere. On the thread SDL's events are read on; every few seconds is enough.
#pragma once

#if defined(__ANDROID__)
#include <SDL3/SDL_system.h>
#include <android/thermal.h>
#include <jni.h>
#elif defined(QILIN_IOS)
#include <objc/message.h>
#include <objc/runtime.h>
#endif

namespace qilin::host {

// Android's thermal status, 0 none to 6 shutdown. Hot from "severe" on, until it is "light" again: not to and fro at the edge.
constexpr bool hot_after(bool hot, int status) { return hot ? status >= 2 : status >= 3; }

#if defined(QILIN_IOS)
namespace detail {
inline id phone_process_info() {
    static const id info = [] {
        const auto type = objc_getClass("NSProcessInfo");
        return type ? reinterpret_cast<id (*)(Class, SEL)>(objc_msgSend)(type, sel_registerName("processInfo")) : id{};
    }();
    return info;
}

inline bool phone_low_power_mode() {
    const id info = phone_process_info();
    return info && reinterpret_cast<BOOL (*)(id, SEL)>(objc_msgSend)(info, sel_registerName("isLowPowerModeEnabled"));
}
}  // namespace detail
#endif

inline int thermal_status() {
#if defined(__ANDROID__)
    static AThermalManager* const manager = AThermal_acquireManager();  // (for as long as the program runs)
    const int status = manager ? static_cast<int>(AThermal_getCurrentThermalStatus(manager)) : 0;
    return status > 0 ? status : 0;
#elif defined(QILIN_IOS)
    // [NSProcessInfo.processInfo thermalState]: 0 nominal, 1 fair, 2 serious (Android's severe), 3 critical.
    const id info = detail::phone_process_info();
    if (!info) return 0;
    const long state = reinterpret_cast<long (*)(id, SEL)>(objc_msgSend)(info, sel_registerName("thermalState"));
    return state <= 0 ? 0 : state == 1 ? 1 : static_cast<int>(state) + 1;
#else
    return 0;
#endif
}

inline bool saves_power() {
    static bool hot = false;
    if (hot = hot_after(hot, thermal_status()); hot) return true;
#if defined(__ANDROID__)
    auto* const env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    auto* const activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) return false;
    bool saves = false;
    jclass type = env->GetObjectClass(activity);
    if (const jmethodID asked = env->GetMethodID(type, "savesPower", "()Z")) saves = env->CallBooleanMethod(activity, asked) == JNI_TRUE;
    if (env->ExceptionCheck()) env->ExceptionClear(), saves = false;
    env->DeleteLocalRef(type);
    env->DeleteLocalRef(activity);
    return saves;
#elif defined(QILIN_IOS)
    return detail::phone_low_power_mode();
#else
    return false;
#endif
}

}  // namespace qilin::host
