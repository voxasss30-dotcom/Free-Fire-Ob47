#include "gles3_renderer.h"

#include <android/log.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

#define LOG_TAG "T3B_GLES3"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace t3b {

namespace {

// Strict GLES 3.0 (#version 300 es) with explicit precision qualifiers required by ARM Mali compilers.
constexpr const char* kVertexShaderSrc = R"(#version 300 es
precision highp float;

uniform vec2 uScale;
out vec2 vUv;

void main() {
    // Fullscreen triangle generated without vertex buffer (valid core GLES 3.0)
    vec2 pos;
    if (gl_VertexID == 0)      pos = vec2(-1.0, -1.0);
    else if (gl_VertexID == 1) pos = vec2( 3.0, -1.0);
    else                       pos = vec2(-1.0,  3.0);

    vec2 uv = pos * 0.5 + 0.5;
    vUv = vec2(uv.x, 1.0 - uv.y);
    gl_Position = vec4(pos * uScale, 0.0, 1.0);
}
)";

constexpr const char* kFragmentShaderSrc = R"(#version 300 es
precision mediump float;

uniform sampler2D uTex;
in vec2 vUv;
out vec4 outColor;

void main() {
    if (vUv.x < 0.0 || vUv.x > 1.0 || vUv.y < 0.0 || vUv.y > 1.0) {
        outColor = vec4(0.04, 0.05, 0.08, 1.0);
        return;
    }
    outColor = texture(uTex, vUv);
}
)";

uint64_t NowSteadyNs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count()
    );
}

uint32_t ConvertRgb565ToRgba(uint16_t p) {
    const uint32_t r = ((p & 0x001Fu) * 255u) / 31u;
    const uint32_t g = (((p >> 5) & 0x003Fu) * 255u) / 63u;
    const uint32_t b = (((p >> 11) & 0x001Fu) * 255u) / 31u;
    return r | (g << 8) | (b << 16) | 0xFF000000u;
}

uint32_t ConvertAbgr5551ToRgba(uint16_t p) {
    const uint32_t r = ((p & 0x001Fu) * 255u) / 31u;
    const uint32_t g = (((p >> 5) & 0x001Fu) * 255u) / 31u;
    const uint32_t b = (((p >> 10) & 0x001Fu) * 255u) / 31u;
    const uint32_t a = (p & 0x8000u) ? 255u : 0u;
    return r | (g << 8) | (b << 16) | (a << 24);
}

uint32_t ConvertAbgr4444ToRgba(uint16_t p) {
    const uint32_t r = (p & 0x000Fu) * 17u;
    const uint32_t g = ((p >> 4) & 0x000Fu) * 17u;
    const uint32_t b = ((p >> 8) & 0x000Fu) * 17u;
    const uint32_t a = ((p >> 12) & 0x000Fu) * 17u;
    return r | (g << 8) | (b << 16) | (a << 24);
}

}  // namespace

Gles3Renderer::~Gles3Renderer() {
    Release();
}

void Gles3Renderer::SetResolutionScale(int scale) {
    resolution_scale_.store(std::clamp(scale, 1, 3), std::memory_order_relaxed);
}

void Gles3Renderer::SetFrameLimitFps(int fps) {
    frame_limit_fps_.store(fps <= 30 ? 30 : 60, std::memory_order_relaxed);
}

GLuint Gles3Renderer::CompileShader(GLenum type, const char* src) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &src, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = {};
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        LOGE("Shader compile error: %s", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

bool Gles3Renderer::CompileProgram() {
    if (program_ != 0) {
        glDeleteProgram(program_);
        program_ = 0;
    }
    GLuint vs = CompileShader(GL_VERTEX_SHADER, kVertexShaderSrc);
    GLuint fs = CompileShader(GL_FRAGMENT_SHADER, kFragmentShaderSrc);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return false;
    }
    program_ = glCreateProgram();
    glAttachShader(program_, vs);
    glAttachShader(program_, fs);
    glLinkProgram(program_);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint ok = 0;
    glGetProgramiv(program_, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024] = {};
        glGetProgramInfoLog(program_, sizeof(log), nullptr, log);
        LOGE("Program link error: %s", log);
        glDeleteProgram(program_);
        program_ = 0;
        return false;
    }
    uniform_tex_ = glGetUniformLocation(program_, "uTex");
    uniform_scale_ = glGetUniformLocation(program_, "uScale");
    return true;
}

void Gles3Renderer::EnsureTexture() {
    if (fb_tex_ != 0) return;
    glGenTextures(1, &fb_tex_);
    glBindTexture(GL_TEXTURE_2D, fb_tex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    std::vector<uint32_t> blank(kPspWidth * kPspHeight, 0xFF140E0Bu);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kPspWidth, kPspHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, blank.data());
}

void Gles3Renderer::EnsureInternalRenderTarget(int scale) {
    if (scale == active_fbo_scale_ && scaled_fbo_ != 0 && scaled_tex_ != 0) {
        return;
    }
    if (scaled_fbo_) {
        glDeleteFramebuffers(1, &scaled_fbo_);
        scaled_fbo_ = 0;
    }
    if (scaled_tex_) {
        glDeleteTextures(1, &scaled_tex_);
        scaled_tex_ = 0;
    }

    const int rt_w = static_cast<int>(kPspWidth) * scale;
    const int rt_h = static_cast<int>(kPspHeight) * scale;

    glGenTextures(1, &scaled_tex_);
    glBindTexture(GL_TEXTURE_2D, scaled_tex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, rt_w, rt_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

    glGenFramebuffers(1, &scaled_fbo_);
    glBindFramebuffer(GL_FRAMEBUFFER, scaled_fbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, scaled_tex_, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    active_fbo_scale_ = scale;
    LOGI("Internal GLES3 render target set to %dx%d (%dx)", rt_w, rt_h, scale);
}

void Gles3Renderer::OnSurfaceCreated() {
    const char* vendor = reinterpret_cast<const char*>(glGetString(GL_VENDOR));
    const char* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    const char* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    gpu_vendor_ = vendor ? vendor : "unknown";
    gpu_renderer_ = renderer ? renderer : "unknown";
    gpu_version_ = version ? version : "unknown";
    LOGI("GLES3 ready | Vendor=%s | Renderer=%s | Version=%s",
         gpu_vendor_.c_str(), gpu_renderer_.c_str(), gpu_version_.c_str());

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);

    active_fbo_scale_ = 0;
    if (vao_ == 0) glGenVertexArrays(1, &vao_);
    CompileProgram();
    EnsureTexture();
    EnsureInternalRenderTarget(resolution_scale_.load(std::memory_order_relaxed));

    last_frame_ns_ = NowSteadyNs();
    fps_window_start_ns_ = last_frame_ns_;
    fps_frame_count_ = 0;
}

void Gles3Renderer::OnSurfaceChanged(int width, int height) {
    surface_width_ = std::max(1, width);
    surface_height_ = std::max(1, height);
    glViewport(0, 0, surface_width_, surface_height_);
}

void Gles3Renderer::SubmitFramebuffer(const void* data, uint32_t stride_px, PspPixelFormat fmt) {
    if (!data || stride_px < kPspWidth) return;
    std::lock_guard<std::mutex> lock(fb_mutex_);
    rgba_staging_.resize(kPspWidth * kPspHeight);

    for (uint32_t y = 0; y < kPspHeight; ++y) {
        uint32_t* dst = rgba_staging_.data() + y * kPspWidth;
        if (fmt == PspPixelFormat::ABGR8888) {
            const uint32_t* src = static_cast<const uint32_t*>(data) + y * stride_px;
            std::memcpy(dst, src, kPspWidth * sizeof(uint32_t));
        } else {
            const uint16_t* src = static_cast<const uint16_t*>(data) + y * stride_px;
            for (uint32_t x = 0; x < kPspWidth; ++x) {
                switch (fmt) {
                    case PspPixelFormat::RGB565:   dst[x] = ConvertRgb565ToRgba(src[x]); break;
                    case PspPixelFormat::ABGR5551: dst[x] = ConvertAbgr5551ToRgba(src[x]); break;
                    case PspPixelFormat::ABGR4444: dst[x] = ConvertAbgr4444ToRgba(src[x]); break;
                    default: dst[x] = 0xFF000000u; break;
                }
            }
        }
    }
    fb_dirty_ = true;
    has_guest_frame_ = true;
}

void Gles3Renderer::UpdateFramePacingAndFps() {
    const int target_fps = frame_limit_fps_.load(std::memory_order_relaxed);
    uint64_t now = NowSteadyNs();
    // At 60 FPS let Android SurfaceFlinger/EGL VSync pace frames cleanly without sleep jitter.
    // Only throttle manually when the user explicitly selects the 30 FPS limiter.
    if (target_fps <= 30 && last_frame_ns_ != 0 && now > last_frame_ns_) {
        constexpr uint64_t k30FpsFrameNs = 1000000000ull / 30ull;
        const uint64_t elapsed = now - last_frame_ns_;
        if (elapsed < k30FpsFrameNs) {
            std::this_thread::sleep_for(std::chrono::nanoseconds(k30FpsFrameNs - elapsed));
            now = NowSteadyNs();
        }
    }
    last_frame_ns_ = now;

    ++fps_frame_count_;
    if (fps_window_start_ns_ == 0) {
        fps_window_start_ns_ = now;
    } else if (now - fps_window_start_ns_ >= 500000000ull) {
        const float secs = static_cast<float>(now - fps_window_start_ns_) / 1e9f;
        current_fps_.store(static_cast<float>(fps_frame_count_) / secs, std::memory_order_relaxed);
        fps_window_start_ns_ = now;
        fps_frame_count_ = 0;
    }
}

void Gles3Renderer::OnDrawFrame() {
    UpdateFramePacingAndFps();

    if (!program_ || !fb_tex_ || surface_width_ <= 0 || surface_height_ <= 0) {
        glClearColor(0.043f, 0.055f, 0.078f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(fb_mutex_);
        if (fb_dirty_ && rgba_staging_.size() == kPspWidth * kPspHeight) {
            glBindTexture(GL_TEXTURE_2D, fb_tex_);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, kPspWidth, kPspHeight,
                            GL_RGBA, GL_UNSIGNED_BYTE, rgba_staging_.data());
            fb_dirty_ = false;
        }
    }

    const int scale = resolution_scale_.load(std::memory_order_relaxed);
    GLuint present_tex = fb_tex_;

    // ARM Mali TBDR optimization: bypass offscreen FBO pass at 1x to halve memory bandwidth.
    if (scale > 1) {
        EnsureInternalRenderTarget(scale);
        glBindFramebuffer(GL_FRAMEBUFFER, scaled_fbo_);
        glViewport(0, 0, static_cast<int>(kPspWidth) * scale, static_cast<int>(kPspHeight) * scale);
        glClearColor(0.043f, 0.055f, 0.078f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(program_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, fb_tex_);
        glUniform1i(uniform_tex_, 0);
        glUniform2f(uniform_scale_, 1.0f, 1.0f);
        glBindVertexArray(vao_);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        present_tex = scaled_tex_;
    }

    // Present to default framebuffer with exact 480:272 PSP aspect ratio preservation
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, surface_width_, surface_height_);
    glClearColor(0.043f, 0.055f, 0.078f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    const float target_aspect = static_cast<float>(kPspWidth) / static_cast<float>(kPspHeight);
    const float screen_aspect = static_cast<float>(surface_width_) / static_cast<float>(surface_height_);
    float sx = 1.0f;
    float sy = 1.0f;
    if (screen_aspect > target_aspect) {
        sx = screen_aspect / target_aspect;
    } else {
        sy = target_aspect / screen_aspect;
    }

    glUseProgram(program_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, present_tex);
    glUniform1i(uniform_tex_, 0);
    glUniform2f(uniform_scale_, 1.0f / sx, 1.0f / sy);
    glBindVertexArray(vao_);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);
}

void Gles3Renderer::Release() {
    if (scaled_fbo_) { glDeleteFramebuffers(1, &scaled_fbo_); scaled_fbo_ = 0; }
    if (scaled_tex_) { glDeleteTextures(1, &scaled_tex_); scaled_tex_ = 0; }
    if (fb_tex_) { glDeleteTextures(1, &fb_tex_); fb_tex_ = 0; }
    if (vao_) { glDeleteVertexArrays(1, &vao_); vao_ = 0; }
    if (program_) { glDeleteProgram(program_); program_ = 0; }
    active_fbo_scale_ = 0;
}

std::string Gles3Renderer::GetGpuInfo() const {
    return gpu_renderer_ + " (" + gpu_version_ + ")";
}

}  // namespace t3b
