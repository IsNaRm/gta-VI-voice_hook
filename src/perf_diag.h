#pragma once
#include "common.h"

#ifdef MGV_PERF_DIAG
#include <psapi.h>
#pragma comment(lib, "psapi.lib")

struct PerfDiagCounters {
    // Thread handles (duplicated so GetThreadTimes works safely)
    std::atomic<HANDLE> h_dec_thread{nullptr};
    std::atomic<HANDLE> h_tv_dec_thread{nullptr};
    std::atomic<HANDLE> h_menu_thread{nullptr};

    // Audio mixer hook (vh_hook_WavePlayer_vt27)
    std::atomic<uint64_t> vt27_calls{0};
    std::atomic<uint64_t> vt27_opus_calls{0};
    std::atomic<uint64_t> vt27_total_us{0};
    std::atomic<uint64_t> vt27_max_us{0};
    std::atomic<uint64_t> vt27_slow_200us{0};
    std::atomic<uint64_t> vt27_slow_1ms{0};
    std::atomic<uint64_t> vt27_slow_5ms{0};

    // Mixer tick cadence / microfreeze detector
    std::atomic<uint32_t> last_tick{0};
    std::atomic<uint64_t> last_tick_us{0};
    std::atomic<uint64_t> max_tick_gap_us{0};
    std::atomic<uint64_t> tick_gaps_gt15ms{0};
    std::atomic<uint64_t> tick_gaps_gt50ms{0};

    // Sub-costs inside vt27
    std::atomic<uint64_t> vt27_wait_cnt{0};
    std::atomic<uint64_t> vt27_wait_us{0};
    std::atomic<uint64_t> vt27_max_wait_us{0};

    std::atomic<uint64_t> vt27_hash_cnt{0};
    std::atomic<uint64_t> vt27_hash_bytes{0};
    std::atomic<uint64_t> vt27_hash_us{0};
    std::atomic<uint64_t> vt27_max_hash_us{0};

    std::atomic<uint64_t> vt27_idx_cnt{0};
    std::atomic<uint64_t> vt27_idx_us{0};
    std::atomic<uint64_t> vt27_max_idx_us{0};

    // Voice/Radio decoder thread
    std::atomic<uint64_t> dec_wakeups{0};
    std::atomic<uint64_t> dec_pkts{0};
    std::atomic<uint64_t> dec_skip_pkts{0};
    std::atomic<uint64_t> dec_io_cnt{0};
    std::atomic<uint64_t> dec_io_bytes{0};
    std::atomic<uint64_t> dec_io_us{0};
    std::atomic<uint64_t> dec_max_io_us{0};

    // TV hook
    std::atomic<uint32_t> tv_active_decs{0};
    std::atomic<uint64_t> tv_opens{0};
    std::atomic<uint64_t> tv_unlocks{0};
    std::atomic<uint64_t> tv_unlock_us{0};
    std::atomic<uint64_t> tv_max_unlock_us{0};
    std::atomic<uint64_t> tv_wait_cnt{0};
    std::atomic<uint64_t> tv_wait_us{0};
    std::atomic<uint64_t> tv_dec_wakeups{0};
    std::atomic<uint64_t> tv_dec_pkts{0};
    std::atomic<uint64_t> tv_io_cnt{0};
    std::atomic<uint64_t> tv_io_us{0};
    std::atomic<uint64_t> tv_max_io_us{0};

    // Menu sliders & VirtualQuery syscalls
    std::atomic<uint64_t> vq_calls{0};
    std::atomic<uint64_t> sl_init_calls{0};
    std::atomic<uint64_t> sl_refresh_calls{0};
    std::atomic<uint64_t> sl_commit_calls{0};
    std::atomic<uint64_t> sl_ours_calls{0};
    std::atomic<uint64_t> sl_overhead_us{0};
    std::atomic<uint64_t> sl_max_overhead_us{0};
    std::atomic<uint64_t> ui_attr_calls{0};
    std::atomic<uint64_t> ctext_calls{0};
    std::atomic<uint64_t> ctext_us{0};
    std::atomic<uint64_t> ctext_max_us{0};
    std::atomic<uint64_t> par_inject_calls{0};
    std::atomic<uint64_t> par_inject_us{0};
};

extern PerfDiagCounters g_perf;

static inline void perf_update_max(std::atomic<uint64_t> &target, uint64_t val) {
    uint64_t cur = target.load(std::memory_order_relaxed);
    while (val > cur && !target.compare_exchange_weak(cur, val, std::memory_order_relaxed)) {}
}

static inline void perf_register_self_thread(std::atomic<HANDLE> &slot) {
    HANDLE dup = nullptr;
    if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &dup,
                        THREAD_QUERY_LIMITED_INFORMATION, FALSE, 0)) {
        slot.store(dup, std::memory_order_release);
    }
}

void vh_start_perf_diag();

#endif // MGV_PERF_DIAG
