// Virtual in-memory patching of data.rpf loading screens via host IAT hooks.
// Reads replacement byte ranges from <mod_dir>\loading_patch.pak ("MGVP" v1) without touching data.rpf on disk.
#include "common.h"
#include <stdio.h>
#include <string.h>

#pragma pack(push, 1)
struct LoadingPatchHeader {
    char magic[4];              // "MGVP"
    uint32_t version;           // 1
    uint64_t target_file_size;  // 481544304
    uint32_t range_count;       // 35
    uint32_t reserved;          // 0
};
struct LoadingPatchRange {
    uint64_t file_off;
    uint32_t size;
    uint32_t reserved;
    uint64_t pak_off;
};
#pragma pack(pop)

// ---- pak state ----
static SRWLOCK g_vfs_init_mx = SRWLOCK_INIT;
static std::atomic<int> g_vfs_state{0};  // 0=uninit, 1=ready, -1=absent/disabled
static HANDLE g_pak_handle = INVALID_HANDLE_VALUE;
static uint64_t g_target_size = 0;
static uint32_t g_range_count = 0;
static LoadingPatchRange g_ranges[512];
static uint64_t g_min_off = 0, g_max_end = 0;

// ---- tracked data.rpf handles ----
static SRWLOCK g_handle_mx = SRWLOCK_INIT;
static HANDLE g_tracked[64];
static int g_tracked_n = 0;

// ---- pending async reads ----
struct PendingOv {
    OVERLAPPED *ov;
    void *buf;
    uint64_t off;
};
struct PendingApc {
    OVERLAPPED *ov;
    void *buf;
    uint64_t off;
    LPOVERLAPPED_COMPLETION_ROUTINE orig_cb;
};
static SRWLOCK g_pending_mx = SRWLOCK_INIT;
static PendingOv g_pending_ov[128];
static PendingApc g_pending_apc[64];

// ---- original IAT function pointers ----
typedef HANDLE(WINAPI *CreateFileWFn)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef BOOL(WINAPI *ReadFileFn)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
typedef BOOL(WINAPI *ReadFileExFn)(HANDLE, LPVOID, DWORD, LPOVERLAPPED, LPOVERLAPPED_COMPLETION_ROUTINE);
typedef BOOL(WINAPI *GetOverlappedResultFn)(HANDLE, LPOVERLAPPED, LPDWORD, BOOL);
typedef BOOL(WINAPI *GetOverlappedResultExFn)(HANDLE, LPOVERLAPPED, LPDWORD, DWORD, BOOL);
typedef BOOL(WINAPI *CloseHandleFn)(HANDLE);
typedef BOOL(WINAPI *DuplicateHandleFn)(HANDLE, HANDLE, HANDLE, LPHANDLE, DWORD, BOOL, DWORD);
typedef HANDLE(WINAPI *CreateFileMappingWFn)(HANDLE, LPSECURITY_ATTRIBUTES, DWORD, DWORD, DWORD, LPCWSTR);

struct IoStatusBlock {
    union {
        LONG Status;
        PVOID Pointer;
    };
    ULONG_PTR Information;
};
struct UnicodeString {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
};
struct ObjectAttributes {
    ULONG Length;
    HANDLE RootDirectory;
    UnicodeString *ObjectName;
    ULONG Attributes;
    PVOID SecurityDescriptor;
    PVOID SecurityQualityOfService;
};
typedef LONG(NTAPI *NtReadFileFn)(HANDLE, HANDLE, PVOID, PVOID, IoStatusBlock *, PVOID, ULONG, PLARGE_INTEGER, PULONG);
typedef LONG(NTAPI *NtOpenFileFn)(PHANDLE, ACCESS_MASK, ObjectAttributes *, IoStatusBlock *, ULONG, ULONG);
typedef HANDLE(WINAPI *ReOpenFileFn)(HANDLE, DWORD, DWORD, DWORD);

static CreateFileWFn g_orig_CreateFileW = nullptr;
static ReadFileFn g_orig_ReadFile = nullptr;
static ReadFileExFn g_orig_ReadFileEx = nullptr;
static GetOverlappedResultFn g_orig_GetOverlappedResult = nullptr;
static GetOverlappedResultExFn g_orig_GetOverlappedResultEx = nullptr;
static CloseHandleFn g_orig_CloseHandle = nullptr;
static DuplicateHandleFn g_orig_DuplicateHandle = nullptr;
static CreateFileMappingWFn g_orig_CreateFileMappingW = nullptr;
static NtReadFileFn g_orig_NtReadFile = nullptr;
static NtOpenFileFn g_orig_NtOpenFile = nullptr;
static ReOpenFileFn g_orig_ReOpenFile = nullptr;

static void log_data_read(uint64_t off, uint32_t len, int ov, const char *src) {
    static volatile LONG g_read_logs = 0;
    LONG n = InterlockedIncrement(&g_read_logs);
    if (n <= 10) {
        vh_log("vfs: read data.rpf off=%llu len=%u ov=%d (%s)",
               (unsigned long long)off, len, ov, src);
    }
}

static bool pak_path(wchar_t *out, size_t cap) {
    if (!g_vh.mod_dir[0]) return false;
    _snwprintf_s(out, cap, _TRUNCATE, L"%s\\loading_patch.pak", g_vh.mod_dir);
    return true;
}

static bool ensure_vfs_loaded() {
    int st = g_vfs_state.load(std::memory_order_acquire);
    if (st != 0) return st == 1;

    AcquireSRWLockExclusive(&g_vfs_init_mx);
    st = g_vfs_state.load(std::memory_order_relaxed);
    if (st != 0) {
        ReleaseSRWLockExclusive(&g_vfs_init_mx);
        return st == 1;
    }

    wchar_t p[MAX_PATH];
    if (!pak_path(p, MAX_PATH)) {
        g_vfs_state.store(-1, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_vfs_init_mx);
        return false;
    }

    HANDLE h = g_orig_CreateFileW
        ? g_orig_CreateFileW(p, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)
        : CreateFileW(p, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        g_vfs_state.store(-1, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_vfs_init_mx);
        return false;
    }

    auto read_sync = [&](void *dst, DWORD sz) -> bool {
        DWORD rd = 0;
        BOOL ok = g_orig_ReadFile ? g_orig_ReadFile(h, dst, sz, &rd, nullptr) : ReadFile(h, dst, sz, &rd, nullptr);
        return ok && rd == sz;
    };

    LoadingPatchHeader hdr{};
    if (!read_sync(&hdr, sizeof(hdr)) || memcmp(hdr.magic, "MGVP", 4) != 0 || hdr.version != 1 ||
        hdr.range_count == 0 || hdr.range_count > 512) {
        vh_log("vfs: bad loading_patch.pak header");
        if (g_orig_CloseHandle) g_orig_CloseHandle(h); else CloseHandle(h);
        g_vfs_state.store(-1, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_vfs_init_mx);
        return false;
    }

    if (!read_sync(g_ranges, hdr.range_count * (DWORD)sizeof(LoadingPatchRange))) {
        vh_log("vfs: failed to read loading_patch.pak range table");
        if (g_orig_CloseHandle) g_orig_CloseHandle(h); else CloseHandle(h);
        g_vfs_state.store(-1, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_vfs_init_mx);
        return false;
    }

    g_pak_handle = h;
    g_target_size = hdr.target_file_size;
    g_range_count = hdr.range_count;
    g_min_off = g_ranges[0].file_off;
    g_max_end = g_ranges[g_range_count - 1].file_off + g_ranges[g_range_count - 1].size;
    g_vfs_state.store(1, std::memory_order_release);
    vh_log("vfs: loaded loading_patch.pak (%u ranges, data.rpf size=%llu, span=%llu..%llu)",
           g_range_count, (unsigned long long)g_target_size,
           (unsigned long long)g_min_off, (unsigned long long)g_max_end);
    ReleaseSRWLockExclusive(&g_vfs_init_mx);
    return true;
}

void vh_init_vfs_patch() {
    ensure_vfs_loaded();
}

static bool ends_with_data_rpf_n(const wchar_t *path, size_t len) {
    if (!path) return false;
    const wchar_t *sfx = L"data.rpf";
    constexpr size_t sfx_len = 8;
    if (len < sfx_len) return false;
    if (_wcsnicmp(path + len - sfx_len, sfx, sfx_len) != 0) return false;
    if (len == sfx_len) return true;
    wchar_t prev = path[len - sfx_len - 1];
    return prev == L'\\' || prev == L'/';
}

static bool ends_with_data_rpf(LPCWSTR path) {
    return path && ends_with_data_rpf_n(path, wcslen(path));
}

static void track_handle(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return;
    AcquireSRWLockExclusive(&g_handle_mx);
    for (int i = 0; i < g_tracked_n; i++) {
        if (g_tracked[i] == h) {
            ReleaseSRWLockExclusive(&g_handle_mx);
            return;
        }
    }
    if (g_tracked_n < 64) g_tracked[g_tracked_n++] = h;
    ReleaseSRWLockExclusive(&g_handle_mx);
}

static void untrack_handle(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return;
    AcquireSRWLockExclusive(&g_handle_mx);
    for (int i = 0; i < g_tracked_n; i++) {
        if (g_tracked[i] == h) {
            g_tracked[i] = g_tracked[--g_tracked_n];
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_handle_mx);
}

static bool is_tracked(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return false;
    AcquireSRWLockShared(&g_handle_mx);
    bool found = false;
    for (int i = 0; i < g_tracked_n; i++) {
        if (g_tracked[i] == h) {
            found = true;
            break;
        }
    }
    ReleaseSRWLockShared(&g_handle_mx);
    return found;
}

static bool read_pak_at(uint64_t pak_off, void *dst, uint32_t len) {
    uint8_t *out = (uint8_t *)dst;
    uint32_t done = 0;
    while (done < len) {
        uint64_t cur = pak_off + done;
        OVERLAPPED ov{};
        ov.Offset = (DWORD)(cur & 0xFFFFFFFFu);
        ov.OffsetHigh = (DWORD)(cur >> 32);
        DWORD rd = 0;
        BOOL ok = g_orig_ReadFile
            ? g_orig_ReadFile(g_pak_handle, out + done, len - done, &rd, &ov)
            : ReadFile(g_pak_handle, out + done, len - done, &rd, &ov);
        if (!ok || rd == 0) return false;
        done += rd;
    }
    return true;
}

static uint32_t apply_vfs_patch(void *buf, uint64_t file_off, uint32_t bytes_read, const char *src) {
    if (!buf || bytes_read == 0 || g_vfs_state.load(std::memory_order_acquire) != 1) return 0;
    uint64_t req_end = file_off + (uint64_t)bytes_read;
    if (req_end <= g_min_off || file_off >= g_max_end) return 0;

    uint32_t patched = 0;
    for (uint32_t i = 0; i < g_range_count; i++) {
        const LoadingPatchRange &r = g_ranges[i];
        if (r.file_off >= req_end) break;
        uint64_t r_end = r.file_off + (uint64_t)r.size;
        if (r_end <= file_off) continue;

        uint64_t ov_lo = (file_off > r.file_off) ? file_off : r.file_off;
        uint64_t ov_hi = (req_end < r_end) ? req_end : r_end;
        uint32_t ov_len = (uint32_t)(ov_hi - ov_lo);
        uint64_t pak_off = r.pak_off + (ov_lo - r.file_off);
        uint8_t *dst = (uint8_t *)buf + (size_t)(ov_lo - file_off);

        if (read_pak_at(pak_off, dst, ov_len)) patched += ov_len;
    }

    if (patched > 0) {
        static volatile LONG g_patch_logs = 0;
        LONG n = InterlockedIncrement(&g_patch_logs);
        if (n <= 40) {
            vh_log("vfs: patched data.rpf off=%llu len=%u -> %u bytes (%s)",
                   (unsigned long long)file_off, bytes_read, patched, src);
        }
    }
    return patched;
}

static void record_pending_ov(OVERLAPPED *ov, void *buf, uint64_t off) {
    AcquireSRWLockExclusive(&g_pending_mx);
    for (int i = 0; i < 128; i++) {
        if (!g_pending_ov[i].ov || g_pending_ov[i].ov == ov) {
            g_pending_ov[i] = {ov, buf, off};
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_pending_mx);
}

static bool pop_pending_ov(OVERLAPPED *ov, PendingOv &out) {
    AcquireSRWLockExclusive(&g_pending_mx);
    for (int i = 0; i < 128; i++) {
        if (g_pending_ov[i].ov == ov) {
            out = g_pending_ov[i];
            g_pending_ov[i].ov = nullptr;
            ReleaseSRWLockExclusive(&g_pending_mx);
            return true;
        }
    }
    ReleaseSRWLockExclusive(&g_pending_mx);
    return false;
}

static void CALLBACK vfs_apc_trampoline(DWORD err, DWORD nbytes, LPOVERLAPPED ov) {
    PendingApc ent{};
    bool found = false;
    AcquireSRWLockExclusive(&g_pending_mx);
    for (int i = 0; i < 64; i++) {
        if (g_pending_apc[i].ov == ov) {
            ent = g_pending_apc[i];
            g_pending_apc[i].ov = nullptr;
            found = true;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_pending_mx);
    if (found) {
        if (err == 0 && nbytes > 0) apply_vfs_patch(ent.buf, ent.off, nbytes, "ReadFileEx");
        if (ent.orig_cb) ent.orig_cb(err, nbytes, ov);
    }
}

// ---- IAT hooks ----

static HANDLE WINAPI hook_CreateFileW(LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
                                      LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition,
                                      DWORD dwFlagsAndAttributes, HANDLE hTemplateFile) {
    HANDLE h = g_orig_CreateFileW(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                                  dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
    if (h != INVALID_HANDLE_VALUE && ends_with_data_rpf(lpFileName) && ensure_vfs_loaded()) {
        LARGE_INTEGER sz{};
        if (GetFileSizeEx(h, &sz) && (uint64_t)sz.QuadPart == g_target_size) {
            track_handle(h);
            vh_log("vfs: tracked data.rpf handle=%p", h);
        }
    }
    return h;
}

static BOOL WINAPI hook_DuplicateHandle(HANDLE hSrcProc, HANDLE hSrc, HANDLE hDstProc, LPHANDLE lpDst,
                                        DWORD dwAccess, BOOL bInherit, DWORD dwOpts) {
    BOOL ok = g_orig_DuplicateHandle(hSrcProc, hSrc, hDstProc, lpDst, dwAccess, bInherit, dwOpts);
    if (ok && lpDst && hSrcProc == GetCurrentProcess() && hDstProc == GetCurrentProcess() && is_tracked(hSrc)) {
        track_handle(*lpDst);
    }
    return ok;
}

static BOOL WINAPI hook_CloseHandle(HANDLE h) {
    untrack_handle(h);
    return g_orig_CloseHandle(h);
}

static HANDLE WINAPI hook_CreateFileMappingW(HANDLE hFile, LPSECURITY_ATTRIBUTES lpAttr, DWORD flProtect,
                                            DWORD dwMaxHigh, DWORD dwMaxLow, LPCWSTR lpName) {
    if (is_tracked(hFile)) {
        static volatile LONG g_map_warn = 0;
        if (InterlockedIncrement(&g_map_warn) <= 4) {
            vh_log("vfs: WARNING data.rpf mapped via CreateFileMappingW h=%p", hFile);
        }
    }
    return g_orig_CreateFileMappingW(hFile, lpAttr, flProtect, dwMaxHigh, dwMaxLow, lpName);
}

static BOOL WINAPI hook_ReadFile(HANDLE hFile, LPVOID lpBuffer, DWORD nNumberOfBytesToRead,
                                 LPDWORD lpNumberOfBytesRead, LPOVERLAPPED lpOverlapped) {
    if (!is_tracked(hFile)) {
        return g_orig_ReadFile(hFile, lpBuffer, nNumberOfBytesToRead, lpNumberOfBytesRead, lpOverlapped);
    }

    if (!lpOverlapped) {
        LARGE_INTEGER zero{}, pos{};
        bool have_pos = SetFilePointerEx(hFile, zero, &pos, FILE_CURRENT) != 0;
        if (have_pos) log_data_read((uint64_t)pos.QuadPart, nNumberOfBytesToRead, 0, "ReadFile");
        BOOL ok = g_orig_ReadFile(hFile, lpBuffer, nNumberOfBytesToRead, lpNumberOfBytesRead, nullptr);
        if (ok && have_pos && lpNumberOfBytesRead && *lpNumberOfBytesRead > 0) {
            apply_vfs_patch(lpBuffer, (uint64_t)pos.QuadPart, *lpNumberOfBytesRead, "ReadFile");
        }
        return ok;
    }

    uint64_t off = ((uint64_t)lpOverlapped->OffsetHigh << 32) | lpOverlapped->Offset;
    log_data_read(off, nNumberOfBytesToRead, 1, "ReadFile(ov)");
    if (off + (uint64_t)nNumberOfBytesToRead <= g_min_off || off >= g_max_end) {
        return g_orig_ReadFile(hFile, lpBuffer, nNumberOfBytesToRead, lpNumberOfBytesRead, lpOverlapped);
    }

    BOOL ok = g_orig_ReadFile(hFile, lpBuffer, nNumberOfBytesToRead, lpNumberOfBytesRead, lpOverlapped);
    if (ok) {
        DWORD got = lpNumberOfBytesRead ? *lpNumberOfBytesRead : (DWORD)lpOverlapped->InternalHigh;
        if (got > 0) apply_vfs_patch(lpBuffer, off, got, "ReadFile(ov)");
    } else if (GetLastError() == ERROR_IO_PENDING) {
        DWORD got = 0;
        if (g_orig_GetOverlappedResult && g_orig_GetOverlappedResult(hFile, lpOverlapped, &got, TRUE) && got > 0) {
            apply_vfs_patch(lpBuffer, off, got, "ReadFile(ov-wait)");
        } else {
            record_pending_ov(lpOverlapped, lpBuffer, off);
        }
        SetLastError(ERROR_IO_PENDING);
    }
    return ok;
}

static BOOL WINAPI hook_GetOverlappedResult(HANDLE hFile, LPOVERLAPPED lpOverlapped,
                                            LPDWORD lpNumberOfBytesTransferred, BOOL bWait) {
    BOOL ok = g_orig_GetOverlappedResult(hFile, lpOverlapped, lpNumberOfBytesTransferred, bWait);
    if (ok && lpNumberOfBytesTransferred && *lpNumberOfBytesTransferred > 0) {
        PendingOv ent{};
        if (pop_pending_ov(lpOverlapped, ent)) {
            apply_vfs_patch(ent.buf, ent.off, *lpNumberOfBytesTransferred, "GetOverlappedResult");
        }
    }
    return ok;
}

static BOOL WINAPI hook_GetOverlappedResultEx(HANDLE hFile, LPOVERLAPPED lpOverlapped,
                                              LPDWORD lpNumberOfBytesTransferred, DWORD dwMilliseconds, BOOL bAlertable) {
    BOOL ok = g_orig_GetOverlappedResultEx(hFile, lpOverlapped, lpNumberOfBytesTransferred, dwMilliseconds, bAlertable);
    if (ok && lpNumberOfBytesTransferred && *lpNumberOfBytesTransferred > 0) {
        PendingOv ent{};
        if (pop_pending_ov(lpOverlapped, ent)) {
            apply_vfs_patch(ent.buf, ent.off, *lpNumberOfBytesTransferred, "GetOverlappedResultEx");
        }
    }
    return ok;
}

static BOOL WINAPI hook_ReadFileEx(HANDLE hFile, LPVOID lpBuffer, DWORD nNumberOfBytesToRead,
                                   LPOVERLAPPED lpOverlapped, LPOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine) {
    if (!is_tracked(hFile) || !lpOverlapped) {
        return g_orig_ReadFileEx(hFile, lpBuffer, nNumberOfBytesToRead, lpOverlapped, lpCompletionRoutine);
    }
    uint64_t off = ((uint64_t)lpOverlapped->OffsetHigh << 32) | lpOverlapped->Offset;
    if (off + (uint64_t)nNumberOfBytesToRead <= g_min_off || off >= g_max_end) {
        return g_orig_ReadFileEx(hFile, lpBuffer, nNumberOfBytesToRead, lpOverlapped, lpCompletionRoutine);
    }

    AcquireSRWLockExclusive(&g_pending_mx);
    for (int i = 0; i < 64; i++) {
        if (!g_pending_apc[i].ov || g_pending_apc[i].ov == lpOverlapped) {
            g_pending_apc[i] = {lpOverlapped, lpBuffer, off, lpCompletionRoutine};
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_pending_mx);
    return g_orig_ReadFileEx(hFile, lpBuffer, nNumberOfBytesToRead, lpOverlapped, vfs_apc_trampoline);
}

static LONG NTAPI hook_NtOpenFile(PHANDLE FileHandle, ACCESS_MASK DesiredAccess, ObjectAttributes *ObjectAttributes,
                                  IoStatusBlock *IoStatusBlock, ULONG ShareAccess, ULONG OpenOptions) {
    LONG st = g_orig_NtOpenFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock, ShareAccess, OpenOptions);
    if (st == 0 && FileHandle && *FileHandle && ObjectAttributes && ObjectAttributes->ObjectName && ObjectAttributes->ObjectName->Buffer) {
        UnicodeString *us = ObjectAttributes->ObjectName;
        if (ends_with_data_rpf_n(us->Buffer, us->Length / sizeof(wchar_t)) && ensure_vfs_loaded()) {
            LARGE_INTEGER sz{};
            if (GetFileSizeEx(*FileHandle, &sz) && (uint64_t)sz.QuadPart == g_target_size) {
                track_handle(*FileHandle);
                vh_log("vfs: tracked data.rpf via NtOpenFile handle=%p", *FileHandle);
            }
        }
    }
    return st;
}

static HANDLE WINAPI hook_ReOpenFile(HANDLE hOriginalFile, DWORD dwDesiredAccess, DWORD dwShareMode, DWORD dwFlagsAndAttributes) {
    HANDLE h = g_orig_ReOpenFile(hOriginalFile, dwDesiredAccess, dwShareMode, dwFlagsAndAttributes);
    if (h != INVALID_HANDLE_VALUE && is_tracked(hOriginalFile)) {
        track_handle(h);
        vh_log("vfs: tracked data.rpf via ReOpenFile handle=%p", h);
    }
    return h;
}

static LONG NTAPI hook_NtReadFile(HANDLE FileHandle, HANDLE Event, PVOID ApcRoutine, PVOID ApcContext,
                                  IoStatusBlock *IoStatusBlock, PVOID Buffer, ULONG Length,
                                  PLARGE_INTEGER ByteOffset, PULONG Key) {
    if (!is_tracked(FileHandle)) {
        return g_orig_NtReadFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, Buffer, Length, ByteOffset, Key);
    }

    uint64_t off = 0;
    bool have_off = false;
    if (ByteOffset && ByteOffset->QuadPart >= 0) {
        off = (uint64_t)ByteOffset->QuadPart;
        have_off = true;
    } else {
        LARGE_INTEGER zero{}, pos{};
        if (SetFilePointerEx(FileHandle, zero, &pos, FILE_CURRENT)) {
            off = (uint64_t)pos.QuadPart;
            have_off = true;
        }
    }

    if (have_off) log_data_read(off, Length, 0, "NtReadFile");
    LONG st = g_orig_NtReadFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, Buffer, Length, ByteOffset, Key);
    if (st == 0x00000103L /* STATUS_PENDING */ && have_off && !(off + (uint64_t)Length <= g_min_off || off >= g_max_end)) {
        WaitForSingleObject(Event ? Event : FileHandle, INFINITE);
        if (IoStatusBlock && IoStatusBlock->Status == 0 && IoStatusBlock->Information > 0) {
            apply_vfs_patch(Buffer, off, (uint32_t)IoStatusBlock->Information, "NtReadFile(pending)");
        }
    } else if (st == 0 && have_off && IoStatusBlock && IoStatusBlock->Information > 0) {
        apply_vfs_patch(Buffer, off, (uint32_t)IoStatusBlock->Information, "NtReadFile");
    }
    return st;
}

static bool patch_iat_entry(HMODULE mod, const char *dll_name, const char *fn_name, void *hook_fn, void **orig_out) {
    const uint8_t *base = (const uint8_t *)mod;
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    const IMAGE_DATA_DIRECTORY &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return false;

    const IMAGE_IMPORT_DESCRIPTOR *imp = (const IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress);
    for (; imp->Name; imp++) {
        const char *cur_dll = (const char *)(base + imp->Name);
        if (_stricmp(cur_dll, dll_name) != 0) continue;
        const IMAGE_THUNK_DATA64 *orig_th = (const IMAGE_THUNK_DATA64 *)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        IMAGE_THUNK_DATA64 *iat_th = (IMAGE_THUNK_DATA64 *)(base + imp->FirstThunk);
        for (; orig_th->u1.AddressOfData; orig_th++, iat_th++) {
            if (IMAGE_SNAP_BY_ORDINAL64(orig_th->u1.Ordinal)) continue;
            const IMAGE_IMPORT_BY_NAME *ibn = (const IMAGE_IMPORT_BY_NAME *)(base + orig_th->u1.AddressOfData);
            if (strcmp((const char *)ibn->Name, fn_name) == 0) {
                if (orig_out && !*orig_out) *orig_out = (void *)iat_th->u1.Function;
                return vh_patch_qword((uint64_t *)&iat_th->u1.Function, (uint64_t)hook_fn);
            }
        }
    }
    return false;
}

void vh_install_vfs_hooks() {
    wchar_t p[MAX_PATH];
    if (!pak_path(p, MAX_PATH)) return;
    DWORD attr = GetFileAttributesW(p);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) return;

    HMODULE host = GetModuleHandleW(nullptr);
    if (!host) return;
    int hooked = 0;
    if (patch_iat_entry(host, "KERNEL32.dll", "CreateFileW", (void *)hook_CreateFileW, (void **)&g_orig_CreateFileW)) hooked++;
    if (patch_iat_entry(host, "KERNEL32.dll", "ReadFile", (void *)hook_ReadFile, (void **)&g_orig_ReadFile)) hooked++;
    if (patch_iat_entry(host, "KERNEL32.dll", "ReadFileEx", (void *)hook_ReadFileEx, (void **)&g_orig_ReadFileEx)) hooked++;
    if (patch_iat_entry(host, "KERNEL32.dll", "GetOverlappedResult", (void *)hook_GetOverlappedResult, (void **)&g_orig_GetOverlappedResult)) hooked++;
    if (patch_iat_entry(host, "KERNEL32.dll", "GetOverlappedResultEx", (void *)hook_GetOverlappedResultEx, (void **)&g_orig_GetOverlappedResultEx)) hooked++;
    if (patch_iat_entry(host, "KERNEL32.dll", "CloseHandle", (void *)hook_CloseHandle, (void **)&g_orig_CloseHandle)) hooked++;
    if (patch_iat_entry(host, "KERNEL32.dll", "DuplicateHandle", (void *)hook_DuplicateHandle, (void **)&g_orig_DuplicateHandle)) hooked++;
    if (patch_iat_entry(host, "KERNEL32.dll", "ReOpenFile", (void *)hook_ReOpenFile, (void **)&g_orig_ReOpenFile)) hooked++;
    if (patch_iat_entry(host, "KERNEL32.dll", "CreateFileMappingW", (void *)hook_CreateFileMappingW, (void **)&g_orig_CreateFileMappingW)) hooked++;
    if (patch_iat_entry(host, "ntdll.dll", "NtReadFile", (void *)hook_NtReadFile, (void **)&g_orig_NtReadFile)) hooked++;
    if (patch_iat_entry(host, "ntdll.dll", "NtOpenFile", (void *)hook_NtOpenFile, (void **)&g_orig_NtOpenFile)) hooked++;
    vh_log("vfs: installed %d IAT hook(s) for data.rpf", hooked);
}

void vh_hook_game_vfs(uint64_t game_base) {
    if (!game_base || g_vfs_state.load(std::memory_order_acquire) != 1) return;
    HMODULE mod = (HMODULE)game_base;
    int hooked = 0;
    if (patch_iat_entry(mod, "api-ms-win-core-file-l1-1-0.dll", "CreateFileW", (void *)hook_CreateFileW, (void **)&g_orig_CreateFileW)) hooked++;
    if (patch_iat_entry(mod, "api-ms-win-core-file-l1-1-0.dll", "ReadFile", (void *)hook_ReadFile, (void **)&g_orig_ReadFile)) hooked++;
    if (patch_iat_entry(mod, "api-ms-win-core-handle-l1-1-0.dll", "CloseHandle", (void *)hook_CloseHandle, (void **)&g_orig_CloseHandle)) hooked++;
    vh_log("vfs: installed %d IAT hook(s) in game image", hooked);
}
