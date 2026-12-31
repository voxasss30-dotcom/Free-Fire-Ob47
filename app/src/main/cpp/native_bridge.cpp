#include <jni.h>
#include <android/log.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "gles3_renderer.h"
#include "hle_ctrl.h"
#include "hle_io.h"
#include "iso9660_reader.h"

#define LOG_TAG "T3B_NATIVE"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

struct EngineState {
    t3b::Iso9660Reader iso;
    t3b::HleIo io{iso};
    t3b::HleCtrl ctrl;
    t3b::Gles3Renderer renderer;
    std::atomic<bool> running{false};
    std::atomic<bool> paused{false};
    std::atomic<bool> audio_enabled{true};
    std::mutex status_mutex;
    std::string status{"Idle"};
    std::thread game_thread;
};

EngineState& Engine() {
    static EngineState s;
    return s;
}

void SetStatus(const std::string& msg) {
    auto& e = Engine();
    std::lock_guard<std::mutex> lock(e.status_mutex);
    e.status = msg;
    LOGI("Status: %s", msg.c_str());
}

std::string GetStatus() {
    auto& e = Engine();
    std::lock_guard<std::mutex> lock(e.status_mutex);
    return e.status;
}

std::string JStringToStd(JNIEnv* env, jstring s) {
    if (!s) return {};
    const char* chars = env->GetStringUTFChars(s, nullptr);
    if (!chars) return {};
    std::string out(chars);
    env->ReleaseStringUTFChars(s, chars);
    return out;
}

}  // namespace

extern "C" {

JNIEXPORT void JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeInit(JNIEnv* env, jobject /*thiz*/, jstring appFilesDir) {
    auto& e = Engine();
    e.io.SetMemStickRoot(JStringToStd(env, appFilesDir));
#if PSPRECOMP_HAS_GAME_CODE
    SetStatus("Siap (PSPRecomp codegen tertaut)");
#else
    SetStatus("Host siap (belum ada generated C++ PSPRecomp)");
#endif
}

JNIEXPORT jboolean JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeSetIsoFd(
    JNIEnv* env, jobject /*thiz*/, jint fd, jstring displayName) {
    auto& e = Engine();
    const bool ok = e.iso.MountFd(static_cast<int>(fd), JStringToStd(env, displayName));
    if (ok) {
        SetStatus("ISO ter-mount: " + e.iso.GetDiscId());
    } else {
        SetStatus("ISO tidak valid");
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jstring JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeGetIsoSummary(JNIEnv* env, jobject /*thiz*/) {
    const std::string summary = Engine().iso.GetSummary();
    return env->NewStringUTF(summary.c_str());
}

JNIEXPORT jboolean JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeStartGame(JNIEnv* /*env*/, jobject /*thiz*/) {
    auto& e = Engine();
    if (!e.iso.IsMounted()) {
        SetStatus("Gagal: ISO belum dipilih");
        return JNI_FALSE;
    }
    if (e.running.load()) {
        return JNI_TRUE;
    }
    e.running.store(true);
    e.paused.store(false);

    e.game_thread = std::thread([&e]() {
        t3b::PspIoStat st{};
        const char* candidates[] = {
            "disc0:/PSP_GAME/SYSDIR/BOOT.BIN",
            "disc0:/PSP_GAME/SYSDIR/EBOOT.BIN"
        };
        std::string found_exec;
        for (const char* p : candidates) {
            if (e.io.SceIoGetstat(p, st) == 0 && st.size > 0) {
                found_exec = p;
                break;
            }
        }
        if (found_exec.empty()) {
            SetStatus("BOOT.BIN/EBOOT.BIN tidak ditemukan di ISO");
            e.running.store(false);
            return;
        }
#if PSPRECOMP_HAS_GAME_CODE
        SetStatus("Menjalankan kode PSPRecomp (" + e.iso.GetDiscId() + ")");
#else
        SetStatus("ISO OK (" + found_exec + ") | Menunggu codegen PSPRecomp");
#endif
        while (e.running.load()) {
            if (e.paused.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
                continue;
            }
            t3b::SceCtrlData pad{};
            e.ctrl.SceCtrlReadBufferPositive(&pad, 1);
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    });
    return JNI_TRUE;
}

JNIEXPORT void JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeOnSurfaceCreated(JNIEnv* /*env*/, jobject /*thiz*/) {
    Engine().renderer.OnSurfaceCreated();
}

JNIEXPORT void JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeOnSurfaceChanged(
    JNIEnv* /*env*/, jobject /*thiz*/, jint width, jint height) {
    Engine().renderer.OnSurfaceChanged(static_cast<int>(width), static_cast<int>(height));
}

JNIEXPORT void JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeOnDrawFrame(JNIEnv* /*env*/, jobject /*thiz*/) {
    Engine().renderer.OnDrawFrame();
}

JNIEXPORT void JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeUpdateControls(
    JNIEnv* /*env*/, jobject /*thiz*/, jint buttonsMask, jint lx, jint ly) {
    Engine().ctrl.SetTouchState(
        static_cast<uint32_t>(buttonsMask),
        static_cast<uint8_t>(lx & 0xFF),
        static_cast<uint8_t>(ly & 0xFF)
    );
}

JNIEXPORT void JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeUpdateSettings(
    JNIEnv* /*env*/, jobject /*thiz*/, jint resolutionScale, jint frameLimitFps, jboolean audioEnabled) {
    auto& e = Engine();
    e.renderer.SetResolutionScale(static_cast<int>(resolutionScale));
    e.renderer.SetFrameLimitFps(static_cast<int>(frameLimitFps));
    e.audio_enabled.store(audioEnabled == JNI_TRUE, std::memory_order_relaxed);
    LOGI("Settings applied: scale=%dx, fps=%d, audio=%d",
         static_cast<int>(resolutionScale),
         static_cast<int>(frameLimitFps),
         audioEnabled == JNI_TRUE ? 1 : 0);
}

JNIEXPORT void JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeSetSaveDataPath(
    JNIEnv* env, jobject /*thiz*/, jstring path) {
    const std::string p = JStringToStd(env, path);
    if (!p.empty()) {
        Engine().io.SetMemStickRoot(p);
        LOGI("Save data root updated: %s", p.c_str());
    }
}

JNIEXPORT jfloat JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeGetCurrentFps(JNIEnv* /*env*/, jobject /*thiz*/) {
    return static_cast<jfloat>(Engine().renderer.GetCurrentFps());
}

JNIEXPORT void JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativePause(JNIEnv* /*env*/, jobject /*thiz*/) {
    Engine().paused.store(true);
}

JNIEXPORT void JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeResume(JNIEnv* /*env*/, jobject /*thiz*/) {
    Engine().paused.store(false);
}

JNIEXPORT void JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeDestroy(JNIEnv* /*env*/, jobject /*thiz*/) {
    auto& e = Engine();
    e.running.store(false);
    if (e.game_thread.joinable()) {
        e.game_thread.join();
    }
    e.renderer.Release();
}

JNIEXPORT jstring JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeGetStatus(JNIEnv* env, jobject /*thiz*/) {
    const std::string status = GetStatus();
    return env->NewStringUTF(status.c_str());
}

}  // extern "C"
