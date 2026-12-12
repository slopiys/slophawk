// ==WindhawkMod==
// @id              startallback-small-icon-badges
// @name            StartAllBack small icon badges
// @description     Shows overlay badges (unread counts, status dots) on StartAllBack's taskbar buttons when small icons are on
// @version         1.0
// @author          Claude
// @include         explorer.exe
// @architecture    x86-64
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# StartAllBack small icon badges

With small taskbar icons, StartAllBack doesn't draw the overlay icons apps
set on their taskbar button (`ITaskbarList3::SetOverlayIcon`: Discord's
unread dot, Telegram's unread count, Outlook's new mail, ...). This mod
draws them anyway, scaled down so they sit in the button icon's corner
instead of covering it.

Windows' own "Show badges on taskbar buttons" setting still applies: with it
off, no badges are drawn, small icons or not.

## How it works

StartAllBack draws taskbar buttons itself (Windows 11 24H2 and later no
longer has the old taskbar's drawing code). Its button drawing code skips the
overlay icon when small icons are on. The mod finds that check in
`StartAllBackX64.dll` by its byte pattern and removes it, then shrinks the
overlay by scaling the small icon size StartAllBack asks Windows for at that
one spot.

## Compatibility

Made for StartAllBack 3.9.28. StartAllBack has no public symbols, so a
StartAllBack update that changes this code may stop the mod from working. In
that case the mod logs that it couldn't find the check and changes nothing.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- overlaySize: 75
  $name: Badge size at small icons (%)
  $description: >-
    Size of the badge relative to a small icon (16 px at 100% scaling).
    100 covers the whole button icon; 75 gives a 12 px badge in its corner
*/
// ==/WindhawkModSettings==

#include <windhawk_utils.h>

#include <atomic>
#include <mutex>

// StartAllBack 3.9.28, StartAllBackX64.dll, in the taskbar button drawing
// function (RVA 0x5f93c):
//
//   49 83 7C 24 48 00     cmp  qword ptr [r12+48h], 0   ; overlay HICON
//   0F 84 xx xx xx xx     je   skip
//   83 3D xx xx xx xx 00  cmp  dword ptr [TaskbarSmallIcons], 0
//   0F 85 xx xx xx xx     jne  skip                     ; <- patched to NOP
//   83 3D xx xx xx xx 00  cmp  dword ptr [TaskbarBadges], 0
//   0F 84 xx xx xx xx     je   skip
//   41 8B 54 24 14        mov  edx, [r12+14h]           ; dpi
//   B9 31 00 00 00        mov  ecx, SM_CXSMICON
//   FF 15 xx xx xx xx     call GetSystemMetricsForDpi   ; overlay width
//   41 8B 54 24 14        mov  edx, [r12+14h]
//   B9 32 00 00 00        mov  ecx, SM_CYSMICON
//   44 8B F0              mov  r14d, eax
//   FF 15 xx xx xx xx     call GetSystemMetricsForDpi   ; overlay height

constexpr BYTE kPattern[] = {
    0x49, 0x83, 0x7C, 0x24, 0x48, 0x00,                    // +0x00
    0x0F, 0x84, 0x00, 0x00, 0x00, 0x00,                    // +0x06
    0x83, 0x3D, 0x00, 0x00, 0x00, 0x00, 0x00,              // +0x0C
    0x0F, 0x85, 0x00, 0x00, 0x00, 0x00,                    // +0x13
    0x83, 0x3D, 0x00, 0x00, 0x00, 0x00, 0x00,              // +0x19
    0x0F, 0x84, 0x00, 0x00, 0x00, 0x00,                    // +0x20
    0x41, 0x8B, 0x54, 0x24, 0x14,                          // +0x26
    0xB9, 0x31, 0x00, 0x00, 0x00,                          // +0x2B
    0xFF, 0x15, 0x00, 0x00, 0x00, 0x00,                    // +0x30
    0x41, 0x8B, 0x54, 0x24, 0x14,                          // +0x36
    0xB9, 0x32, 0x00, 0x00, 0x00,                          // +0x3B
    0x44, 0x8B, 0xF0,                                      // +0x40
    0xFF, 0x15, 0x00, 0x00, 0x00, 0x00,                    // +0x43
};
// 'x' must match, '?' is a wildcard.
constexpr char kMask[] =
    "xxxxxx"
    "xx????"
    "xx?????"
    "xx????"
    "xx?????"
    "xx????"
    "xxxxx"
    "xxxxx"
    "xx????"
    "xxxxx"
    "xxxxx"
    "xxx"
    "xx????";
static_assert(sizeof(kPattern) == sizeof(kMask) - 1);

constexpr size_t kSmallIconsCmp = 0x0C;     // cmp [TaskbarSmallIcons], 0
constexpr size_t kSmallIconsJne = 0x13;     // jne skip, 6 bytes
constexpr size_t kWidthCallReturn = 0x36;   // after 1st GetSystemMetricsForDpi
constexpr size_t kHeightCallReturn = 0x49;  // after 2nd GetSystemMetricsForDpi

constexpr BYTE kNop6[] = {0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00};

std::mutex g_patchMutex;
BYTE* g_jneAddress;
BYTE g_originalJne[6];
std::atomic<const int*> g_smallIconsFlag;
std::atomic<void*> g_widthReturn;
std::atomic<void*> g_heightReturn;
std::atomic<int> g_overlaySize{75};

BYTE* FindPattern(HMODULE module) {
    auto base = (BYTE*)module;
    auto dos = (IMAGE_DOS_HEADER*)base;
    auto nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    auto section = IMAGE_FIRST_SECTION(nt);
    BYTE* found = nullptr;
    for (WORD s = 0; s < nt->FileHeader.NumberOfSections; s++, section++) {
        if (!(section->Characteristics & IMAGE_SCN_MEM_EXECUTE)) {
            continue;
        }
        BYTE* start = base + section->VirtualAddress;
        size_t size = section->Misc.VirtualSize;
        if (size < sizeof(kPattern)) {
            continue;
        }
        for (size_t i = 0; i <= size - sizeof(kPattern); i++) {
            size_t j = 0;
            while (j < sizeof(kPattern) &&
                   (kMask[j] == '?' || start[i + j] == kPattern[j])) {
                j++;
            }
            if (j == sizeof(kPattern)) {
                if (found) {
                    Wh_Log(L"Pattern found more than once, not patching");
                    return nullptr;
                }
                found = start + i;
            }
        }
    }
    return found;
}

bool WriteCode(void* address, const void* bytes, size_t size) {
    DWORD oldProtect;
    if (!VirtualProtect(address, size, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        return false;
    }
    memcpy(address, bytes, size);
    VirtualProtect(address, size, oldProtect, &oldProtect);
    FlushInstructionCache(GetCurrentProcess(), address, size);
    return true;
}

void RedrawTaskbars() {
    EnumWindows(
        [](HWND hwnd, LPARAM) -> BOOL {
            DWORD pid;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid != GetCurrentProcessId()) {
                return TRUE;
            }
            WCHAR className[64];
            if (GetClassNameW(hwnd, className, ARRAYSIZE(className)) &&
                (wcscmp(className, L"Shell_TrayWnd") == 0 ||
                 wcscmp(className, L"Shell_SecondaryTrayWnd") == 0)) {
                RedrawWindow(hwnd, nullptr, nullptr,
                             RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN |
                                 RDW_FRAME);
            }
            return TRUE;
        },
        0);
}

// Returns true if the module is StartAllBack's and has been patched now.
bool PatchStartAllBack(HMODULE module) {
    std::lock_guard lock(g_patchMutex);
    if (g_jneAddress) {
        return false;
    }

    BYTE* match = FindPattern(module);
    if (!match) {
        Wh_Log(L"Badge check not found in StartAllBackX64.dll; this "
               L"StartAllBack version isn't supported");
        return false;
    }

    BYTE* cmp = match + kSmallIconsCmp;
    INT32 displacement = *(INT32*)(cmp + 2);
    // cmp dword ptr [rip+disp32], imm8 is 7 bytes long.
    g_smallIconsFlag = (const int*)(cmp + 7 + displacement);
    g_widthReturn = match + kWidthCallReturn;
    g_heightReturn = match + kHeightCallReturn;

    BYTE* jne = match + kSmallIconsJne;
    memcpy(g_originalJne, jne, sizeof(g_originalJne));
    if (!WriteCode(jne, kNop6, sizeof(kNop6))) {
        Wh_Log(L"VirtualProtect failed: %u", GetLastError());
        g_widthReturn = nullptr;
        g_heightReturn = nullptr;
        return false;
    }
    g_jneAddress = jne;

    Wh_Log(L"Patched StartAllBackX64.dll at RVA 0x%X",
           (UINT)(jne - (BYTE*)module));
    return true;
}

void UnpatchStartAllBack() {
    std::lock_guard lock(g_patchMutex);
    if (!g_jneAddress) {
        return;
    }
    // Only restore while StartAllBack is still loaded.
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)g_jneAddress, &module)) {
        WriteCode(g_jneAddress, g_originalJne, sizeof(g_originalJne));
    }
    g_widthReturn = nullptr;
    g_heightReturn = nullptr;
    g_jneAddress = nullptr;
}

bool IsStartAllBackModule(HMODULE module) {
    WCHAR path[MAX_PATH];
    DWORD length = GetModuleFileNameW(module, path, ARRAYSIZE(path));
    if (!length || length == ARRAYSIZE(path)) {
        return false;
    }
    const WCHAR* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    return _wcsicmp(name, L"StartAllBackX64.dll") == 0;
}

using GetSystemMetricsForDpi_t = decltype(&GetSystemMetricsForDpi);
GetSystemMetricsForDpi_t GetSystemMetricsForDpi_Original;
int WINAPI GetSystemMetricsForDpi_Hook(int nIndex, UINT dpi) {
    int result = GetSystemMetricsForDpi_Original(nIndex, dpi);

    void* returnAddress = __builtin_return_address(0);
    if ((returnAddress == g_widthReturn.load() ||
         returnAddress == g_heightReturn.load()) &&
        returnAddress) {
        const int* smallIcons = g_smallIconsFlag;
        if (smallIcons && *smallIcons) {
            int scaled = MulDiv(result, g_overlaySize, 100);
            result = scaled > 0 ? scaled : 1;
        }
    }

    return result;
}

using LoadLibraryExW_t = decltype(&LoadLibraryExW);
LoadLibraryExW_t LoadLibraryExW_Original;
HMODULE WINAPI LoadLibraryExW_Hook(LPCWSTR lpLibFileName,
                                   HANDLE hFile,
                                   DWORD dwFlags) {
    HMODULE module = LoadLibraryExW_Original(lpLibFileName, hFile, dwFlags);
    if (module && !g_jneAddress &&
        !(dwFlags & (LOAD_LIBRARY_AS_DATAFILE |
                     LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE |
                     LOAD_LIBRARY_AS_IMAGE_RESOURCE)) &&
        IsStartAllBackModule(module)) {
        PatchStartAllBack(module);
    }
    return module;
}

void LoadSettings() {
    int size = Wh_GetIntSetting(L"overlaySize");
    if (size < 25) {
        size = 25;
    } else if (size > 100) {
        size = 100;
    }
    g_overlaySize = size;
}

BOOL Wh_ModInit() {
    Wh_Log(L">");

    LoadSettings();

    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    auto pGetSystemMetricsForDpi =
        user32 ? (GetSystemMetricsForDpi_t)GetProcAddress(
                     user32, "GetSystemMetricsForDpi")
               : nullptr;
    if (!pGetSystemMetricsForDpi) {
        Wh_Log(L"GetSystemMetricsForDpi not found");
        return FALSE;
    }
    Wh_SetFunctionHook((void*)pGetSystemMetricsForDpi,
                       (void*)GetSystemMetricsForDpi_Hook,
                       (void**)&GetSystemMetricsForDpi_Original);

    HMODULE kernelBase = GetModuleHandleW(L"kernelbase.dll");
    auto pLoadLibraryExW =
        kernelBase
            ? (LoadLibraryExW_t)GetProcAddress(kernelBase, "LoadLibraryExW")
            : nullptr;
    if (pLoadLibraryExW) {
        Wh_SetFunctionHook((void*)pLoadLibraryExW, (void*)LoadLibraryExW_Hook,
                           (void**)&LoadLibraryExW_Original);
    }

    return TRUE;
}

void Wh_ModAfterInit() {
    // StartAllBack is usually loaded before the mod; otherwise the
    // LoadLibraryExW hook patches it when it loads.
    HMODULE module = GetModuleHandleW(L"StartAllBackX64.dll");
    if (module && PatchStartAllBack(module)) {
        RedrawTaskbars();
    } else if (!module) {
        Wh_Log(L"StartAllBackX64.dll not loaded yet");
    }
}

void Wh_ModUninit() {
    Wh_Log(L">");
    UnpatchStartAllBack();
    RedrawTaskbars();
}

void Wh_ModSettingsChanged() {
    LoadSettings();
    RedrawTaskbars();
}
