#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>
#include <objbase.h>
#include <shobjidl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <ctype.h>

#define MAX_P 1024

typedef struct {
    wchar_t **items;
    size_t count;
    size_t cap;
} PathList;

static void list_init(PathList *l) {
    l->items = NULL;
    l->count = 0;
    l->cap = 0;
}

static void list_free(PathList *l) {
    for (size_t i = 0; i < l->count; i++) free(l->items[i]);
    free(l->items);
    l->items = NULL;
    l->count = l->cap = 0;
}

static void norm_path(wchar_t *p) {
    size_t len = wcslen(p);
    for (size_t i = 0; i < len; i++) {
        if (p[i] == L'/') p[i] = L'\\';
    }
    while (len > 3 && p[len - 1] == L'\\') {
        p[--len] = L'\0';
    }
}

static int list_add_unique(PathList *l, const wchar_t *path) {
    wchar_t full[MAX_P];
    DWORD n = GetFullPathNameW(path, MAX_P, full, NULL);
    if (n == 0 || n >= MAX_P) {
        wcsncpy_s(full, MAX_P, path, _TRUNCATE);
    }
    norm_path(full);
    for (size_t i = 0; i < l->count; i++) {
        if (_wcsicmp(l->items[i], full) == 0) return 0;
    }
    if (l->count == l->cap) {
        size_t ncap = l->cap ? l->cap * 2 : 32;
        wchar_t **ni = (wchar_t **)realloc(l->items, ncap * sizeof(wchar_t *));
        if (!ni) return 0;
        l->items = ni;
        l->cap = ncap;
    }
    l->items[l->count++] = _wcsdup(full);
    return 1;
}

static int file_exists(const wchar_t *p) {
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static int dir_exists(const wchar_t *p) {
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static const wchar_t *base_name(const wchar_t *p) {
    const wchar_t *s = wcsrchr(p, L'\\');
    const wchar_t *f = wcsrchr(p, L'/');
    if (f && (!s || f > s)) s = f;
    return s ? s + 1 : p;
}

static void parent_dir(const wchar_t *p, wchar_t *out, size_t cap) {
    wcsncpy_s(out, cap, p, _TRUNCATE);
    norm_path(out);
    wchar_t *s = wcsrchr(out, L'\\');
    if (!s) {
        out[0] = L'\0';
        return;
    }
    if (s == out + 2 && out[1] == L':') {
        s[1] = L'\0';
    } else {
        *s = L'\0';
    }
}

static int ends_with_ci(const wchar_t *str, const wchar_t *suffix) {
    size_t slen = wcslen(str);
    size_t suflen = wcslen(suffix);
    if (slen < suflen) return 0;
    return _wcsicmp(str + slen - suflen, suffix) == 0;
}

static int starts_with_ci(const wchar_t *str, const wchar_t *prefix) {
    size_t plen = wcslen(prefix);
    return _wcsnicmp(str, prefix, plen) == 0;
}

static int contains_ci(const wchar_t *hay, const wchar_t *needle) {
    size_t nlen = wcslen(needle);
    if (nlen == 0) return 1;
    for (const wchar_t *p = hay; *p; p++) {
        if (_wcsnicmp(p, needle, nlen) == 0) return 1;
    }
    return 0;
}

static int write_utf8_file(const wchar_t *path, const char *utf8_data, DWORD len) {
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        fwprintf(stderr, L"Failed to open %s for writing (err=%lu)\n", path, GetLastError());
        return 0;
    }
    DWORD written = 0;
    BOOL ok = WriteFile(h, utf8_data, len, &written, NULL);
    CloseHandle(h);
    if (!ok || written != len) {
        fwprintf(stderr, L"Failed to write %s\n", path);
        return 0;
    }
    return 1;
}

static int binary_has_bytes(const wchar_t *path, const unsigned char *needle, size_t nlen) {
    if (!path || !needle || nlen == 0) return 0;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;

    const size_t CHUNK = 2 * 1024 * 1024;
    unsigned char *buf = (unsigned char *)malloc(CHUNK + nlen);
    if (!buf) {
        CloseHandle(h);
        return 0;
    }

    int found = 0;
    size_t carry = 0;
    DWORD rd = 0;
    while (ReadFile(h, buf + carry, (DWORD)CHUNK, &rd, NULL) && rd > 0) {
        size_t total = carry + rd;
        if (total >= nlen) {
            size_t limit = total - nlen;
            unsigned char first = needle[0];
            for (size_t i = 0; i <= limit; i++) {
                if (buf[i] == first && memcmp(buf + i, needle, nlen) == 0) {
                    found = 1;
                    break;
                }
            }
            if (found) break;
            carry = nlen - 1;
            memmove(buf, buf + total - carry, carry);
        } else {
            carry = total;
        }
    }

    free(buf);
    CloseHandle(h);
    return found;
}

static int binary_has_ascii(const wchar_t *path, const char *str) {
    return binary_has_bytes(path, (const unsigned char *)str, strlen(str));
}

static int binary_has_utf16(const wchar_t *path, const wchar_t *wstr) {
    return binary_has_bytes(path, (const unsigned char *)wstr, wcslen(wstr) * sizeof(wchar_t));
}

static int is_valid_pe64_dll(const wchar_t *path) {
    if (!path || !path[0]) return 0;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;

    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 64 * 1024 || sz.QuadPart > 64LL * 1024 * 1024) {
        CloseHandle(h);
        return 0;
    }

    BYTE hdr[4096];
    DWORD rd = 0;
    BOOL ok = ReadFile(h, hdr, sizeof(hdr), &rd, NULL);
    CloseHandle(h);
    if (!ok || rd < 512) return 0;
    if (hdr[0] != 'M' || hdr[1] != 'Z') return 0;

    DWORD lfanew = *(const DWORD *)(hdr + 0x3C);
    if (lfanew < 0x40 || lfanew + 4 + sizeof(IMAGE_FILE_HEADER) + sizeof(IMAGE_OPTIONAL_HEADER64) > rd) {
        return 0;
    }
    if (memcmp(hdr + lfanew, "PE\0\0", 4) != 0) return 0;

    const IMAGE_FILE_HEADER *fh = (const IMAGE_FILE_HEADER *)(hdr + lfanew + 4);
    if (fh->Machine != IMAGE_FILE_MACHINE_AMD64) return 0;
    if (!(fh->Characteristics & IMAGE_FILE_DLL)) return 0;
    if (fh->SizeOfOptionalHeader < sizeof(IMAGE_OPTIONAL_HEADER64)) return 0;

    const IMAGE_OPTIONAL_HEADER64 *oh =
        (const IMAGE_OPTIONAL_HEADER64 *)((const BYTE *)fh + sizeof(IMAGE_FILE_HEADER));
    if (oh->Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return 0;

    size_t sec_off = (size_t)lfanew + 4 + sizeof(IMAGE_FILE_HEADER) + fh->SizeOfOptionalHeader;
    if (sec_off + (size_t)fh->NumberOfSections * sizeof(IMAGE_SECTION_HEADER) > rd) {
        return 0;
    }
    const IMAGE_SECTION_HEADER *secs = (const IMAGE_SECTION_HEADER *)(hdr + sec_off);
    for (WORD i = 0; i < fh->NumberOfSections; i++) {
        if (secs[i].SizeOfRawData > 0) {
            ULONGLONG end_off = (ULONGLONG)secs[i].PointerToRawData + (ULONGLONG)secs[i].SizeOfRawData;
            if (end_off > (ULONGLONG)sz.QuadPart) return 0;
        }
    }
    return 1;
}

static int is_our_proxy(const wchar_t *path) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER sz;
    BOOL ok = GetFileSizeEx(h, &sz);
    CloseHandle(h);
    if (!ok || sz.QuadPart <= 0 || sz.QuadPart > 16LL * 1024 * 1024) return 0;
    return binary_has_utf16(path, L"gta6_voice.path") || binary_has_ascii(path, "gta6_voice.path");
}

static int is_valid_our_hook(const wchar_t *path) {
    return is_valid_pe64_dll(path) && is_our_proxy(path);
}

static int is_target_exe_name(const wchar_t *name) {
    static const wchar_t *exact[] = {
        L"larp.exe", L"vodka.exe", L"darner.exe", L"leonida.exe",
        L"victory.exe", L"foxhound.exe", L"xcl.exe"
    };
    for (size_t i = 0; i < _countof(exact); i++) {
        if (_wcsicmp(name, exact[i]) == 0) return 1;
    }
    if (!ends_with_ci(name, L".exe")) return 0;
    if (contains_ci(name, L"unins") || contains_ci(name, L"setup") ||
        contains_ci(name, L"crash") || contains_ci(name, L"launcher")) {
        return 0;
    }
    if (starts_with_ci(name, L"victory-") ||
        starts_with_ci(name, L"larp-") || starts_with_ci(name, L"larp_") ||
        starts_with_ci(name, L"vodka-") || starts_with_ci(name, L"vodka_")) {
        return 1;
    }
    return 0;
}

static void find_exes_in_dir(const wchar_t *dir, PathList *out) {
    if (!dir || !dir[0] || !dir_exists(dir)) return;
    wchar_t pat[MAX_P];
    _snwprintf_s(pat, MAX_P, _TRUNCATE, L"%s\\*.exe", dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            if (is_target_exe_name(fd.cFileName)) {
                wchar_t full[MAX_P];
                _snwprintf_s(full, MAX_P, _TRUNCATE, L"%s\\%s", dir, fd.cFileName);
                list_add_unique(out, full);
            }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static void scan_dir(const wchar_t *base, PathList *out) {
    if (!base || !base[0] || !dir_exists(base)) return;
    static const wchar_t *subs[] = {
        L"", L"bin", L"target\\release", L"target\\play", L"target-pgo\\release"
    };
    for (size_t i = 0; i < _countof(subs); i++) {
        wchar_t d[MAX_P];
        if (subs[i][0]) {
            _snwprintf_s(d, MAX_P, _TRUNCATE, L"%s\\%s", base, subs[i]);
        } else {
            wcsncpy_s(d, MAX_P, base, _TRUNCATE);
        }
        find_exes_in_dir(d, out);
    }
}

static void scan_tree2(const wchar_t *root, PathList *out) {
    if (!root || !root[0] || !dir_exists(root)) return;
    scan_dir(root, out);
    wchar_t pat[MAX_P];
    _snwprintf_s(pat, MAX_P, _TRUNCATE, L"%s\\*", root);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) {
            wchar_t sub[MAX_P];
            _snwprintf_s(sub, MAX_P, _TRUNCATE, L"%s\\%s", root, fd.cFileName);
            scan_dir(sub, out);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static int name_matches_shortcut_filter(const wchar_t *name) {
    static const wchar_t *keys[] = {
        L"GTA6", L"Larp", L"Vodka", L"CNF", L"Reckless", L"Darner",
        L"Mandy", L"Victory", L"Foxhound", L"series-x", L"series-s", L"configure"
    };
    for (size_t i = 0; i < _countof(keys); i++) {
        if (contains_ci(name, keys[i])) return 1;
    }
    return 0;
}

static void scan_desktop_shortcuts(const wchar_t *desk, PathList *out) {
    if (!desk || !desk[0] || !dir_exists(desk)) return;
    wchar_t pat[MAX_P];
    _snwprintf_s(pat, MAX_P, _TRUNCATE, L"%s\\*", desk);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;

    IShellLinkW *psl = NULL;
    IPersistFile *ppf = NULL;
    int com_init = SUCCEEDED(CoInitializeEx(NULL, COINIT_APARTMENTTHREADED));
    if (com_init) {
        if (SUCCEEDED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER,
                                       &IID_IShellLinkW, (void **)&psl))) {
            if (FAILED(psl->lpVtbl->QueryInterface(psl, &IID_IPersistFile, (void **)&ppf))) {
                psl->lpVtbl->Release(psl);
                psl = NULL;
            }
        }
    }

    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!name_matches_shortcut_filter(fd.cFileName)) continue;

        wchar_t full[MAX_P];
        _snwprintf_s(full, MAX_P, _TRUNCATE, L"%s\\%s", desk, fd.cFileName);

        if (ends_with_ci(fd.cFileName, L".lnk") && ppf && psl) {
            if (SUCCEEDED(ppf->lpVtbl->Load(ppf, full, STGM_READ))) {
                wchar_t target[MAX_P];
                if (SUCCEEDED(psl->lpVtbl->GetPath(psl, target, MAX_P, NULL, 0)) && target[0]) {
                    if (dir_exists(target)) {
                        scan_dir(target, out);
                    } else if (file_exists(target)) {
                        wchar_t tdir[MAX_P];
                        parent_dir(target, tdir, MAX_P);
                        scan_dir(tdir, out);
                    }
                }
            }
        } else if (ends_with_ci(fd.cFileName, L".bat") || ends_with_ci(fd.cFileName, L".cmd")) {
            FILE *f = _wfopen(full, L"r");
            if (f) {
                char line[2048];
                while (fgets(line, sizeof(line), f)) {
                    wchar_t wline[2048];
                    if (MultiByteToWideChar(CP_UTF8, 0, line, -1, wline, 2048) <= 0) {
                        MultiByteToWideChar(CP_ACP, 0, line, -1, wline, 2048);
                    }
                    /* Look for cd /d <path> */
                    wchar_t *cd = wcsstr(wline, L"cd ");
                    if (!cd) cd = wcsstr(wline, L"CD ");
                    if (cd) {
                        wchar_t *p = wcsstr(cd, L":\\");
                        if (p && p > cd) {
                            wchar_t *start = p - 1;
                            if (iswalpha(start[0])) {
                                wchar_t *end = start;
                                while (*end && *end != L'"' && *end != L'\r' && *end != L'\n') end++;
                                *end = L'\0';
                                norm_path(start);
                                scan_dir(start, out);
                            }
                        }
                    }
                    /* Look for X:\...\something.exe */
                    wchar_t *exe = wcsstr(wline, L".exe");
                    if (!exe) exe = wcsstr(wline, L".EXE");
                    if (exe) {
                        wchar_t *p = wcsstr(wline, L":\\");
                        if (p && p > wline && p < exe && iswalpha(p[-1])) {
                            wchar_t *start = p - 1;
                            exe[4] = L'\0';
                            if (file_exists(start) && is_target_exe_name(base_name(start))) {
                                list_add_unique(out, start);
                            }
                        }
                    }
                }
                fclose(f);
            }
        }
    } while (FindNextFileW(h, &fd));

    if (ppf) ppf->lpVtbl->Release(ppf);
    if (psl) psl->lpVtbl->Release(psl);
    if (com_init) CoUninitialize();
    FindClose(h);
}

static void find_all_runners(const wchar_t *game_dir, const wchar_t *local_app_data, PathList *out) {
    /* 1. Game dir & parent */
    if (game_dir && game_dir[0]) {
        scan_dir(game_dir, out);
        wchar_t par[MAX_P];
        parent_dir(game_dir, par, MAX_P);
        if (par[0]) scan_dir(par, out);
    }

    /* 2. %LOCALAPPDATA%\revictory\launcher.txt */
    if (local_app_data && local_app_data[0]) {
        wchar_t rev_cfg[MAX_P];
        _snwprintf_s(rev_cfg, MAX_P, _TRUNCATE, L"%s\\revictory\\launcher.txt", local_app_data);
        FILE *f = _wfopen(rev_cfg, L"r");
        if (f) {
            char line[2048];
            while (fgets(line, sizeof(line), f)) {
                if (_strnicmp(line, "exe=", 4) == 0) {
                    char *val = line + 4;
                    while (*val == ' ' || *val == '\t' || *val == '"') val++;
                    size_t len = strlen(val);
                    while (len > 0 && (val[len - 1] == '\r' || val[len - 1] == '\n' ||
                                       val[len - 1] == '"' || val[len - 1] == ' ')) {
                        val[--len] = '\0';
                    }
                    wchar_t wexe[MAX_P];
                    if (MultiByteToWideChar(CP_UTF8, 0, val, -1, wexe, MAX_P) > 0) {
                        wchar_t gdir[MAX_P];
                        parent_dir(wexe, gdir, MAX_P);
                        if (gdir[0]) scan_dir(gdir, out);
                    }
                }
            }
            fclose(f);
        }

        /* 3. %LOCALAPPDATA% launcher folders */
        static const wchar_t *lad_prefixes[] = {
            L"CNF-Larp", L"Gimzzy-Larp", L"Larp", L"Darner", L"Victory", L"Mandy", L"Vodka"
        };
        wchar_t pat[MAX_P];
        _snwprintf_s(pat, MAX_P, _TRUNCATE, L"%s\\*", local_app_data);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    for (size_t i = 0; i < _countof(lad_prefixes); i++) {
                        if (starts_with_ci(fd.cFileName, lad_prefixes[i])) {
                            wchar_t d[MAX_P];
                            _snwprintf_s(d, MAX_P, _TRUNCATE, L"%s\\%s", local_app_data, fd.cFileName);
                            scan_dir(d, out);
                            break;
                        }
                    }
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }

    /* 4. Desktop shortcuts & User folders */
    wchar_t desk[MAX_PATH] = {0};
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_DESKTOPDIRECTORY, NULL, SHGFP_TYPE_CURRENT, desk))) {
        scan_desktop_shortcuts(desk, out);
        scan_tree2(desk, out);
    }
    wchar_t userprof[MAX_PATH] = {0};
    if (GetEnvironmentVariableW(L"USERPROFILE", userprof, MAX_PATH) > 0) {
        wchar_t dl[MAX_P], docs[MAX_P];
        _snwprintf_s(dl, MAX_P, _TRUNCATE, L"%s\\Downloads", userprof);
        _snwprintf_s(docs, MAX_P, _TRUNCATE, L"%s\\Documents", userprof);
        scan_tree2(dl, out);
        scan_tree2(docs, out);
    }

    /* 5. Fixed drives */
    wchar_t drives[512];
    DWORD dlen = GetLogicalDriveStringsW(_countof(drives), drives);
    for (wchar_t *drv = drives; dlen > 0 && *drv; drv += wcslen(drv) + 1) {
        if (GetDriveTypeW(drv) != DRIVE_FIXED) continue;
        static const wchar_t *common_dirs[] = {
            L"Games", L"Game", L"\u0418\u0433\u0440\u044b", L"\u0418\u0433\u0440\u0430",
            L"Torrents", L"Downloads", L"\u0417\u0430\u0433\u0440\u0443\u0437\u043a\u0438", L"temp"
        };
        for (size_t i = 0; i < _countof(common_dirs); i++) {
            wchar_t rt[MAX_P];
            _snwprintf_s(rt, MAX_P, _TRUNCATE, L"%s%s", drv, common_dirs[i]);
            scan_tree2(rt, out);
        }
        static const wchar_t *top_prefixes[] = {
            L"GTA", L"Larp", L"Gimzzy", L"CNF", L"Reckless",
            L"Darner", L"Mandy", L"Victory", L"Americas", L"Foxhound", L"Vodka"
        };
        wchar_t pat[MAX_P];
        _snwprintf_s(pat, MAX_P, _TRUNCATE, L"%s*", drv);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    for (size_t i = 0; i < _countof(top_prefixes); i++) {
                        if (starts_with_ci(fd.cFileName, top_prefixes[i])) {
                            wchar_t rt[MAX_P];
                            _snwprintf_s(rt, MAX_P, _TRUNCATE, L"%s%s", drv, fd.cFileName);
                            scan_tree2(rt, out);
                            break;
                        }
                    }
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
}

static void patch_revictory_config(const wchar_t *local_app_data) {
    if (!local_app_data || !local_app_data[0]) return;
    wchar_t rev_dir[MAX_P], rev_cfg[MAX_P];
    _snwprintf_s(rev_dir, MAX_P, _TRUNCATE, L"%s\\revictory", local_app_data);
    _snwprintf_s(rev_cfg, MAX_P, _TRUNCATE, L"%s\\launcher.txt", rev_dir);
    SHCreateDirectoryExW(NULL, rev_dir, NULL);

    char *buf = NULL;
    size_t sz = 0;
    FILE *f = _wfopen(rev_cfg, L"rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long lsz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (lsz > 0 && lsz < 1024 * 1024) {
            buf = (char *)malloc((size_t)lsz + 1);
            if (buf) {
                sz = fread(buf, 1, (size_t)lsz, f);
                buf[sz] = '\0';
            }
        }
        fclose(f);
    }

    char out_buf[65536];
    size_t out_len = 0;
    int found_extra = 0;

    if (buf) {
        char *p = buf;
        while (*p) {
            char *nl = strchr(p, '\n');
            size_t llen = nl ? (size_t)(nl - p) : strlen(p);
            while (llen > 0 && (p[llen - 1] == '\r' || p[llen - 1] == '\n')) llen--;

            if (llen >= 6 && _strnicmp(p, "extra=", 6) == 0) {
                found_extra = 1;
                char val[4096];
                size_t vlen = llen - 6;
                if (vlen >= sizeof(val)) vlen = sizeof(val) - 1;
                memcpy(val, p + 6, vlen);
                val[vlen] = '\0';

                char new_extra[4096] = "extra=";
                int first_tok = 1;
                char *ctx = NULL;
                char *tok = strtok_s(val, ";", &ctx);
                while (tok) {
                    while (*tok == ' ' || *tok == '\t') tok++;
                    size_t tlen = strlen(tok);
                    while (tlen > 0 && (tok[tlen - 1] == ' ' || tok[tlen - 1] == '\t')) tok[--tlen] = '\0';
                    if (tlen > 0 && _strnicmp(tok, "VICTORY_NO_MODS=", 16) != 0 &&
                        _strnicmp(tok, "VICTORY_MODS=", 13) != 0) {
                        if (!first_tok) strcat_s(new_extra, sizeof(new_extra), "; ");
                        strcat_s(new_extra, sizeof(new_extra), tok);
                        first_tok = 0;
                    }
                    tok = strtok_s(NULL, ";", &ctx);
                }
                if (!first_tok) strcat_s(new_extra, sizeof(new_extra), "; ");
                strcat_s(new_extra, sizeof(new_extra), "VICTORY_MODS=1");

                out_len += (size_t)_snprintf_s(out_buf + out_len, sizeof(out_buf) - out_len,
                                               _TRUNCATE, "%s\n", new_extra);
            } else {
                if (out_len + llen + 2 < sizeof(out_buf)) {
                    memcpy(out_buf + out_len, p, llen);
                    out_len += llen;
                    out_buf[out_len++] = '\n';
                }
            }
            if (!nl) break;
            p = nl + 1;
        }
        free(buf);
    }

    if (!found_extra) {
        out_len += (size_t)_snprintf_s(out_buf + out_len, sizeof(out_buf) - out_len,
                                       _TRUNCATE, "extra=VICTORY_MODS=1\n");
    }

    if (write_utf8_file(rev_cfg, out_buf, (DWORD)out_len)) {
        wprintf(L"OK: enabled VICTORY_MODS=1 in %s\n", rev_cfg);
    }
}

static void load_recorded_hooks(const wchar_t *rec_file, PathList *list) {
    FILE *f = _wfopen(rec_file, L"rb");
    if (!f) return;
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) line[--len] = '\0';
        if (len == 0) continue;
        wchar_t wpath[MAX_P];
        if (MultiByteToWideChar(CP_UTF8, 0, line, -1, wpath, MAX_P) > 0) {
            list_add_unique(list, wpath);
        }
    }
    fclose(f);
}

static void save_recorded_hooks(const wchar_t *rec_file, const PathList *list) {
    size_t cap = list->count * (MAX_P * 3) + 64;
    if (cap < 256) cap = 256;
    char *buf = (char *)malloc(cap);
    if (!buf) return;
    size_t pos = 0;
    for (size_t i = 0; i < list->count; i++) {
        char u8[MAX_P * 3];
        int n = WideCharToMultiByte(CP_UTF8, 0, list->items[i], -1, u8, sizeof(u8), NULL, NULL);
        if (n > 1 && pos + (size_t)n + 2 < cap) {
            memcpy(buf + pos, u8, (size_t)(n - 1));
            pos += (size_t)(n - 1);
            buf[pos++] = '\n';
        }
    }
    write_utf8_file(rec_file, buf, (DWORD)pos);
    free(buf);
}

static int do_uninstall(const wchar_t *rec_file) {
    PathList hooks;
    list_init(&hooks);
    load_recorded_hooks(rec_file, &hooks);
    for (size_t i = 0; i < hooks.count; i++) {
        const wchar_t *hp = hooks.items[i];
        if (file_exists(hp)) {
            if (DeleteFileW(hp)) {
                wprintf(L"Removed: %s\n", hp);
            } else {
                fwprintf(stderr, L"Failed to remove %s (err=%lu)\n", hp, GetLastError());
            }
        }
        wchar_t bak[MAX_P];
        _snwprintf_s(bak, MAX_P, _TRUNCATE, L"%s.mgv_bak", hp);
        if (file_exists(bak)) {
            if (MoveFileExW(bak, hp, MOVEFILE_REPLACE_EXISTING)) {
                wprintf(L"Restored backup: %s\n", hp);
            }
        }
    }
    DeleteFileW(rec_file);
    list_free(&hooks);
    return 0;
}

static int find_hook_in_dir(const wchar_t *dir, wchar_t *out, size_t cap) {
    if (!dir || !dir[0] || !dir_exists(dir)) return 0;
    static const wchar_t *names[] = { L"winmm.dll", L"mgv_voice.asi" };
    for (int n = 0; n < 2; n++) {
        wchar_t cand[MAX_P];
        _snwprintf_s(cand, MAX_P, _TRUNCATE, L"%s\\%s", dir, names[n]);
        if (file_exists(cand) && is_valid_our_hook(cand)) {
            wcsncpy_s(out, cap, cand, _TRUNCATE);
            return 1;
        }
    }
    return 0;
}

static int find_hook_in_mgv_downloads(const wchar_t *game_dir, wchar_t *out, size_t cap) {
    if (!game_dir || !game_dir[0]) return 0;
    wchar_t dl_root[MAX_P], pat[MAX_P];
    _snwprintf_s(dl_root, MAX_P, _TRUNCATE, L"%s\\.mgv\\downloads", game_dir);
    if (!dir_exists(dl_root)) return 0;

    if (find_hook_in_dir(dl_root, out, cap)) return 1;

    _snwprintf_s(pat, MAX_P, _TRUNCATE, L"%s\\*", dl_root);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;

    int found = 0;
    FILETIME best_ft = {0, 0};
    wchar_t best_path[MAX_P] = {0};
    static const wchar_t *names[] = { L"winmm.dll", L"mgv_voice.asi" };

    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;

        for (int n = 0; n < 2; n++) {
            wchar_t cand[MAX_P];
            _snwprintf_s(cand, MAX_P, _TRUNCATE, L"%s\\%s\\%s", dl_root, fd.cFileName, names[n]);
            WIN32_FILE_ATTRIBUTE_DATA fad;
            if (!GetFileAttributesExW(cand, GetFileExInfoStandard, &fad)) continue;
            if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (!is_valid_our_hook(cand)) continue;
            if (!found || CompareFileTime(&fad.ftLastWriteTime, &best_ft) > 0) {
                best_ft = fad.ftLastWriteTime;
                wcsncpy_s(best_path, MAX_P, cand, _TRUNCATE);
                found = 1;
            }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    if (found) {
        wcsncpy_s(out, cap, best_path, _TRUNCATE);
        return 1;
    }
    return 0;
}

static int find_source_hook(const wchar_t *data_dir, const wchar_t *game_dir, wchar_t *out, size_t cap) {
    wchar_t exe_path[MAX_P], exe_dir[MAX_P];
    GetModuleFileNameW(NULL, exe_path, MAX_P);
    parent_dir(exe_path, exe_dir, MAX_P);

    if (find_hook_in_dir(data_dir, out, cap)) return 1;
    if (find_hook_in_dir(exe_dir, out, cap)) return 1;

    if (game_dir && game_dir[0]) {
        /* Freshly staged/personalized hook in MGV-Installer cache before commit_with_options */
        if (find_hook_in_mgv_downloads(game_dir, out, cap)) return 1;

        wchar_t mgv_tmp[MAX_P], game_voice[MAX_P];
        _snwprintf_s(mgv_tmp, MAX_P, _TRUNCATE, L"%s\\.mgv\\tmp", game_dir);
        if (find_hook_in_dir(mgv_tmp, out, cap)) return 1;

        _snwprintf_s(game_voice, MAX_P, _TRUNCATE, L"%s\\mgv_voice", game_dir);
        if (find_hook_in_dir(game_voice, out, cap)) return 1;

        if (find_hook_in_dir(game_dir, out, cap)) return 1;
    }
    return 0;
}

static int copy_verified_hook(const wchar_t *hook_src, const wchar_t *dst) {
    DWORD attr = GetFileAttributesW(dst);
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_READONLY)) {
        SetFileAttributesW(dst, FILE_ATTRIBUTE_NORMAL);
    }

    wchar_t tmp_dst[MAX_P];
    _snwprintf_s(tmp_dst, MAX_P, _TRUNCATE, L"%s.mgv_tmp", dst);
    DWORD tmp_attr = GetFileAttributesW(tmp_dst);
    if (tmp_attr != INVALID_FILE_ATTRIBUTES && (tmp_attr & FILE_ATTRIBUTE_READONLY)) {
        SetFileAttributesW(tmp_dst, FILE_ATTRIBUTE_NORMAL);
    }

    if (CopyFileW(hook_src, tmp_dst, FALSE)) {
        if (is_valid_pe64_dll(tmp_dst)) {
            if (MoveFileExW(tmp_dst, dst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                return 1;
            }
        }
        DeleteFileW(tmp_dst);
    }

    if (CopyFileW(hook_src, dst, FALSE) && is_valid_pe64_dll(dst)) {
        return 1;
    }
    return 0;
}

static void cleanup_parked_asi_variants(const wchar_t *mods_dir) {
    static const wchar_t *parked[] = { L"mgv_voice.asi.off", L"mgv_voice.asi.disabled" };
    for (int i = 0; i < 2; i++) {
        wchar_t p[MAX_P];
        _snwprintf_s(p, MAX_P, _TRUNCATE, L"%s\\%s", mods_dir, parked[i]);
        if (file_exists(p)) {
            DeleteFileW(p);
        }
    }
}

static void write_sidecar_path_files(const wchar_t *dir, const char *utf8_buf, DWORD data_len, PathList *installed) {
    static const wchar_t *names[] = { L"mgv_game_dir.cfg", L"gta6_voice.path" };
    for (int i = 0; i < 2; i++) {
        wchar_t p[MAX_P];
        _snwprintf_s(p, MAX_P, _TRUNCATE, L"%s\\%s", dir, names[i]);
        if (write_utf8_file(p, utf8_buf, data_len)) {
            list_add_unique(installed, p);
        }
    }
}

static void install_americas_launcher_mods(const wchar_t *local_app_data, const wchar_t *hook_src,
                                           const char *utf8_buf, DWORD data_len, PathList *installed) {
    if (!local_app_data || !local_app_data[0] || !hook_src || !hook_src[0]) return;
    wchar_t americas_dir[MAX_P];
    _snwprintf_s(americas_dir, MAX_P, _TRUNCATE, L"%s\\AmericasLauncher", local_app_data);
    if (dir_exists(americas_dir)) {
        wchar_t larp_base[MAX_P];
        _snwprintf_s(larp_base, MAX_P, _TRUNCATE, L"%s\\larp", local_app_data);
        SHCreateDirectoryExW(NULL, larp_base, NULL);
    }
    static const wchar_t *runners[] = {
        L"darner", L"victory", L"larp", L"VODKA", L"CNF-Larp",
        L"CNF-Larp-Community", L"CNF-Larp-AMD", L"gimzzylarp"
    };
    for (size_t i = 0; i < _countof(runners); i++) {
        wchar_t base_dir[MAX_P], mods_dir[MAX_P], asi_dst[MAX_P];
        _snwprintf_s(base_dir, MAX_P, _TRUNCATE, L"%s\\%s", local_app_data, runners[i]);
        if (!dir_exists(base_dir)) continue;

        _snwprintf_s(mods_dir, MAX_P, _TRUNCATE, L"%s\\mods", base_dir);
        SHCreateDirectoryExW(NULL, mods_dir, NULL);
        _snwprintf_s(asi_dst, MAX_P, _TRUNCATE, L"%s\\mgv_voice.asi", mods_dir);

        if (copy_verified_hook(hook_src, asi_dst)) {
            cleanup_parked_asi_variants(mods_dir);
            wprintf(L"OK [americas-mods]: %s\n", asi_dst);
            list_add_unique(installed, asi_dst);
            write_sidecar_path_files(mods_dir, utf8_buf, data_len, installed);

            wchar_t dup[MAX_P];
            _snwprintf_s(dup, MAX_P, _TRUNCATE, L"%s\\winmm.dll", mods_dir);
            if (file_exists(dup) && is_our_proxy(dup)) {
                if (DeleteFileW(dup)) {
                    wprintf(L"OK [dedup]: removed duplicate %s\n", dup);
                }
            }
        } else {
            fwprintf(stderr, L"WARN: failed to copy to %s (err=%lu)\n", asi_dst, GetLastError());
        }
    }
}

int wmain(int argc, wchar_t **argv) {
    const wchar_t *game_dir = NULL;
    const wchar_t *out_dir = NULL;
    const wchar_t *data_dir = NULL;
    int uninstall = 0;

    for (int i = 1; i < argc; i++) {
        if (wcscmp(argv[i], L"--game") == 0 && i + 1 < argc) {
            game_dir = argv[++i];
        } else if (wcscmp(argv[i], L"--output") == 0 && i + 1 < argc) {
            out_dir = argv[++i];
        } else if (wcscmp(argv[i], L"--data") == 0 && i + 1 < argc) {
            data_dir = argv[++i];
        } else if (wcscmp(argv[i], L"--uninstall") == 0) {
            uninstall = 1;
        } else if (argv[i][0] == L'-' && argv[i][1] == L'-') {
            if (i + 1 < argc && argv[i + 1][0] != L'-') i++;
        } else if (!game_dir) {
            game_dir = argv[i];
        }
    }

    wchar_t local_app_data[MAX_PATH] = {0};
    DWORD lad_n = GetEnvironmentVariableW(L"LOCALAPPDATA", local_app_data, _countof(local_app_data));
    if (lad_n == 0 || lad_n >= _countof(local_app_data)) {
        if (FAILED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, SHGFP_TYPE_CURRENT, local_app_data))) {
            fwprintf(stderr, L"Failed to resolve LOCALAPPDATA\n");
            return 2;
        }
    }

    wchar_t mgv_dir[MAX_P], rec_file[MAX_P];
    _snwprintf_s(mgv_dir, MAX_P, _TRUNCATE, L"%s\\MGV", local_app_data);
    CreateDirectoryW(mgv_dir, NULL);
    _snwprintf_s(rec_file, MAX_P, _TRUNCATE, L"%s\\gta6_installed_hooks.txt", mgv_dir);

    if (uninstall) {
        return do_uninstall(rec_file);
    }

    if (!game_dir || !game_dir[0]) {
        fwprintf(stderr, L"Usage: mgv_set_path.exe --game <game_dir> [--output <out_dir>] [--data <data_dir>] [--uninstall]\n");
        return 1;
    }

    wchar_t voice_dir[MAX_P];
    wcsncpy_s(voice_dir, MAX_P, game_dir, _TRUNCATE);
    norm_path(voice_dir);
    if (!ends_with_ci(voice_dir, L"\\mgv_voice")) {
        wcsncat_s(voice_dir, MAX_P, L"\\mgv_voice", _TRUNCATE);
    }

    char utf8_buf[MAX_P * 3];
    int utf8_len = WideCharToMultiByte(CP_UTF8, 0, voice_dir, -1, utf8_buf, sizeof(utf8_buf), NULL, NULL);
    if (utf8_len <= 1) {
        fwprintf(stderr, L"UTF-8 conversion failed\n");
        return 4;
    }
    DWORD data_len = (DWORD)(utf8_len - 1);

    /* 1. Write %LOCALAPPDATA%\MGV\gta6_voice.path */
    wchar_t appdata_path[MAX_P];
    _snwprintf_s(appdata_path, MAX_P, _TRUNCATE, L"%s\\gta6_voice.path", mgv_dir);
    if (!write_utf8_file(appdata_path, utf8_buf, data_len)) return 5;
    wprintf(L"OK: %s -> %s\n", appdata_path, voice_dir);

    /* 2. If --output is provided, also write <out_dir>\mgv_voice\voice.path */
    if (out_dir && out_dir[0]) {
        wchar_t out_clean[MAX_P];
        wcsncpy_s(out_clean, MAX_P, out_dir, _TRUNCATE);
        norm_path(out_clean);
        SHCreateDirectoryExW(NULL, out_clean, NULL);

        wchar_t out_voice_dir[MAX_P], out_file[MAX_P];
        _snwprintf_s(out_voice_dir, MAX_P, _TRUNCATE, L"%s\\mgv_voice", out_clean);
        SHCreateDirectoryExW(NULL, out_voice_dir, NULL);
        _snwprintf_s(out_file, MAX_P, _TRUNCATE, L"%s\\voice.path", out_voice_dir);
        if (!write_utf8_file(out_file, utf8_buf, data_len)) return 6;
        wprintf(L"OK: %s -> %s\n", out_file, voice_dir);
    }

    /* 3. Locate source hook binary and install to all discovered launchers */
    wchar_t hook_src[MAX_P];
    if (!find_source_hook(data_dir, game_dir, hook_src, MAX_P)) {
        wprintf(L"WARN: winmm.dll / mgv_voice.asi not found; skipping launcher hook installation.\n");
        return 0;
    }
    wprintf(L"Hook source: %s\n", hook_src);

    PathList runners, installed;
    list_init(&runners);
    list_init(&installed);
    load_recorded_hooks(rec_file, &installed);
    find_all_runners(game_dir, local_app_data, &runners);

    wprintf(L"Discovered %zu launcher(s).\n", runners.count);
    for (size_t i = 0; i < runners.count; i++) {
        const wchar_t *exe = runners.items[i];
        const wchar_t *nm = base_name(exe);
        wchar_t exe_dir[MAX_P], root_dir[MAX_P];
        parent_dir(exe, exe_dir, MAX_P);
        wcsncpy_s(root_dir, MAX_P, exe_dir, _TRUNCATE);

        int is_larp_or_vodka = (_wcsicmp(nm, L"larp.exe") == 0 || starts_with_ci(nm, L"larp-") ||
                                starts_with_ci(nm, L"larp_") || _wcsicmp(nm, L"vodka.exe") == 0 ||
                                starts_with_ci(nm, L"vodka-") || starts_with_ci(nm, L"vodka_"));
        int is_victory = (_wcsicmp(nm, L"victory.exe") == 0 || starts_with_ci(nm, L"victory-"));

        if (is_larp_or_vodka && _wcsicmp(base_name(exe_dir), L"bin") == 0) {
            parent_dir(exe_dir, root_dir, MAX_P);
        }

        int has_larp_mods = is_larp_or_vodka && binary_has_ascii(exe, "LARP_NO_MODS");
        int is_revictory = is_victory && binary_has_ascii(exe, "VICTORY_MODS");

        if (has_larp_mods || is_revictory) {
            wchar_t mods_dir[MAX_P], asi_dst[MAX_P];
            _snwprintf_s(mods_dir, MAX_P, _TRUNCATE, L"%s\\mods", root_dir);
            SHCreateDirectoryExW(NULL, mods_dir, NULL);
            _snwprintf_s(asi_dst, MAX_P, _TRUNCATE, L"%s\\mgv_voice.asi", mods_dir);

            if (copy_verified_hook(hook_src, asi_dst)) {
                cleanup_parked_asi_variants(mods_dir);
                wprintf(L"OK [mods]: %s -> %s\n", exe, asi_dst);
                list_add_unique(&installed, asi_dst);
                write_sidecar_path_files(mods_dir, utf8_buf, data_len, &installed);
            } else {
                fwprintf(stderr, L"WARN: failed to copy to %s (err=%lu)\n", asi_dst, GetLastError());
            }

            /* Deduplicate our own winmm.dll in exe_dir, root_dir, mods_dir */
            const wchar_t *check_dirs[3] = { exe_dir, root_dir, mods_dir };
            for (int c = 0; c < 3; c++) {
                wchar_t dup[MAX_P];
                _snwprintf_s(dup, MAX_P, _TRUNCATE, L"%s\\winmm.dll", check_dirs[c]);
                if (file_exists(dup) && is_our_proxy(dup)) {
                    if (DeleteFileW(dup)) {
                        wprintf(L"OK [dedup]: removed duplicate %s\n", dup);
                    }
                }
            }

            if (is_revictory) {
                patch_revictory_config(local_app_data);
            }
        } else {
            wchar_t dll_dst[MAX_P], bak_dst[MAX_P];
            _snwprintf_s(dll_dst, MAX_P, _TRUNCATE, L"%s\\winmm.dll", exe_dir);
            _snwprintf_s(bak_dst, MAX_P, _TRUNCATE, L"%s\\winmm.dll.mgv_bak", exe_dir);

            if (file_exists(dll_dst) && !is_our_proxy(dll_dst) && !file_exists(bak_dst)) {
                if (CopyFileW(dll_dst, bak_dst, TRUE)) {
                    wprintf(L"OK [backup]: %s -> %s\n", dll_dst, bak_dst);
                }
            }
            if (copy_verified_hook(hook_src, dll_dst)) {
                wprintf(L"OK [winmm]: %s -> %s\n", exe, dll_dst);
                list_add_unique(&installed, dll_dst);
                write_sidecar_path_files(exe_dir, utf8_buf, data_len, &installed);
            } else {
                fwprintf(stderr, L"WARN: failed to copy to %s (err=%lu)\n", dll_dst, GetLastError());
            }
        }
    }

    install_americas_launcher_mods(local_app_data, hook_src, utf8_buf, data_len, &installed);

    save_recorded_hooks(rec_file, &installed);
    list_free(&runners);
    list_free(&installed);
    return 0;
}
