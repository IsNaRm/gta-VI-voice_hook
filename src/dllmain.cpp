// winmm.dll proxy: forwards every export to the system winmm.dll, then starts the voice hook.
#include "common.h"
#include "winmm_names.inc"

extern "C" uint64_t mgv_winmm_ptrs[MGV_WINMM_COUNT] = {};
void vh_start(HMODULE self);

static void load_real_winmm() {
    wchar_t sys[MAX_PATH];
    UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    if (!n || n > MAX_PATH - 12) return;
    wcscat_s(sys, L"\\winmm.dll");
    HMODULE real = LoadLibraryW(sys);
    if (!real) return;
    for (int i = 0; i < MGV_WINMM_COUNT; i++) {
        FARPROC p = k_winmm_exports[i].name ? GetProcAddress(real, k_winmm_exports[i].name)
                                            : GetProcAddress(real, MAKEINTRESOURCEA(k_winmm_exports[i].ordinal));
        mgv_winmm_ptrs[i] = (uint64_t)p;
    }
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        wchar_t self_path[MAX_PATH];
        DWORD sn = GetModuleFileNameW(inst, self_path, MAX_PATH);
        const wchar_t *self_name = self_path + sn;
        while (self_name > self_path && self_name[-1] != L'\\') self_name--;
        if (_wcsicmp(self_name, L"winmm.dll") == 0) {
            load_real_winmm();  // system32 path: no recursion into ourselves
        }
        wchar_t exe[MAX_PATH];
        DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const wchar_t *name = exe + n;
        while (name > exe && name[-1] != L'\\') name--;
        if (_wcsicmp(name, L"vodka-launcher.exe") != 0) vh_start(inst);
    }
    return TRUE;
}
