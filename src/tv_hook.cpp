#include "common.h"
#include "perf_diag.h"
#include "tv_pak.h"
#include "opus_multistream.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static constexpr uint32_t MAX_TV_PAKS = 16;
static constexpr uint32_t TV_RING_CAP = 16384; // ~341 ms @ 48 kHz
static constexpr uint32_t TV_RING_MASK = TV_RING_CAP - 1;
static constexpr uint32_t TV_PAK_WIN = 16384;
static constexpr uint32_t MAX_TV_SLOTS = 32;
static constexpr uint32_t MAX_TV_DECODERS = 8;

struct LoadedTvEntry {
    TvPakEntry ent;
    HANDLE pak_handle;
};

static SRWLOCK g_tv_lock = SRWLOCK_INIT;
static SRWLOCK g_tv_dec_mx = SRWLOCK_INIT;
static CONDITION_VARIABLE g_tv_dec_cv = CONDITION_VARIABLE_INIT;
static std::atomic<bool> g_tv_dec_sleeping{false};

static SRWLOCK g_tv_avail_mx = SRWLOCK_INIT;
static CONDITION_VARIABLE g_tv_avail_cv = CONDITION_VARIABLE_INIT;
static std::atomic<uint32_t> g_tv_avail_waiters{0};

static LoadedTvEntry *g_tv_entries = nullptr;
static uint32_t g_tv_count = 0;
static HANDLE g_tv_fds[MAX_TV_PAKS + 1];

struct TvDecBuf {
    bool in_use{false};
    int16_t *ring{nullptr};
    uint8_t *pak_buf{nullptr};
    OpusMSDecoder *dec{nullptr};
};
static TvDecBuf g_tv_dec_pool[MAX_TV_DECODERS];

struct TvSlot {
    std::atomic<bool> active{false};
    std::atomic<uint64_t> generation{0};
    bool is_aux{false};
    bool need_resync{false};
    void *bs{nullptr};
    const void *bink{nullptr};
    LoadedTvEntry item{};
    uint32_t (*orig_unlock)(void *, uint32_t){nullptr};
    int32_t (*orig_pause)(void *, int32_t){nullptr};
    void (*orig_close)(void *){nullptr};
    int dec_buf_idx{-1};
    OpusMSDecoder *dec{nullptr};
    int16_t *ring{nullptr};
    uint8_t *pak_buf{nullptr};
    uint32_t pak_pos{0};
    uint32_t pak_len{0};
    uint32_t file_off{0};
    std::atomic<uint64_t> produced{0};
    std::atomic<uint64_t> read_pos{0};
    std::atomic<uint64_t> seek_req{UINT64_MAX};
    uint32_t skip_left{0};
    uint32_t last_frame{0};
    uint32_t bk_track_idx{0};
    uint32_t bk_track_id{0};
    uint64_t last_unlock_ms{0};
    float lim_gain{1.0f};
    std::atomic<bool> eof{false};
};

static TvSlot g_tv_slots[MAX_TV_SLOTS];

typedef int (*BinkSoundOpenFn)(void *bs, uint32_t freq, uint32_t chans, uint32_t flags, void *bink);
static BinkSoundOpenFn g_orig_bink_sound_open = nullptr;

static inline uint64_t tv_now_ms() {
    return GetTickCount64();
}

static inline void tv_wake_decoder() {
    if (g_tv_dec_sleeping.load(std::memory_order_seq_cst)) {
        AcquireSRWLockExclusive(&g_tv_dec_mx);
        WakeConditionVariable(&g_tv_dec_cv);
        ReleaseSRWLockExclusive(&g_tv_dec_mx);
    }
}

static inline void tv_notify_avail() {
    if (g_tv_avail_waiters.load(std::memory_order_acquire) > 0) {
        AcquireSRWLockExclusive(&g_tv_avail_mx);
        WakeAllConditionVariable(&g_tv_avail_cv);
        ReleaseSRWLockExclusive(&g_tv_avail_mx);
    }
}

static bool read_exact_h(HANDLE h, uint64_t off, void *dst, uint32_t sz) {
    uint8_t *p = (uint8_t *)dst;
    uint32_t done = 0;
    while (done < sz) {
        OVERLAPPED ov{};
        ov.Offset = (DWORD)((off + done) & 0xFFFFFFFFu);
        ov.OffsetHigh = (DWORD)((off + done) >> 32);
        DWORD rd = 0;
        if (!ReadFile(h, p + done, sz - done, &rd, &ov) || rd == 0) return false;
        done += rd;
    }
    return true;
}

static void tv_refill(TvSlot &s) {
    uint32_t rem = s.pak_len - s.pak_pos;
    if (rem > 0 && s.pak_pos > 0) memmove(s.pak_buf, s.pak_buf + s.pak_pos, rem);
    s.pak_pos = 0;
    s.pak_len = rem;
    uint32_t left = (s.file_off < s.item.ent.pak_size) ? (s.item.ent.pak_size - s.file_off) : 0;
    uint32_t to_rd = (TV_PAK_WIN - rem < left) ? (TV_PAK_WIN - rem) : left;
    if (to_rd > 0) {
#ifdef MGV_PERF_DIAG
        uint64_t io_t0 = vh_qpc_us();
#endif
        if (read_exact_h(s.item.pak_handle, s.item.ent.pak_offset + s.file_off, s.pak_buf + rem, to_rd)) {
            s.file_off += to_rd;
            s.pak_len += to_rd;
        }
#ifdef MGV_PERF_DIAG
        uint64_t io_dt = vh_qpc_us() - io_t0;
        g_perf.tv_io_cnt.fetch_add(1, std::memory_order_relaxed);
        g_perf.tv_io_us.fetch_add(io_dt, std::memory_order_relaxed);
        perf_update_max(g_perf.tv_max_io_us, io_dt);
#endif
    }
}

static void tv_seek_internal(TvSlot &s, uint64_t target_sample) {
    static const unsigned char k_map4[4] = {0, 1, 2, 3};
    opus_multistream_decoder_init(s.dec, 48000, 4, 2, 2, k_map4);
    if (target_sample >= s.item.ent.total_frames) {
        target_sample = s.item.ent.total_frames ? (s.item.ent.total_frames - 1u) : 0u;
    }
    uint32_t sec = (uint32_t)(target_sample / 48000ULL);
    if (sec >= s.item.ent.seek_count) sec = s.item.ent.seek_count ? (s.item.ent.seek_count - 1u) : 0u;
    uint32_t pkt_off = 0;
    if (s.item.ent.seek_count > 0) {
        read_exact_h(s.item.pak_handle, (uint64_t)s.item.ent.seek_table_offset + (uint64_t)sec * 4ULL, &pkt_off, 4);
    }
    s.file_off = pkt_off;
    s.pak_pos = 0;
    s.pak_len = 0;
    s.eof.store(false, std::memory_order_release);
    s.skip_left = (sec == 0) ? s.item.ent.preskip : 0u;
    s.produced.store((uint64_t)sec * 48000ULL, std::memory_order_release);
}

static DWORD WINAPI tv_decoder_thread_fn(LPVOID) {
#ifdef MGV_PERF_DIAG
    perf_register_self_thread(g_perf.h_tv_dec_thread);
#endif
    int16_t *pcm_tmp = (int16_t *)VirtualAlloc(nullptr, 5760 * 4 * sizeof(int16_t), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!pcm_tmp) {
        vh_log("tv_hook: ERROR failed to allocate pcm_tmp");
        return 0;
    }
    while (true) {
        bool did_work = false;
        for (uint32_t i = 0; i < MAX_TV_SLOTS; i++) {
            TvSlot &s = g_tv_slots[i];
            if (!s.active.load(std::memory_order_acquire) || s.is_aux || !s.dec || !s.ring || !s.pak_buf) continue;

            uint64_t req = s.seek_req.exchange(UINT64_MAX, std::memory_order_acq_rel);
            if (req != UINT64_MAX) {
                AcquireSRWLockExclusive(&g_tv_lock);
                if (s.active.load(std::memory_order_relaxed) && !s.is_aux) {
                    tv_seek_internal(s, req);
                }
                ReleaseSRWLockExclusive(&g_tv_lock);
                did_work = true;
            }

            if (s.eof.load(std::memory_order_acquire)) continue;
            uint64_t gen = s.generation.load(std::memory_order_acquire);
            uint64_t rpos = s.read_pos.load(std::memory_order_acquire);
            uint64_t prod = s.produced.load(std::memory_order_relaxed);

            int pkts = 0;
            while (pkts < 16 && !s.eof.load(std::memory_order_relaxed)) {
                if (s.generation.load(std::memory_order_acquire) != gen) break;
                if (s.seek_req.load(std::memory_order_acquire) != UINT64_MAX) break;
                if (prod >= rpos && (prod - rpos + 5760ULL > TV_RING_CAP)) break;

                if (s.pak_pos + 2 > s.pak_len) tv_refill(s);
                if (s.pak_pos + 2 > s.pak_len) { s.eof.store(true, std::memory_order_release); tv_notify_avail(); break; }
                uint16_t plen = (uint16_t)(s.pak_buf[s.pak_pos] | (s.pak_buf[s.pak_pos + 1] << 8));
                if (plen == 0 || plen > TV_PAK_WIN - 2) { s.eof.store(true, std::memory_order_release); tv_notify_avail(); break; }
                if (s.pak_pos + 2 + plen > s.pak_len) tv_refill(s);
                if (s.pak_pos + 2 + plen > s.pak_len) { s.eof.store(true, std::memory_order_release); tv_notify_avail(); break; }

                int ns = opus_multistream_decode(s.dec, s.pak_buf + s.pak_pos + 2, plen, pcm_tmp, 5760, 0);
                s.pak_pos += 2 + plen;
                if (ns <= 0) continue;

                int start = 0;
                if (s.skip_left > 0) {
                    if ((uint32_t)ns <= s.skip_left) { s.skip_left -= (uint32_t)ns; continue; }
                    start = (int)s.skip_left;
                    s.skip_left = 0;
                }
                if (s.generation.load(std::memory_order_acquire) != gen) break;
                for (int k = start; k < ns; k++) {
                    uint32_t wi = (uint32_t)(prod & TV_RING_MASK);
                    s.ring[wi * 4 + 0] = pcm_tmp[k * 4 + 0];
                    s.ring[wi * 4 + 1] = pcm_tmp[k * 4 + 1];
                    s.ring[wi * 4 + 2] = pcm_tmp[k * 4 + 2];
                    s.ring[wi * 4 + 3] = pcm_tmp[k * 4 + 3];
                    prod++;
                }
                s.produced.store(prod, std::memory_order_release);
                tv_notify_avail();
                pkts++;
                did_work = true;
#ifdef MGV_PERF_DIAG
                g_perf.tv_dec_pkts.fetch_add(1, std::memory_order_relaxed);
#endif
            }
        }
#ifdef MGV_PERF_DIAG
        {
            uint32_t act = 0;
            for (uint32_t d = 0; d < MAX_TV_DECODERS; d++) if (g_tv_dec_pool[d].in_use) act++;
            g_perf.tv_active_decs.store(act, std::memory_order_relaxed);
        }
#endif
        if (!did_work) {
            AcquireSRWLockExclusive(&g_tv_dec_mx);
            g_tv_dec_sleeping.store(true, std::memory_order_seq_cst);
            bool more = false;
            bool any_active_tv = false;
            for (uint32_t i = 0; i < MAX_TV_SLOTS; i++) {
                TvSlot &s = g_tv_slots[i];
                if (!s.active.load(std::memory_order_acquire) || s.is_aux || !s.dec || !s.ring || !s.pak_buf) continue;
                any_active_tv = true;
                if (s.seek_req.load(std::memory_order_acquire) != UINT64_MAX) {
                    more = true;
                    break;
                }
                if (!s.eof.load(std::memory_order_acquire)) {
                    uint64_t rpos = s.read_pos.load(std::memory_order_acquire);
                    uint64_t prod = s.produced.load(std::memory_order_relaxed);
                    if (prod < rpos || (prod - rpos <= (TV_RING_CAP >> 1))) {
                        more = true;
                        break;
                    }
                }
            }
            if (!more) {
                DWORD wait_ms = any_active_tv ? 200u : INFINITE;
                SleepConditionVariableSRW(&g_tv_dec_cv, &g_tv_dec_mx, wait_ms, 0);
#ifdef MGV_PERF_DIAG
                g_perf.tv_dec_wakeups.fetch_add(1, std::memory_order_relaxed);
#endif
            }
            g_tv_dec_sleeping.store(false, std::memory_order_release);
            ReleaseSRWLockExclusive(&g_tv_dec_mx);
        }
    }
    return 0;
}

static inline int16_t clamp_s16(float x) {
    if (x > 32767.0f) return 32767;
    if (x < -32768.0f) return -32768;
    return (int16_t)x;
}

static uint64_t bink_frame_to_sample(const void *bink, uint32_t frame_num) {
    if (!bink || frame_num <= 1) return 0ULL;
    const uint32_t *bu32 = (const uint32_t *)bink;
    uint32_t fps_n = bu32[0x14 / 4];
    uint32_t fps_d = bu32[0x18 / 4];
    if (fps_n == 0 || fps_d == 0) return 0ULL;
    return (uint64_t)(frame_num - 1u) * 48000ULL * (uint64_t)fps_d / (uint64_t)fps_n;
}

static int32_t hook_bs_pause(void *bs, int32_t resume) {
    int32_t (*orig)(void *, int32_t) = nullptr;
    AcquireSRWLockExclusive(&g_tv_lock);
    for (uint32_t i = 0; i < MAX_TV_SLOTS; i++) {
        if (g_tv_slots[i].active.load(std::memory_order_relaxed) && g_tv_slots[i].bs == bs) {
            if (!g_tv_slots[i].is_aux && resume != 0) g_tv_slots[i].need_resync = true;
            orig = g_tv_slots[i].orig_pause;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_tv_lock);
    return orig ? orig(bs, resume) : 1;
}

static bool tv_acquire_decoder_locked(TvSlot *slot, uint64_t now_ms) {
    if (slot->dec_buf_idx >= 0) return true;
    int db = -1;
    for (int d = 0; d < (int)MAX_TV_DECODERS; d++) {
        if (!g_tv_dec_pool[d].in_use) { db = d; break; }
    }
    if (db < 0) {
        TvSlot *victim = nullptr;
        uint64_t oldest_ms = UINT64_MAX;
        for (uint32_t i = 0; i < MAX_TV_SLOTS; i++) {
            TvSlot &cand = g_tv_slots[i];
            if (&cand == slot || !cand.active.load(std::memory_order_relaxed) || cand.is_aux || cand.dec_buf_idx < 0) continue;
            if (now_ms > cand.last_unlock_ms && (now_ms - cand.last_unlock_ms) > 1000ULL && cand.last_unlock_ms < oldest_ms) {
                oldest_ms = cand.last_unlock_ms;
                victim = &cand;
            }
        }
        if (victim) {
            victim->generation.fetch_add(1, std::memory_order_acq_rel);
            db = victim->dec_buf_idx;
            victim->dec_buf_idx = -1;
            victim->dec = nullptr;
            victim->ring = nullptr;
            victim->pak_buf = nullptr;
            victim->need_resync = true;
            g_tv_dec_pool[db].in_use = false;
        }
    }
    if (db < 0) return false;
    TvDecBuf &buf = g_tv_dec_pool[db];
    if (!buf.ring) buf.ring = (int16_t *)VirtualAlloc(nullptr, TV_RING_CAP * 4 * sizeof(int16_t), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!buf.pak_buf) buf.pak_buf = (uint8_t *)VirtualAlloc(nullptr, TV_PAK_WIN, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!buf.dec) {
        int dsz = opus_multistream_decoder_get_size(2, 2);
        buf.dec = (OpusMSDecoder *)VirtualAlloc(nullptr, (size_t)dsz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    }
    if (!buf.ring || !buf.pak_buf || !buf.dec) return false;
    buf.in_use = true;
    slot->dec_buf_idx = db;
    slot->ring = buf.ring;
    slot->pak_buf = buf.pak_buf;
    slot->dec = buf.dec;
    uint32_t cur_frame = slot->bink ? *(const uint32_t *)((const uint8_t *)slot->bink + 0x0C) : 0u;
    uint64_t init_s = bink_frame_to_sample(slot->bink, cur_frame);
    slot->generation.fetch_add(1, std::memory_order_acq_rel);
    slot->read_pos.store(init_s, std::memory_order_release);
    slot->produced.store(init_s, std::memory_order_release);
    slot->seek_req.store(init_s, std::memory_order_release);
    slot->eof.store(false, std::memory_order_release);
    slot->last_frame = cur_frame;
    slot->need_resync = false;
    slot->lim_gain = 1.0f;
    tv_wake_decoder();
    vh_log("tv_hook: active sig=0x%llx dec=%d frame=%u",
           (unsigned long long)slot->item.ent.sig_hash64, db, cur_frame);
    return true;
}

static uint32_t hook_bs_unlock(void *bs, uint32_t filled_bytes) {
#ifdef MGV_PERF_DIAG
    uint64_t unl_t0 = vh_qpc_us();
    g_perf.tv_unlocks.fetch_add(1, std::memory_order_relaxed);
#endif
    AcquireSRWLockExclusive(&g_tv_lock);
    TvSlot *slot = nullptr;
    for (uint32_t i = 0; i < MAX_TV_SLOTS; i++) {
        if (g_tv_slots[i].active.load(std::memory_order_relaxed) && g_tv_slots[i].bs == bs) {
            slot = &g_tv_slots[i];
            break;
        }
    }
    if (!slot) {
        ReleaseSRWLockExclusive(&g_tv_lock);
        return 0;
    }
    uint64_t now_ms = tv_now_ms();
    slot->last_unlock_ms = now_ms;
    uint32_t (*orig_unlock)(void *, uint32_t) = slot->orig_unlock;
    bool is_aux = slot->is_aux;

    if (filled_bytes > 0 && g_vh.enabled.load(std::memory_order_relaxed)) {
        int32_t locked_idx = *(const int32_t *)((const uint8_t *)bs + 0x84);
        uint32_t chunk_sz = *(const uint32_t *)((const uint8_t *)bs + 0x98);
        uint8_t *staging = *(uint8_t *const *)((const uint8_t *)bs + 0xA4);
        if (locked_idx >= 0 && locked_idx < 16 && staging && chunk_sz >= filled_bytes) {
            int16_t *pcm = (int16_t *)(staging + (size_t)locked_idx * (size_t)chunk_sz);
            uint32_t n_frames = filled_bytes / 4u;
            float g_en = g_vh.gain_en.load(std::memory_order_relaxed);
            float g_ru = g_vh.gain_ru.load(std::memory_order_relaxed);

            if (is_aux) {
                if (g_en < 0.999f) {
                    for (uint32_t k = 0; k < n_frames * 2u; k++) {
                        pcm[k] = clamp_s16((float)pcm[k] * g_en);
                    }
                }
            } else {
                bool first_dec = (slot->dec_buf_idx < 0);
                if (first_dec && !tv_acquire_decoder_locked(slot, now_ms)) {
                    static uint32_t s_nodec_logged = 0;
                    if (s_nodec_logged < 8) {
                        s_nodec_logged++;
                        vh_log("tv_hook: WARN no decoder for sig=0x%llx", (unsigned long long)slot->item.ent.sig_hash64);
                    }
                } else {
                uint32_t cur_frame = slot->bink ? *(const uint32_t *)((const uint8_t *)slot->bink + 0x0C) : 0u;
                bool jumped = slot->need_resync ||
                              (cur_frame > 0 && slot->last_frame > 0 &&
                               (cur_frame + 2u < slot->last_frame || cur_frame > slot->last_frame + 45u));
                if (jumped) {
                    slot->need_resync = false;
                    uint64_t target_s = bink_frame_to_sample(slot->bink, cur_frame);
                    uint64_t cur_rpos = slot->read_pos.load(std::memory_order_relaxed);
                    long long diff = (long long)target_s - (long long)cur_rpos;
                    if (diff < -24000LL || diff > 24000LL) {
                        slot->generation.fetch_add(1, std::memory_order_acq_rel);
                        slot->read_pos.store(target_s, std::memory_order_release);
                        slot->seek_req.store(target_s, std::memory_order_release);
                        tv_wake_decoder();
                    }
                }
                if (cur_frame > 0) slot->last_frame = cur_frame;

                uint64_t rpos = slot->read_pos.load(std::memory_order_relaxed);
                uint64_t need_end = rpos + n_frames;
                uint64_t prod = slot->produced.load(std::memory_order_acquire);
                if (prod < need_end && !slot->eof.load(std::memory_order_acquire)) {
#ifdef MGV_PERF_DIAG
                    uint64_t tvw_t0 = vh_qpc_us();
                    g_perf.tv_wait_cnt.fetch_add(1, std::memory_order_relaxed);
#endif
                    uint64_t wait_gen = slot->generation.load(std::memory_order_relaxed);
                    g_tv_avail_waiters.fetch_add(1, std::memory_order_acq_rel);
                    tv_wake_decoder();
                    uint64_t t_end = vh_qpc_us() + (first_dec ? 4000ULL : 1500ULL);
                    ReleaseSRWLockExclusive(&g_tv_lock);
                    AcquireSRWLockExclusive(&g_tv_avail_mx);
                    while (vh_qpc_us() < t_end &&
                           slot->active.load(std::memory_order_acquire) &&
                           slot->generation.load(std::memory_order_acquire) == wait_gen &&
                           slot->produced.load(std::memory_order_acquire) < need_end &&
                           !slot->eof.load(std::memory_order_acquire)) {
                        SleepConditionVariableSRW(&g_tv_avail_cv, &g_tv_avail_mx, 1, 0);
                    }
                    ReleaseSRWLockExclusive(&g_tv_avail_mx);
                    g_tv_avail_waiters.fetch_sub(1, std::memory_order_release);
#ifdef MGV_PERF_DIAG
                    g_perf.tv_wait_us.fetch_add(vh_qpc_us() - tvw_t0, std::memory_order_relaxed);
#endif
                    AcquireSRWLockExclusive(&g_tv_lock);
                    if (!slot->active.load(std::memory_order_relaxed) || slot->bs != bs ||
                        slot->generation.load(std::memory_order_relaxed) != wait_gen || !slot->ring) {
                        ReleaseSRWLockExclusive(&g_tv_lock);
                        return orig_unlock ? orig_unlock(bs, filled_bytes) : 0;
                    }
                    prod = slot->produced.load(std::memory_order_acquire);
                }

                for (uint32_t k = 0; k < n_frames; k++) {
                    uint64_t pos = rpos + k;
                    if (pos < prod) {
                        uint32_t ri = (uint32_t)(pos & TV_RING_MASK);
                        float oL = (float)pcm[k * 2 + 0];
                        float oR = (float)pcm[k * 2 + 1];
                        float bL = (float)slot->ring[ri * 4 + 0];
                        float bR = (float)slot->ring[ri * 4 + 1];
                        float rL = (float)slot->ring[ri * 4 + 2];
                        float rR = (float)slot->ring[ri * 4 + 3];
                        float outL = oL * g_en + bL * (1.0f - g_en) + rL * g_ru;
                        float outR = oR * g_en + bR * (1.0f - g_en) + rR * g_ru;
                        float pkL = (outL < 0.0f) ? -outL : outL;
                        float pkR = (outR < 0.0f) ? -outR : outR;
                        float pk = (pkR > pkL) ? pkR : pkL;
                        float lg = slot->lim_gain;
                        if (pk * lg > 31200.0f) {
                            lg = 31200.0f / pk;
                        } else if (lg < 1.0f) {
                            lg += (1.0f - lg) * 0.0005f;
                            if (lg > 0.9999f) lg = 1.0f;
                        }
                        slot->lim_gain = lg;
                        pcm[k * 2 + 0] = clamp_s16(outL * lg);
                        pcm[k * 2 + 1] = clamp_s16(outR * lg);
                    } else if (g_en < 0.999f && !slot->eof.load(std::memory_order_relaxed)) {
                        pcm[k * 2 + 0] = clamp_s16((float)pcm[k * 2 + 0] * g_en);
                        pcm[k * 2 + 1] = clamp_s16((float)pcm[k * 2 + 1] * g_en);
                    }
                }
                uint64_t next_rpos = rpos + n_frames;
                slot->read_pos.store(next_rpos, std::memory_order_release);
                if (!slot->eof.load(std::memory_order_relaxed) && prod < next_rpos + (TV_RING_CAP >> 1)) {
                    tv_wake_decoder();
                }
                }
            }
        }
    }
    ReleaseSRWLockExclusive(&g_tv_lock);
#ifdef MGV_PERF_DIAG
    {
        uint64_t unl_dt = vh_qpc_us() - unl_t0;
        g_perf.tv_unlock_us.fetch_add(unl_dt, std::memory_order_relaxed);
        perf_update_max(g_perf.tv_max_unlock_us, unl_dt);
    }
#endif
    return orig_unlock ? orig_unlock(bs, filled_bytes) : 0;
}

static void hook_bs_close(void *bs) {
    void (*orig)(void *) = nullptr;
    AcquireSRWLockExclusive(&g_tv_lock);
    for (uint32_t i = 0; i < MAX_TV_SLOTS; i++) {
        if (g_tv_slots[i].active.load(std::memory_order_relaxed) && g_tv_slots[i].bs == bs) {
            orig = g_tv_slots[i].orig_close;
            g_tv_slots[i].generation.fetch_add(1, std::memory_order_acq_rel);
            g_tv_slots[i].active.store(false, std::memory_order_release);
            g_tv_slots[i].is_aux = false;
            g_tv_slots[i].need_resync = false;
            g_tv_slots[i].bs = nullptr;
            if (g_tv_slots[i].dec_buf_idx >= 0 && g_tv_slots[i].dec_buf_idx < (int)MAX_TV_DECODERS) {
                g_tv_dec_pool[g_tv_slots[i].dec_buf_idx].in_use = false;
            }
            g_tv_slots[i].dec_buf_idx = -1;
            g_tv_slots[i].dec = nullptr;
            g_tv_slots[i].ring = nullptr;
            g_tv_slots[i].pak_buf = nullptr;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_tv_lock);
    if (orig) orig(bs);
}

static const LoadedTvEntry *find_tv_entry(uint64_t sig) {
    uint32_t lo = 0, hi = g_tv_count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        uint64_t mh = g_tv_entries[mid].ent.sig_hash64;
        if (mh == sig) return &g_tv_entries[mid];
        if (mh < sig) lo = mid + 1;
        else hi = mid;
    }
    return nullptr;
}

static int hook_BinkSoundOpen(void *bs, uint32_t freq, uint32_t chans, uint32_t flags, void *bink) {
#ifdef MGV_PERF_DIAG
    g_perf.tv_opens.fetch_add(1, std::memory_order_relaxed);
#endif
    int ok = g_orig_bink_sound_open ? g_orig_bink_sound_open(bs, freq, chans, flags, bink) : 0;
    if (!ok || !bink || chans != 2 || freq != 48000 || g_tv_count == 0) return ok;

    const uint32_t *bu32 = (const uint32_t *)bink;
    uint32_t w = bu32[0], h = bu32[1], frames = bu32[2], ntracks = bu32[0x38 / 4];
    const uint64_t *fo64 = *(const uint64_t *const *)((const uint8_t *)bink + 0x1C8);
    if (!fo64 || frames < 2) return ok;
    uint64_t sig = hash_bink_sig_64(frames, w, h, ntracks,
                                    (uint32_t)(fo64[0] & ~3ULL),
                                    (uint32_t)(fo64[1] & ~3ULL));
    const LoadedTvEntry *found = find_tv_entry(sig);
    if (!found) {
        static uint32_t s_unmatched_logged = 0;
        if (s_unmatched_logged < 16) {
            s_unmatched_logged++;
            vh_log("tv_hook: unmatched sig=0x%llx frames=%u (%ux%u) ntr=%u",
                   (unsigned long long)sig, frames, w, h, ntracks);
        }
        return ok;
    }

    uint32_t nopen = *(const uint32_t *)((const uint8_t *)bink + 0x12C);
    const uint8_t *bs_base = *(const uint8_t *const *)((const uint8_t *)bink + 0x1B8);
    uint32_t open_idx = (bs_base && (const uint8_t *)bs >= bs_base)
                            ? (uint32_t)(((const uint8_t *)bs - bs_base) / 0x1C0u)
                            : 0u;
    const int32_t *open_tids = *(const int32_t *const *)((const uint8_t *)bink + 0xC8);
    uint32_t bk_track_idx = open_idx;
    if (open_tids && vh_is_readable(open_tids, (open_idx + 1u) * 4u) && open_idx < (nopen ? nopen : 1u)) {
        int32_t ti = open_tids[open_idx];
        if (ti >= 0 && (uint32_t)ti < ntracks) bk_track_idx = (uint32_t)ti;
    }
    const uint32_t *all_track_ids = *(const uint32_t *const *)((const uint8_t *)bink + 0x1F0);
    uint32_t bk_track_id = (all_track_ids && vh_is_readable(all_track_ids, (bk_track_idx + 1u) * 4u) && bk_track_idx < ntracks)
                               ? all_track_ids[bk_track_idx]
                               : bk_track_idx;

    AcquireSRWLockExclusive(&g_tv_lock);
    bool has_primary_for_bink = false;
    if (nopen > 1) {
        for (uint32_t i = 0; i < MAX_TV_SLOTS; i++) {
            if (g_tv_slots[i].active.load(std::memory_order_relaxed) &&
                g_tv_slots[i].bink == bink &&
                g_tv_slots[i].bs != bs &&
                !g_tv_slots[i].is_aux) {
                has_primary_for_bink = true;
                break;
            }
        }
    }
    bool is_aux = has_primary_for_bink;
    TvSlot *slot = nullptr;
    for (uint32_t i = 0; i < MAX_TV_SLOTS; i++) {
        if (g_tv_slots[i].active.load(std::memory_order_relaxed) && g_tv_slots[i].bs == bs) {
            slot = &g_tv_slots[i];
            break;
        }
    }
    if (!slot) {
        for (uint32_t i = 0; i < MAX_TV_SLOTS; i++) {
            if (!g_tv_slots[i].active.load(std::memory_order_relaxed)) { slot = &g_tv_slots[i]; break; }
        }
    }
    if (!slot) {
        vh_log("tv_hook: WARN no free TvSlot for sig=0x%llx", (unsigned long long)sig);
    } else {
        slot->generation.fetch_add(1, std::memory_order_acq_rel);
        slot->is_aux = is_aux;
        slot->need_resync = false;
        slot->last_frame = 0;
        slot->bk_track_idx = bk_track_idx;
        slot->bk_track_id = bk_track_id;
        slot->last_unlock_ms = tv_now_ms();
        slot->bs = bs;
        slot->bink = bink;
        slot->item = *found;
        slot->orig_unlock = *(uint32_t (**)(void *, uint32_t))((uint8_t *)bs + 0x180);
        slot->orig_pause = *(int32_t (**)(void *, int32_t))((uint8_t *)bs + 0x1A0);
        slot->orig_close = *(void (**)(void *))((uint8_t *)bs + 0x1A8);
        *(void **)((uint8_t *)bs + 0x180) = (void *)&hook_bs_unlock;
        if (!is_aux) {
            *(void **)((uint8_t *)bs + 0x1A0) = (void *)&hook_bs_pause;
            slot->read_pos.store(0, std::memory_order_release);
            slot->produced.store(0, std::memory_order_release);
            slot->seek_req.store(UINT64_MAX, std::memory_order_release);
            slot->eof.store(false, std::memory_order_release);
            vh_log("tv_hook: open sig=0x%llx bink=%p frames=%u (%ux%u) nopen=%u ti=%u/%u (id=%u)",
                   (unsigned long long)sig, bink, frames, w, h, nopen, bk_track_idx, ntracks, bk_track_id);
        } else {
            vh_log("tv_hook: open_aux sig=0x%llx bink=%p frames=%u nopen=%u ti=%u/%u (id=%u)",
                   (unsigned long long)sig, bink, frames, nopen, bk_track_idx, ntracks, bk_track_id);
        }
        *(void **)((uint8_t *)bs + 0x1A8) = (void *)&hook_bs_close;
        slot->active.store(true, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_tv_lock);
    return ok;
}

static uint64_t find_bink_dll_base(uint64_t expected_sound_open) {
    uint8_t *p = (uint8_t *)0x10000;
    MEMORY_BASIC_INFORMATION mbi;
    uint64_t fallback = 0;
    while (VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi)) {
        if (mbi.State == MEM_COMMIT && mbi.AllocationBase == mbi.BaseAddress) {
            uint64_t base = (uint64_t)mbi.BaseAddress;
            if (vh_is_readable((void *)base, 0x400)) {
                const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
                if (dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 && dos->e_lfanew <= 0x1000) {
                    const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(base + dos->e_lfanew);
                    if (vh_is_readable(nt, sizeof(*nt)) && nt->Signature == IMAGE_NT_SIGNATURE &&
                        nt->OptionalHeader.SizeOfImage == 0x44000 && nt->FileHeader.TimeDateStamp == 0x63E342E6) {
                        const uint64_t *p_g_open = (const uint64_t *)(base + 0x3ED88ULL);
                        if (expected_sound_open && vh_is_readable(p_g_open, 8) && *p_g_open == expected_sound_open) {
                            return base;
                        }
                        if (mbi.Type == MEM_IMAGE || !fallback) fallback = base;
                    }
                }
            }
        }
        uint8_t *next = (uint8_t *)mbi.BaseAddress + mbi.RegionSize;
        if (next <= p) break;
        p = next;
    }
    return fallback;
}

static int cmp_tv_entry(const void *a, const void *b) {
    uint64_t ha = ((const LoadedTvEntry *)a)->ent.sig_hash64;
    uint64_t hb = ((const LoadedTvEntry *)b)->ent.sig_hash64;
    return (ha < hb) ? -1 : ((ha > hb) ? 1 : 0);
}

void vh_init_tv_hook() {
    uint32_t cap = 0;
    for (uint32_t n = 1; n <= MAX_TV_PAKS; n++) {
        wchar_t p[MAX_PATH];
        _snwprintf_s(p, MAX_PATH, _TRUNCATE, L"%s\\tv_patch_%03u.pak", g_vh.mod_dir, n);
        HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
        g_tv_fds[n] = h;
        if (h == INVALID_HANDLE_VALUE) continue;
        TvPakHeader hdr{};
        if (!read_exact_h(h, 0, &hdr, sizeof(hdr)) || memcmp(hdr.magic, "MGVT", 4) != 0 || hdr.version != 1 || hdr.entry_count == 0) {
            CloseHandle(h);
            g_tv_fds[n] = INVALID_HANDLE_VALUE;
            continue;
        }
        TvPakEntry *tmp = (TvPakEntry *)malloc((size_t)hdr.entry_count * sizeof(TvPakEntry));
        if (!tmp || !read_exact_h(h, sizeof(TvPakHeader), tmp, hdr.entry_count * (uint32_t)sizeof(TvPakEntry))) {
            free(tmp);
            CloseHandle(h);
            g_tv_fds[n] = INVALID_HANDLE_VALUE;
            continue;
        }
        if (g_tv_count + hdr.entry_count > cap) {
            cap = g_tv_count + hdr.entry_count + 64;
            g_tv_entries = (LoadedTvEntry *)realloc(g_tv_entries, (size_t)cap * sizeof(LoadedTvEntry));
        }
        for (uint32_t i = 0; i < hdr.entry_count; i++) {
            bool replaced = false;
            for (uint32_t j = 0; j < g_tv_count; j++) {
                if (g_tv_entries[j].ent.sig_hash64 == tmp[i].sig_hash64) {
                    g_tv_entries[j].ent = tmp[i];
                    g_tv_entries[j].pak_handle = h;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) {
                g_tv_entries[g_tv_count].ent = tmp[i];
                g_tv_entries[g_tv_count].pak_handle = h;
                g_tv_count++;
            }
        }
        free(tmp);
        vh_log("tv_hook: loaded tv_patch_%03u.pak (%u entries)", n, hdr.entry_count);
    }
    if (g_tv_count == 0) return;
    qsort(g_tv_entries, g_tv_count, sizeof(LoadedTvEntry), cmp_tv_entry);

    static const uint8_t k_sys_open_sig[12] = {
        0x48, 0x8d, 0x05, 0x39, 0x40, 0xb8, 0xfb, 0xc3, 0xcc, 0xcc, 0xcc, 0xcc
    };
    static const uint8_t k_sound_open_sig[8] = {
        0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53
    };
    uint8_t *sys_open_fn = (uint8_t *)(g_vh.img_base + 0x5F172C0ULL);
    uint8_t *sound_open_fn = (uint8_t *)(g_vh.img_base + 0x1A9B300ULL);
    if (!vh_is_readable(sys_open_fn, 12) || !vh_is_readable(sound_open_fn, 8) ||
        memcmp(sys_open_fn, k_sys_open_sig, 12) != 0 ||
        memcmp(sound_open_fn, k_sound_open_sig, 8) != 0) {
        vh_log("tv_hook: signature mismatch at 0x5F172C0/0x1A9B300, hook skipped");
        return;
    }

    g_orig_bink_sound_open = (BinkSoundOpenFn)sound_open_fn;

    DWORD old_prot = 0;
    if (!VirtualProtect(sys_open_fn, 16, PAGE_EXECUTE_READWRITE, &old_prot)) {
        vh_log("tv_hook: VirtualProtect failed on 0x5F172C0 (%lu)", GetLastError());
        return;
    }
    uint8_t stub[12];
    stub[0] = 0x48;
    stub[1] = 0xB8; // movabs rax, imm64
    uint64_t target_addr = (uint64_t)&hook_BinkSoundOpen;
    memcpy(&stub[2], &target_addr, 8);
    stub[10] = 0xC3; // ret
    stub[11] = 0xCC; // int3
    memcpy(sys_open_fn, stub, sizeof(stub));
    DWORD tmp_prot = 0;
    VirtualProtect(sys_open_fn, 16, old_prot, &tmp_prot);
    FlushInstructionCache(GetCurrentProcess(), sys_open_fn, 16);

    uint64_t bink_base = find_bink_dll_base((uint64_t)sound_open_fn);
    if (bink_base) {
        uint64_t *p_g_open = (uint64_t *)(bink_base + 0x3ED88ULL);
        if (vh_is_readable(p_g_open, 8) && *p_g_open == (uint64_t)sound_open_fn) {
            vh_patch_qword(p_g_open, target_addr);
        }
    }

    HANDLE th = CreateThread(nullptr, 256 * 1024, tv_decoder_thread_fn, nullptr, 0, nullptr);
    if (th) {
        SetThreadPriority(th, THREAD_PRIORITY_ABOVE_NORMAL);
        CloseHandle(th);
    }
    vh_log("tv_hook: active (%u total entries, patched BinkSoundSysOpen)", g_tv_count);
}
