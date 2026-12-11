// ==WindhawkMod==
// @id              taskmgr-nvidia-3d-usage
// @name            Task Manager NVIDIA 3D usage fix
// @description     Caps Task Manager's 3D engine usage on NVIDIA GPUs at the core load the driver reports, fixing near-100% readings at idle with HAGS
// @version         1.2
// @author          Claude
// @include         taskmgr.exe
// @architecture    x86-64
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Task Manager NVIDIA 3D usage fix

With hardware-accelerated GPU scheduling (HAGS), Task Manager's 3D engine
usage counts the time 3D work is assigned to the engine, including time it
sits waiting (for example on ShadowPlay's desktop capture). On NVIDIA GPUs
this can read 80-100% while the GPU's actual core load is a few percent.

This mod caps the 3D engine at the core load NVIDIA's driver reports through
NVML (`nvml.dll`, installed with the driver), optionally weighted by current /
full clock so low-clock idle work doesn't read as high usage. Per-process 3D
usage is scaled
by the same factor, so their relative shares are kept. Other engines (video
encode/decode, copy, ...) and non-NVIDIA GPUs are left alone.

## How it works

It hooks two Task Manager functions, found through Microsoft's public symbols:

- `AdapterUtilization::GpuEngine::GetUtilization`, which every engine graph
  and the overall GPU percentage go through.
- `AdapterUtilization::ProcessEngineInfo::UpdateUtilization`, which computes
  each process's per-engine usage for the Processes and Details tabs.
- `GpuAdapter::GetAggregatedEngineUtilization` and
  `ProcessAdapterInfo::GetAggregatedEngineUtilization`, which pick the busiest
  engine for the overall GPU percentage and each process's GPU column. These
  are reimplemented to skip video encode (and optionally decode) engines.

## Limitations

- NVML's sample window doesn't line up exactly with Task Manager's refresh, so
  values are approximate, especially for short bursts.
- Relies on Task Manager's internal object layout; a Windows update that
  changes it may need a mod update. If the hooks can't be found, the mod
  doesn't load.
- Other tools (Process Explorer, PerfMon) are unaffected.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- excludeVideoEncode: true
  $name: Leave video encode out of overall GPU usage
  $description: >-
    The overall GPU percentage and each process's GPU column ignore the video
    encode engines (e.g. ShadowPlay recording). The Video Encode graph itself
    stays visible
- excludeVideoDecode: false
  $name: Leave video decode out of overall GPU usage
  $description: Same, for the video decode engines (video playback)
- normalizeClock: true
  $name: Measure against full clock speed
  $description: >-
    NVIDIA's core load is the share of time the GPU is busy, so the same work
    reads higher when the GPU runs at a low clock. This weights it by current
    clock / reference clock, so the percentage means "share of what the GPU
    can do at full speed"
- customReferenceMHz: 0
  $name: Reference clock (MHz)
  $description: >-
    The clock that counts as full speed. 0 uses the maximum clock the driver
    reports, which is often above what the card actually reaches; set it to
    your card's real boost clock under load (e.g. 2800) for 100% at full load
- logging: false
  $name: Verbose logging
  $description: Log every correction to the Windhawk log
*/
// ==/WindhawkModSettings==

#include <windhawk_utils.h>

#include <map>
#include <mutex>
#include <set>
#include <string>
#include <tuple>

// Task Manager's internal layouts, from Taskmgr.exe (Windows 11, Oct 2025).
//
// AdapterUtilization::GpuEngine:
//   +0x08 LUID      adapter
//   +0x14 int       engine index (shown as "GPU 0 - <engine>")
//   +0x18 wchar_t*  engine type name, e.g. L"3D"
//   +0x28 UINT64    running time (current, previous at +0x30)
//   +0x38 INT64     timestamp (current, previous at +0x40)
//
// AdapterUtilization::GpuAdapter:
//   +0x08 list node*  std::list<std::shared_ptr<GpuEngine>> sentinel
//
// AdapterUtilization::ProcessAdapterInfo:
//   +0x00 list node*  std::list<std::shared_ptr<ProcessEngineInfo>> sentinel
//
// AdapterUtilization::ProcessEngineInfo:
//   +0x00 GpuEngine*  engine (std::shared_ptr)
//   +0x30 float       utilization (shown)
//   +0x34 float       utilization (latest)
//
// std::list node: +0x00 next, +0x10 element (shared_ptr's object pointer).

constexpr size_t kEngineLuid = 0x08;
constexpr size_t kEngineIndex = 0x14;
constexpr size_t kEngineName = 0x18;
constexpr size_t kEngineRunningTime = 0x28;
constexpr size_t kEngineTimestamp = 0x38;
constexpr size_t kAdapterEngines = 0x08;
constexpr size_t kProcessAdapterEngines = 0x00;
constexpr size_t kProcessEngineUtilization = 0x30;
constexpr size_t kListNodeNext = 0x00;
constexpr size_t kListNodeValue = 0x10;

template <typename T>
T& Field(void* object, size_t offset) {
    return *(T*)((BYTE*)object + offset);
}

// Minimal D3DKMT definitions (see d3dkmthk.h in the WDK), used to find the PCI
// address of an adapter by LUID.

typedef UINT D3DKMT_HANDLE;

constexpr UINT KMTQAITYPE_ADAPTERADDRESS = 6;

struct D3DKMT_ADAPTERADDRESS {
    UINT BusNumber;
    UINT DeviceNumber;
    UINT FunctionNumber;
};

struct D3DKMT_QUERYADAPTERINFO {
    D3DKMT_HANDLE hAdapter;
    UINT Type;
    void* pPrivateDriverData;
    UINT PrivateDriverDataSize;
};

struct D3DKMT_OPENADAPTERFROMLUID {
    LUID AdapterLuid;
    D3DKMT_HANDLE hAdapter;
};

struct D3DKMT_CLOSEADAPTER {
    D3DKMT_HANDLE hAdapter;
};

using NTSTATUS_T = LONG;
using QueryAdapterInfo_t = NTSTATUS_T(WINAPI*)(D3DKMT_QUERYADAPTERINFO*);
using OpenAdapterFromLuid_t =
    NTSTATUS_T(WINAPI*)(D3DKMT_OPENADAPTERFROMLUID*);
using CloseAdapter_t = NTSTATUS_T(WINAPI*)(D3DKMT_CLOSEADAPTER*);

QueryAdapterInfo_t pD3DKMTQueryAdapterInfo;
OpenAdapterFromLuid_t pD3DKMTOpenAdapterFromLuid;
CloseAdapter_t pD3DKMTCloseAdapter;

// Minimal NVML definitions (see nvml.h).

typedef struct nvmlDevice_st* nvmlDevice_t;

constexpr int NVML_SUCCESS = 0;

struct nvmlPciInfo_t {
    char busIdLegacy[16];
    unsigned int domain;
    unsigned int bus;
    unsigned int device;
    unsigned int pciDeviceId;
    unsigned int pciSubSystemId;
    char busId[32];
};

struct nvmlUtilization_t {
    unsigned int gpu;
    unsigned int memory;
};

int (*p_nvmlInit_v2)();
int (*p_nvmlShutdown)();
int (*p_nvmlDeviceGetCount_v2)(unsigned int*);
int (*p_nvmlDeviceGetHandleByIndex_v2)(unsigned int, nvmlDevice_t*);
int (*p_nvmlDeviceGetPciInfo_v3)(nvmlDevice_t, nvmlPciInfo_t*);
int (*p_nvmlDeviceGetUtilizationRates)(nvmlDevice_t, nvmlUtilization_t*);
int (*p_nvmlDeviceGetClockInfo)(nvmlDevice_t, int, unsigned int*);
int (*p_nvmlDeviceGetMaxClockInfo)(nvmlDevice_t, int, unsigned int*);
bool g_nvmlReady;

constexpr int NVML_CLOCK_GRAPHICS = 0;

struct {
    bool excludeVideoEncode;
    bool excludeVideoDecode;
    bool normalizeClock;
    int customReferenceMHz;
    bool logging;
} g_settings;

// How long an NVML core load reading is reused.
constexpr ULONGLONG kCoreLoadCacheMs = 250;
// Interval of the always-on status line.
constexpr ULONGLONG kStatusMs = 10 * 1000;

using LuidKey = std::tuple<DWORD, LONG>;

struct Adapter {
    D3DKMT_HANDLE handle;
    nvmlDevice_t nvml;  // nullptr for non-NVIDIA adapters.
    unsigned int coreLoad;  // As reported by NVML.
    unsigned int clockMHz;
    unsigned int referenceMHz;
    float effectiveLoad;  // After clock normalization.
    ULONGLONG coreLoadTick;
    float last3d;
    float lastCapped;
};

std::mutex g_mutex;
std::map<LuidKey, Adapter> g_adapters;
std::set<std::wstring> g_loggedEngineNames;
ULONGLONG g_lastStatus;

// Finds the NVML device on the same PCI bus/device as the adapter.
nvmlDevice_t FindNvmlDevice(D3DKMT_HANDLE handle, LUID luid) {
    if (!g_nvmlReady || !handle) {
        return nullptr;
    }

    D3DKMT_ADAPTERADDRESS address{};
    D3DKMT_QUERYADAPTERINFO info{};
    info.hAdapter = handle;
    info.Type = KMTQAITYPE_ADAPTERADDRESS;
    info.pPrivateDriverData = &address;
    info.PrivateDriverDataSize = sizeof(address);

    nvmlDevice_t result = nullptr;
    unsigned int count = 0;
    if (pD3DKMTQueryAdapterInfo(&info) >= 0 &&
        p_nvmlDeviceGetCount_v2(&count) == NVML_SUCCESS) {
        for (unsigned int i = 0; i < count && !result; i++) {
            nvmlDevice_t device;
            nvmlPciInfo_t pci{};
            if (p_nvmlDeviceGetHandleByIndex_v2(i, &device) == NVML_SUCCESS &&
                p_nvmlDeviceGetPciInfo_v3(device, &pci) == NVML_SUCCESS &&
                pci.bus == address.BusNumber &&
                pci.device == address.DeviceNumber) {
                result = device;
            }
        }
    }

    Wh_Log(L"luid %08X:%08X (bus %u, device %u): %s", luid.HighPart,
           luid.LowPart, address.BusNumber, address.DeviceNumber,
           result ? L"NVIDIA, correcting 3D usage" : L"not NVIDIA, unchanged");
    return result;
}

// Must be called with g_mutex held.
Adapter& GetAdapter(LUID luid) {
    LuidKey key{luid.LowPart, luid.HighPart};
    auto it = g_adapters.find(key);
    if (it != g_adapters.end()) {
        return it->second;
    }

    Adapter adapter{};
    D3DKMT_OPENADAPTERFROMLUID open{};
    open.AdapterLuid = luid;
    if (pD3DKMTOpenAdapterFromLuid(&open) >= 0) {
        adapter.handle = open.hAdapter;
    } else {
        Wh_Log(L"OpenAdapterFromLuid failed for %08X:%08X", luid.HighPart,
               luid.LowPart);
    }
    adapter.nvml = FindNvmlDevice(adapter.handle, luid);

    return g_adapters[key] = adapter;
}

// Returns the core load in percent, or -1 if NVML can't provide it. NVML's
// load is the share of time the GPU was busy, so the same work reads higher
// at a low clock; with clock normalization it's weighted by current/reference
// clock, giving the share of full-clock capacity instead. Must be called with
// g_mutex held.
float GetCoreLoad(Adapter& adapter, ULONGLONG now) {
    if (now - adapter.coreLoadTick >= kCoreLoadCacheMs) {
        nvmlUtilization_t utilization{};
        if (p_nvmlDeviceGetUtilizationRates(adapter.nvml, &utilization) !=
            NVML_SUCCESS) {
            return -1;
        }
        adapter.coreLoad = utilization.gpu;
        adapter.effectiveLoad = (float)utilization.gpu;
        adapter.coreLoadTick = now;

        unsigned int clockMHz = 0;
        unsigned int maxMHz = 0;
        if (g_settings.normalizeClock &&
            p_nvmlDeviceGetClockInfo(adapter.nvml, NVML_CLOCK_GRAPHICS,
                                     &clockMHz) == NVML_SUCCESS &&
            p_nvmlDeviceGetMaxClockInfo(adapter.nvml, NVML_CLOCK_GRAPHICS,
                                        &maxMHz) == NVML_SUCCESS) {
            unsigned int referenceMHz =
                g_settings.customReferenceMHz > 0
                    ? (unsigned int)g_settings.customReferenceMHz
                    : maxMHz;
            if (clockMHz && referenceMHz) {
                float clockFactor = (float)clockMHz / (float)referenceMHz;
                if (clockFactor > 1.0f) {
                    clockFactor = 1.0f;
                }
                adapter.effectiveLoad *= clockFactor;
            }
            adapter.clockMHz = clockMHz;
            adapter.referenceMHz = referenceMHz;
        }
    }
    return adapter.effectiveLoad;
}

// Returns the engine's adapter if it's the 3D engine of an NVIDIA GPU. Must be
// called with g_mutex held.
Adapter* GetNvidia3dAdapter(void* engine) {
    PCWSTR name = Field<PCWSTR>(engine, kEngineName);
    if (!name) {
        return nullptr;
    }

    if (g_loggedEngineNames.insert(name).second) {
        Wh_Log(L"engine type seen: %s", name);
    }

    if (wcscmp(name, L"3D") != 0) {
        return nullptr;
    }

    Adapter& adapter = GetAdapter(Field<LUID>(engine, kEngineLuid));
    return adapter.nvml ? &adapter : nullptr;
}

// Same calculation as GpuEngine::GetUtilization, without its side effect of
// updating a shared cached value.
float EngineUtilization(void* engine) {
    auto* runningTime = &Field<UINT64>(engine, kEngineRunningTime);
    auto* timestamp = &Field<INT64>(engine, kEngineTimestamp);
    if (runningTime[0] < runningTime[1] || timestamp[0] <= timestamp[1]) {
        return 0;
    }
    return (float)(runningTime[0] - runningTime[1]) /
           (float)(timestamp[0] - timestamp[1]) * 100.0f;
}

// Must be called with g_mutex held.
void LogStatus(ULONGLONG now) {
    if (now - g_lastStatus < kStatusMs) {
        return;
    }
    g_lastStatus = now;

    for (auto& [key, adapter] : g_adapters) {
        if (adapter.nvml) {
            Wh_Log(L"status: luid %08X:%08X core load %u%% at %u/%u MHz -> "
                   L"%.1f%%, 3D engine %.1f%% -> %.1f%%",
                   std::get<1>(key), std::get<0>(key), adapter.coreLoad,
                   adapter.clockMHz, adapter.referenceMHz,
                   adapter.effectiveLoad, adapter.last3d, adapter.lastCapped);
        }
    }
}

using GpuEngine_GetUtilization_t = float(WINAPI*)(void* pThis);
GpuEngine_GetUtilization_t GpuEngine_GetUtilization_Original;

float WINAPI GpuEngine_GetUtilization_Hook(void* pThis) {
    float utilization = GpuEngine_GetUtilization_Original(pThis);

    std::lock_guard<std::mutex> lock(g_mutex);

    Adapter* adapter = GetNvidia3dAdapter(pThis);
    if (!adapter) {
        return utilization;
    }

    ULONGLONG now = GetTickCount64();
    float coreLoad = GetCoreLoad(*adapter, now);
    float capped =
        coreLoad >= 0 && utilization > coreLoad ? coreLoad : utilization;

    adapter->last3d = utilization;
    adapter->lastCapped = capped;

    if (g_settings.logging) {
        Wh_Log(L"3D engine %.1f%%, core load %.1f%% -> %.1f%%", utilization,
               coreLoad, capped);
    }

    LogStatus(now);
    return capped;
}

using ProcessEngineInfo_UpdateUtilization_t = void(WINAPI*)(void* pThis);
ProcessEngineInfo_UpdateUtilization_t
    ProcessEngineInfo_UpdateUtilization_Original;

void WINAPI ProcessEngineInfo_UpdateUtilization_Hook(void* pThis) {
    ProcessEngineInfo_UpdateUtilization_Original(pThis);

    void* engine = Field<void*>(pThis, 0);
    if (!engine) {
        return;
    }

    std::lock_guard<std::mutex> lock(g_mutex);

    Adapter* adapter = GetNvidia3dAdapter(engine);
    if (!adapter) {
        return;
    }

    // Scale every process by how much the engine as a whole is capped.
    float engineUtilization = EngineUtilization(engine);
    float coreLoad = GetCoreLoad(*adapter, GetTickCount64());
    if (coreLoad < 0 || engineUtilization <= coreLoad) {
        return;
    }

    float factor = coreLoad / engineUtilization;
    float* utilization = &Field<float>(pThis, kProcessEngineUtilization);
    utilization[0] *= factor;
    utilization[1] *= factor;
}

// Engine type names vary in spacing ("Video Encode", "VideoEncode") and may
// carry a suffix for multiple engines, so compare a normalized prefix.
bool IsExcludedEngine(void* engine) {
    PCWSTR name = Field<PCWSTR>(engine, kEngineName);
    if (!name) {
        return false;
    }

    std::wstring normalized;
    for (PCWSTR p = name; *p; p++) {
        if (*p != L' ' && *p != L'_') {
            normalized += towlower(*p);
        }
    }

    return (g_settings.excludeVideoEncode &&
            normalized.starts_with(L"videoencode")) ||
           (g_settings.excludeVideoDecode &&
            normalized.starts_with(L"videodecode"));
}

// Calls fn(element) for each element of a std::list<std::shared_ptr<T>>.
template <typename Fn>
void ForEachListElement(void* sentinel, Fn fn) {
    if (!sentinel) {
        return;
    }
    for (void* node = Field<void*>(sentinel, kListNodeNext); node != sentinel;
         node = Field<void*>(node, kListNodeNext)) {
        if (void* element = Field<void*>(node, kListNodeValue)) {
            fn(element);
        }
    }
}

// The overall GPU percentage of an adapter: the busiest engine. Reimplemented
// to skip excluded engines.
using GpuAdapter_GetAggregatedEngineUtilization_t =
    float(WINAPI*)(void* pThis);
GpuAdapter_GetAggregatedEngineUtilization_t
    GpuAdapter_GetAggregatedEngineUtilization_Original;

float WINAPI GpuAdapter_GetAggregatedEngineUtilization_Hook(void* pThis) {
    if (!g_settings.excludeVideoEncode && !g_settings.excludeVideoDecode) {
        return GpuAdapter_GetAggregatedEngineUtilization_Original(pThis);
    }

    float max = 0;
    ForEachListElement(Field<void*>(pThis, kAdapterEngines), [&](void* engine) {
        if (!IsExcludedEngine(engine)) {
            // Through the hook, so the 3D cap applies.
            float utilization = GpuEngine_GetUtilization_Hook(engine);
            if (utilization > max) {
                max = utilization;
            }
        }
    });
    return max;
}

// A process's GPU percentage and which engine it comes from. Reimplemented to
// skip excluded engines.
using ProcessAdapterInfo_GetAggregatedEngineUtilization_t =
    float(WINAPI*)(void* pThis, int* engineIndex);
ProcessAdapterInfo_GetAggregatedEngineUtilization_t
    ProcessAdapterInfo_GetAggregatedEngineUtilization_Original;

float WINAPI
ProcessAdapterInfo_GetAggregatedEngineUtilization_Hook(void* pThis,
                                                       int* engineIndex) {
    if (!g_settings.excludeVideoEncode && !g_settings.excludeVideoDecode) {
        return ProcessAdapterInfo_GetAggregatedEngineUtilization_Original(
            pThis, engineIndex);
    }

    float max = 0;
    int maxIndex = 0;
    ForEachListElement(
        Field<void*>(pThis, kProcessAdapterEngines), [&](void* info) {
            void* engine = Field<void*>(info, 0);
            if (!engine || IsExcludedEngine(engine)) {
                return;
            }
            float utilization = Field<float>(info, kProcessEngineUtilization);
            if (utilization > max) {
                max = utilization;
                maxIndex = Field<int>(engine, kEngineIndex);
            }
        });

    if (engineIndex) {
        *engineIndex = maxIndex;
    }
    return max;
}

// Without NVML (no NVIDIA driver) the mod does nothing.
bool InitNvml() {
    HMODULE nvml =
        LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!nvml) {
        // Older drivers install it here instead of System32.
        nvml = LoadLibraryW(
            L"C:\\Program Files\\NVIDIA Corporation\\NVSMI\\nvml.dll");
    }
    if (!nvml) {
        Wh_Log(L"nvml.dll not found");
        return false;
    }

    struct {
        PCSTR name;
        void** proc;
    } procs[] = {
        {"nvmlInit_v2", (void**)&p_nvmlInit_v2},
        {"nvmlShutdown", (void**)&p_nvmlShutdown},
        {"nvmlDeviceGetCount_v2", (void**)&p_nvmlDeviceGetCount_v2},
        {"nvmlDeviceGetHandleByIndex_v2",
         (void**)&p_nvmlDeviceGetHandleByIndex_v2},
        {"nvmlDeviceGetPciInfo_v3", (void**)&p_nvmlDeviceGetPciInfo_v3},
        {"nvmlDeviceGetUtilizationRates",
         (void**)&p_nvmlDeviceGetUtilizationRates},
        {"nvmlDeviceGetClockInfo", (void**)&p_nvmlDeviceGetClockInfo},
        {"nvmlDeviceGetMaxClockInfo", (void**)&p_nvmlDeviceGetMaxClockInfo},
    };

    for (auto& proc : procs) {
        *proc.proc = (void*)GetProcAddress(nvml, proc.name);
        if (!*proc.proc) {
            Wh_Log(L"nvml.dll is missing %S", proc.name);
            return false;
        }
    }

    int result = p_nvmlInit_v2();
    if (result != NVML_SUCCESS) {
        Wh_Log(L"nvmlInit_v2 failed: %d", result);
        return false;
    }

    g_nvmlReady = true;
    Wh_Log(L"NVML initialized");
    return true;
}

void LoadSettings() {
    g_settings.excludeVideoEncode = Wh_GetIntSetting(L"excludeVideoEncode");
    g_settings.excludeVideoDecode = Wh_GetIntSetting(L"excludeVideoDecode");
    g_settings.normalizeClock = Wh_GetIntSetting(L"normalizeClock");
    g_settings.customReferenceMHz = Wh_GetIntSetting(L"customReferenceMHz");
    g_settings.logging = Wh_GetIntSetting(L"logging");
}

BOOL Wh_ModInit() {
    Wh_Log(L">");

    LoadSettings();

    HMODULE gdi32 = LoadLibraryW(L"gdi32.dll");
    if (!gdi32) {
        Wh_Log(L"gdi32.dll not found");
        return FALSE;
    }

    pD3DKMTQueryAdapterInfo = (QueryAdapterInfo_t)GetProcAddress(
        gdi32, "D3DKMTQueryAdapterInfo");
    pD3DKMTOpenAdapterFromLuid = (OpenAdapterFromLuid_t)GetProcAddress(
        gdi32, "D3DKMTOpenAdapterFromLuid");
    pD3DKMTCloseAdapter =
        (CloseAdapter_t)GetProcAddress(gdi32, "D3DKMTCloseAdapter");
    if (!pD3DKMTQueryAdapterInfo || !pD3DKMTOpenAdapterFromLuid ||
        !pD3DKMTCloseAdapter) {
        Wh_Log(L"D3DKMT exports not found");
        return FALSE;
    }

    if (!InitNvml()) {
        return FALSE;
    }

    WindhawkUtils::SYMBOL_HOOK hooks[] = {
        {
            {L"public: float __cdecl "
             L"AdapterUtilization::GpuEngine::GetUtilization(void)"},
            (void**)&GpuEngine_GetUtilization_Original,
            (void*)GpuEngine_GetUtilization_Hook,
        },
        {
            {L"public: void __cdecl "
             L"AdapterUtilization::ProcessEngineInfo::UpdateUtilization(void)"},
            (void**)&ProcessEngineInfo_UpdateUtilization_Original,
            (void*)ProcessEngineInfo_UpdateUtilization_Hook,
        },
        {
            {L"public: float __cdecl "
             L"AdapterUtilization::GpuAdapter::"
             L"GetAggregatedEngineUtilization(void)"},
            (void**)&GpuAdapter_GetAggregatedEngineUtilization_Original,
            (void*)GpuAdapter_GetAggregatedEngineUtilization_Hook,
        },
        {
            {L"public: float __cdecl "
             L"AdapterUtilization::ProcessAdapterInfo::"
             L"GetAggregatedEngineUtilization(int *)"},
            (void**)&ProcessAdapterInfo_GetAggregatedEngineUtilization_Original,
            (void*)ProcessAdapterInfo_GetAggregatedEngineUtilization_Hook,
        },
    };

    if (!WindhawkUtils::HookSymbols(GetModuleHandleW(nullptr), hooks,
                                    ARRAYSIZE(hooks))) {
        Wh_Log(L"failed to hook Task Manager symbols");
        return FALSE;
    }

    Wh_Log(L"Task Manager hooks installed");
    return TRUE;
}

void Wh_ModUninit() {
    Wh_Log(L">");

    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& [key, adapter] : g_adapters) {
        if (adapter.handle) {
            D3DKMT_CLOSEADAPTER close{adapter.handle};
            pD3DKMTCloseAdapter(&close);
        }
    }
    g_adapters.clear();

    if (g_nvmlReady) {
        g_nvmlReady = false;
        p_nvmlShutdown();
    }
}

void Wh_ModSettingsChanged() {
    Wh_Log(L">");

    std::lock_guard<std::mutex> lock(g_mutex);
    LoadSettings();
    for (auto& [key, adapter] : g_adapters) {
        adapter.coreLoadTick = 0;  // Recompute with the new settings.
    }
}
