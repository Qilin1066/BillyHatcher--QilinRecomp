// Whether the player asked an Android phone or tablet to save its battery: the system's battery saver, or Android's battery
// mode for this game (GameActivity.java's savesPower). False elsewhere. On the thread SDL's events are read on; every few
// seconds is enough.
#pragma once

#if defined(__ANDROID__)
#include <SDL3/SDL_system.h>
#include <jni.h>
#endif

namespace qilin::host {

inline bool saves_power() {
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
#else
    return false;
#endif
}

}  // namespace qilin::host
