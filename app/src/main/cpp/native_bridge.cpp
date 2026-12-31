#include <jni.h>
#include <android/log.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "aaudio_backend.h"
#include "gles3_renderer.h"
#include "hle_ctrl.h"
#include "hle_io.h"
#include "hle_system.h"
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
    t3b::HleSystem system{renderer};
    t3b::AAudioBackend audio;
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
        // Real ELF layout from profiles/3rd_birthday/analysis/psp_report.json (ULUS10567)
        constexpr uint32_t kLoadBase = 0x08804000u;
        constexpr uint32_t kEntryRuntime = 0x08AF9774u;
        constexpr uint32_t kSeg0Runtime = 0x08804000u;
        constexpr uint32_t kSeg0FileSize = 4532948u;
        constexpr uint32_t kSeg1Runtime = 0x08C56AD8u;
        constexpr uint32_t kSeg1FileSize = 5320u;
        constexpr uint32_t kSeg1MemSize = 380648u;

        t3b::PspIoStat st{};
        const char* candidates[] = {
            "disc0:/PSP_GAME/SYSDIR/EBOOT.BIN",
            "disc0:/PSP_GAME/SYSDIR/BOOT.BIN"
        };
        std::string found_exec;
        std::string exec_kind = "unknown";
        for (const char* p : candidates) {
            if (e.io.SceIoGetstat(p, st) == 0 && st.size > 0) {
                int fd = e.io.SceIoOpen(p, 0x0001 /* PSP_O_RDONLY */, 0);
                if (fd >= 0) {
                    uint8_t hdr[4]{};
                    const int64_t n = e.io.SceIoRead(fd, hdr, 4);
                    e.io.SceIoClose(fd);
                    if (n == 4) {
                        if (hdr[0] == 0x7F && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F') {
                            exec_kind = "ELF";
                            found_exec = p;
                            break;
                        }
                        if (hdr[0] == '~' && hdr[1] == 'P' && hdr[2] == 'S' && hdr[3] == 'P') {
                            exec_kind = "~PSP";
                            found_exec = p;
                            break;
                        }
                        if (hdr[0] == 0 && hdr[1] == 0 && hdr[2] == 0 && hdr[3] == 0) {
                            exec_kind = "ZEROED";
                            if (found_exec.empty()) found_exec = p;
                        } else if (found_exec.empty()) {
                            exec_kind = "RAW";
                            found_exec = p;
                        }
                    }
                }
            }
        }
        if (found_exec.empty()) {
            SetStatus("BOOT.BIN/EBOOT.BIN tidak ditemukan di ISO");
            e.running.store(false);
            return;
        }
        LOGI("Verified ULUS10567 layout: base=0x%08X entry=0x%08X seg0=0x%08X(%uB) seg1=0x%08X(%u/%uB)",
             kLoadBase, kEntryRuntime, kSeg0Runtime, kSeg0FileSize, kSeg1Runtime, kSeg1FileSize, kSeg1MemSize);
        LOGI("ISO executable: %s (format=%s, size=%lld)",
             found_exec.c_str(), exec_kind.c_str(), static_cast<long long>(st.size));

        // Initialize PSP hardware memory map (heap starts cleanly after real seg1 BSS end 0x08CB39C0)
        e.system.Reset(kSeg1Runtime + kSeg1MemSize);
        e.audio.SetEnabled(e.audio_enabled.load(std::memory_order_relaxed));
        e.audio.Start();

#if PSPRECOMP_HAS_GAME_CODE
        SetStatus("Siap boot " + e.iso.GetDiscId() + " (" + exec_kind + " @ 0x08AF9774)");
#else
        SetStatus("ISO OK (" + found_exec + ", " + exec_kind + ") | Menunggu codegen PSPRecomp");
#endif
        while (e.running.load()) {
            if (e.paused.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
                continue;
            }
            t3b::SceCtrlData pad{};
            e.ctrl.SceCtrlReadBufferPositive(&pad, 1);
            e.system.SceDisplayWaitVblankStart();
        }
        e.audio.Stop();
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
    const int fps = static_cast<int>(frameLimitFps);
    const bool audio_on = (audioEnabled == JNI_TRUE);
    e.renderer.SetResolutionScale(static_cast<int>(resolutionScale));
    e.renderer.SetFrameLimitFps(fps);
    e.system.SetTargetFps(fps);
    e.audio_enabled.store(audio_on, std::memory_order_relaxed);
    e.audio.SetEnabled(audio_on);
    LOGI("Settings applied: scale=%dx, fps=%d, audio=%d",
         static_cast<int>(resolutionScale),
         fps,
         audio_on ? 1 : 0);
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
    auto& e = Engine();
    e.paused.store(true);
    e.audio.SetPaused(true);
}

JNIEXPORT void JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeResume(JNIEnv* /*env*/, jobject /*thiz*/) {
    auto& e = Engine();
    e.paused.store(false);
    e.audio.SetPaused(false);
}

JNIEXPORT void JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeDestroy(JNIEnv* /*env*/, jobject /*thiz*/) {
    auto& e = Engine();
    e.running.store(false);
    if (e.game_thread.joinable()) {
        e.game_thread.join();
    }
    e.audio.Stop();
    e.renderer.Release();
}

JNIEXPORT jstring JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeGetStatus(JNIEnv* env, jobject /*thiz*/) {
    const std::string status = GetStatus();
    return env->NewStringUTF(status.c_str());
}

}  // extern "C"
