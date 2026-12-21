#include "perf_diag.h"
#ifdef MGV_PERF_DIAG
#include <stdio.h>

PerfDiagCounters g_perf;

static uint64_t ft_to_100ns(const FILETIME &ft) {
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return u.QuadPart;
}

static uint64_t thread_cpu_100ns(HANDLE h) {
    if (!h) return 0;
    FILETIME c{}, e{}, k{}, u{};
    if (!GetThreadTimes(h, &c, &e, &k, &u)) return 0;
    return ft_to_100ns(k) + ft_to_100ns(u);
}

static uint64_t proc_cpu_100ns() {
    FILETIME c{}, e{}, k{}, u{};
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return 0;
    return ft_to_100ns(k) + ft_to_100ns(u);
}

static DWORD WINAPI perf_sampler_thread(LPVOID) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    uint32_t n_cpus = si.dwNumberOfProcessors ? si.dwNumberOfProcessors : 1;

    uint64_t prev_wall_us = vh_qpc_us();
    uint64_t prev_proc = proc_cpu_100ns();
    uint64_t prev_dec = 0, prev_tv = 0, prev_menu = 0;
    DWORD prev_pf = 0;
    {
        PROCESS_MEMORY_COUNTERS pmc{};
        pmc.cb = sizeof(pmc);
        if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) prev_pf = pmc.PageFaultCount;
    }

    for (;;) {
        Sleep(5000);
        uint64_t now_us = vh_qpc_us();
        uint64_t wall_dt_us = (now_us > prev_wall_us) ? (now_us - prev_wall_us) : 1;
        prev_wall_us = now_us;

        uint64_t cur_proc = proc_cpu_100ns();
        uint64_t cur_dec  = thread_cpu_100ns(g_perf.h_dec_thread.load(std::memory_order_acquire));
        uint64_t cur_tv   = thread_cpu_100ns(g_perf.h_tv_dec_thread.load(std::memory_order_acquire));
        uint64_t cur_menu = thread_cpu_100ns(g_perf.h_menu_thread.load(std::memory_order_acquire));

        double proc_ms = (cur_proc >= prev_proc) ? (double)(cur_proc - prev_proc) / 10000.0 : 0.0;
        double dec_ms  = (cur_dec >= prev_dec && prev_dec > 0) ? (double)(cur_dec - prev_dec) / 10000.0 : 0.0;
        double tv_ms   = (cur_tv >= prev_tv && prev_tv > 0) ? (double)(cur_tv - prev_tv) / 10000.0 : 0.0;
        double menu_ms = (cur_menu >= prev_menu && prev_menu > 0) ? (double)(cur_menu - prev_menu) / 10000.0 : 0.0;

        prev_proc = cur_proc;
        prev_dec = cur_dec;
        prev_tv = cur_tv;
        prev_menu = cur_menu;

        double wall_ms = (double)wall_dt_us / 1000.0;
        double proc_1core_pct = (wall_ms > 0.0) ? (proc_ms / wall_ms * 100.0) : 0.0;
        double proc_sys_pct = proc_1core_pct / (double)n_cpus;

        PROCESS_MEMORY_COUNTERS pmc{};
        pmc.cb = sizeof(pmc);
        DWORD pf_delta = 0;
        size_t ws_mb = 0;
        if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
            pf_delta = (pmc.PageFaultCount >= prev_pf) ? (pmc.PageFaultCount - prev_pf) : 0;
            prev_pf = pmc.PageFaultCount;
            ws_mb = pmc.WorkingSetSize / (1024 * 1024);
        }

        // Atomically swap per-window counters
        uint64_t calls     = g_perf.vt27_calls.exchange(0, std::memory_order_relaxed);
        uint64_t op_calls  = g_perf.vt27_opus_calls.exchange(0, std::memory_order_relaxed);
        uint64_t vt_us     = g_perf.vt27_total_us.exchange(0, std::memory_order_relaxed);
        uint64_t vt_max    = g_perf.vt27_max_us.exchange(0, std::memory_order_relaxed);
        uint64_t sl_200    = g_perf.vt27_slow_200us.exchange(0, std::memory_order_relaxed);
        uint64_t sl_1m     = g_perf.vt27_slow_1ms.exchange(0, std::memory_order_relaxed);
        uint64_t sl_5m     = g_perf.vt27_slow_5ms.exchange(0, std::memory_order_relaxed);

        uint64_t gap_max   = g_perf.max_tick_gap_us.exchange(0, std::memory_order_relaxed);
        uint64_t gap_15    = g_perf.tick_gaps_gt15ms.exchange(0, std::memory_order_relaxed);
        uint64_t gap_50    = g_perf.tick_gaps_gt50ms.exchange(0, std::memory_order_relaxed);

        uint64_t w_cnt     = g_perf.vt27_wait_cnt.exchange(0, std::memory_order_relaxed);
        uint64_t w_us      = g_perf.vt27_wait_us.exchange(0, std::memory_order_relaxed);
        uint64_t w_max     = g_perf.vt27_max_wait_us.exchange(0, std::memory_order_relaxed);

        uint64_t h_cnt     = g_perf.vt27_hash_cnt.exchange(0, std::memory_order_relaxed);
        uint64_t h_bytes   = g_perf.vt27_hash_bytes.exchange(0, std::memory_order_relaxed);
        uint64_t h_us      = g_perf.vt27_hash_us.exchange(0, std::memory_order_relaxed);
        uint64_t h_max     = g_perf.vt27_max_hash_us.exchange(0, std::memory_order_relaxed);

        uint64_t ix_cnt    = g_perf.vt27_idx_cnt.exchange(0, std::memory_order_relaxed);
        uint64_t ix_us     = g_perf.vt27_idx_us.exchange(0, std::memory_order_relaxed);
        uint64_t ix_max    = g_perf.vt27_max_idx_us.exchange(0, std::memory_order_relaxed);

        uint64_t d_wake    = g_perf.dec_wakeups.exchange(0, std::memory_order_relaxed);
        uint64_t d_pkts    = g_perf.dec_pkts.exchange(0, std::memory_order_relaxed);
        uint64_t d_skip    = g_perf.dec_skip_pkts.exchange(0, std::memory_order_relaxed);
        uint64_t dio_cnt   = g_perf.dec_io_cnt.exchange(0, std::memory_order_relaxed);
        uint64_t dio_bytes = g_perf.dec_io_bytes.exchange(0, std::memory_order_relaxed);
        uint64_t dio_us    = g_perf.dec_io_us.exchange(0, std::memory_order_relaxed);
        uint64_t dio_max   = g_perf.dec_max_io_us.exchange(0, std::memory_order_relaxed);

        uint32_t tv_act    = g_perf.tv_active_decs.load(std::memory_order_relaxed);
        uint64_t tv_op     = g_perf.tv_opens.exchange(0, std::memory_order_relaxed);
        uint64_t tv_un     = g_perf.tv_unlocks.exchange(0, std::memory_order_relaxed);
        uint64_t tv_un_us  = g_perf.tv_unlock_us.exchange(0, std::memory_order_relaxed);
        uint64_t tv_un_max = g_perf.tv_max_unlock_us.exchange(0, std::memory_order_relaxed);
        uint64_t tvw_cnt   = g_perf.tv_wait_cnt.exchange(0, std::memory_order_relaxed);
        uint64_t tvw_us    = g_perf.tv_wait_us.exchange(0, std::memory_order_relaxed);
        uint64_t tvd_wake  = g_perf.tv_dec_wakeups.exchange(0, std::memory_order_relaxed);
        uint64_t tvd_pkts  = g_perf.tv_dec_pkts.exchange(0, std::memory_order_relaxed);
        uint64_t tvio_cnt  = g_perf.tv_io_cnt.exchange(0, std::memory_order_relaxed);
        uint64_t tvio_us   = g_perf.tv_io_us.exchange(0, std::memory_order_relaxed);
        uint64_t tvio_max  = g_perf.tv_max_io_us.exchange(0, std::memory_order_relaxed);

        uint64_t vq_cnt    = g_perf.vq_calls.exchange(0, std::memory_order_relaxed);
        uint64_t sl_ini    = g_perf.sl_init_calls.exchange(0, std::memory_order_relaxed);
        uint64_t sl_ref    = g_perf.sl_refresh_calls.exchange(0, std::memory_order_relaxed);
        uint64_t sl_com    = g_perf.sl_commit_calls.exchange(0, std::memory_order_relaxed);
        uint64_t sl_our    = g_perf.sl_ours_calls.exchange(0, std::memory_order_relaxed);
        uint64_t sl_us     = g_perf.sl_overhead_us.exchange(0, std::memory_order_relaxed);
        uint64_t sl_max    = g_perf.sl_max_overhead_us.exchange(0, std::memory_order_relaxed);
        uint64_t uia_cnt   = g_perf.ui_attr_calls.exchange(0, std::memory_order_relaxed);
        uint64_t ct_cnt    = g_perf.ctext_calls.exchange(0, std::memory_order_relaxed);
        uint64_t ct_us     = g_perf.ctext_us.exchange(0, std::memory_order_relaxed);
        uint64_t ct_max    = g_perf.ctext_max_us.exchange(0, std::memory_order_relaxed);
        uint64_t par_cnt   = g_perf.par_inject_calls.exchange(0, std::memory_order_relaxed);
        uint64_t par_us    = g_perf.par_inject_us.exchange(0, std::memory_order_relaxed);

        double sl_total_ms = (double)(sl_us + ct_us) / 1000.0;
        double mod_total_ms = (double)vt_us / 1000.0 + dec_ms + tv_ms + menu_ms + sl_total_ms + (double)tv_un_us / 1000.0;
        double mod_1core_pct = (wall_ms > 0.0) ? (mod_total_ms / wall_ms * 100.0) : 0.0;

        vh_log("[PERF 5s] CPU proc=%.0f%% (%.1f%%/%uc) mod=%.2f%%_1core (vt27=%.1fms dec=%.1fms tv_dec=%.1fms tv_unl=%.1fms menu_th=%.1fms sliders=%.2fms) WS=%zuMB PF=+%lu VQ=%llu",
               proc_1core_pct, proc_sys_pct, n_cpus, mod_1core_pct,
               (double)vt_us / 1000.0, dec_ms, tv_ms, (double)tv_un_us / 1000.0, menu_ms, sl_total_ms,
               ws_mb, (unsigned long)pf_delta, (unsigned long long)vq_cnt);
        vh_log("[PERF vt27] calls=%llu opus=%llu max=%lluus slow(>200u/>1m/>5m)=%llu/%llu/%llu tick_gap_max=%lluus(>15m=%llu,>50m=%llu) | wait=%llu(%lluus,max=%llu) hash=%llu(%lluKB,%lluus,max=%llu) idx=%llu(%lluus,max=%llu)",
               (unsigned long long)calls, (unsigned long long)op_calls, (unsigned long long)vt_max,
               (unsigned long long)sl_200, (unsigned long long)sl_1m, (unsigned long long)sl_5m,
               (unsigned long long)gap_max, (unsigned long long)gap_15, (unsigned long long)gap_50,
               (unsigned long long)w_cnt, (unsigned long long)w_us, (unsigned long long)w_max,
               (unsigned long long)h_cnt, (unsigned long long)(h_bytes / 1024ULL), (unsigned long long)h_us, (unsigned long long)h_max,
               (unsigned long long)ix_cnt, (unsigned long long)ix_us, (unsigned long long)ix_max);
        vh_log("[PERF dec+tv] dec(wake=%llu pkts=%llu skip=%llu io=%llu/%lluKB/%lluus/max=%lluus) | tv(act=%u open=%llu unl=%llu/max=%lluus wait=%llu/%lluus wake=%llu pkts=%llu io=%llu/%lluus/max=%lluus)",
               (unsigned long long)d_wake, (unsigned long long)d_pkts, (unsigned long long)d_skip,
               (unsigned long long)dio_cnt, (unsigned long long)(dio_bytes / 1024ULL), (unsigned long long)dio_us, (unsigned long long)dio_max,
               tv_act, (unsigned long long)tv_op, (unsigned long long)tv_un, (unsigned long long)tv_un_max,
               (unsigned long long)tvw_cnt, (unsigned long long)tvw_us,
               (unsigned long long)tvd_wake, (unsigned long long)tvd_pkts,
               (unsigned long long)tvio_cnt, (unsigned long long)tvio_us, (unsigned long long)tvio_max);
        vh_log("[PERF sliders] init=%llu refresh=%llu commit=%llu ours=%llu ovh=%lluus(max=%lluus) | ui_attr=%llu ctext=%llu(%lluus,max=%lluus) par_try=%llu(%lluus) menu_injected=%u",
               (unsigned long long)sl_ini, (unsigned long long)sl_ref, (unsigned long long)sl_com, (unsigned long long)sl_our,
               (unsigned long long)sl_us, (unsigned long long)sl_max,
               (unsigned long long)uia_cnt, (unsigned long long)ct_cnt, (unsigned long long)ct_us, (unsigned long long)ct_max,
               (unsigned long long)par_cnt, (unsigned long long)par_us,
               (unsigned)g_vh.menu_injected.load(std::memory_order_relaxed));
    }
    return 0;
}

void vh_start_perf_diag() {
    HANDLE th = CreateThread(nullptr, 128 * 1024, perf_sampler_thread, nullptr, 0, nullptr);
    if (th) {
        SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL);
        CloseHandle(th);
    }
}
#endif // MGV_PERF_DIAG
