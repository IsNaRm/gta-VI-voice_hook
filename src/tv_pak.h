#pragma once
#include <stdint.h>

#pragma pack(push, 1)
struct TvPakHeader {
    char magic[4];          // "MGVT"
    uint32_t version;       // 1
    uint32_t entry_count;   // sorted by sig_hash64
    uint32_t track_count;   // unique TV programs
    uint32_t reserved[4];
};

struct TvPakEntry {
    uint64_t sig_hash64;
    uint64_t pak_offset;         // 16-byte aligned start of stream payload (<u16 len><opus pkt> + 0x0000)
    uint32_t pak_size;           // byte size of stream payload
    uint32_t total_frames;       // total 48 kHz audio frames
    uint32_t video_frames;       // Bink Frames count
    uint32_t seek_table_offset;  // file offset to uint32_t[seek_count] (byte offset inside payload per 1s = 50 pkts)
    uint16_t seek_count;         // number of 1-second seek entries
    uint16_t preskip;            // Opus pre-skip (312)
    uint8_t channels;            // 4 = [bgm_L, bgm_R, ru_L, ru_R]
    uint8_t target_track_index;  // 0..NumTracks-1
    uint16_t flags;
    uint32_t reserved;
};
#pragma pack(pop)

static inline uint64_t hash_bink_sig_64(
    uint32_t frames,
    uint32_t width,
    uint32_t height,
    uint32_t ntracks,
    uint32_t file_size,
    uint32_t max_frame_size
) {
    uint64_t vals[3] = {
        ((uint64_t)frames) | ((uint64_t)width << 32),
        ((uint64_t)height) | ((uint64_t)ntracks << 32),
        ((uint64_t)file_size) | ((uint64_t)max_frame_size << 32),
    };
    uint64_t h = 0x9E3779B97F4A7C15ULL ^ 24ULL;
    for (int i = 0; i < 3; i++) {
        uint64_t k = vals[i];
        k *= 0xBF58476D1CE4E5B9ULL;
        k ^= k >> 27;
        k *= 0x94D049BB133111EBULL;
        h ^= k;
        h = (h << 27) | (h >> 37);
        h = h * 5 + 0x52DCE729ULL;
    }
    h ^= h >> 30;
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 27;
    h *= 0x94D049BB133111EBULL;
    h ^= h >> 31;
    return h ? h : 1ULL;
}
