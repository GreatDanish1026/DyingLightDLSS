// NVIDIA Reflex low latency on the game's Direct3D 11 device, through the driver's NVAPI
// (nvapi64.dll, functions looked up by id with nvapi_QueryInterface; no NVAPI SDK needed).
//
// The add-on has no hook in the game's simulation, so the frame is marked from the render side:
// Reflex's wait (NvAPI_D3D_Sleep) right after each present, simulation start after it, simulation
// end / render submit start at the frame's first draw, render submit end / present start at the
// present, present end after it. With low latency on, the driver holds the render thread at the
// wait so the CPU doesn't run ahead of the GPU (no queued frames), and Boost keeps the GPU clocks up.
// Every 300 frames the driver's own report (NvAPI_D3D_GetLatency) is averaged into the log.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <unknwn.h>

#include "common.hpp"
#include "version.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>

namespace rd {
namespace {

// Function ids (nvapi_interface.h).
constexpr uint32_t kIdInitialize = 0x0150E828;
constexpr uint32_t kIdSetSleepMode = 0xAC1CA9E0;  // nvapi_interface.h (NVIDIA/nvapi)
constexpr uint32_t kIdSleep = 0x852CD1D2;
constexpr uint32_t kIdSetLatencyMarker = 0xD9984C05;
constexpr uint32_t kIdGetLatency = 0x1A587F9C;

using NvStatus = int;  // 0 = NVAPI_OK
using InitFn = NvStatus(__cdecl*)();
using DeviceFn = NvStatus(__cdecl*)(IUnknown*);
using DeviceParamsFn = NvStatus(__cdecl*)(IUnknown*, void*);

constexpr uint32_t Version(size_t size, uint32_t v) { return static_cast<uint32_t>(size) | (v << 16); }

struct SleepModeParams {  // NV_SET_SLEEP_MODE_PARAMS_V1
    uint32_t version;
    uint8_t lowLatencyMode;
    uint8_t lowLatencyBoost;
    uint32_t minimumIntervalUs;
    uint8_t useMarkersToOptimize;
    uint8_t reserved[31];
};
static_assert(sizeof(SleepModeParams) == 44, "NV_SET_SLEEP_MODE_PARAMS_V1");

// Layouts from NVIDIA/nvapi nvapi.h (pack 8). The size is part of the version: a wrong size and the
// driver refuses the call (1.1.0 testing: markers at 80 bytes left the latency report empty).
struct MarkerParams {  // NV_LATENCY_MARKER_PARAMS_V1
    uint32_t version;
    uint64_t frameId;
    uint32_t marker;
    uint64_t reserved0;
    uint8_t reserved[56];
};
static_assert(sizeof(MarkerParams) == 88, "NV_LATENCY_MARKER_PARAMS_V1");

enum Marker : uint32_t {
    kSimStart = 0,
    kSimEnd = 1,
    kSubmitStart = 2,
    kSubmitEnd = 3,
    kPresentStart = 4,
    kPresentEnd = 5,
};

struct FrameReport {  // NV_LATENCY_RESULT_PARAMS_V1::FrameReport
    uint64_t frameId, inputSample, simStart, simEnd, submitStart, submitEnd, presentStart, presentEnd, driverStart,
        driverEnd, osQueueStart, osQueueEnd, gpuStart, gpuEnd;
    uint32_t gpuActiveUs, gpuFrameUs;
    uint8_t reserved[120];
};
struct LatencyParams {  // NV_LATENCY_RESULT_PARAMS_V1
    uint32_t version;
    FrameReport frames[64];
    uint8_t reserved[32];
};
static_assert(sizeof(FrameReport) == 240 && sizeof(LatencyParams) == 15400, "NV_LATENCY_RESULT_PARAMS_V1");

struct Api {
    bool tried = false, ok = false;
    DeviceParamsFn setSleepMode = nullptr, setMarker = nullptr, getLatency = nullptr;
    DeviceFn sleep = nullptr;
} g_api;

int g_mode = 1;         // 0 off, 1 on (default), 2 on + boost (ini Reflex)
int g_appliedMode = -1; // what the driver was last told
IUnknown* g_appliedDevice = nullptr;
uint64_t g_frame = 1;
bool g_submitMarked = false;
std::atomic<IUnknown*> g_device{nullptr};  // the presenting device, for the first-draw marker
std::string g_status = "not started";
uint64_t g_reportFrames = 0;

bool LoadApi() {
    if (g_api.tried) return g_api.ok;
    g_api.tried = true;
    HMODULE nv = LoadLibraryW(L"nvapi64.dll");
    auto qi = nv ? reinterpret_cast<void*(__cdecl*)(uint32_t)>(GetProcAddress(nv, "nvapi_QueryInterface")) : nullptr;
    if (!qi) {
        g_status = "NVAPI not found (not an NVIDIA driver)";
        Log("Reflex: %s", g_status.c_str());
        return false;
    }
    auto init = reinterpret_cast<InitFn>(qi(kIdInitialize));
    g_api.setSleepMode = reinterpret_cast<DeviceParamsFn>(qi(kIdSetSleepMode));
    g_api.sleep = reinterpret_cast<DeviceFn>(qi(kIdSleep));
    g_api.setMarker = reinterpret_cast<DeviceParamsFn>(qi(kIdSetLatencyMarker));
    g_api.getLatency = reinterpret_cast<DeviceParamsFn>(qi(kIdGetLatency));
    const int initResult = init ? init() : -1;
    if (initResult != 0 || !g_api.setSleepMode || !g_api.sleep || !g_api.setMarker) {
        g_status = "NVAPI has no Reflex functions";
        Log("Reflex: %s (initialize %s %d, set sleep mode %s, sleep %s, latency marker %s, get latency %s)",
            g_status.c_str(), init ? "found" : "missing", initResult, g_api.setSleepMode ? "found" : "missing",
            g_api.sleep ? "found" : "missing", g_api.setMarker ? "found" : "missing",
            g_api.getLatency ? "found" : "missing");
        return false;
    }
    g_api.ok = true;
    return true;
}

void Mark(IUnknown* dev, uint32_t marker) {
    MarkerParams p = {};
    p.version = Version(sizeof(p), 1);
    p.frameId = g_frame;
    p.marker = marker;
    const NvStatus r = g_api.setMarker(dev, &p);
    static int logged = 0;
    if (r != 0 && logged < 3 && ++logged) Log("Reflex: NvAPI_D3D_SetLatencyMarker(%u) failed: %d", marker, r);
}

void Apply(IUnknown* dev) {
    if (g_appliedMode == g_mode && g_appliedDevice == dev) return;
    SleepModeParams p = {};
    p.version = Version(sizeof(p), 1);
    p.lowLatencyMode = g_mode > 0;
    p.lowLatencyBoost = g_mode == 2;
    const NvStatus r = g_api.setSleepMode(dev, &p);
    g_appliedMode = g_mode, g_appliedDevice = dev;
    static const char* kNames[] = {"off", "on", "on + boost"};
    if (r == 0) {
        g_status = kNames[g_mode];
        Log("Reflex: low latency %s", kNames[g_mode]);
    } else {
        g_status = "the driver refused the mode (NVAPI " + std::to_string(r) + ")";
        Log("Reflex: NvAPI_D3D_SetSleepMode failed: %d", r);
    }
}

double Ms(uint64_t from, uint64_t to) { return to > from ? (to - from) / 1000.0 : 0.0; }

void Report(IUnknown* dev) {
    // The driver's report stays empty while low latency is off (seen 2026-12-04): only read it while on.
    if (!g_api.getLatency || g_mode == 0 || ++g_reportFrames % 300) return;
    static LatencyParams p;
    std::memset(&p, 0, sizeof(p));
    p.version = Version(sizeof(p), 1);
    const NvStatus r = g_api.getLatency(dev, &p);
    static int diag = 0;
    if (diag < 2) {  // the first two reports in full, to see what the driver fills in
        ++diag;
        const FrameReport& f = p.frames[63];
        Log("Reflex latency report: NVAPI %d; newest frame %llu: input %llu sim %llu-%llu submit %llu-%llu present %llu-%llu "
            "driver %llu-%llu queue %llu-%llu gpu %llu-%llu, active %u us, frame %u us",
            r, f.frameId, f.inputSample, f.simStart, f.simEnd, f.submitStart, f.submitEnd, f.presentStart, f.presentEnd,
            f.driverStart, f.driverEnd, f.osQueueStart, f.osQueueEnd, f.gpuStart, f.gpuEnd, f.gpuActiveUs, f.gpuFrameUs);
    }
    if (r != 0) return;
    double total = 0, queue = 0, gpu = 0;
    int n = 0;
    for (const FrameReport& f : p.frames) {
        if (!f.frameId || !f.simStart || !f.gpuEnd || f.gpuEnd < f.simStart) continue;
        total += Ms(f.simStart, f.gpuEnd);       // frame start to the GPU finishing it
        queue += Ms(f.presentEnd, f.gpuStart);  // waiting after the present before the GPU starts it
        gpu += f.gpuActiveUs / 1000.0;
        ++n;
    }
    static int empty = 0;
    if (n)
        Log("Reflex %s: frame start -> GPU done %.2f ms, present -> GPU start %.2f ms, GPU busy %.2f ms (%d frames)",
            g_status.c_str(), total / n, queue / n, gpu / n, n);
    else if (empty < 3 && ++empty)
        Log("Reflex %s: the driver's latency report has no complete frames", g_status.c_str());
}

}  // namespace

void ReflexInit() {
    reshade::get_config_value(nullptr, RD_PRODUCT, "Reflex", g_mode);
    if (g_mode < 0 || g_mode > 2) g_mode = 1;
}

// The present (before): the frame's render submission ends.
void ReflexPresent(void* native) {
    IUnknown* const dev = static_cast<IUnknown*>(native);
    if (!dev || !LoadApi()) return;
    g_device = dev;
    Apply(dev);
    if (!g_submitMarked) Mark(dev, kSubmitStart);
    Mark(dev, kSubmitEnd);
    Mark(dev, kPresentStart);
}

// After the present: Reflex's wait, then the next frame starts.
void ReflexAfterPresent(void* native) {
    IUnknown* const dev = static_cast<IUnknown*>(native);
    if (!dev || !g_api.ok) return;
    Mark(dev, kPresentEnd);
    Report(dev);
    ++g_frame;
    if (g_mode > 0) g_api.sleep(dev);
    Mark(dev, kSimStart);
    g_submitMarked = false;
}

// The frame's first draw on the immediate context: rendering starts.
void ReflexFirstDraw() {
    if (g_submitMarked || !g_api.ok) return;
    IUnknown* const dev = g_device.load();
    if (!dev) return;
    g_submitMarked = true;
    Mark(dev, kSimEnd);
    Mark(dev, kSubmitStart);
}

void ReflexOverlay() {
    ImGui::SeparatorText("Latency");
    static const char* kModes[] = {"Off", "On", "On + Boost"};
    if (ImGui::Combo("NVIDIA Reflex", &g_mode, kModes, 3)) {
        reshade::set_config_value(nullptr, RD_PRODUCT, "Reflex", g_mode);
        Log("settings: Reflex %s", kModes[g_mode]);
    }
    ImGui::SetItemTooltip("Lower input lag: the CPU waits so frames don't queue up in front of the GPU.\n"
                          "Boost also keeps the GPU clocks up. Use this or the NVIDIA Control Panel's\n"
                          "Low Latency Mode, not both.");
    if (!g_api.ok && g_api.tried) ImGui::TextDisabled("Not available: %s", g_status.c_str());
}

}  // namespace rd
