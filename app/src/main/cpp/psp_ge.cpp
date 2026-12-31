#include "psp_ge.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

#if PSPRECOMP_HAS_GAME_CODE && HAVE_PSPRECOMP_HEADERS
#include "psprecomp/guest_memory.hpp"

namespace t3b {

namespace {

inline bool IsAddrValid(uint32_t addr) {
    const uint32_t c = psprecomp::GuestMemory::canonical(addr);
    if (c >= psprecomp::GuestMemory::kPhysicalBase &&
        c < psprecomp::GuestMemory::kPhysicalBase + 32u * 1024u * 1024u) {
        return true;
    }
    if (c >= psprecomp::GuestMemory::kVramPhysicalBase &&
        c < psprecomp::GuestMemory::kVramPhysicalBase + psprecomp::GuestMemory::kVramSize) {
        return true;
    }
    return false;
}

inline float GeFloat24(uint32_t arg) {
    return std::bit_cast<float>((arg & 0x00FFFFFFu) << 8u);
}

inline void SetIdentity4x4(std::array<float, 16>& m) {
    m = {1, 0, 0, 0,
         0, 1, 0, 0,
         0, 0, 1, 0,
         0, 0, 0, 1};
}

inline void StoreMatrix4x3(std::array<float, 16>& m, uint32_t& idx, float val) {
    if (idx < 12u) {
        const uint32_t row = idx / 3u;
        const uint32_t col = idx % 3u;
        m[row * 4u + col] = val;
        idx++;
    }
}

inline void MulMat4Vec4(const std::array<float, 16>& m, const float in[4], float out[4]) {
    // PSP GE uses row-vector * matrix (v' = v * M where rows 0..3 are stored sequentially)
    for (int c = 0; c < 4; ++c) {
        out[c] = in[0] * m[0 * 4 + c] +
                 in[1] * m[1 * 4 + c] +
                 in[2] * m[2 * 4 + c] +
                 in[3] * m[3 * 4 + c];
    }
}

inline uint8_t ClampU8(int32_t v) {
    return static_cast<uint8_t>(std::clamp(v, 0, 255));
}

inline uint32_t Color565ToRgba(uint16_t p) {
    const uint32_t r = ((p & 0x001Fu) * 255u) / 31u;
    const uint32_t g = (((p >> 5u) & 0x003Fu) * 255u) / 63u;
    const uint32_t b = (((p >> 11u) & 0x001Fu) * 255u) / 31u;
    return r | (g << 8u) | (b << 16u) | 0xFF000000u;
}

inline uint32_t Color5551ToRgba(uint16_t p) {
    const uint32_t r = ((p & 0x001Fu) * 255u) / 31u;
    const uint32_t g = (((p >> 5u) & 0x001Fu) * 255u) / 31u;
    const uint32_t b = (((p >> 10u) & 0x001Fu) * 255u) / 31u;
    const uint32_t a = (p & 0x8000u) ? 255u : 0u;
    return r | (g << 8u) | (b << 16u) | (a << 24u);
}

inline uint32_t Color4444ToRgba(uint16_t p) {
    const uint32_t r = (p & 0x000Fu) * 17u;
    const uint32_t g = ((p >> 4u) & 0x000Fu) * 17u;
    const uint32_t b = ((p >> 8u) & 0x000Fu) * 17u;
    const uint32_t a = ((p >> 12u) & 0x000Fu) * 17u;
    return r | (g << 8u) | (b << 16u) | (a << 24u);
}

inline uint16_t RgbaTo565(uint8_t r, uint8_t g, uint8_t b) {
    return static_cast<uint16_t>(((r >> 3u) & 0x1Fu) |
                                 (((g >> 2u) & 0x3Fu) << 5u) |
                                 (((b >> 3u) & 0x1Fu) << 11u));
}

inline uint16_t RgbaTo5551(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return static_cast<uint16_t>(((r >> 3u) & 0x1Fu) |
                                 (((g >> 3u) & 0x1Fu) << 5u) |
                                 (((b >> 3u) & 0x1Fu) << 10u) |
                                 ((a >= 128u) ? 0x8000u : 0u));
}

inline uint16_t RgbaTo4444(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return static_cast<uint16_t>(((r >> 4u) & 0xFu) |
                                 (((g >> 4u) & 0xFu) << 4u) |
                                 (((b >> 4u) & 0xFu) << 8u) |
                                 (((a >> 4u) & 0xFu) << 12u));
}

uint32_t SwizzledOffset(uint32_t x, uint32_t y, uint32_t bpp_bytes, uint32_t tbw) {
    const uint32_t byte_x = x * bpp_bytes;
    const uint32_t row_blocks = std::max<uint32_t>(1u, (tbw * bpp_bytes) / 16u);
    const uint32_t bx = byte_x >> 4u;
    const uint32_t by = y >> 3u;
    const uint32_t tile_off = (by * row_blocks + bx) * 128u;
    return tile_off + ((y & 7u) * 16u) + (byte_x & 15u);
}

uint32_t SwizzledOffsetNibble(uint32_t x, uint32_t y, uint32_t tbw) {
    const uint32_t byte_x = x >> 1u;
    const uint32_t row_blocks = std::max<uint32_t>(1u, (tbw >> 1u) / 16u);
    const uint32_t bx = byte_x >> 4u;
    const uint32_t by = y >> 3u;
    const uint32_t tile_off = (by * row_blocks + bx) * 128u;
    return tile_off + ((y & 7u) * 16u) + (byte_x & 15u);
}

uint32_t VertexSizeBytes(uint32_t vtype, uint32_t& out_align) {
    const uint32_t tt = vtype & 3u;
    const uint32_t ct = (vtype >> 2u) & 7u;
    const uint32_t nt = (vtype >> 5u) & 3u;
    const uint32_t pt = (vtype >> 7u) & 3u;
    const uint32_t wt = (vtype >> 9u) & 3u;
    const uint32_t wc = ((vtype >> 14u) & 7u) + 1u;
    const uint32_t mc = ((vtype >> 18u) & 7u) + 1u;

    static constexpr uint32_t kWeightSizes[4] = {0, 1, 2, 4};
    static constexpr uint32_t kTexSizes[4] = {0, 1, 2, 4};
    static constexpr uint32_t kColorSizes[8] = {0, 0, 0, 0, 2, 2, 2, 4};
    static constexpr uint32_t kNormSizes[4] = {0, 1, 2, 4};
    static constexpr uint32_t kPosSizes[4] = {0, 1, 2, 4};

    uint32_t align = 1u;
    uint32_t off = 0u;
    auto add_field = [&](uint32_t sz, uint32_t count) {
        if (sz == 0u) return;
        align = std::max(align, sz);
        off = (off + sz - 1u) & ~(sz - 1u);
        off += sz * count;
    };

    if (wt) add_field(kWeightSizes[wt], wc);
    if (tt) add_field(kTexSizes[tt], 2u);
    if (ct) {
        const uint32_t cs = kColorSizes[ct];
        if (cs) add_field(cs, 1u);
    }
    if (nt) add_field(kNormSizes[nt], 3u);
    if (pt) add_field(kPosSizes[pt], 3u);

    off = (off + align - 1u) & ~(align - 1u);
    out_align = align;
    return off * mc;
}

}  // namespace

PspGeEngine::PspGeEngine() {
    Reset();
}

void PspGeEngine::Reset() {
    base_addr_ = 0;
    addr_offset_ = 0;
    vaddr_ = 0;
    iaddr_ = 0;
    vtype_ = 0;
    bbox_culled_ = false;
    fbp_ = 0x04000000u;
    fbw_ = 512u;
    zbp_ = 0x04088000u;
    zbw_ = 512u;
    psm_ = 3u;
    region_x1_ = 0; region_y1_ = 0; region_x2_ = 479; region_y2_ = 271;
    scissor_x1_ = 0; scissor_y1_ = 0; scissor_x2_ = 479; scissor_y2_ = 271;
    vp_xscale_ = 240.0f; vp_yscale_ = -136.0f; vp_zscale_ = 32767.5f;
    vp_xpos_ = 2048.0f; vp_ypos_ = 2048.0f; vp_zpos_ = 32767.5f;
    offset_x_ = 1808.0f; offset_y_ = 1912.0f;
    tex_scale_u_ = 1.0f; tex_scale_v_ = 1.0f;
    tex_offset_u_ = 0.0f; tex_offset_v_ = 0.0f;
    SetIdentity4x4(world_mat_);
    SetIdentity4x4(view_mat_);
    SetIdentity4x4(proj_mat_);
    SetIdentity4x4(tgen_mat_);
    for (auto& b : bone_mats_) {
        b = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    }
    world_idx_ = view_idx_ = proj_idx_ = tgen_idx_ = bone_idx_ = 0;
    cull_enable_ = false;
    cull_ccw_ = false;
    tex_enable_ = false;
    tex_swizzle_ = false;
    alpha_blend_enable_ = false;
    alpha_test_enable_ = false;
    z_test_enable_ = false;
    z_write_disable_ = false;
    clear_mode_ = false;
    clear_flags_ = 0;
    z_test_func_ = 4u;
    alpha_test_func_ = 1u;
    alpha_test_ref_ = 0;
    alpha_test_mask_ = 0xFFu;
    blend_op_ = 0;
    blend_src_ = 2;
    blend_dst_ = 3;
    blend_fix_a_ = 0;
    blend_fix_b_ = 0;
    mat_color_ = 0xFFFFFFFFu;
    tbp_.fill(0);
    tbw_.fill(512);
    tw_.fill(64);
    th_.fill(64);
    tpsm_ = 3u;
    tex_func_ = 0u;
    tex_func_rgba_ = true;
    tex_clamp_u_ = false;
    tex_clamp_v_ = false;
    tex_env_color_ = 0xFFFFFFFFu;
    clut_addr_ = 0;
    clut_fmt_ = 3u;
    clut_shift_ = 0;
    clut_mask_ = 0xFFu;
    clut_start_ = 0;
    clut_.fill(0xFFFFFFFFu);
    total_prims_drawn_ = 0;
}

uint32_t PspGeEngine::ExecuteList(psprecomp::GuestMemory& mem, uint32_t list_addr, uint32_t stall_addr,
                                  uint32_t* out_next_pc, bool* out_finished) {
    constexpr uint32_t kMaxOps = 262144u;
    uint32_t pc = psprecomp::GuestMemory::canonical(list_addr) & ~3u;
    const uint32_t stall = stall_addr ? (psprecomp::GuestMemory::canonical(stall_addr) & ~3u) : 0u;
    std::vector<uint32_t> call_stack;
    call_stack.reserve(32);

    uint32_t ops = 0;
    bool stop = false;
    while (ops < kMaxOps && !stop && IsAddrValid(pc) && (pc & 3u) == 0u) {
        if (stall != 0u && pc == stall) break;
        const uint32_t cmd = mem.aot_load32(pc);
        pc += 4u;
        ++ops;
        const uint8_t op = static_cast<uint8_t>((cmd >> 24u) & 0xFFu);
        const uint32_t arg = cmd & 0x00FFFFFFu;
        ExecuteCommand(mem, op, arg, pc, call_stack, stop);
    }
    if (out_next_pc) *out_next_pc = pc;
    if (out_finished) *out_finished = stop;
    return ops;
}

void PspGeEngine::ExecuteCommand(psprecomp::GuestMemory& mem, uint8_t op, uint32_t arg,
                                 uint32_t& pc, std::vector<uint32_t>& call_stack, bool& stop) {
    switch (op) {
        case 0x00: break;  // NOP
        case 0x01: vaddr_ = psprecomp::GuestMemory::canonical(base_addr_ | arg); break;
        case 0x02: iaddr_ = psprecomp::GuestMemory::canonical(base_addr_ | arg); break;
        case 0x04: DrawPrimitives(mem, (arg >> 16u) & 7u, arg & 0xFFFFu); break;
        case 0x07: bbox_culled_ = false; break;
        case 0x08: pc = psprecomp::GuestMemory::canonical((base_addr_ | arg) & ~3u); break;
        case 0x09: if (bbox_culled_) pc = psprecomp::GuestMemory::canonical((base_addr_ | arg) & ~3u); break;
        case 0x0A:
            if (call_stack.size() < 64u) call_stack.push_back(pc);
            pc = psprecomp::GuestMemory::canonical((base_addr_ | arg) & ~3u);
            break;
        case 0x0B:
            if (call_stack.empty()) stop = true;
            else { pc = call_stack.back(); call_stack.pop_back(); }
            break;
        case 0x0C: stop = true; break;
        case 0x0E: break;  // SIGNAL
        case 0x0F: break;  // FINISH
        case 0x10: base_addr_ = (arg << 8u) & 0xFF000000u; break;
        case 0x12: vtype_ = arg; break;
        case 0x13: addr_offset_ = arg << 8u; break;
        case 0x14: base_addr_ = psprecomp::GuestMemory::canonical(pc - 4u); break;
        case 0x15: region_x1_ = static_cast<int32_t>(arg & 0x3FFu); region_y1_ = static_cast<int32_t>((arg >> 10u) & 0x3FFu); break;
        case 0x16: region_x2_ = static_cast<int32_t>(arg & 0x3FFu); region_y2_ = static_cast<int32_t>((arg >> 10u) & 0x3FFu); break;
        case 0x1D: cull_enable_ = (arg & 1u) != 0u; break;
        case 0x1E: tex_enable_ = (arg & 1u) != 0u; break;
        case 0x21: alpha_blend_enable_ = (arg & 1u) != 0u; break;
        case 0x22: alpha_test_enable_ = (arg & 1u) != 0u; break;
        case 0x23: z_test_enable_ = (arg & 1u) != 0u; break;
        case 0x2A: bone_idx_ = arg & 0xFFu; break;
        case 0x2B: {
            const uint32_t m = bone_idx_ / 12u;
            const uint32_t c = bone_idx_ % 12u;
            if (m < 8u) bone_mats_[m][c] = GeFloat24(arg);
            bone_idx_++;
            break;
        }
        case 0x3A: world_idx_ = arg & 0xFu; break;
        case 0x3B: StoreMatrix4x3(world_mat_, world_idx_, GeFloat24(arg)); break;
        case 0x3C: view_idx_ = arg & 0xFu; break;
        case 0x3D: StoreMatrix4x3(view_mat_, view_idx_, GeFloat24(arg)); break;
        case 0x3E: proj_idx_ = arg & 0xFu; break;
        case 0x3F:
            if (proj_idx_ < 16u) proj_mat_[proj_idx_++] = GeFloat24(arg);
            break;
        case 0x40: tgen_idx_ = arg & 0xFu; break;
        case 0x41: StoreMatrix4x3(tgen_mat_, tgen_idx_, GeFloat24(arg)); break;
        case 0x42: vp_xscale_ = GeFloat24(arg); break;
        case 0x43: vp_yscale_ = GeFloat24(arg); break;
        case 0x44: vp_zscale_ = GeFloat24(arg); break;
        case 0x45: vp_xpos_ = GeFloat24(arg); break;
        case 0x46: vp_ypos_ = GeFloat24(arg); break;
        case 0x47: vp_zpos_ = GeFloat24(arg); break;
        case 0x48: tex_scale_u_ = GeFloat24(arg); break;
        case 0x49: tex_scale_v_ = GeFloat24(arg); break;
        case 0x4A: tex_offset_u_ = GeFloat24(arg); break;
        case 0x4B: tex_offset_v_ = GeFloat24(arg); break;
        case 0x4C: offset_x_ = static_cast<float>(arg & 0xFFFFu) / 16.0f; break;
        case 0x4D: offset_y_ = static_cast<float>(arg & 0xFFFFu) / 16.0f; break;
        case 0x56: mat_color_ = (mat_color_ & 0xFF000000u) | (arg & 0x00FFFFFFu); break;
        case 0x58: mat_color_ = (mat_color_ & 0x00FFFFFFu) | ((arg & 0xFFu) << 24u); break;
        case 0x9B: cull_ccw_ = (arg & 1u) != 0u; break;
        case 0x9C: fbp_ = psprecomp::GuestMemory::canonical((fbp_ & 0xFF000000u) | arg); break;
        case 0x9D:
            fbp_ = psprecomp::GuestMemory::canonical((fbp_ & 0x00FFFFFFu) | ((arg & 0xFF0000u) << 8u));
            if (fbp_ < psprecomp::GuestMemory::kVramSize) fbp_ |= psprecomp::GuestMemory::kVramPhysicalBase;
            fbw_ = std::max<uint32_t>(16u, arg & 0xFFFFu);
            break;
        case 0x9E: zbp_ = psprecomp::GuestMemory::canonical((zbp_ & 0xFF000000u) | arg); break;
        case 0x9F:
            zbp_ = psprecomp::GuestMemory::canonical((zbp_ & 0x00FFFFFFu) | ((arg & 0xFF0000u) << 8u));
            if (zbp_ < psprecomp::GuestMemory::kVramSize) zbp_ |= psprecomp::GuestMemory::kVramPhysicalBase;
            zbw_ = std::max<uint32_t>(16u, arg & 0xFFFFu);
            break;
        case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4: case 0xA5: case 0xA6: case 0xA7: {
            const uint32_t lvl = op - 0xA0u;
            tbp_[lvl] = (tbp_[lvl] & 0xFF000000u) | arg;
            break;
        }
        case 0xA8: case 0xA9: case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF: {
            const uint32_t lvl = op - 0xA8u;
            tbp_[lvl] = psprecomp::GuestMemory::canonical((tbp_[lvl] & 0x00FFFFFFu) | ((arg & 0xFF0000u) << 8u));
            if (tbp_[lvl] != 0u && tbp_[lvl] < psprecomp::GuestMemory::kVramSize) {
                tbp_[lvl] |= psprecomp::GuestMemory::kVramPhysicalBase;
            }
            tbw_[lvl] = std::max<uint32_t>(1u, arg & 0xFFFFu);
            break;
        }
        case 0xB0: clut_addr_ = (clut_addr_ & 0xFF000000u) | arg; break;
        case 0xB1:
            clut_addr_ = psprecomp::GuestMemory::canonical((clut_addr_ & 0x00FFFFFFu) | ((arg & 0xFF0000u) << 8u));
            if (clut_addr_ != 0u && clut_addr_ < psprecomp::GuestMemory::kVramSize) {
                clut_addr_ |= psprecomp::GuestMemory::kVramPhysicalBase;
            }
            break;
        case 0xB2: trx_src_addr_ = (trx_src_addr_ & 0xFF000000u) | arg; break;
        case 0xB3:
            trx_src_addr_ = psprecomp::GuestMemory::canonical((trx_src_addr_ & 0x00FFFFFFu) | ((arg & 0xFF0000u) << 8u));
            trx_src_w_ = arg & 0xFFFFu;
            break;
        case 0xB4: trx_dst_addr_ = (trx_dst_addr_ & 0xFF000000u) | arg; break;
        case 0xB5:
            trx_dst_addr_ = psprecomp::GuestMemory::canonical((trx_dst_addr_ & 0x00FFFFFFu) | ((arg & 0xFF0000u) << 8u));
            trx_dst_w_ = arg & 0xFFFFu;
            break;
        case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF: {
            const uint32_t lvl = op - 0xB8u;
            tw_[lvl] = 1u << std::min<uint32_t>(arg & 0xFu, 9u);
            th_[lvl] = 1u << std::min<uint32_t>((arg >> 8u) & 0xFu, 9u);
            break;
        }
        case 0xC2: tex_swizzle_ = (arg & 1u) != 0u; break;
        case 0xC3: tpsm_ = arg & 0xFu; break;
        case 0xC4: LoadClut(mem, arg & 0x3Fu); break;
        case 0xC5:
            clut_fmt_ = arg & 3u;
            clut_shift_ = (arg >> 2u) & 0x1Fu;
            clut_mask_ = (arg >> 8u) & 0xFFu;
            clut_start_ = (arg >> 16u) & 0x1Fu;
            break;
        case 0xC7:
            tex_clamp_u_ = (arg & 1u) != 0u;
            tex_clamp_v_ = ((arg >> 8u) & 1u) != 0u;
            break;
        case 0xC9:
            tex_func_ = arg & 7u;
            tex_func_rgba_ = ((arg >> 8u) & 1u) != 0u;
            break;
        case 0xCA: tex_env_color_ = arg & 0x00FFFFFFu; break;
        case 0xD2: psm_ = arg & 3u; break;
        case 0xD3:
            clear_mode_ = (arg & 1u) != 0u;
            clear_flags_ = (arg >> 8u) & 7u;
            break;
        case 0xD4: scissor_x1_ = static_cast<int32_t>(arg & 0x3FFu); scissor_y1_ = static_cast<int32_t>((arg >> 10u) & 0x3FFu); break;
        case 0xD5: scissor_x2_ = static_cast<int32_t>(arg & 0x3FFu); scissor_y2_ = static_cast<int32_t>((arg >> 10u) & 0x3FFu); break;
        case 0xDB:
            alpha_test_func_ = arg & 7u;
            alpha_test_ref_ = static_cast<uint8_t>((arg >> 8u) & 0xFFu);
            alpha_test_mask_ = static_cast<uint8_t>((arg >> 16u) & 0xFFu);
            break;
        case 0xDE: z_test_func_ = arg & 7u; break;
        case 0xDF:
            blend_src_ = arg & 0xFu;
            blend_dst_ = (arg >> 4u) & 0xFu;
            blend_op_ = (arg >> 8u) & 7u;
            break;
        case 0xE0: blend_fix_a_ = arg & 0x00FFFFFFu; break;
        case 0xE1: blend_fix_b_ = arg & 0x00FFFFFFu; break;
        case 0xE8: z_write_disable_ = (arg & 1u) != 0u; break;
        case 0xEA:
            trx_src_x_ = arg & 0x3FFu;
            trx_src_y_ = (arg >> 10u) & 0x3FFu;
            break;
        case 0xEB:
            trx_dst_x_ = arg & 0x3FFu;
            trx_dst_y_ = (arg >> 10u) & 0x3FFu;
            break;
        case 0xEC:
            trx_w_ = (arg & 0x3FFu) + 1u;
            trx_h_ = ((arg >> 10u) & 0x3FFu) + 1u;
            break;
        case 0xEE:
            trx_bpp_ = (arg & 1u) ? 4u : 2u;
            TransferCopy(mem);
            break;
        default:
            break;
    }
}

void PspGeEngine::LoadClut(const psprecomp::GuestMemory& mem, uint32_t blocks) {
    const uint32_t bytes = blocks * 32u;
    const uint32_t entry_size = (clut_fmt_ == 3u) ? 4u : 2u;
    const uint32_t count = std::min<uint32_t>(256u, bytes / entry_size);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t addr = clut_addr_ + i * entry_size;
        if (!IsAddrValid(addr)) break;
        const uint32_t idx = (clut_start_ * 8u + i) & 0xFFu;
        if (clut_fmt_ == 3u) {
            clut_[idx] = mem.aot_load32(addr);
        } else {
            const uint16_t raw = mem.aot_load16(addr);
            if (clut_fmt_ == 0u) clut_[idx] = Color565ToRgba(raw);
            else if (clut_fmt_ == 1u) clut_[idx] = Color5551ToRgba(raw);
            else clut_[idx] = Color4444ToRgba(raw);
        }
    }
}

void PspGeEngine::TransferCopy(psprecomp::GuestMemory& mem) {
    if (trx_w_ == 0u || trx_h_ == 0u || trx_src_w_ == 0u || trx_dst_w_ == 0u) return;
    uint32_t sbase = trx_src_addr_;
    uint32_t dbase = trx_dst_addr_;
    if (sbase < psprecomp::GuestMemory::kVramSize) sbase |= psprecomp::GuestMemory::kVramPhysicalBase;
    if (dbase < psprecomp::GuestMemory::kVramSize) dbase |= psprecomp::GuestMemory::kVramPhysicalBase;

    for (uint32_t y = 0; y < trx_h_; ++y) {
        const uint32_t src_row = sbase + ((trx_src_y_ + y) * trx_src_w_ + trx_src_x_) * trx_bpp_;
        const uint32_t dst_row = dbase + ((trx_dst_y_ + y) * trx_dst_w_ + trx_dst_x_) * trx_bpp_;
        for (uint32_t x = 0; x < trx_w_; ++x) {
            const uint32_t sa = src_row + x * trx_bpp_;
            const uint32_t da = dst_row + x * trx_bpp_;
            if (!IsAddrValid(sa) || !IsAddrValid(da)) continue;
            if (trx_bpp_ == 4u) mem.aot_store32(da, mem.aot_load32(sa));
            else mem.aot_store16(da, mem.aot_load16(sa));
        }
    }
}

PspGeEngine::Vertex PspGeEngine::DecodeVertex(psprecomp::GuestMemory& mem, uint32_t addr, uint32_t vtype) {
    Vertex out{};
    const uint32_t tt = vtype & 3u;
    const uint32_t ct = (vtype >> 2u) & 7u;
    const uint32_t nt = (vtype >> 5u) & 3u;
    const uint32_t pt = (vtype >> 7u) & 3u;
    const uint32_t wt = (vtype >> 9u) & 3u;
    const uint32_t wc = ((vtype >> 14u) & 7u) + 1u;
    const bool through = ((vtype >> 23u) & 1u) != 0u;

    uint32_t off = 0u;
    auto align_off = [&](uint32_t a) {
        off = (off + a - 1u) & ~(a - 1u);
    };
    auto load_f32 = [&](uint32_t a) -> float {
        return IsAddrValid(a) ? std::bit_cast<float>(mem.aot_load32(a)) : 0.0f;
    };

    float weights[8] = {1, 0, 0, 0, 0, 0, 0, 0};
    if (wt) {
        const uint32_t sz = (wt == 3u) ? 4u : wt;
        align_off(sz);
        for (uint32_t i = 0; i < wc && i < 8u; ++i) {
            const uint32_t a = addr + off;
            if (!IsAddrValid(a)) weights[i] = 0.0f;
            else if (wt == 1u) weights[i] = static_cast<float>(mem.aot_load8(a)) / 128.0f;
            else if (wt == 2u) weights[i] = static_cast<float>(static_cast<int16_t>(mem.aot_load16(a))) / 32768.0f;
            else weights[i] = load_f32(a);
            off += sz;
        }
    }

    if (tt) {
        const uint32_t sz = (tt == 3u) ? 4u : tt;
        align_off(sz);
        float u = 0.0f, v = 0.0f;
        if (IsAddrValid(addr + off + sz)) {
            if (tt == 1u) {
                const float su = static_cast<float>(mem.aot_load8(addr + off));
                const float sv = static_cast<float>(mem.aot_load8(addr + off + 1u));
                u = through ? su : (su / 128.0f);
                v = through ? sv : (sv / 128.0f);
            } else if (tt == 2u) {
                const float su = static_cast<float>(static_cast<int16_t>(mem.aot_load16(addr + off)));
                const float sv = static_cast<float>(static_cast<int16_t>(mem.aot_load16(addr + off + 2u)));
                u = through ? su : (su / 32768.0f);
                v = through ? sv : (sv / 32768.0f);
            } else {
                u = load_f32(addr + off);
                v = load_f32(addr + off + 4u);
            }
        }
        if (through) {
            out.u = u / static_cast<float>(std::max<uint32_t>(1u, tw_[0]));
            out.v = v / static_cast<float>(std::max<uint32_t>(1u, th_[0]));
        } else {
            out.u = u * tex_scale_u_ + tex_offset_u_;
            out.v = v * tex_scale_v_ + tex_offset_v_;
        }
        off += sz * 2u;
    }

    if (ct) {
        uint32_t rgba = 0xFFFFFFFFu;
        if (ct == 4u) {
            align_off(2u);
            if (IsAddrValid(addr + off)) rgba = Color565ToRgba(mem.aot_load16(addr + off));
            off += 2u;
        } else if (ct == 5u) {
            align_off(2u);
            if (IsAddrValid(addr + off)) rgba = Color5551ToRgba(mem.aot_load16(addr + off));
            off += 2u;
        } else if (ct == 6u) {
            align_off(2u);
            if (IsAddrValid(addr + off)) rgba = Color4444ToRgba(mem.aot_load16(addr + off));
            off += 2u;
        } else if (ct == 7u) {
            align_off(4u);
            if (IsAddrValid(addr + off)) rgba = mem.aot_load32(addr + off);
            off += 4u;
        }
        out.r = static_cast<float>(rgba & 0xFFu) / 255.0f;
        out.g = static_cast<float>((rgba >> 8u) & 0xFFu) / 255.0f;
        out.b = static_cast<float>((rgba >> 16u) & 0xFFu) / 255.0f;
        out.a = static_cast<float>((rgba >> 24u) & 0xFFu) / 255.0f;
    } else {
        out.r = static_cast<float>(mat_color_ & 0xFFu) / 255.0f;
        out.g = static_cast<float>((mat_color_ >> 8u) & 0xFFu) / 255.0f;
        out.b = static_cast<float>((mat_color_ >> 16u) & 0xFFu) / 255.0f;
        out.a = static_cast<float>((mat_color_ >> 24u) & 0xFFu) / 255.0f;
    }

    if (nt) {
        const uint32_t sz = (nt == 3u) ? 4u : nt;
        align_off(sz);
        off += sz * 3u;
    }

    float pos[3] = {0.0f, 0.0f, 0.0f};
    if (pt) {
        const uint32_t sz = (pt == 3u) ? 4u : pt;
        align_off(sz);
        for (uint32_t i = 0; i < 3u; ++i) {
            const uint32_t a = addr + off;
            if (IsAddrValid(a)) {
                if (pt == 1u) {
                    const auto v = static_cast<float>(static_cast<int8_t>(mem.aot_load8(a)));
                    pos[i] = through ? v : (v / 128.0f);
                } else if (pt == 2u) {
                    const auto v = static_cast<float>(static_cast<int16_t>(mem.aot_load16(a)));
                    pos[i] = through ? v : (v / 32768.0f);
                } else {
                    pos[i] = load_f32(a);
                }
            }
            off += sz;
        }
    }

    out.x = pos[0];
    out.y = pos[1];
    out.z = pos[2];
    out.w = 1.0f;
    out.clip_w = 1.0f;
    if (!through) {
        TransformVertex(out, pos, weights, wt ? wc : 0u);
    }
    return out;
}

void PspGeEngine::TransformVertex(Vertex& v, const float pos[3], const float weights[8], uint32_t wc) {
    float p_local[4] = {pos[0], pos[1], pos[2], 1.0f};
    if (wc > 0u) {
        float skinned[4] = {0, 0, 0, 0};
        for (uint32_t b = 0; b < wc && b < 8u; ++b) {
            const float w = weights[b];
            if (w == 0.0f) continue;
            const auto& bm = bone_mats_[b];
            skinned[0] += w * (p_local[0] * bm[0] + p_local[1] * bm[3] + p_local[2] * bm[6] + bm[9]);
            skinned[1] += w * (p_local[0] * bm[1] + p_local[1] * bm[4] + p_local[2] * bm[7] + bm[10]);
            skinned[2] += w * (p_local[0] * bm[2] + p_local[1] * bm[5] + p_local[2] * bm[8] + bm[11]);
        }
        p_local[0] = skinned[0];
        p_local[1] = skinned[1];
        p_local[2] = skinned[2];
        p_local[3] = 1.0f;
    }

    float p_world[4], p_view[4], p_clip[4];
    MulMat4Vec4(world_mat_, p_local, p_world);
    MulMat4Vec4(view_mat_, p_world, p_view);
    MulMat4Vec4(proj_mat_, p_view, p_clip);

    v.clip_w = p_clip[3];
    const float safe_w = (p_clip[3] > 1e-4f) ? p_clip[3] : 1e-4f;
    const float inv_w = 1.0f / safe_w;
    const float ndc_x = p_clip[0] * inv_w;
    const float ndc_y = p_clip[1] * inv_w;
    const float ndc_z = p_clip[2] * inv_w;

    v.x = (ndc_x * vp_xscale_ + vp_xpos_) - offset_x_;
    v.y = (ndc_y * vp_yscale_ + vp_ypos_) - offset_y_;
    v.z = std::clamp(ndc_z * vp_zscale_ + vp_zpos_, 0.0f, 65535.0f);
    v.w = inv_w;
}

void PspGeEngine::DrawPrimitives(psprecomp::GuestMemory& mem, uint32_t prim_type, uint32_t count) {
    if (count == 0u || vaddr_ == 0u) return;
    uint32_t align = 1u;
    const uint32_t v_size = VertexSizeBytes(vtype_, align);
    if (v_size == 0u) return;

    const uint32_t it = (vtype_ >> 11u) & 3u;
    const uint32_t capped = std::min<uint32_t>(count, 16384u);

    auto get_vertex = [&](uint32_t idx) -> Vertex {
        uint32_t vidx = idx;
        if (it == 1u && IsAddrValid(iaddr_ + idx)) {
            vidx = mem.aot_load8(iaddr_ + idx);
        } else if (it == 2u && IsAddrValid(iaddr_ + idx * 2u)) {
            vidx = mem.aot_load16(iaddr_ + idx * 2u);
        }
        return DecodeVertex(mem, vaddr_ + vidx * v_size, vtype_);
    };

    switch (prim_type) {
        case 0u:  // POINTS
            for (uint32_t i = 0; i < capped; ++i) {
                RasterizePoint(mem, get_vertex(i));
            }
            break;
        case 1u:  // LINES
            for (uint32_t i = 0; i + 1u < capped; i += 2u) {
                RasterizeLine(mem, get_vertex(i), get_vertex(i + 1u));
            }
            break;
        case 2u:  // LINE_STRIP
            for (uint32_t i = 0; i + 1u < capped; ++i) {
                RasterizeLine(mem, get_vertex(i), get_vertex(i + 1u));
            }
            break;
        case 3u:  // TRIANGLES
            for (uint32_t i = 0; i + 2u < capped; i += 3u) {
                RasterizeTriangle(mem, get_vertex(i), get_vertex(i + 1u), get_vertex(i + 2u));
            }
            break;
        case 4u:  // TRIANGLE_STRIP
            for (uint32_t i = 0; i + 2u < capped; ++i) {
                if ((i & 1u) == 0u) RasterizeTriangle(mem, get_vertex(i), get_vertex(i + 1u), get_vertex(i + 2u));
                else RasterizeTriangle(mem, get_vertex(i + 1u), get_vertex(i), get_vertex(i + 2u));
            }
            break;
        case 5u: {  // TRIANGLE_FAN
            if (capped >= 3u) {
                const Vertex v0 = get_vertex(0u);
                for (uint32_t i = 1u; i + 1u < capped; ++i) {
                    RasterizeTriangle(mem, v0, get_vertex(i), get_vertex(i + 1u));
                }
            }
            break;
        }
        case 6u:  // SPRITES
            for (uint32_t i = 0; i + 1u < capped; i += 2u) {
                RasterizeSprite(mem, get_vertex(i), get_vertex(i + 1u));
            }
            break;
        default:
            break;
    }

    if (it == 1u) iaddr_ += count;
    else if (it == 2u) iaddr_ += count * 2u;
    else vaddr_ += count * v_size;
}

uint32_t PspGeEngine::ReadFbPixelRgba(const psprecomp::GuestMemory& mem, int32_t x, int32_t y) const {
    const uint32_t bpp = (psm_ == 3u) ? 4u : 2u;
    const uint32_t addr = fbp_ + (static_cast<uint32_t>(y) * fbw_ + static_cast<uint32_t>(x)) * bpp;
    if (!IsAddrValid(addr)) return 0xFF000000u;
    if (psm_ == 3u) return mem.aot_load32(addr);
    const uint16_t p = mem.aot_load16(addr);
    if (psm_ == 0u) return Color565ToRgba(p);
    if (psm_ == 1u) return Color5551ToRgba(p);
    return Color4444ToRgba(p);
}

void PspGeEngine::WritePixel(psprecomp::GuestMemory& mem, int32_t x, int32_t y, uint16_t z16,
                             uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    const int32_t sx1 = std::max<int32_t>(0, std::max(region_x1_, scissor_x1_));
    const int32_t sy1 = std::max<int32_t>(0, std::max(region_y1_, scissor_y1_));
    const int32_t sx2 = std::min<int32_t>(static_cast<int32_t>(fbw_) - 1, std::min(region_x2_, scissor_x2_));
    const int32_t sy2 = std::min<int32_t>(511, std::min(region_y2_, scissor_y2_));
    if (x < sx1 || x > sx2 || y < sy1 || y > sy2) return;

    if (clear_mode_) {
        if ((clear_flags_ & 1u) != 0u) {
            const uint32_t bpp = (psm_ == 3u) ? 4u : 2u;
            const uint32_t addr = fbp_ + (static_cast<uint32_t>(y) * fbw_ + static_cast<uint32_t>(x)) * bpp;
            if (IsAddrValid(addr)) {
                if (psm_ == 3u) mem.aot_store32(addr, static_cast<uint32_t>(r) | (g << 8u) | (b << 16u) | (a << 24u));
                else if (psm_ == 0u) mem.aot_store16(addr, RgbaTo565(r, g, b));
                else if (psm_ == 1u) mem.aot_store16(addr, RgbaTo5551(r, g, b, a));
                else mem.aot_store16(addr, RgbaTo4444(r, g, b, a));
            }
        }
        if ((clear_flags_ & 4u) != 0u && zbw_ > 0u) {
            const uint32_t za = zbp_ + (static_cast<uint32_t>(y) * zbw_ + static_cast<uint32_t>(x)) * 2u;
            if (IsAddrValid(za)) mem.aot_store16(za, z16);
        }
        return;
    }

    if (alpha_test_enable_) {
        const uint8_t lhs = a & alpha_test_mask_;
        const uint8_t rhs = alpha_test_ref_ & alpha_test_mask_;
        bool pass = true;
        switch (alpha_test_func_) {
            case 0u: pass = false; break;
            case 1u: pass = true; break;
            case 2u: pass = (lhs == rhs); break;
            case 3u: pass = (lhs != rhs); break;
            case 4u: pass = (lhs < rhs); break;
            case 5u: pass = (lhs <= rhs); break;
            case 6u: pass = (lhs > rhs); break;
            case 7u: pass = (lhs >= rhs); break;
        }
        if (!pass) return;
    }

    const uint32_t za = zbp_ + (static_cast<uint32_t>(y) * zbw_ + static_cast<uint32_t>(x)) * 2u;
    if (z_test_enable_ && IsAddrValid(za)) {
        const uint16_t cur_z = mem.aot_load16(za);
        bool pass = true;
        switch (z_test_func_) {
            case 0u: pass = false; break;
            case 1u: pass = true; break;
            case 2u: pass = (z16 == cur_z); break;
            case 3u: pass = (z16 != cur_z); break;
            case 4u: pass = (z16 < cur_z); break;
            case 5u: pass = (z16 <= cur_z); break;
            case 6u: pass = (z16 > cur_z); break;
            case 7u: pass = (z16 >= cur_z); break;
        }
        if (!pass) return;
    }
    if (!z_write_disable_ && IsAddrValid(za)) {
        mem.aot_store16(za, z16);
    }

    if (alpha_blend_enable_) {
        const uint32_t dst_rgba = ReadFbPixelRgba(mem, x, y);
        const int32_t dr = static_cast<int32_t>(dst_rgba & 0xFFu);
        const int32_t dg = static_cast<int32_t>((dst_rgba >> 8u) & 0xFFu);
        const int32_t db = static_cast<int32_t>((dst_rgba >> 16u) & 0xFFu);
        const int32_t da = static_cast<int32_t>((dst_rgba >> 24u) & 0xFFu);

        auto factor = [&](uint32_t f, int32_t& fr, int32_t& fg, int32_t& fb) {
            switch (f) {
                case 0u: fr = r; fg = g; fb = b; break;             // OTHER_COLOR / SRC
                case 1u: fr = 255 - dr; fg = 255 - dg; fb = 255 - db; break;
                case 2u: fr = fg = fb = a; break;                   // SRC_ALPHA
                case 3u: fr = fg = fb = 255 - a; break;             // ONE_MINUS_SRC_ALPHA
                case 4u: fr = fg = fb = da; break;                  // DST_ALPHA
                case 5u: fr = fg = fb = 255 - da; break;            // ONE_MINUS_DST_ALPHA
                case 10u:
                    fr = static_cast<int32_t>(blend_fix_a_ & 0xFFu);
                    fg = static_cast<int32_t>((blend_fix_a_ >> 8u) & 0xFFu);
                    fb = static_cast<int32_t>((blend_fix_a_ >> 16u) & 0xFFu);
                    break;
                default:
                    fr = fg = fb = 255;
                    break;
            }
        };
        int32_t sr, sg, sb, br, bg, bb;
        factor(blend_src_, sr, sg, sb);
        factor(blend_dst_, br, bg, bb);
        if (blend_src_ == 0u) { sr = dr; sg = dg; sb = db; }
        if (blend_dst_ == 0u) { br = r; bg = g; bb = b; }

        const int32_t tr = (r * sr) / 255;
        const int32_t tg = (g * sg) / 255;
        const int32_t tb = (b * sb) / 255;
        const int32_t qr = (dr * br) / 255;
        const int32_t qg = (dg * bg) / 255;
        const int32_t qb = (db * bb) / 255;

        if (blend_op_ == 1u) {
            r = ClampU8(tr - qr); g = ClampU8(tg - qg); b = ClampU8(tb - qb);
        } else if (blend_op_ == 2u) {
            r = ClampU8(qr - tr); g = ClampU8(qg - tg); b = ClampU8(qb - tb);
        } else {
            r = ClampU8(tr + qr); g = ClampU8(tg + qg); b = ClampU8(tb + qb);
        }
    }

    const uint32_t bpp = (psm_ == 3u) ? 4u : 2u;
    const uint32_t addr = fbp_ + (static_cast<uint32_t>(y) * fbw_ + static_cast<uint32_t>(x)) * bpp;
    if (!IsAddrValid(addr)) return;
    if (psm_ == 3u) mem.aot_store32(addr, static_cast<uint32_t>(r) | (g << 8u) | (b << 16u) | (a << 24u));
    else if (psm_ == 0u) mem.aot_store16(addr, RgbaTo565(r, g, b));
    else if (psm_ == 1u) mem.aot_store16(addr, RgbaTo5551(r, g, b, a));
    else mem.aot_store16(addr, RgbaTo4444(r, g, b, a));
}

void PspGeEngine::SampleTexture(const psprecomp::GuestMemory& mem, float u, float v,
                                uint8_t& out_r, uint8_t& out_g, uint8_t& out_b, uint8_t& out_a) const {
    const uint32_t w = std::max<uint32_t>(1u, tw_[0]);
    const uint32_t h = std::max<uint32_t>(1u, th_[0]);
    if (tex_clamp_u_) u = std::clamp(u, 0.0f, 0.9999f);
    else u = u - std::floor(u);
    if (tex_clamp_v_) v = std::clamp(v, 0.0f, 0.9999f);
    else v = v - std::floor(v);

    const uint32_t tx = std::min<uint32_t>(w - 1u, static_cast<uint32_t>(u * static_cast<float>(w)));
    const uint32_t ty = std::min<uint32_t>(h - 1u, static_cast<uint32_t>(v * static_cast<float>(h)));
    const uint32_t base = tbp_[0];
    const uint32_t stride = std::max<uint32_t>(1u, tbw_[0]);

    uint32_t rgba = 0xFFFFFFFFu;
    if (tpsm_ == 3u) {  // 8888
        const uint32_t off = tex_swizzle_ ? SwizzledOffset(tx, ty, 4u, stride) : (ty * stride + tx) * 4u;
        if (IsAddrValid(base + off)) rgba = mem.aot_load32(base + off);
    } else if (tpsm_ <= 2u) {  // 565 / 5551 / 4444
        const uint32_t off = tex_swizzle_ ? SwizzledOffset(tx, ty, 2u, stride) : (ty * stride + tx) * 2u;
        if (IsAddrValid(base + off)) {
            const uint16_t raw = mem.aot_load16(base + off);
            if (tpsm_ == 0u) rgba = Color565ToRgba(raw);
            else if (tpsm_ == 1u) rgba = Color5551ToRgba(raw);
            else rgba = Color4444ToRgba(raw);
        }
    } else if (tpsm_ == 4u) {  // T4
        const uint32_t off = tex_swizzle_ ? SwizzledOffsetNibble(tx, ty, stride) : ((ty * stride + tx) >> 1u);
        if (IsAddrValid(base + off)) {
            const uint8_t b = mem.aot_load8(base + off);
            const uint32_t raw_idx = ((tx & 1u) ? (b >> 4u) : (b & 0xFu));
            const uint32_t cidx = ((raw_idx >> clut_shift_) & clut_mask_) | (clut_start_ * 8u);
            rgba = clut_[cidx & 0xFFu];
        }
    } else if (tpsm_ == 5u || tpsm_ == 6u || tpsm_ == 7u) {  // T8 / T16 / T32
        uint32_t raw_idx = 0u;
        if (tpsm_ == 5u) {
            const uint32_t off = tex_swizzle_ ? SwizzledOffset(tx, ty, 1u, stride) : (ty * stride + tx);
            if (IsAddrValid(base + off)) raw_idx = mem.aot_load8(base + off);
        } else if (tpsm_ == 6u) {
            const uint32_t off = tex_swizzle_ ? SwizzledOffset(tx, ty, 2u, stride) : (ty * stride + tx) * 2u;
            if (IsAddrValid(base + off)) raw_idx = mem.aot_load16(base + off);
        } else {
            const uint32_t off = tex_swizzle_ ? SwizzledOffset(tx, ty, 4u, stride) : (ty * stride + tx) * 4u;
            if (IsAddrValid(base + off)) raw_idx = mem.aot_load32(base + off);
        }
        const uint32_t cidx = ((raw_idx >> clut_shift_) & clut_mask_) | (clut_start_ * 8u);
        rgba = clut_[cidx & 0xFFu];
    } else if (tpsm_ == 8u || tpsm_ == 9u || tpsm_ == 10u) {  // DXT1 / DXT3 / DXT5
        const uint32_t bx = tx >> 2u;
        const uint32_t by = ty >> 2u;
        const uint32_t bw = std::max<uint32_t>(1u, stride >> 2u);
        const uint32_t block_bytes = (tpsm_ == 8u) ? 8u : 16u;
        const uint32_t baddr = base + (by * bw + bx) * block_bytes;
        if (IsAddrValid(baddr + block_bytes - 1u)) {
            // PSP DXT color block: 4B color indices (2bpp), 2B color0 (565), 2B color1 (565)
            const uint32_t lines = mem.aot_load32(baddr);
            const uint16_t c0 = mem.aot_load16(baddr + 4u);
            const uint16_t c1 = mem.aot_load16(baddr + 6u);
            auto decode565_rgb = [](uint16_t p, uint32_t& rr, uint32_t& gg, uint32_t& bb) {
                rr = ((p >> 11u) & 0x1Fu) * 255u / 31u;
                gg = ((p >> 5u) & 0x3Fu) * 255u / 63u;
                bb = (p & 0x1Fu) * 255u / 31u;
            };
            uint32_t r0, g0, b0, r1, g1, b1;
            decode565_rgb(c0, r0, g0, b0);
            decode565_rgb(c1, r1, g1, b1);
            const uint32_t lx = tx & 3u;
            const uint32_t ly = ty & 3u;
            const uint32_t code = (lines >> ((ly * 4u + lx) * 2u)) & 3u;
            uint32_t cr = r0, cg = g0, cb = b0, ca = 255u;
            if (code == 1u) { cr = r1; cg = g1; cb = b1; }
            else if (code == 2u) {
                if (c0 > c1 || tpsm_ != 8u) {
                    cr = (2u * r0 + r1) / 3u; cg = (2u * g0 + g1) / 3u; cb = (2u * b0 + b1) / 3u;
                } else {
                    cr = (r0 + r1) / 2u; cg = (g0 + g1) / 2u; cb = (b0 + b1) / 2u;
                }
            } else if (code == 3u) {
                if (c0 > c1 || tpsm_ != 8u) {
                    cr = (r0 + 2u * r1) / 3u; cg = (g0 + 2u * g1) / 3u; cb = (b0 + 2u * b1) / 3u;
                } else {
                    cr = cg = cb = 0u; ca = 0u;
                }
            }
            if (tpsm_ == 9u) {  // DXT3 4-bit explicit alpha
                const uint16_t arow = mem.aot_load16(baddr + 8u + ly * 2u);
                ca = ((arow >> (lx * 4u)) & 0xFu) * 17u;
            } else if (tpsm_ == 10u) {  // DXT5 interpolated alpha
                const uint32_t a1 = mem.aot_load32(baddr + 8u);
                const uint32_t a2 = mem.aot_load32(baddr + 12u);
                const uint32_t al0 = (a2 >> 16u) & 0xFFu;
                const uint32_t al1 = (a2 >> 24u) & 0xFFu;
                const uint64_t abits = static_cast<uint64_t>(a1) | (static_cast<uint64_t>(a2 & 0xFFFFu) << 32u);
                const uint32_t acode = static_cast<uint32_t>((abits >> ((ly * 4u + lx) * 3u)) & 7u);
                if (acode == 0u) ca = al0;
                else if (acode == 1u) ca = al1;
                else if (al0 > al1) ca = ((8u - acode) * al0 + (acode - 1u) * al1) / 7u;
                else if (acode == 6u) ca = 0u;
                else if (acode == 7u) ca = 255u;
                else ca = ((6u - acode) * al0 + (acode - 1u) * al1) / 5u;
            }
            rgba = cr | (cg << 8u) | (cb << 16u) | (ca << 24u);
        }
    }

    out_r = static_cast<uint8_t>(rgba & 0xFFu);
    out_g = static_cast<uint8_t>((rgba >> 8u) & 0xFFu);
    out_b = static_cast<uint8_t>((rgba >> 16u) & 0xFFu);
    out_a = static_cast<uint8_t>((rgba >> 24u) & 0xFFu);
}

void PspGeEngine::RasterizePoint(psprecomp::GuestMemory& mem, const Vertex& v) {
    total_prims_drawn_++;
    const uint8_t vr = ClampU8(static_cast<int32_t>(v.r * 255.0f));
    const uint8_t vg = ClampU8(static_cast<int32_t>(v.g * 255.0f));
    const uint8_t vb = ClampU8(static_cast<int32_t>(v.b * 255.0f));
    const uint8_t va = ClampU8(static_cast<int32_t>(v.a * 255.0f));
    WritePixel(mem, static_cast<int32_t>(v.x), static_cast<int32_t>(v.y),
               static_cast<uint16_t>(std::clamp(v.z, 0.0f, 65535.0f)), vr, vg, vb, va);
}

void PspGeEngine::RasterizeLine(psprecomp::GuestMemory& mem, const Vertex& v0, const Vertex& v1) {
    total_prims_drawn_++;
    int32_t x0 = static_cast<int32_t>(std::lround(v0.x));
    int32_t y0 = static_cast<int32_t>(std::lround(v0.y));
    const int32_t x1 = static_cast<int32_t>(std::lround(v1.x));
    const int32_t y1 = static_cast<int32_t>(std::lround(v1.y));
    const int32_t dx = std::abs(x1 - x0);
    const int32_t dy = -std::abs(y1 - y0);
    const int32_t sx = x0 < x1 ? 1 : -1;
    const int32_t sy = y0 < y1 ? 1 : -1;
    int32_t err = dx + dy;
    const uint8_t r = ClampU8(static_cast<int32_t>(v0.r * 255.0f));
    const uint8_t g = ClampU8(static_cast<int32_t>(v0.g * 255.0f));
    const uint8_t b = ClampU8(static_cast<int32_t>(v0.b * 255.0f));
    const uint8_t a = ClampU8(static_cast<int32_t>(v0.a * 255.0f));
    const uint16_t z16 = static_cast<uint16_t>(std::clamp(v0.z, 0.0f, 65535.0f));

    for (int32_t steps = 0; steps < 2048; ++steps) {
        WritePixel(mem, x0, y0, z16, r, g, b, a);
        if (x0 == x1 && y0 == y1) break;
        const int32_t e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void PspGeEngine::RasterizeSprite(psprecomp::GuestMemory& mem, const Vertex& v0, const Vertex& v1) {
    total_prims_drawn_++;
    int32_t x0 = static_cast<int32_t>(std::floor(std::min(v0.x, v1.x)));
    int32_t y0 = static_cast<int32_t>(std::floor(std::min(v0.y, v1.y)));
    int32_t x1 = static_cast<int32_t>(std::ceil(std::max(v0.x, v1.x)));
    int32_t y1 = static_cast<int32_t>(std::ceil(std::max(v0.y, v1.y)));
    if (x1 <= x0 || y1 <= y0) return;

    const int32_t sx1 = std::max<int32_t>(0, std::max(region_x1_, scissor_x1_));
    const int32_t sy1 = std::max<int32_t>(0, std::max(region_y1_, scissor_y1_));
    const int32_t sx2 = std::min<int32_t>(static_cast<int32_t>(fbw_) - 1, std::min(region_x2_, scissor_x2_));
    const int32_t sy2 = std::min<int32_t>(511, std::min(region_y2_, scissor_y2_));

    const int32_t cx0 = std::max(x0, sx1);
    const int32_t cy0 = std::max(y0, sy1);
    const int32_t cx1 = std::min(x1 - 1, sx2);
    const int32_t cy1 = std::min(y1 - 1, sy2);
    if (cx0 > cx1 || cy0 > cy1) return;

    const float inv_dx = 1.0f / static_cast<float>(x1 - x0);
    const float inv_dy = 1.0f / static_cast<float>(y1 - y0);
    const uint16_t z16 = static_cast<uint16_t>(std::clamp(v1.z, 0.0f, 65535.0f));
    const uint8_t cr = ClampU8(static_cast<int32_t>(v1.r * 255.0f));
    const uint8_t cg = ClampU8(static_cast<int32_t>(v1.g * 255.0f));
    const uint8_t cb = ClampU8(static_cast<int32_t>(v1.b * 255.0f));
    const uint8_t ca = ClampU8(static_cast<int32_t>(v1.a * 255.0f));

    const float u_left = (v0.x <= v1.x) ? v0.u : v1.u;
    const float u_right = (v0.x <= v1.x) ? v1.u : v0.u;
    const float v_top = (v0.y <= v1.y) ? v0.v : v1.v;
    const float v_bot = (v0.y <= v1.y) ? v1.v : v0.v;

    for (int32_t y = cy0; y <= cy1; ++y) {
        const float fy = (static_cast<float>(y - y0) + 0.5f) * inv_dy;
        const float v = v_top + (v_bot - v_top) * fy;
        for (int32_t x = cx0; x <= cx1; ++x) {
            uint8_t r = cr, g = cg, b = cb, a = ca;
            if (tex_enable_ && !clear_mode_) {
                const float fx = (static_cast<float>(x - x0) + 0.5f) * inv_dx;
                const float u = u_left + (u_right - u_left) * fx;
                uint8_t tr = 255, tg = 255, tb = 255, ta = 255;
                SampleTexture(mem, u, v, tr, tg, tb, ta);
                if (tex_func_ == 3u) {  // REPLACE
                    r = tr; g = tg; b = tb;
                    a = tex_func_rgba_ ? ta : ca;
                } else {  // MODULATE default
                    r = static_cast<uint8_t>((tr * cr) / 255);
                    g = static_cast<uint8_t>((tg * cg) / 255);
                    b = static_cast<uint8_t>((tb * cb) / 255);
                    a = tex_func_rgba_ ? static_cast<uint8_t>((ta * ca) / 255) : ca;
                }
            }
            WritePixel(mem, x, y, z16, r, g, b, a);
        }
    }
}

void PspGeEngine::RasterizeTriangle(psprecomp::GuestMemory& mem, const Vertex& v0, const Vertex& v1, const Vertex& v2) {
    total_prims_drawn_++;
    const bool through = ((vtype_ >> 23u) & 1u) != 0u;
    if (!through && (v0.clip_w <= 0.0001f || v1.clip_w <= 0.0001f || v2.clip_w <= 0.0001f)) {
        return;
    }
    const float area = (v1.x - v0.x) * (v2.y - v0.y) - (v1.y - v0.y) * (v2.x - v0.x);
    if (std::fabs(area) < 1e-4f) return;

    if (!through && cull_enable_) {
        if (cull_ccw_ && area < 0.0f) return;
        if (!cull_ccw_ && area > 0.0f) return;
    }

    const int32_t sx1 = std::max<int32_t>(0, std::max(region_x1_, scissor_x1_));
    const int32_t sy1 = std::max<int32_t>(0, std::max(region_y1_, scissor_y1_));
    const int32_t sx2 = std::min<int32_t>(static_cast<int32_t>(fbw_) - 1, std::min(region_x2_, scissor_x2_));
    const int32_t sy2 = std::min<int32_t>(511, std::min(region_y2_, scissor_y2_));

    const int32_t min_x = std::max(sx1, static_cast<int32_t>(std::floor(std::min({v0.x, v1.x, v2.x}))));
    const int32_t min_y = std::max(sy1, static_cast<int32_t>(std::floor(std::min({v0.y, v1.y, v2.y}))));
    const int32_t max_x = std::min(sx2, static_cast<int32_t>(std::ceil(std::max({v0.x, v1.x, v2.x}))));
    const int32_t max_y = std::min(sy2, static_cast<int32_t>(std::ceil(std::max({v0.y, v1.y, v2.y}))));
    if (min_x > max_x || min_y > max_y) return;

    const float inv_area = 1.0f / area;
    for (int32_t y = min_y; y <= max_y; ++y) {
        const float py = static_cast<float>(y) + 0.5f;
        for (int32_t x = min_x; x <= max_x; ++x) {
            const float px = static_cast<float>(x) + 0.5f;
            const float w0 = ((v1.x - px) * (v2.y - py) - (v1.y - py) * (v2.x - px)) * inv_area;
            const float w1 = ((v2.x - px) * (v0.y - py) - (v2.y - py) * (v0.x - px)) * inv_area;
            const float w2 = 1.0f - w0 - w1;
            if (w0 < -1e-4f || w1 < -1e-4f || w2 < -1e-4f) continue;

            const float z = w0 * v0.z + w1 * v1.z + w2 * v2.z;
            const uint16_t z16 = static_cast<uint16_t>(std::clamp(z, 0.0f, 65535.0f));
            uint8_t r = ClampU8(static_cast<int32_t>((w0 * v0.r + w1 * v1.r + w2 * v2.r) * 255.0f));
            uint8_t g = ClampU8(static_cast<int32_t>((w0 * v0.g + w1 * v1.g + w2 * v2.g) * 255.0f));
            uint8_t b = ClampU8(static_cast<int32_t>((w0 * v0.b + w1 * v1.b + w2 * v2.b) * 255.0f));
            uint8_t a = ClampU8(static_cast<int32_t>((w0 * v0.a + w1 * v1.a + w2 * v2.a) * 255.0f));

            if (tex_enable_ && !clear_mode_) {
                const float denom = w0 * v0.w + w1 * v1.w + w2 * v2.w;
                const float inv_d = (std::fabs(denom) > 1e-6f) ? (1.0f / denom) : 1.0f;
                const float u = (w0 * v0.u * v0.w + w1 * v1.u * v1.w + w2 * v2.u * v2.w) * inv_d;
                const float v = (w0 * v0.v * v0.w + w1 * v1.v * v1.w + w2 * v2.v * v2.w) * inv_d;
                uint8_t tr = 255, tg = 255, tb = 255, ta = 255;
                SampleTexture(mem, u, v, tr, tg, tb, ta);
                if (tex_func_ == 3u) {
                    r = tr; g = tg; b = tb;
                    a = tex_func_rgba_ ? ta : a;
                } else {
                    r = static_cast<uint8_t>((tr * r) / 255);
                    g = static_cast<uint8_t>((tg * g) / 255);
                    b = static_cast<uint8_t>((tb * b) / 255);
                    a = tex_func_rgba_ ? static_cast<uint8_t>((ta * a) / 255) : a;
                }
            }
            WritePixel(mem, x, y, z16, r, g, b, a);
        }
    }
}

}  // namespace t3b

#else

namespace t3b {
PspGeEngine::PspGeEngine() { Reset(); }
void PspGeEngine::Reset() { total_prims_drawn_ = 0; }
uint32_t PspGeEngine::ExecuteList(psprecomp::GuestMemory&, uint32_t, uint32_t,
                                  uint32_t* out_next_pc, bool* out_finished) {
    if (out_next_pc) *out_next_pc = 0;
    if (out_finished) *out_finished = true;
    return 0;
}
}  // namespace t3b

#endif
