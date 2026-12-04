// DLSS (DLAA) in place of Dying Light's temporal SMAA (SMAA T2x). docs/FINDINGS.md has the passes.
//
// The game's chain at the end of the frame (immediate context, output size):
//   psdfdd12d2 compose -> colour C (rgba16f with RenoDX, the pre-AA image)
//   ps551570b8 SMAA edges (depth-stencil = the scene's d32s8 depth)
//   pscc65fd3f SMAA weights (b2 = view constants: the projection, with this frame's jitter)
//   ps2a903a9e SMAA blend (reads the G-buffer's rg16f velocity)
//   ps417d6be2 T2x resolve: velocity, blended image, history -> C
// At the resolve draw DLSS runs on C (untouched by the passes before: they only read it), the depth
// (copied to r32f by depth.hlsl) and the game's velocity (UV units, current - previous, so the
// motion scale is -width, -height), into an output texture that is then copied into C; the
// resolve draw is skipped. The SMAA passes still run (their results are simply not used).
//
// Jitter: SMAA T2x alternates two quarter-pixel offsets from a table in engine_x64_rwdi.dll
// (engine+0xa14c90, .data), entry [frame & 1]. Once per engine frame the add-on writes the next
// Halton offset into the entry the next frame will use (see WriteTable). DLSS gets the jitter the
// frame really used, read from the projection in b2 (+488 = P[0][2], +504 = P[1][2]) at the weights
// pass: the scene moves by (-P02 * w / 2, +P12 * h / 2) pixels (right-handed projection, w = -z).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <d3d11_1.h>

#include "common.hpp"
#include "bridge.hpp"
#include "dlss.hpp"
#include "version.h"

#include "copy_cs.h"
#include "depth_cs.h"
#include "effmask_cs.h"  // kEffMaskCs: effmask.hlsl (effect mask from the colour before the effects)
#include "effview_cs.h"  // kEffViewCs: effview.hlsl (the mask in red, testing)
#include "rcas_cs.h"     // kRcasCs: rcas.hlsl (sharpening after DLSS)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <tuple>
#include <mutex>
#include <string>
#include <unordered_map>

namespace rd {
namespace {

using namespace reshade::api;

constexpr uint32_t kEdgePs = 0x551570b8;
constexpr uint32_t kWeightsPs = 0xcc65fd3f;
constexpr uint32_t kResolvePs = 0x417d6be2;
constexpr uint32_t kComposePs = 0xdfdd12d2;  // t0 = the scene colour after the effects

// ---------------------------------------------------------------- settings (ReShade.ini [DyingLightDLSS])

struct Settings {
    bool enabled = true;
    int model = dlss::kPresetAuto;  // -1 Automatic, 10 J, 11 K, 12 L, 13 M
    bool jitter = true;             // Halton jitter instead of SMAA's two offsets
    bool flipX = false, flipY = false;
    bool mvJittered = false;  // the game's velocity includes the jitter
    int colorHdr = -1;        // -1 automatic (float colour = HDR), 0 tonemapped, 1 HDR
    bool textureDetail = true;  // mip bias log2(render scale) when upscaling
    int upscaler = 0;           // 0 Automatic (DLSS where it runs, else FSR), 1 DLSS, 2 FSR
    float fsrSharpness = 0.0f;  // FSR's own sharpening (RCAS), 0..1
    bool gameExposure = false;   // DLSS gets exposure 1.0 (the game's compose pass already exposed the image)
    float dlssSharpness = 0.0f;  // the add-on's RCAS after DLSS, 0..1 (DLSS no longer sharpens)
    bool effectMask = true;     // DLSS/FSR get the add-on's effect mask (particles, transparent effects)
} g_cfg;

void LoadSettings() {
    reshade::get_config_value(nullptr, RD_PRODUCT, "Enabled", g_cfg.enabled);
    reshade::get_config_value(nullptr, RD_PRODUCT, "DlssModel", g_cfg.model);
    reshade::get_config_value(nullptr, RD_PRODUCT, "Jitter", g_cfg.jitter);
    reshade::get_config_value(nullptr, RD_PRODUCT, "FlipJitterX", g_cfg.flipX);
    reshade::get_config_value(nullptr, RD_PRODUCT, "FlipJitterY", g_cfg.flipY);
    reshade::get_config_value(nullptr, RD_PRODUCT, "MotionJittered", g_cfg.mvJittered);
    reshade::get_config_value(nullptr, RD_PRODUCT, "ColorHdr", g_cfg.colorHdr);
    reshade::get_config_value(nullptr, RD_PRODUCT, "TextureDetail", g_cfg.textureDetail);
    reshade::get_config_value(nullptr, RD_PRODUCT, "Upscaler", g_cfg.upscaler);
    reshade::get_config_value(nullptr, RD_PRODUCT, "FsrSharpness", g_cfg.fsrSharpness);
    reshade::get_config_value(nullptr, RD_PRODUCT, "EffectMask", g_cfg.effectMask);
    reshade::get_config_value(nullptr, RD_PRODUCT, "DlssSharpness", g_cfg.dlssSharpness);
    reshade::get_config_value(nullptr, RD_PRODUCT, "GameExposure", g_cfg.gameExposure);
    if (!(g_cfg.dlssSharpness >= 0.0f && g_cfg.dlssSharpness <= 1.0f)) g_cfg.dlssSharpness = 0.0f;
    if (g_cfg.upscaler < 0 || g_cfg.upscaler > 2) g_cfg.upscaler = 0;
    if (!(g_cfg.fsrSharpness >= 0.0f && g_cfg.fsrSharpness <= 1.0f)) g_cfg.fsrSharpness = 0.0f;
    if (g_cfg.model != dlss::kPresetAuto && (g_cfg.model < 10 || g_cfg.model > 13)) g_cfg.model = dlss::kPresetAuto;
    if (g_cfg.colorHdr < -1 || g_cfg.colorHdr > 1) g_cfg.colorHdr = -1;
}

void SaveSettings() {
    reshade::set_config_value(nullptr, RD_PRODUCT, "Enabled", g_cfg.enabled);
    reshade::set_config_value(nullptr, RD_PRODUCT, "DlssModel", g_cfg.model);
    reshade::set_config_value(nullptr, RD_PRODUCT, "Jitter", g_cfg.jitter);
    reshade::set_config_value(nullptr, RD_PRODUCT, "FlipJitterX", g_cfg.flipX);
    reshade::set_config_value(nullptr, RD_PRODUCT, "FlipJitterY", g_cfg.flipY);
    reshade::set_config_value(nullptr, RD_PRODUCT, "MotionJittered", g_cfg.mvJittered);
    reshade::set_config_value(nullptr, RD_PRODUCT, "ColorHdr", g_cfg.colorHdr);
    reshade::set_config_value(nullptr, RD_PRODUCT, "TextureDetail", g_cfg.textureDetail);
    reshade::set_config_value(nullptr, RD_PRODUCT, "Upscaler", g_cfg.upscaler);
    reshade::set_config_value(nullptr, RD_PRODUCT, "FsrSharpness", g_cfg.fsrSharpness);
    reshade::set_config_value(nullptr, RD_PRODUCT, "EffectMask", g_cfg.effectMask);
    reshade::set_config_value(nullptr, RD_PRODUCT, "DlssSharpness", g_cfg.dlssSharpness);
    reshade::set_config_value(nullptr, RD_PRODUCT, "GameExposure", g_cfg.gameExposure);
}

// ---------------------------------------------------------------- engine jitter table

constexpr uint32_t kEngineStamp = 1783270525;  // engine_x64_rwdi.dll, Steam build 24076292
constexpr uintptr_t kRvaJitterTable = 0xa14c90;
const float kGameTable[4] = {0.25f, -0.25f, -0.25f, 0.25f};

float* g_table = nullptr;  // null: unknown build, the game's jitter stays
uintptr_t g_jitterEngineBase = 0;
void HookCameraUpdate(uintptr_t base);
std::string g_tableStatus = "not checked";

void FindJitterTable() {
    HMODULE m = GetModuleHandleW(L"engine_x64_rwdi.dll");
    if (!m) {
        g_tableStatus = "engine_x64_rwdi.dll not loaded";
        return;
    }
    const auto base = reinterpret_cast<uintptr_t>(m);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kEngineStamp) {
        g_tableStatus = "unknown game build: the game's own jitter is used";
        Log("engine time stamp %u (expected %u): jitter table not used", nt->FileHeader.TimeDateStamp, kEngineStamp);
        return;
    }
    auto* t = reinterpret_cast<float*>(base + kRvaJitterTable);
    if (memcmp(t, kGameTable, sizeof(kGameTable)) != 0) {
        g_tableStatus = "jitter table has unexpected values: the game's own jitter is used";
        Log("jitter table: %g %g %g %g (unexpected), not used", t[0], t[1], t[2], t[3]);
        return;
    }
    g_table = t;
    g_jitterEngineBase = base;
    g_tableStatus = "found";
    Log("SMAA jitter table at engine+0x%llx", static_cast<unsigned long long>(kRvaJitterTable));
    HookCameraUpdate(base);
}

// ---------------------------------------------------------------- jitter in the camera frustum
//
// The camera update (engine+0x7643d0, rcx = camera, dl = flag) builds the projection at camera+0x70
// from the near-plane window (+0x150 left, +0x154 right, +0x158 bottom, +0x15c top), then adds the
// jitter (+0x174 x, +0x178 y, in NDC) to the finished projection, and then works out view*proj and
// the frustum corners (+0x180..+0x1d8) from the window without the jitter, so anything built from the
// corners disagrees with the jittered depth buffer by that frame's jitter. While the add-on's jitter
// is on, the jitter goes into the window instead (x_ndc += jx is the window shifted by -jx*(r-l)/2):
// the projection comes out the same (checked: P02/P12 unchanged) and the corners agree with it.
// (The sun shadow mask, checked in a capture, then rebuilds positions with exactly the scene's jitter.)
void* AllocNear(uintptr_t base);
constexpr uintptr_t kRvaCamUpdate = 0x7643d0;
const uint8_t kCamUpdateHead[7] = {0x48, 0x81, 0xec, 0x88, 0x00, 0x00, 0x00};  // sub rsp, 0x88
using CamUpdateFn = uint64_t(__fastcall*)(uint8_t*, uint64_t);
CamUpdateFn g_camUpdate = nullptr;  // trampoline
bool g_tableWritten = false;        // the jitter table holds the add-on's Halton offsets
int g_camLogs = 0;

uint64_t __fastcall CamUpdate(uint8_t* cam, uint64_t flag) {
    if (!g_tableWritten) return g_camUpdate(cam, flag);
    auto* w = reinterpret_cast<float*>(cam + 0x150);  // l r b t
    auto* j = reinterpret_cast<float*>(cam + 0x174);  // jx jy
    const float jx = j[0], jy = j[1];
    if (jx == 0.0f && jy == 0.0f) return g_camUpdate(cam, flag);
    // Orthographic cameras (the sun's shadow cascades) use the same field for their own texel
    // snapping, not the screen jitter: left exactly as the engine builds them.
    if (cam[0x229]) return g_camUpdate(cam, flag);
    const float saved[4] = {w[0], w[1], w[2], w[3]};
    const float dx = -jx * (w[1] - w[0]) * 0.5f, dy = -jy * (w[3] - w[2]) * 0.5f;
    w[0] += dx, w[1] += dx, w[2] += dy, w[3] += dy;
    j[0] = j[1] = 0.0f;
    const uint64_t r = g_camUpdate(cam, flag);
    memcpy(w, saved, sizeof(saved));
    j[0] = jx, j[1] = jy;
    if (g_camLogs < 3) {
        ++g_camLogs;
        const auto* p = reinterpret_cast<const float*>(cam + 0x70);
        Log("camera update: jitter %.9g %.9g put in the frustum window, projection P02 %.9g P12 %.9g", jx, jy, p[2], p[6]);
    }
    return r;
}

void HookCameraUpdate(uintptr_t base) {
    auto* site = reinterpret_cast<uint8_t*>(base + kRvaCamUpdate);
    if (memcmp(site, kCamUpdateHead, sizeof(kCamUpdateHead)) != 0) {
        Log("camera update: unexpected engine code, not hooked");
        return;
    }
    auto* stub = static_cast<uint8_t*>(AllocNear(base));
    if (!stub) {
        Log("camera update: no memory near the engine, not hooked");
        return;
    }
    // stub: mov rax, CamUpdate; jmp rax
    stub[0] = 0x48, stub[1] = 0xb8;
    const auto target = reinterpret_cast<uintptr_t>(&CamUpdate);
    memcpy(stub + 2, &target, 8);
    stub[10] = 0xff, stub[11] = 0xe0;
    // trampoline at +0x20: sub rsp, 0x88; jmp [rip+0] -> engine+0x7643d7
    uint8_t* tr = stub + 0x20;
    memcpy(tr, kCamUpdateHead, 7);
    tr[7] = 0xff, tr[8] = 0x25;
    memset(tr + 9, 0, 4);
    const uintptr_t back = reinterpret_cast<uintptr_t>(site) + 7;
    memcpy(tr + 13, &back, 8);
    DWORD old = 0;
    VirtualProtect(stub, 0x1000, PAGE_EXECUTE_READ, &old);
    g_camUpdate = reinterpret_cast<CamUpdateFn>(tr);
    uint8_t code[7] = {0xe9, 0, 0, 0, 0, 0x90, 0x90};
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<intptr_t>(stub) - reinterpret_cast<intptr_t>(site + 5));
    memcpy(code + 1, &rel, 4);
    VirtualProtect(site, 7, PAGE_EXECUTE_READWRITE, &old);
    memcpy(site, code, 7);
    VirtualProtect(site, 7, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 7);
    Log("camera update: hooked (jitter goes into the frustum window)");
}

// ---------------------------------------------------------------- render scale (experimental)
//
// The engine sizes every "screen" buffer of the post-process scripts (BufferScreenFormat(name,
// divisor)) as renderer->ScreenWidth() / divisor, renderer = *(engine+0xa40220), vtable +0x118
// (width) and +0x120 (height). Only four call sites do that for buffers (the allocation loop and
// the buffer declaration); the window, the swap chain and the UI read the size elsewhere. Each of
// the four `call [rax+0x118/0x120]` (6 bytes) becomes `call [rip+slot]` to a function returning the
// scaled size. Must happen before the renderer creates its buffers (at add-on load).

constexpr uintptr_t kRvaSizeSites[4] = {0x751a4c, 0x751a6d, 0x780df2, 0x780e14};
const uint8_t kSizeCallW[6] = {0xff, 0x90, 0x18, 0x01, 0x00, 0x00};  // call [rax+0x118]
const uint8_t kSizeCallH[6] = {0xff, 0x90, 0x20, 0x01, 0x00, 0x00};  // call [rax+0x120]

std::atomic<float> g_renderScale{1.0f};  // read by the engine whenever it sizes its screen buffers
bool g_scalePatched = false;
std::string g_scaleStatus = "off";
std::atomic<int> g_scaleLogs{0};
std::atomic<int> g_fullW{0}, g_fullH{0};      // the unscaled screen size (= the output size)
std::atomic<int> g_renderW{0}, g_renderH{0};  // what the engine was last told
uintptr_t g_engineBase = 0;
// Full size until the game is running: other add-ons (RenoDX) pick the screen buffers they change
// by the swap chain's size, once, when the engine first creates them. The add-on records what they
// did (format replay, below) and then rebuilds the buffers at the chosen scale.
std::atomic<bool> g_startFull{false};
std::atomic<uint32_t> g_resolvesSeen{0};  // frames that reached the SMAA resolve (the game is drawing 3D)

using SizeFn = int(__fastcall*)(void*);
int ScaledSize(void* renderer, size_t slot, const char* what) {
    const SizeFn fn = (*reinterpret_cast<SizeFn**>(renderer))[slot / 8];
    const int full = fn(renderer);
    (slot == 0x118 ? g_fullW : g_fullH) = full;
    // A multiple of 8, so the engine's half, quarter and eighth buffers divide evenly.
    const float sc = g_startFull ? 1.0f : g_renderScale.load();
    const int scaled = sc >= 0.999f ? full : (std::max)(8, static_cast<int>(std::lround(full * sc / 8.0f)) * 8);
    (slot == 0x118 ? g_renderW : g_renderH) = scaled;
    if (g_scaleLogs < 4 && ++g_scaleLogs) Log("render scale: screen %s %d -> %d", what, full, scaled);
    return scaled;
}
int __fastcall ScaledWidth(void* renderer) { return ScaledSize(renderer, 0x118, "width"); }
int __fastcall ScaledHeight(void* renderer) { return ScaledSize(renderer, 0x120, "height"); }

void* AllocNear(uintptr_t base) {
    for (uintptr_t a = (base - 0x10000) & ~uintptr_t(0xffff); a > base - 0x7ff00000; a -= 0x10000)
        if (void* p = VirtualAlloc(reinterpret_cast<void*>(a), 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)) return p;
    return nullptr;
}

void PatchRenderScale() {
    HMODULE m = GetModuleHandleW(L"engine_x64_rwdi.dll");
    if (!m) {
        g_scaleStatus = "engine_x64_rwdi.dll not loaded";
        return;
    }
    const auto base = reinterpret_cast<uintptr_t>(m);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kEngineStamp) {
        g_scaleStatus = "unknown game build";
        return;
    }
    g_engineBase = base;
    for (int i = 0; i < 4; ++i)
        if (memcmp(reinterpret_cast<void*>(base + kRvaSizeSites[i]), i % 2 ? kSizeCallH : kSizeCallW, 6) != 0) {
            g_scaleStatus = "unexpected code at a size call";
            Log("render scale: code at engine+0x%llx differs, not patched", static_cast<unsigned long long>(kRvaSizeSites[i]));
            return;
        }
    auto* slots = static_cast<void**>(AllocNear(base));
    if (!slots) {
        g_scaleStatus = "no memory near the engine";
        return;
    }
    slots[0] = reinterpret_cast<void*>(&ScaledWidth);
    slots[1] = reinterpret_cast<void*>(&ScaledHeight);
    for (int i = 0; i < 4; ++i) {
        auto* site = reinterpret_cast<uint8_t*>(base + kRvaSizeSites[i]);
        const intptr_t disp = reinterpret_cast<intptr_t>(&slots[i % 2]) - reinterpret_cast<intptr_t>(site + 6);
        uint8_t code[6] = {0xff, 0x15};
        const int32_t d32 = static_cast<int32_t>(disp);
        memcpy(code + 2, &d32, 4);
        DWORD old = 0;
        VirtualProtect(site, 6, PAGE_EXECUTE_READWRITE, &old);
        memcpy(site, code, 6);
        VirtualProtect(site, 6, old, &old);
    }
    FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
    g_scalePatched = true;
    g_scaleStatus = "patched";
    Log("render scale %.4f: 4 engine size calls patched", g_renderScale.load());
}

// ---------------------------------------------------------------- live render-scale change
//
// The engine frees and recreates its screen buffers through callbacks it registers with rd3d11
// (engine+0x736c40 "lost" / +0x736e70 "reset", via device vtable +0x480 / +0x490). On a resolution
// change rd3d11 runs every lost callback, resizes the swap chain, then runs every reset callback
// (rd3d11+0x39c05 / +0x39dc1). A new render scale runs both lists without touching the swap chain,
// so the reset callbacks size the buffers through the patched calls at the new scale.

constexpr uint32_t kRdStamp = 1783270942;  // rd3d11_x64_rwdi.dll, same Steam build
constexpr uintptr_t kRvaLostLoop = 0x39c05, kRvaResetLoop = 0x39dc1;
struct DeviceCallback {
    void(__fastcall* fn)(void*);
    void* ctx;
};
struct CallbackList {
    DeviceCallback** items = nullptr;
    uint32_t* count = nullptr;
};
CallbackList g_lostList, g_resetList;
bool g_rebuildReady = false;
std::atomic<bool> g_rebuildPending{false};
std::string g_rebuildStatus = "not looked for";

// `mov rbx, [rip+list]` (48 8b 1d) then `mov eax, [rip+count]` (8b 05), as at both loops.
bool ReadList(uintptr_t at, CallbackList* out) {
    const auto* c = reinterpret_cast<const uint8_t*>(at);
    if (c[0] != 0x48 || c[1] != 0x8b || c[2] != 0x1d || c[7] != 0x8b || c[8] != 0x05) return false;
    int32_t d1, d2;
    memcpy(&d1, c + 3, 4);
    memcpy(&d2, c + 9, 4);
    out->items = reinterpret_cast<DeviceCallback**>(at + 7 + d1);
    out->count = reinterpret_cast<uint32_t*>(at + 13 + d2);
    return true;
}

void HookShadowPass(uintptr_t rdBase);

void FindDeviceCallbacks() {
    HMODULE m = GetModuleHandleW(L"rd3d11_x64_rwdi.dll");
    if (!m) {
        g_rebuildStatus = "rd3d11_x64_rwdi.dll not loaded";
        return;
    }
    const auto base = reinterpret_cast<uintptr_t>(m);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kRdStamp) {
        g_rebuildStatus = "unknown rd3d11 build";
        return;
    }
    if (!ReadList(base + kRvaLostLoop, &g_lostList) || !ReadList(base + kRvaResetLoop, &g_resetList)) {
        g_rebuildStatus = "unexpected rd3d11 code";
        return;
    }
    g_rebuildReady = true;
    g_rebuildStatus = "ready";
    HookShadowPass(base);
    Log("live render scale: %u lost / %u reset callbacks", *g_lostList.count, *g_resetList.count);
}

// ---------------------------------------------------------------- shadow pass guard
//
// rd3d11 records the engine's commands and runs them later. The shadow pass (command 0x33, recorded
// from the engine's post-process command engine+0x75c5f0, run by rd3d11+0x3e100 from the call at
// rd3d11+0x312e3) hands GFSDK ShadowLib two depth texture wrappers (+0x1c0, +0x1d0 of its data,
// whose view is at +0x18, else +0x20). One recorded before a rebuild and run after it carries the
// freed wrappers, and ShadowLib crashes on them. The call goes through the add-on, which skips such
// a command: one frame without the shadow pass update.

constexpr uintptr_t kRvaShadowCall = 0x312e3, kRvaShadowExec = 0x3e100;
using ShadowExecFn = void(__fastcall*)(void*, uint8_t*);
ShadowExecFn g_shadowExec = nullptr;
std::atomic<int> g_shadowRuns{0}, g_shadowSkips{0};
int g_shadowSkipsLogged = 0;

bool ShadowViewsAlive(uint8_t* data) {
    static const size_t kFields[2] = {0x1c0, 0x1d0};
    __try {
        for (int k = 0; k < 2; ++k) {
            const auto t = *reinterpret_cast<uintptr_t*>(data + kFields[k]);
            if (!t) continue;
            const auto v18 = *reinterpret_cast<uintptr_t*>(t + 0x18);
            const uintptr_t v = v18 ? v18 : *reinterpret_cast<uintptr_t*>(t + 0x20);
            if (!v || !ViewResource(resource_view{v}).handle) return false;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void __fastcall ShadowExec(void* self, uint8_t* data) {
    ++g_shadowRuns;
    if (data && !ShadowViewsAlive(data)) {
        ++g_shadowSkips;
        return;
    }
    g_shadowExec(self, data);
}

void HookShadowPass(uintptr_t rdBase) {
    auto* site = reinterpret_cast<uint8_t*>(rdBase + kRvaShadowCall);
    int32_t rel = 0;
    memcpy(&rel, site + 1, 4);
    if (site[0] != 0xe8 || reinterpret_cast<uintptr_t>(site) + 5 + rel != rdBase + kRvaShadowExec) {
        Log("shadow pass: unexpected rd3d11 code, not guarded");
        return;
    }
    auto* stub = static_cast<uint8_t*>(AllocNear(rdBase));
    if (!stub) {
        Log("shadow pass: no memory near rd3d11, not guarded");
        return;
    }
    // mov rax, ShadowExec; jmp rax
    stub[0] = 0x48, stub[1] = 0xb8;
    const auto target = reinterpret_cast<uintptr_t>(&ShadowExec);
    memcpy(stub + 2, &target, 8);
    stub[10] = 0xff, stub[11] = 0xe0;
    DWORD old = 0;
    VirtualProtect(stub, 0x1000, PAGE_EXECUTE_READ, &old);
    g_shadowExec = reinterpret_cast<ShadowExecFn>(rdBase + kRvaShadowExec);
    const int32_t nrel = static_cast<int32_t>(reinterpret_cast<intptr_t>(stub) - reinterpret_cast<intptr_t>(site + 5));
    VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old);
    memcpy(site + 1, &nrel, 4);
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    Log("shadow pass: guarded");
}

// ---------------------------------------------------------------- format replay
//
// Other add-ons change the formats of some of the engine's screen buffers when they're created
// (RenoDX: 8-bit colour targets -> 16-bit float, chosen by creation order, once). A rebuild creates
// them again, and those add-ons don't change them a second time. So at startup the add-on records,
// for each screen buffer the engine's allocation function creates, the format asked for and the
// format it ended up with, numbered in creation order per (format, bind flags, divisor); a rebuild
// gives the Nth one the same final format, and its views follow.

constexpr uintptr_t kRvaAllocBegin = 0x7518a0, kRvaAllocEnd = 0x752090;  // the engine's buffer allocation
using FmtKey = std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>;      // format, bind, divisor, ordinal
std::mutex g_fmtMutex;
std::map<FmtKey, format> g_fmtUpgrades;
std::map<std::tuple<uint32_t, uint32_t, uint32_t>, uint32_t> g_fmtCount;
std::map<uint64_t, format> g_replayed;  // resources the add-on upgraded -> their format
bool g_fmtRecording = true;             // until the first present
thread_local bool t_rebuilding = false;
thread_local bool t_pending = false;
thread_local FmtKey t_pendingKey;
thread_local format t_pendingFormat = format::unknown;
int g_fmtReplays = 0;

uint32_t ScreenDivisor(uint32_t w, uint32_t h) {
    const uint32_t rw = g_renderW, rh = g_renderH;
    if (!rw || !rh) return 0;
    for (uint32_t d : {1u, 2u, 4u, 8u})
        if (w == rw / d && h == rh / d) return d;
    return 0;
}

bool FromEngineAlloc() {
    if (!g_engineBase) return false;
    void* frames[24];
    const USHORT n = RtlCaptureStackBackTrace(1, 24, frames, nullptr);
    for (USHORT i = 0; i < n; ++i) {
        const auto a = reinterpret_cast<uintptr_t>(frames[i]);
        if (a >= g_engineBase + kRvaAllocBegin && a < g_engineBase + kRvaAllocEnd) return true;
    }
    return false;
}

bool IsColor8(format f) {
    switch (f) {
        case format::r8g8b8a8_typeless: case format::r8g8b8a8_unorm: case format::r8g8b8a8_unorm_srgb:
        case format::b8g8r8a8_typeless: case format::b8g8r8a8_unorm: case format::b8g8r8a8_unorm_srgb:
        case format::r10g10b10a2_typeless: case format::r10g10b10a2_unorm: return true;
        default: return false;
    }
}

// The count is read again each time round, as rd3d11 does (a callback may register another).
bool RunList(const CallbackList& l) {
    __try {
        for (uint32_t i = 0; i < *l.count; ++i) (*l.items)[i].fn((*l.items)[i].ctx);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// At present (the render thread, between frames).
void RebuildScreenBuffers() {
    if (!g_rebuildPending.exchange(false) || !g_rebuildReady) return;
    const float s = g_renderScale.load();
    Log("live render scale %.4f: rebuilding the screen buffers", s);
    {
        std::lock_guard<std::mutex> lock(g_fmtMutex);
        g_fmtCount.clear();
        g_fmtReplays = 0;
    }
    t_rebuilding = true;
    const bool ok = RunList(g_lostList) && RunList(g_resetList);
    t_rebuilding = false;
    Log("live render scale: %d buffer formats replayed", g_fmtReplays);
    Log(ok ? "live render scale: done (%dx%d)" : "live render scale: a callback crashed (%dx%d)",
        g_renderW.load(), g_renderH.load());
    if (!ok) g_rebuildStatus = "a callback crashed";
}

// ---------------------------------------------------------------- full-size start

constexpr uintptr_t kRvaGameObject = 0xa3f3c0;  // the game object; +0x3c8 = its window
constexpr size_t kGameWindow = 0x3c8;

// The game window at the screen size (at startup it can still be 1x1).
bool WindowReady() {
    if (!g_engineBase) return false;
    HWND hwnd = nullptr;
    __try {
        if (auto* g = *reinterpret_cast<uint8_t**>(g_engineBase + kRvaGameObject))
            hwnd = *reinterpret_cast<HWND*>(g + kGameWindow);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    DWORD pid = 0;
    if (!hwnd || !IsWindow(hwnd) || !GetWindowThreadProcessId(hwnd, &pid) || pid != GetCurrentProcessId() ||
        IsIconic(hwnd))
        return false;
    RECT rc = {};
    GetClientRect(hwnd, &rc);
    return rc.right == g_fullW && rc.bottom == g_fullH;
}

// The buffers created at full size (see g_startFull) are rebuilt at the chosen scale once the game
// has drawn 3D frames for a couple of seconds (not during startup and loading).
void ApplyStartScale() {
    if (!g_startFull || !g_rebuildReady || g_resolvesSeen < 120 || !WindowReady()) return;
    g_startFull = false;
    g_rebuildPending = true;
    Log("render scale %.4f: switching from the full-size start", g_renderScale.load());
}

float Halton(int index, int base) {
    float f = 1, r = 0;
    for (int i = index; i > 0; i /= base) {
        f /= base;
        r += f * (i % base);
    }
    return r;
}

// DLSS: at least 8 * (output / render)^2 phases (16 at DLAA, 18 at Quality, 32 at Performance).
int JitterPhases() {
    const float s = g_scalePatched ? g_renderScale.load() : 1.0f;
    return (std::min)(72, (std::max)(16, static_cast<int>(std::ceil(8.0f / (s * s)))));
}

// The scene's offset in pixels (x right, y down) for jitter index i.
void SceneOffset(int i, float* x, float* y) {
    const int k = (i % JitterPhases()) + 1;
    *x = Halton(k, 2) - 0.5f;
    *y = Halton(k, 3) - 0.5f;
}

// The engine's frame counter (renderer = *(engine+0xa40220), vtable +0x218), INT_MIN if unknown.
int g_lastFrame = INT_MIN, g_tableLogs = 0;
int g_jitterIndex = 0;  // the add-on's latest Halton index
int EngineFrame() {
    if (!g_jitterEngineBase) return INT_MIN;
    __try {
        void* r = *reinterpret_cast<void**>(g_jitterEngineBase + 0xa40220);
        if (!r) return INT_MIN;
        using Fn = int(__fastcall*)(void*);
        return (*reinterpret_cast<Fn**>(r))[0x218 / 8](r);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return INT_MIN;
    }
}

void WriteTable(bool ours) {
    if (!g_table) return;
    if (!ours) {
        if (g_tableWritten) memcpy(g_table, kGameTable, sizeof(kGameTable));
        g_tableWritten = false;
        g_lastFrame = INT_MIN;
        return;
    }
    // The engine picks entry [frame & 1] (frame = renderer vtable +0x218) each time it updates a
    // camera or sets the shaders' v_smaa_offset, several times per frame, on its own thread. So only
    // the entry for the next frame is written; the one the current frame reads stays put. (Writing
    // both at each present changed the offset in the middle of a frame: some passes got the new one,
    // others the old, and lit areas blinked.)
    const int frame = EngineFrame();
    if (frame == INT_MIN) {  // counter unknown: both entries, as before
        float dx, dy;
        SceneOffset(++g_jitterIndex, &dx, &dy);
        g_table[0] = g_table[2] = -dx;
        g_table[1] = g_table[3] = dy;
        g_tableWritten = true;
        return;
    }
    if (g_tableWritten && frame == g_lastFrame) return;
    const int next = (frame + 1) & 1;
    float dx, dy;
    if (!g_tableWritten) {  // first write: the current entry too
        SceneOffset(++g_jitterIndex, &dx, &dy);
        g_table[(frame & 1) * 2] = -dx;
        g_table[(frame & 1) * 2 + 1] = dy;
    }
    SceneOffset(++g_jitterIndex, &dx, &dy);
    // table (tx, ty) -> P02 = 2 tx / w, P12 = 2 ty / h -> scene moves by (-tx, +ty) pixels
    g_table[next * 2] = -dx;
    g_table[next * 2 + 1] = dy;
    if (g_tableLogs < 6) {
        ++g_tableLogs;
        Log("jitter table: engine frame %d, entry %d = %.4f %.4f", frame, next, -dx, dy);
    }
    g_lastFrame = frame;
    g_tableWritten = true;
}

// ---------------------------------------------------------------- texture detail (mip bias)
//
// At a lower render size the GPU picks smaller mip levels, so textures look blurrier than at
// native. DLSS's guidance: a mip bias of log2(render width / output width). D3D11 sampler objects
// can't be changed, so each material sampler (anisotropic or trilinear, wrapping, with mips) the
// game binds to a pixel shader is followed by a copy of it with the bias, made once per bias
// (DigimonDLSS / RE2DLSS-DX11 scheme).

std::mutex g_samplerMutex;
std::map<uint64_t, sampler_desc> g_materialSamplers;  // the game's, by handle
std::map<uint64_t, sampler> g_biased;                 // the game's -> ours at g_biasMade
float g_biasMade = 0;
std::atomic<float> g_mipBias{0};
std::atomic<uint64_t> g_samplersSwapped{0};

bool IsMaterialSampler(const sampler_desc& d) {
    return (d.filter == filter_mode::anisotropic || d.filter == filter_mode::min_mag_mip_linear) &&
           d.address_u == texture_address_mode::wrap && d.max_lod > d.min_lod;
}

// ---------------------------------------------------------------- D3D11 objects

template <typename T>
void SafeRelease(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

struct Tex {
    ID3D11Texture2D* tex = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    UINT w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    void Release() {
        SafeRelease(rtv), SafeRelease(srv), SafeRelease(uav), SafeRelease(tex);
        w = h = 0;
        format = DXGI_FORMAT_UNKNOWN;
    }
};

struct Gpu {
    ID3D11Device* device = nullptr;
    ID3DDeviceContextState* state = nullptr;  // clean pipeline state for the add-on's compute work
    ID3D11ComputeShader* depthCs = nullptr;
    ID3D11ComputeShader* copyCs = nullptr;  // FSR's rgba16f result into an output of another format
    ID3D11Buffer* sizeCb = nullptr;
    Tex depth, output, fsrOut;
    Tex graded;  // upscaling: the 4K stand-in for the game's second post texture (see OnPost)
    // 1x1 r32f holding 1.0: DLSS's exposure when the game's is used. The compose pass (psdfdd12d2)
    // already scales the scene by the game's eye adaptation (t1 = the 16x16 adapted luminance), so
    // DLSS's input is exposed: its own auto-exposure only guesses that again.
    ID3D11Texture2D* exposureOne = nullptr;
    ID3D11Resource* depthSrc = nullptr;  // the game's depth texture the view below reads (not owned)
    ID3D11ShaderResourceView* depthSrv = nullptr;
} g_gpu;

void ReleaseEff();
void ReleaseSharpen();
void ReleaseGpu() {
    ReleaseEff();
    ReleaseSharpen();
    g_gpu.depth.Release(), g_gpu.output.Release(), g_gpu.graded.Release(), g_gpu.fsrOut.Release();
    SafeRelease(g_gpu.copyCs), SafeRelease(g_gpu.sizeCb);
    SafeRelease(g_gpu.depthSrv);
    SafeRelease(g_gpu.exposureOne);
    g_gpu.depthSrc = nullptr;
    SafeRelease(g_gpu.depthCs), SafeRelease(g_gpu.state);
    g_gpu.device = nullptr;
}

bool InitGpu(ID3D11Device* device, std::string& error) {
    if (g_gpu.device == device && g_gpu.state) return true;
    ReleaseGpu();
    g_gpu.device = device;
    ID3D11Device1* dev1 = nullptr;
    if (FAILED(device->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void**>(&dev1)))) {
        error = "Direct3D 11.1 not available";
        return false;
    }
    const D3D_FEATURE_LEVEL level = device->GetFeatureLevel();
    dev1->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, &g_gpu.state);
    dev1->Release();
    if (!g_gpu.state) {
        error = "couldn't create a device context state";
        return false;
    }
    if (FAILED(device->CreateComputeShader(kDepthCs, sizeof(kDepthCs), nullptr, &g_gpu.depthCs)) ||
        FAILED(device->CreateComputeShader(kCopyCs, sizeof(kCopyCs), nullptr, &g_gpu.copyCs))) {
        error = "couldn't create the add-on's shaders";
        return false;
    }
    {
        D3D11_TEXTURE2D_DESC e = {};
        e.Width = e.Height = 1, e.MipLevels = e.ArraySize = 1, e.Format = DXGI_FORMAT_R32_FLOAT;
        e.SampleDesc.Count = 1, e.Usage = D3D11_USAGE_IMMUTABLE, e.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const float one = 1.0f;
        const D3D11_SUBRESOURCE_DATA data = {&one, 4, 4};
        device->CreateTexture2D(&e, &data, &g_gpu.exposureOne);  // null: DLSS's auto-exposure stays
    }
    D3D11_BUFFER_DESC b = {};
    b.ByteWidth = 16, b.Usage = D3D11_USAGE_DEFAULT, b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(device->CreateBuffer(&b, nullptr, &g_gpu.sizeCb))) {
        error = "couldn't create a constant buffer";
        return false;
    }
    return true;
}

DXGI_FORMAT Typed(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return f;
    }
}

// rt: also a render target and a shader resource (the 4K post textures).
bool Ensure(Tex& t, UINT w, UINT h, DXGI_FORMAT f, std::string& error, const char* what, bool rt = false) {
    if (t.tex && t.w == w && t.h == h && t.format == f && (!rt || t.rtv)) return true;
    t.Release();
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w, d.Height = h, d.MipLevels = 1, d.ArraySize = 1, d.Format = f;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | (rt ? D3D11_BIND_RENDER_TARGET : 0);
    if (FAILED(g_gpu.device->CreateTexture2D(&d, nullptr, &t.tex)) ||
        FAILED(g_gpu.device->CreateUnorderedAccessView(t.tex, nullptr, &t.uav)) ||
        (rt && (FAILED(g_gpu.device->CreateShaderResourceView(t.tex, nullptr, &t.srv)) ||
                FAILED(g_gpu.device->CreateRenderTargetView(t.tex, nullptr, &t.rtv))))) {
        t.Release();
        error = std::string("couldn't create the ") + what + " texture";
        return false;
    }
    t.w = w, t.h = h, t.format = f;
    Log("texture %s: %ux%u format %u", what, w, h, static_cast<unsigned>(f));
    return true;
}

D3D11_TEXTURE2D_DESC DescOf(ID3D11Resource* r) {
    D3D11_TEXTURE2D_DESC d = {};
    ID3D11Texture2D* t = nullptr;
    if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t)))) {
        t->GetDesc(&d);
        t->Release();
    }
    return d;
}

// A view of the depth channel of the game's depth texture.
bool DepthSrv(ID3D11Resource* depth, std::string& error) {
    if (g_gpu.depthSrc == depth && g_gpu.depthSrv) return true;
    SafeRelease(g_gpu.depthSrv);
    g_gpu.depthSrc = nullptr;
    const D3D11_TEXTURE2D_DESC d = DescOf(depth);
    D3D11_SHADER_RESOURCE_VIEW_DESC v = {};
    switch (d.Format) {
        case DXGI_FORMAT_R32G8X24_TYPELESS: v.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS; break;
        case DXGI_FORMAT_R24G8_TYPELESS: v.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; break;
        case DXGI_FORMAT_R32_TYPELESS: v.Format = DXGI_FORMAT_R32_FLOAT; break;
        default:
            error = "unexpected depth format " + std::to_string(static_cast<int>(d.Format));
            return false;
    }
    v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    v.Texture2D.MipLevels = 1;
    if (FAILED(g_gpu.device->CreateShaderResourceView(depth, &v, &g_gpu.depthSrv))) {
        error = "couldn't create a view of the depth buffer";
        return false;
    }
    g_gpu.depthSrc = depth;
    return true;
}

// ---------------------------------------------------------------- per-frame state

std::mutex g_mutex;
resource g_depthRes = {0};     // the edge pass's depth-stencil, this frame
bool g_haveJitter = false;     // read from the weights pass's projection, this frame
float g_jitterX = 0, g_jitterY = 0;
float g_tanHalfFovY = 0.6f;  // 1 / P[1][1], from the projection at the weights pass
bool g_reset = true;
std::string g_error;

// ---------------------------------------------------------------- effect mask (made by the add-on)
//
// SMAA T2x has no effect mask. render_loop.ppfx binds "_Z1_RG11B10F_A__L8_B" (the scene colour
// 1_RG11B10F_A and 1_L8_B, depth read-only) right after the fog, sky and clouds ("scene buffer is now
// available"); after it the game draws heat haze, water, transparent effects (particles, fire, smoke),
// refraction and rain drops into the colour, none of them with motion vectors. The colour is copied
// at that bind: the frame's first bind of those two targets that comes right after a bind of the
// colour alone with depth (the same pair is bound earlier, in the lighting, after a three-target
// bind). At the compose pass (t0 = the finished scene colour) effmask.hlsl compares the copy with it
// and writes how much the effects changed each pixel (r8) for DLSS (bias current colour) and FSR
// (reactive mask). As RE7DLSS-DX11's effect mask.
Tex g_effBefore, g_effMask;
ID3D11ComputeShader* g_effCs = nullptr;
ID3D11ComputeShader* g_effViewCs = nullptr;
ID3D11Buffer* g_effCb = nullptr;
bool g_effFailed = false;
bool g_effView = false;              // Advanced: the mask in red instead of the picture (not saved)
uint64_t g_presents = 0;             // presents so far: the frame number for the mask
uint64_t g_effSnapped = ~0ull;       // g_presents when the colour was copied
uint64_t g_effMade = ~0ull;          // g_presents when the mask was made
uint64_t g_effPrevColor = 0;         // the last bind's colour when it was the colour alone with depth
uint64_t g_effFrames = 0, g_effMissed = 0;  // frames with / without a mask (overlay readout)
constexpr float kEffThreshold = 0.05f, kEffGain = 4.0f;  // relative change 5% -> 0, 30% -> 1

void ReleaseEff() {
    g_effBefore.Release(), g_effMask.Release();
    SafeRelease(g_effCs), SafeRelease(g_effViewCs), SafeRelease(g_effCb);
    g_effFailed = false;
}

bool EffShaders() {
    if (g_effCs) return true;
    if (g_effFailed || !g_gpu.device) return false;
    g_gpu.device->CreateComputeShader(kEffMaskCs, sizeof(kEffMaskCs), nullptr, &g_effCs);
    g_gpu.device->CreateComputeShader(kEffViewCs, sizeof(kEffViewCs), nullptr, &g_effViewCs);
    D3D11_BUFFER_DESC b = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    g_gpu.device->CreateBuffer(&b, nullptr, &g_effCb);
    if (!g_effCs || !g_effViewCs || !g_effCb) {
        g_effFailed = true;
        Log("couldn't create the effect mask shaders: no effect mask");
        return false;
    }
    return true;
}

// One compute dispatch in a clean pipeline state (the game's bindings are swapped back after).
void EffDispatch(ID3D11DeviceContext* context, ID3D11ComputeShader* cs, const void* params, UINT srvCount,
                 ID3D11ShaderResourceView* const* srvs, ID3D11UnorderedAccessView* uav, UINT w, UINT h,
                 ID3D11Buffer* cb = nullptr) {
    if (!cb) cb = g_effCb;
    ID3D11DeviceContext1* ctx1 = nullptr;
    if (FAILED(context->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&ctx1)))) return;
    ID3DDeviceContextState* gameState = nullptr;
    ctx1->SwapDeviceContextState(g_gpu.state, &gameState);
    ctx1->UpdateSubresource(cb, 0, nullptr, params, 0, 0);
    ctx1->CSSetShader(cs, nullptr, 0);
    ctx1->CSSetConstantBuffers(0, 1, &cb);
    ctx1->CSSetShaderResources(0, srvCount, srvs);
    ctx1->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    ctx1->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    ID3D11ShaderResourceView* nullSrvs[2] = {};
    ID3D11UnorderedAccessView* nullUav = nullptr;
    ctx1->CSSetShaderResources(0, 2, nullSrvs);
    ctx1->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    ctx1->SwapDeviceContextState(gameState, nullptr);
    if (gameState) gameState->Release();
    ctx1->Release();
}

// At the compose pass: the mask from the copy and the colour the pass reads (its t0 view).
void EffMake(command_list* cl, resource_view after) {
    if (!g_cfg.enabled || !g_cfg.effectMask || !after.handle || !g_gpu.device) return;
    if (g_effSnapped != g_presents) {
        ++g_effMissed;
        static int logged = 0;
        if (logged < 3 && ++logged) Log("effect mask: the colour before the effects wasn't copied this frame: no mask");
        return;
    }
    const UINT w = g_effBefore.w, h = g_effBefore.h;
    const D3D11_TEXTURE2D_DESC d = DescOf(reinterpret_cast<ID3D11Resource*>(ViewResource(after).handle));
    std::string error;
    if (d.Width != w || d.Height != h || !EffShaders() ||
        !Ensure(g_effMask, w, h, DXGI_FORMAT_R8_UNORM, error, "effect mask", true))
        return;
    struct {
        float threshold, gain;
        uint32_t w, h, pad[4];
    } p = {kEffThreshold, kEffGain, w, h, {}};
    ID3D11ShaderResourceView* srvs[2] = {g_effBefore.srv, reinterpret_cast<ID3D11ShaderResourceView*>(after.handle)};
    EffDispatch(reinterpret_cast<ID3D11DeviceContext*>(cl->get_native()), g_effCs, &p, 2, srvs, g_effMask.uav, w, h);
    g_effMade = g_presents;
    ++g_effFrames;
    static bool logged = false;
    if (!logged) logged = true, Log("effect mask: made from the scene colour before and after the effects (%ux%u)", w, h);
}

// This frame's mask for a render size of w x h, or null.
ID3D11Resource* EffMask(UINT w, UINT h) {
    return g_cfg.effectMask && g_effMade == g_presents && g_effMask.w == w && g_effMask.h == h ? g_effMask.tex : nullptr;
}

// Testing: the mask in red over the upscaler's output.
void EffShow(ID3D11DeviceContext* context, Tex& out, UINT renderW, UINT renderH) {
    if (!g_effView || !g_effViewCs || !out.uav || !g_effMask.srv) return;
    const float p[8] = {static_cast<float>(out.w), static_cast<float>(out.h), static_cast<float>(renderW) / out.w,
                        static_cast<float>(renderH) / out.h};
    EffDispatch(context, g_effViewCs, p, 1, &g_effMask.srv, out.uav, out.w, out.h);
}

// ---------------------------------------------------------------- sharpening after DLSS
//
// DLSS stopped sharpening in 2.5.1. rcas.hlsl (AMD's RCAS, as FSR's own sharpening and RE2DLSS-DX11's)
// runs on DLSS's output: the output is copied, then sharpened from the copy back into it.
Tex g_sharpSrc;
ID3D11ComputeShader* g_rcasCs = nullptr;
ID3D11Buffer* g_rcasCb = nullptr;
bool g_rcasFailed = false;

void ReleaseSharpen() {
    g_sharpSrc.Release();
    SafeRelease(g_rcasCs), SafeRelease(g_rcasCb);
    g_rcasFailed = false;
}

void Sharpen(ID3D11DeviceContext* context, Tex& out, float sharpness) {
    if (sharpness <= 0.0f || !out.uav || g_rcasFailed || !g_gpu.device) return;
    if (!g_rcasCs) {
        g_gpu.device->CreateComputeShader(kRcasCs, sizeof(kRcasCs), nullptr, &g_rcasCs);
        D3D11_BUFFER_DESC b = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        g_gpu.device->CreateBuffer(&b, nullptr, &g_rcasCb);
        if (!g_rcasCs || !g_rcasCb) {
            g_rcasFailed = true;
            Log("couldn't create the sharpening shader: no DLSS sharpening");
            return;
        }
    }
    std::string error;
    if (!Ensure(g_sharpSrc, out.w, out.h, out.format, error, "sharpening source", true)) return;
    context->CopyResource(g_sharpSrc.tex, out.tex);
    struct {
        float sharpness, pad[3];
        uint32_t w, h, pad2[2];
    } p = {sharpness, {}, out.w, out.h, {}};
    EffDispatch(context, g_rcasCs, &p, 1, &g_sharpSrc.srv, out.uav, out.w, out.h, g_rcasCb);
}

// Upscaling, this frame: after DLSS wrote its 4K output, the passes that render into or read the
// game's two render-resolution post textures (colour C = the resolve's target, G = the resolve's t1)
// run on 4K stand-ins instead: output (for C) and graded (for G). A stand-in is read only once
// something wrote it this frame.
struct Post {
    bool active = false;
    resource color = {0}, graded = {0};
    bool colorWritten = false, gradedWritten = false;
    int passes = 0;
} g_post;
int g_postLogged = 0;
uint64_t g_frames = 0, g_failures = 0;
int g_logged = 0;  // jitter lines logged at the start

bool FallBack(const std::string& why) {
    if (g_error != why) Log("DLSS not used: %s", why.c_str());
    g_error = why;
    ++g_failures;
    g_reset = true;
    return false;
}

void OnWeights(const PassState& ps) {
    float p[5] = {};
    const buffer_range& b2 = ps.psCb[2];
    // b2 +488 = P[0][2] (row 0 at +480), +504 = P[1][2] (row 1 at +496); +224 = 1/w, 1/h, w, h
    float size[4] = {};
    if (!b2.buffer.handle || !ReadCpuCb(b2.buffer, b2.offset + 488, &p[0], 4) ||
        !ReadCpuCb(b2.buffer, b2.offset + 504, &p[1], 4) || !ReadCpuCb(b2.buffer, b2.offset + 500, &p[2], 4) ||
        !ReadCpuCb(b2.buffer, b2.offset + 224, size, 16) ||
        size[2] < 1 || size[3] < 1) {
        g_haveJitter = false;
        return;
    }
    if (p[2] > 0.1f) g_tanHalfFovY = 1.0f / p[2];  // P[1][1]
    g_jitterX = -p[0] * size[2] * 0.5f;
    g_jitterY = p[1] * size[3] * 0.5f;
    g_haveJitter = true;
    if (g_logged < 8) {
        ++g_logged;
        Log("jitter: projection %.9g %.9g at %gx%g -> scene offset %.4f %.4f px (table %s)", p[0], p[1], size[2], size[3],
            g_jitterX, g_jitterY, g_tableWritten ? "ours" : "game's");
    }
}

// ---------------------------------------------------------------- DLSS or FSR

enum class Tech { None, Dlss, Fsr };
Tech g_active = Tech::None;
const char* TechName(Tech t) { return t == Tech::Dlss ? "DLSS" : t == Tech::Fsr ? "FSR" : "none"; }
constexpr float kCameraNear = 0.05f;  // the game's projection (reversed, infinite far plane)

// DLSS or FSR by the setting (Automatic: DLSS where it runs, else FSR). Called with g_mutex held.
Tech PickTech(ID3D11Device* device, std::string& error) {
    std::string dlssErr, fsrErr;
    if (g_cfg.upscaler != 2 && dlss::Init(device, dlssErr)) return Tech::Dlss;
    if (g_cfg.upscaler != 1 && bridge::Init(device, fsrErr)) return Tech::Fsr;
    error = g_cfg.upscaler == 1 ? dlssErr : g_cfg.upscaler == 2 ? fsrErr : dlssErr + "; " + fsrErr;
    return Tech::None;
}

// FSR through the Direct3D 12 bridge: depth (already reversed r32f) into its shared texture, its
// rgba16f result into g_gpu.output (directly, or through the copy shader for another format).
bool RunFsr(ID3D11DeviceContext* context, ID3D11Resource* color, bool hdr, ID3D11Resource* motion,
            ID3D11Resource* reactive, UINT w, UINT h, UINT outW, UINT outH, std::string& error) {
    ID3D11RenderTargetView* depthRtv = bridge::DepthTarget(w, h, error);
    if (!depthRtv) return false;
    ID3D11Resource* depthRes = nullptr;
    depthRtv->GetResource(&depthRes);
    const D3D11_BOX box = {0, 0, 0, w, h, 1};
    context->CopySubresourceRegion(depthRes, 0, 0, 0, 0, g_gpu.depth.tex, 0, &box);
    depthRes->Release();
    const bool direct = g_gpu.output.format == DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (!direct && !Ensure(g_gpu.fsrOut, outW, outH, DXGI_FORMAT_R16G16B16A16_FLOAT, error, "FSR output", true)) return false;
    bridge::Inputs bi;
    bi.color = color;
    bi.hdr = hdr;
    bi.motion = motion;
    bi.reactive = reactive;
    bi.output = direct ? g_gpu.output.tex : g_gpu.fsrOut.tex;
    bi.renderWidth = w, bi.renderHeight = h;
    bi.outputWidth = outW, bi.outputHeight = outH;
    bi.jitterX = g_cfg.flipX ? -g_jitterX : g_jitterX;  // the same image-shift convention as DLSS
    bi.jitterY = g_cfg.flipY ? -g_jitterY : g_jitterY;
    bi.motionScaleX = -static_cast<float>(w);
    bi.motionScaleY = -static_cast<float>(h);
    bi.cameraNear = kCameraNear;
    bi.cameraFovY = 2.0f * std::atan(g_tanHalfFovY);
    bi.sharpness = g_cfg.fsrSharpness;
    bi.reset = g_reset;
    if (!bridge::Evaluate(context, bi, error)) return false;
    if (direct) return true;
    ID3D11DeviceContext1* ctx1 = nullptr;
    if (FAILED(context->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&ctx1)))) {
        error = "Direct3D 11.1 device context not available";
        return false;
    }
    ID3DDeviceContextState* gameState = nullptr;
    ctx1->SwapDeviceContextState(g_gpu.state, &gameState);
    const uint32_t size[4] = {outW, outH, 0, 0};
    ctx1->UpdateSubresource(g_gpu.sizeCb, 0, nullptr, size, 0, 0);
    ctx1->CSSetConstantBuffers(0, 1, &g_gpu.sizeCb);
    ctx1->CSSetShaderResources(0, 1, &g_gpu.fsrOut.srv);
    ctx1->CSSetUnorderedAccessViews(0, 1, &g_gpu.output.uav, nullptr);
    ctx1->CSSetShader(g_gpu.copyCs, nullptr, 0);
    ctx1->Dispatch((outW + 7) / 8, (outH + 7) / 8, 1);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ID3D11UnorderedAccessView* nullUav = nullptr;
    ctx1->CSSetShaderResources(0, 1, &nullSrv);
    ctx1->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    ctx1->SwapDeviceContextState(gameState, nullptr);
    if (gameState) gameState->Release();
    ctx1->Release();
    return true;
}

bool OnResolve(command_list* cl, const PassState& ps) {
    if (!g_cfg.enabled) {
        g_reset = true;
        g_error.clear();
        return false;
    }
    const resource targetRes = ViewResource(ps.rtv0);
    const resource motionRes = ViewResource(ps.psSrv[0]);
    if (!targetRes.handle || !motionRes.handle) return FallBack("resolve inputs not bound");
    if (!g_depthRes.handle) return FallBack("no depth buffer seen at the SMAA edge pass");
    if (!g_haveJitter) return FallBack("no projection at the SMAA weights pass");

    auto* context = reinterpret_cast<ID3D11DeviceContext*>(cl->get_native());
    auto* device = reinterpret_cast<ID3D11Device*>(cl->get_device()->get_native());
    auto* target = reinterpret_cast<ID3D11Resource*>(targetRes.handle);
    auto* motion = reinterpret_cast<ID3D11Resource*>(motionRes.handle);
    auto* depth = reinterpret_cast<ID3D11Resource*>(g_depthRes.handle);
    const D3D11_TEXTURE2D_DESC td = DescOf(target), md = DescOf(motion), dd = DescOf(depth);
    const UINT w = td.Width, h = td.Height;
    if (!w || md.Width != w || md.Height != h || dd.Width != w || dd.Height != h)
        return FallBack("colour, motion and depth sizes differ");
    const DXGI_FORMAT colorFormat = Typed(td.Format);
    const bool isFloat = colorFormat == DXGI_FORMAT_R16G16B16A16_FLOAT || colorFormat == DXGI_FORMAT_R11G11B10_FLOAT ||
                         colorFormat == DXGI_FORMAT_R32G32B32A32_FLOAT;
    const bool hdr = g_cfg.colorHdr < 0 ? isFloat : g_cfg.colorHdr == 1;

    // Upscaling when the engine's buffers were made smaller than the screen.
    const UINT outW = g_scalePatched && static_cast<UINT>(g_fullW.load()) > w ? g_fullW.load() : w;
    const UINT outH = g_scalePatched && static_cast<UINT>(g_fullH.load()) > h ? g_fullH.load() : h;
    const bool upscale = outW != w || outH != h;
    const resource gradedRes = ViewResource(ps.psSrv[1]);  // the blended image: the grading pass's target
    if (upscale && (!gradedRes.handle || gradedRes.handle == targetRes.handle))
        return FallBack("the post texture after the resolve wasn't found");
    const DXGI_FORMAT gradedFormat =
        upscale ? Typed(DescOf(reinterpret_cast<ID3D11Resource*>(gradedRes.handle)).Format) : DXGI_FORMAT_UNKNOWN;

    t_busy = true;
    std::string error;
    const Tech tech = InitGpu(device, error) ? PickTech(device, error) : Tech::None;
    if (tech != g_active) {
        if (g_active == Tech::Dlss) dlss::ReleaseFeatures();
        // The Direct3D 12 device goes as soon as FSR is not used: one still alive when the game
        // quits took the process down in the NVIDIA driver at exit (0.4.7).
        if (g_active == Tech::Fsr) bridge::Shutdown();
        if (tech != Tech::None) Log("upscaler: %s", TechName(tech));
        g_active = tech;
        g_reset = true;
    }
    bool ok = tech != Tech::None &&
              Ensure(g_gpu.depth, w, h, DXGI_FORMAT_R32_FLOAT, error, "depth") &&
              Ensure(g_gpu.output, outW, outH, colorFormat, error, upscale ? "DLSS output" : "DLAA output", upscale) &&
              (!upscale || Ensure(g_gpu.graded, outW, outH, gradedFormat, error, "4K post", true)) &&
              DepthSrv(depth, error);
    if (ok) {
        // depth -> r32f, in a clean pipeline state (the game's bindings are swapped back after)
        ID3D11DeviceContext1* ctx1 = nullptr;
        if (SUCCEEDED(context->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&ctx1)))) {
            ID3DDeviceContextState* gameState = nullptr;
            ctx1->SwapDeviceContextState(g_gpu.state, &gameState);
            ctx1->CSSetShader(g_gpu.depthCs, nullptr, 0);
            ctx1->CSSetShaderResources(0, 1, &g_gpu.depthSrv);
            ctx1->CSSetUnorderedAccessViews(0, 1, &g_gpu.depth.uav, nullptr);
            ctx1->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
            ID3D11ShaderResourceView* nullSrv = nullptr;
            ID3D11UnorderedAccessView* nullUav = nullptr;
            ctx1->CSSetShaderResources(0, 1, &nullSrv);
            ctx1->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
            ctx1->SwapDeviceContextState(gameState, nullptr);
            if (gameState) gameState->Release();
            ctx1->Release();
        } else {
            ok = false;
            error = "Direct3D 11.1 device context not available";
        }
    }
    ID3D11Resource* const effMask = EffMask(w, h);  // the add-on's effect mask, when made this frame
    if (ok && tech == Tech::Fsr) {
        ok = RunFsr(context, target, hdr, motion, effMask, w, h, outW, outH, error);
        if (ok && effMask) EffShow(context, g_gpu.output, w, h);
        if (ok && !upscale) context->CopyResource(target, g_gpu.output.tex);
    } else if (ok) {
        dlss::Inputs in;
        in.color = target;
        in.hdr = hdr;
        in.depth = g_gpu.depth.tex;
        in.depthInverted = true;
        in.motion = motion;
        in.output = g_gpu.output.tex;
        in.renderWidth = w, in.renderHeight = h;
        in.outputWidth = outW, in.outputHeight = outH;
        in.jitterX = g_cfg.flipX ? -g_jitterX : g_jitterX;
        in.jitterY = g_cfg.flipY ? -g_jitterY : g_jitterY;
        in.motionScaleX = -static_cast<float>(w);
        in.motionScaleY = -static_cast<float>(h);
        in.mvJittered = g_cfg.mvJittered;
        in.reset = g_reset;
        in.preset = g_cfg.model;
        in.biasMask = effMask;
        in.exposure = g_cfg.gameExposure ? g_gpu.exposureOne : nullptr;
        ok = dlss::Evaluate(context, in, error);
        if (ok) Sharpen(context, g_gpu.output, g_cfg.dlssSharpness);
        if (ok && effMask) EffShow(context, g_gpu.output, w, h);
        if (ok && !upscale) context->CopyResource(target, g_gpu.output.tex);
    }
    t_busy = false;
    if (!ok) return FallBack(error.empty() ? std::string(TechName(tech)) + " failed" : error);
    if (upscale) {
        g_post = Post{};
        g_post.active = true;
        g_post.color = targetRes, g_post.graded = gradedRes;
        g_post.colorWritten = true;
    }
    if (!g_error.empty() || g_frames == 0)
        Log("%s running: %ux%u -> %ux%u, colour format %u (%s), jitter %s (%d phases)", TechName(tech), w, h, outW, outH,
            static_cast<unsigned>(colorFormat), hdr ? "HDR" : "tonemapped", g_tableWritten ? "Halton" : "the game's",
            JitterPhases());
    g_error.clear();
    g_reset = false;
    ++g_frames;
    return true;
}

// A full-screen pass after an upscaled resolve. If it renders into C or G, it renders into the 4K
// stand-in instead (4K viewport and scissor, no depth-stencil: those are render resolution); if it
// reads C or G after the stand-in was written this frame, it reads the stand-in. The game's own
// bindings are put back after the draw, and the game's draw is skipped.
bool OnPost(command_list* cl, const PassState& ps, const DrawArgs& a) {
    const resource rt = ViewResource(ps.rtv0);
    Tex* rtSub = rt.handle == g_post.color.handle ? &g_gpu.output : rt.handle == g_post.graded.handle ? &g_gpu.graded : nullptr;
    ID3D11ShaderResourceView* srvSub[8] = {};
    bool anySrv = false;
    for (int i = 0; i < 8; ++i) {
        const resource r = ViewResource(ps.psSrv[i]);
        if (!r.handle) continue;
        if (r.handle == g_post.color.handle && g_post.colorWritten) srvSub[i] = g_gpu.output.srv;
        else if (r.handle == g_post.graded.handle && g_post.gradedWritten) srvSub[i] = g_gpu.graded.srv;
        anySrv |= srvSub[i] != nullptr;
    }
    if (!rtSub && !anySrv) return false;

    auto* context = reinterpret_cast<ID3D11DeviceContext*>(cl->get_native());
    t_busy = true;
    ID3D11RenderTargetView* oldRtv = nullptr;
    ID3D11DepthStencilView* oldDsv = nullptr;
    ID3D11ShaderResourceView* oldSrv[8] = {};
    D3D11_VIEWPORT oldVp = {};
    D3D11_RECT oldScissor = {};
    UINT vpCount = 1, scCount = 1;
    context->OMGetRenderTargets(1, &oldRtv, &oldDsv);
    context->RSGetViewports(&vpCount, &oldVp);
    context->RSGetScissorRects(&scCount, &oldScissor);
    context->PSGetShaderResources(0, 8, oldSrv);

    if (rtSub) {
        context->OMSetRenderTargets(1, &rtSub->rtv, nullptr);
        const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(rtSub->w), static_cast<float>(rtSub->h), 0, 1};
        const D3D11_RECT sc = {0, 0, static_cast<LONG>(rtSub->w), static_cast<LONG>(rtSub->h)};
        context->RSSetViewports(1, &vp);
        context->RSSetScissorRects(1, &sc);
    }
    if (anySrv) {
        ID3D11ShaderResourceView* srv[8];
        for (int i = 0; i < 8; ++i) srv[i] = srvSub[i] ? srvSub[i] : oldSrv[i];
        context->PSSetShaderResources(0, 8, srv);
    }
    if (a.indexed) context->DrawIndexed(a.count, a.first, a.vertexOffset);
    else context->Draw(a.count, a.first);

    context->OMSetRenderTargets(1, &oldRtv, oldDsv);
    if (vpCount) context->RSSetViewports(vpCount, &oldVp);
    if (scCount) context->RSSetScissorRects(scCount, &oldScissor);
    context->PSSetShaderResources(0, 8, oldSrv);
    SafeRelease(oldRtv), SafeRelease(oldDsv);
    for (auto*& s : oldSrv) SafeRelease(s);
    t_busy = false;

    if (rtSub == &g_gpu.output) g_post.colorWritten = true;
    if (rtSub == &g_gpu.graded) g_post.gradedWritten = true;
    ++g_post.passes;
    if (g_postLogged < 12) {
        ++g_postLogged;
        Log("4K post: ps%08x %s%s", ps.ps, rtSub ? (rtSub == &g_gpu.output ? "-> 4K colour" : "-> 4K post") : "-> its own target",
            anySrv ? ", reading 4K" : "");
    }
    return true;
}

}  // namespace

bool UpscalerOnCreateResource(resource_desc& desc) {
    t_pending = false;
    if (desc.type != resource_type::texture_2d || t_busy) return false;
    if (!g_fmtRecording && !t_rebuilding) return false;
    const uint32_t d = ScreenDivisor(desc.texture.width, desc.texture.height);
    if (!d || !FromEngineAlloc()) return false;
    std::lock_guard<std::mutex> lock(g_fmtMutex);
    const auto group = std::make_tuple(static_cast<uint32_t>(desc.texture.format), static_cast<uint32_t>(desc.usage), d);
    const FmtKey key = std::tuple_cat(group, std::make_tuple(g_fmtCount[group]++));
    if (g_fmtRecording) {
        t_pending = true, t_pendingKey = key, t_pendingFormat = desc.texture.format;
        return false;
    }
    auto it = g_fmtUpgrades.find(key);
    if (it == g_fmtUpgrades.end()) return false;
    desc.texture.format = it->second;
    t_pending = true, t_pendingKey = key, t_pendingFormat = it->second;
    ++g_fmtReplays;
    return true;
}

void UpscalerOnInitResource(const resource_desc& desc, resource r) {
    if (!t_pending) return;
    t_pending = false;
    std::lock_guard<std::mutex> lock(g_fmtMutex);
    if (g_fmtRecording) {
        if (desc.texture.format != t_pendingFormat) {
            g_fmtUpgrades[t_pendingKey] = desc.texture.format;
            Log("screen buffer %ux%u format %u -> %u (another add-on; replayed on a rebuild)", desc.texture.width,
                desc.texture.height, static_cast<uint32_t>(t_pendingFormat), static_cast<uint32_t>(desc.texture.format));
        }
    } else {
        g_replayed[r.handle] = t_pendingFormat;
    }
}

void UpscalerOnDestroyResource(resource r) {
    std::lock_guard<std::mutex> lock(g_fmtMutex);
    g_replayed.erase(r.handle);
}

bool UpscalerOnCreateView(resource r, resource_view_desc& desc) {
    std::lock_guard<std::mutex> lock(g_fmtMutex);
    if (g_replayed.empty()) return false;
    auto it = g_replayed.find(r.handle);
    if (it == g_replayed.end() || !IsColor8(desc.format)) return false;
    desc.format = it->second;
    return true;
}

void UpscalerInit() {
    LoadSettings();
    Log("settings: DLSS %s, model %d, jitter %s, flip %d/%d, motion jittered %d, colour HDR %d",
        g_cfg.enabled ? "on" : "off", g_cfg.model, g_cfg.jitter ? "Halton" : "game's", g_cfg.flipX, g_cfg.flipY,
        g_cfg.mvJittered, g_cfg.colorHdr);
    float scale = 1.0f;
    reshade::get_config_value(nullptr, RD_PRODUCT, "RenderScale", scale);
    if (!(scale >= 0.33f && scale <= 1.0f)) scale = 1.0f;
    g_renderScale = scale;
    g_startFull = scale < 0.999f;
    PatchRenderScale();
    if (!g_scalePatched) g_startFull = false;
}

void UpscalerShutdown() {
    t_busy = true;
    WriteTable(false);
    dlss::Shutdown();
    bridge::Shutdown();
    ReleaseGpu();
    t_busy = false;
}

void UpscalerDestroyDevice(device* dev) {
    Log("device destroyed: releasing DLSS and FSR");
    {
        std::lock_guard<std::mutex> lock(g_samplerMutex);
        for (auto& [game, ours] : g_biased) dev->destroy_sampler(ours);
        g_biased.clear();
        g_materialSamplers.clear();
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    t_busy = true;
    dlss::Shutdown();
    bridge::Shutdown();
    g_active = Tech::None;
    ReleaseGpu();
    t_busy = false;
}

// A new sampler can reuse the address of one the game released: whatever was recorded for that
// handle (and the biased copy of it) belongs to the old one and goes.
void UpscalerOnInitSampler(device* dev, const sampler_desc& d, sampler s) {
    std::lock_guard<std::mutex> lock(g_samplerMutex);
    auto b = g_biased.find(s.handle);
    if (b != g_biased.end()) {
        dev->destroy_sampler(b->second);
        g_biased.erase(b);
    }
    if (IsMaterialSampler(d)) g_materialSamplers[s.handle] = d;
    else g_materialSamplers.erase(s.handle);
}

void UpscalerOnDestroySampler(device* dev, sampler s) {
    std::lock_guard<std::mutex> lock(g_samplerMutex);
    g_materialSamplers.erase(s.handle);
    auto it = g_biased.find(s.handle);
    if (it != g_biased.end()) {
        dev->destroy_sampler(it->second);
        g_biased.erase(it);
    }
}

// After the game binds pixel shader samplers (any context): material ones replaced by biased copies.
void UpscalerOnSamplers(command_list* cl, shader_stage stages, const descriptor_table_update& u) {
    const float bias = g_mipBias.load();
    if (bias == 0 || (stages & shader_stage::pixel) == 0 || !u.count) return;
    sampler repl[16];
    const uint32_t n = u.count < 16 ? u.count : 16;
    bool any = false;
    device* dev = cl->get_device();
    {
        std::lock_guard<std::mutex> lock(g_samplerMutex);
        if (g_biasMade != bias) {
            for (auto& [game, ours] : g_biased) dev->destroy_sampler(ours);
            g_biased.clear();
            g_biasMade = bias;
        }
        for (uint32_t i = 0; i < n; ++i) {
            repl[i] = static_cast<const sampler*>(u.descriptors)[i];
            auto m = g_materialSamplers.find(repl[i].handle);
            if (m == g_materialSamplers.end()) continue;
            auto b = g_biased.find(repl[i].handle);
            if (b == g_biased.end()) {
                sampler_desc d = m->second;
                d.mip_lod_bias += bias;
                sampler s = {0};
                if (!dev->create_sampler(d, &s)) continue;
                b = g_biased.emplace(repl[i].handle, s).first;
            }
            repl[i] = b->second;
            any = true;
        }
    }
    if (!any) return;
    ++g_samplersSwapped;
    descriptor_table_update r = u;
    r.count = n;
    r.descriptors = repl;
    t_busy = true;
    cl->push_descriptors(shader_stage::pixel, pipeline_layout{0}, 0, r);
    t_busy = false;
}
void UpscalerBeforeDraw(command_list*) {}
void UpscalerOnViewports(command_list*, uint32_t, uint32_t, const viewport*) {}
void UpscalerOnFinish(command_list*, uint64_t) {}
void UpscalerOnExecute(command_list*, uint64_t) {}

bool UpscalerOnDraw(command_list* cl, const DrawArgs& a) {
    PassState ps;
    if (!GetPassState(cl, &ps)) return false;
    if (ps.ps == kComposePs) {
        std::lock_guard<std::mutex> lock(g_mutex);
        t_busy = true;
        EffMake(cl, ps.psSrv[0]);
        t_busy = false;
        return false;
    }
    if (ps.ps != kEdgePs && ps.ps != kWeightsPs && ps.ps != kResolvePs) {
        if (!g_post.active) return false;
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_post.active && OnPost(cl, ps, a);
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (ps.ps == kEdgePs) {
        g_depthRes = ViewResource(ps.dsv);
        return false;
    }
    if (ps.ps == kWeightsPs) {
        OnWeights(ps);
        return false;
    }
    ++g_resolvesSeen;
    const bool skipped = OnResolve(cl, ps);
    g_depthRes = {0};
    g_haveJitter = false;
    return skipped;
}

// The effect mask's "before" copy (see "effect mask").
void UpscalerOnRenderTargets(command_list* cl, uint32_t count, const resource_view* rtvs, resource_view dsv) {
    if (!g_cfg.enabled || !g_cfg.effectMask) return;
    uint32_t n = 0;  // render targets bound (leading non-null views)
    while (n < count && rtvs[n].handle) ++n;
    for (uint32_t i = n; i < count; ++i)
        if (rtvs[i].handle) return;  // gaps: not one of the binds looked for
    device* dev = cl->get_device();
    if (n == 1 && dsv.handle) {
        g_effPrevColor = dev->get_resource_from_view(rtvs[0]).handle;
        return;
    }
    const uint64_t prev = g_effPrevColor;
    g_effPrevColor = 0;
    if (n != 2 || !prev || g_effSnapped == g_presents) return;
    const resource color = dev->get_resource_from_view(rtvs[0]), mask = dev->get_resource_from_view(rtvs[1]);
    if (color.handle != prev || !mask.handle) return;
    const resource_desc cd = dev->get_resource_desc(color), md = dev->get_resource_desc(mask);
    if (cd.type != resource_type::texture_2d || cd.texture.format != format::r11g11b10_float ||
        md.texture.format != format::r8_unorm || md.texture.width != cd.texture.width ||
        md.texture.height != cd.texture.height)
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_gpu.device || reinterpret_cast<ID3D11Device*>(dev->get_native()) != g_gpu.device) return;
    std::string error;
    if (!Ensure(g_effBefore, cd.texture.width, cd.texture.height, DXGI_FORMAT_R11G11B10_FLOAT, error,
                "scene colour before the effects", true))
        return;
    reinterpret_cast<ID3D11DeviceContext*>(cl->get_native())
        ->CopyResource(g_effBefore.tex, reinterpret_cast<ID3D11Resource*>(color.handle));
    g_effSnapped = g_presents;
    static bool logged = false;
    if (!logged) logged = true, Log("effect mask: scene colour copied before the effects (%ux%u)", cd.texture.width, cd.texture.height);
}

void UpscalerPresent() {
    RebuildScreenBuffers();  // outside g_mutex: the engine's callbacks create and destroy resources
    if (!g_fmtRecording) ApplyStartScale();
    if (g_shadowSkips > g_shadowSkipsLogged && g_shadowSkipsLogged < 20) {
        g_shadowSkipsLogged = g_shadowSkips;
        Log("shadow pass: %d stale command(s) skipped (of %d)", g_shadowSkipsLogged, g_shadowRuns.load());
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_post = Post{};
    ++g_presents;
    g_effPrevColor = 0;
    static bool looked = false;
    if (!looked) {
        looked = true;
        FindJitterTable();
        FindDeviceCallbacks();
        std::lock_guard<std::mutex> fl(g_fmtMutex);
        g_fmtRecording = false;
        Log("live render scale: %zu screen buffer formats recorded", g_fmtUpgrades.size());
    }
    WriteTable(g_cfg.enabled && g_cfg.jitter);
    bridge::EndFrame();
    const float scale = g_renderScale.load();
    const bool scaled = g_scalePatched && !g_startFull && scale < 0.999f && g_cfg.enabled;
    g_mipBias = scaled && g_cfg.textureDetail ? std::log2(scale) : 0.0f;
}

namespace {

// Settings changed in the overlay: saved, logged, and (unless only sharpening changed, which runs
// after the upscaler) the upscaler's history reset.
void SaveFromOverlay(bool resetHistory) {
    SaveSettings();
    if (resetHistory) g_reset = true;
    Log("settings: DLSS %s, model %d, jitter %s, flip %d/%d, motion jittered %d, colour HDR %d, effect mask %d, "
        "DLSS sharpness %.2f, FSR sharpness %.2f, game exposure %d",
        g_cfg.enabled ? "on" : "off", g_cfg.model, g_cfg.jitter ? "Halton" : "game's", g_cfg.flipX, g_cfg.flipY,
        g_cfg.mvJittered, g_cfg.colorHdr, g_cfg.effectMask, g_cfg.dlssSharpness, g_cfg.fsrSharpness,
        g_cfg.gameExposure);
}

}  // namespace

// Main settings: Upscaling and Image sections.
void UpscalerOverlay() {
    std::lock_guard<std::mutex> lock(g_mutex);
    bool save = false, saveQuiet = false;
    const bool fsr = g_active == Tech::Fsr;

    // Status line.
    if (!g_cfg.enabled)
        ImGui::TextDisabled("Off: the game's own SMAA T2x is used.");
    else if (!g_error.empty())
        ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "Not running: %s", g_error.c_str());
    else if (fsr)
        ImGui::TextDisabled("%s: %s", bridge::VersionName().c_str(), bridge::Status().c_str());
    else
        ImGui::TextDisabled("%s", dlss::Status().c_str());

    ImGui::SeparatorText("Upscaling");
    save |= ImGui::Checkbox("Enabled", &g_cfg.enabled);
    ImGui::SetItemTooltip("DLSS or FSR in place of the game's SMAA T2x anti-aliasing.");
    ImGui::BeginDisabled(!g_cfg.enabled);
    static const char* kTechs[] = {"Automatic (DLSS, else FSR)", "DLSS", "FSR"};
    save |= ImGui::Combo("Upscaler", &g_cfg.upscaler, kTechs, 3);

    static const char* kModes[] = {"DLAA (100%)", "Quality (67%)", "Balanced (58%)", "Performance (50%)",
                                   "Ultra Performance (33%)"};
    static const float kScales[] = {1.0f, 0.6667f, 0.58f, 0.5f, 0.3333f};
    static float pending = -1;  // RenderScale saved for the next start (when it can't change live)
    const float current = g_renderScale.load();
    const float shown = pending > 0 ? pending : current;
    int mode = 0;
    for (int i = 0; i < 5; ++i)
        if (std::fabs(shown - kScales[i]) < 0.005f) mode = i;
    if (ImGui::Combo("Mode", &mode, kModes, 5)) {
        reshade::set_config_value(nullptr, RD_PRODUCT, "RenderScale", kScales[mode]);
        if (g_scalePatched && !g_startFull && g_rebuildReady) {
            pending = -1;
            g_renderScale = kScales[mode];
            g_rebuildPending = true;
            g_reset = true;
        } else {
            pending = kScales[mode];
            Log("RenderScale %.4f saved (applies at the next start)", pending);
        }
    }
    if (pending > 0 && std::fabs(pending - current) > 0.001f)
        ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1), "Restart the game to change the render resolution.");
    else if (current < 0.999f)
        ImGui::TextDisabled("Rendering at %d x %d", g_renderW.load(), g_renderH.load());

    ImGui::SeparatorText("Image");
    if (!fsr) {
        static const char* kModels[] = {"Automatic", "J", "K", "L", "M"};
        int m = g_cfg.model == dlss::kPresetAuto ? 0 : g_cfg.model - 9;
        if (ImGui::Combo("DLSS model", &m, kModels, 5)) {
            g_cfg.model = m == 0 ? dlss::kPresetAuto : m + 9;
            save = true;
        }
        ImGui::SetItemTooltip("Automatic picks K, L or M by render scale.\n"
                              "The NVIDIA app's DLSS override, if set, wins over this.");
    }
    // Applies live while dragging; saved once the drag ends.
    ImGui::SliderFloat("Sharpness", fsr ? &g_cfg.fsrSharpness : &g_cfg.dlssSharpness, 0.0f, 1.0f, "%.2f");
    saveQuiet |= ImGui::IsItemDeactivatedAfterEdit();
    ImGui::SetItemTooltip(fsr ? "FSR's own sharpening. 0 = off." : "AMD's RCAS after DLSS (DLSS no longer sharpens). 0 = off.");
    if (current < 0.999f) {
        save |= ImGui::Checkbox("Texture detail", &g_cfg.textureDetail);
        ImGui::SetItemTooltip("Sharper textures when upscaling (mip bias %.2f, as NVIDIA recommends).", g_mipBias.load());
    }
    save |= ImGui::Checkbox("Effect mask", &g_cfg.effectMask);
    ImGui::SetItemTooltip("Shorter trails behind fire, smoke, particles, water and rain\n"
                          "(they have no motion vectors).");
    ImGui::EndDisabled();

    if (save || saveQuiet) SaveFromOverlay(save);
}

// Testing switches and readouts (inside the overlay's Advanced section).
void UpscalerOverlayAdvanced() {
    std::lock_guard<std::mutex> lock(g_mutex);
    bool save = false;
    const float current = g_renderScale.load();

    ImGui::SeparatorText("Testing");
    if (g_active != Tech::Fsr) {
        save |= ImGui::Checkbox("Use the game's exposure (DLSS)", &g_cfg.gameExposure);
        ImGui::SetItemTooltip("Off: DLSS's own auto-exposure. On: DLSS is told the image is already exposed\n"
                              "(the game applies its eye adaptation before the upscale).");
    }
    ImGui::BeginDisabled(!g_cfg.effectMask);
    ImGui::Checkbox("Show the effect mask", &g_effView);
    ImGui::SetItemTooltip("The picture is replaced by the mask: red where effects were drawn.");
    ImGui::EndDisabled();
    if (ImGui::Checkbox("Halton jitter", &g_cfg.jitter)) save = true;
    ImGui::SetItemTooltip("Off: the game's two SMAA offsets (softer image).");
    save |= ImGui::Checkbox("Flip jitter X", &g_cfg.flipX);
    ImGui::SameLine();
    save |= ImGui::Checkbox("Flip jitter Y", &g_cfg.flipY);
    save |= ImGui::Checkbox("Motion vectors include the jitter", &g_cfg.mvJittered);
    static const char* kHdr[] = {"Automatic", "Tonemapped", "HDR"};
    int c = g_cfg.colorHdr + 1;
    if (ImGui::Combo("Colour input", &c, kHdr, 3)) {
        g_cfg.colorHdr = c - 1;
        save = true;
    }

    ImGui::SeparatorText("Status");
    ImGui::TextDisabled("%llu frames upscaled, %llu failed", static_cast<unsigned long long>(g_frames),
                        static_cast<unsigned long long>(g_failures));
    ImGui::TextDisabled("Effect mask: %llu frames with, %llu without", static_cast<unsigned long long>(g_effFrames),
                        static_cast<unsigned long long>(g_effMissed));
    {
        std::lock_guard<std::mutex> sl(g_samplerMutex);
        ImGui::TextDisabled("Texture detail: mip bias %.2f, %zu material samplers, %llu swaps", g_mipBias.load(),
                            g_materialSamplers.size(), static_cast<unsigned long long>(g_samplersSwapped.load()));
    }
    ImGui::TextDisabled("Jitter table: %s; last jitter %.3f, %.3f px", g_tableStatus.c_str(), g_jitterX, g_jitterY);
    ImGui::TextDisabled("Render scale %.3f: size calls %s, live change %s%s", current, g_scaleStatus.c_str(),
                        g_rebuildStatus.c_str(), g_startFull ? " (full-size start)" : "");

    if (save) SaveFromOverlay(true);
}

}  // namespace rd
