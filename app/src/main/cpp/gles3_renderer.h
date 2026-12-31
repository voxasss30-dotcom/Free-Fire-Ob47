#pragma once

#include <GLES3/gl3.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace t3b {

enum class PspPixelFormat : uint32_t {
    RGB565 = 0,
    ABGR5551 = 1,
    ABGR4444 = 2,
    ABGR8888 = 3,
};

/**
 * Pure OpenGL ES 3.0 renderer (no Adreno/Turnip vendor extensions).
 * Designed for broad compatibility on ARM Mali (MediaTek Dimensity/Helio) and Adreno GPUs.
 * Supports 1x/2x/3x internal resolution scaling and 30/60 FPS frame limiting.
 */
class Gles3Renderer {
public:
    static constexpr uint32_t kPspWidth = 480;
    static constexpr uint32_t kPspHeight = 272;

    Gles3Renderer() = default;
    ~Gles3Renderer();

    void OnSurfaceCreated();
    void OnSurfaceChanged(int width, int height);
    void OnDrawFrame();
    void Release();

    // Thread-safe settings updated from Android Settings overlay
    void SetResolutionScale(int scale);  // 1, 2, or 3
    void SetFrameLimitFps(int fps);      // 30 or 60
    float GetCurrentFps() const { return current_fps_.load(std::memory_order_relaxed); }

    // Thread-safe framebuffer upload from recompiled guest code / GE display handler
    void SubmitFramebuffer(const void* data, uint32_t stride_px, PspPixelFormat fmt);
    std::string GetGpuInfo() const;

private:
    bool CompileProgram();
    static GLuint CompileShader(GLenum type, const char* src);
    void EnsureTexture();
    void EnsureInternalRenderTarget(int scale);
    void UpdateFramePacingAndFps();

    mutable std::mutex fb_mutex_;
    std::vector<uint32_t> rgba_staging_;
    bool fb_dirty_ = false;
    bool has_guest_frame_ = false;

    int surface_width_ = 0;
    int surface_height_ = 0;

    std::atomic<int> resolution_scale_{1};
    std::atomic<int> frame_limit_fps_{60};
    std::atomic<float> current_fps_{0.0f};
    int active_fbo_scale_ = 0;

    uint64_t last_frame_ns_ = 0;
    uint64_t fps_window_start_ns_ = 0;
    uint32_t fps_frame_count_ = 0;

    GLuint program_ = 0;
    GLuint vao_ = 0;
    GLuint fb_tex_ = 0;
    GLuint scaled_fbo_ = 0;
    GLuint scaled_tex_ = 0;
    GLint uniform_tex_ = -1;
    GLint uniform_scale_ = -1;

    std::string gpu_vendor_;
    std::string gpu_renderer_;
    std::string gpu_version_;
};

}  // namespace t3b
