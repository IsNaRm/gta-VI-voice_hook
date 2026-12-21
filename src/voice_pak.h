#pragma once
#include <stdint.h>

#pragma pack(push, 1)
struct VoiceIdxHeader {
    char magic[4];      // "MGV1"
    uint32_t version;   // 1
    uint32_t count;
    uint32_t reserved[5];
};

struct VoiceIdxEntry {
    uint64_t hash64;
    uint64_t pak_offset;
    uint32_t pak_size;
    uint32_t total_samples;
    uint16_t sample_rate;
    uint16_t preskip;
    uint8_t channels;   // 1 = mono RU voice, 2 = stereo [bgm_sfx, clean_ru]
    uint8_t flags;      // bit 0 = pre-mixed, bit 5 = CS_MORE, bit 6 = CS_SEG, bit 7 = patch pak
    uint16_t pad;       // for CS_SEG: pak_shift_q320 (shift = pad * 320)
};
#pragma pack(pop)

static constexpr uint8_t VOICE_FLAG_PREMIX    = 0x01;
static constexpr uint8_t VOICE_FLAG_CS_MORE   = 0x20;
static constexpr uint8_t VOICE_FLAG_CS_SEG    = 0x40;
static constexpr uint8_t VOICE_FLAG_PATCH_PAK = 0x80;
// Absolute-timeline entry (cutscenes since 2026-12-11): sample_rate holds the entry's start on the channel
// timeline in units of 960 samples (rate is 48000); the hook plays it at (play position - start).
static constexpr uint8_t VOICE_FLAG_ABS       = 0x02;
static constexpr uint8_t VOICE_FLAG_STEREO_WP = 0x04;

// Key of the "next block" link: entry hash_cs_next_64(h) holds the payload of the block after the one keyed h
// (applied d times = d blocks ahead). Lets the hook continue a cutscene channel through blocks it never saw.
static inline uint64_t hash_cs_next_64(uint64_t h) {
    uint64_t x = h ^ 0xD1B54A32D192ED03ULL;
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return x ? x : 1ULL;
}

// Key of the "previous block" link: entry hash_cs_prev_64(h) holds the payload of the block before the one
// keyed h (applied d times = d blocks earlier). Lets the hook immediately play the active block when the
// game's WavePlayer has already preloaded 1..3 blocks ahead.
static inline uint64_t hash_cs_prev_64(uint64_t h) {
    uint64_t x = h ^ 0x517CC1B727220A95ULL;
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return x ? x : 1ULL;
}

static inline uint64_t hash_cutscene_seg_64(uint64_t chunk_hash, uint32_t u54, uint32_t total_dc, uint32_t seg_idx) {
    uint64_t key = ((uint64_t)u54) | ((uint64_t)total_dc << 32);
    uint64_t x = chunk_hash ^ (key * 0x9E3779B97F4A7C15ULL) ^ ((uint64_t)(seg_idx + 1u) * 0xBF58476D1CE4E5B9ULL);
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return x ? x : 1ULL;
}

static inline uint64_t hash_chunk_64(const uint8_t *data, uint32_t len) {
    uint64_t h = 0x9E3779B97F4A7C15ULL ^ (uint64_t)len;
    uint32_t words = len >> 3;
    const uint64_t *p = (const uint64_t *)data;
    for (uint32_t i = 0; i < words; i++) {
        uint64_t k = p[i];
        k *= 0xBF58476D1CE4E5B9ULL;
        k ^= k >> 27;
        k *= 0x94D049BB133111EBULL;
        h ^= k;
        h = (h << 27) | (h >> 37);
        h = h * 5 + 0x52DCE729ULL;
    }
    for (uint32_t b = words << 3; b < len; b++) {
        h ^= (uint64_t)data[b];
        h *= 0xBF58476D1CE4E5B9ULL;
    }
    h ^= h >> 30;
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 27;
    h *= 0x94D049BB133111EBULL;
    h ^= h >> 31;
    return h ? h : 1ULL;
}
