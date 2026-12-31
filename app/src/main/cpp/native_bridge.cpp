#include <jni.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "aaudio_backend.h"
#include "gles3_renderer.h"
#include "hle_ctrl.h"
#include "hle_io.h"
#include "hle_nids_ulus10567.h"
#include "hle_runtime_bind.h"
#include "hle_system.h"
#include "iso9660_reader.h"

#define LOG_TAG "T3B_NATIVE"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

constexpr size_t kGameThreadStackSizeBytes = 8u * 1024u * 1024u;

struct EngineState {
    t3b::Iso9660Reader iso;
    t3b::HleIo io{iso};
    t3b::HleCtrl ctrl;
    t3b::Gles3Renderer renderer;
    t3b::HleSystem system{renderer};
    t3b::AAudioBackend audio;
    t3b::RuntimeHost runtime;
    std::atomic<bool> running{false};
    std::atomic<bool> paused{false};
    std::atomic<bool> audio_enabled{true};
    std::mutex status_mutex;
    std::string status{"Idle"};
    std::string app_files_dir;
    std::mutex asset_mutex;
    jobject asset_mgr_ref = nullptr;
    AAssetManager* asset_mgr = nullptr;
    std::mutex thread_mutex;
    pthread_t game_thread{};
    bool game_thread_started = false;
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

// JNI NewStringUTF expects valid Modified UTF-8 (ASCII + valid 2/3-byte UTF-8, no NUL or 4-byte astral chars).
std::string SanitizeJniUtf8(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    const size_t n = raw.size();
    size_t i = 0;
    while (i < n) {
        const uint8_t c = static_cast<uint8_t>(raw[i]);
        if (c == 0x00u) {
            ++i;
            continue;
        }
        if (c < 0x80u) {
            out.push_back(static_cast<char>(c));
            ++i;
        } else if ((c & 0xE0u) == 0xC0u && i + 1 < n &&
                   (static_cast<uint8_t>(raw[i + 1]) & 0xC0u) == 0x80u &&
                   c >= 0xC2u) {
            out.push_back(raw[i]);
            out.push_back(raw[i + 1]);
            i += 2;
        } else if ((c & 0xF0u) == 0xE0u && i + 2 < n &&
                   (static_cast<uint8_t>(raw[i + 1]) & 0xC0u) == 0x80u &&
                   (static_cast<uint8_t>(raw[i + 2]) & 0xC0u) == 0x80u) {
            out.push_back(raw[i]);
            out.push_back(raw[i + 1]);
            out.push_back(raw[i + 2]);
            i += 3;
        } else {
            out.push_back('?');
            ++i;
        }
    }
    return out;
}

std::string JStringToStd(JNIEnv* env, jstring s) {
    if (!s) return {};
    const char* chars = env->GetStringUTFChars(s, nullptr);
    if (!chars) return {};
    std::string out(chars);
    env->ReleaseStringUTFChars(s, chars);
    return out;
}

bool HasElfMagic(const std::vector<uint8_t>& buf) {
    return buf.size() >= 64 &&
           buf[0] == 0x7Fu && buf[1] == 'E' && buf[2] == 'L' && buf[3] == 'F';
}

bool LoadElfFromAsset(EngineState& e, const char* asset_name, std::vector<uint8_t>& out) {
    std::lock_guard<std::mutex> lock(e.asset_mutex);
    if (!e.asset_mgr) return false;
    AAsset* asset = AAssetManager_open(e.asset_mgr, asset_name, AASSET_MODE_BUFFER);
    if (!asset) return false;
    const off64_t len = AAsset_getLength64(asset);
    if (len < 64 || len > 64 * 1024 * 1024) {
        AAsset_close(asset);
        return false;
    }
    out.resize(static_cast<size_t>(len));
    size_t read_total = 0;
    while (read_total < out.size()) {
        const int n = AAsset_read(asset, out.data() + read_total, out.size() - read_total);
        if (n <= 0) break;
        read_total += static_cast<size_t>(n);
    }
    AAsset_close(asset);
    if (read_total != out.size() || !HasElfMagic(out)) {
        out.clear();
        return false;
    }
    return true;
}

bool LoadElfFromHostFile(const std::string& path, std::vector<uint8_t>& out) {
    if (path.empty()) return false;
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return false;
    const std::streamsize sz = ifs.tellg();
    if (sz < 64 || sz > 64 * 1024 * 1024) return false;
    ifs.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(sz));
    if (!ifs.read(reinterpret_cast<char*>(out.data()), sz) || !HasElfMagic(out)) {
        out.clear();
        return false;
    }
    return true;
}

bool LoadElfFromIso(t3b::HleIo& io, const char* iso_path, int64_t file_size, std::vector<uint8_t>& out) {
    if (file_size < 64 || file_size > 64 * 1024 * 1024) return false;
    const int32_t fd = io.SceIoOpen(iso_path, 0x0001 /* PSP_O_RDONLY */, 0);
    if (fd < 0) return false;
    out.resize(static_cast<size_t>(file_size));
    size_t got_total = 0;
    while (got_total < out.size()) {
        const int32_t chunk = static_cast<int32_t>(std::min<size_t>(out.size() - got_total, 1024u * 1024u));
        const int32_t n = io.SceIoRead(fd, out.data() + got_total, chunk);
        if (n <= 0) break;
        got_total += static_cast<size_t>(n);
    }
    io.SceIoClose(fd);
    if (got_total != out.size() || !HasElfMagic(out)) {
        out.clear();
        return false;
    }
    return true;
}

void JoinGameThreadLocked(EngineState& e) {
    if (e.game_thread_started) {
        pthread_join(e.game_thread, nullptr);
        e.game_thread_started = false;
    }
}

void RunGameThreadBody(EngineState& e) {
    t3b::PspIoStat st{};
    const char* candidates[] = {
        "disc0:/PSP_GAME/SYSDIR/EBOOT.BIN",
        "disc0:/PSP_GAME/SYSDIR/BOOT.BIN"
    };
    std::string found_exec;
    std::string exec_kind = "unknown";
    int64_t found_size = 0;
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
                        found_size = st.size;
                        break;
                    }
                    if (hdr[0] == '~' && hdr[1] == 'P' && hdr[2] == 'S' && hdr[3] == 'P') {
                        exec_kind = "~PSP";
                        found_exec = p;
                        found_size = st.size;
                        break;
                    }
                    if (hdr[0] == 0 && hdr[1] == 0 && hdr[2] == 0 && hdr[3] == 0) {
                        exec_kind = "ZEROED";
                        if (found_exec.empty()) { found_exec = p; found_size = st.size; }
                    } else if (found_exec.empty()) {
                        exec_kind = "RAW";
                        found_exec = p;
                        found_size = st.size;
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
         t3b::kUlus10567LoadBase, t3b::kUlus10567EntryRuntime,
         t3b::kUlus10567Seg0Runtime, t3b::kUlus10567Seg0FileSize,
         t3b::kUlus10567Seg1Runtime, t3b::kUlus10567Seg1FileSize, t3b::kUlus10567Seg1MemSize);
    LOGI("ISO executable: %s (format=%s, size=%lld)",
         found_exec.c_str(), exec_kind.c_str(), static_cast<long long>(found_size));

    // Initialize PSP hardware memory map (heap starts after real seg1 BSS end 0x08CB39C0)
    e.system.Reset(t3b::kUlus10567HeapStart);
    e.audio.SetEnabled(e.audio_enabled.load(std::memory_order_relaxed));
    e.audio.Start();

    // Locate decrypted ELF bytes for Elf32Image::load_and_relocate
    std::vector<uint8_t> elf_bytes;
    std::string elf_source;
    if (exec_kind == "ELF" && LoadElfFromIso(e.io, found_exec.c_str(), found_size, elf_bytes)) {
        elf_source = found_exec;
    } else if (LoadElfFromAsset(e, "GAME_DECRYPTED.ELF", elf_bytes)) {
        elf_source = "assets/GAME_DECRYPTED.ELF";
    } else if (LoadElfFromHostFile(e.app_files_dir + "/GAME_DECRYPTED.ELF", elf_bytes)) {
        elf_source = "files/GAME_DECRYPTED.ELF";
    }

    if (t3b::RuntimeHost::HasCompiledGameRuntime()) {
        t3b::BootContext boot_ctx{
            e.io,
            e.ctrl,
            e.system,
            e.renderer,
            e.audio,
            e.running,
            e.paused,
            std::move(elf_bytes),
            elf_source
        };
        SetStatus("Booting " + e.iso.GetDiscId() + " (" +
                  (elf_source.empty() ? "tanpa ELF" : elf_source) + ")");
        e.runtime.RunGame(boot_ctx);
        SetStatus(e.runtime.GetShortStatus());
    } else {
        SetStatus("ISO OK (" + found_exec + ", " + exec_kind + ") | Menunggu codegen PSPRecomp");
    }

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
    e.running.store(false);
}

void* GameThreadEntry(void* arg) {
    auto* e = static_cast<EngineState*>(arg);
    if (!e) return nullptr;
    try {
        RunGameThreadBody(*e);
    } catch (const std::exception& ex) {
        LOGE("Unhandled exception in game_thread: %s", ex.what());
        SetStatus(std::string("Native exception: ") + ex.what());
        e->audio.Stop();
        e->running.store(false);
    } catch (...) {
        LOGE("Unhandled unknown exception in game_thread");
        SetStatus("Native exception: unknown C++ error");
        e->audio.Stop();
        e->running.store(false);
    }
    return nullptr;
}

}  // namespace

extern "C" {

JNIEXPORT void JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeInit(JNIEnv* env, jobject /*thiz*/, jstring appFilesDir) {
    auto& e = Engine();
    const std::string dir = JStringToStd(env, appFilesDir);
    e.app_files_dir = dir;
    e.io.SetMemStickRoot(dir);
    if (t3b::RuntimeHost::HasCompiledGameRuntime()) {
        SetStatus("Siap (PSPRecomp runtime + 273 stub tertaut)");
    } else {
        SetStatus("Host siap (belum ada generated C++ PSPRecomp)");
    }
}

JNIEXPORT void JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeSetAssetManager(
    JNIEnv* env, jobject /*thiz*/, jobject assetManager) {
    auto& e = Engine();
    std::lock_guard<std::mutex> lock(e.asset_mutex);
    if (e.asset_mgr_ref) {
        env->DeleteGlobalRef(e.asset_mgr_ref);
        e.asset_mgr_ref = nullptr;
        e.asset_mgr = nullptr;
    }
    if (assetManager) {
        e.asset_mgr_ref = env->NewGlobalRef(assetManager);
        e.asset_mgr = AAssetManager_fromJava(env, e.asset_mgr_ref);
    }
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
    const std::string summary = SanitizeJniUtf8(Engine().iso.GetSummary());
    return env->NewStringUTF(summary.c_str());
}

JNIEXPORT jboolean JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeStartGame(JNIEnv* /*env*/, jobject /*thiz*/) {
    auto& e = Engine();
    if (!e.iso.IsMounted()) {
        SetStatus("Gagal: ISO belum dipilih");
        return JNI_FALSE;
    }

    std::lock_guard<std::mutex> lock(e.thread_mutex);
    if (e.running.load() && e.game_thread_started) {
        return JNI_TRUE;
    }
    JoinGameThreadLocked(e);

    e.running.store(true);
    e.paused.store(false);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, kGameThreadStackSizeBytes);
    const int rc = pthread_create(&e.game_thread, &attr, &GameThreadEntry, &e);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        e.running.store(false);
        SetStatus("Gagal membuat thread native (pthread_create rc=" + std::to_string(rc) + ")");
        LOGE("pthread_create failed: rc=%d", rc);
        return JNI_FALSE;
    }
    e.game_thread_started = true;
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
Java_com_the3rdbirthday_recomp_NativeBridge_nativeDestroy(JNIEnv* env, jobject /*thiz*/) {
    auto& e = Engine();
    {
        std::lock_guard<std::mutex> lock(e.thread_mutex);
        e.running.store(false);
        e.runtime.RequestStop("nativeDestroy");
        JoinGameThreadLocked(e);
    }
    e.audio.Stop();
    // Do NOT call glDelete* from UI thread without a current EGL context (unsafe on Mali drivers).
    std::lock_guard<std::mutex> lock(e.asset_mutex);
    if (e.asset_mgr_ref) {
        env->DeleteGlobalRef(e.asset_mgr_ref);
        e.asset_mgr_ref = nullptr;
        e.asset_mgr = nullptr;
    }
}

JNIEXPORT jstring JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeGetStatus(JNIEnv* env, jobject /*thiz*/) {
    const std::string live = t3b::RuntimeHost::HasCompiledGameRuntime()
                                 ? Engine().runtime.GetShortStatus()
                                 : GetStatus();
    const std::string raw = (live == "Idle" || live.empty()) ? GetStatus() : live;
    const std::string status = SanitizeJniUtf8(raw);
    return env->NewStringUTF(status.c_str());
}

JNIEXPORT jstring JNICALL
Java_com_the3rdbirthday_recomp_NativeBridge_nativeGetDiagnostics(JNIEnv* env, jobject /*thiz*/) {
    const std::string text = SanitizeJniUtf8(Engine().runtime.FormatDiagnostics());
    return env->NewStringUTF(text.c_str());
}

}  // extern "C"
