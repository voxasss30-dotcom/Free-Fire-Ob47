#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace psprecomp {
class GuestMemory;
}

namespace t3b {

/**
 * Software PSP Graphics Engine (GE) command list interpreter & rasterizer.
 * Executes real PSP display lists directly into guest RAM/VRAM (0x04000000..0x04200000)
 * so both 2D screens/UI (SPRITES, TRXKICK, CLEAR) and 3D scenes (TRIANGLES/STRIPS/FANS)
 * render into the active framebuffer picked up by sceDisplaySetFrameBuf -> Gles3Renderer (GLES 3.0).
 */
class PspGeEngine {
public:
    PspGeEngine();

    void Reset();
    uint32_t ExecuteList(psprecomp::GuestMemory& mem, uint32_t list_addr, uint32_t stall_addr,
                         uint32_t* out_next_pc = nullptr, bool* out_finished = nullptr);

    uint32_t GetLastFbp() const { return fbp_; }
    uint32_t GetLastFbw() const { return fbw_; }
    uint32_t GetLastPsm() const { return psm_; }
    uint64_t GetPrimitivesDrawn() const { return total_prims_drawn_; }

private:
    struct Vertex {
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
        float w = 1.0f;
        float clip_w = 1.0f;
        float u = 0.0f;
        float v = 0.0f;
        float r = 1.0f;
        float g = 1.0f;
        float b = 1.0f;
        float a = 1.0f;
    };

    void ExecuteCommand(psprecomp::GuestMemory& mem, uint8_t op, uint32_t arg,
                        uint32_t& pc, std::vector<uint32_t>& call_stack, bool& stop);
    void DrawPrimitives(psprecomp::GuestMemory& mem, uint32_t prim_type, uint32_t count);
    Vertex DecodeVertex(psprecomp::GuestMemory& mem, uint32_t addr, uint32_t vtype);
    void TransformVertex(Vertex& v, const float pos[3], const float weights[8], uint32_t wc);
    void RasterizePoint(psprecomp::GuestMemory& mem, const Vertex& v);
    void RasterizeLine(psprecomp::GuestMemory& mem, const Vertex& v0, const Vertex& v1);
    void RasterizeSprite(psprecomp::GuestMemory& mem, const Vertex& v0, const Vertex& v1);
    void RasterizeTriangle(psprecomp::GuestMemory& mem, const Vertex& v0, const Vertex& v1, const Vertex& v2);
    void WritePixel(psprecomp::GuestMemory& mem, int32_t x, int32_t y, uint16_t z16,
                    uint8_t r, uint8_t g, uint8_t b, uint8_t a);
    uint32_t ReadFbPixelRgba(const psprecomp::GuestMemory& mem, int32_t x, int32_t y) const;
    void SampleTexture(const psprecomp::GuestMemory& mem, float u, float v,
                       uint8_t& out_r, uint8_t& out_g, uint8_t& out_b, uint8_t& out_a) const;
    void LoadClut(const psprecomp::GuestMemory& mem, uint32_t blocks);
    void TransferCopy(psprecomp::GuestMemory& mem);

    uint32_t base_addr_ = 0;
    uint32_t addr_offset_ = 0;
    uint32_t vaddr_ = 0;
    uint32_t iaddr_ = 0;
    uint32_t vtype_ = 0;
    bool bbox_culled_ = false;

    uint32_t fbp_ = 0x04000000u;
    uint32_t fbw_ = 512u;
    uint32_t zbp_ = 0x04088000u;
    uint32_t zbw_ = 512u;
    uint32_t psm_ = 3u;

    int32_t region_x1_ = 0;
    int32_t region_y1_ = 0;
    int32_t region_x2_ = 479;
    int32_t region_y2_ = 271;
    int32_t scissor_x1_ = 0;
    int32_t scissor_y1_ = 0;
    int32_t scissor_x2_ = 479;
    int32_t scissor_y2_ = 271;

    float vp_xscale_ = 240.0f;
    float vp_yscale_ = -136.0f;
    float vp_zscale_ = 32767.5f;
    float vp_xpos_ = 2048.0f;
    float vp_ypos_ = 2048.0f;
    float vp_zpos_ = 32767.5f;
    float offset_x_ = 1808.0f;
    float offset_y_ = 1912.0f;
    float tex_scale_u_ = 1.0f;
    float tex_scale_v_ = 1.0f;
    float tex_offset_u_ = 0.0f;
    float tex_offset_v_ = 0.0f;

    std::array<float, 16> world_mat_{};
    std::array<float, 16> view_mat_{};
    std::array<float, 16> proj_mat_{};
    std::array<float, 16> tgen_mat_{};
    std::array<std::array<float, 12>, 8> bone_mats_{};
    uint32_t world_idx_ = 0;
    uint32_t view_idx_ = 0;
    uint32_t proj_idx_ = 0;
    uint32_t tgen_idx_ = 0;
    uint32_t bone_idx_ = 0;

    bool cull_enable_ = false;
    bool cull_ccw_ = false;
    bool tex_enable_ = false;
    bool tex_swizzle_ = false;
    bool alpha_blend_enable_ = false;
    bool alpha_test_enable_ = false;
    bool z_test_enable_ = false;
    bool z_write_disable_ = false;
    bool clear_mode_ = false;
    uint32_t clear_flags_ = 0;

    uint32_t z_test_func_ = 4u;  // GE_ZCMP_LESS
    uint32_t alpha_test_func_ = 1u;
    uint8_t alpha_test_ref_ = 0;
    uint8_t alpha_test_mask_ = 0xFFu;
    uint32_t blend_op_ = 0;
    uint32_t blend_src_ = 2;
    uint32_t blend_dst_ = 3;
    uint32_t blend_fix_a_ = 0;
    uint32_t blend_fix_b_ = 0;
    uint32_t mat_color_ = 0xFFFFFFFFu;

    std::array<uint32_t, 8> tbp_{};
    std::array<uint32_t, 8> tbw_{};
    std::array<uint32_t, 8> tw_{};
    std::array<uint32_t, 8> th_{};
    uint32_t tpsm_ = 3u;
    uint32_t tex_func_ = 0u;
    bool tex_func_rgba_ = true;
    bool tex_clamp_u_ = false;
    bool tex_clamp_v_ = false;
    uint32_t tex_env_color_ = 0xFFFFFFFFu;

    uint32_t clut_addr_ = 0;
    uint32_t clut_fmt_ = 3u;
    uint32_t clut_shift_ = 0;
    uint32_t clut_mask_ = 0xFFu;
    uint32_t clut_start_ = 0;
    std::array<uint32_t, 256> clut_{};

    uint32_t trx_src_addr_ = 0;
    uint32_t trx_src_w_ = 0;
    uint32_t trx_dst_addr_ = 0;
    uint32_t trx_dst_w_ = 0;
    uint32_t trx_src_x_ = 0;
    uint32_t trx_src_y_ = 0;
    uint32_t trx_dst_x_ = 0;
    uint32_t trx_dst_y_ = 0;
    uint32_t trx_w_ = 0;
    uint32_t trx_h_ = 0;
    uint32_t trx_bpp_ = 4;

    uint64_t total_prims_drawn_ = 0;
};

}  // namespace t3b
