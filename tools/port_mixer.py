src = open(r"F:\Dubbing\GTA VI\tools\voice_hook\src\voice_mixer.cpp", encoding="utf-8").read()
cp = open(r"F:\Dubbing\GTA VI\tools\voice_hook\src\voice_pak.h", encoding="utf-8").read()
def rep(old, new, count=1):
    global src
    n = src.count(old)
    assert n >= 1 and (count == 0 or n == count), (old[:60], n)
    src = src.replace(old, new)

rep('''#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" int sceKernelAvailableFlexibleMemorySize(size_t *sizeOut);
''', '''#include <math.h>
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
''')
rep('''static void *vh_heap_alloc(size_t bytes) {
    void *p = calloc(1, bytes);
    if (p) return p;
    size_t len = (bytes + 0x3FFFULL) & ~0x3FFFULL;
    p = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return (p == MAP_FAILED) ? nullptr : p;
}''', '''static void *vh_heap_alloc(size_t bytes) {
    return VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}''')
rep('static int g_idx_fd = -1;', 'static vh_fd g_idx_fd = VH_BAD_FD;\nstatic HANDLE g_idx_map = nullptr;\nstatic const VoiceIdxEntry *g_idx_entries = nullptr;')
rep('static int g_pak_fd = -1;', 'static vh_fd g_pak_fd = VH_BAD_FD;')
rep('static int g_patch_fds[MAX_PATCH_PAKS + 1];', 'static vh_fd g_patch_fds[MAX_PATCH_PAKS + 1];')
rep('''static inline int pak_fd_for(const VoiceIdxEntry &e) {''', '''static inline vh_fd pak_fd_for(const VoiceIdxEntry &e) {''')
rep('''    return (n <= MAX_PATCH_PAKS) ? g_patch_fds[n] : -1;''', '''    return (n <= MAX_PATCH_PAKS) ? g_patch_fds[n] : VH_BAD_FD;''')
rep('''static pthread_mutex_t g_dec_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_dec_cv = PTHREAD_COND_INITIALIZER;''', '''static SRWLOCK g_dec_mx = SRWLOCK_INIT;
static CONDITION_VARIABLE g_dec_cv = CONDITION_VARIABLE_INIT;''')
rep('''static pthread_mutex_t g_avail_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_avail_cv = PTHREAD_COND_INITIALIZER;''', '''static SRWLOCK g_avail_mx = SRWLOCK_INIT;
static CONDITION_VARIABLE g_avail_cv = CONDITION_VARIABLE_INIT;''')
rep('''        pthread_mutex_lock(&g_avail_mx);
        pthread_cond_broadcast(&g_avail_cv);
        pthread_mutex_unlock(&g_avail_mx);''', '''        AcquireSRWLockExclusive(&g_avail_mx);
        WakeAllConditionVariable(&g_avail_cv);
        ReleaseSRWLockExclusive(&g_avail_mx);''')
rep('''        pthread_mutex_lock(&g_dec_mx);
        pthread_cond_signal(&g_dec_cv);
        pthread_mutex_unlock(&g_dec_mx);''', '''        AcquireSRWLockExclusive(&g_dec_mx);
        WakeConditionVariable(&g_dec_cv);
        ReleaseSRWLockExclusive(&g_dec_mx);''')
# On PC, memory-map voices.idx for zero-syscall in-memory binary search
i_fe0 = src.index('static bool find_entry(uint64_t h, VoiceIdxEntry &out_entry) {')
i_fe1 = src.index('static bool read_exact_fd(int fd')
src = src[:i_fe0] + r'''static bool find_entry(uint64_t h, VoiceIdxEntry &out_entry) {
    if (g_idx_count == 0) return false;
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
    if (g_idx_fd == VH_BAD_FD || !g_idx_dir || !bloom_may_contain(h)) return false;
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

''' + src[i_fe1:]
# read_exact_fd + load_pak_from_dir: rewrite whole block
i0 = src.index('static bool read_exact_fd(int fd')
i1 = src.index('static void refill_pak_window')
src = src[:i0] + r'''static bool read_exact_fd(vh_fd fd, void *dst, size_t n) {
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
        if (!g_idx_entries) {
            g_idx_blocks = (hdr.count + IDX_BLOCK_ENTRIES - 1u) / IDX_BLOCK_ENTRIES;
            static const uint32_t k_bloom_tiers[] = {1u << 25, 1u << 23, 1u << 19};
            for (uint32_t bits : k_bloom_tiers) {
                g_bloom = (uint8_t *)vh_heap_alloc(bits >> 3);
                if (g_bloom) {
                    g_bloom_bits = bits;
                    g_bloom_mask = bits - 1u;
                    break;
                }
            }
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
    vh_log("loaded voices.idx (%u entries, %s) and voices.pak",
           g_idx_count, g_idx_entries ? "mmap" : "bloom");
    return true;
}

''' + src[i1:]
rep('''int fd = pak_fd_for(ent);
    if (to_read > 0 && fd >= 0) {
        ssize_t rd = pread(fd, s.pak_buf + rem, to_read, (off_t)ent.pak_offset + s.file_off);''',
    '''vh_fd fd = pak_fd_for(ent);
    if (to_read > 0 && fd != VH_BAD_FD) {
        long long rd = vh_pread(fd, s.pak_buf + rem, to_read, ent.pak_offset + s.file_off);''')
rep('static void *decoder_thread_fn(void *) {', 'static DWORD WINAPI decoder_thread_fn(LPVOID) {')
rep('''        vh_log("ERROR: vh_heap_alloc(pcm_tmp) failed");
        return nullptr;''', '''        vh_log("ERROR: vh_heap_alloc(pcm_tmp) failed");
        return 0;''')
rep('''            vh_log_mem_stats("4_in_game_3000f");
''', '')
rep('''            pthread_mutex_lock(&g_dec_mx);
            g_dec_sleeping.store(true, std::memory_order_release);''', '''            AcquireSRWLockExclusive(&g_dec_mx);
            g_dec_sleeping.store(true, std::memory_order_release);''')
rep('''            if (!more) {
                uint32_t wait_ms = (active_cnt > 0) ? 2u : 50u;
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_nsec += (long)wait_ms * 1000000L;
                if (ts.tv_nsec >= 1000000000L) {
                    ts.tv_sec += 1;
                    ts.tv_nsec -= 1000000000L;
                }
                pthread_cond_timedwait(&g_dec_cv, &g_dec_mx, &ts);
            }
            g_dec_sleeping.store(false, std::memory_order_release);
            pthread_mutex_unlock(&g_dec_mx);''', '''            if (!more) {
                DWORD wait_ms = (active_cnt > 0) ? 2u : 50u;
                SleepConditionVariableSRW(&g_dec_cv, &g_dec_mx, wait_ms, 0);
            }
            g_dec_sleeping.store(false, std::memory_order_release);
            ReleaseSRWLockExclusive(&g_dec_mx);''')
rep('''    }
    return nullptr;
}

void vh_init_mixer() {''', '''    }
    return 0;
}

void vh_init_mixer() {''')
rep('''    load_pak_from_dir(g_vh.mod_dir);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 384 * 1024);
    pthread_t th;
    if (pthread_create(&th, &attr, decoder_thread_fn, nullptr) == 0) {
        pthread_detach(th);
    }
    pthread_attr_destroy(&attr);''', '''    load_pak_from_dir(g_vh.mod_dir);
    HANDLE th = CreateThread(nullptr, 384 * 1024, decoder_thread_fn, nullptr, 0, nullptr);
    if (th) {
        SetThreadPriority(th, THREAD_PRIORITY_NORMAL);
        CloseHandle(th);
    }''')
rep('__builtin_ia32_pause();', 'YieldProcessor();')
rep('''    uint64_t ag = g_vh.audio_globals.load(std::memory_order_acquire);
    if (!ag) {
        vh_try_resolve_audio_globals();
        ag = g_vh.audio_globals.load(std::memory_order_acquire);
        if (!ag) return orig_ret;
    }
    float *mixer_buf = *(float **)(ag + 0x14F0 + 0x28);
    if (!mixer_buf || (uintptr_t)mixer_buf < 0x400000ULL) return orig_ret;
    g_vh.mixer_buf.store((uint64_t)mixer_buf, std::memory_order_relaxed);

    uint32_t max_ch_slots = *(const uint32_t *)(ag + 0x14F0);''', '''    // Xbox build: globals are plain qwords in the image (PS5 found them by vtable scan)
    uint64_t ag = *(const uint64_t *)(g_vh.img_base + rva::AUDIO_GLOBALS_PTR);
    uint64_t pool = *(const uint64_t *)(g_vh.img_base + rva::MIXER_POOL_PTR);
    if (!ag || !pool) return orig_ret;
    float *mixer_buf = *(float **)(pool + 0x28);
    if (!mixer_buf || (uintptr_t)mixer_buf < 0x10000ULL) return orig_ret;

    uint32_t max_ch_slots = *(const uint32_t *)pool;''')
rep('''        vh_log("mixer_pool: slots=%u buf=0x%llx", max_ch_slots, (unsigned long long)(uintptr_t)mixer_buf);''',
    '''        vh_log("mixer_pool: slots=%u buf=0x%llx pool=0x%llx ag=0x%llx (ag+0x14f0=0x%llx) tick=%u",
               max_ch_slots, (unsigned long long)(uintptr_t)mixer_buf, (unsigned long long)pool,
               (unsigned long long)ag, (unsigned long long)(ag + 0x14F0), *(const uint32_t *)(ag + 0x1548));''')
rep('''if (!wp || ((uintptr_t)wp & 7) != 0 || (uintptr_t)wp < 0x400000ULL)''',
    '''if (!wp || ((uintptr_t)wp & 7) != 0 || (uintptr_t)wp < 0x10000ULL)''')
rep('''if (!src || ((uintptr_t)src & 7) != 0 || (uintptr_t)src < 0x400000ULL ||''', '''if (!src || ((uintptr_t)src & 7) != 0 || (uintptr_t)src < 0x10000ULL ||''')
rep('''if (!p18 || (uintptr_t)p18 < 0x400000ULL ||''', '''if (!p18 || (uintptr_t)p18 < 0x10000ULL ||''')
rep('''        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 1500000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_mutex_lock(&g_avail_mx);
        while (true) {
            avail = slot->decoded_samples.load(std::memory_order_acquire);
            sst = slot->state.load(std::memory_order_acquire);
            if (avail >= need_end || sst == 3) break;
            if (pthread_cond_timedwait(&g_avail_cv, &g_avail_mx, &ts) == ETIMEDOUT) {
                avail = slot->decoded_samples.load(std::memory_order_acquire);
                sst = slot->state.load(std::memory_order_acquire);
                break;
            }
        }
        pthread_mutex_unlock(&g_avail_mx);''', '''        uint64_t t_end = vh_qpc_us() + 1500ULL;
        AcquireSRWLockExclusive(&g_avail_mx);
        while (vh_qpc_us() < t_end) {
            avail = slot->decoded_samples.load(std::memory_order_acquire);
            sst = slot->state.load(std::memory_order_acquire);
            if (avail >= need_end || sst == 3) break;
            SleepConditionVariableSRW(&g_avail_cv, &g_avail_mx, 1, 0);
        }
        ReleaseSRWLockExclusive(&g_avail_mx);''')
src = src.replace('#include "voice_pak.h"\n', '#include "voice_pak.h"\n')
open(r"F:\Dubbing\GTA VI\tools\voice_hook_pc\src\mixer.cpp", "w", encoding="utf-8", newline="\n").write(src)
open(r"F:\Dubbing\GTA VI\tools\voice_hook_pc\src\voice_pak.h", "w", encoding="utf-8", newline="\n").write(cp)
print("ok", len(src))
