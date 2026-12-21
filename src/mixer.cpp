#include "common.h"
#include "perf_diag.h"
#include "voice_pak.h"
#include "opus.h"
#include "opus_multistream.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// ---- Win32 shims for the PS5 code ----
typedef HANDLE vh_fd;
static const vh_fd VH_BAD_FD = INVALID_HANDLE_VALUE;
static long long vh_pread(vh_fd h, void *dst, size_t n, unsigned long long off) {
    OVERLAPPED ov{};
    ov.Offset = (DWORD)off;
    ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD rd = 0;
    if (!ReadFile(h, dst, (DWORD)n, &rd, &ov)) return -1;
    return (long long)rd;
}
static void vh_spin_us(uint32_t us) {
    uint64_t end = vh_qpc_us() + us;
    while (vh_qpc_us() < end) YieldProcessor();
}

static constexpr int MAX_SLOTS = 24;
static constexpr uint32_t RING_CAP = 16384; // ~341 ms @ 48 kHz
static constexpr uint32_t RING_MASK = RING_CAP - 1;
static constexpr uint32_t PAK_WIN_SIZE = 32768;
static constexpr uint32_t NEG_CACHE_SIZE = 16384; // 4096 sets * 4-way
static constexpr float S16_SCALE = 1.0f / 32768.0f;
static size_t g_dec_mem_size = 0;
static constexpr uint32_t RING_CAP_4CH = 16384; // ~341 ms @ 48 kHz
static constexpr uint32_t RING_MASK_4CH = RING_CAP_4CH - 1;
static constexpr int MAX_MS_DECS = 4;
static uint8_t *g_ms_dec_pool[MAX_MS_DECS] = {};
static size_t g_ms_dec_size = 0;
static int g_ms_slot_owner[MAX_MS_DECS] = {-1, -1, -1, -1};
static void *vh_heap_alloc(size_t bytes);

static OpusMSDecoder *acquire_ms_decoder(int slot_idx) {
    if (g_ms_dec_size == 0) {
        int sz = opus_multistream_decoder_get_size(2, 2);
        g_ms_dec_size = ((size_t)sz + 63ULL) & ~63ULL;
    }
    int free_i = -1;
    for (int i = 0; i < MAX_MS_DECS; i++) {
        if (g_ms_slot_owner[i] == slot_idx) { free_i = i; break; }
        if (g_ms_slot_owner[i] < 0 && free_i < 0) free_i = i;
    }
    if (free_i < 0) free_i = slot_idx % MAX_MS_DECS;
    if (!g_ms_dec_pool[free_i]) {
        g_ms_dec_pool[free_i] = (uint8_t *)vh_heap_alloc(g_ms_dec_size);
        if (!g_ms_dec_pool[free_i]) return nullptr;
    }
    g_ms_slot_owner[free_i] = slot_idx;
    static const unsigned char k_map4[4] = {0, 1, 2, 3};
    OpusMSDecoder *ms = (OpusMSDecoder *)g_ms_dec_pool[free_i];
    if (opus_multistream_decoder_init(ms, 48000, 4, 2, 2, k_map4) != OPUS_OK) return nullptr;
    return ms;
}

static void *vh_heap_alloc(size_t bytes) {
    return VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}

struct VoiceSlot {
    std::atomic_flag state_lock = ATOMIC_FLAG_INIT;
    std::atomic<uint32_t> state{0}; // 0=FREE, 1=INIT_PENDING, 2=DECODING, 3=EOF_REACHED
    std::atomic<uint64_t> generation{0};
    std::atomic<uint64_t> wp_ptr{0};
    std::atomic<uint64_t> chunk_ptr{0};
    std::atomic<uint64_t> chunk_head64{0};
    std::atomic<uint32_t> chunk_u34{0};
    std::atomic<uint32_t> last_mixer_tick{0};
    uint32_t slot_u54{0};
    uint32_t wp_total_dc{0};
    std::atomic<uint32_t> last_wp_ac{0};
    uint32_t match_id{0};
    uint32_t blocked_pkt_ns{960};
    bool fast_skipping{false};

    VoiceIdxEntry entry{};
    uint64_t seg_rel_lo{0};
    uint64_t seg_rel_hi{UINT64_MAX};
    uint64_t seg_pak_shift{0};
    // Cutscene block tracking: the WavePlayer exposes the chunk it loaded last, which is usually the NEXT
    // block while the current one is still playing. Remember the blocks seen ahead and switch by position.
    uint64_t blk_h{0};          // chunk hash of the block this slot plays (or the link key that reached it)
    uint64_t pos_base{0};       // play position that maps to sample 0 of the entry (u54, or ABS start)
    struct FutBlk { uint64_t p18, head64, h; uint32_t u34, u54; } fut[3]{};
    uint32_t fut_n{0};
    std::atomic<uint64_t> decoded_samples{0}; // samples produced after preskip
    std::atomic<uint64_t> read_pos{0};        // next sample index to consume (at entry.sample_rate)

    int16_t *ring{nullptr}; // RING_CAP * 2 int16_t
    uint32_t fade_in_left{0};

    // Decoder-thread-owned state
    OpusDecoder *dec{nullptr};
    uint8_t *dec_mem{nullptr};
    uint8_t *pak_buf{nullptr};
    uint32_t file_off{0};
    uint32_t pak_len{0};
    uint32_t pak_pos{0};
    uint64_t skip_left{0};
    uint64_t produced{0};
};

static constexpr uint32_t IDX_BLOCK_ENTRIES = 256; // 256 * 32B = 8192B
struct alignas(64) BloomBlock {
    uint64_t w[8]; // 512 bits (1 CPU cache line)
};
static uint32_t g_bloom_blocks = 0;
static uint32_t g_bloom_block_mask = 0;

static uint64_t *g_idx_dir = nullptr; // first hash64 of each 256-entry block
static uint32_t g_idx_blocks = 0;
static BloomBlock *g_bloom = nullptr;
static vh_fd g_idx_fd = VH_BAD_FD;
static HANDLE g_idx_map = nullptr;
static const VoiceIdxEntry *g_idx_entries = nullptr;
static uint32_t g_idx_count = 0;
static vh_fd g_pak_fd = VH_BAD_FD;
// Supplementary paks: [0] = legacy voices_patch.pak, [n] = voices_patch_%03u.pak (n = 1..MAX_PATCH_PAKS).
// An idx entry with VOICE_FLAG_PATCH_PAK reads from file `pad` (CS_SEG entries use pad as a shift: file 0).
static constexpr uint32_t MAX_PATCH_PAKS = 64;
static vh_fd g_patch_fds[MAX_PATCH_PAKS + 1];

static inline vh_fd pak_fd_for(const VoiceIdxEntry &e) {
    if (!(e.flags & VOICE_FLAG_PATCH_PAK)) return g_pak_fd;
    uint32_t n = (e.flags & VOICE_FLAG_CS_SEG) ? 0u : (uint32_t)e.pad;
    return (n <= MAX_PATCH_PAKS) ? g_patch_fds[n] : VH_BAD_FD;
}

static VoiceSlot g_slots[MAX_SLOTS];
alignas(64) static std::atomic<uint64_t> g_slot_wp[MAX_SLOTS];

static std::atomic<uint64_t> g_neg_sig[NEG_CACHE_SIZE];
static std::atomic<uint32_t> g_last_seen_mixer_tick{0};

static SRWLOCK g_dec_mx = SRWLOCK_INIT;
static CONDITION_VARIABLE g_dec_cv = CONDITION_VARIABLE_INIT;
static std::atomic<bool> g_dec_sleeping{false};

static SRWLOCK g_avail_mx = SRWLOCK_INIT;
static CONDITION_VARIABLE g_avail_cv = CONDITION_VARIABLE_INIT;
static std::atomic<uint32_t> g_avail_waiters{0};

static inline void notify_avail_waiters() {
    if (g_avail_waiters.load(std::memory_order_acquire) > 0) {
        AcquireSRWLockExclusive(&g_avail_mx);
        WakeAllConditionVariable(&g_avail_cv);
        ReleaseSRWLockExclusive(&g_avail_mx);
    }
}

static inline void wake_decoder() {
    if (g_dec_sleeping.load(std::memory_order_seq_cst)) {
        AcquireSRWLockExclusive(&g_dec_mx);
        WakeConditionVariable(&g_dec_cv);
        ReleaseSRWLockExclusive(&g_dec_mx);
    }
}

static inline void bloom_set(uint64_t h) {
    BloomBlock &B = g_bloom[(uint32_t)(h >> 36) & g_bloom_block_mask];
    uint32_t b0 = (uint32_t)(h) & 511u;
    uint32_t b1 = (uint32_t)(h >> 9) & 511u;
    uint32_t b2 = (uint32_t)(h >> 18) & 511u;
    uint32_t b3 = (uint32_t)(h >> 27) & 511u;
    B.w[b0 >> 6] |= 1ULL << (b0 & 63u);
    B.w[b1 >> 6] |= 1ULL << (b1 & 63u);
    B.w[b2 >> 6] |= 1ULL << (b2 & 63u);
    B.w[b3 >> 6] |= 1ULL << (b3 & 63u);
}

static inline bool bloom_may_contain(uint64_t h) {
    if (!g_bloom) return true;
    const BloomBlock &B = g_bloom[(uint32_t)(h >> 36) & g_bloom_block_mask];
    uint32_t b0 = (uint32_t)(h) & 511u;
    uint32_t b1 = (uint32_t)(h >> 9) & 511u;
    uint32_t b2 = (uint32_t)(h >> 18) & 511u;
    uint32_t b3 = (uint32_t)(h >> 27) & 511u;
    return ((B.w[b0 >> 6] >> (b0 & 63u)) &
            (B.w[b1 >> 6] >> (b1 & 63u)) &
            (B.w[b2 >> 6] >> (b2 & 63u)) &
            (B.w[b3 >> 6] >> (b3 & 63u)) & 1ULL) != 0ULL;
}

static bool find_entry(uint64_t h, VoiceIdxEntry &out_entry) {
    if (g_idx_count == 0) return false;
    if (g_bloom && !bloom_may_contain(h)) return false;
#ifdef MGV_PERF_DIAG
    struct IdxTimer {
        uint64_t t0;
        IdxTimer() : t0(vh_qpc_us()) { g_perf.vt27_idx_cnt.fetch_add(1, std::memory_order_relaxed); }
        ~IdxTimer() {
            uint64_t dt = vh_qpc_us() - t0;
            g_perf.vt27_idx_us.fetch_add(dt, std::memory_order_relaxed);
            perf_update_max(g_perf.vt27_max_idx_us, dt);
        }
    } perf_idx_timer;
#endif
    if (g_idx_entries) {
        uint32_t lo = 0, hi = g_idx_count;
        while (lo < hi) {
            uint32_t mid = lo + ((hi - lo) >> 1);
            uint64_t mh = g_idx_entries[mid].hash64;
            if (mh == h) {
                out_entry = g_idx_entries[mid];
                return true;
            }
            if (mh < h) lo = mid + 1;
            else hi = mid;
        }
        return false;
    }
    if (g_idx_fd == VH_BAD_FD || !g_idx_dir || !g_bloom) return false;
    uint32_t lo = 0, hi = g_idx_blocks;
    while (lo + 1 < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (g_idx_dir[mid] <= h) lo = mid;
        else hi = mid;
    }
    if (g_idx_dir[lo] > h) return false;

    VoiceIdxEntry blk[IDX_BLOCK_ENTRIES];
    uint32_t rem = g_idx_count - lo * IDX_BLOCK_ENTRIES;
    uint32_t cnt = (rem < IDX_BLOCK_ENTRIES) ? rem : IDX_BLOCK_ENTRIES;
    unsigned long long off = sizeof(VoiceIdxHeader) + (unsigned long long)lo * IDX_BLOCK_ENTRIES * sizeof(VoiceIdxEntry);
    long long rd = vh_pread(g_idx_fd, blk, cnt * sizeof(VoiceIdxEntry), off);
    if (rd != (long long)(cnt * sizeof(VoiceIdxEntry))) return false;

    uint32_t elo = 0, ehi = cnt;
    while (elo < ehi) {
        uint32_t mid = elo + ((ehi - elo) >> 1);
        uint64_t mh = blk[mid].hash64;
        if (mh == h) {
            out_entry = blk[mid];
            return true;
        }
        if (mh < h) elo = mid + 1;
        else ehi = mid;
    }
    return false;
}

static bool read_exact_fd(vh_fd fd, void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    while (n > 0) {
        DWORD chunk = (DWORD)((n > (1u << 30)) ? (1u << 30) : n), rd = 0;
        if (!ReadFile(fd, p, chunk, &rd, nullptr) || rd == 0) return false;
        p += rd;
        n -= rd;
    }
    return true;
}

static bool load_pak_from_dir(const wchar_t *dir) {
    wchar_t idx_path[MAX_PATH], pak_path[MAX_PATH];
    _snwprintf_s(idx_path, MAX_PATH, _TRUNCATE, L"%s\\voices.idx", dir);
    _snwprintf_s(pak_path, MAX_PATH, _TRUNCATE, L"%s\\voices.pak", dir);
    vh_fd fd = CreateFileW(idx_path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (fd == VH_BAD_FD) {
        vh_log("open voices.idx failed (%lu)", GetLastError());
        return false;
    }
    VoiceIdxHeader hdr{};
    if (!read_exact_fd(fd, &hdr, sizeof(hdr)) || memcmp(hdr.magic, "MGV1", 4) != 0 || hdr.version != 1) {
        vh_log("bad header in voices.idx");
        CloseHandle(fd);
        return false;
    }
    if (hdr.count > 0) {
        static const uint32_t k_bloom_block_tiers[] = {1u << 17, 1u << 16, 1u << 14}; // 8 MB, 4 MB, 1 MB
        for (uint32_t blks : k_bloom_block_tiers) {
            g_bloom = (BloomBlock *)vh_heap_alloc((size_t)blks * sizeof(BloomBlock));
            if (g_bloom) {
                g_bloom_blocks = blks;
                g_bloom_block_mask = blks - 1u;
                break;
            }
        }

        LARGE_INTEGER fsz{};
        if (GetFileSizeEx(fd, &fsz) &&
            (uint64_t)fsz.QuadPart >= sizeof(VoiceIdxHeader) + (uint64_t)hdr.count * sizeof(VoiceIdxEntry)) {
            g_idx_map = CreateFileMappingW(fd, nullptr, PAGE_READONLY, 0, 0, nullptr);
            if (g_idx_map) {
                const uint8_t *view = (const uint8_t *)MapViewOfFile(g_idx_map, FILE_MAP_READ, 0, 0, 0);
                if (view) {
                    g_idx_entries = (const VoiceIdxEntry *)(view + sizeof(VoiceIdxHeader));
                } else {
                    CloseHandle(g_idx_map);
                    g_idx_map = nullptr;
                }
            }
        }

        // Populate in-RAM Bloom filter sequentially via ReadFile (avoids faulting 100 MB mmap into WorkingSet)
        if (g_idx_entries && g_bloom) {
            static constexpr uint32_t SCAN_BATCH = 4096;
            VoiceIdxEntry *scratch = (VoiceIdxEntry *)malloc(SCAN_BATCH * sizeof(VoiceIdxEntry));
            bool bloom_ok = (scratch != nullptr);
            uint32_t done = 0;
            while (bloom_ok && done < hdr.count) {
                uint32_t cnt = (hdr.count - done < SCAN_BATCH) ? (hdr.count - done) : SCAN_BATCH;
                if (!read_exact_fd(fd, scratch, (size_t)cnt * sizeof(VoiceIdxEntry))) {
                    bloom_ok = false;
                    break;
                }
                for (uint32_t k = 0; k < cnt; k++) bloom_set(scratch[k].hash64);
                done += cnt;
            }
            free(scratch);
            if (!bloom_ok) {
                vh_log("WARN: bloom population failed at %u/%u, falling back to direct mmap", done, hdr.count);
                VirtualFree(g_bloom, 0, MEM_RELEASE);
                g_bloom = nullptr;
                g_bloom_blocks = 0;
                g_bloom_block_mask = 0;
            }
        } else if (!g_idx_entries) {
            g_idx_blocks = (hdr.count + IDX_BLOCK_ENTRIES - 1u) / IDX_BLOCK_ENTRIES;
            g_idx_dir = (uint64_t *)vh_heap_alloc((size_t)g_idx_blocks * sizeof(uint64_t));
            VoiceIdxEntry *scratch = (VoiceIdxEntry *)malloc(IDX_BLOCK_ENTRIES * sizeof(VoiceIdxEntry));
            if (!g_bloom || !g_idx_dir || !scratch) {
                vh_log("alloc for bloom/dir failed");
                free(scratch);
                CloseHandle(fd);
                return false;
            }
            for (uint32_t b = 0; b < g_idx_blocks; b++) {
                uint32_t rem = hdr.count - b * IDX_BLOCK_ENTRIES;
                uint32_t cnt = (rem < IDX_BLOCK_ENTRIES) ? rem : IDX_BLOCK_ENTRIES;
                if (!read_exact_fd(fd, scratch, cnt * sizeof(VoiceIdxEntry))) {
                    vh_log("read idx block %u failed", b);
                    free(scratch);
                    CloseHandle(fd);
                    return false;
                }
                g_idx_dir[b] = scratch[0].hash64;
                for (uint32_t k = 0; k < cnt; k++) bloom_set(scratch[k].hash64);
            }
            free(scratch);
        }
    }
    g_idx_fd = fd;
    g_pak_fd = CreateFileW(pak_path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (g_pak_fd == VH_BAD_FD) {
        vh_log("open voices.pak failed (%lu)", GetLastError());
        CloseHandle(g_idx_fd);
        g_idx_fd = VH_BAD_FD;
        return false;
    }
    for (uint32_t n = 0; n <= MAX_PATCH_PAKS; n++) {
        wchar_t patch_pak_path[MAX_PATH];
        if (n == 0) _snwprintf_s(patch_pak_path, MAX_PATH, _TRUNCATE, L"%s\\voices_patch.pak", dir);
        else _snwprintf_s(patch_pak_path, MAX_PATH, _TRUNCATE, L"%s\\voices_patch_%03u.pak", dir, n);
        g_patch_fds[n] = CreateFileW(patch_pak_path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
        if (g_patch_fds[n] != VH_BAD_FD) vh_log("opened supplementary %ls", patch_pak_path);
    }
    g_idx_count = hdr.count;
    g_vh.idx_count = hdr.count;
    vh_log("loaded voices.idx (%u entries, %s, bloom=%uKB) and voices.pak",
           g_idx_count,
           g_idx_entries ? (g_bloom ? "mmap+bloom" : "mmap") : "dir+bloom",
           (unsigned)((size_t)g_bloom_blocks * sizeof(BloomBlock) / 1024ULL));
    return true;
}

static void refill_pak_window(VoiceSlot &s, const VoiceIdxEntry &ent) {
    uint32_t rem = s.pak_len - s.pak_pos;
    if (rem > 0 && s.pak_pos > 0) {
        memmove(s.pak_buf, s.pak_buf + s.pak_pos, rem);
    }
    s.pak_pos = 0;
    s.pak_len = rem;
    uint32_t left_in_file = (s.file_off < ent.pak_size) ? (ent.pak_size - s.file_off) : 0;
    uint32_t to_read = (PAK_WIN_SIZE - rem < left_in_file) ? (PAK_WIN_SIZE - rem) : left_in_file;
    vh_fd fd = pak_fd_for(ent);
    if (to_read > 0 && fd != VH_BAD_FD) {
#ifdef MGV_PERF_DIAG
        uint64_t io_t0 = vh_qpc_us();
#endif
        long long rd = vh_pread(fd, s.pak_buf + rem, to_read, ent.pak_offset + s.file_off);
#ifdef MGV_PERF_DIAG
        uint64_t io_dt = vh_qpc_us() - io_t0;
        g_perf.dec_io_cnt.fetch_add(1, std::memory_order_relaxed);
        if (rd > 0) g_perf.dec_io_bytes.fetch_add((uint64_t)rd, std::memory_order_relaxed);
        g_perf.dec_io_us.fetch_add(io_dt, std::memory_order_relaxed);
        perf_update_max(g_perf.dec_max_io_us, io_dt);
#endif
        if (rd > 0) {
            s.file_off += (uint32_t)rd;
            s.pak_len += (uint32_t)rd;
        }
    }
}

struct SpinLockGuard {
    std::atomic_flag &flag;
    explicit SpinLockGuard(std::atomic_flag &f) : flag(f) {
        while (flag.test_and_set(std::memory_order_acquire)) {
            YieldProcessor();
        }
    }
    ~SpinLockGuard() {
        flag.clear(std::memory_order_release);
    }
};

static inline void slot_set_state_if_gen(VoiceSlot &s, uint64_t gen, uint32_t new_state) {
    SpinLockGuard g(s.state_lock);
    if (s.generation.load(std::memory_order_acquire) == gen) {
        s.state.store(new_state, std::memory_order_release);
    }
    if (new_state == 3) notify_avail_waiters();
}

static inline bool slot_publish_decoded_if_gen(VoiceSlot &s, uint64_t gen, uint64_t produced) {
    SpinLockGuard g(s.state_lock);
    if (s.generation.load(std::memory_order_acquire) != gen) return false;
    s.decoded_samples.store(produced, std::memory_order_release);
    notify_avail_waiters();
    return true;
}

static DWORD WINAPI decoder_thread_fn(LPVOID) {
#ifdef MGV_PERF_DIAG
    perf_register_self_thread(g_perf.h_dec_thread);
#endif
    opus_int16 *pcm_tmp = (opus_int16 *)vh_heap_alloc(5760 * 4 * sizeof(opus_int16));
    if (!pcm_tmp) {
        vh_log("ERROR: vh_heap_alloc(pcm_tmp) failed");
        return 0;
    }
    while (true) {
        static bool logged_3000 = false;
        if (!logged_3000 && g_vh.opus_frames_seen.load(std::memory_order_relaxed) >= 3000) {
            logged_3000 = true;
            vh_log("[MIX 3000f] matched=%llu mixed=%llu underruns=%llu active=%u",
                   (unsigned long long)g_vh.matched_streams.load(std::memory_order_relaxed),
                   (unsigned long long)g_vh.frames_mixed.load(std::memory_order_relaxed),
                   (unsigned long long)g_vh.underruns.load(std::memory_order_relaxed),
                   (unsigned)g_vh.active_slots.load(std::memory_order_relaxed));
        }
        bool did_work = false;
        uint32_t active_cnt = 0;
        uint32_t cur_tick = g_last_seen_mixer_tick.load(std::memory_order_relaxed);
        static uint32_t last_mix_log_tick = 0;
        if (cur_tick != 0 && (uint32_t)(cur_tick - last_mix_log_tick) >= 1875u) {
            last_mix_log_tick = cur_tick;
            vh_log("[MIX t=%u] matched=%llu mixed=%llu misses=%llu underruns=%llu blk_follow=%llu gain=(%.2f,%.2f)",
                   cur_tick,
                   (unsigned long long)g_vh.matched_streams.load(std::memory_order_relaxed),
                   (unsigned long long)g_vh.frames_mixed.load(std::memory_order_relaxed),
                   (unsigned long long)g_vh.cache_misses.load(std::memory_order_relaxed),
                   (unsigned long long)g_vh.underruns.load(std::memory_order_relaxed),
                   (unsigned long long)g_vh.block_follows.load(std::memory_order_relaxed),
                   (double)g_vh.gain_en.load(std::memory_order_relaxed),
                   (double)g_vh.gain_ru.load(std::memory_order_relaxed));
        }

        uint32_t urgent_mask = 0;
        for (int i = 0; i < MAX_SLOTS; i++) {
            uint32_t st_q = g_slots[i].state.load(std::memory_order_relaxed);
            if (st_q == 1) {
                urgent_mask |= (1u << i);
            } else if (st_q == 2) {
                uint64_t dec_s = g_slots[i].decoded_samples.load(std::memory_order_relaxed);
                uint64_t rd_s = g_slots[i].read_pos.load(std::memory_order_relaxed);
                if (dec_s < rd_s + 2400ULL) urgent_mask |= (1u << i);
            }
        }

        for (int pass = 0; pass < 2; pass++) {
            if (pass == 0 && urgent_mask == 0) continue;
            for (int i = 0; i < MAX_SLOTS; i++) {
                bool is_urgent_slot = ((urgent_mask & (1u << i)) != 0);
                if (pass == 0 && !is_urgent_slot) continue;
                if (pass == 1 && is_urgent_slot) continue;

                VoiceSlot &s = g_slots[i];
                uint32_t st = s.state.load(std::memory_order_acquire);
                if (st == 0) continue;

                if (cur_tick != 0 && (st == 2 || st == 3)) {
                    uint32_t age = (uint32_t)(cur_tick - s.last_mixer_tick.load(std::memory_order_relaxed));
                    if (age > 5625u) {
                        SpinLockGuard g(s.state_lock);
                        uint32_t st2 = s.state.load(std::memory_order_acquire);
                        uint32_t age2 = (uint32_t)(cur_tick - s.last_mixer_tick.load(std::memory_order_relaxed));
                        if ((st2 == 2 || st2 == 3) && age2 > 5625u) {
                            s.generation.fetch_add(1, std::memory_order_acq_rel);
                            s.state.store(0, std::memory_order_release);
                            s.wp_ptr.store(0, std::memory_order_relaxed);
                            g_slot_wp[i].store(0, std::memory_order_relaxed);
                            s.chunk_ptr.store(0, std::memory_order_relaxed);
                            continue;
                        }
                    }
                }

                if (st == 1 || (st == 2 && (cur_tick == 0 || (uint32_t)(cur_tick - s.last_mixer_tick.load(std::memory_order_relaxed)) <= 32u))) active_cnt++;
                if (st != 1 && st != 2) continue;

                uint64_t gen = 0;
                VoiceIdxEntry ent{};
                {
                    SpinLockGuard g(s.state_lock);
                    st = s.state.load(std::memory_order_acquire);
                    if (st != 1 && st != 2) continue;
                    gen = s.generation.load(std::memory_order_acquire);
                    ent = s.entry;
                }

                if (st == 1) {
                    s.pak_pos = 0;
                    s.pak_len = 0;
                    s.file_off = 0;
                    s.blocked_pkt_ns = 960;
                    refill_pak_window(s, ent);
                    if (s.pak_len <= 2 || s.generation.load(std::memory_order_acquire) != gen) {
                        slot_set_state_if_gen(s, gen, 3);
                        continue;
                    }
                    int sr = 48000;
                    int ch = (ent.channels == 4) ? 4 : ((ent.channels == 2) ? 2 : 1);
                    if (ch == 4) {
                        OpusMSDecoder *ms = acquire_ms_decoder(i);
                        if (!ms) {
                            slot_set_state_if_gen(s, gen, 3);
                            continue;
                        }
                        s.dec = (OpusDecoder *)ms;
                    } else {
                        if (opus_decoder_get_size(ch) > (int)g_dec_mem_size) {
                            vh_log("ERROR: opus_decoder_get_size(%d)=%d > g_dec_mem_size=%zu",
                                   ch, opus_decoder_get_size(ch), g_dec_mem_size);
                            slot_set_state_if_gen(s, gen, 3);
                            continue;
                        }
                        s.dec = (OpusDecoder *)s.dec_mem;
                        int err = opus_decoder_init(s.dec, sr, ch);
                        if (err != OPUS_OK) {
                            vh_log("ERROR: opus_decoder_init(sr=%d, ch=%d) failed err=%d", sr, ch, err);
                            s.dec = nullptr;
                            slot_set_state_if_gen(s, gen, 3);
                            continue;
                        }
                    }
                    s.skip_left = ent.preskip;
                    s.produced = 0;
                    s.fast_skipping = false;
                    if (s.generation.load(std::memory_order_acquire) != gen) continue;
                    slot_set_state_if_gen(s, gen, 2);
                    did_work = true;
                }

                // st == 2 (DECODING): keep per-slot batch bounded so fast-skips never starve newly matched speech
                int ch = (ent.channels == 4) ? 4 : ((ent.channels == 2) ? 2 : 1);
                uint32_t eff_ring_cap = (ch == 4) ? RING_CAP_4CH : RING_CAP;
                int turn_pkts = 0;
                int skip_pkts = 0;
                bool others_urgent = ((urgent_mask & ~(1u << i)) != 0);
                int turn_limit = others_urgent ? 8 : 32;
                int skip_limit = others_urgent ? 128 : 512;
                while (turn_pkts < turn_limit) {
                    if (s.generation.load(std::memory_order_acquire) != gen) break;

                    if (s.pak_pos + 2 > s.pak_len && s.file_off < ent.pak_size) {
                        refill_pak_window(s, ent);
                    }
                    if (s.pak_pos + 2 > s.pak_len) {
                        slot_set_state_if_gen(s, gen, 3);
                        break;
                    }
                    uint16_t plen = (uint16_t)(s.pak_buf[s.pak_pos] | (s.pak_buf[s.pak_pos + 1] << 8));
                    if (plen == 0 || plen > PAK_WIN_SIZE - 2) {
                        if (plen > PAK_WIN_SIZE - 2) {
                            static std::atomic<uint32_t> dec_errs{0};
                            if (dec_errs.fetch_add(1, std::memory_order_relaxed) < 20) {
                                vh_log("DEC_ERR plen=%u > max=%u pak_off=%llu", (unsigned)plen, (unsigned)(PAK_WIN_SIZE - 2), (unsigned long long)ent.pak_offset);
                            }
                        }
                        slot_set_state_if_gen(s, gen, 3);
                        break;
                    }
                    if (s.pak_pos + 2 + plen > s.pak_len && s.file_off < ent.pak_size) {
                        refill_pak_window(s, ent);
                    }
                    if (s.pak_pos + 2 + plen > s.pak_len) {
                        slot_set_state_if_gen(s, gen, 3);
                        break;
                    }

                    int pkt_ns = opus_packet_get_nb_samples(s.pak_buf + s.pak_pos + 2, plen, 48000);
                    if (pkt_ns <= 0 || pkt_ns > 5760) {
                        s.pak_pos += 2 + plen;
                        continue;
                    }

                    // Fast-seek over large virtualized/mid-stream gaps, leaving 4 packets (3840 samples) of pre-roll
                    uint64_t rpos = s.read_pos.load(std::memory_order_acquire);
                    if (s.skip_left == 0 && s.produced + (uint64_t)pkt_ns + 3840ULL <= rpos) {
                        s.pak_pos += 2 + plen;
                        s.produced += (uint64_t)pkt_ns;
                        s.fast_skipping = true;
                        did_work = true;
#ifdef MGV_PERF_DIAG
                        g_perf.dec_skip_pkts.fetch_add(1, std::memory_order_relaxed);
#endif
                        if (++skip_pkts >= skip_limit) break;
                        continue;
                    }
                    if (s.fast_skipping) {
                        if (ch == 4) {
                            static const unsigned char k_map4[4] = {0, 1, 2, 3};
                            opus_multistream_decoder_init((OpusMSDecoder *)s.dec, 48000, 4, 2, 2, k_map4);
                        } else {
                            opus_decoder_init(s.dec, 48000, ch);
                        }
                        s.fast_skipping = false;
                    }

                    // Guard ring buffer BEFORE decoding so unread samples at rpos are never overwritten
                    bool catching_up = (s.produced < rpos);
                    if (!catching_up && (s.produced - rpos + (uint64_t)pkt_ns + 512ULL > eff_ring_cap)) {
                        s.blocked_pkt_ns = (uint32_t)pkt_ns;
                        break;
                    }
                    s.blocked_pkt_ns = 960;

                    int ns = (ch == 4)
                        ? opus_multistream_decode((OpusMSDecoder *)s.dec, s.pak_buf + s.pak_pos + 2, plen, pcm_tmp, 5760, 0)
                        : opus_decode(s.dec, s.pak_buf + s.pak_pos + 2, plen, pcm_tmp, 5760, 0);
                    s.pak_pos += 2 + plen;
                    if (ns <= 0) continue;

                    int start = 0;
                    if (s.skip_left > 0) {
                        if ((uint64_t)ns <= s.skip_left) {
                            s.skip_left -= (uint64_t)ns;
                            continue;
                        }
                        start = (int)s.skip_left;
                        s.skip_left = 0;
                    }

                    uint64_t avail_ns = (uint64_t)(ns - start);
                    if (s.produced + avail_ns <= rpos) {
                        s.produced += avail_ns;
                        if (!slot_publish_decoded_if_gen(s, gen, s.produced)) break;
                        did_work = true;
                        continue;
                    }

                    for (int k = start; k < ns; k++) {
                        if (ch == 4) {
                            uint32_t wi = (uint32_t)(s.produced & RING_MASK_4CH);
                            s.ring[wi * 4 + 0] = pcm_tmp[k * 4 + 0];
                            s.ring[wi * 4 + 1] = pcm_tmp[k * 4 + 1];
                            s.ring[wi * 4 + 2] = pcm_tmp[k * 4 + 2];
                            s.ring[wi * 4 + 3] = pcm_tmp[k * 4 + 3];
                        } else {
                            uint32_t wi = (uint32_t)(s.produced & RING_MASK);
                            if (ch == 2) {
                                s.ring[wi * 2] = pcm_tmp[k * 2];
                                s.ring[wi * 2 + 1] = pcm_tmp[k * 2 + 1];
                            } else {
                                s.ring[wi * 2] = pcm_tmp[k];
                            }
                        }
                        s.produced++;
                    }
                    if (!slot_publish_decoded_if_gen(s, gen, s.produced)) break;
                    turn_pkts++;
                    did_work = true;
#ifdef MGV_PERF_DIAG
                    g_perf.dec_pkts.fetch_add(1, std::memory_order_relaxed);
#endif
                    if (is_urgent_slot && s.produced >= rpos + 2880ULL && others_urgent) break;
                }
            }
        }
        g_vh.active_slots.store(active_cnt, std::memory_order_relaxed);
        if (!did_work) {
            AcquireSRWLockExclusive(&g_dec_mx);
            g_dec_sleeping.store(true, std::memory_order_seq_cst);
            bool more = false;
            bool any_nonfree = false;
            for (int i = 0; i < MAX_SLOTS; i++) {
                uint32_t st = g_slots[i].state.load(std::memory_order_acquire);
                if (st != 0) any_nonfree = true;
                if (st == 1) {
                    more = true;
                    break;
                }
                if (st == 2) {
                    uint64_t rpos = g_slots[i].read_pos.load(std::memory_order_acquire);
                    uint32_t rcap = (g_slots[i].entry.channels == 4) ? RING_CAP_4CH : RING_CAP;
                    uint32_t low_wm = (rcap >> 1) + (rcap >> 2);
                    if (g_slots[i].produced < rpos || (g_slots[i].produced - rpos <= low_wm)) {
                        more = true;
                        break;
                    }
                }
            }
            if (!more) {
                DWORD wait_ms = (active_cnt > 0) ? 50u : (any_nonfree ? 1000u : INFINITE);
                SleepConditionVariableSRW(&g_dec_cv, &g_dec_mx, wait_ms, 0);
#ifdef MGV_PERF_DIAG
                g_perf.dec_wakeups.fetch_add(1, std::memory_order_relaxed);
#endif
            }
            g_dec_sleeping.store(false, std::memory_order_release);
            ReleaseSRWLockExclusive(&g_dec_mx);
        }
    }
    return 0;
}

void vh_init_mixer() {
    int sz1 = opus_decoder_get_size(1);
    int sz2 = opus_decoder_get_size(2);
    g_dec_mem_size = ((size_t)(sz2 > sz1 ? sz2 : sz1) + 63ULL) & ~63ULL;
    size_t ring_bytes = (size_t)RING_CAP_4CH * 4 * sizeof(int16_t);
    size_t per_slot = ring_bytes + (size_t)PAK_WIN_SIZE + g_dec_mem_size;
    size_t arena_bytes = (size_t)MAX_SLOTS * per_slot;

    uint8_t *arena = (uint8_t *)vh_heap_alloc(arena_bytes);
    vh_log("opus_decoder_get_size: 1ch=%d 2ch=%d -> dec_mem=%zu arena=%zu (%s)",
           sz1, sz2, g_dec_mem_size, arena_bytes, arena ? "ok" : "FAILED");
    if (!arena) return;

    for (int i = 0; i < MAX_SLOTS; i++) {
        uint8_t *base = arena + (size_t)i * per_slot;
        g_slots[i].ring = (int16_t *)base;
        g_slots[i].pak_buf = base + ring_bytes;
        g_slots[i].dec_mem = base + ring_bytes + PAK_WIN_SIZE;
    }
    load_pak_from_dir(g_vh.mod_dir);
    HANDLE th = CreateThread(nullptr, 384 * 1024, decoder_thread_fn, nullptr, 0, nullptr);
    if (th) {
        SetThreadPriority(th, THREAD_PRIORITY_ABOVE_NORMAL);
        CloseHandle(th);
    }
}

static inline float clamp_audio(float x) {
    if (!(x >= -1.15f && x <= 1.15f)) {
        if (x > 1.15f) return 1.15f;
        if (x < -1.15f) return -1.15f;
        return 0.0f;
    }
    return x;
}

static std::atomic_flag g_slot_alloc_lock = ATOMIC_FLAG_INIT;

struct WpTrack {
    uint64_t wp{0};
    uint32_t last_ac{0};
    float last_frac{0.0f};
    uint32_t last_tick{0};
};
static constexpr uint32_t WP_TRACK_SETS = 512; // 512 * 4-way = 2048 entries
static constexpr uint32_t WP_LOCK_SHARDS = 64;
struct alignas(64) PaddedSpinLock {
    std::atomic_flag flag = ATOMIC_FLAG_INIT;
};
static WpTrack g_wp_track[WP_TRACK_SETS][4];
static PaddedSpinLock g_wp_locks[WP_LOCK_SHARDS];

struct ChunkHashMemo {
    uintptr_t ptr;
    uint32_t len;
    uint64_t s0;
    uint64_t s1;
    uint64_t s2;
    uint64_t h;
};

static inline uint64_t hash_chunk_64_cached(const uint8_t *p18, uint32_t u34) {
    if (u34 >= 4096u) {
        static thread_local ChunkHashMemo tls_memo[32] = {};
        uintptr_t p = (uintptr_t)p18;
        uint64_t s0 = *(const uint64_t *)p18;
        uint64_t s1 = *(const uint64_t *)(p18 + (u34 >> 1));
        uint64_t s2 = *(const uint64_t *)(p18 + u34 - 8u);
        uint32_t idx = (uint32_t)(((p >> 12) ^ (s0 >> 32) ^ u34) & 31u);
        ChunkHashMemo &m = tls_memo[idx];
        if (m.ptr == p && m.len == u34 && m.s0 == s0 && m.s1 == s1 && m.s2 == s2 && m.h != 0ULL) {
            return m.h;
        }
#ifdef MGV_PERF_DIAG
        uint64_t h_t0 = vh_qpc_us();
#endif
        uint64_t h = hash_chunk_64(p18, u34);
#ifdef MGV_PERF_DIAG
        uint64_t h_dt = vh_qpc_us() - h_t0;
        g_perf.vt27_hash_cnt.fetch_add(1, std::memory_order_relaxed);
        g_perf.vt27_hash_bytes.fetch_add(u34, std::memory_order_relaxed);
        g_perf.vt27_hash_us.fetch_add(h_dt, std::memory_order_relaxed);
        perf_update_max(g_perf.vt27_max_hash_us, h_dt);
#endif
        m.ptr = p;
        m.len = u34;
        m.s0 = s0;
        m.s1 = s1;
        m.s2 = s2;
        m.h = h;
        return h;
    }
#ifdef MGV_PERF_DIAG
    uint64_t h_t0 = vh_qpc_us();
#endif
    uint64_t h = hash_chunk_64(p18, u34);
#ifdef MGV_PERF_DIAG
    uint64_t h_dt = vh_qpc_us() - h_t0;
    g_perf.vt27_hash_cnt.fetch_add(1, std::memory_order_relaxed);
    g_perf.vt27_hash_bytes.fetch_add(u34, std::memory_order_relaxed);
    g_perf.vt27_hash_us.fetch_add(h_dt, std::memory_order_relaxed);
    perf_update_max(g_perf.vt27_max_hash_us, h_dt);
#endif
    return h;
}

static bool resolve_cutscene_or_base_entry(uint64_t h, uint32_t u54, uint32_t wp_total_dc,
                                           uint64_t rel_pos, VoiceIdxEntry &out_ent,
                                           bool &out_has_any_cs) {
    out_has_any_cs = false;
    if (u54 > 0 && wp_total_dc > 0) {
        VoiceIdxEntry seg{};
        for (uint32_t si = 0; si < 4; si++) {
            uint64_t sh = hash_cutscene_seg_64(h, u54, wp_total_dc, si);
            if (!find_entry(sh, seg)) break;
            if ((seg.flags & VOICE_FLAG_CS_SEG) == 0) break;
            out_has_any_cs = true;
            uint64_t rel_lo = (uint64_t)seg.sample_rate * 320ULL;
            uint64_t rel_hi = rel_lo + (uint64_t)seg.total_samples;
            if (rel_pos < rel_hi) {
                out_ent = seg;
                return true;
            }
            if ((seg.flags & VOICE_FLAG_CS_MORE) == 0) break;
        }
        if (out_has_any_cs) return false;
    }
    return find_entry(h, out_ent);
}

uint32_t vh_hook_WavePlayer_vt27(void *wp) {
    typedef uint32_t (*Vt27Fn)(void *);
    Vt27Fn orig = (Vt27Fn)g_vh.orig_wp_vt27;
    if (!wp || ((uintptr_t)wp & 7) != 0 || (uintptr_t)wp < 0x10000ULL) return orig ? orig(wp) : 0;
    uint32_t orig_ret = orig ? orig(wp) : (uint32_t)(*(const uint16_t *)((const uint8_t *)wp + 0xAA));
#ifdef MGV_PERF_DIAG
    struct Vt27Timer {
        uint64_t t0;
        Vt27Timer() : t0(vh_qpc_us()) { g_perf.vt27_calls.fetch_add(1, std::memory_order_relaxed); }
        ~Vt27Timer() {
            uint64_t dt = vh_qpc_us() - t0;
            g_perf.vt27_total_us.fetch_add(dt, std::memory_order_relaxed);
            perf_update_max(g_perf.vt27_max_us, dt);
            if (dt >= 200) {
                g_perf.vt27_slow_200us.fetch_add(1, std::memory_order_relaxed);
                if (dt >= 1000) {
                    g_perf.vt27_slow_1ms.fetch_add(1, std::memory_order_relaxed);
                    if (dt >= 5000) g_perf.vt27_slow_5ms.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    } perf_vt27_timer;
#endif

    if (!g_vh.enabled.load(std::memory_order_relaxed) || g_idx_count == 0) return orig_ret;

    const uint8_t *wpb = (const uint8_t *)wp;
    uint32_t play_state = *(const uint32_t *)(wpb + 0xC0);
    uint32_t flags_114 = *(const uint32_t *)(wpb + 0x114);
    if (play_state == 0u || play_state == 2u || (flags_114 & 0x01000000u) != 0u) return orig_ret;

    uint16_t wp_ch = *(const uint16_t *)(wpb + 0x78);
    if (wp_ch != 1 && wp_ch != 2) return orig_ret;
    const uint8_t *src = *(const uint8_t *const *)(wpb + 0x60);
    if (!src || ((uintptr_t)src & 7) != 0 || (uintptr_t)src < 0x10000ULL || *(const uint32_t *)(src + 0x08) != 0x0B) return orig_ret;

    // Xbox build: globals are plain qwords in the image (PS5 found them by vtable scan)
    uint64_t ag = *(const uint64_t *)(g_vh.img_base + rva::AUDIO_GLOBALS_PTR);
    uint64_t pool = *(const uint64_t *)(g_vh.img_base + rva::MIXER_POOL_PTR);
    if (!ag || !pool) return orig_ret;
    float *mixer_buf = *(float **)(pool + 0x28);
    if (!mixer_buf || (uintptr_t)mixer_buf < 0x10000ULL) return orig_ret;

    uint32_t max_ch_slots = *(const uint32_t *)pool;
    if (max_ch_slots < 1024u || max_ch_slots > 32768u) max_ch_slots = 4096u;
    static std::atomic<bool> logged_pool{false};
    if (!logged_pool.load(std::memory_order_relaxed) && !logged_pool.exchange(true, std::memory_order_relaxed)) {
        vh_log("mixer_pool: slots=%u buf=0x%llx pool=0x%llx ag=0x%llx (ag+0x14f0=0x%llx) tick=%u",
               max_ch_slots, (unsigned long long)(uintptr_t)mixer_buf, (unsigned long long)pool,
               (unsigned long long)ag, (unsigned long long)(ag + 0x14F0), *(const uint32_t *)(ag + 0x1548));
    }

    uint16_t ch_slot = *(const uint16_t *)(wpb + 0x08);
    if (ch_slot == 0xFFFF || (uint32_t)ch_slot >= max_ch_slots) return orig_ret;
    uint16_t ch_slot1 = (wp_ch == 2) ? *(const uint16_t *)(wpb + 0x0A) : 0xFFFF;
    if (wp_ch == 2 && (ch_slot1 == 0xFFFF || (uint32_t)ch_slot1 >= max_ch_slots)) return orig_ret;

    const uint8_t *p18 = *(const uint8_t *const *)(src + 0x18);
    uint32_t u34 = *(const uint32_t *)(src + 0x34);
    if (!p18 || (uintptr_t)p18 < 0x10000ULL || u34 < 8 || u34 > (64u << 20)) return orig_ret;
    if (g_vh.opus_frames_seen.load(std::memory_order_relaxed) < 10000ULL) {
        g_vh.opus_frames_seen.fetch_add(1, std::memory_order_relaxed);
    }
#ifdef MGV_PERF_DIAG
    g_perf.vt27_opus_calls.fetch_add(1, std::memory_order_relaxed);
#endif

    uint32_t mixer_tick = *(const uint32_t *)(ag + 0x1548);
    if (g_last_seen_mixer_tick.load(std::memory_order_relaxed) != mixer_tick) {
        g_last_seen_mixer_tick.store(mixer_tick, std::memory_order_relaxed);
    }
#ifdef MGV_PERF_DIAG
    {
        uint32_t prev_t = g_perf.last_tick.load(std::memory_order_relaxed);
        if (mixer_tick != prev_t && g_perf.last_tick.exchange(mixer_tick, std::memory_order_relaxed) != mixer_tick) {
            uint64_t now_t = vh_qpc_us();
            uint64_t prev_us = g_perf.last_tick_us.exchange(now_t, std::memory_order_relaxed);
            if (prev_us > 0 && now_t > prev_us) {
                uint64_t gap = now_t - prev_us;
                perf_update_max(g_perf.max_tick_gap_us, gap);
                if (gap >= 15000) {
                    g_perf.tick_gaps_gt15ms.fetch_add(1, std::memory_order_relaxed);
                    if (gap >= 50000) g_perf.tick_gaps_gt50ms.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }
#endif
    uint32_t wp_ac_after = *(const uint32_t *)(wpb + 0xAC);
    float wp_frac_after = *(const float *)(wpb + 0xB0);
    if (wp_ch == 2) {
        wp_ac_after >>= 1;
    }

    uint64_t wp_u64 = (uint64_t)wp;
    uint32_t set_idx = (uint32_t)((wp_u64 >> 6) ^ (wp_u64 >> 18)) & (WP_TRACK_SETS - 1u);
    bool was_hit = false;
    uint32_t prev_ac = 0;
    float prev_frac = 0.0f;
    uint32_t tr_age = 0;
    {
        SpinLockGuard tr_guard(g_wp_locks[set_idx & (WP_LOCK_SHARDS - 1u)].flag);
        WpTrack *set = g_wp_track[set_idx];
        WpTrack *hit = nullptr;
        WpTrack *empty = nullptr;
        WpTrack *oldest = &set[0];
        for (int w = 0; w < 4; w++) {
            if (set[w].wp == wp_u64) {
                hit = &set[w];
                break;
            }
            if (set[w].wp == 0 && !empty) empty = &set[w];
            if ((uint32_t)(mixer_tick - set[w].last_tick) > (uint32_t)(mixer_tick - oldest->last_tick)) {
                oldest = &set[w];
            }
        }
        if (hit) {
            prev_ac = hit->last_ac;
            if (wp_ac_after == prev_ac) {
                hit->last_frac = wp_frac_after;
                if (hit->last_tick != mixer_tick) hit->last_tick = mixer_tick;
                return orig_ret;
            }
            prev_frac = hit->last_frac;
            tr_age = (uint32_t)(mixer_tick - hit->last_tick);
            hit->last_ac = wp_ac_after;
            hit->last_frac = wp_frac_after;
            hit->last_tick = mixer_tick;
            was_hit = true;
        } else {
            WpTrack *tr = empty ? empty : oldest;
            tr->wp = wp_u64;
            tr->last_ac = wp_ac_after;
            tr->last_frac = wp_frac_after;
            tr->last_tick = mixer_tick;
        }
    }

    uint64_t head64 = *(const uint64_t *)p18;
    uint32_t u54 = *(const uint32_t *)(src + 0x54);
    uint32_t src_rate = *(const uint32_t *)(src + 0x0C);
    float wp_b4 = *(const float *)(wpb + 0xB4);
    float wp_b8 = *(const float *)(wpb + 0xB8);
    uint16_t wp_rate = *(const uint16_t *)(wpb + 0xBC);
    uint32_t wp_total_dc = *(const uint32_t *)(wpb + 0xDC);
    if (wp_ch == 2) {
        u54 >>= 1;
        wp_total_dc >>= 1;
    }

    uint32_t base_rate = ((uint32_t)wp_rate >= 8000u && (uint32_t)wp_rate <= 96000u)
                             ? (uint32_t)wp_rate
                             : ((src_rate >= 8000u && src_rate <= 96000u) ? src_rate : 48000u);
    float pitch = (wp_b4 > 0.05f && wp_b4 < 8.0f && wp_b8 > 0.05f && wp_b8 < 8.0f) ? (wp_b4 * wp_b8) : 1.0f;
    int eff_rate = (int)(pitch * (float)base_rate);
    if (eff_rate > 192000) eff_rate = 192000;
    float est_ratio = (float)eff_rate * (1.0f / 48000.0f);
    uint32_t c_max = (uint32_t)(est_ratio * 256.0f + 2.0f);
    if (c_max < 256u) c_max = 256u;

    uint32_t wp_ac_before = 0;
    float wp_frac_before = 0.0f;
    uint32_t out_start = 0;
    uint32_t out_count = 256u;
    if (was_hit) {
        if (wp_ac_after < prev_ac) {
            // Reused WavePlayer pointer for a new stream: treat as fresh frame 0
            uint32_t rel_after = (wp_ac_after >= u54) ? (wp_ac_after - u54) : wp_ac_after;
            if (rel_after == 0u || rel_after > c_max) {
                return orig_ret;
            }
            wp_ac_before = wp_ac_after - rel_after;
            wp_frac_before = 0.0f;
            out_count = (eff_rate == 48000) ? rel_after : (uint32_t)((float)rel_after / est_ratio + 0.5f);
            if (out_count == 0) out_count = 1u;
            if (out_count > 256u) out_count = 256u;
            out_start = 256u - out_count;
        } else if (tr_age <= 2u && (wp_ac_after - prev_ac) <= c_max + 2u) {
            wp_ac_before = prev_ac;
            wp_frac_before = prev_frac;
            uint32_t dc = wp_ac_after - wp_ac_before;
            if (eff_rate == 48000 && dc < 256u) {
                out_count = dc;
                out_start = ((flags_114 & 0xFFu) != 0u) ? (256u - out_count) : 0u;
            }
        } else {
            wp_ac_before = (wp_ac_after >= c_max) ? (wp_ac_after - c_max) : 0u;
            wp_frac_before = 0.0f;
        }
    } else {
        uint32_t rel_after = (wp_ac_after >= u54) ? (wp_ac_after - u54) : wp_ac_after;
        if (rel_after == 0u || rel_after > c_max) {
            return orig_ret;
        }
        wp_ac_before = wp_ac_after - rel_after;
        wp_frac_before = 0.0f;
        out_count = (eff_rate == 48000) ? rel_after : (uint32_t)((float)rel_after / est_ratio + 0.5f);
        if (out_count == 0) out_count = 1u;
        if (out_count > 256u) out_count = 256u;
        out_start = 256u - out_count;
    }

    uint64_t p18_u64 = (uint64_t)p18;

    VoiceSlot *slot = nullptr;
    VoiceSlot *same_wp_slot = nullptr;
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (g_slot_wp[i].load(std::memory_order_relaxed) != wp_u64) continue;
        if (g_slots[i].state.load(std::memory_order_acquire) != 0 &&
            g_slots[i].wp_ptr.load(std::memory_order_relaxed) == wp_u64) {
            if (g_slots[i].chunk_ptr.load(std::memory_order_relaxed) == p18_u64 &&
                g_slots[i].chunk_u34.load(std::memory_order_relaxed) == u34 &&
                g_slots[i].chunk_head64.load(std::memory_order_relaxed) == head64 &&
                g_slots[i].slot_u54 == u54) {
                uint64_t rel_cur = (wp_ac_before >= u54) ? (uint64_t)(wp_ac_before - u54) : 0ULL;
                if ((g_slots[i].entry.flags & VOICE_FLAG_CS_SEG) && rel_cur >= g_slots[i].seg_rel_hi) {
                    if (g_slots[i].entry.flags & VOICE_FLAG_CS_MORE) {
                        if ((g_slots[i].entry.flags & VOICE_FLAG_ABS) != 0 &&
                wp_total_dc == g_slots[i].wp_total_dc &&
                ((uint64_t)wp_ac_before + 2400ULL >= g_slots[i].pos_base ||
                 (uint64_t)u54 >= g_slots[i].pos_base)) {
                slot = &g_slots[i];
                break;
            }
            same_wp_slot = &g_slots[i];
                        break;
                    }
                    return orig_ret;
                }
                slot = &g_slots[i];
                break;
            }
            uint32_t prev_last_ac = g_slots[i].last_wp_ac.load(std::memory_order_relaxed);
            if (g_slots[i].entry.channels == 1 &&
                (g_slots[i].entry.flags & (VOICE_FLAG_PREMIX | VOICE_FLAG_ABS | VOICE_FLAG_CS_SEG)) == 0 &&
                wp_total_dc > 0 && wp_total_dc == g_slots[i].wp_total_dc &&
                (wp_ac_before + 512u >= prev_last_ac) &&
                (wp_ac_before < wp_total_dc)) {
                slot = &g_slots[i];
                break;
            }
            if ((g_slots[i].entry.flags & VOICE_FLAG_ABS) != 0 &&
                wp_total_dc == g_slots[i].wp_total_dc &&
                ((uint64_t)wp_ac_before + 2400ULL >= g_slots[i].pos_base ||
                 (uint64_t)u54 >= g_slots[i].pos_base)) {
                slot = &g_slots[i];
                break;
            }
            same_wp_slot = &g_slots[i];
        }
    }

    if (!slot && wp_ac_after <= u54) {
        if (same_wp_slot && ((same_wp_slot->entry.flags & VOICE_FLAG_ABS) || wp_ac_before >= same_wp_slot->slot_u54)) {
            slot = same_wp_slot;
        } else if (u54 == 0) {
            return orig_ret;
        }
    }

    if (!slot) {
        uint32_t pfx_len = (u34 < 64u) ? u34 : 64u;
        uint64_t neg_sig = hash_chunk_64(p18, pfx_len) ^ ((uint64_t)u34 << 32) ^ (uint64_t)u54;
        uint32_t ni = (uint32_t)((neg_sig ^ (neg_sig >> 32)) & (NEG_CACHE_SIZE - 4u));
        if (g_neg_sig[ni + 0u].load(std::memory_order_relaxed) == neg_sig ||
            g_neg_sig[ni + 1u].load(std::memory_order_relaxed) == neg_sig ||
            g_neg_sig[ni + 2u].load(std::memory_order_relaxed) == neg_sig ||
            g_neg_sig[ni + 3u].load(std::memory_order_relaxed) == neg_sig) {
            g_vh.cache_hits.fetch_add(1, std::memory_order_relaxed);
            return orig_ret;
        }
        uint64_t h = hash_chunk_64_cached(p18, u34);
        VoiceIdxEntry ent{};
        bool has_any_cs = false;
        uint64_t rel_pos = (wp_ac_before >= u54) ? (uint64_t)(wp_ac_before - u54) : 0ULL;
        bool found = resolve_cutscene_or_base_entry(h, u54, wp_total_dc, rel_pos, ent, has_any_cs);
        if (found) {
            bool want_stereo_wp = (wp_ch == 2);
            bool got_stereo_wp = (ent.flags & VOICE_FLAG_STEREO_WP) != 0;
            if (want_stereo_wp != got_stereo_wp) found = false;
        }
        if (!found && u34 > 0x800u && u54 == 0) {
            uint64_t h_head = hash_chunk_64(p18, 0x800u);
            VoiceIdxEntry head_ent{};
            if (find_entry(h_head, head_ent) && head_ent.channels == 1) {
                ent = head_ent;
                h = h_head;
                found = true;
            }
        }
        if (!found) {
            if (!has_any_cs) {
                g_vh.cache_misses.fetch_add(1, std::memory_order_relaxed);
                uint32_t slot_w = 0;
                bool placed = false;
                for (uint32_t w = 0; w < 4u; w++) {
                    if (g_neg_sig[ni + w].load(std::memory_order_relaxed) == 0ULL) {
                        slot_w = w;
                        placed = true;
                        break;
                    }
                }
                if (!placed) slot_w = mixer_tick & 3u;
                g_neg_sig[ni + slot_w].store(neg_sig, std::memory_order_relaxed);
            }
            if (same_wp_slot) {
                SpinLockGuard alloc_guard(g_slot_alloc_lock);
                SpinLockGuard st_guard(same_wp_slot->state_lock);
                same_wp_slot->generation.fetch_add(1, std::memory_order_acq_rel);
                same_wp_slot->state.store(0, std::memory_order_release);
                same_wp_slot->wp_ptr.store(0, std::memory_order_relaxed);
                g_slot_wp[same_wp_slot - g_slots].store(0, std::memory_order_relaxed);
                same_wp_slot->chunk_ptr.store(0, std::memory_order_relaxed);
            }
            return orig_ret;
        }

        bool have_preload = false;
        uint64_t preload_h = h;
        uint32_t preload_u54 = u54;
        if (wp_ac_after <= u54 && !(ent.flags & VOICE_FLAG_ABS)) {
            return orig_ret;
        }
        if ((ent.flags & VOICE_FLAG_ABS) && (uint64_t)wp_ac_before < (uint64_t)ent.sample_rate * 960ULL) {
            uint64_t ent_base0 = (uint64_t)ent.sample_rate * 960ULL;
            uint64_t pk = h;
            for (int d = 1; d <= 3; d++) {
                pk = hash_cs_prev_64(pk);
                VoiceIdxEntry pe{};
                if (find_entry(pk, pe) && (pe.flags & VOICE_FLAG_ABS)) {
                    uint64_t pbase = (uint64_t)pe.sample_rate * 960ULL;
                    if ((uint64_t)wp_ac_before >= pbase && (uint64_t)wp_ac_before < pbase + (uint64_t)pe.total_samples) {
                        have_preload = true;
                        ent = pe;
                        h = pk;
                        break;
                    }
                }
            }
            if (!have_preload && ent_base0 > (uint64_t)wp_ac_before + 45ULL * 48000ULL) {
                return orig_ret;
            }
        }

        uint64_t new_seg_rel_lo = (ent.flags & VOICE_FLAG_CS_SEG) ? ((uint64_t)ent.sample_rate * 320ULL) : 0ULL;
        uint64_t new_seg_rel_hi = (ent.flags & VOICE_FLAG_CS_SEG) ? (new_seg_rel_lo + (uint64_t)ent.total_samples) : UINT64_MAX;
        uint64_t new_seg_pak_shift = (ent.flags & VOICE_FLAG_CS_SEG) ? ((uint64_t)ent.pad * 320ULL) : 0ULL;

        bool newly_claimed = false;
        {
            SpinLockGuard alloc_guard(g_slot_alloc_lock);
            VoiceSlot *cur_wp_slot = nullptr;
            for (int i = 0; i < MAX_SLOTS; i++) {
                if (g_slot_wp[i].load(std::memory_order_relaxed) != wp_u64) continue;
                if (g_slots[i].state.load(std::memory_order_acquire) != 0 &&
                    g_slots[i].wp_ptr.load(std::memory_order_relaxed) == wp_u64) {
                    cur_wp_slot = &g_slots[i];
                    break;
                }
            }
            if (cur_wp_slot &&
                cur_wp_slot->entry.pak_offset == ent.pak_offset &&
                cur_wp_slot->slot_u54 == u54 &&
                cur_wp_slot->seg_rel_lo == new_seg_rel_lo) {
                cur_wp_slot->chunk_ptr.store(p18_u64, std::memory_order_relaxed);
                cur_wp_slot->chunk_u34.store(u34, std::memory_order_relaxed);
                cur_wp_slot->chunk_head64.store(head64, std::memory_order_relaxed);
                slot = cur_wp_slot;
            } else {
                if (cur_wp_slot) {
                    slot = cur_wp_slot;
                } else {
                    int free_idx = -1;
                    int eof_idx = -1;
                    uint32_t eof_best_age = 0;
                    int stale_idx = -1;
                    uint32_t stale_best_age = 0;
                    int oldest_idx = -1;
                    uint32_t oldest_age = 0;
                    for (int i = 0; i < MAX_SLOTS; i++) {
                        uint32_t st = g_slots[i].state.load(std::memory_order_acquire);
                        if (st == 0) {
                            free_idx = i;
                            break;
                        }
                        uint32_t st_tick = g_slots[i].last_mixer_tick.load(std::memory_order_relaxed);
                        uint32_t age = (uint32_t)(mixer_tick - st_tick);
                        if (st == 3 && age >= 2 && age >= eof_best_age) {
                            eof_best_age = age;
                            eof_idx = i;
                        }
                        if (age >= 4 && age >= stale_best_age) {
                            stale_best_age = age;
                            stale_idx = i;
                        }
                        if (age >= 1 && age > oldest_age) {
                            oldest_age = age;
                            oldest_idx = i;
                        }
                    }
                    int best = (free_idx >= 0) ? free_idx : ((eof_idx >= 0) ? eof_idx : ((stale_idx >= 0) ? stale_idx : oldest_idx));
                    if (best < 0) {
                        static std::atomic<uint32_t> pool_warns{0};
                        uint32_t pw = pool_warns.fetch_add(1, std::memory_order_relaxed) + 1;
                        if (pw <= 10) {
                            vh_log("WARN: slot pool full (%d active in tick %u) for hash=0x%llx ch=%u",
                                   MAX_SLOTS, mixer_tick, (unsigned long long)h, (unsigned)ent.channels);
                        }
                        return orig_ret;
                    }
                    slot = &g_slots[best];
                }
                uint64_t ent_base = (ent.flags & VOICE_FLAG_ABS) ? (uint64_t)ent.sample_rate * 960ULL : (uint64_t)u54;
                uint64_t rel_b = (wp_ac_before >= ent_base) ? (uint64_t)(wp_ac_before - ent_base) : 0ULL;
                uint64_t init_pos = (rel_b >= new_seg_rel_lo) ? ((rel_b - new_seg_rel_lo) + new_seg_pak_shift) : new_seg_pak_shift;
                {
                    SpinLockGuard st_guard(slot->state_lock);
                    slot->generation.fetch_add(1, std::memory_order_acq_rel);
                    slot->state.store(0, std::memory_order_release);
                    slot->wp_ptr.store(wp_u64, std::memory_order_relaxed);
                    g_slot_wp[slot - g_slots].store(wp_u64, std::memory_order_relaxed);
                    slot->chunk_ptr.store(p18_u64, std::memory_order_relaxed);
                    slot->chunk_u34.store(u34, std::memory_order_relaxed);
                    slot->chunk_head64.store(head64, std::memory_order_relaxed);
                    slot->slot_u54 = have_preload ? (uint32_t)ent_base : u54;
                    slot->wp_total_dc = wp_total_dc;
                    slot->last_wp_ac.store(wp_ac_after, std::memory_order_relaxed);
                    slot->entry = ent;
                    slot->seg_rel_lo = new_seg_rel_lo;
                    slot->seg_rel_hi = new_seg_rel_hi;
                    slot->seg_pak_shift = new_seg_pak_shift;
                    slot->pos_base = ent_base;
                    slot->blk_h = h;
                    if (have_preload && preload_u54 > slot->slot_u54) {
                        slot->fut[0].p18 = p18_u64;
                        slot->fut[0].head64 = head64;
                        slot->fut[0].h = preload_h;
                        slot->fut[0].u34 = u34;
                        slot->fut[0].u54 = preload_u54;
                        slot->fut_n = 1;
                    } else {
                        slot->fut_n = 0;
                    }
                    slot->fade_in_left = 0;
                    slot->decoded_samples.store(0, std::memory_order_release);
                    slot->read_pos.store(init_pos, std::memory_order_release);
                    slot->last_mixer_tick.store(mixer_tick, std::memory_order_relaxed);
                    slot->state.store(1, std::memory_order_release);
                }
                newly_claimed = true;
            }
        }
        if (newly_claimed) {
            wake_decoder();
            g_vh.matched_streams.fetch_add(1, std::memory_order_relaxed);
            if (ent.channels == 4) {
                static std::atomic<uint32_t> q_matches{0};
                uint32_t qm = q_matches.fetch_add(1, std::memory_order_relaxed) + 1;
                if (qm <= 30) {
                    vh_log("MATCH_4CH #%u: wp=0x%llx hash=0x%llx sr=48000 samples=%u blk_start=%llu u34=0x%x u54=%u ac=%u->%u gain=(%.2f,%.2f)",
                           qm, (unsigned long long)wp_u64, (unsigned long long)h,
                           (unsigned)ent.total_samples, (unsigned long long)ent.sample_rate * 960ULL, u34, u54,
                           wp_ac_before, wp_ac_after,
                           (double)g_vh.gain_en.load(std::memory_order_relaxed),
                           (double)g_vh.gain_ru.load(std::memory_order_relaxed));
                }
            } else if (ent.channels == 2) {
                static std::atomic<uint32_t> stereo_matches{0};
                uint32_t sm = stereo_matches.fetch_add(1, std::memory_order_relaxed) + 1;
                if (sm <= 30) {
                    uint32_t log_sr = (ent.flags & VOICE_FLAG_CS_SEG) ? 48000u : (uint32_t)ent.sample_rate;
                    vh_log("MATCH_2CH #%u: wp=0x%llx hash=0x%llx sr=%u samples=%u u34=0x%x u54=%u ac=%u->%u flg=0x%02x shift=%llu",
                           sm, (unsigned long long)wp_u64, (unsigned long long)h,
                           log_sr, (unsigned)ent.total_samples, u34, u54,
                           wp_ac_before, wp_ac_after, (unsigned)ent.flags,
                           (unsigned long long)new_seg_pak_shift);
                }
            } else {
                static std::atomic<uint32_t> mono_matches{0};
                uint32_t mm = mono_matches.fetch_add(1, std::memory_order_relaxed) + 1;
                slot->match_id = mm;
                if (mm <= 20) {
                    vh_log("MATCH_1CH #%u: wp=0x%llx hash=0x%llx ch_slot=%u sr=%u samples=%u dc=%u u34=0x%x u54=%u ac=%u->%u gain=(%.2f,%.2f)",
                           mm, (unsigned long long)wp_u64, (unsigned long long)h, (unsigned)ch_slot,
                           (unsigned)ent.sample_rate, (unsigned)ent.total_samples, wp_total_dc, u34, u54,
                           wp_ac_before, wp_ac_after,
                           (double)g_vh.gain_en.load(std::memory_order_relaxed),
                           (double)g_vh.gain_ru.load(std::memory_order_relaxed));
                }
            }
        }
    }

    slot->last_wp_ac.store(wp_ac_after, std::memory_order_relaxed);
    slot->last_mixer_tick.store(mixer_tick, std::memory_order_relaxed);

    bool is_cs_slot = (slot->entry.channels == 2 || slot->entry.channels == 4) || ((slot->entry.flags & (VOICE_FLAG_ABS | VOICE_FLAG_CS_SEG)) != 0);
    if (is_cs_slot) {
        uint64_t cur_base = (slot->entry.flags & VOICE_FLAG_ABS) ? slot->pos_base : (uint64_t)slot->slot_u54;
        // 1) remember a block exposed ahead of the one being played
        if ((uint64_t)u54 > cur_base) {
            bool known = false;
            for (uint32_t k = 0; k < slot->fut_n; k++) {
                if (slot->fut[k].u54 == u54 && slot->fut[k].p18 == p18_u64 && slot->fut[k].u34 == u34) {
                    known = true;
                    break;
                }
            }
            if (!known) {
                uint32_t k = slot->fut_n;
                if (k >= 3) {  // drop the earliest
                    uint32_t lo = 0;
                    for (uint32_t j = 1; j < 3; j++) if (slot->fut[j].u54 < slot->fut[lo].u54) lo = j;
                    k = lo;
                } else {
                    slot->fut_n++;
                }
                slot->fut[k].p18 = p18_u64;
                slot->fut[k].head64 = head64;
                slot->fut[k].u34 = u34;
                slot->fut[k].u54 = u54;
                slot->fut[k].h = hash_chunk_64_cached(p18, u34);
            }
        }
        // 2) the play position reached a remembered block, or ran past the current CS segment
        int fb = -1;
        for (uint32_t k = 0; k < slot->fut_n; k++) {
            if ((uint64_t)slot->fut[k].u54 > cur_base && (uint64_t)wp_ac_before >= (uint64_t)slot->fut[k].u54 &&
                (fb < 0 || slot->fut[k].u54 > slot->fut[fb].u54)) {
                fb = (int)k;
            }
        }
        bool sw = false;
        bool via_link = false;
        uint64_t th = 0, tp18 = 0, thead = 0;
        uint32_t tu54 = 0, tu34 = 0;
        if (fb >= 0) {
            th = slot->fut[fb].h; tu54 = slot->fut[fb].u54; tp18 = slot->fut[fb].p18;
            thead = slot->fut[fb].head64; tu34 = slot->fut[fb].u34;
            sw = true;
            uint32_t n = 0;
            for (uint32_t k = 0; k < slot->fut_n; k++) {
                if (slot->fut[k].u54 > tu54) slot->fut[n++] = slot->fut[k];
            }
            slot->fut_n = n;
        } else if ((slot->entry.flags & VOICE_FLAG_CS_SEG) && (slot->entry.flags & VOICE_FLAG_CS_MORE) && slot->blk_h) {
            uint64_t rel_c = (wp_ac_before >= slot->slot_u54) ? (uint64_t)(wp_ac_before - slot->slot_u54) : 0ULL;
            if (rel_c >= slot->seg_rel_hi) {
                th = slot->blk_h; tu54 = slot->slot_u54; tp18 = slot->chunk_ptr.load(std::memory_order_relaxed);
                thead = slot->chunk_head64.load(std::memory_order_relaxed); tu34 = slot->chunk_u34.load(std::memory_order_relaxed);
                sw = true;
            }
        } else if ((slot->entry.flags & VOICE_FLAG_ABS) && slot->blk_h) {
            // ran (almost) past the end of this block's entry without seeing the next block: follow the link
            uint64_t pos = (wp_ac_before >= slot->pos_base) ? (uint64_t)(wp_ac_before - slot->pos_base) : 0ULL;
            if (pos + 2400ULL >= (uint64_t)slot->entry.total_samples) {
                uint64_t nk = slot->blk_h;
                VoiceIdxEntry le{};
                for (int d = 1; d <= 3; d++) {
                    nk = hash_cs_next_64(nk);
                    if (find_entry(nk, le) && (le.flags & VOICE_FLAG_ABS) &&
                        (uint64_t)le.sample_rate * 960ULL + (uint64_t)le.total_samples > (uint64_t)wp_ac_before) {
                        th = nk;
                        tu54 = (uint32_t)((uint64_t)le.sample_rate * 960ULL);
                        tp18 = slot->chunk_ptr.load(std::memory_order_relaxed);
                        thead = slot->chunk_head64.load(std::memory_order_relaxed);
                        tu34 = slot->chunk_u34.load(std::memory_order_relaxed);
                        sw = true;
                        via_link = true;
                        break;
                    }
                }
            }
        }
        if (sw) {
            uint64_t rel_t = (wp_ac_before >= tu54) ? (uint64_t)(wp_ac_before - tu54) : 0ULL;
            VoiceIdxEntry ne{};
            bool any_cs = false;
            bool ok = via_link ? find_entry(th, ne) : resolve_cutscene_or_base_entry(th, tu54, slot->wp_total_dc, rel_t, ne, any_cs);
            uint64_t nbase = (ne.flags & VOICE_FLAG_ABS) ? (uint64_t)ne.sample_rate * 960ULL : (uint64_t)tu54;
            if (ne.flags & VOICE_FLAG_ABS) rel_t = (wp_ac_before >= nbase) ? (uint64_t)(wp_ac_before - nbase) : 0ULL;
            SpinLockGuard alloc_guard(g_slot_alloc_lock);
            SpinLockGuard st_guard(slot->state_lock);
            if (!ok) {
                slot->generation.fetch_add(1, std::memory_order_acq_rel);
                slot->state.store(0, std::memory_order_release);
                slot->wp_ptr.store(0, std::memory_order_relaxed);
                g_slot_wp[slot - g_slots].store(0, std::memory_order_relaxed);
                slot->chunk_ptr.store(0, std::memory_order_relaxed);
                return orig_ret;
            }
            uint64_t lo = (ne.flags & VOICE_FLAG_CS_SEG) ? ((uint64_t)ne.sample_rate * 320ULL) : 0ULL;
            uint64_t hi = (ne.flags & VOICE_FLAG_CS_SEG) ? (lo + (uint64_t)ne.total_samples) : UINT64_MAX;
            uint64_t shf = (ne.flags & VOICE_FLAG_CS_SEG) ? ((uint64_t)ne.pad * 320ULL) : 0ULL;
            uint64_t init_pos = (rel_t >= lo) ? ((rel_t - lo) + shf) : shf;
            slot->generation.fetch_add(1, std::memory_order_acq_rel);
            slot->state.store(0, std::memory_order_release);
            slot->chunk_ptr.store(tp18, std::memory_order_relaxed);
            slot->chunk_u34.store(tu34, std::memory_order_relaxed);
            slot->chunk_head64.store(thead, std::memory_order_relaxed);
            slot->slot_u54 = tu54;
            slot->blk_h = th;
            slot->entry = ne;
            slot->seg_rel_lo = lo;
            slot->seg_rel_hi = hi;
            slot->seg_pak_shift = shf;
            slot->pos_base = nbase;
            slot->fade_in_left = 0;
            slot->decoded_samples.store(0, std::memory_order_release);
            slot->read_pos.store(init_pos, std::memory_order_release);
            slot->state.store(1, std::memory_order_release);
            wake_decoder();
            g_vh.block_follows.fetch_add(1, std::memory_order_relaxed);
        }
    }

    uint64_t eff_base = slot->pos_base;
    if ((uint64_t)wp_ac_after <= eff_base) {
        return orig_ret;
    }
    if ((uint64_t)wp_ac_before < eff_base) {
        uint32_t skip_in = (uint32_t)(eff_base - (uint64_t)wp_ac_before);
        uint32_t tot_in = wp_ac_after - wp_ac_before;
        uint32_t skip_out = (eff_rate == 48000)
                                ? skip_in
                                : (tot_in > 0 ? (uint32_t)(((uint64_t)skip_in * out_count) / tot_in) : out_count);
        if (skip_out >= out_count) return orig_ret;
        out_start += skip_out;
        out_count -= skip_out;
        wp_ac_before = (uint32_t)eff_base;
        wp_frac_before = 0.0f;
    }
    uint64_t rel_in_block = (uint64_t)wp_ac_before - eff_base;
    if (rel_in_block < slot->seg_rel_lo) {
        return orig_ret;
    }
    uint64_t start_in_chunk = (rel_in_block - slot->seg_rel_lo) + slot->seg_pak_shift;
    if ((slot->entry.flags & VOICE_FLAG_ABS) && start_in_chunk >= (uint64_t)slot->entry.total_samples) {
        return orig_ret;
    }
    uint32_t consumed = wp_ac_after - wp_ac_before;

    uint64_t avail = slot->decoded_samples.load(std::memory_order_acquire);
    uint32_t sst = slot->state.load(std::memory_order_acquire);
    uint32_t eff_ring_cap = (slot->entry.channels == 4) ? RING_CAP_4CH : RING_CAP;
    if ((sst == 2 || sst == 3) && (start_in_chunk + eff_ring_cap <= avail)) {
        slot->generation.fetch_add(1, std::memory_order_acq_rel);
        slot->decoded_samples.store(0, std::memory_order_release);
        slot->read_pos.store(start_in_chunk, std::memory_order_release);
    if (sst == 2 && avail < start_in_chunk + (eff_ring_cap >> 1)) {
        wake_decoder();
    }
        slot->state.store(1, std::memory_order_release);
        wake_decoder();
        avail = 0;
        sst = 1;
    }

    slot->read_pos.store(start_in_chunk, std::memory_order_release);
    if (sst == 2 && avail < start_in_chunk + (eff_ring_cap >> 1)) {
        wake_decoder();
    }
    float *buf = (float *)((uint8_t *)mixer_buf + ((size_t)ch_slot << 10));
    float *buf1 = (wp_ch == 2) ? (float *)((uint8_t *)mixer_buf + ((size_t)ch_slot1 << 10)) : nullptr;
    float g_en = g_vh.gain_en.load(std::memory_order_relaxed);
    float g_ru = g_vh.gain_ru.load(std::memory_order_relaxed);

    bool direct_1to1 = (eff_rate == 48000 && consumed == out_count);

    float ratio = 1.0f;
    float phase0 = 0.0f;
    uint64_t need_end = start_in_chunk + out_count;
    if (!direct_1to1) {
        ratio = est_ratio;
        phase0 = (wp_frac_before >= 0.0f && wp_frac_before < 2.0f) ? wp_frac_before : 0.0f;
        if (fabsf((phase0 + ratio * (float)out_count) - (float)consumed) > 2.0f) {
            ratio = (float)consumed / (float)out_count;
            phase0 = 0.0f;
        }
        uint32_t max_idx = (uint32_t)(phase0 + ratio * (float)(out_count - 1)) + 1u;
        need_end = start_in_chunk + max_idx + 1u;
    }

    if (avail < need_end && sst != 3) {
#ifdef MGV_PERF_DIAG
        uint64_t w_t0 = vh_qpc_us();
        g_perf.vt27_wait_cnt.fetch_add(1, std::memory_order_relaxed);
#endif
        g_avail_waiters.fetch_add(1, std::memory_order_acq_rel);
        wake_decoder();
        uint64_t t_end = vh_qpc_us() + 1500ULL;
        AcquireSRWLockExclusive(&g_avail_mx);
        while (vh_qpc_us() < t_end) {
            avail = slot->decoded_samples.load(std::memory_order_acquire);
            sst = slot->state.load(std::memory_order_acquire);
            if (avail >= need_end || sst == 3) break;
            SleepConditionVariableSRW(&g_avail_cv, &g_avail_mx, 1, 0);
        }
        ReleaseSRWLockExclusive(&g_avail_mx);
        g_avail_waiters.fetch_sub(1, std::memory_order_release);
#ifdef MGV_PERF_DIAG
        uint64_t w_dt = vh_qpc_us() - w_t0;
        g_perf.vt27_wait_us.fetch_add(w_dt, std::memory_order_relaxed);
        perf_update_max(g_perf.vt27_max_wait_us, w_dt);
#endif
    }

    if (avail < need_end && sst != 3) {
        g_vh.underruns.fetch_add(1, std::memory_order_relaxed);
        if (slot->entry.channels == 1 && (slot->entry.flags & 1) == 0) {
            static std::atomic<uint32_t> ur_cnt{0};
            if (ur_cnt.fetch_add(1, std::memory_order_relaxed) < 10) {
                vh_log("MONO_UNDERRUN #%u: wp=0x%llx start=%llu need=%llu avail=%llu sst=%u ac=%u->%u",
                       slot->match_id, (unsigned long long)wp_u64, (unsigned long long)start_in_chunk,
                       (unsigned long long)need_end, (unsigned long long)avail, (unsigned)sst,
                       wp_ac_before, wp_ac_after);
            }
        }
        for (uint32_t i = out_start; i < 256u; i++) {
            buf[i] *= g_en;
            if (buf1) buf1[i] *= g_en;
        }
        slot->fade_in_left = 64;
        return orig_ret;
    }

    if (start_in_chunk >= avail) {
        for (uint32_t i = out_start; i < 256u; i++) {
            buf[i] *= g_en;
            if (buf1) buf1[i] *= g_en;
        }
        return orig_ret;
    }

    const bool is_4ch_wp2 = (slot->entry.channels == 4 && buf1 != nullptr);
    const bool is_stereo = (slot->entry.channels == 2);
    const bool is_premix = (!is_stereo && !is_4ch_wp2 && (slot->entry.flags & 1));
    const float w_premix = (g_ru > 0.0f) ? fminf(1.0f, 1.0f - g_en) : 0.0f;
    const bool is_radio = ((slot->entry.flags & VOICE_FLAG_PATCH_PAK) != 0 &&
                           (slot->entry.flags & VOICE_FLAG_CS_SEG) == 0 &&
                           slot->entry.pad == 2);
    const float g_ru_eff = is_radio ? (g_ru * 1.15f) : g_ru;

    if (is_4ch_wp2) {
        for (uint32_t k = 0; k < out_count; k++) {
            uint32_t di = out_start + k;
            float bgmL = 0.0f, bgmR = 0.0f, ruL = 0.0f, ruR = 0.0f;
            if (direct_1to1) {
                uint64_t sidx = start_in_chunk + k;
                if (sidx < avail) {
                    uint32_t ri = (uint32_t)(sidx & RING_MASK_4CH);
                    bgmL = (float)slot->ring[ri * 4 + 0] * S16_SCALE;
                    bgmR = (float)slot->ring[ri * 4 + 1] * S16_SCALE;
                    ruL = (float)slot->ring[ri * 4 + 2] * S16_SCALE;
                    ruR = (float)slot->ring[ri * 4 + 3] * S16_SCALE;
                }
            } else {
                float pos_f = phase0 + ratio * (float)k;
                uint32_t idx0 = (uint32_t)pos_f;
                float frac = pos_f - (float)idx0;
                uint64_t s0 = start_in_chunk + idx0;
                uint64_t s1 = s0 + 1ULL;
                if (s0 < avail) {
                    uint32_t r0 = (uint32_t)(s0 & RING_MASK_4CH);
                    float b0L = (float)slot->ring[r0 * 4 + 0] * S16_SCALE;
                    float b0R = (float)slot->ring[r0 * 4 + 1] * S16_SCALE;
                    float u0L = (float)slot->ring[r0 * 4 + 2] * S16_SCALE;
                    float u0R = (float)slot->ring[r0 * 4 + 3] * S16_SCALE;
                    if (s1 < avail) {
                        uint32_t r1 = (uint32_t)(s1 & RING_MASK_4CH);
                        bgmL = b0L * (1.0f - frac) + ((float)slot->ring[r1 * 4 + 0] * S16_SCALE) * frac;
                        bgmR = b0R * (1.0f - frac) + ((float)slot->ring[r1 * 4 + 1] * S16_SCALE) * frac;
                        ruL = u0L * (1.0f - frac) + ((float)slot->ring[r1 * 4 + 2] * S16_SCALE) * frac;
                        ruR = u0R * (1.0f - frac) + ((float)slot->ring[r1 * 4 + 3] * S16_SCALE) * frac;
                    } else {
                        bgmL = b0L * (1.0f - frac);
                        bgmR = b0R * (1.0f - frac);
                        ruL = u0L * (1.0f - frac);
                        ruR = u0R * (1.0f - frac);
                    }
                }
            }
            if (slot->fade_in_left > 0) {
                float ramp = (float)(65u - slot->fade_in_left) * (1.0f / 64.0f);
                bgmL *= ramp; bgmR *= ramp; ruL *= ramp; ruR *= ramp;
                slot->fade_in_left--;
            }
            buf[di] = clamp_audio(buf[di] * g_en + bgmL * (1.0f - g_en) + ruL * g_ru_eff);
            buf1[di] = clamp_audio(buf1[di] * g_en + bgmR * (1.0f - g_en) + ruR * g_ru_eff);
        }
        g_vh.frames_mixed.fetch_add(1, std::memory_order_relaxed);
        return orig_ret;
    }

    for (uint32_t k = 0; k < out_count; k++) {
        uint32_t di = out_start + k;
        float bgm = 0.0f;
        float ru = 0.0f;

        if (direct_1to1) {
            uint64_t sidx = start_in_chunk + k;
            if (sidx < avail) {
                uint32_t ri = (uint32_t)(sidx & RING_MASK);
                if (is_stereo) {
                    bgm = (float)slot->ring[ri * 2] * S16_SCALE;
                    ru = (float)slot->ring[ri * 2 + 1] * S16_SCALE;
                } else {
                    ru = (float)slot->ring[ri * 2] * S16_SCALE;
                }
            }
        } else {
            float pos_f = phase0 + ratio * (float)k;
            uint32_t idx0 = (uint32_t)pos_f;
            float frac = pos_f - (float)idx0;
            uint64_t s0 = start_in_chunk + idx0;
            uint64_t s1 = s0 + 1ULL;
            if (s0 < avail) {
                uint32_t r0 = (uint32_t)(s0 & RING_MASK);
                if (is_stereo) {
                    float b0 = (float)slot->ring[r0 * 2] * S16_SCALE;
                    float u0 = (float)slot->ring[r0 * 2 + 1] * S16_SCALE;
                    if (s1 < avail) {
                        uint32_t r1 = (uint32_t)(s1 & RING_MASK);
                        float b1 = (float)slot->ring[r1 * 2] * S16_SCALE;
                        float u1 = (float)slot->ring[r1 * 2 + 1] * S16_SCALE;
                        bgm = b0 * (1.0f - frac) + b1 * frac;
                        ru = u0 * (1.0f - frac) + u1 * frac;
                    } else {
                        bgm = b0 * (1.0f - frac);
                        ru = u0 * (1.0f - frac);
                    }
                } else {
                    float u0 = (float)slot->ring[r0 * 2] * S16_SCALE;
                    if (s1 < avail) {
                        uint32_t r1 = (uint32_t)(s1 & RING_MASK);
                        float u1 = (float)slot->ring[r1 * 2] * S16_SCALE;
                        ru = u0 * (1.0f - frac) + u1 * frac;
                    } else {
                        ru = u0 * (1.0f - frac);
                    }
                }
            }
        }

        if (slot->fade_in_left > 0) {
            float ramp = (float)(65u - slot->fade_in_left) * (1.0f / 64.0f);
            bgm *= ramp;
            ru *= ramp;
            slot->fade_in_left--;
        }

        float mixed;
        if (is_stereo) {
            mixed = buf[di] * g_en + bgm * (1.0f - g_en) + ru * g_ru_eff;
        } else if (is_premix) {
            mixed = buf[di] * (1.0f - w_premix) + ru * (w_premix * g_ru);
        } else {
            mixed = buf[di] * g_en + ru * g_ru;
        }
        buf[di] = clamp_audio(mixed);
    }

    g_vh.frames_mixed.fetch_add(1, std::memory_order_relaxed);
    return orig_ret;
}
