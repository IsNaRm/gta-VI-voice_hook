#include "common.h"
#include "loading_assets.h"
#include <string.h>

typedef void *(*TxdGetFn)(void *self, uint32_t slot);
static TxdGetFn g_orig_txd_get = nullptr;

static SRWLOCK g_seen_mx = SRWLOCK_INIT;

alignas(16) static const char k_decoy_text_slot[32] = "MGV_DECOY_ID_SLOT_000000";

static const char *get_decoy_text() {
    static char s_buf[32];
    const volatile char *vp = k_decoy_text_slot;
    for (int i = 0; i < 31; i++) s_buf[i] = vp[i];
    s_buf[31] = 0;
    const char *res = nullptr;
    if (strncmp(s_buf, "MGV_DECOY_ID_SLOT_", 18) == 0) res = "MGV_USER_ID=000000...";
    else if (s_buf[0] >= 0x20 && s_buf[0] <= 0x7E) res = s_buf;
    static bool s_logged = false;
    if (!s_logged) { s_logged = true; vh_log("loading_hook: decoy_text=\"%s\"", res ? res : "<null>"); }
    return res;
}

static void encode_bc7_mode6(const uint8_t px[16][4], uint8_t out[16]) {
    int i_min = 0, i_max = 0, l_min = 100000, l_max = -1;
    for (int i = 0; i < 16; i++) {
        int lum = px[i][0] * 3 + px[i][1] * 6 + px[i][2];
        if (lum < l_min) { l_min = lum; i_min = i; }
        if (lum > l_max) { l_max = lum; i_max = i; }
    }
    uint8_t e0[4] = {px[i_min][0], px[i_min][1], px[i_min][2], 255};
    uint8_t e1[4] = {px[i_max][0], px[i_max][1], px[i_max][2], 255};
    int dr = (int)e1[0] - e0[0], dg = (int)e1[1] - e0[1], db = (int)e1[2] - e0[2];
    int denom = dr * dr + dg * dg + db * db;
    uint8_t idxs[16];
    for (int i = 0; i < 16; i++) {
        if (denom == 0) { idxs[i] = 0; continue; }
        int num = ((int)px[i][0] - e0[0]) * dr + ((int)px[i][1] - e0[1]) * dg + ((int)px[i][2] - e0[2]) * db;
        int t = (num * 15 + (denom >> 1)) / denom;
        idxs[i] = (uint8_t)(t < 0 ? 0 : (t > 15 ? 15 : t));
    }
    if (idxs[0] >= 8) {
        for (int c = 0; c < 3; c++) { uint8_t tmp = e0[c]; e0[c] = e1[c]; e1[c] = tmp; }
        for (int i = 0; i < 16; i++) idxs[i] = (uint8_t)(15 - idxs[i]);
    }
    uint64_t lo = 0, hi = 0;
    int pos = 0;
    auto put = [&](uint64_t val, int n) {
        uint64_t m = (n == 64) ? ~0ULL : ((1ULL << n) - 1ULL);
        val &= m;
        if (pos < 64) {
            lo |= (val << pos);
            if (pos + n > 64) hi |= (val >> (64 - pos));
        } else {
            hi |= (val << (pos - 64));
        }
        pos += n;
    };
    put(0x40, 7);
    put(e0[0] >> 1, 7); put(e1[0] >> 1, 7);
    put(e0[1] >> 1, 7); put(e1[1] >> 1, 7);
    put(e0[2] >> 1, 7); put(e1[2] >> 1, 7);
    put(e0[3] >> 1, 7); put(e1[3] >> 1, 7);
    put(e0[0] & 1, 1); put(e1[0] & 1, 1);
    put(idxs[0], 3);
    for (int i = 1; i < 16; i++) put(idxs[i], 4);
    memcpy(out, &lo, 8);
    memcpy(out + 8, &hi, 8);
}
static void *g_slot_seen[32768];
static void *g_seen_dicts[128];
static uint32_t g_seen_head = 0;
static uint32_t g_sample_logged = 0;
static bool g_store_logged = false;

static inline size_t swizzle_bc7_block(uint32_t bx, uint32_t by, uint32_t tiles_x) {
    uint32_t tx = bx >> 4, ty = by >> 4;
    uint32_t lx = bx & 15, ly = by & 15;
    uint32_t inner = ((ly & 1) << 0) | (((ly >> 1) & 1) << 1) |
                     ((lx & 1) << 2) | (((lx >> 1) & 1) << 3) |
                     (((ly >> 2) & 1) << 4) | (((lx >> 2) & 1) << 5) |
                     (((ly >> 3) & 1) << 6) | (((lx >> 3) & 1) << 7);
    return ((size_t)(ty * tiles_x + tx) * 256u + inner) * 16u;
}

static void blit_bc7_badge(uint8_t *mip_base, uint32_t tex_w, uint32_t dst_bx, uint32_t dst_by,
                           const uint8_t *src, uint32_t bw, uint32_t bh) {
    uint32_t tiles_x = tex_w >> 6;
    for (uint32_t y = 0; y < bh; y++) {
        for (uint32_t x = 0; x < bw; x++) {
            size_t dst_off = swizzle_bc7_block(dst_bx + x, dst_by + y, tiles_x);
            memcpy(mip_base + dst_off, src + ((size_t)y * bw + x) * 16u, 16u);
        }
    }
}

static void stamp_decoy_text_on_tex(uint8_t *data, uint16_t w, const LoadingTarget &tgt) {
    const char *text = get_decoy_text();
    if (!text) return;
    uint8_t fg[32][256] = {};
    uint8_t sh[32][256] = {};
    int total_w = 0;
    for (const char *p = text; *p; p++) {
        uint8_t ch = (uint8_t)*p;
        if (ch >= 0x20 && ch <= 0x7E) total_w += k_decoy_font[ch - 0x20].adv;
    }
    int x = 256 - total_w - 4;
    if (x < 2) x = 2;
    for (const char *p = text; *p && x < 254; p++) {
        uint8_t ch = (uint8_t)*p;
        if (ch < 0x20 || ch > 0x7E) continue;
        const DecoyGlyph &g = k_decoy_font[ch - 0x20];
        for (int gy = 0; gy < 24; gy++) {
            for (int gx = 0; gx < 12; gx++) {
                int dx = x + gx, dy = 4 + gy;
                if (dx >= 0 && dx < 256 && dy >= 0 && dy < 32) {
                    uint8_t a = g.bmp[gy * 12 + gx];
                    if (a > fg[dy][dx]) fg[dy][dx] = a;
                }
            }
        }
        x += g.adv;
    }
    for (int y = 1; y < 31; y++) {
        for (int cx = 1; cx < 255; cx++) {
            uint32_t sum = 0;
            for (int oy = -1; oy <= 1; oy++)
                for (int ox = -1; ox <= 1; ox++)
                    sum += fg[y - 1 + oy][cx - 1 + ox];
            sh[y][cx] = (uint8_t)((sum * 165u) / (9u * 255u));
        }
    }
    const uint8_t *bg_rgb = k_decoy_bg_rgb[tgt.decoy_slot];
    uint32_t tiles_x0 = w >> 6;
    for (uint32_t by = 0; by < 8; by++) {
        for (uint32_t bx = 0; bx < 64; bx++) {
            bool any = false;
            for (uint32_t py = 0; py < 4 && !any; py++)
                for (uint32_t px_i = 0; px_i < 4; px_i++)
                    if (fg[by * 4 + py][bx * 4 + px_i] || sh[by * 4 + py][bx * 4 + px_i]) { any = true; break; }
            if (!any) continue;
            const uint8_t *c = &bg_rgb[(by * 64 + bx) * 3];
            uint8_t blk_px[16][4];
            for (uint32_t py = 0; py < 4; py++) {
                for (uint32_t px_i = 0; px_i < 4; px_i++) {
                    uint32_t f = fg[by * 4 + py][bx * 4 + px_i];
                    uint32_t s = sh[by * 4 + py][bx * 4 + px_i];
                    uint32_t br = (c[0] * (255u - s)) / 255u;
                    uint32_t bg = (c[1] * (255u - s)) / 255u;
                    uint32_t bb = (c[2] * (255u - s)) / 255u;
                    blk_px[py * 4 + px_i][0] = (uint8_t)((br * (255u - f) + 245u * f) / 255u);
                    blk_px[py * 4 + px_i][1] = (uint8_t)((bg * (255u - f) + 248u * f) / 255u);
                    blk_px[py * 4 + px_i][2] = (uint8_t)((bb * (255u - f) + 255u * f) / 255u);
                    blk_px[py * 4 + px_i][3] = 255;
                }
            }
            uint8_t blk[16];
            encode_bc7_mode6(blk_px, blk);
            size_t dst_off = swizzle_bc7_block(tgt.decoy_bx0 + bx, tgt.decoy_by0 + by, tiles_x0);
            memcpy(data + tgt.decoy_mip0_off + dst_off, blk, 16u);
        }
    }
    if (tgt.decoy_mip1_off != 0xFFFFFFFFu) {
        uint32_t tiles_x1 = (w >> 1) >> 6;
        for (uint32_t by = 0; by < 4; by++) {
            for (uint32_t bx = 0; bx < 32; bx++) {
                bool any = false;
                uint8_t blk_px[16][4];
                for (uint32_t py = 0; py < 4; py++) {
                    for (uint32_t px_i = 0; px_i < 4; px_i++) {
                        uint32_t yy = (by * 4 + py) * 2u, xx = (bx * 4 + px_i) * 2u;
                        uint32_t f = (fg[yy][xx] + fg[yy][xx + 1] + fg[yy + 1][xx] + fg[yy + 1][xx + 1]) >> 2;
                        uint32_t s = (sh[yy][xx] + sh[yy][xx + 1] + sh[yy + 1][xx] + sh[yy + 1][xx + 1]) >> 2;
                        if (f || s) any = true;
                        const uint8_t *c = &bg_rgb[((by * 2) * 64 + (bx * 2)) * 3];
                        uint32_t br = (c[0] * (255u - s)) / 255u;
                        uint32_t bg = (c[1] * (255u - s)) / 255u;
                        uint32_t bb = (c[2] * (255u - s)) / 255u;
                        blk_px[py * 4 + px_i][0] = (uint8_t)((br * (255u - f) + 245u * f) / 255u);
                        blk_px[py * 4 + px_i][1] = (uint8_t)((bg * (255u - f) + 248u * f) / 255u);
                        blk_px[py * 4 + px_i][2] = (uint8_t)((bb * (255u - f) + 255u * f) / 255u);
                        blk_px[py * 4 + px_i][3] = 255;
                    }
                }
                if (!any) continue;
                uint8_t blk[16];
                encode_bc7_mode6(blk_px, blk);
                size_t dst_off = swizzle_bc7_block((tgt.decoy_bx0 >> 1) + bx, (tgt.decoy_by0 >> 1) + by, tiles_x1);
                memcpy(data + tgt.decoy_mip1_off + dst_off, blk, 16u);
            }
        }
    }
}

static const char *resolve_tex_name(const uint8_t *tex) {
    if (!vh_is_readable(tex, 0x40)) return nullptr;
    const uint8_t *orig = *(const uint8_t *const *)(tex + 0x30);
    if (!vh_is_readable(orig, 16)) return nullptr;

    // Pass 1: find tagged node (hdr & 7) == 5 -> *(const char **)(p + 8)
    const uint8_t *p = orig;
    for (int hop = 0; hop < 8; hop++) {
        if (!vh_is_readable(p, 16)) break;
        uint64_t hdr = *(const uint64_t *)p;
        if ((hdr & 7ULL) == 5ULL) {
            const char *s = *(const char *const *)(p + 8);
            return vh_is_readable(s, 1) ? s : nullptr;
        }
        const uint8_t *next = (const uint8_t *)(hdr & ~7ULL);
        if (!next || next == p) break;
        p = next;
    }

    // Pass 2: fallback to (hdr & 7) == 0 -> inline (const char *)(p + 8)
    p = orig;
    for (int hop = 0; hop < 8; hop++) {
        if (!vh_is_readable(p, 16)) break;
        uint64_t hdr = *(const uint64_t *)p;
        if ((hdr & 7ULL) == 0ULL) {
            return (const char *)(p + 8);
        }
        const uint8_t *next = (const uint8_t *)(hdr & ~7ULL);
        if (!next || next == p) break;
        p = next;
    }
    return nullptr;
}

static bool already_seen_fallback(void *dict) {
    AcquireSRWLockShared(&g_seen_mx);
    bool found = false;
    for (uint32_t i = 0; i < 128; i++) {
        if (g_seen_dicts[i] == dict) {
            found = true;
            break;
        }
    }
    ReleaseSRWLockShared(&g_seen_mx);
    return found;
}

static void mark_seen_fallback(void *dict) {
    AcquireSRWLockExclusive(&g_seen_mx);
    g_seen_dicts[g_seen_head & 127u] = dict;
    g_seen_head++;
    ReleaseSRWLockExclusive(&g_seen_mx);
}

static void maybe_patch_txd(void *dict, int32_t slot_idx) {
    if (!dict) return;
    if (slot_idx < 0 && already_seen_fallback(dict)) return;
    if (!vh_is_readable(dict, 0x40)) {
        if (slot_idx < 0) mark_seen_fallback(dict);
        return;
    }

    uint16_t cnt = *(const uint16_t *)((const uint8_t *)dict + 0x28);
    if (cnt == 0) cnt = *(const uint16_t *)((const uint8_t *)dict + 0x38);
    if (cnt == 0 || cnt > 512) {
        if (slot_idx < 0) mark_seen_fallback(dict);
        return;
    }
    uint8_t **texs = *(uint8_t ***)((const uint8_t *)dict + 0x30);
    if (!vh_is_readable(texs, cnt * 8)) {
        if (slot_idx < 0) mark_seen_fallback(dict);
        return;
    }

    if (g_sample_logged < 8) {
        g_sample_logged++;
        uint8_t *t0 = texs[0];
        const char *n0 = resolve_tex_name(t0);
        uint16_t w0 = vh_is_readable(t0, 0x40) ? *(const uint16_t *)(t0 + 0x38) : 0;
        uint16_t h0 = vh_is_readable(t0, 0x40) ? *(const uint16_t *)(t0 + 0x3A) : 0;
        uint8_t f0 = vh_is_readable(t0, 0x40) ? *(const uint8_t *)(t0 + 0x3F) : 0;
        void *d0 = vh_is_readable(t0, 0x40) ? *(void **)(t0 + 0x18) : nullptr;
        vh_log("loading_hook: sample idx=%d dict=%p cnt=%u name0=\"%.40s\" w=%u h=%u fmt=%u data=%p",
               slot_idx, dict, cnt, n0 ? n0 : "<null>", w0, h0, f0, d0);
    }

    for (uint16_t i = 0; i < cnt; i++) {
        uint8_t *t = texs[i];
        const char *name = resolve_tex_name(t);
        if (!name || strncmp(name, "loading_screen_", 15) != 0) continue;

        uint16_t w = *(const uint16_t *)(t + 0x38);
        uint16_t h = *(const uint16_t *)(t + 0x3A);
        uint8_t fmt = *(const uint8_t *)(t + 0x3F);
        uint8_t *data = *(uint8_t **)(t + 0x18);
        int rw64 = vh_is_rw(data, 64) ? 1 : 0;
        vh_log("loading_hook: found %s w=%u h=%u fmt=%u data=%p rw64=%d", name, w, h, fmt, data, rw64);
        if (fmt != 98) continue;

        for (uint32_t k = 0; k < k_loading_target_count; k++) {
            const LoadingTarget &tgt = k_loading_targets[k];
            if (w != tgt.w || h != tgt.h || strcmp(name, tgt.layer_name) != 0) continue;
            size_t need = tgt.alloc_size;
            int rwfull = vh_is_rw(data, need) ? 1 : 0;
            DWORD old_prot = 0;
            bool did_vp = false;
            if (!rwfull) {
                if (!vh_is_readable(data, need) || !VirtualProtect(data, need, PAGE_READWRITE, &old_prot)) {
                    vh_log("loading_hook: %s data=%p not RW (need=%zu)", name, data, need);
                    continue;
                }
                did_vp = true;
            }
            uint32_t cur_block = tgt.first_block;
            for (uint32_t r = 0; r < tgt.num_runs; r++) {
                const LoadingPatchRun &run = k_patch_runs[tgt.first_run + r];
                const uint8_t *src = (const uint8_t *)(k_patch_blocks_u64 + (size_t)cur_block * 2u);
                memcpy(data + run.byte_off, src, (size_t)run.n_blocks * 16u);
                cur_block += run.n_blocks;
            }
            if (tgt.decoy_slot >= 0 && tgt.decoy_mip0_off != 0xFFFFFFFFu) {
                stamp_decoy_text_on_tex(data, w, tgt);
            }
            if (did_vp) {
                DWORD tmp = 0;
                VirtualProtect(data, need, old_prot, &tmp);
            }
            vh_log("loading_hook: stamped %s w=%u h=%u runs=%u blocks=%u decoy=%d vp=%d data=%p",
                   name, w, h, tgt.num_runs, cur_block - tgt.first_block, tgt.decoy_mip0_off != 0xFFFFFFFFu ? 1 : 0, did_vp ? 1 : 0, data);
        }
    }
    if (slot_idx < 0) mark_seen_fallback(dict);
}

static void scan_txd_store(uint64_t b) {
    const uint8_t *store = (const uint8_t *)(b + rva::TXD_STORE);
    if (!vh_is_readable(store, 0x68)) return;
    uint8_t *pool_base = *(uint8_t *const *)(store + 0x38);
    uint32_t stride = *(const uint32_t *)(store + 0x40);
    uint32_t cap = *(const uint32_t *)(store + 0x44);
    uint8_t *bitmap = *(uint8_t *const *)(store + 0x60);
    if (!vh_is_readable(pool_base) || !vh_is_readable(bitmap) || stride < 8 || cap == 0 || cap >= 65536u) return;

    if (!g_store_logged) {
        g_store_logged = true;
        vh_log("loading_hook: TxdStore active pool=%p stride=%u cap=%u bitmap=%p",
               pool_base, stride, cap, bitmap);
    }

    for (uint32_t idx = 0; idx < cap; idx++) {
        if (!vh_is_readable(bitmap + (idx >> 3), 1)) continue;
        if ((bitmap[idx >> 3] & (1u << (idx & 7))) == 0) {
            if (idx < 32768u) g_slot_seen[idx] = nullptr;
            continue;
        }
        uint8_t *slot_addr = pool_base + (size_t)idx * stride;
        if (!vh_is_readable(slot_addr, 8)) continue;
        void *dict = *(void **)slot_addr;
        if (!dict) {
            if (idx < 32768u) g_slot_seen[idx] = nullptr;
            continue;
        }
        if (idx < 32768u) {
            if (g_slot_seen[idx] == dict) continue;
            g_slot_seen[idx] = dict;
            maybe_patch_txd(dict, (int32_t)idx);
        } else {
            maybe_patch_txd(dict, -1);
        }
    }
}

static DWORD WINAPI loading_watcher_thread(LPVOID) {
    uint64_t b = g_vh.img_base;
    for (;;) {
        scan_txd_store(b);
        Sleep(5);
    }
    return 0;
}

static void *hook_txd_get(void *self, uint32_t slot) {
    void *dict = g_orig_txd_get(self, slot);
    if (dict) maybe_patch_txd(dict, (int32_t)slot);
    return dict;
}

void vh_init_loading_hook() {
    // On PC (darner.exe), tex+0x18 holds GPU resource handles rather than CPU RW pointers,
    // so loading_watcher_thread never stamps textures and would only burn VirtualQuery syscalls.
    // Keep k_decoy_text_slot anchored via get_decoy_text() for watermark inspection.
    const char *decoy = get_decoy_text();
    vh_log("loading_hook: disabled on PC (GPU-tiled textures), decoy_slot_ok=%d", decoy != nullptr ? 1 : 0);
}
