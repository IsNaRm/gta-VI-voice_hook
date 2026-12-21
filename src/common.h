// PC port (darner + Xbox game_scarlett_master.exe v1.0.2.1) of tools/voice_hook (PS5 libSceRandom.sprx).
// Same idea: EN plays from the original AWC, RU is mixed in from voices.pak; two sliders in Audio settings.
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <atomic>
#include <stdint.h>

struct VoiceHookState {
    std::atomic<float> gain_en{0.25f};
    std::atomic<float> gain_ru{1.00f};
    std::atomic<bool> enabled{true};

    uint64_t img_base{0};   // game image base (darner maps the exe as a DLL)
    uint64_t img_size{0};
    uint64_t text_lo{0}, text_hi{0};
    uint64_t orig_wp_vt27{0};

    std::atomic<uint64_t> audio_globals{0};

    uint32_t idx_count{0};
    std::atomic<uint32_t> active_slots{0};
    std::atomic<uint32_t> menu_injected{0};
    std::atomic<uint64_t> matched_streams{0};
    std::atomic<uint64_t> opus_frames_seen{0};
    std::atomic<uint64_t> frames_mixed{0};
    std::atomic<uint64_t> cache_hits{0};
    std::atomic<uint64_t> cache_misses{0};
    std::atomic<uint64_t> underruns{0};
    std::atomic<uint64_t> block_follows{0};

    wchar_t mod_dir[MAX_PATH]{};   // <darner.exe dir>\mgv_voice
};

extern VoiceHookState g_vh;

// RVAs in game_scarlett_master.exe v1.0.2.1 (SizeOfImage 0xB06D000, TimeDateStamp 0x6AF783D4).
// Every one is checked against bytes before use; on mismatch the hook stays off.
namespace rva {
constexpr uint64_t WP_VTABLE        = 0x65f4e20;  // WavePlayer vtable (33 slots), vt[0] GenerateFrame 0x34eb0
constexpr uint64_t WP_VT27_FN       = 0x43a91f0;  // movzx eax, word [rcx+0xaa]; ret
constexpr uint64_t GENERATE_FRAME   = 0x34eb0;
constexpr uint64_t MIXER_POOL_PTR   = 0xa923120;  // qword -> mixer pool: +0 u32 slots, +0x28 float buffers (slot*0x400)
constexpr uint64_t AUDIO_GLOBALS_PTR= 0xa924088;  // qword -> audio globals: +0x1548 mixer tick
constexpr uint64_t AUDIO_PS_HASH_AT = 0x6c32a38;  // u32 0xCBF96B28 (AudioSettings parStructure desc + 0x10)
constexpr uint64_t TEXT_STORE       = 0xab44380;  // global TextMetaDataStore (+0x38 pool_base, +0x40 stride, +0x44 cap, +0x60 bitmap)
constexpr uint64_t TEXT_STORE_VT    = 0x61cf6b0;  // vtable written at *(u64*)(img_base + TEXT_STORE)
constexpr uint64_t TXD_STORE        = 0xab42e88;  // global TxdStore (+0x38 pool_base, +0x40 stride, +0x44 cap, +0x60 bitmap)
constexpr uint64_t TXD_STORE_VT     = 0x61d0050;  // TxdStore vtable (34 slots)
constexpr uint64_t TXD_STORE_GET_FN = 0x2c890;    // vt[13] TxdStore::Get(slot) -> pgDictionary*
// UISliderWidget variants: Init (primary vt[7]), Refresh (primary vt[9]), Commit (secondary vt[1], this = widget+0x60)
constexpr uint64_t SLIDER_INIT[7]   = {0x23a4b80, 0x23a4740, 0x23a4410, 0x23a4090, 0x23a3cf0, 0x23a39c0, 0x23a3550};
constexpr uint64_t SLIDER_REFRESH[7]= {0x23a4d10, 0x23a48e0, 0x23a4590, 0x23a4230, 0x23a3ea0, 0x23a3b40, 0x23a3770};
constexpr uint64_t SLIDER_COMMIT[7] = {0x23a4ad0, 0x23a4690, 0x23a4360, 0x23a3fe0, 0x23a3c40, 0x23a3910, 0x23a3370};
}  // namespace rva

void vh_log(const char *fmt, ...);
void vh_load_config();
void vh_save_config();
bool vh_is_rw(const void *p, size_t n = 8);
bool vh_is_readable(const void *p, size_t n = 8);
bool vh_patch_qword(uint64_t *slot, uint64_t value);
uint64_t vh_qpc_us();

void vh_init_mixer();
uint32_t vh_hook_WavePlayer_vt27(void *wp);
void vh_init_menu_sliders();
void vh_init_loading_hook();
void vh_init_tv_hook();
void vh_install_vfs_hooks();
void vh_init_vfs_patch();
void vh_hook_game_vfs(uint64_t game_base);
