#pragma once

// In-game controls for VK_LAYER_XFSR: hotkeys + control file + status overlay.
// Preset / FSR / offload / one-way toggles request a swapchain recreate.

#include "dual_devices.hpp"
#include "gpu_image.hpp"

#include <cstdint>

namespace xfsr_ctrl {

enum class Upscaler : uint8_t { Blit = 0, Fsr1 = 1, Nis = 2, Edge = 3, Nearest = 4 };
enum class FanMode : uint8_t { Auto = 0, AutoOpt = 1, Balanced = 2, Max = 3, Quiet = 4, Custom = 5 };
enum class HotkeyMode : uint8_t {
    Shift = 0,   // Shift+F1..F6, Shift+F10 (safe default, no in-game F1/F2 conflict)
    Alt = 1,     // Alt+F1..F6, Alt+F10
    Ctrl = 2,    // Ctrl+F1..F6, Ctrl+F10
    CtrlAlt = 3, // Ctrl+Alt+F1..F6, Ctrl+Alt+F10
    Nav = 4,     // Insert/Home/PgUp/Del/End/PgDn/Pause (no F-keys used at all)
    Bare = 5,    // Bare F1..F6, F10 (legacy opt-in)
    None = 6     // Disabled
};

const char* fanModeName(FanMode mode);
const char* hotkeyModeName(HotkeyMode mode);
const char* hotkeyModeDescription(HotkeyMode mode);

struct Snapshot {
    float scale = 1.5f;
    const char* preset = "quality";
    bool rcas = true;
    bool fsr = true;          // legacy: Upscaler::Fsr1 (F3 / XFSR_LAYER_FSR)
    Upscaler upscaler = Upscaler::Fsr1;
    float edgeSharpness = 0.60f; // 0..1 — EdgePass CAS strength
    bool edgePerf = false;       // EdgePass cheap path (edge-lite)
    int edgeMode = 0;            // 0=quality, 1=perf, 2=nearest, 3=competitive, 4=quality-hq
    FanMode fanMode = FanMode::Auto;
    int fanPct = -1;             // -1: auto, 0..100: speed percentage
    int cpuTempC = -1;           // CPU temp in Celsius
    bool offload = false;     // dual-GPU
    bool oneWay = true;       // prefer iGPU present when offload
    bool oneWayForce = false; // XFSR_IGPU_PRESENT=force (NVIDIA)
    bool overlayPinned = false;
    bool showOverlay = false; // pinned or toast
    bool recreateSwapchain = false; // preset size change (deferred / risky with MH)
    // Offload/one-way: rebuild present path in-place (keep app images — no OUT_OF_DATE).
    bool reconfigureOffload = false;
    // One-shot: clear forceRoundTripOffload / igpuFailed so one-way can retry.
    bool retryOffload = false;
    char status[384]{};
};

// Count a presented frame for the overlay FPS (proxy and identity).
// Also drives XFSR_ADAPTIVE scale steps (present-to-present EMA).
void notePresented();

// Write $XDG_RUNTIME_DIR/xfsr-status for xfsr-run --check (mode=proxy|identity|…).
void publishPresentStatus(const char* mode, uint32_t renderW, uint32_t renderH,
                          uint32_t displayW, uint32_t displayH, uint32_t presents);

// Register active GPU device names and topology for overlay telemetry
void setDeviceInfo(const char* dgpuName, const char* igpuName, bool dgpuIsDiscrete, bool hasIgpu);

// Call once from CreateInstance (or lazily). Safe to call repeatedly.
void initFromEnv();

// XFSR_HUD=0 disables. Default on.
bool enabled();

// Poll X11 hotkeys + control file; update runtime state.
Snapshot poll();

// Current values without polling (for CreateSwapchain).
Snapshot peek();

// Clear the one-shot recreate flag after the layer returns OUT_OF_DATE.
void clearRecreateRequest();

// Clear reconfigureOffload after the layer applied it.
void clearReconfigureOffload();

// Clear retryOffload after the layer applied it.
void clearRetryOffload();

// Set active fan mode and optional target percentage (-1 for auto/default)
void setFanMode(FanMode mode, int customPct = -1);

// Force a toast (e.g. after apply).
void showToast(const char* msg);

// True when dGPU VRAM pressure was detected (full heap + low util). Layer uses this
// to suspend VRAM spoof / host spill so thrashing does not continue.
bool vramSpoofSuspended();

// GPU overlay: rasterize status into a corner blit (swapchain must be TRANSFER_DST).
struct OverlayGpu {
    DeviceContext* ctx = nullptr;
    GpuImage image;
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory stagingMem = VK_NULL_HANDLE;
    void* stagingMapped = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t lastWrapW = 0;
    char lastText[384]{};
};

void destroyOverlay(OverlayGpu* ov);
// Returns false if overlay skipped (disabled / no text / GPU fail).
bool recordOverlay(OverlayGpu* ov, DeviceContext* ctx, VkCommandBuffer cmd, VkImage swapImage,
                   uint32_t swapW, uint32_t swapH, const char* text);

} // namespace xfsr_ctrl
