#include "psp_sas.h"

#include <algorithm>
#include <cmath>

#if PSPRECOMP_HAS_GAME_CODE && HAVE_PSPRECOMP_HEADERS
#include "psprecomp/guest_memory.hpp"

namespace t3b {

namespace {

inline bool IsAddrReadable(uint32_t addr) {
    const uint32_t c = psprecomp::GuestMemory::canonical(addr);
    return (c >= psprecomp::GuestMemory::kPhysicalBase &&
            c < psprecomp::GuestMemory::kPhysicalBase + 32u * 1024u * 1024u) ||
           (c >= psprecomp::GuestMemory::kVramPhysicalBase &&
            c < psprecomp::GuestMemory::kVramPhysicalBase + psprecomp::GuestMemory::kVramSize);
}

inline int16_t ClampS16(int32_t v) {
    return static_cast<int16_t>(std::clamp(v, -32768, 32767));
}

constexpr int32_t kVagCoef[5][2] = {
    {0, 0},
    {60, 0},
    {115, -52},
    {98, -55},
    {122, -60},
};

}  // namespace

PspSasCore::PspSasCore() {
    Reset();
}

void PspSasCore::Reset() {
    grain_ = 256u;
    max_voices_ = kNumVoices;
    output_mode_ = 0u;
    noise_lfsr_ = 0x13579BDFu;
    for (auto& v : voices_) {
        v = Voice{};
    }
}

void PspSasCore::Init(uint32_t grain, uint32_t max_voices, uint32_t output_mode, uint32_t /*sample_rate*/) {
    Reset();
    SetGrain(grain);
    max_voices_ = std::clamp<uint32_t>(max_voices, 1u, kNumVoices);
    output_mode_ = output_mode;
}

void PspSasCore::SetGrain(uint32_t grain) {
    if (grain > 0u && grain <= 2048u) {
        grain_ = grain;
    }
}

void PspSasCore::SetVoiceVag(uint32_t voice, uint32_t addr, uint32_t size, int32_t loop_mode) {
    if (voice >= kNumVoices) return;
    Voice& v = voices_[voice];
    v.kind = (addr && size >= 16u) ? VoiceKind::Vag : VoiceKind::None;
    v.addr = addr ? psprecomp::GuestMemory::canonical(addr) : 0u;
    v.size = size;
    v.cur_addr = v.addr;
    v.loop_addr = (loop_mode != 0) ? v.addr : 0u;
    v.vag_idx = 28u;
    v.vag_s1 = 0;
    v.vag_s2 = 0;
    v.vag_loop_seen = (loop_mode != 0);
    v.phase_fp = 0u;
    v.ended = (v.kind == VoiceKind::None);
}

void PspSasCore::SetVoicePcm(uint32_t voice, uint32_t addr, uint32_t size, int32_t loop_pos) {
    if (voice >= kNumVoices) return;
    Voice& v = voices_[voice];
    v.kind = (addr && size >= 2u) ? VoiceKind::Pcm : VoiceKind::None;
    v.addr = addr ? psprecomp::GuestMemory::canonical(addr) : 0u;
    v.size = size;
    v.loop_pos = loop_pos;
    v.pcm_pos = 0u;
    v.phase_fp = 0u;
    v.ended = (v.kind == VoiceKind::None);
}

void PspSasCore::SetNoise(uint32_t voice, uint32_t clock) {
    if (voice >= kNumVoices) return;
    Voice& v = voices_[voice];
    v.kind = VoiceKind::Noise;
    v.noise_clock = clock & 0x3Fu;
    v.ended = false;
}

void PspSasCore::SetPitch(uint32_t voice, uint32_t pitch) {
    if (voice >= kNumVoices) return;
    voices_[voice].pitch = std::clamp<uint32_t>(pitch, 1u, 0x10000u);
}

void PspSasCore::SetVolume(uint32_t voice, int32_t left, int32_t right, int32_t /*eff_l*/, int32_t /*eff_r*/) {
    if (voice >= kNumVoices) return;
    voices_[voice].vol_left = std::clamp(left, -0x4000, 0x4000);
    voices_[voice].vol_right = std::clamp(right, -0x4000, 0x4000);
}

void PspSasCore::SetAdsr(uint32_t voice, uint32_t flag, uint32_t a, uint32_t d, uint32_t s, uint32_t r) {
    if (voice >= kNumVoices) return;
    Voice& v = voices_[voice];
    if (flag & 1u) v.attack_rate = std::max<uint32_t>(a, 1u);
    if (flag & 2u) v.decay_rate = d;
    if (flag & 4u) v.sustain_rate = s;
    if (flag & 8u) v.release_rate = std::max<uint32_t>(r, 1u);
}

void PspSasCore::SetSimpleAdsr(uint32_t voice, uint32_t env1, uint32_t env2) {
    if (voice >= kNumVoices) return;
    Voice& v = voices_[voice];
    const uint32_t sl = env1 & 0xFu;
    v.sustain_level = static_cast<int32_t>(((sl + 1u) * static_cast<uint32_t>(kMaxEnv)) / 16u);
    const uint32_t dr = (env1 >> 4u) & 0xFu;
    const uint32_t ar = (env1 >> 8u) & 0x7Fu;
    const uint32_t rr = env2 & 0x1Fu;
    v.attack_rate = (ar == 0u) ? 0x7FFFFFFFu : (0x40000000u >> std::min<uint32_t>(ar / 4u, 24u));
    v.decay_rate = (dr == 0xFu) ? 0u : (0x10000000u >> std::min<uint32_t>(dr, 24u));
    v.release_rate = (rr == 0x1Fu) ? 0x00100000u : (0x20000000u >> std::min<uint32_t>(rr, 24u));
}

void PspSasCore::SetSustainLevel(uint32_t voice, int32_t level) {
    if (voice >= kNumVoices) return;
    voices_[voice].sustain_level = std::clamp(level, 0, kMaxEnv);
}

void PspSasCore::SetKeyOn(uint32_t voice) {
    if (voice >= kNumVoices) return;
    Voice& v = voices_[voice];
    v.on = true;
    v.playing = (v.kind != VoiceKind::None);
    v.ended = !v.playing;
    v.cur_addr = v.addr;
    v.pcm_pos = 0u;
    v.vag_idx = 28u;
    v.vag_s1 = 0;
    v.vag_s2 = 0;
    v.phase_fp = 0u;
    v.env_stage = EnvStage::Attack;
    v.env_height = 1;
}

void PspSasCore::SetKeyOff(uint32_t voice) {
    if (voice >= kNumVoices) return;
    Voice& v = voices_[voice];
    v.on = false;
    if (v.playing) {
        v.env_stage = EnvStage::Release;
    }
}

void PspSasCore::SetPause(uint32_t voice_bits, bool pause) {
    for (uint32_t i = 0; i < kNumVoices; ++i) {
        if (voice_bits & (1u << i)) {
            voices_[i].paused = pause;
        }
    }
}

uint32_t PspSasCore::GetEndFlag() const {
    uint32_t mask = 0u;
    for (uint32_t i = 0; i < kNumVoices; ++i) {
        if (voices_[i].ended || !voices_[i].playing) {
            mask |= (1u << i);
        }
    }
    return mask;
}

uint32_t PspSasCore::GetPauseFlag() const {
    uint32_t mask = 0u;
    for (uint32_t i = 0; i < kNumVoices; ++i) {
        if (voices_[i].paused) {
            mask |= (1u << i);
        }
    }
    return mask;
}

int32_t PspSasCore::GetEnvelopeHeight(uint32_t voice) const {
    if (voice >= kNumVoices) return 0;
    return voices_[voice].env_height;
}

void PspSasCore::GetAllEnvelopeHeights(int32_t* out_32) const {
    if (!out_32) return;
    for (uint32_t i = 0; i < kNumVoices; ++i) {
        out_32[i] = voices_[i].env_height;
    }
}

bool PspSasCore::DecodeNextVagBlock(const psprecomp::GuestMemory& mem, Voice& v) {
    if (!v.cur_addr || !IsAddrReadable(v.cur_addr)) return false;
    if (v.size > 0u && v.cur_addr >= v.addr + v.size) {
        if (v.vag_loop_seen && v.loop_addr >= v.addr && v.loop_addr < v.addr + v.size) {
            v.cur_addr = v.loop_addr;
        } else {
            return false;
        }
    }

    const uint8_t predict_shift = mem.aot_load8(v.cur_addr);
    const uint8_t flags = mem.aot_load8(v.cur_addr + 1u);
    const uint32_t shift = predict_shift & 0x0Fu;
    const uint32_t predict = std::min<uint32_t>((predict_shift >> 4u) & 0x0Fu, 4u);

    if (flags == 7u) {
        return false;  // End marker block
    }
    if (flags & 4u) {
        v.loop_addr = v.cur_addr;
        v.vag_loop_seen = true;
    }
    if (flags & 2u) {
        v.vag_loop_seen = true;
    }

    for (uint32_t i = 0; i < 14u; ++i) {
        const uint8_t byte_val = IsAddrReadable(v.cur_addr + 2u + i) ? mem.aot_load8(v.cur_addr + 2u + i) : 0u;
        for (uint32_t nib = 0; nib < 2u; ++nib) {
            const uint32_t raw = (nib == 0u) ? (byte_val & 0x0Fu) : ((byte_val >> 4u) & 0x0Fu);
            int32_t sample = static_cast<int16_t>(raw << 12u) >> static_cast<int32_t>(std::min<uint32_t>(shift, 12u));
            sample += (v.vag_s1 * kVagCoef[predict][0] + v.vag_s2 * kVagCoef[predict][1] + 32) >> 6;
            sample = std::clamp(sample, -32768, 32767);
            v.vag_s2 = v.vag_s1;
            v.vag_s1 = sample;
            v.vag_samples[i * 2u + nib] = static_cast<int16_t>(sample);
        }
    }

    v.cur_addr += 16u;
    if (flags & 1u) {
        if ((flags & 2u) && v.loop_addr != 0u) {
            v.cur_addr = v.loop_addr;
        } else {
            v.cur_addr = v.addr + v.size;  // Terminate after these 28 samples
        }
    }
    v.vag_idx = 0u;
    return true;
}

int16_t PspSasCore::NextVoiceSample(const psprecomp::GuestMemory& mem, Voice& v) {
    if (!v.playing || v.paused) return 0;

    if (v.kind == VoiceKind::Noise) {
        const uint32_t bit = ((noise_lfsr_ >> 0u) ^ (noise_lfsr_ >> 2u) ^
                              (noise_lfsr_ >> 3u) ^ (noise_lfsr_ >> 5u)) & 1u;
        noise_lfsr_ = (noise_lfsr_ >> 1u) | (bit << 15u);
        return static_cast<int16_t>((noise_lfsr_ & 0xFFFFu) - 32768);
    }

    if (v.kind == VoiceKind::Pcm) {
        const uint32_t total_samples = v.size;
        if (total_samples == 0u) {
            v.playing = false;
            v.ended = true;
            return 0;
        }
        v.phase_fp += v.pitch;
        const uint32_t step = v.phase_fp >> 12u;
        v.phase_fp &= 0xFFFu;
        v.pcm_pos += step;
        while (v.pcm_pos >= total_samples) {
            if (v.loop_pos >= 0 && static_cast<uint32_t>(v.loop_pos) < total_samples) {
                v.pcm_pos = static_cast<uint32_t>(v.loop_pos) + (v.pcm_pos - total_samples);
            } else {
                v.playing = false;
                v.ended = true;
                return 0;
            }
        }
        const uint32_t addr = v.addr + v.pcm_pos * 2u;
        return IsAddrReadable(addr) ? static_cast<int16_t>(mem.aot_load16(addr)) : 0;
    }

    if (v.kind == VoiceKind::Vag) {
        if (v.vag_idx >= 28u && !DecodeNextVagBlock(mem, v)) {
            v.playing = false;
            v.ended = true;
            v.env_stage = EnvStage::Off;
            v.env_height = 0;
            return 0;
        }
        const int16_t sample = v.vag_samples[v.vag_idx];
        v.phase_fp += v.pitch;
        const uint32_t step = v.phase_fp >> 12u;
        v.phase_fp &= 0xFFFu;
        v.vag_idx += step;
        while (v.vag_idx >= 28u) {
            const uint32_t carry = v.vag_idx - 28u;
            if (!DecodeNextVagBlock(mem, v)) {
                v.playing = false;
                v.ended = true;
                v.env_stage = EnvStage::Off;
                v.env_height = 0;
                return sample;
            }
            v.vag_idx += carry;
        }
        return sample;
    }

    return 0;
}

void PspSasCore::StepEnvelope(Voice& v) {
    switch (v.env_stage) {
        case EnvStage::Off:
            v.env_height = 0;
            break;
        case EnvStage::Attack: {
            const int64_t next = static_cast<int64_t>(v.env_height) + static_cast<int64_t>(v.attack_rate >> 4u) + 65536LL;
            if (next >= kMaxEnv) {
                v.env_height = kMaxEnv;
                v.env_stage = EnvStage::Decay;
            } else {
                v.env_height = static_cast<int32_t>(next);
            }
            break;
        }
        case EnvStage::Decay: {
            const int64_t step = static_cast<int64_t>(v.decay_rate >> 5u);
            if (step == 0 || v.env_height - step <= v.sustain_level) {
                v.env_height = v.sustain_level;
                v.env_stage = EnvStage::Sustain;
            } else {
                v.env_height -= static_cast<int32_t>(step);
            }
            break;
        }
        case EnvStage::Sustain: {
            if (v.sustain_rate > 0u) {
                const int64_t step = static_cast<int64_t>(v.sustain_rate >> 6u);
                v.env_height = static_cast<int32_t>(std::max<int64_t>(0LL, v.env_height - step));
                if (v.env_height == 0) {
                    v.playing = false;
                    v.ended = true;
                    v.env_stage = EnvStage::Off;
                }
            }
            break;
        }
        case EnvStage::Release: {
            const int64_t step = static_cast<int64_t>(v.release_rate >> 5u) + 4096LL;
            if (v.env_height <= step) {
                v.env_height = 0;
                v.playing = false;
                v.ended = true;
                v.env_stage = EnvStage::Off;
            } else {
                v.env_height -= static_cast<int32_t>(step);
            }
            break;
        }
    }
}

void PspSasCore::Core(psprecomp::GuestMemory& mem, uint32_t out_addr) {
    CoreWithMix(mem, out_addr, 0, 0);
}

void PspSasCore::CoreWithMix(psprecomp::GuestMemory& mem, uint32_t out_addr, int32_t left_vol, int32_t right_vol) {
    if (!out_addr || !IsAddrReadable(out_addr)) return;
    const uint32_t frames = std::clamp<uint32_t>(grain_, 1u, 2048u);
    mix_l_.assign(frames, 0);
    mix_r_.assign(frames, 0);

    for (uint32_t vi = 0; vi < max_voices_; ++vi) {
        Voice& v = voices_[vi];
        if (!v.playing || v.paused) continue;
        for (uint32_t f = 0; f < frames; ++f) {
            const int32_t s = NextVoiceSample(mem, v);
            if (!v.playing) break;
            StepEnvelope(v);
            const int64_t env_q15 = static_cast<int64_t>(v.env_height >> 15u);  // 0..32768
            const int64_t shaped = (static_cast<int64_t>(s) * env_q15) >> 15u;
            mix_l_[f] += static_cast<int32_t>((shaped * v.vol_left) >> 12u);
            mix_r_[f] += static_cast<int32_t>((shaped * v.vol_right) >> 12u);
        }
    }

    const bool mix_in = (left_vol != 0 || right_vol != 0);
    for (uint32_t f = 0; f < frames; ++f) {
        int32_t l = mix_l_[f];
        int32_t r = mix_r_[f];
        const uint32_t da = out_addr + f * 4u;
        if (!IsAddrReadable(da + 3u)) break;
        if (mix_in) {
            const int32_t existing_l = static_cast<int16_t>(mem.aot_load16(da));
            const int32_t existing_r = static_cast<int16_t>(mem.aot_load16(da + 2u));
            l += (existing_l * left_vol) >> 12u;
            r += (existing_r * right_vol) >> 12u;
        }
        mem.aot_store16(da, static_cast<uint16_t>(ClampS16(l)));
        mem.aot_store16(da + 2u, static_cast<uint16_t>(ClampS16(r)));
    }
}

}  // namespace t3b

#else

namespace t3b {
PspSasCore::PspSasCore() { Reset(); }
void PspSasCore::Reset() { grain_ = 256u; max_voices_ = kNumVoices; output_mode_ = 0u; }
void PspSasCore::Init(uint32_t, uint32_t, uint32_t, uint32_t) {}
void PspSasCore::SetGrain(uint32_t grain) { if (grain > 0u && grain <= 2048u) grain_ = grain; }
void PspSasCore::SetVoiceVag(uint32_t, uint32_t, uint32_t, int32_t) {}
void PspSasCore::SetVoicePcm(uint32_t, uint32_t, uint32_t, int32_t) {}
void PspSasCore::SetNoise(uint32_t, uint32_t) {}
void PspSasCore::SetPitch(uint32_t, uint32_t) {}
void PspSasCore::SetVolume(uint32_t, int32_t, int32_t, int32_t, int32_t) {}
void PspSasCore::SetAdsr(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
void PspSasCore::SetSimpleAdsr(uint32_t, uint32_t, uint32_t) {}
void PspSasCore::SetSustainLevel(uint32_t, int32_t) {}
void PspSasCore::SetKeyOn(uint32_t) {}
void PspSasCore::SetKeyOff(uint32_t) {}
void PspSasCore::SetPause(uint32_t, bool) {}
uint32_t PspSasCore::GetEndFlag() const { return 0xFFFFFFFFu; }
uint32_t PspSasCore::GetPauseFlag() const { return 0u; }
int32_t PspSasCore::GetEnvelopeHeight(uint32_t) const { return 0; }
void PspSasCore::GetAllEnvelopeHeights(int32_t* out_32) const {
    if (out_32) std::fill(out_32, out_32 + kNumVoices, 0);
}
void PspSasCore::Core(psprecomp::GuestMemory&, uint32_t) {}
void PspSasCore::CoreWithMix(psprecomp::GuestMemory&, uint32_t, int32_t, int32_t) {}
}  // namespace t3b

#endif
