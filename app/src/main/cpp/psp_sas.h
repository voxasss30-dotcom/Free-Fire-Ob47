#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace psprecomp {
class GuestMemory;
}

namespace t3b {

/**
 * Software PSP sceSasCore 32-voice synthesizer:
 * - Sony VAG ADPCM 16-byte block decoding (28 samples/block + loop flags)
 * - Raw PCM16 voice playback
 * - LFSR noise voice
 * - Pitch resampling (0x1000 = 44100 Hz)
 * - ADSR envelope & stereo left/right mixing
 */
class PspSasCore {
public:
    static constexpr uint32_t kNumVoices = 32u;
    static constexpr int32_t kMaxEnv = 0x40000000;

    PspSasCore();

    void Reset();
    void Init(uint32_t grain, uint32_t max_voices, uint32_t output_mode, uint32_t sample_rate);
    void SetGrain(uint32_t grain);
    uint32_t GetGrain() const { return grain_; }
    void SetOutputMode(uint32_t mode) { output_mode_ = mode; }
    uint32_t GetOutputMode() const { return output_mode_; }

    void SetVoiceVag(uint32_t voice, uint32_t addr, uint32_t size, int32_t loop_mode);
    void SetVoicePcm(uint32_t voice, uint32_t addr, uint32_t size, int32_t loop_pos);
    void SetNoise(uint32_t voice, uint32_t clock);
    void SetPitch(uint32_t voice, uint32_t pitch);
    void SetVolume(uint32_t voice, int32_t left, int32_t right, int32_t eff_left, int32_t eff_right);
    void SetAdsr(uint32_t voice, uint32_t flag, uint32_t a, uint32_t d, uint32_t s, uint32_t r);
    void SetSimpleAdsr(uint32_t voice, uint32_t env1, uint32_t env2);
    void SetSustainLevel(uint32_t voice, int32_t level);
    void SetKeyOn(uint32_t voice);
    void SetKeyOff(uint32_t voice);
    void SetPause(uint32_t voice_bits, bool pause);

    uint32_t GetEndFlag() const;
    uint32_t GetPauseFlag() const;
    int32_t GetEnvelopeHeight(uint32_t voice) const;
    void GetAllEnvelopeHeights(int32_t* out_32) const;

    void Core(psprecomp::GuestMemory& mem, uint32_t out_addr);
    void CoreWithMix(psprecomp::GuestMemory& mem, uint32_t out_addr, int32_t left_vol, int32_t right_vol);

private:
    enum class VoiceKind { None, Vag, Pcm, Noise };
    enum class EnvStage { Off, Attack, Decay, Sustain, Release };

    struct Voice {
        VoiceKind kind = VoiceKind::None;
        bool on = false;
        bool playing = false;
        bool paused = false;
        bool ended = true;

        uint32_t addr = 0;
        uint32_t size = 0;
        uint32_t cur_addr = 0;
        uint32_t loop_addr = 0;
        int32_t loop_pos = -1;
        uint32_t pcm_pos = 0;

        uint32_t pitch = 0x1000u;
        uint32_t phase_fp = 0;  // 20.12 fixed point sample phase
        int32_t vol_left = 0x1000;
        uint32_t noise_clock = 0;
        int32_t vol_right = 0x1000;

        EnvStage env_stage = EnvStage::Off;
        int32_t env_height = 0;
        int32_t sustain_level = kMaxEnv;
        uint32_t attack_rate = 0x7FFFFFFFu;
        uint32_t decay_rate = 0;
        uint32_t sustain_rate = 0;
        uint32_t release_rate = 0x04000000u;

        // VAG block cache (28 decoded samples)
        std::array<int16_t, 28> vag_samples{};
        uint32_t vag_idx = 28;
        int32_t vag_s1 = 0;
        int32_t vag_s2 = 0;
        bool vag_loop_seen = false;
    };

    bool DecodeNextVagBlock(const psprecomp::GuestMemory& mem, Voice& v);
    int16_t NextVoiceSample(const psprecomp::GuestMemory& mem, Voice& v);
    void StepEnvelope(Voice& v);

    uint32_t grain_ = 256u;
    uint32_t max_voices_ = kNumVoices;
    uint32_t output_mode_ = 0u;  // 0 = stereo
    uint32_t noise_lfsr_ = 0x13579BDFu;
    std::array<Voice, kNumVoices> voices_{};
    std::vector<int32_t> mix_l_;
    std::vector<int32_t> mix_r_;
};

}  // namespace t3b
