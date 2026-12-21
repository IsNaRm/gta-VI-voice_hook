// Two sliders in the game's own Audio settings, right under "Dialogue" (port of tools/voice_hook/src/menu_sliders.cpp).
// Differences from PS5 (clang/Itanium) to the Xbox build (MSVC):
//  - UISliderWidget: 7 variants; Init = primary vt[7], Refresh = primary vt[9], Commit = secondary vt[1]
//    (this = widget+0x60). MSVC has no primary Commit slot (PS5 vt[16]). We hook by function: every vtable
//    entry in the image that equals one of these functions.
//  - parMember vtable has 6 slots ([0] deleting dtor, [1..3] load/save/reset, [4] size, [5]); PS5 had 7.
//  - TextMetaDataStore is at rva::TEXT_STORE (bitmap at +0x60, shifted +8 from PS5's +0x58).
//  - CText "direct string" entry vtable is taken from the existing "Dialogue" label entry.
#include "common.h"
#include "perf_diag.h"
#include <stdio.h>
#include <string.h>

static constexpr uint32_t HASH_RU_LABEL = 0x7D41A901u;
static constexpr uint32_t HASH_RU_DESC  = 0x7D41A902u;
static constexpr uint32_t HASH_EN_LABEL = 0x7D41A903u;
static constexpr uint32_t HASH_EN_DESC  = 0x7D41A904u;
static constexpr uint32_t MEMBER_HASH_RU = 0x7D41B001u;
static constexpr uint32_t MEMBER_HASH_EN = 0x7D41B002u;

static constexpr uint32_t DLG_MEMBER_HASH = 0xC63C7F4Bu;
static constexpr uint32_t DLG_LABEL_KEY   = 0xA056F126u;
static constexpr uint32_t DLG_DESC_KEY    = 0xAE795ADFu;
static constexpr uint32_t AUDIO_PS_HASH   = 0xCBF96B28u;

static int32_t g_slider_ru_i32 = 20;  // 0..40, 5% steps (20 = 100%)
static int32_t g_slider_en_i32 = 5;
static uint32_t g_slider_max_40 = 40;
static uint32_t g_ru_label_key = HASH_RU_LABEL, g_ru_desc_key = HASH_RU_DESC;
static uint32_t g_en_label_key = HASH_EN_LABEL, g_en_desc_key = HASH_EN_DESC;

alignas(8) static uint8_t g_ru_member[16];
alignas(8) static uint8_t g_en_member[16];
alignas(8) static uint8_t g_ru_member_data[48];
alignas(8) static uint8_t g_en_member_data[48];

static void *g_dlg_ui_obj = nullptr;
typedef const void *(*GetAttrFn)(void *self, uint32_t attr_id);
static GetAttrFn g_orig_dlg_ui_get_attr = nullptr;
static uint64_t g_ru_ui_vt[8];
static uint64_t g_en_ui_vt[8];
static void *g_ru_ui_obj[2] = {g_ru_ui_vt, nullptr};
static void *g_en_ui_obj[2] = {g_en_ui_vt, nullptr};

static uint64_t g_member_vt[8];
static uint64_t noop_member_fn() { return 0; }

struct CTextDirectEntry {
    uint64_t vtable;
    const char *text;
};
struct alignas(16) Prd0Group {
    uint8_t ctrl[16];
    struct {
        uint32_t key;
        uint32_t pad;
        CTextDirectEntry *entry;
    } slots[16];
};
struct Prd0HashMap {
    uint32_t num_groups;
    uint32_t pad;
    Prd0Group *groups;
};

static CTextDirectEntry g_ctext_entries[4];
static uint64_t g_ctext_direct_vt = 0;
static uint64_t g_audio_ps_desc = 0;
static Prd0HashMap *g_last_prd0_map = nullptr;
static uint8_t *g_last_pool_base = nullptr;
static uint8_t *g_last_bitmap = nullptr;
static uint32_t g_last_pool_stride = 0;
static uint32_t g_last_pool_cap = 0;
static uint32_t g_last_prd0_idx = 0xFFFFFFFFu;
static uint64_t g_last_ctext_fail_us = 0;
static std::atomic<bool> g_cfg_dirty{false};
static HANDLE g_cfg_ev = nullptr;
static SRWLOCK g_ctext_mx = SRWLOCK_INIT;
static SRWLOCK g_ps_mx = SRWLOCK_INIT;
static bool ensure_ctext_injected();
static void try_inject_audio_par_structure();

static inline bool is_our_member(void *m) { return m == (void *)g_ru_member || m == (void *)g_en_member; }

// ---- UI attribute object of our members (delegates to the Dialogue one) ----

static const void *ui_get_attr(bool ru, uint32_t attr_id) {
#ifdef MGV_PERF_DIAG
    g_perf.ui_attr_calls.fetch_add(1, std::memory_order_relaxed);
#endif
    if (!g_orig_dlg_ui_get_attr || !g_dlg_ui_obj) return nullptr;
    const uint32_t *res = (const uint32_t *)g_orig_dlg_ui_get_attr(g_dlg_ui_obj, attr_id);
    if ((uintptr_t)res < 0x10000ULL || ((uintptr_t)res & 3) != 0) return res;
    if (*res == DLG_LABEL_KEY) return ensure_ctext_injected() ? (ru ? &g_ru_label_key : &g_en_label_key) : res;
    if (*res == DLG_DESC_KEY)  return ensure_ctext_injected() ? (ru ? &g_ru_desc_key  : &g_en_desc_key)  : res;
    if (*res == 10u) return &g_slider_max_40;
    return res;
}
static const void *hook_ru_ui_get_attr(void *, uint32_t a) { return ui_get_attr(true, a); }
static const void *hook_en_ui_get_attr(void *, uint32_t a) { return ui_get_attr(false, a); }

static int32_t clamp_slider(float gain) {
    int32_t v = (int32_t)(gain * 20.0f + 0.5f);
    return v < 0 ? 0 : (v > 40 ? 40 : v);
}

static void store_from_slider(void *m, const char *) {
    if (m == (void *)g_ru_member) g_vh.gain_ru.store((float)g_slider_ru_i32 * 0.05f, std::memory_order_relaxed);
    else g_vh.gain_en.store((float)g_slider_en_i32 * 0.05f, std::memory_order_relaxed);
    g_cfg_dirty.store(true, std::memory_order_release);
    if (g_cfg_ev) SetEvent(g_cfg_ev);
}

static inline int32_t *value_of(void *m) { return (m == (void *)g_ru_member) ? &g_slider_ru_i32 : &g_slider_en_i32; }

// ---- UISliderWidget hooks: one wrapper per variant (original pointer differs) ----

typedef void (*InitFn)(void *widget);
typedef void (*RefreshFn)(void *widget, void *vm);
typedef void (*CommitFn)(void *sub_this);
static uint64_t g_orig_init[7], g_orig_refresh[7], g_orig_commit[7];

static void slider_init(int v, void *widget) {
#ifdef MGV_PERF_DIAG
    uint64_t t0 = vh_qpc_us();
    g_perf.sl_init_calls.fetch_add(1, std::memory_order_relaxed);
#endif
    if (!g_vh.menu_injected.load(std::memory_order_acquire) && g_vh.opus_frames_seen.load(std::memory_order_relaxed) > 2000)
        try_inject_audio_par_structure();
    void *m = *(void **)((uint8_t *)widget + 0x40);
    bool ours = is_our_member(m);
#ifdef MGV_PERF_DIAG
    if (ours) g_perf.sl_ours_calls.fetch_add(1, std::memory_order_relaxed);
#endif
    if (ours) {
        *value_of(m) = clamp_slider(m == (void *)g_ru_member ? g_vh.gain_ru.load() : g_vh.gain_en.load());
        *(int32_t **)((uint8_t *)widget + 0x50) = value_of(m);
    }
#ifdef MGV_PERF_DIAG
    uint64_t t_pre = vh_qpc_us() - t0;
#endif
    ((InitFn)g_orig_init[v])(widget);
#ifdef MGV_PERF_DIAG
    uint64_t t1 = vh_qpc_us();
#endif
    if (ours) {
        int32_t cur = *value_of(m);
        *(int32_t *)((uint8_t *)widget + 0x68) = cur;
        *(int32_t *)((uint8_t *)widget + 0x6C) = 0;
        *(int32_t *)((uint8_t *)widget + 0x70) = 40;
        *(int32_t *)((uint8_t *)widget + 0x78) = cur;
        *(int32_t *)((uint8_t *)widget + 0x7C) = 40;
    }
#ifdef MGV_PERF_DIAG
    uint64_t ovh = t_pre + (vh_qpc_us() - t1);
    g_perf.sl_overhead_us.fetch_add(ovh, std::memory_order_relaxed);
    perf_update_max(g_perf.sl_max_overhead_us, ovh);
#endif
}
static void slider_refresh(int v, void *widget, void *vm) {
#ifdef MGV_PERF_DIAG
    uint64_t t0 = vh_qpc_us();
    g_perf.sl_refresh_calls.fetch_add(1, std::memory_order_relaxed);
#endif
    void *m = *(void **)((uint8_t *)widget + 0x40);
    bool ours = is_our_member(m);
#ifdef MGV_PERF_DIAG
    if (ours) g_perf.sl_ours_calls.fetch_add(1, std::memory_order_relaxed);
#endif
    if (ours) *(int32_t **)((uint8_t *)widget + 0x50) = value_of(m);
#ifdef MGV_PERF_DIAG
    uint64_t ovh = vh_qpc_us() - t0;
    g_perf.sl_overhead_us.fetch_add(ovh, std::memory_order_relaxed);
    perf_update_max(g_perf.sl_max_overhead_us, ovh);
#endif
    ((RefreshFn)g_orig_refresh[v])(widget, vm);
}
static void slider_commit(int v, void *sub_this) {
#ifdef MGV_PERF_DIAG
    uint64_t t0 = vh_qpc_us();
    g_perf.sl_commit_calls.fetch_add(1, std::memory_order_relaxed);
#endif
    void *m = *(void **)((uint8_t *)sub_this - 0x20);  // widget+0x40
    bool ours = is_our_member(m);
#ifdef MGV_PERF_DIAG
    if (ours) g_perf.sl_ours_calls.fetch_add(1, std::memory_order_relaxed);
#endif
    if (ours) *(int32_t **)((uint8_t *)sub_this - 0x10) = value_of(m);  // widget+0x50
#ifdef MGV_PERF_DIAG
    uint64_t t_pre = vh_qpc_us() - t0;
#endif
    ((CommitFn)g_orig_commit[v])(sub_this);
#ifdef MGV_PERF_DIAG
    uint64_t t1 = vh_qpc_us();
#endif
    if (ours) store_from_slider(m, "commit");
#ifdef MGV_PERF_DIAG
    uint64_t ovh = t_pre + (vh_qpc_us() - t1);
    g_perf.sl_overhead_us.fetch_add(ovh, std::memory_order_relaxed);
    perf_update_max(g_perf.sl_max_overhead_us, ovh);
#endif
}

template <int V> static void init_w(void *w) { slider_init(V, w); }
template <int V> static void refresh_w(void *w, void *vm) { slider_refresh(V, w, vm); }
template <int V> static void commit_w(void *s) { slider_commit(V, s); }
static const InitFn k_init_w[7] = {init_w<0>, init_w<1>, init_w<2>, init_w<3>, init_w<4>, init_w<5>, init_w<6>};
static const RefreshFn k_refresh_w[7] = {refresh_w<0>, refresh_w<1>, refresh_w<2>, refresh_w<3>, refresh_w<4>, refresh_w<5>, refresh_w<6>};
static const CommitFn k_commit_w[7] = {commit_w<0>, commit_w<1>, commit_w<2>, commit_w<3>, commit_w<4>, commit_w<5>, commit_w<6>};

// Replace every qword in the image's .rdata equal to `from` by `to`.
static int patch_all_refs(uint64_t from, uint64_t to) {
    uint64_t base = g_vh.img_base;
    uint64_t rdata_va = 0x5f41000, rdata_vs = 0x8a0c0c;
    if (vh_is_readable((void *)base, 0x400)) {
        const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
        if (dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 && dos->e_lfanew <= 0x1000) {
            const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(base + dos->e_lfanew);
            if (vh_is_readable(nt, sizeof(*nt)) && nt->Signature == IMAGE_NT_SIGNATURE) {
                const IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(nt);
                for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, s++) {
                    if (memcmp(s->Name, ".rdata", 6) == 0) {
                        rdata_va = s->VirtualAddress;
                        rdata_vs = s->Misc.VirtualSize;
                        break;
                    }
                }
            }
        }
    }
    int n = 0;
    uint64_t *p = (uint64_t *)(base + rdata_va);
    uint64_t *e = (uint64_t *)(base + rdata_va + (rdata_vs & ~7ull));
    for (; p < e; p++)
        if (*p == from && vh_patch_qword(p, to)) n++;
    return n;
}

static bool hook_slider_widgets() {
    uint64_t b = g_vh.img_base;
    // check the variant tables: primary [7] Init, [9] Refresh; secondary [1] Commit right after the primary
    static const uint64_t init_slot[7] = {0x61cacd8, 0x61cad38, 0x61cad98, 0x61cadf8, 0x61cae58, 0x61caeb8, 0x61caf18};
    for (int v = 0; v < 7; v++) {
        const uint64_t *sl = (const uint64_t *)(b + init_slot[v]);
        if (sl[0] != b + rva::SLIDER_INIT[v] || sl[2] != b + rva::SLIDER_REFRESH[v] || sl[4] != b + rva::SLIDER_COMMIT[v]) {
            vh_log("ERROR: UISliderWidget variant %d check failed (%#llx %#llx %#llx)", v, sl[0], sl[2], sl[4]);
            return false;
        }
    }
    int n = 0;
    for (int v = 0; v < 7; v++) {
        g_orig_init[v] = b + rva::SLIDER_INIT[v];
        g_orig_refresh[v] = b + rva::SLIDER_REFRESH[v];
        g_orig_commit[v] = b + rva::SLIDER_COMMIT[v];
        n += patch_all_refs(g_orig_init[v], (uint64_t)k_init_w[v]);
        n += patch_all_refs(g_orig_refresh[v], (uint64_t)k_refresh_w[v]);
        n += patch_all_refs(g_orig_commit[v], (uint64_t)k_commit_w[v]);
    }
    vh_log("hooked UISliderWidget: %d vtable entries (7 variants x Init/Refresh/Commit)", n);
    return n > 0;
}

// ---- PRD0 text table (TextMetaDataStore at rva::TEXT_STORE) ----

static CTextDirectEntry *prd0_lookup(Prd0HashMap *map, uint32_t key) {
    uint32_t mask = map->num_groups - 1u;
    uint8_t h2 = (uint8_t)(key & 0x7Fu);
    uint32_t g = (key >> 7) & mask;
    for (uint32_t step = 0; step < map->num_groups; step++) {
        Prd0Group &grp = map->groups[(g + step) & mask];
        bool has_empty = false;
        for (int s = 0; s < 16; s++) {
            uint8_t c = grp.ctrl[s];
            if (c == h2 && grp.slots[s].key == key) return grp.slots[s].entry;
            if (c & 0x80u) has_empty = true;
        }
        if (has_empty) break;
    }
    return nullptr;
}

static bool prd0_insert(Prd0HashMap *map, uint32_t key, CTextDirectEntry *entry) {
    uint32_t mask = map->num_groups - 1u;
    uint8_t h2 = (uint8_t)(key & 0x7Fu);
    uint32_t g = (key >> 7) & mask;
    for (uint32_t step = 0; step < map->num_groups; step++) {
        Prd0Group &grp = map->groups[(g + step) & mask];
        int empty_s = -1;
        for (int s = 0; s < 16; s++) {
            uint8_t c = grp.ctrl[s];
            if (c == h2 && grp.slots[s].key == key) {
                grp.slots[s].entry = entry;
                return true;
            }
            if ((c & 0x80u) && empty_s < 0) empty_s = s;
        }
        if (empty_s >= 0) {
            if (!vh_is_rw(&grp, sizeof(grp))) {
                DWORD old;
                if (!VirtualProtect(&grp, sizeof(grp), PAGE_READWRITE, &old)) return false;
            }
            grp.slots[empty_s].key = key;
            grp.slots[empty_s].pad = 0;
            grp.slots[empty_s].entry = entry;
            grp.ctrl[empty_s] = h2;
            return true;
        }
    }
    return false;
}

static bool plausible_text(const char *t) {
    if ((uintptr_t)t < 0x10000ULL || !vh_is_readable(t, 16)) return false;
    for (int i = 0; i < 64; i++) {
        if (i == 16 && !vh_is_readable(t + 16, 48)) return false;
        unsigned char c = (unsigned char)t[i];
        if (c == 0) return i > 0;
        if (c < 0x20 && c != '\n' && c != '\t') return false;
    }
    return true;
}

static bool try_inject_prd0_slot(uint32_t idx, uint8_t *pool_base, uint32_t pool_stride,
                                 uint32_t pool_cap, uint8_t *bitmap, uint32_t &checked_maps) {
    if ((bitmap[idx >> 3] & (1u << (idx & 7))) == 0) return false;
    uint8_t *rec_addr = pool_base + (size_t)idx * pool_stride;
    void *rec = *(void **)rec_addr;
    if ((uintptr_t)rec < 0x10000ULL || !vh_is_readable(rec, 8)) return false;
    Prd0HashMap *map = *(Prd0HashMap **)rec;
    if ((uintptr_t)map < 0x10000ULL || !vh_is_readable(map, sizeof(*map))) return false;
    if (map->num_groups < 2 || map->num_groups > 65536u || (map->num_groups & (map->num_groups - 1u)) != 0) return false;
    if ((uintptr_t)map->groups < 0x10000ULL ||
        !vh_is_readable(map->groups, (size_t)map->num_groups * sizeof(Prd0Group))) return false;

    checked_maps++;
    CTextDirectEntry *dlg = prd0_lookup(map, DLG_LABEL_KEY);
    if (!dlg) return false;

    if ((uintptr_t)dlg < 0x10000ULL || !vh_is_readable(dlg, 16) || !plausible_text(dlg->text)) {
        static bool logged_bad = false;
        if (!logged_bad) {
            logged_bad = true;
            const uint64_t *q = (const uint64_t *)dlg;
            bool rd = vh_is_readable(q, 32);
            vh_log("inject_ctext: Dialogue entry %p is not {vtable, char*}: %#llx %#llx %#llx %#llx",
                   dlg, rd ? q[0] : 0, rd ? q[1] : 0, rd ? q[2] : 0, rd ? q[3] : 0);
        }
        return false;
    }

    uint64_t vt = dlg->vtable;
    g_ctext_direct_vt = vt;
    g_ctext_entries[0] = {vt, u8"Русская озвучка"};
    g_ctext_entries[1] = {vt, u8"Громкость русской озвучки."};
    g_ctext_entries[2] = {vt, u8"Оригинальная речь"};
    g_ctext_entries[3] = {vt, u8"Громкость английской речи на фоне русской озвучки (0 — полный дубляж)."};

    bool ok = prd0_insert(map, HASH_RU_LABEL, &g_ctext_entries[0]) &&
              prd0_insert(map, HASH_RU_DESC,  &g_ctext_entries[1]) &&
              prd0_insert(map, HASH_EN_LABEL, &g_ctext_entries[2]) &&
              prd0_insert(map, HASH_EN_DESC,  &g_ctext_entries[3]);
    if (ok) {
        g_last_prd0_map = map;
        g_last_pool_base = pool_base;
        g_last_bitmap = bitmap;
        g_last_pool_stride = pool_stride;
        g_last_pool_cap = pool_cap;
        g_last_prd0_idx = idx;
        g_last_ctext_fail_us = 0;
        vh_log("injected 4 CText entries into TextMetaDataStore pool_idx=%u (groups=%u, entry vt=%#llx, dialogue=\"%.40s\")",
               idx, map->num_groups, (unsigned long long)vt, dlg->text);
        return true;
    }
    return false;
}

static bool inject_ctext_into_dlg_table() {
    uint64_t now_us = vh_qpc_us();
    if (g_last_ctext_fail_us != 0 && now_us - g_last_ctext_fail_us < 250000ULL) return false;

    const uint8_t *store = (const uint8_t *)(g_vh.img_base + rva::TEXT_STORE);
    if (!vh_is_readable(store, 0x68)) return false;
    uint64_t vt_got = *(const uint64_t *)store;
    uint64_t vt_exp = g_vh.img_base + rva::TEXT_STORE_VT;
    if (vt_got != vt_exp) {
        static bool logged_vt = false;
        if (!logged_vt) {
            logged_vt = true;
            vh_log("inject_ctext: TextMetaDataStore vtable mismatch (got %#llx, expected %#llx)",
                   (unsigned long long)vt_got, (unsigned long long)vt_exp);
        }
        return false;
    }

    uint8_t *pool_base   = *(uint8_t *const *)(store + 0x38);
    uint32_t pool_stride = *(const uint32_t *)(store + 0x40);
    uint32_t pool_cap    = *(const uint32_t *)(store + 0x44);
    uint8_t *bitmap      = *(uint8_t *const *)(store + 0x60);

    uint32_t limit_cap = (pool_cap < 65536u) ? pool_cap : 65536u;
    if (pool_stride < 8 || limit_cap < 2 ||
        !vh_is_readable(bitmap, (size_t)((limit_cap + 7u) >> 3)) ||
        !vh_is_readable(pool_base, (size_t)limit_cap * pool_stride)) {
        static bool logged_hdr = false;
        if (!logged_hdr) {
            logged_hdr = true;
            vh_log("inject_ctext: waiting (pool=%p stride=%u cap=%u bitmap=%p)",
                   pool_base, pool_stride, pool_cap, bitmap);
        }
        g_last_ctext_fail_us = now_us;
        return false;
    }

    uint32_t checked_maps = 0;
    uint32_t hint = (g_last_prd0_idx < limit_cap) ? g_last_prd0_idx : 734u;
    if (hint < limit_cap && try_inject_prd0_slot(hint, pool_base, pool_stride, pool_cap, bitmap, checked_maps)) {
        return true;
    }
    for (uint32_t idx = 0; idx < limit_cap; idx++) {
        if (idx == hint) continue;
        if (try_inject_prd0_slot(idx, pool_base, pool_stride, pool_cap, bitmap, checked_maps)) {
            return true;
        }
    }

    g_last_ctext_fail_us = now_us;
    static bool logged_miss = false;
    if (!logged_miss) {
        logged_miss = true;
        vh_log("inject_ctext: DLG_LABEL_KEY not found yet (cap=%u, checked_maps=%u)", pool_cap, checked_maps);
    }
    return false;
}

static bool ensure_ctext_injected() {
#ifdef MGV_PERF_DIAG
    uint64_t ct_t0 = vh_qpc_us();
    g_perf.ctext_calls.fetch_add(1, std::memory_order_relaxed);
#endif
    AcquireSRWLockExclusive(&g_ctext_mx);
    bool ok = false;
    const uint8_t *store = (const uint8_t *)(g_vh.img_base + rva::TEXT_STORE);
    Prd0HashMap *m = g_last_prd0_map;
    if (m && g_last_pool_base && g_last_bitmap && g_last_prd0_idx < g_last_pool_cap &&
        *(const uint64_t *)store == g_vh.img_base + rva::TEXT_STORE_VT &&
        *(uint8_t *const *)(store + 0x38) == g_last_pool_base &&
        *(uint8_t *const *)(store + 0x60) == g_last_bitmap &&
        *(const uint32_t *)(store + 0x40) == g_last_pool_stride &&
        *(const uint32_t *)(store + 0x44) == g_last_pool_cap &&
        (g_last_bitmap[g_last_prd0_idx >> 3] & (1u << (g_last_prd0_idx & 7))) != 0) {
        void *rec = *(void **)(g_last_pool_base + (size_t)g_last_prd0_idx * g_last_pool_stride);
        if (rec && *(Prd0HashMap **)rec == m && prd0_lookup(m, HASH_RU_LABEL) == &g_ctext_entries[0]) {
            ok = true;
        }
    }
    if (!ok) {
        g_last_prd0_map = nullptr;
        ok = inject_ctext_into_dlg_table();
    }
    ReleaseSRWLockExclusive(&g_ctext_mx);
#ifdef MGV_PERF_DIAG
    {
        uint64_t ct_dt = vh_qpc_us() - ct_t0;
        g_perf.ctext_us.fetch_add(ct_dt, std::memory_order_relaxed);
        perf_update_max(g_perf.ctext_max_us, ct_dt);
    }
#endif
    return ok;
}


// ---- AudioSettings parStructure: insert our two members after "Dialogue" ----

static void try_inject_audio_par_structure() {
    if (g_vh.menu_injected.load(std::memory_order_acquire) || !g_audio_ps_desc) return;
#ifdef MGV_PERF_DIAG
    uint64_t par_t0 = vh_qpc_us();
    g_perf.par_inject_calls.fetch_add(1, std::memory_order_relaxed);
    struct ParTimer {
        uint64_t t0;
        ~ParTimer() { g_perf.par_inject_us.fetch_add(vh_qpc_us() - t0, std::memory_order_relaxed); }
    } perf_par_timer{par_t0};
#endif
    AcquireSRWLockExclusive(&g_ps_mx);
    if (g_vh.menu_injected.load(std::memory_order_relaxed)) {
        ReleaseSRWLockExclusive(&g_ps_mx);
        return;
    }
    uint8_t *ps = *(uint8_t **)g_audio_ps_desc;
    if (!vh_is_rw(ps, 0x30)) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            vh_log("AudioSettings parStructure not built yet (desc=%#llx -> %p)", g_audio_ps_desc, ps);
        }
        ReleaseSRWLockExclusive(&g_ps_mx);
        return;
    }
    uint16_t old_cnt = *(const uint16_t *)(ps + 0x28);
    void **old_members = *(void ***)(ps + 0x20);
    int dlg_idx = -1;
    if (old_cnt > 0 && old_cnt < 256 && vh_is_rw(old_members, old_cnt * 8)) {
        for (uint16_t i = 0; i < old_cnt; i++) {
            uint8_t *m = (uint8_t *)old_members[i];
            if (!vh_is_rw(m, 16)) continue;
            uint8_t *md = *(uint8_t **)(m + 8);
            if (vh_is_readable(md, 44) && *(const uint32_t *)(md + 0x18) == DLG_MEMBER_HASH) {
                dlg_idx = (int)i;
                break;
            }
        }
    }
    if (dlg_idx < 0) {
        // PS5 fell back to index 3; here we refuse: a wrong member would put garbage in the menu
        vh_log("ERROR: Dialogue member not found in AudioSettings (count=%u members=%p): menu sliders off", old_cnt, old_members);
        g_vh.menu_injected.store(2, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_ps_mx);
        return;
    }
    uint8_t *dlg_m = (uint8_t *)old_members[dlg_idx];
    uint8_t *dlg_md = *(uint8_t **)(dlg_m + 8);
    g_dlg_ui_obj = *(void **)dlg_md;
    if (vh_is_readable(g_dlg_ui_obj, 8)) {
        const uint64_t *dlg_ui_vt = *(const uint64_t **)g_dlg_ui_obj;
        g_orig_dlg_ui_get_attr = (GetAttrFn)dlg_ui_vt[1];
        for (int k = 0; k < 8; k++) g_ru_ui_vt[k] = g_en_ui_vt[k] = dlg_ui_vt[k];
        g_ru_ui_vt[1] = (uint64_t)&hook_ru_ui_get_attr;
        g_en_ui_vt[1] = (uint64_t)&hook_en_ui_get_attr;

        memcpy(g_ru_member, dlg_m, 16);
        memcpy(g_en_member, dlg_m, 16);
        memcpy(g_ru_member_data, dlg_md, 44);
        memcpy(g_en_member_data, dlg_md, 44);
        *(void **)(g_ru_member_data + 0x00) = g_ru_ui_obj;
        *(uint32_t *)(g_ru_member_data + 0x18) = MEMBER_HASH_RU;
        *(void **)(g_en_member_data + 0x00) = g_en_ui_obj;
        *(uint32_t *)(g_en_member_data + 0x18) = MEMBER_HASH_EN;
        *(void **)(g_ru_member + 8) = g_ru_member_data;
        *(void **)(g_en_member + 8) = g_en_member_data;

        const uint64_t *orig_m_vt = *(const uint64_t **)dlg_m;
        for (int k = 0; k < 8; k++) g_member_vt[k] = orig_m_vt[k];
        g_member_vt[1] = g_member_vt[2] = g_member_vt[3] = (uint64_t)&noop_member_fn;  // no load/save/reset of our values
        *(uint64_t *)g_ru_member = (uint64_t)g_member_vt;
        *(uint64_t *)g_en_member = (uint64_t)g_member_vt;

        static void *new_members[256];
        if (old_cnt + 2 <= 256) {
            for (int i = 0; i <= dlg_idx; i++) new_members[i] = old_members[i];
            new_members[dlg_idx + 1] = g_ru_member;
            new_members[dlg_idx + 2] = g_en_member;
            for (int i = dlg_idx + 1; i < (int)old_cnt; i++) new_members[i + 2] = old_members[i];
            InterlockedExchangePointer((PVOID *)(ps + 0x20), new_members);
            *(volatile uint16_t *)(ps + 0x2A) = (uint16_t)(old_cnt + 2);
            *(volatile uint16_t *)(ps + 0x28) = (uint16_t)(old_cnt + 2);
            g_vh.menu_injected.store(1, std::memory_order_release);
            vh_log("injected 2 AudioSettings sliders after idx=%d (count %u -> %u); member vt=%#llx ui vt=%#llx",
                   dlg_idx, old_cnt, old_cnt + 2, (uint64_t)orig_m_vt, (uint64_t)dlg_ui_vt);
        }
    }
    ReleaseSRWLockExclusive(&g_ps_mx);
}

static DWORD WINAPI menu_thread(LPVOID) {
#ifdef MGV_PERF_DIAG
    perf_register_self_thread(g_perf.h_menu_thread);
#endif
    uint64_t b = g_vh.img_base;
    const uint32_t *ps_hash = (const uint32_t *)(b + rva::AUDIO_PS_HASH_AT);
    if (*ps_hash != AUDIO_PS_HASH) {
        vh_log("ERROR: AudioSettings hash mismatch (%#x): menu sliders off", *ps_hash);
        return 0;
    }
    g_audio_ps_desc = (uint64_t)ps_hash - 0x10;
    vh_log("AudioSettings desc=%#llx, TextMetaDataStore=%#llx",
           g_audio_ps_desc, (unsigned long long)(b + rva::TEXT_STORE));
    if (!hook_slider_widgets()) return 0;

    g_cfg_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    int tries = 0;
    bool logged_timeout = false;
    for (;;) {
        if (!g_vh.menu_injected.load(std::memory_order_acquire)) {
            if (g_vh.opus_frames_seen.load(std::memory_order_relaxed) > 5000) try_inject_audio_par_structure();
            if (++tries >= 600 && !logged_timeout && !g_vh.menu_injected.load(std::memory_order_acquire)) {
                logged_timeout = true;
                vh_log("menu_sliders: timed out (menu_injected=%u)", g_vh.menu_injected.load());
            }
        }
        if (g_cfg_dirty.exchange(false, std::memory_order_acq_rel)) {
            Sleep(150);
            g_cfg_dirty.store(false, std::memory_order_release);
            vh_save_config();
            static int s_save_logs = 0;
            if (s_save_logs < 20) {
                s_save_logs++;
                vh_log("slider config saved: ru=%d en=%d", g_slider_ru_i32, g_slider_en_i32);
            }
        }
        DWORD wait_ms = g_vh.menu_injected.load(std::memory_order_acquire) ? INFINITE : 1000u;
        if (g_cfg_ev) WaitForSingleObject(g_cfg_ev, wait_ms);
        else Sleep(1000);
    }
    return 0;
}

void vh_init_menu_sliders() {
    HANDLE th = CreateThread(nullptr, 256 * 1024, menu_thread, nullptr, 0, nullptr);
    if (th) CloseHandle(th);
}
