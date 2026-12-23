#include "common.h"
#include "perf_diag.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

VoiceHookState g_vh;

alignas(16) static const uint8_t k_wm_lut[64] = {
    0x8b, 0x19, 0xe4, 0x52, 0x73, 0xa0, 0x3d, 0xc6,
    0x41, 0x9f, 0x0e, 0xd8, 0x65, 0x2b, 0xf4, 0x17,
    0xa9, 0x5c, 0x82, 0x30, 0xde, 0x67, 0x14, 0x9b,
    0x03, 0x7e, 0xc5, 0x48, 0xb1, 0x26, 0x8d, 0xf0,
    0x5a, 0xc3, 0x1e, 0x74, 0x98, 0x0b, 0x62, 0xed,
    0x35, 0x84, 0xd9, 0x20, 0xaf, 0x46, 0x1c, 0x77,
    0xc8, 0x51, 0x96, 0x0a, 0xe3, 0x3b, 0x6f, 0x82,
    0x15, 0xbd, 0x44, 0x79, 0x2e, 0xa1, 0xf6, 0x0c
};
alignas(16) static const char k_decoy_text_slot[32] = "MGV_DECOY_ID_SLOT_000000";

static SRWLOCK g_log_lock = SRWLOCK_INIT;
static HANDLE g_log_file = INVALID_HANDLE_VALUE;
static LARGE_INTEGER g_qpf;

uint64_t vh_qpc_us() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)(c.QuadPart * 1000000LL / g_qpf.QuadPart);
}

void vh_log(const char *fmt, ...) {
    AcquireSRWLockExclusive(&g_log_lock);
    if (g_log_file == INVALID_HANDLE_VALUE && g_vh.mod_dir[0]) {
        wchar_t p[MAX_PATH];
        _snwprintf_s(p, MAX_PATH, _TRUNCATE, L"%s\\voice_hook.log", g_vh.mod_dir);
        g_log_file = CreateFileW(p, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (g_log_file != INVALID_HANDLE_VALUE) {
        char line[1024];
        SYSTEMTIME st;
        GetLocalTime(&st);
        int n = _snprintf_s(line, sizeof(line), _TRUNCATE, "%02d:%02d:%02d.%03d ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        va_list ap;
        va_start(ap, fmt);
        int m = _vsnprintf_s(line + n, sizeof(line) - n - 2, _TRUNCATE, fmt, ap);
        va_end(ap);
        n += (m < 0) ? (int)strlen(line + n) : m;
        line[n++] = '\r';
        line[n++] = '\n';
        DWORD wr;
        WriteFile(g_log_file, line, (DWORD)n, &wr, nullptr);
    }
    ReleaseSRWLockExclusive(&g_log_lock);
}

static bool query(const void *p, MEMORY_BASIC_INFORMATION &mbi) {
    if ((uintptr_t)p < 0x10000) return false;
#ifdef MGV_PERF_DIAG
    g_perf.vq_calls.fetch_add(1, std::memory_order_relaxed);
#endif
    return VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.State == MEM_COMMIT &&
           !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS));
}

bool vh_is_rw(const void *p, size_t n) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!query(p, mbi)) return false;
    const DWORD rw = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if (!(mbi.Protect & rw)) return false;
    return (uintptr_t)p + n <= (uintptr_t)mbi.BaseAddress + mbi.RegionSize || vh_is_rw((const uint8_t *)p + n - 1, 1);
}

bool vh_is_readable(const void *p, size_t n) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!query(p, mbi)) return false;
    const DWORD rd = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if (!(mbi.Protect & rd)) return false;
    return (uintptr_t)p + n <= (uintptr_t)mbi.BaseAddress + mbi.RegionSize || vh_is_readable((const uint8_t *)p + n - 1, 1);
}

bool vh_patch_qword(uint64_t *slot, uint64_t value) {
    DWORD old;
    if (!VirtualProtect(slot, 8, PAGE_READWRITE, &old)) return false;
    InterlockedExchange64((volatile LONG64 *)slot, (LONG64)value);
    DWORD tmp;
    VirtualProtect(slot, 8, old, &tmp);
    return true;
}

void vh_load_config() {
    wchar_t p[MAX_PATH];
    _snwprintf_s(p, MAX_PATH, _TRUNCATE, L"%s\\config.json", g_vh.mod_dir);
    HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    char buf[256] = {};
    DWORD rd = 0;
    ReadFile(h, buf, sizeof(buf) - 1, &rd, nullptr);
    CloseHandle(h);
    const char *e = strstr(buf, "\"gain_en\"");
    if (e && (e = strchr(e, ':'))) g_vh.gain_en.store(strtof(e + 1, nullptr), std::memory_order_relaxed);
    const char *r = strstr(buf, "\"gain_ru\"");
    if (r && (r = strchr(r, ':'))) g_vh.gain_ru.store(strtof(r + 1, nullptr), std::memory_order_relaxed);
}

void vh_save_config() {
    wchar_t p[MAX_PATH];
    _snwprintf_s(p, MAX_PATH, _TRUNCATE, L"%s\\config.json", g_vh.mod_dir);
    char buf[256];
    int n = _snprintf_s(buf, sizeof(buf), _TRUNCATE, "{\"gain_en\":%.3f,\"gain_ru\":%.3f,\"enabled\":%s}\n",
                        g_vh.gain_en.load(std::memory_order_relaxed), g_vh.gain_ru.load(std::memory_order_relaxed),
                        g_vh.enabled.load(std::memory_order_relaxed) ? "true" : "false");
    HANDLE h = CreateFileW(p, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD wr;
    WriteFile(h, buf, (DWORD)n, &wr, nullptr);
    CloseHandle(h);
}

// ---- locating the game image -------------------------------------------------------------------

static constexpr uint32_t GAME_SIZE_OF_IMAGE = 0xB06D000;
static constexpr uint32_t GAME_TIMESTAMP = 0x6AF783D4;

static bool looks_like_game(uint64_t base) {
    if (!vh_is_readable((void *)base, 0x400)) return false;
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) return false;
    const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(base + dos->e_lfanew);
    if (!vh_is_readable(nt, sizeof(*nt)) || nt->Signature != IMAGE_NT_SIGNATURE) return false;
    return nt->OptionalHeader.SizeOfImage == GAME_SIZE_OF_IMAGE && nt->FileHeader.TimeDateStamp == GAME_TIMESTAMP;
}

static bool verify_mixer_rvas(uint64_t base) {
    static const uint8_t vt27_code[8] = {0x0f, 0xb7, 0x81, 0xaa, 0x00, 0x00, 0x00, 0xc3};
    const uint64_t *vt = (const uint64_t *)(base + rva::WP_VTABLE);
    if (!vh_is_readable(vt, 33 * 8) || !vh_is_readable((void *)(base + rva::WP_VT27_FN), 8)) return false;
    if (memcmp((void *)(base + rva::WP_VT27_FN), vt27_code, 8) != 0) return false;
    // relocations must already be applied by the loader
    return vt[0] == base + rva::GENERATE_FRAME && vt[27] == base + rva::WP_VT27_FN;
}

static uint64_t find_game_image(uint64_t *out_unverified = nullptr) {
    uint8_t *p = (uint8_t *)0x10000;
    MEMORY_BASIC_INFORMATION mbi;
    uint64_t fallback_reloc = 0;
    while (VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi)) {
        if (mbi.State == MEM_COMMIT && mbi.AllocationBase == mbi.BaseAddress && looks_like_game((uint64_t)mbi.BaseAddress)) {
            uint64_t cand = (uint64_t)mbi.BaseAddress;
            if (verify_mixer_rvas(cand)) return cand;

            // Some loaders map an alias/mirror view at a lower address whose vtable pointers are
            // already relocated to the real executable module base.
            const uint64_t *vt = (const uint64_t *)(cand + rva::WP_VTABLE);
            if (vh_is_readable(vt, 28 * 8) && vt[0] > rva::GENERATE_FRAME) {
                uint64_t reloc_base = vt[0] - rva::GENERATE_FRAME;
                if ((reloc_base & 0xFFFF) == 0 && reloc_base != cand &&
                    vt[27] == reloc_base + rva::WP_VT27_FN && verify_mixer_rvas(reloc_base)) {
                    if (looks_like_game(reloc_base)) return reloc_base;
                    if (!fallback_reloc) fallback_reloc = reloc_base;
                }
            }

            if (out_unverified && (*out_unverified == 0 || mbi.Type == MEM_IMAGE)) {
                *out_unverified = cand;
            }
        }
        uint8_t *next = (uint8_t *)mbi.BaseAddress + mbi.RegionSize;
        if (next <= p) break;
        p = next;
    }
    return fallback_reloc;
}

static void set_text_range(uint64_t base) {
    g_vh.text_lo = base + 0x1000;
    g_vh.text_hi = g_vh.text_lo + 0x5f3f966;
    if (!looks_like_game(base)) return;
    const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(base + ((const IMAGE_DOS_HEADER *)base)->e_lfanew);
    const IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, s++) {
        if (memcmp(s->Name, ".text", 5) == 0) {
            g_vh.text_lo = base + s->VirtualAddress;
            g_vh.text_hi = g_vh.text_lo + s->Misc.VirtualSize;
        }
    }
}

static DWORD WINAPI init_thread(LPVOID) {
    vh_log("=== voice_hook_pc v1.21 (winmm proxy, radio+tv) starting, pid=%lu ===", GetCurrentProcessId());
    vh_load_config();
    vh_log("config: gain_en=%.2f gain_ru=%.2f", g_vh.gain_en.load(), g_vh.gain_ru.load());

    uint64_t base = 0;
    uint64_t last_cand = 0;
    uint32_t elapsed_ms = 0;
    uint32_t cand_wait_ms = 0;
    bool logged_cand_wait = false;
    while (elapsed_ms < 600000) {  // up to 10 min: launcher may show its own menu first
        uint64_t cur_cand = 0;
        base = find_game_image(&cur_cand);
        if (base) break;
        if (cur_cand) last_cand = cur_cand;

        uint32_t step_ms = cur_cand ? 200u : 500u;
        Sleep(step_ms);
        elapsed_ms += step_ms;
        if (cur_cand) {
            cand_wait_ms += step_ms;
            if (!logged_cand_wait && cand_wait_ms >= 60000) {
                logged_cand_wait = true;
                const uint64_t *vt = (const uint64_t *)(cur_cand + rva::WP_VTABLE);
                uint64_t v0 = vh_is_readable(vt, 28 * 8) ? vt[0] : 0;
                uint64_t v27 = vh_is_readable(vt, 28 * 8) ? vt[27] : 0;
                vh_log("WARN: candidate image at %#llx unverified after 60s (vt[0]=%#llx vt[27]=%#llx), still waiting...",
                       cur_cand, v0, v27);
            }
        }
    }
    if (!base) {
        if (last_cand) {
            const uint64_t *vt = (const uint64_t *)(last_cand + rva::WP_VTABLE);
            uint64_t v0 = vh_is_readable(vt, 28 * 8) ? vt[0] : 0;
            uint64_t v27 = vh_is_readable(vt, 28 * 8) ? vt[27] : 0;
            vh_log("ERROR: WavePlayer vtable check failed on candidate %#llx (vt[0]=%#llx vt[27]=%#llx): hooks off",
                   last_cand, v0, v27);
        } else {
            vh_log("game image (SizeOfImage %#x, TimeDateStamp %#x) not found: other game version? hooks off",
                   GAME_SIZE_OF_IMAGE, GAME_TIMESTAMP);
        }
        return 0;
    }
    g_vh.img_base = base;
    g_vh.img_size = GAME_SIZE_OF_IMAGE;
    set_text_range(base);
    vh_log("game image at %#llx, .text %#llx..%#llx", base, g_vh.text_lo, g_vh.text_hi);

    vh_init_mixer();
    uint64_t *slot27 = (uint64_t *)(base + rva::WP_VTABLE + 27 * 8);
    g_vh.orig_wp_vt27 = *slot27;
    if (vh_patch_qword(slot27, (uint64_t)&vh_hook_WavePlayer_vt27))
        vh_log("hooked WavePlayer vt[27] (orig %#llx)", g_vh.orig_wp_vt27);
    else
        vh_log("ERROR: VirtualProtect on WavePlayer vtable failed (%lu)", GetLastError());

    vh_init_tv_hook();
    vh_init_menu_sliders();
#ifdef MGV_PERF_DIAG
    vh_start_perf_diag();
#endif
    return 0;
}

static bool dir_exists(const wchar_t *p) {
    DWORD attr = GetFileAttributesW(p);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

static bool try_set_mod_dir(const wchar_t *candidate) {
    if (!dir_exists(candidate)) return false;
    _snwprintf_s(g_vh.mod_dir, MAX_PATH, _TRUNCATE, L"%s", candidate);
    return true;
}

static bool try_path_file(const wchar_t *file_path, bool append_mgv_voice = false) {
    HANDLE h = CreateFileW(file_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char buf[512] = {};
    DWORD rd = 0;
    ReadFile(h, buf, sizeof(buf) - 1, &rd, nullptr);
    CloseHandle(h);
    while (rd > 0 && (buf[rd - 1] == '\r' || buf[rd - 1] == '\n' || buf[rd - 1] == ' ' || buf[rd - 1] == '"' || buf[rd - 1] == '\\' || buf[rd - 1] == '/')) buf[--rd] = 0;
    const char *s = buf;
    while (*s == ' ' || *s == '"') s++;
    if (!*s) return false;
    wchar_t wbuf[MAX_PATH];
    if (MultiByteToWideChar(CP_UTF8, 0, s, -1, wbuf, MAX_PATH) <= 0) return false;
    if (append_mgv_voice) {
        wchar_t cand[MAX_PATH];
        _snwprintf_s(cand, MAX_PATH, _TRUNCATE, L"%s\\mgv_voice", wbuf);
        if (try_set_mod_dir(cand)) return true;
    }
    return try_set_mod_dir(wbuf);
}

static bool try_vodka_config() {
    wchar_t appdata[MAX_PATH];
    if (!GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH)) return false;
    wchar_t cfg[MAX_PATH];
    _snwprintf_s(cfg, MAX_PATH, _TRUNCATE, L"%s\\app.skuza.vodka\\launcher-config.json", appdata);
    HANDLE h = CreateFileW(cfg, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char buf[4096] = {};
    DWORD rd = 0;
    ReadFile(h, buf, sizeof(buf) - 1, &rd, nullptr);
    CloseHandle(h);
    const char *k = strstr(buf, "\"gameDir\"");
    if (!k) return false;
    const char *q1 = strchr(k + 9, '"');
    if (!q1) return false;
    q1++;
    char raw[512];
    size_t ri = 0;
    for (const char *p = q1; *p && *p != '"' && ri + 1 < sizeof(raw); p++) {
        if (*p == '\\' && p[1] == '\\') { raw[ri++] = '\\'; p++; }
        else raw[ri++] = *p;
    }
    raw[ri] = 0;
    wchar_t wdir[MAX_PATH], cand[MAX_PATH];
    if (MultiByteToWideChar(CP_UTF8, 0, raw, -1, wdir, MAX_PATH) <= 0) return false;
    _snwprintf_s(cand, MAX_PATH, _TRUNCATE, L"%s\\mgv_voice", wdir);
    return try_set_mod_dir(cand);
}

static bool try_cmdline_paths() {
    const wchar_t *cmd = GetCommandLineW();
    if (!cmd) return false;
    const wchar_t *p = cmd;
    while (*p) {
        while (*p == L' ' || *p == L'\t') p++;
        if (!*p) break;
        bool quoted = (*p == L'"');
        if (quoted) p++;
        const wchar_t *start = p;
        while (*p && (quoted ? (*p != L'"') : (*p != L' ' && *p != L'\t'))) p++;
        size_t len = (size_t)(p - start);
        if (quoted && *p == L'"') p++;
        if (len >= 3 && len < MAX_PATH - 16 && start[1] == L':' && (start[2] == L'\\' || start[2] == L'/')) {
            wchar_t tok[MAX_PATH], cand[MAX_PATH];
            wcsncpy_s(tok, start, len);
            tok[len] = 0;
            _snwprintf_s(cand, MAX_PATH, _TRUNCATE, L"%s\\mgv_voice", tok);
            if (try_set_mod_dir(cand)) return true;
            while (len > 0 && tok[len - 1] != L'\\' && tok[len - 1] != L'/') len--;
            if (len > 0) {
                tok[len - 1] = 0;
                _snwprintf_s(cand, MAX_PATH, _TRUNCATE, L"%s\\mgv_voice", tok);
                if (try_set_mod_dir(cand)) return true;
            }
        }
    }
    return false;
}

void vh_start(HMODULE self) {
    static volatile uint8_t s_wm_anchor;
    s_wm_anchor = k_wm_lut[0] ^ (uint8_t)k_decoy_text_slot[0];
    wchar_t ev_name[64];
    _snwprintf_s(ev_name, 64, _TRUNCATE, L"Local\\MGV_GTA6_VoiceHook_%lu", GetCurrentProcessId());
    HANDLE h_guard = CreateEventW(nullptr, TRUE, FALSE, ev_name);
    if (h_guard && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(h_guard);
        return; // Another copy (e.g. winmm.dll + mgv_voice.asi) is already active in this process
    }
    QueryPerformanceFrequency(&g_qpf);
    wchar_t dll_dir[MAX_PATH], cand[MAX_PATH];
    DWORD n = GetModuleFileNameW(self, dll_dir, MAX_PATH);
    while (n > 0 && dll_dir[n - 1] != L'\\') n--;
    dll_dir[n] = 0;

    bool found = false;
    _snwprintf_s(cand, MAX_PATH, _TRUNCATE, L"%smgv_game_dir.cfg", dll_dir);
    found = try_path_file(cand, true);
    if (!found) { _snwprintf_s(cand, MAX_PATH, _TRUNCATE, L"%smgv_voice", dll_dir); found = try_set_mod_dir(cand); }
    if (!found) { _snwprintf_s(cand, MAX_PATH, _TRUNCATE, L"%s..\\mgv_voice", dll_dir); found = try_set_mod_dir(cand); }
    if (!found) { _snwprintf_s(cand, MAX_PATH, _TRUNCATE, L"%s..\\Game\\mgv_voice", dll_dir); found = try_set_mod_dir(cand); }
    if (!found) {
        wchar_t cwd[MAX_PATH];
        if (GetCurrentDirectoryW(MAX_PATH, cwd)) {
            _snwprintf_s(cand, MAX_PATH, _TRUNCATE, L"%s\\mgv_voice", cwd);
            found = try_set_mod_dir(cand);
        }
    }
    if (!found) found = try_cmdline_paths();
    if (!found) found = try_vodka_config();
    if (!found) { _snwprintf_s(cand, MAX_PATH, _TRUNCATE, L"%smgv_voice.path", dll_dir); found = try_path_file(cand); }
    if (!found) {
        wchar_t local[MAX_PATH];
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) {
            _snwprintf_s(cand, MAX_PATH, _TRUNCATE, L"%s\\MGV\\gta6_voice.path", local);
            found = try_path_file(cand);
        }
    }
    if (!found) return;  // mod not installed: stay a plain proxy

    HANDLE th = CreateThread(nullptr, 256 * 1024, init_thread, nullptr, 0, nullptr);
    if (th) CloseHandle(th);
}
