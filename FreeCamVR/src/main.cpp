// FreeCamVR - free camera for Hatsune Miku Project DIVA Mega Mix+
// Keyboard + Meta Quest (OpenXR) controls, compatible with the divaVR mod.
//
// Design:
//   The game keeps a "camera data" block (position / focus / roll / fov) that the
//   PV script writes through four tiny setters. Once per frame the camera tick
//   (0x1402FB0F0) copies that block into the render camera. divaVR hooks that tick
//   and offsets the camera data per eye with the HMD pose.
//   So we drive the *camera data* (and block the PV-script setters while active):
//   divaVR then uses our camera as its VR origin and still adds head tracking.
//   (MMFreeCamera instead blocks the render-camera setters, which also blocks
//   divaVR's per-eye offsets -> no head tracking / no stereo.)
//
//   Quest input: divaVR owns the OpenXR session but creates no actions. We hook
//   openxr_loader exports, learn the instance/session, and attach our own action set.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>
#include <psapi.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <cstdarg>
#include <string>
#include <atomic>
#include <mutex>
#include <vector>
#include <thread>
#include <algorithm>
#include <functional>

#include "MinHook.h"

#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>

// ---------------------------------------------------------------------------
// logging / config
// ---------------------------------------------------------------------------
static std::wstring g_modDir;
static FILE* g_log = nullptr;

static void Log(const char* fmt, ...) {
    if (!g_log) return;
    va_list ap; va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

struct Config {
    // speeds (game units ~ meters)
    float moveSpeed = 1.5f;      // units / s
    float fastMultiplier = 4.0f;
    float verticalSpeed = 1.0f;  // units / s
    float turnSpeed = 90.0f;     // deg / s
    float fovSpeed = 20.0f;      // deg / s (desktop only, VR ignores fov)
    float stickDeadzone = 0.15f;
    float snapTurnDegrees = 0.0f; // 0 = smooth turn (VR), e.g. 30 = snap
    bool  vrLockPitch = true;     // keep camera level while in VR
    bool  moveRelativeToHead = false; // VR: stick forward = where you look
    bool  mirrorX = false;        // flip left/right if strafing feels mirrored
    bool  startEnabled = false;
    bool  lockOnly = true;          // only LOCK mode: toggle = lock on/off, mode button = next character
    int   startMode = 0;            // 0 free, 1 follow, 2 orbit
    float followSmoothing = 0.25f;  // orbit: target smoothing time constant (s), 0 = none
    float followSnapDistance = 0.5f;// orbit: target jump per frame treated as a cut -> snap (0 = always glide)
    float minDistance = 0.8f;       // never get closer than this to the subject (anti-clipping)
    float maxFocusDistance = 8.0f;  // distrust script focus points farther than this
    float orbitHeightOffset = 0.0f; // orbit: raise camera (and keep looking level) - units
    int keyMode = VK_F10;
    int keyTarget = 'T';
    char lockBone[32] = "cl_kao";   // bone to lock on: cl_kao (head), kl_kubi (neck), cl_mune (chest), n_hara (hips)
    float lockHeightOffset = 0.0f;  // added to the bone position (units)
    float lockSmoothing = 0.08f;
    float lockSmoothingY = 0.4f;
    float lockSmoothingXZ = 0.3f;   // LOCK: smoothing of the horizontal axes (s)    // extra smoothing of the vertical axis (s), removes body bob    // smoothing of the bone position (s); small = tight lock
    // keyboard virtual-key codes
    int keyToggle = VK_F8;
    int keyFreeze = 'P';            // freeze the game (time stops, rendering + camera keep going). Quest: right B
    unsigned freezeMask = 0;        // which ctrl steps to skip while frozen (bits); 0 = learn automatically
    int keyReset = VK_F9;
    int keyForward = 'W', keyBack = 'S', keyLeft = 'A', keyRight = 'D';
    int keyUp = VK_SPACE, keyDown = VK_CONTROL;
    int keyTurnLeft = VK_LEFT, keyTurnRight = VK_RIGHT;
    int keyPitchUp = VK_UP, keyPitchDown = VK_DOWN;
    int keyFast = VK_SHIFT;
    bool  mouseLook = true;         // desktop: hold the mouse button and drag to turn / look up-down
    int   mouseLookButton = VK_RBUTTON;
    float mouseSensitivity = 0.15f; // degrees per pixel
    bool  mouseInvertY = false;
    int keyFovIn = 'Z', keyFovOut = 'X';
    float vrZoom = 1.0f;            // VR: uniform magnification of the final image (1 = off)
    float vrZoomSpeed = 0.5f;
    float vrRenderScale = 1.0f;
    bool  vrHideX2d = true;
    bool  vrPhysicsSync = true;
    float vrPhysicsFps = 0.f;       // 0 = once per stereo pair (smoothest); >0 = fixed steps per second
    bool  motionSmooth = true;      // smooth 60 fps baked motion keys (Catmull-Rom instead of per-key ease)
    float motionSmoothGap = 1.f;    // only key pairs at most this many frames apart      // physics steps per game-second while in VR (config is re-read live)     // VR: run cloth/osage physics once per stereo pair (2 game frames)
    bool  vrHidePv2d = true;        // VR: hide PV 2D screen effects (prio-0 PV layers, '*_eff') that divaVR misses
    bool  logAet = false;           // log the name of every 2D (aet) layer the game creates
    char  hideAet[512] = "";        // comma separated aet layer names to hide (always, VR or not)         // VR: hide X Song Pack screen-space 2D overlays (they stick to your view)     // VR: render resolution multiplier per axis (1.3 = 1.69x pixels)       // per second while Z/X is held in VR
} cfg;

static std::string Trim(std::string s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    size_t b = s.find_last_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    return s.substr(a, b - a + 1);
}

static int ParseKey(const std::string& v) {
    // "0x77", "119", "'W'" or "W"
    std::string s = v;
    if (s.size() >= 2 && (s.front() == '"' || s.front() == '\'')) s = s.substr(1, s.size() - 2);
    if (s.size() == 1) return toupper((unsigned char)s[0]);
    return (int)strtol(s.c_str(), nullptr, 0);
}

static void LoadConfig() {
    std::wstring path = g_modDir + L"config.toml";
    FILE* f = _wfopen(path.c_str(), L"r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        std::string l = line;
        size_t hash = l.find('#');
        if (hash != std::string::npos) l = l.substr(0, hash);
        size_t eq = l.find('=');
        if (eq == std::string::npos) continue;
        std::string k = Trim(l.substr(0, eq)), v = Trim(l.substr(eq + 1));
        auto F = [&](const char* name, float& out) { if (k == name) out = (float)atof(v.c_str()); };
        auto B = [&](const char* name, bool& out) { if (k == name) out = (v == "true"); };
        auto K = [&](const char* name, int& out) { if (k == name) out = ParseKey(v); };
        F("move_speed", cfg.moveSpeed); F("fast_multiplier", cfg.fastMultiplier);
        F("vertical_speed", cfg.verticalSpeed); F("turn_speed", cfg.turnSpeed);
        B("mouse_look", cfg.mouseLook); K("mouse_look_button", cfg.mouseLookButton); F("mouse_sensitivity", cfg.mouseSensitivity); B("mouse_invert_y", cfg.mouseInvertY);
        F("fov_speed", cfg.fovSpeed); F("stick_deadzone", cfg.stickDeadzone);
        F("snap_turn_degrees", cfg.snapTurnDegrees);
        B("vr_lock_pitch", cfg.vrLockPitch); B("move_relative_to_head", cfg.moveRelativeToHead);
        B("mirror_x", cfg.mirrorX); B("start_enabled", cfg.startEnabled); B("lock_only", cfg.lockOnly);
        if (k == "start_mode") cfg.startMode = atoi(v.c_str()) % 3;
        F("follow_smoothing", cfg.followSmoothing); F("follow_snap_distance", cfg.followSnapDistance);
        F("orbit_height_offset", cfg.orbitHeightOffset);
        F("min_distance", cfg.minDistance); F("max_focus_distance", cfg.maxFocusDistance);
        K("key_mode", cfg.keyMode); K("key_target", cfg.keyTarget);
        F("lock_height_offset", cfg.lockHeightOffset); F("lock_smoothing", cfg.lockSmoothing); F("lock_smoothing_y", cfg.lockSmoothingY); F("lock_smoothing_xz", cfg.lockSmoothingXZ);
        if (k == "lock_bone") {
            std::string b = v;
            if (b.size() >= 2 && (b.front() == '"' || b.front() == '\'')) b = b.substr(1, b.size() - 2);
            snprintf(cfg.lockBone, sizeof cfg.lockBone, "%s", b.c_str());
        }
        if (k == "freeze_mask") cfg.freezeMask = (unsigned)strtoul(v.c_str(), nullptr, 0);
        K("key_toggle", cfg.keyToggle); K("key_freeze", cfg.keyFreeze); K("key_reset", cfg.keyReset);
        K("key_forward", cfg.keyForward); K("key_back", cfg.keyBack);
        K("key_left", cfg.keyLeft); K("key_right", cfg.keyRight);
        K("key_up", cfg.keyUp); K("key_down", cfg.keyDown);
        K("key_turn_left", cfg.keyTurnLeft); K("key_turn_right", cfg.keyTurnRight);
        K("key_pitch_up", cfg.keyPitchUp); K("key_pitch_down", cfg.keyPitchDown);
        F("vr_zoom", cfg.vrZoom); F("vr_render_scale", cfg.vrRenderScale); B("vr_hide_x_2d", cfg.vrHideX2d); B("log_aet", cfg.logAet); B("vr_hide_pv_2d", cfg.vrHidePv2d); B("vr_physics_sync", cfg.vrPhysicsSync); F("vr_physics_fps", cfg.vrPhysicsFps); B("motion_smooth", cfg.motionSmooth); F("motion_smooth_gap", cfg.motionSmoothGap);
        if (k == "hide_aet") {
            std::string b = v;
            if (b.size() >= 2 && (b.front() == '"' || b.front() == '\'')) b = b.substr(1, b.size() - 2);
            snprintf(cfg.hideAet, sizeof cfg.hideAet, "%s", b.c_str());
        } F("vr_world_scale", cfg.vrZoom); F("vr_zoom_speed", cfg.vrZoomSpeed);
        K("key_fast", cfg.keyFast); K("key_fov_in", cfg.keyFovIn); K("key_fov_out", cfg.keyFovOut);
    }
    fclose(f);
}

// ---------------------------------------------------------------------------
// game memory
// ---------------------------------------------------------------------------
struct Vec3 { float x, y, z; };

// camera data block written by the PV script (0x14CC2B590 in the current exe)
struct CamData {
    Vec3 position;   // +0x00
    Vec3 focus;      // +0x0C
    float roll;      // +0x18 degrees
    float fovY;      // +0x1C degrees
};

static CamData* g_cam = nullptr;

typedef void (*SetVec3Fn)(const Vec3*);
typedef void (*SetFloatFn)(float);
static SetVec3Fn  oSetPos = nullptr, oSetFocus = nullptr;
static SetFloatFn oSetRoll = nullptr, oSetFov = nullptr;
static volatile bool g_frozenCam = false;

static std::atomic<bool> g_active{false};

// last values the game itself requested (kept while we block it, used for reset / turning off)
static Vec3 g_gamePos, g_gameFocus;
static float g_gameRoll = 0, g_gameFov = 32.0f;
static bool g_gameSeen = false;

static std::atomic<uint32_t> g_cntSetPos{0};
static void NoteLogicHit();
static unsigned long g_setPosTid = 0;
static void hkSetPos(const Vec3* v)   { g_cntSetPos++; g_setPosTid = GetCurrentThreadId(); NoteLogicHit(); g_gamePos = *v; g_gameSeen = true; if (!g_active) oSetPos(v); }
static void hkSetFocus(const Vec3* v) { g_gameFocus = *v; if (!g_active) oSetFocus(v); }
static void hkSetRoll(float v)        { g_gameRoll = v; if (!g_active) oSetRoll(v); }
static void hkSetFov(float v)         { g_gameFov = v; if (!g_active) oSetFov(v); }

static uint8_t* RelCall(uint8_t* p) { // E8 rel32
    return p + 5 + *(int32_t*)(p + 1);
}

static bool MatchAt(const uint8_t* p, const char* pat, const char* mask) {
    for (size_t i = 0; mask[i]; i++)
        if (mask[i] == 'x' && p[i] != (uint8_t)pat[i]) return false;
    return true;
}

// Tail of the "apply camera keyframe" function (0x1402FAE00 + 0x10). The first
// 14 bytes of that function are overwritten by divaVR's hook, so we match after them.
static const char kPat[] =
    "\x49\x8D\x48\x10\xE8\x00\x00\x00\x00\xF3\x41\x0F\x10\x40\x1C\xF3\x0F\x59\x05\x00\x00\x00\x00\xE8\x00\x00\x00\x00"
    "\xF3\x41\x0F\x10\x40\x20\xF3\x0F\x59\x05\x00\x00\x00\x00\xE8\x00\x00\x00\x00\x41\x0F\xB6\x08\x49\x8D\x50\x24\xE8";
static const char kMask[] =
    "xxxxx????xxxxxxxxxx????x????"
    "xxxxxxxxxx????x????xxxxxxxxx";

static uint8_t* FindPattern() {
    uint8_t* known = (uint8_t*)0x1402FAE10;
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(known, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT &&
        MatchAt(known, kPat, kMask))
        return known;

    HMODULE exe = GetModuleHandleW(nullptr);
    MODULEINFO mi{};
    K32GetModuleInformation(GetCurrentProcess(), exe, &mi, sizeof mi);
    uint8_t* p = (uint8_t*)exe;
    uint8_t* end = p + mi.SizeOfImage;
    size_t plen = sizeof(kMask) - 1;
    while (p < end) {
        if (!VirtualQuery(p, &mbi, sizeof mbi)) break;
        uint8_t* rEnd = (uint8_t*)mbi.BaseAddress + mbi.RegionSize;
        bool readable = mbi.State == MEM_COMMIT &&
            (mbi.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_READONLY | PAGE_READWRITE)) &&
            !(mbi.Protect & PAGE_GUARD);
        if (readable && rEnd - p > (ptrdiff_t)plen) {
            for (uint8_t* q = p; q + plen < rEnd; q++)
                if (*q == 0x49 && MatchAt(q, kPat, kMask)) return q;
        }
        p = rEnd;
    }
    return nullptr;
}

static bool InstallGameHooks() {
    uint8_t* m = FindPattern();
    if (!m) { Log("[game] camera keyframe pattern not found - unsupported game version?"); return false; }
    uint8_t* setFocus = RelCall(m + 4);
    uint8_t* setFov   = RelCall(m + 0x17);
    uint8_t* setRoll  = RelCall(m + 0x2A);
    uint8_t* setPos   = setFocus - 0x20;
    // setPos: movsd xmm0,[rcx]; movsd [rip+disp],xmm0; mov eax,[rcx+8]; mov [rip+disp],eax; ret
    if (!MatchAt(setPos, "\xF2\x0F\x10\x01\xF2\x0F\x11\x05", "xxxxxxxx") ||
        !MatchAt(setFocus, "\xF2\x0F\x10\x01\xF2\x0F\x11\x05", "xxxxxxxx")) {
        Log("[game] setter layout mismatch"); return false;
    }
    g_cam = (CamData*)(setPos + 12 + *(int32_t*)(setPos + 8));
    uint8_t* focusDst = setFocus + 12 + *(int32_t*)(setFocus + 8);
    if (focusDst != (uint8_t*)&g_cam->focus) { Log("[game] focus offset mismatch"); return false; }
    Log("[game] camData=%p setPos=%p setFocus=%p setRoll=%p setFov=%p", g_cam, setPos, setFocus, setRoll, setFov);

    bool ok = true;
    ok &= MH_CreateHook(setPos,   (void*)hkSetPos,   (void**)&oSetPos)   == MH_OK;
    ok &= MH_CreateHook(setFocus, (void*)hkSetFocus, (void**)&oSetFocus) == MH_OK;
    ok &= MH_CreateHook(setRoll,  (void*)hkSetRoll,  (void**)&oSetRoll)  == MH_OK;
    ok &= MH_CreateHook(setFov,   (void*)hkSetFov,   (void**)&oSetFov)   == MH_OK;
    ok &= MH_EnableHook(MH_ALL_HOOKS) == MH_OK;
    Log("[game] setter hooks %s", ok ? "installed" : "FAILED");
    return ok;
}

// ---------------------------------------------------------------------------
// OpenXR (Quest controllers) - piggyback on divaVR's session
// ---------------------------------------------------------------------------
struct XrInput {
    float moveX = 0, moveY = 0;   // left stick
    float turnX = 0, turnY = 0;   // right stick
    bool  fast = false;           // either grip
    bool  toggle = false;         // right A
    bool  reset = false;          // left stick click
    bool  up = false, down = false; // left Y / left X
    bool  mode = false;           // right B
    bool  target = false;         // right stick click
    bool  valid = false;
    float headQ[4] = {0, 0, 0, 1}; // x y z w
    bool  headValid = false;
    float squeeze[2] = {0, 0}, trigger[2] = {0, 0};
    // tracking space, already scaled like the eyes (world scale): eye centre, eye orientation, hands
    float eyeC[3] = {0, 0, 0}, eyeSep = 0;
    bool  handValid[2] = {false, false};
    float handP[2][3] = {}, handQ[2][4] = {{0, 0, 0, 1}, {0, 0, 0, 1}};
};
static const float kDegF = 3.14159265f / 180.0f;
static std::mutex g_xrMutex;
static XrInput g_xrIn;

static XrInstance g_xrInstance = XR_NULL_HANDLE;
static XrSession  g_xrSession = XR_NULL_HANDLE;
static bool g_xrSetupDone = false, g_xrSetupFailed = false;
static bool g_xrHooksInstalled = false;
static XrActionSet g_set = XR_NULL_HANDLE;
static XrAction aMove, aTurn, aFast, aToggle, aReset, aMode, aUp, aDown, aTarget;
// Hand tracking for other mods (2026-11-29): grip pose + analog squeeze / trigger per hand.
static XrAction aHandPose = XR_NULL_HANDLE, aHandSqueeze = XR_NULL_HANDLE, aHandTrigger = XR_NULL_HANDLE;
static XrSpace g_handSpace[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
static XrPath pLeft, pRight;

static PFN_xrGetInstanceProcAddr pGetProcAddr = nullptr;
static PFN_xrPollEvent oPollEvent = nullptr;
static PFN_xrCreateSession oCreateSession = nullptr;
static PFN_xrBeginSession oBeginSession = nullptr;
static PFN_xrWaitFrame oWaitFrame = nullptr;
static PFN_xrLocateViews oLocateViews = nullptr;
static PFN_xrEndFrame oEndFrame = nullptr;
static PFN_xrEnumerateViewConfigurationViews oEnumViews = nullptr;
static std::atomic<bool> g_enumScaled{false};

// Real supersampling: divaVR sizes both the game's render target and its swapchains from
// recommendedImageRect{Width,Height}. Report a bigger recommended size.
static XrResult XRAPI_CALL hkEnumViews(XrInstance inst, XrSystemId sys, XrViewConfigurationType t,
                                       uint32_t cap, uint32_t* count, XrViewConfigurationView* v) {
    XrResult r = oEnumViews(inst, sys, t, cap, count, v);
    float k = cfg.vrRenderScale;
    if (XR_SUCCEEDED(r) && v && cap && count && fabsf(k - 1.f) > 1e-3f) {
        for (uint32_t i = 0; i < *count && i < cap; i++) {
            uint32_t w0 = v[i].recommendedImageRectWidth, h0 = v[i].recommendedImageRectHeight;
            uint32_t w = (uint32_t)lroundf(w0 * k), h = (uint32_t)lroundf(h0 * k);
            w = std::min(w, v[i].maxImageRectWidth); h = std::min(h, v[i].maxImageRectHeight);
            w &= ~3u; h &= ~3u;
            v[i].recommendedImageRectWidth = w; v[i].recommendedImageRectHeight = h;
            Log("[res] view %u: %ux%u -> %ux%u (max %ux%u)", i, w0, h0, w, h, v[i].maxImageRectWidth, v[i].maxImageRectHeight);
        }
        g_enumScaled = true;
    }
    return r;
}

// divaVR may already have read the resolution in its own Init (before our hook existed):
// scale its cached width/height (read by its game-side resolution hooks at render setup).
static void ScaleDivaVRCachedResolution() {
    float k = cfg.vrRenderScale;
    if (fabsf(k - 1.f) < 1e-3f || g_enumScaled) return;
    HMODULE m = GetModuleHandleW(L"divaVR.dll");
    if (!m) return;
    uint8_t* b = (uint8_t*)m;
    // sanity: "mov edx,[rip+..]" at RVA 0x3F104 must point at the width global (RVA 0x10E920)
    uint8_t* ins = b + 0x3F104;
    if (!(ins[0] == 0x8B && ins[1] == 0x15) || ins + 6 + *(int32_t*)(ins + 2) != b + 0x10E920) {
        Log("[res] divaVR layout not recognised - cached resolution left alone"); return;
    }
    uint32_t* w = (uint32_t*)(b + 0x10E920);
    uint32_t* h = (uint32_t*)(b + 0x10E990);
    if (!*w || !*h) { Log("[res] divaVR has no resolution yet - the enumerate hook will handle it"); return; }
    uint32_t w0 = *w, h0 = *h;
    *w = ((uint32_t)lroundf(w0 * k)) & ~3u;
    *h = ((uint32_t)lroundf(h0 * k)) & ~3u;
    Log("[res] divaVR cached resolution %ux%u -> %ux%u", w0, h0, *w, *h);
}
static std::atomic<float> g_vrZoom{1.0f};   // now: world scale
static XrVector3f g_origPos[4];
static uint32_t g_origCount = 0;
static XrVector3f g_pivot{0, 0, 0};

// Uniform zoom done by the compositor: divaVR submits one projection layer whose views carry the
// headset FOV. Widening the declared FOV (tan * k) makes the rendered image cover a larger angle,
// i.e. everything is magnified k times around each eye's straight-ahead axis and the edges
// (including any black border) are pushed out of view. divaVR itself is not modified.
static std::atomic<bool> g_pairStart{false};
static std::atomic<uint64_t> g_lastEndTick{0};
static std::atomic<uint32_t> g_cntEnd{0};
static std::atomic<uint32_t> g_cntEndTotal{0};
static XrResult XRAPI_CALL hkEndFrame(XrSession s, const XrFrameEndInfo* fi) {
    g_pairStart = true; g_lastEndTick = GetTickCount64(); g_cntEnd++; g_cntEndTotal++;
    static bool logged = false;
    if (!logged && fi && fi->layerCount) {
        logged = true;
        for (uint32_t i = 0; i < fi->layerCount; i++) {
            const XrCompositionLayerBaseHeader* L = fi->layers[i];
            Log("[zoom] layer %u type %d", i, L ? (int)L->type : -1);
            if (L && L->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                auto* P = (const XrCompositionLayerProjection*)L;
                for (uint32_t v = 0; v < P->viewCount; v++) {
                    const XrFovf& f = P->views[v].fov;
                    const XrRect2Di& r = P->views[v].subImage.imageRect;
                    Log("[zoom]   view %u fov L%.1f R%.1f U%.1f D%.1f deg, rect %d,%d %dx%d, array %u", v,
                        f.angleLeft / kDegF, f.angleRight / kDegF, f.angleUp / kDegF, f.angleDown / kDegF,
                        r.offset.x, r.offset.y, r.extent.width, r.extent.height, P->views[v].subImage.imageArrayIndex);
                }
            }
        }
    }
    float k = g_vrZoom.load();
    if (!fi || fabsf(k - 1.f) < 1e-4f || !g_origCount || fi->layerCount > 16) return oEndFrame(s, fi);

    XrFrameEndInfo info = *fi;
    const XrCompositionLayerBaseHeader* layers[16];
    XrCompositionLayerProjection proj[16];
    XrCompositionLayerProjectionView views[16][4];
    for (uint32_t i = 0; i < fi->layerCount; i++) {
        layers[i] = fi->layers[i];
        if (!layers[i] || layers[i]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
        proj[i] = *(const XrCompositionLayerProjection*)layers[i];
        if (proj[i].viewCount > 4) continue;
        for (uint32_t v = 0; v < proj[i].viewCount; v++) {
            views[i][v] = proj[i].views[v];
            if (v < g_origCount) views[i][v].pose.position = g_origPos[v];   // real eye positions for the compositor
        }
        proj[i].views = views[i];
        layers[i] = (const XrCompositionLayerBaseHeader*)&proj[i];
    }
    info.layers = layers;
    return oEndFrame(s, &info);
}

template <class T> static T XrFn(const char* name) {
    PFN_xrVoidFunction f = nullptr;
    if (pGetProcAddr && g_xrInstance) pGetProcAddr(g_xrInstance, name, &f);
    return (T)f;
}

static bool SetupActions() {
    auto xrStringToPath_ = XrFn<PFN_xrStringToPath>("xrStringToPath");
    auto xrCreateActionSet_ = XrFn<PFN_xrCreateActionSet>("xrCreateActionSet");
    auto xrCreateAction_ = XrFn<PFN_xrCreateAction>("xrCreateAction");
    auto xrSuggest_ = XrFn<PFN_xrSuggestInteractionProfileBindings>("xrSuggestInteractionProfileBindings");
    auto xrAttach_ = XrFn<PFN_xrAttachSessionActionSets>("xrAttachSessionActionSets");
    if (!xrStringToPath_ || !xrCreateActionSet_ || !xrCreateAction_ || !xrSuggest_ || !xrAttach_) {
        Log("[xr] missing action functions"); return false;
    }
    auto P = [&](const char* s) { XrPath p = XR_NULL_PATH; xrStringToPath_(g_xrInstance, s, &p); return p; };
    pLeft = P("/user/hand/left"); pRight = P("/user/hand/right");

    XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy(si.actionSetName, "freecamvr");
    strcpy(si.localizedActionSetName, "FreeCamVR");
    XrResult r = xrCreateActionSet_(g_xrInstance, &si, &g_set);
    if (XR_FAILED(r)) { Log("[xr] xrCreateActionSet %d", r); return false; }

    XrPath hands[2] = {pLeft, pRight};
    auto A = [&](XrAction& out, const char* name, XrActionType t, bool perHand = false) {
        XrActionCreateInfo ai{XR_TYPE_ACTION_CREATE_INFO};
        ai.actionType = t;
        if (perHand) { ai.countSubactionPaths = 2; ai.subactionPaths = hands; }
        strcpy(ai.actionName, name);
        strcpy(ai.localizedActionName, name);
        XrResult rr = xrCreateAction_(g_set, &ai, &out);
        if (XR_FAILED(rr)) Log("[xr] xrCreateAction %s %d", name, rr);
        return XR_SUCCEEDED(rr);
    };
    bool ok = A(aMove, "move", XR_ACTION_TYPE_VECTOR2F_INPUT) && A(aTurn, "turn", XR_ACTION_TYPE_VECTOR2F_INPUT) &&
              A(aFast, "fast", XR_ACTION_TYPE_FLOAT_INPUT) && A(aToggle, "toggle", XR_ACTION_TYPE_BOOLEAN_INPUT) &&
              A(aReset, "reset", XR_ACTION_TYPE_BOOLEAN_INPUT) && A(aMode, "mode", XR_ACTION_TYPE_BOOLEAN_INPUT) &&
              A(aUp, "up", XR_ACTION_TYPE_BOOLEAN_INPUT) && A(aDown, "down", XR_ACTION_TYPE_BOOLEAN_INPUT) &&
              A(aTarget, "target", XR_ACTION_TYPE_BOOLEAN_INPUT);
    if (!ok) return false;
    bool handsOk = A(aHandPose, "hand_pose", XR_ACTION_TYPE_POSE_INPUT, true) &&
                   A(aHandSqueeze, "hand_squeeze", XR_ACTION_TYPE_FLOAT_INPUT, true) &&
                   A(aHandTrigger, "hand_trigger", XR_ACTION_TYPE_FLOAT_INPUT, true);
    if (!handsOk) aHandPose = aHandSqueeze = aHandTrigger = XR_NULL_HANDLE;

    XrActionSuggestedBinding b[] = {
        {aMove, P("/user/hand/left/input/thumbstick")},
        {aTurn, P("/user/hand/right/input/thumbstick")},
        // aFast (move faster) intentionally unbound for now (2026-11-29: grip = grab in the interaction mod)
        {aToggle, P("/user/hand/right/input/a/click")},
        {aMode, P("/user/hand/right/input/b/click")},
        {aUp, P("/user/hand/left/input/y/click")},
        {aDown, P("/user/hand/left/input/x/click")},
        {aReset, P("/user/hand/left/input/thumbstick/click")},
        {aTarget, P("/user/hand/right/input/thumbstick/click")},
        {aHandPose, P("/user/hand/left/input/grip/pose")},
        {aHandPose, P("/user/hand/right/input/grip/pose")},
        {aHandSqueeze, P("/user/hand/left/input/squeeze/value")},
        {aHandSqueeze, P("/user/hand/right/input/squeeze/value")},
        {aHandTrigger, P("/user/hand/left/input/trigger/value")},
        {aHandTrigger, P("/user/hand/right/input/trigger/value")},
    };
    XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    sb.interactionProfile = P("/interaction_profiles/oculus/touch_controller");
    sb.suggestedBindings = b;
    sb.countSuggestedBindings = sizeof(b) / sizeof(b[0]) - (aHandPose ? 0 : 6);
    r = xrSuggest_(g_xrInstance, &sb);
    Log("[xr] suggest touch bindings: %d", r);
    if (XR_FAILED(r)) return false;

    XrSessionActionSetsAttachInfo at{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    at.countActionSets = 1;
    at.actionSets = &g_set;
    r = xrAttach_(g_xrSession, &at);
    Log("[xr] attach action set: %d", r);
    if (XR_SUCCEEDED(r) && aHandPose) {
        auto xrCreateActionSpace_ = XrFn<PFN_xrCreateActionSpace>("xrCreateActionSpace");
        for (int h = 0; h < 2 && xrCreateActionSpace_; h++) {
            XrActionSpaceCreateInfo ci{XR_TYPE_ACTION_SPACE_CREATE_INFO};
            ci.action = aHandPose;
            ci.subactionPath = hands[h];
            ci.poseInActionSpace.orientation.w = 1.f;
            XrResult rs = xrCreateActionSpace_(g_xrSession, &ci, &g_handSpace[h]);
            Log("[hands] %s grip space: %d", h ? "right" : "left", rs);
        }
    }
    return XR_SUCCEEDED(r);
}

static void PollActions() {
    static auto xrSync_ = XrFn<PFN_xrSyncActions>("xrSyncActions");
    static auto xrV2_ = XrFn<PFN_xrGetActionStateVector2f>("xrGetActionStateVector2f");
    static auto xrF_ = XrFn<PFN_xrGetActionStateFloat>("xrGetActionStateFloat");
    static auto xrB_ = XrFn<PFN_xrGetActionStateBoolean>("xrGetActionStateBoolean");
    if (!xrSync_ || !xrV2_ || !xrF_ || !xrB_) return;

    XrActiveActionSet aas{g_set, XR_NULL_PATH};
    XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
    sync.countActiveActionSets = 1;
    sync.activeActionSets = &aas;
    XrResult r = xrSync_(g_xrSession, &sync);
    if (XR_FAILED(r)) return; // e.g. session not focused yet

    auto V = [&](XrAction a, float& x, float& y) {
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO}; gi.action = a;
        XrActionStateVector2f s{XR_TYPE_ACTION_STATE_VECTOR2F};
        if (XR_SUCCEEDED(xrV2_(g_xrSession, &gi, &s)) && s.isActive) { x = s.currentState.x; y = s.currentState.y; }
        else { x = y = 0; }
    };
    auto Bo = [&](XrAction a) {
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO}; gi.action = a;
        XrActionStateBoolean s{XR_TYPE_ACTION_STATE_BOOLEAN};
        return XR_SUCCEEDED(xrB_(g_xrSession, &gi, &s)) && s.isActive && s.currentState;
    };
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO}; gi.action = aFast;
    XrActionStateFloat fs{XR_TYPE_ACTION_STATE_FLOAT};
    bool fast = XR_SUCCEEDED(xrF_(g_xrSession, &gi, &fs)) && fs.isActive && fs.currentState > 0.5f;

    std::lock_guard<std::mutex> lk(g_xrMutex);
    V(aMove, g_xrIn.moveX, g_xrIn.moveY);
    V(aTurn, g_xrIn.turnX, g_xrIn.turnY);
    g_xrIn.fast = fast;
    g_xrIn.toggle = Bo(aToggle);
    g_xrIn.reset = Bo(aReset);
    g_xrIn.mode = Bo(aMode);
    g_xrIn.up = Bo(aUp);
    g_xrIn.down = Bo(aDown);
    g_xrIn.target = Bo(aTarget);
    g_xrIn.valid = true;
    if (aHandSqueeze && aHandTrigger) {
        XrPath hands[2] = {pLeft, pRight};
        for (int h = 0; h < 2; h++) {
            XrActionStateGetInfo hg{XR_TYPE_ACTION_STATE_GET_INFO}; hg.subactionPath = hands[h];
            XrActionStateFloat st{XR_TYPE_ACTION_STATE_FLOAT};
            hg.action = aHandSqueeze;
            g_xrIn.squeeze[h] = XR_SUCCEEDED(xrF_(g_xrSession, &hg, &st)) && st.isActive ? st.currentState : 0.f;
            hg.action = aHandTrigger; st = {XR_TYPE_ACTION_STATE_FLOAT};
            g_xrIn.trigger[h] = XR_SUCCEEDED(xrF_(g_xrSession, &hg, &st)) && st.isActive ? st.currentState : 0.f;
        }
    }
}

static XrResult XRAPI_CALL hkPollEvent(XrInstance instance, XrEventDataBuffer* ev) {
    if (!g_xrInstance) { g_xrInstance = instance; Log("[xr] instance captured (poll)"); }
    return oPollEvent(instance, ev);
}
static XrResult XRAPI_CALL hkCreateSession(XrInstance instance, const XrSessionCreateInfo* ci, XrSession* s) {
    XrResult r = oCreateSession(instance, ci, s);
    if (XR_SUCCEEDED(r)) { g_xrInstance = instance; g_xrSession = *s; Log("[xr] session created"); }
    return r;
}
static XrResult XRAPI_CALL hkBeginSession(XrSession s, const XrSessionBeginInfo* bi) {
    g_xrSession = s;
    return oBeginSession(s, bi);
}
static std::atomic<int64_t> g_dispPeriodNs{0};
static double g_waitMsSum = 0; static uint32_t g_waitN = 0; static double g_waitMsMax = 0;
static double QpcMs() { static LARGE_INTEGER f = {}; if (!f.QuadPart) QueryPerformanceFrequency(&f); LARGE_INTEGER c; QueryPerformanceCounter(&c); return c.QuadPart * 1000.0 / f.QuadPart; }
static XrResult XRAPI_CALL hkWaitFrame(XrSession s, const XrFrameWaitInfo* wi, XrFrameState* fs) {
    if (!g_xrSession) g_xrSession = s;
    if (!g_xrSetupDone && !g_xrSetupFailed && g_xrInstance && g_xrSession) {
        if (SetupActions()) { g_xrSetupDone = true; Log("[xr] Quest controller input ready"); }
        else { g_xrSetupFailed = true; Log("[xr] controller setup failed, keyboard only"); }
    }
    if (g_xrSetupDone) PollActions();
    double t0 = QpcMs();
    XrResult r = oWaitFrame(s, wi, fs);
    double w = QpcMs() - t0;
    g_waitMsSum += w; g_waitN++; if (w > g_waitMsMax) g_waitMsMax = w;
    if (XR_SUCCEEDED(r) && fs) g_dispPeriodNs = fs->predictedDisplayPeriod;
    return r;
}
static XrResult XRAPI_CALL hkLocateViews(XrSession s, const XrViewLocateInfo* li, XrViewState* vs,
                                         uint32_t cap, uint32_t* count, XrView* views) {
    XrResult r = oLocateViews(s, li, vs, cap, count, views);
    if (XR_SUCCEEDED(r) && views && cap >= 1 && (vs->viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) {
        std::lock_guard<std::mutex> lk(g_xrMutex);
        const XrQuaternionf& q = views[0].pose.orientation;
        g_xrIn.headQ[0] = q.x; g_xrIn.headQ[1] = q.y; g_xrIn.headQ[2] = q.z; g_xrIn.headQ[3] = q.w;
        g_xrIn.headValid = true;
    }
    // World scale: divaVR builds each eye's camera from these eye positions (it averages them for
    // the head and offsets each eye from it). Shrinking eye separation and head motion by 1/k makes
    // the world look k times bigger with natural convergence and 1:1 head rotation.
    // The real positions are put back into the submitted layer in hkEndFrame.
    g_origCount = 0;
    if (XR_SUCCEEDED(r) && views && count && *count <= 4 && (vs->viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT)) {
        uint32_t n = *count;
        XrVector3f c{0, 0, 0};
        for (uint32_t v = 0; v < n; v++) {
            g_origPos[v] = views[v].pose.position;
            c.x += g_origPos[v].x / n; c.y += g_origPos[v].y / n; c.z += g_origPos[v].z / n;
        }
        g_origCount = n;
        float k = g_vrZoom.load();
        static float pivotK = -1;
        if (k != pivotK) {   // re-pivot on the current head so changing the scale never moves you
            // keep the current scaled head position continuous: newPivot chosen so c' stays put
            if (pivotK > 0) {
                XrVector3f cOld{g_pivot.x + (c.x - g_pivot.x) / pivotK, g_pivot.y + (c.y - g_pivot.y) / pivotK,
                                g_pivot.z + (c.z - g_pivot.z) / pivotK};
                float a = 1.f - 1.f / k;   // solve cOld = P + (c - P)/k  ->  P = (cOld - c/k) / (1 - 1/k)
                if (fabsf(a) > 1e-4f) g_pivot = {(cOld.x - c.x / k) / a, (cOld.y - c.y / k) / a, (cOld.z - c.z / k) / a};
                else g_pivot = c;
            } else g_pivot = c;
            pivotK = k;
        }
        if (fabsf(k - 1.f) > 1e-4f)
            for (uint32_t v = 0; v < n; v++) {
                XrVector3f& pp = views[v].pose.position;
                pp.x = g_pivot.x + (pp.x - g_pivot.x) / k;
                pp.y = g_pivot.y + (pp.y - g_pivot.y) / k;
                pp.z = g_pivot.z + (pp.z - g_pivot.z) / k;
            }
        // hands, in the same space at the same time, scaled the same way
        static auto xrLocateSpace_ = XrFn<PFN_xrLocateSpace>("xrLocateSpace");
        std::lock_guard<std::mutex> lk(g_xrMutex);
        XrVector3f e{0, 0, 0};
        for (uint32_t v = 0; v < n; v++) { e.x += views[v].pose.position.x / n; e.y += views[v].pose.position.y / n; e.z += views[v].pose.position.z / n; }
        g_xrIn.eyeC[0] = e.x; g_xrIn.eyeC[1] = e.y; g_xrIn.eyeC[2] = e.z;
        if (n >= 2) {
            float dx = views[0].pose.position.x - views[1].pose.position.x, dy = views[0].pose.position.y - views[1].pose.position.y,
                  dz = views[0].pose.position.z - views[1].pose.position.z;
            g_xrIn.eyeSep = sqrtf(dx * dx + dy * dy + dz * dz);
        }
        for (int h = 0; h < 2; h++) {
            g_xrIn.handValid[h] = false;
            if (!xrLocateSpace_ || !g_handSpace[h] || !li) continue;
            XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
            if (XR_FAILED(xrLocateSpace_(g_handSpace[h], li->space, li->displayTime, &loc))) continue;
            const XrSpaceLocationFlags need = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
            if ((loc.locationFlags & need) != need) continue;
            XrVector3f hp = loc.pose.position;
            if (fabsf(k - 1.f) > 1e-4f) {
                hp.x = g_pivot.x + (hp.x - g_pivot.x) / k; hp.y = g_pivot.y + (hp.y - g_pivot.y) / k; hp.z = g_pivot.z + (hp.z - g_pivot.z) / k;
            }
            g_xrIn.handP[h][0] = hp.x; g_xrIn.handP[h][1] = hp.y; g_xrIn.handP[h][2] = hp.z;
            g_xrIn.handQ[h][0] = loc.pose.orientation.x; g_xrIn.handQ[h][1] = loc.pose.orientation.y;
            g_xrIn.handQ[h][2] = loc.pose.orientation.z; g_xrIn.handQ[h][3] = loc.pose.orientation.w;
            g_xrIn.handValid[h] = true;
        }
    }
    return r;
}

static void TryInstallXrHooks() {
    if (g_xrHooksInstalled) return;
    HMODULE xr = GetModuleHandleW(L"openxr_loader.dll");
    if (!xr) return; // divaVR not loaded (yet) - retried every frame
    g_xrHooksInstalled = true;
    pGetProcAddr = (PFN_xrGetInstanceProcAddr)GetProcAddress(xr, "xrGetInstanceProcAddr");
    struct { const char* n; void* d; void** o; } hooks[] = {
        {"xrPollEvent", (void*)hkPollEvent, (void**)&oPollEvent},
        {"xrCreateSession", (void*)hkCreateSession, (void**)&oCreateSession},
        {"xrBeginSession", (void*)hkBeginSession, (void**)&oBeginSession},
        {"xrWaitFrame", (void*)hkWaitFrame, (void**)&oWaitFrame},
        {"xrLocateViews", (void*)hkLocateViews, (void**)&oLocateViews},
        {"xrEndFrame", (void*)hkEndFrame, (void**)&oEndFrame},
        {"xrEnumerateViewConfigurationViews", (void*)hkEnumViews, (void**)&oEnumViews},
    };
    for (auto& h : hooks) {
        void* t = (void*)GetProcAddress(xr, h.n);
        MH_STATUS st = t ? MH_CreateHook(t, h.d, h.o) : MH_ERROR_FUNCTION_NOT_FOUND;
        if (st == MH_OK) st = MH_EnableHook(t);
        Log("[xr] hook %s: %s", h.n, MH_StatusToString(st));
    }
}

// ---------------------------------------------------------------------------
// character bone finder
//   rob_chara_bone_data::node_vec is an array of RobNode { const char* name; mat4* mat; RobNode* parent; ... }
//   (layout from korenkonder's ReDIVA). node 0 is "n_hara_cp". mat is the bone's world matrix,
//   translation in row 3. We find these arrays at runtime by scanning the heap, so no
//   hard-coded addresses are needed.
// ---------------------------------------------------------------------------
struct BoneTarget { uintptr_t node; uintptr_t nameAddr; int matOff; bool inl; };
static std::mutex g_tgtMutex;
static std::vector<BoneTarget> g_targets;
static std::atomic<bool> g_scanning{false};
static std::atomic<int> g_targetIdx{0};
static DWORD g_lastScanTick = 0;

static bool RPM(uintptr_t a, void* out, size_t n) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), (LPCVOID)a, out, n, &got) && got == n;
}
static bool ReadStr(uintptr_t a, char* out, size_t n) {
    if (!RPM(a, out, n)) return false;
    out[n - 1] = 0;
    return true;
}

static void ForEachHeapChunk(const std::function<void(uintptr_t, const uint8_t*, size_t)>& fn, bool allReadable = false) {
    static std::vector<uint8_t> buf(4 << 20);
    uintptr_t a = 0x10000;
    MEMORY_BASIC_INFORMATION mbi;
    while (a < 0x7FFFFFFF0000ull && VirtualQuery((LPCVOID)a, &mbi, sizeof mbi)) {
        uintptr_t base = (uintptr_t)mbi.BaseAddress, end = base + mbi.RegionSize;
        bool take = mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE;
        if (allReadable && mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
            (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
            take = true;
        if (take) {
            for (uintptr_t c = base; c < end; c += buf.size() - 64) {
                size_t n = std::min<size_t>(buf.size(), end - c);
                SIZE_T got = 0;
                if (ReadProcessMemory(GetCurrentProcess(), (LPCVOID)c, buf.data(), n, &got) && got >= 16)
                    fn(c, buf.data(), got);
                if (n < buf.size()) break;
            }
        }
        a = end;
    }
}

static int FindNodeByName(uintptr_t base, size_t stride, const char* name, int maxNodes) {
    char nm[32];
    for (int i = 0; i < maxNodes; i++) {
        uintptr_t np = 0;
        if (!RPM(base + i * stride, &np, 8) || !np) return -1;
        if (!ReadStr(np, nm, sizeof nm)) return -1;
        if (!strcmp(nm, name)) return i;
    }
    return -1;
}

// world matrix check; translation in row 3 (or column 3 if stored transposed)
static bool PlausibleMat(const float* m, Vec3& out) {
    for (int i = 0; i < 16; i++) if (!std::isfinite(m[i])) return false;
    if (fabsf(m[15] - 1.f) > 1e-3f) return false;
    for (int r = 0; r < 3; r++) {
        float l = sqrtf(m[r * 4] * m[r * 4] + m[r * 4 + 1] * m[r * 4 + 1] + m[r * 4 + 2] * m[r * 4 + 2]);
        if (l < 0.3f || l > 3.f) return false;
    }
    if (fabsf(m[3]) + fabsf(m[7]) + fabsf(m[11]) < 1e-4f) out = {m[12], m[13], m[14]};
    else if (fabsf(m[12]) + fabsf(m[13]) + fabsf(m[14]) < 1e-4f) out = {m[3], m[7], m[11]};
    else return false;
    return fabsf(out.x) < 200 && fabsf(out.y) < 200 && fabsf(out.z) < 200;
}
static bool ReadTargetPos(const BoneTarget& t, Vec3& out) {
    float m[16];
    uintptr_t mp = t.node + t.matOff;
    if (!t.inl && (!RPM(t.node + t.matOff, &mp, 8) || !mp)) return false;
    return RPM(mp, m, sizeof m) && PlausibleMat(m, out);
}
static bool NameAt(uintptr_t a, char* nm, size_t n) {
    uintptr_t np = 0;
    if (!RPM(a, &np, 8) || np < 0x10000) return false;
    if (!ReadStr(np, nm, n)) return false;
    for (size_t i = 0; nm[i]; i++) if (nm[i] < 0x20 || nm[i] > 0x7e) return false;
    return nm[0] != 0;
}
static bool BoneName(uintptr_t a, char* nm, size_t n) {
    if (!NameAt(a, nm, n)) return false;
    size_t l = strlen(nm);
    if (l < 3 || l > 28) return false;
    bool us = false;
    for (size_t i = 0; i < l; i++) {
        char ch = nm[i];
        if (ch == '_') us = true;
        else if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9'))) return false;
    }
    return us;
}
static void DumpCandidate(uintptr_t c) {
    uint64_t q[48];
    if (!RPM(c, q, sizeof q)) { Log("[dump] %p unreadable", (void*)c); return; }
    Log("[dump] ---- %p", (void*)c);
    for (int i = 0; i < 48; i++) {
        char nm[24] = "";
        char note[96] = "";
        float f[16]; Vec3 v;
        if (q[i] > 0x10000 && q[i] < 0x7FFFFFFF0000ull) {
            if (NameAt(c + i * 8, nm, sizeof nm) && strlen(nm) >= 3) snprintf(note, sizeof note, " -> \"%s\"", nm);
            else if (RPM((uintptr_t)q[i], f, sizeof f) && PlausibleMat(f, v)) snprintf(note, sizeof note, " -> mat t=(%.2f %.2f %.2f)", v.x, v.y, v.z);
        }
        float a = 0, b2 = 0; memcpy(&a, &q[i], 4); memcpy(&b2, (char*)&q[i] + 4, 4);
        Log("[dump] +%03x %016llx  f(%g, %g)%s", i * 8, (unsigned long long)q[i], a, b2, note);
    }
}

static void ScanBones() {
    DWORD t0 = GetTickCount();
    // pass 1: strings "n_hara_cp\0"
    static const char key[] = "n_hara_cp";
    std::vector<uintptr_t> strs;
    ForEachHeapChunk([&](uintptr_t va, const uint8_t* p, size_t n) {
        const uint8_t* q = p;
        const uint8_t* e = p + n - sizeof key;
        while (q < e && strs.size() < 512) {
            q = (const uint8_t*)memchr(q, 'n', e - q);
            if (!q) break;
            if (!memcmp(q, key, sizeof key) && (q == p || q[-1] < 0x20 || q[-1] > 0x7e))
                strs.push_back(va + (q - p));
            q++;
        }
    }, true);
    std::sort(strs.begin(), strs.end());
    strs.erase(std::unique(strs.begin(), strs.end()), strs.end());
    if (strs.empty()) { Log("[lock] scan: no bone name strings (no character loaded?) %lums", GetTickCount() - t0); return; }
    uintptr_t lo = strs.front(), hi = strs.back();
    // pass 2: pointers to those strings = RobNode::name of node 0
    std::vector<uintptr_t> cands;
    ForEachHeapChunk([&](uintptr_t va, const uint8_t* p, size_t n) {
        size_t start = (8 - (va & 7)) & 7;
        for (size_t i = start; i + 8 <= n; i += 8) {
            uint64_t v = *(const uint64_t*)(p + i);
            if (v < lo || v > hi) continue;
            if (std::binary_search(strs.begin(), strs.end(), (uintptr_t)v) && cands.size() < 4096)
                cands.push_back(va + i);
        }
    });
    std::sort(cands.begin(), cands.end());
    cands.erase(std::unique(cands.begin(), cands.end()), cands.end());
    // validate: arrays of nodes carrying a bone name (pointer, or inline chars) at a fixed stride.
    // No assumption on node size / order / where the matrix is: all detected.
    std::vector<BoneTarget> found;
    static int diagLines = 0;
    int rejStride = 0, rejBone = 0, rejMat = 0;
    char nm[32], nm0[32];
    struct Cand { uintptr_t c; bool inl; };
    std::vector<Cand> all;
    for (uintptr_t c : cands) all.push_back({c, false});
    for (uintptr_t c : strs) all.push_back({c, true});
    auto Elem = [&](uintptr_t a, bool inl, char* out) {
        if (!inl) return BoneName(a, out, 32);
        if (!ReadStr(a, out, 32)) return false;
        size_t l = strlen(out);
        if (l < 3 || l > 28) return false;
        bool us = false;
        for (size_t i = 0; i < l; i++) {
            char ch = out[i];
            if (ch == '_') us = true;
            else if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9'))) return false;
        }
        return us;
    };
    for (auto& cd : all) {
        uintptr_t c = cd.c;
        if (!Elem(c, cd.inl, nm0)) { rejStride++; continue; }
        size_t st = 0;
        for (size_t o = 0x18; o <= 0x800 && !st; o += 8) {
            if (!Elem(c + o, cd.inl, nm) || !strcmp(nm, nm0)) continue;
            int okc = 0;
            for (int i = 2; i < 14; i++) okc += Elem(c + i * o, cd.inl, nm);
            if (okc >= 12) st = o;
        }
        if (!st) {
            rejStride++;
            if (cd.inl && diagLines < 60) {   // what surrounds this name string?
                diagLines++;
                std::string line;
                char tmp[96]; float f[16]; Vec3 v; uint64_t q;
                for (int o = -0x80; o <= 0x400 && line.size() < 900; o += 8) {
                    if (o == 0) continue;
                    if (Elem(c + o, true, nm)) snprintf(tmp, sizeof tmp, " %+d:'%s'", o, nm);
                    else if (!RPM(c + o, &q, 8) || q < 0x10000 || q > 0x7FFFFFFF0000ull) continue;
                    else if (BoneName(c + o, nm, sizeof nm)) snprintf(tmp, sizeof tmp, " %+d:\"%s\"", o, nm);
                    else if (RPM((uintptr_t)q, f, sizeof f) && PlausibleMat(f, v)) snprintf(tmp, sizeof tmp, " %+d:M(%.2f,%.2f,%.2f)", o, v.x, v.y, v.z);
                    else continue;
                    line += tmp;
                }
                MEMORY_BASIC_INFORMATION mbi{};
                VirtualQuery((LPCVOID)c, &mbi, sizeof mbi);
                Log("[diag] str %p type=%lx prot=%lx%s", (void*)c, mbi.Type, mbi.Protect, line.c_str());
            }
            continue;
        }
        int bi = -1;
        const char* want[] = {cfg.lockBone, "j_kao_wj", "kl_kubi"};
        for (const char* w : want) {
            for (int i = 0; i < 300 && bi < 0; i++) {
                if (!Elem(c + i * st, cd.inl, nm)) break;
                if (!strcmp(nm, w)) bi = i;
            }
            if (bi >= 0) break;
        }
        if (bi < 0) { rejBone++; continue; }
        uintptr_t node = c + bi * st;
        BoneTarget t{node, 0, 0, false};
        bool have = false;
        RPM(node, &t.nameAddr, 8);
        Vec3 pos{};
        for (int pass = 0; pass < 2 && !have; pass++) {
            int lo = pass == 0 ? 8 : -(int)st + 8, hi = pass == 0 ? (int)st : 0;
            for (int o = lo; o + 8 <= hi && !have; o += 8) {                 // pointer to matrix
                BoneTarget tt{node, t.nameAddr, o, false};
                if (ReadTargetPos(tt, pos) && fabsf(pos.x) + fabsf(pos.y) + fabsf(pos.z) > 0.05f) { t = tt; have = true; }
            }
            for (int o = lo; o + 64 <= hi && !have; o += 4) {                // matrix stored inline
                BoneTarget tt{node, t.nameAddr, o, true};
                if (ReadTargetPos(tt, pos) && fabsf(pos.x) + fabsf(pos.y) + fabsf(pos.z) > 0.05f) { t = tt; have = true; }
            }
        }
        if (!have) {
            rejMat++;
            if (diagLines < 60) { diagLines++; Log("[diag] %s-name array %p stride 0x%zx bone %d: no matrix in node", cd.inl ? "inline" : "ptr", (void*)c, st, bi); }
            continue;
        }
        bool dup = false;
        for (auto& f : found) { Vec3 fp; if (ReadTargetPos(f, fp) && fabsf(fp.x - pos.x) + fabsf(fp.y - pos.y) + fabsf(fp.z - pos.z) < 1e-3f) dup = true; }
        Log("[lock] %s nodes=%p (%s names) stride=0x%zx bone=%d mat@%+d%s pos=(%.2f, %.2f, %.2f)", dup ? "dup" : "character",
            (void*)c, cd.inl ? "inline" : "ptr", st, bi, t.matOff, t.inl ? " inline" : " ptr", pos.x, pos.y, pos.z);
        if (!dup) found.push_back(t);
    }
    Log("[lock] rejected: %d no-stride, %d no-bone, %d no-matrix", rejStride, rejBone, rejMat);
    Log("[lock] scan: %zu name strings, %zu pointers, %zu characters, %lums",
        strs.size(), cands.size(), found.size(), GetTickCount() - t0);
    std::lock_guard<std::mutex> lk(g_tgtMutex);
    g_targets = found;
    if (g_targetIdx >= (int)g_targets.size()) g_targetIdx = 0;
}

static void RequestScan() {}   // heap scan retired: the game's own accessors are used instead

// ---- character bones through the game's own functions ----------------------
// Addresses from korenkonder's MMPlusMods (MMPlusModsShared/rob/rob.cpp), verified against this exe:
//   0x1404EF0F0 get_rob_chara_smth()                      -> manager
//   0x1404EF3C0 rob_chara_array_get(manager, id)          -> rob_chara* or null   (array 0x14175D750, 6 x 0x8118)
//   0x1404EF4F0 rob_chara_array_check_visibility(manager, id)
//   0x1404E2330 rob_chara_get_bone_data_mat(rob, bone)    -> const mat4* (world matrix of the bone)
typedef size_t (*RobSmthFn)();
typedef void* (*RobGetFn)(size_t, int);
typedef bool (*RobVisFn)(size_t, int);
typedef const float* (*RobMatFn)(void*, int);
static RobSmthFn robSmth = (RobSmthFn)0x1404EF0F0;
static RobGetFn robGet = (RobGetFn)0x1404EF3C0;
static RobVisFn robVis = (RobVisFn)0x1404EF4F0;
static RobMatFn robMat = (RobMatFn)0x1404E2330;
static bool g_robOk = false;
static int g_boneIdx = 0x0C;

static bool InitRob() {
    static const struct { uintptr_t a; const char* b; size_t n; } chk[] = {
        {0x1404EF0F0, "\x48\x8D\x05", 3},
        {0x1404EF3C0, "\x48\x83\xEC\x28\xE8", 5},
        {0x1404EF4F0, "\x48\x83\xEC\x28\xE8", 5},
        {0x1404E2330, "\x48\x8B\x49\x28\xE9", 5},
    };
    for (auto& c : chk) {
        uint8_t buf[8];
        if (!RPM(c.a, buf, c.n) || memcmp(buf, c.b, c.n)) { Log("[lock] game function at %p does not match - unsupported game version", (void*)c.a); return false; }
    }
    static const struct { const char* n; int i; } bones[] = {
        {"n_hara_cp", 0x00}, {"n_hara", 0x04}, {"cl_mune", 0x05}, {"kl_kubi", 0x0A}, {"n_kao", 0x0B},
        {"cl_kao", 0x0C}, {"j_kao_wj", 0x0D}, {"face_root", 0x0F},
    };
    bool named = false;
    for (auto& b : bones) if (!strcmp(cfg.lockBone, b.n)) { g_boneIdx = b.i; named = true; }
    if (!named) {
        char* end = nullptr;
        long v = strtol(cfg.lockBone, &end, 0);
        if (end != cfg.lockBone && v >= 0 && v < 400) g_boneIdx = (int)v;
        else Log("[lock] unknown lock_bone '%s', using cl_kao", cfg.lockBone);
    }
    Log("[lock] using game accessors, bone index 0x%x (%s)", g_boneIdx, cfg.lockBone);
    return true;
}

static int VisibleCharas(int* ids) {
    int n = 0;
    size_t m = robSmth();
    for (int i = 0; i < 6; i++)
        if (robGet(m, i) && robVis(m, i)) ids[n++] = i;
    return n;
}

static bool CharaBonePos(int id, Vec3& out) {
    void* rob = robGet(robSmth(), id);
    if (!rob) return false;
    const float* mp = robMat(rob, g_boneIdx);
    float m[16];
    static int warn = 0;
    if (!mp || !RPM((uintptr_t)mp, m, sizeof m)) { if (warn < 5) { warn++; Log("[lock] slot %d: no matrix (ptr %p)", id, (void*)mp); } return false; }
    if (PlausibleMat(m, out)) return true;
    if (warn < 5) {
        warn++;
        Log("[lock] slot %d: odd matrix [%g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g]", id,
            m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
    }
    return false;
}

static int g_lockedId = -1;
// current locked bone position; false if no character is on stage
static bool GetLockTarget(Vec3& out) {
    if (!g_robOk) return false;
    int ids[6];
    int n = VisibleCharas(ids);
    static int lastN = -1;
    if (n != lastN) { Log("[lock] %d character(s) on stage", n); lastN = n; }
    if (!n) { g_lockedId = -1; return false; }
    int id = ids[g_targetIdx % n];
    if (!CharaBonePos(id, out)) return false;
    if (id != g_lockedId) { g_lockedId = id; Log("[lock] locked on chara slot %d at (%.2f, %.2f, %.2f)", id, out.x, out.y, out.z); }
    out.y += cfg.lockHeightOffset;
    return true;
}

// ---------------------------------------------------------------------------
// free camera logic
// ---------------------------------------------------------------------------
static const float kDeg = 3.14159265f / 180.0f;
static Vec3 g_pos;
static float g_yaw = 0, g_pitch = 0, g_fov = 32.0f, g_dist = 1.0f;

static void CaptureFrom(const Vec3& pos, const Vec3& focus, float fovY) {
    g_pos = pos;
    Vec3 d{focus.x - pos.x, focus.y - pos.y, focus.z - pos.z};
    float len = sqrtf(d.x * d.x + d.y * d.y + d.z * d.z);
    if (len < 1e-4f) { d = {0, 0, -1}; len = 1; }
    g_dist = len;
    g_yaw = atan2f(d.x, d.z);
    g_pitch = asinf(fmaxf(-1.f, fminf(1.f, d.y / len)));
    g_fov = fovY > 1 && fovY < 170 ? fovY : 32.0f;
}
static void CaptureFromGame() { CaptureFrom(g_cam->position, g_cam->focus, g_cam->fovY); }
static void CaptureFromScript() {
    if (g_gameSeen) CaptureFrom(g_gamePos, g_gameFocus, g_gameFov);
    else CaptureFromGame();
}

static bool KeyDown(int vk) { return vk && (GetAsyncKeyState(vk) & 0x8000); }

// Miku Interaction Stage (F6) uses the mouse itself; ask it whether it is on
static bool InteractionActive() {
    typedef int (*Fn)();
    static Fn fn = nullptr; static DWORD lastTry = 0;
    if (!fn && GetTickCount() - lastTry > 3000) {
        lastTry = GetTickCount();
        if (HMODULE m = GetModuleHandleW(L"MikuStage.dll")) fn = (Fn)GetProcAddress(m, "MikuInteractionIsActive");
    }
    return fn && fn();
}

// desktop mouse look: hold the button and drag; the cursor stays where it was pressed
static void MouseLook(bool allow, float& yawDeg, float& pitchDeg) {
    static bool dragging = false; static POINT anchor;
    yawDeg = pitchDeg = 0;
    if (!allow || !KeyDown(cfg.mouseLookButton)) { dragging = false; return; }
    POINT p; if (!GetCursorPos(&p)) return;
    if (!dragging) { dragging = true; anchor = p; return; }
    // "grab the scene": drag left = turn right, drag down = look up (user preference)
    yawDeg = (float)(anchor.x - p.x) * cfg.mouseSensitivity;
    pitchDeg = (float)(p.y - anchor.y) * cfg.mouseSensitivity * (cfg.mouseInvertY ? -1.f : 1.f);
    if (p.x != anchor.x || p.y != anchor.y) SetCursorPos(anchor.x, anchor.y);
}

static uint32_t g_cntInput = 0, g_cntFocused = 0, g_cntUpdate = 0;
static void FreezeInput(bool vrBtn);
static bool GameFocused() {
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

static float Dead(float v) {
    if (fabsf(v) < cfg.stickDeadzone) return 0;
    return (v - copysignf(cfg.stickDeadzone, v)) / (1 - cfg.stickDeadzone);
}

// ---- modes
enum Mode { MODE_FREE = 0, MODE_FOLLOW = 1, MODE_ORBIT = 2 };
static float g_aimY = 0.f;   // LOCK, desktop: Space/Ctrl move camera and aim point up/down together (no tilt)
static const char* kModeName[] = {"FREE", "FOLLOW (script cam + offset)", "LOCK (orbit a character bone)"};
static int g_mode = MODE_FREE;
// follow: offset expressed in the script camera's horizontal frame
// follow: relative to the script shot - rotate around its focus point and scale its distance
static float g_fYaw = 0, g_fPitch = 0, g_fScale = 1;
// orbit
static Vec3 g_tgt; static bool g_tgtInit = false;
static Vec3 g_off{0, 0, 3};   // LOCK: camera position relative to the locked bone (world axes)
static bool g_targetSwitched = false;

static void DirToYawPitch(const Vec3& from, const Vec3& to, float& yaw, float& pitch, float& len) {
    Vec3 d{to.x - from.x, to.y - from.y, to.z - from.z};
    len = sqrtf(d.x * d.x + d.y * d.y + d.z * d.z);
    if (len < 1e-4f) { yaw = 0; pitch = 0; len = 1; return; }
    yaw = atan2f(d.x, d.z);
    pitch = asinf(fmaxf(-1.f, fminf(1.f, d.y / len)));
}

static bool ScriptValid() { return g_gameSeen; }

// Script focus point, but kept at a sane distance in front of the script camera
// (some PV cameras put the interest point far behind the singer or right on the lens).
static Vec3 ScriptFocus() {
    float y, p, l;
    DirToYawPitch(g_gamePos, g_gameFocus, y, p, l);
    float d = fmaxf(cfg.minDistance, fminf(cfg.maxFocusDistance, l));
    if (d == l) return g_gameFocus;
    float cp = cosf(p);
    return {g_gamePos.x + sinf(y) * cp * d, g_gamePos.y + sinf(p) * d, g_gamePos.z + cosf(y) * cp * d};
}

static void ClampOffset() {
    // Distance limits only ever change the HORIZONTAL part of the offset: W/S must never move the
    // camera up or down (the old radial clamp pushed it upwards when getting close from above).
    float h = sqrtf(g_off.x * g_off.x + g_off.z * g_off.z);
    float y2 = g_off.y * g_off.y;
    float minH2 = cfg.minDistance * cfg.minDistance - y2;            // keep total distance >= min_distance
    float minH = fmaxf(0.05f, minH2 > 0 ? sqrtf(minH2) : 0.f);
    float maxH2 = cfg.maxFocusDistance * cfg.maxFocusDistance - y2;
    float maxH = fmaxf(minH, maxH2 > 0 ? sqrtf(maxH2) : minH);
    if (h < 1e-4f) { g_off.x = 0; g_off.z = minH; return; }
    float t = fmaxf(minH, fminf(maxH, h));
    if (t != h) { g_off.x *= t / h; g_off.z *= t / h; }
}

// (re)initialise the current mode so that the view does not jump
static void EnterMode(bool vr) {
    g_aimY = 0.f;
    Vec3 cur = g_cam->position;
    float cy, cp, cl;
    DirToYawPitch(cur, g_cam->focus, cy, cp, cl);
    if (!ScriptValid()) { g_gamePos = g_cam->position; g_gameFocus = g_cam->focus; g_gameRoll = g_cam->roll; g_gameFov = g_cam->fovY; }
    if (g_mode == MODE_FREE) {
        CaptureFromGame();
    } else if (g_mode == MODE_FOLLOW) {
        g_fYaw = 0; g_fPitch = 0; g_fScale = 1;   // start exactly on the script shot
    } else {
        Vec3 b;
        if (GetLockTarget(b)) g_tgt = b; else { g_tgt = ScriptFocus(); RequestScan(); }
        g_tgtInit = true;
        g_off = {cur.x - g_tgt.x, cur.y - g_tgt.y, cur.z - g_tgt.z};
        ClampOffset();
    }
    (void)vr;
}

static void ResetMode(bool vr) {
    g_aimY = 0.f;
    if (g_mode == MODE_FREE) CaptureFromScript();
    else if (g_mode == MODE_FOLLOW) { g_fYaw = g_fPitch = 0; g_fScale = 1; }
    else {
        Vec3 b;
        g_tgt = GetLockTarget(b) ? b : ScriptFocus();
        g_off = {g_gamePos.x - g_tgt.x, g_gamePos.y - g_tgt.y, g_gamePos.z - g_tgt.z};
        ClampOffset();
    }
    if (vr && cfg.vrLockPitch) g_pitch = 0;
}

static void UpdateCamera() {
    static LARGE_INTEGER freq, last;
    static bool first = true;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (first) { QueryPerformanceFrequency(&freq); last = now; first = false; }
    float dt = (float)(now.QuadPart - last.QuadPart) / (float)freq.QuadPart;
    last = now;
    if (dt > 0.1f) dt = 0.1f;

    XrInput xi;
    { std::lock_guard<std::mutex> lk(g_xrMutex); xi = g_xrIn; }
    // B / Y pressed while that hand's trigger is held belong to the interaction mod (pinch), not the
    // camera: ignore them until released
    static bool gateB = false, gateY = false;
    if (xi.mode && xi.trigger[1] > 0.3f) gateB = true; else if (!xi.mode) gateB = false;
    if (xi.up && xi.trigger[0] > 0.3f) gateY = true; else if (!xi.up) gateY = false;
    if (gateB) xi.mode = false;
    if (gateY) xi.up = false;
    bool vr = g_xrSession != XR_NULL_HANDLE;
    bool kb = GameFocused();
    g_cntUpdate++; if (kb) g_cntFocused++;

    // ---- edge-triggered buttons
    static bool prevToggle = false, prevReset = false, prevMode = false, prevTarget = false;
    bool modeBtn = (kb && KeyDown(cfg.keyMode));
    FreezeInput(xi.mode);
    bool targetBtn = (kb && KeyDown(cfg.keyTarget)) || xi.target;
    if (cfg.lockOnly) { targetBtn = targetBtn || modeBtn; modeBtn = false; }
    if (g_active && targetBtn && !prevTarget) {
        int ids_[6];
        size_t n = g_robOk ? (size_t)VisibleCharas(ids_) : 0;
        if (n) { g_targetIdx = (g_targetIdx + 1) % (int)n; g_targetSwitched = true; Log("[lock] target -> #%d of %zu", (int)g_targetIdx, n); }
        RequestScan(); // also refresh the list (new characters appear between PVs)
    }
    prevTarget = targetBtn;
    bool toggle = (kb && KeyDown(cfg.keyToggle)) || xi.toggle;
    bool reset = (kb && KeyDown(cfg.keyReset)) || xi.reset;
    if (toggle && !prevToggle) {
        bool on = !g_active;
        if (on) { if (cfg.lockOnly) { g_mode = MODE_ORBIT; RequestScan(); } EnterMode(vr); if (vr && cfg.vrLockPitch) g_pitch = 0; }
        else if (g_gameSeen) {
            g_cam->position = g_gamePos; g_cam->focus = g_gameFocus;
            g_cam->roll = g_gameRoll; g_cam->fovY = g_gameFov;
        }
        g_active = on;
        Log("[cam] free camera %s (%s)", on ? "ON" : "OFF", kModeName[g_mode]);
    }
    if (g_active && modeBtn && !prevMode) {
        g_mode = (g_mode + 1) % 3;
        EnterMode(vr);
        Log("[cam] mode -> %s", kModeName[g_mode]);
    }
    if (g_active && reset && !prevReset) { ResetMode(vr); Log("[cam] reset"); }
    prevToggle = toggle; prevReset = reset; prevMode = modeBtn;
    if (!g_active) return;

    // ---- gather input
    float mx = cfg.mirrorX ? -1.f : 1.f;
    float fwd = 0, strafe = 0, up = 0, turn = 0, pitch = 0, fov = 0;
    bool fast = xi.fast;
    if (kb) {
        fwd += KeyDown(cfg.keyForward) - KeyDown(cfg.keyBack);
        strafe += KeyDown(cfg.keyRight) - KeyDown(cfg.keyLeft);
        up += KeyDown(cfg.keyUp) - KeyDown(cfg.keyDown);
        turn += KeyDown(cfg.keyTurnRight) - KeyDown(cfg.keyTurnLeft);
        pitch += KeyDown(cfg.keyPitchUp) - KeyDown(cfg.keyPitchDown);
        if (vr) {
            float z = (float)(KeyDown(cfg.keyFovIn) - KeyDown(cfg.keyFovOut));
            if (z != 0) {
                float k = fmaxf(0.25f, fminf(10.f, g_vrZoom.load() * expf(z * cfg.vrZoomSpeed * dt)));
                g_vrZoom = k;
                static DWORD lastLog = 0;
                if (GetTickCount() - lastLog > 300) { lastLog = GetTickCount(); Log("[scale] vr_world_scale = %.2f", k); }
            }
        } else fov += KeyDown(cfg.keyFovOut) - KeyDown(cfg.keyFovIn);
        fast |= KeyDown(cfg.keyFast);
    }
    if (fwd != 0 || strafe != 0 || up != 0 || turn != 0 || pitch != 0) g_cntInput++;
    fwd += Dead(xi.moveY);
    strafe += Dead(xi.moveX);
    up += (int)xi.up - (int)xi.down;
    if (g_mode == MODE_ORBIT) pitch += Dead(xi.turnY);   // LOCK: right stick = spherical orbit
    else up += Dead(xi.turnY);
    float snap = 0;
    if (cfg.snapTurnDegrees > 0) {
        static bool snapArmed = true;
        if (fabsf(xi.turnX) > 0.7f && snapArmed) { snap = copysignf(cfg.snapTurnDegrees * kDeg, xi.turnX); snapArmed = false; }
        else if (fabsf(xi.turnX) < 0.3f) snapArmed = true;
    } else turn += Dead(xi.turnX);
    strafe *= mx; turn *= mx; snap *= mx;

    float speed = cfg.moveSpeed * (fast ? cfg.fastMultiplier : 1.f);
    float vspeed = cfg.verticalSpeed * (fast ? cfg.fastMultiplier : 1.f);
    float trate = cfg.turnSpeed * kDeg * dt;
    {
        float myaw, mpitch;
        MouseLook(cfg.mouseLook && !vr && kb && !InteractionActive(), myaw, mpitch);
        if (trate > 1e-6f && (myaw != 0 || mpitch != 0)) {   // same directions as the arrow keys
            turn += myaw * kDeg / trate;
            pitch += mpitch * kDeg / trate;
            g_cntInput++;
        }
    }
    bool lockPitch = vr && cfg.vrLockPitch;

    // horizontal move direction for FREE/FOLLOW: camera heading, optionally the HMD heading
    auto MoveDir = [&](float yaw, float& hx, float& hz) {
        hx = sinf(yaw); hz = cosf(yaw);
        if (vr && cfg.moveRelativeToHead && xi.headValid) {
            float qx = xi.headQ[0], qy = xi.headQ[1], qz = xi.headQ[2], qw = xi.headQ[3];
            float fx = -(2 * (qx * qz + qw * qy));
            float fz = -(1 - 2 * (qx * qx + qy * qy));
            float a = -fz, b = fx * mx;
            float n = sqrtf(a * a + b * b);
            if (n > 1e-3f) {
                a /= n; b /= n;
                float rx = -hz, rz = hx;
                float nx = a * hx + b * rx, nz = a * hz + b * rz;
                hx = nx; hz = nz;
            }
        }
    };

    Vec3 outPos; float outYaw, outPitch, outDist = g_dist, outFov = g_fov;

    if (g_mode == MODE_FREE) {
        g_yaw -= turn * trate + snap;
        if (lockPitch) g_pitch = 0;
        else g_pitch = fmaxf(-89 * kDeg, fminf(89 * kDeg, g_pitch + pitch * trate));
        g_fov = fmaxf(5.f, fminf(120.f, g_fov + fov * cfg.fovSpeed * dt));
        float hx, hz; MoveDir(g_yaw, hx, hz);
        float rx = -hz, rz = hx;
        g_pos.x += (hx * fwd + rx * strafe) * speed * dt;
        g_pos.z += (hz * fwd + rz * strafe) * speed * dt;
        g_pos.y += up * vspeed * dt;
        outPos = g_pos; outYaw = g_yaw; outPitch = g_pitch; outFov = g_fov;
    } else if (g_mode == MODE_FOLLOW) {
        // The script shot, rotated around its focus point and pushed in / pulled out
        // proportionally: close-ups stay close-ups, wide shots stay wide, cuts follow the PV.
        Vec3 f = ScriptFocus();
        float y0, p0, d0;
        DirToYawPitch(f, g_gamePos, y0, p0, d0);       // focus -> script camera
        g_fYaw += (strafe + turn) * trate + snap;       // D / stick right: circle to the right
        g_fPitch = fmaxf(-60 * kDeg, fminf(80 * kDeg, g_fPitch + up * trate * 0.5f + pitch * trate));
        g_fScale = fmaxf(0.2f, fminf(5.f, g_fScale * expf(-fwd * dt * (fast ? 2.f : 0.7f))));
        float yy = y0 + g_fYaw;
        float pp = fmaxf(-60 * kDeg, fminf(85 * kDeg, p0 + g_fPitch));
        float dd = fmaxf(cfg.minDistance, d0 * g_fScale);
        float cp = cosf(pp);
        outPos = {f.x + sinf(yy) * cp * dd, f.y + sinf(pp) * dd, f.z + cosf(yy) * cp * dd};
        float y, p, l;
        DirToYawPitch(outPos, f, y, p, l);
        outYaw = y;
        outPitch = lockPitch ? 0 : p;
        outDist = l;
        outFov = g_gameFov;
    } else { // MODE_ORBIT
        // smoothed target = script focus point (PV cameras mostly aim at the singer)
        Vec3 t;
        bool bone = GetLockTarget(t);
        if (!bone) t = g_tgtInit ? g_tgt : ScriptFocus();   // no bone: stay where we are, never follow PV cuts
        if (!g_tgtInit) { g_tgt = t; g_tgtInit = true; }
        // cut detection: the script target jumped this frame -> snap instead of gliding through people
        static Vec3 prevT = t;
        float jx = t.x - prevT.x, jy = t.y - prevT.y, jz = t.z - prevT.z;
        static bool prevBone = false;
        if (bone != prevBone)
            Log(bone ? "[lock] LOCKED on character bone (%.2f, %.2f, %.2f)" : "[lock] no bone -> falling back to PV focus point (%.2f, %.2f, %.2f)", t.x, t.y, t.z);
        bool cut = (bone != prevBone) || g_targetSwitched;
        g_targetSwitched = false;
        prevBone = bone;
        cut = cut || (!bone && cfg.followSnapDistance > 0 &&
                   jx * jx + jy * jy + jz * jz > cfg.followSnapDistance * cfg.followSnapDistance);
        prevT = t;
        float dx = t.x - g_tgt.x, dy = t.y - g_tgt.y, dz = t.z - g_tgt.z;
        static float y1 = t.y, x1 = t.x, z1 = t.z;
        if (cut) { g_tgt = t; y1 = t.y; x1 = t.x; z1 = t.z; }
        else {
            float tau = bone ? cfg.lockSmoothing : cfg.followSmoothing;
            // horizontal: same two-stage low-pass as the height (no sudden jerks when she steps or turns)
            float txz = bone ? fmaxf(tau, cfg.lockSmoothingXZ) * 0.5f : tau;
            float kxz = txz > 0 ? 1.f - expf(-dt / txz) : 1.f;
            x1 += (t.x - x1) * kxz; z1 += (t.z - z1) * kxz;
            g_tgt.x += (x1 - g_tgt.x) * kxz; g_tgt.z += (z1 - g_tgt.z) * kxz;
            (void)dx; (void)dz; (void)dy;
            // vertical: two cascaded low-pass stages (smooth, no jerk) so the body's up/down bob is filtered out
            float ty = bone ? fmaxf(tau, cfg.lockSmoothingY) * 0.5f : tau;
            float ky = ty > 0 ? 1.f - expf(-dt / ty) : 1.f;
            y1 += (t.y - y1) * ky;
            g_tgt.y += (y1 - g_tgt.y) * ky;
        }
        // character = origin. Left stick / WASD: constant-speed move in the horizontal plane
        // (forward = towards the character). Space/Ctrl / Quest Y/X: up/down.
        float hx = -g_off.x, hz = -g_off.z;
        float hn = sqrtf(hx * hx + hz * hz);
        if (hn < 1e-3f) { hx = 0; hz = 1; } else { hx /= hn; hz /= hn; }
        float rx = -hz, rz = hx;
        g_off.x += (hx * fwd + rx * strafe) * speed * dt;
        g_off.z += (hz * fwd + rz * strafe) * speed * dt;
        // VR: pitch is locked to the head, so moving the offset is already a pure height change.
        // Desktop: the camera re-aims at the character, so moving only the camera would tilt it ->
        // move camera and aim point together instead (straight up/down, view direction unchanged).
        if (vr) g_off.y += up * vspeed * dt;
        else g_aimY += up * vspeed * dt;
        // right stick / arrows: spherical rotation around the character (radius kept)
        float r = sqrtf(g_off.x * g_off.x + g_off.y * g_off.y + g_off.z * g_off.z);
        if (r > 1e-3f && (turn != 0 || snap != 0 || pitch != 0)) {
            float yaw = atan2f(g_off.x, g_off.z);
            float el = asinf(fmaxf(-1.f, fminf(1.f, g_off.y / r)));
            yaw += turn * trate + snap;
            el = fmaxf(-80 * kDeg, fminf(85 * kDeg, el + pitch * trate));
            float ce = cosf(el);
            g_off = {sinf(yaw) * ce * r, sinf(el) * r, cosf(yaw) * ce * r};
        }
        ClampOffset();
        g_fov = fmaxf(5.f, fminf(120.f, g_fov + fov * cfg.fovSpeed * dt));
        Vec3 aim = {g_tgt.x, g_tgt.y + (vr ? 0.f : g_aimY), g_tgt.z};
        outPos = {aim.x + g_off.x, aim.y + g_off.y, aim.z + g_off.z};
        float y, p, l;
        DirToYawPitch(outPos, aim, y, p, l);
        outYaw = y;
        outPitch = lockPitch ? 0 : p;
        outDist = l;
        outFov = g_fov;
    }

    // ---- write camera data (game setters are blocked while active)
    float cp = cosf(outPitch);
    g_cam->position = outPos;
    g_cam->focus = {outPos.x + sinf(outYaw) * cp * outDist,
                    outPos.y + sinf(outPitch) * outDist,
                    outPos.z + cosf(outYaw) * cp * outDist};
    g_cam->roll = 0;
    g_cam->fovY = outFov;
    if (g_frozenCam) {   // frozen: the PV camera script (which normally marks the camera dirty) is not running
        Vec3 p = g_cam->position, f = g_cam->focus;
        oSetPos(&p); oSetFocus(&f); oSetRoll(0.f); oSetFov(outFov);
    }
    // keep FREE state in sync so switching modes is seamless
    if (g_mode != MODE_FREE) { g_pos = outPos; g_yaw = outYaw; g_pitch = outPitch; g_dist = outDist; g_fov = outFov; }
}

// ---------------------------------------------------------------------------
// X Song Pack 2D overlays
//   The X PVs draw their stage "auth_2d" layers (light shafts, flares...) through the game's
//   aet_manager_init_aet_object (0x1402CA220, from MMPlusModsShared/auth_2d.cpp). In VR those
//   are glued to the view. divaVR's disable_pv_2d_effects only covers the stock PV path, so we
//   drop the low-priority (PRIO_00/01) aet objects requested by XSongPack.dll while in VR.
//   XSongPack treats id 0 as "no object".
// ---------------------------------------------------------------------------
typedef uint32_t (*AetInitFn)(void* args, uint32_t id);
static AetInitFn oAetInit = nullptr;
static HMODULE g_xsp = nullptr;

static bool AetNameHidden(const char* nm) {
    if (!cfg.hideAet[0] || !nm || !nm[0]) return false;
    const char* p = cfg.hideAet;
    while (*p) {
        while (*p == ' ' || *p == ',') p++;
        const char* e = p;
        while (*e && *e != ',') e++;
        const char* t = e;
        while (t > p && t[-1] == ' ') t--;
        if (t > p && (size_t)(t - p) == strlen(nm) && !strncmp(p, nm, t - p)) return true;
        p = e;
    }
    return false;
}


// ---- stack scan: which game functions are on the stack when the game logic runs?
static bool IsCallReturn(uintptr_t ra) {
    if (ra < 0x140001000 || ra > 0x158000000) return false;
    uint8_t b[7];
    if (!RPM(ra - 7, b, 7)) return false;
    if (b[2] == 0xE8) return true;                                  // call rel32
    if (b[1] == 0xFF && (b[2] & 0x38) == 0x10) return true;         // call [rip+d] / call [reg+d32]
    if (b[4] == 0xFF && (b[5] & 0x38) == 0x10) return true;         // call [reg+d8]
    if (b[5] == 0xFF && (b[6] & 0xF8) == 0xD0) return true;         // call reg
    if (b[4] == 0x41 && b[5] == 0xFF && (b[6] & 0xF8) == 0xD0) return true;
    return false;
}
static void StackScanLog(const char* tag) {
    volatile uint8_t marker = 0;
    uintptr_t sp = (uintptr_t)&marker;
    char line[2048]; int n = snprintf(line, sizeof line, "[stack] %s thread %lu:", tag, GetCurrentThreadId());
    int found = 0;
    uintptr_t top = (uintptr_t)((NT_TIB*)NtCurrentTeb())->StackBase;   // never read past this thread's stack
    uintptr_t end = sp + 0x6000 < top ? sp + 0x6000 : top;
    for (uintptr_t a = sp & ~7ull; a + 8 <= end && found < 40; a += 8) {
        uintptr_t v;
        if (!RPM(a, &v, 8)) break;
        if (IsCallReturn(v)) { n += snprintf(line + n, sizeof line - n, " %llX", (unsigned long long)v); found++; }
    }
    Log("%s", line);
}
static std::atomic<int> g_ssPhys{0}, g_ssSet{0}, g_ssMot{0};
static void StackScanOnce(const char* tag, std::atomic<int>& done) { if (!done.exchange(1)) StackScanLog(tag); }
static std::atomic<bool> g_frozenFlag{false};       // mirror of g_frozen for code above its definition
static uint64_t g_freezeStart = 0;


// ---- who reads the clock? (to find the PV clock that keeps running during a freeze)
typedef BOOL(WINAPI* QpcFn)(LARGE_INTEGER*);
static QpcFn oQpc = nullptr;
struct QpcSite { uintptr_t a, b; uint32_t n; };
static QpcSite g_qpcSites[64];
static SRWLOCK g_qpcLock = SRWLOCK_INIT;
// Freeze clock (restored 2026-11-29 from the deployed DLL): the PV timeline (scenes, lip sync, result)
// runs on QueryPerformanceCounter, not on the music. Callers inside the game exe get
//   (frozen ? clock at freeze start : real clock) - total frozen time, kept monotonic.
static uintptr_t g_exeBase = 0, g_exeEnd = 0;
static volatile int64_t g_qpcFreezeStart = 0;   // real QPC at the moment of freezing, 0 = running
static volatile int64_t g_qpcHeld = 0;          // total QPC ticks spent frozen
static volatile int64_t g_qpcLast = 0;          // last value handed to the game (monotonic)
static LARGE_INTEGER g_qpcFreq = {};
// call sites that must see real time (spin-waits found while frozen)
static uintptr_t g_rtSites[16];
static volatile LONG g_rtSiteCount = 0;
// QPC calls per call site while frozen, for spotting a spin-wait
struct FrozenSite { volatile uintptr_t ra; volatile LONG n; };
static FrozenSite g_fzSites[64];
static void FrozenSiteCount(uintptr_t ra) {
    unsigned h = (unsigned)((ra >> 2) * 2654435761u) & 63;
    for (int k = 0; k < 64; k++) {
        FrozenSite& f = g_fzSites[(h + k) & 63];
        uintptr_t cur = f.ra;
        if (cur == ra) { InterlockedIncrement(&f.n); return; }
        if (!cur) {
            if (InterlockedCompareExchange64((volatile LONG64*)&f.ra, (LONG64)ra, 0) == 0 || f.ra == ra) { InterlockedIncrement(&f.n); return; }
        }
    }
}
static void FrozenSiteReset() { for (auto& f : g_fzSites) f.n = 0; }
static BOOL WINAPI hkQpc(LARGE_INTEGER* out) {
    if (!g_exeBase) {
        uint8_t* b = (uint8_t*)GetModuleHandleW(nullptr);
        g_exeBase = (uintptr_t)b;
        g_exeEnd = (uintptr_t)b + ((IMAGE_NT_HEADERS64*)(b + ((IMAGE_DOS_HEADER*)b)->e_lfanew))->OptionalHeader.SizeOfImage;
    }
    uintptr_t ra = (uintptr_t)__builtin_return_address(0);
    int64_t start = g_qpcFreezeStart, held = g_qpcHeld;
    // Wait loops: without the High Frame Rate mod the game's own frame limiter busy-waits on QPC,
    // and on the held clock it would spin forever while frozen. The freeze watchdog finds such
    // spinning call sites (see FreezeThread) and adds them here; they always get real time.
    bool rtSite = false;
    for (int i = 0; i < g_rtSiteCount; i++) if (g_rtSites[i] == ra) { rtSite = true; break; }
    if ((start | held) && ra >= g_exeBase && ra < g_exeEnd && !rtSite) {
        if (start) FrozenSiteCount(ra);
        BOOL r = oQpc(out);
        if (!r) return r;
        int64_t v = (start ? start : out->QuadPart) - held;
        int64_t last, next;
        do { last = g_qpcLast; next = v > last ? v : last + 1; }
        while (InterlockedCompareExchange64(&g_qpcLast, next, last) != last);
        out->QuadPart = next;
        return r;
    }
    // (the old caller profiler that sampled the stack here is gone: it read past the stack top of shallow
    //  threads - e.g. .NET finalizer threads of other mods - and crashed them)
    (void)ra;
    return oQpc(out);
}
static void InstallQpcProfile() {
    void* f = (void*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "QueryPerformanceCounter");
    MH_STATUS st = MH_CreateHook(f, (void*)hkQpc, (void**)&oQpc);
    if (st == MH_OK) st = MH_EnableHook(f);
    Log("[qpc] profile hook %s", MH_StatusToString(st));
}
static void QpcProfileLog() {
    static uint64_t t0 = GetTickCount64();
    if (GetTickCount64() - t0 < 15000 || !oQpc) return;
    t0 = GetTickCount64();
    QpcSite c[64];
    AcquireSRWLockExclusive(&g_qpcLock); memcpy(c, g_qpcSites, sizeof c); memset(g_qpcSites, 0, sizeof g_qpcSites); ReleaseSRWLockExclusive(&g_qpcLock);
    char line[2048]; int n = snprintf(line, sizeof line, "[qpc] 15s callers (x16)%s:", g_frozenFlag.load() ? " FROZEN" : "");
    for (int i = 0; i < 64 && c[i].a && n < 1900; i++) n += snprintf(line + n, sizeof line - n, " %llX<%llX=%u", (unsigned long long)c[i].a, (unsigned long long)c[i].b, c[i].n);
    Log("%s", line);
}

static uint32_t hkAetInit(void* args, uint32_t id) {
    void* ret = __builtin_return_address(0);
    // trace: who creates 2D layers while frozen (the result screen appearing during a freeze)?
    if (args && !id) {
        static int traced = 0;
        const char* ln0 = *(const char**)((uint8_t*)args + 0x08);
        char nm0[96] = ""; if (ln0) ReadStr((uintptr_t)ln0, nm0, sizeof nm0);
        bool isResult = strstr(nm0, "result") != nullptr;
        if ((g_frozenFlag.load() || isResult) && traced < 6) {
            traced++;
            char tag[160];
            snprintf(tag, sizeof tag, "aet '%s' (%s, %llus into freeze)", nm0, g_frozenFlag.load() ? "FROZEN" : "running",
                     g_frozenFlag.load() ? (unsigned long long)((GetTickCount64() - g_freezeStart) / 1000) : 0ULL);
            StackScanLog(tag);
        }
    }
    if (args && (cfg.logAet || cfg.hideAet[0])) {
        const char* ln = *(const char**)((uint8_t*)args + 0x08);
        char nm[96] = "";
        if (ln) ReadStr((uintptr_t)ln, nm, sizeof nm);
        if (cfg.logAet && !id) {
            static std::vector<std::string> seen;
            if (seen.size() < 2000 && std::find(seen.begin(), seen.end(), std::string(nm)) == seen.end()) {
                seen.emplace_back(nm);
                HMODULE from = nullptr;
                wchar_t mod[MAX_PATH] = L"?";
                if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)ret, &from))
                    GetModuleFileNameW(from, mod, MAX_PATH);
                const wchar_t* base = wcsrchr(mod, L'\\');
                Log("[aet] layer '%s' aet=%d prio=%d from %ls", nm, *(int32_t*)args, *(int32_t*)((uint8_t*)args + 0x84), base ? base + 1 : mod);
            }
        }
        if (!id && AetNameHidden(nm)) return 0;
    }
    if (cfg.vrHidePv2d && g_xrSession && args && !id) {
        int32_t prio = *(int32_t*)((uint8_t*)args + 0x84);
        const char* ln = *(const char**)((uint8_t*)args + 0x08);
        char nm[96] = "";
        if (ln) ReadStr((uintptr_t)ln, nm, sizeof nm);
        size_t L = strlen(nm);
        bool eff = L > 4 && !strcmp(nm + L - 4, "_eff");
        if (prio == 0 || (eff && prio <= 1)) {
            static int n = 0;
            if (n < 20) { n++; Log("[pv2d] hidden PV 2D effect '%s' (aet %d, prio %d)", nm, *(int32_t*)args, prio); }
            return 0;
        }
    }
    if (cfg.vrHideX2d && g_xrSession && args) {
        if (!g_xsp) g_xsp = GetModuleHandleW(L"XSongPack.dll");
        HMODULE from = nullptr;
        if (g_xsp && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                        (LPCWSTR)ret, &from) && from == g_xsp) {
            int32_t prio = *(int32_t*)((uint8_t*)args + 0x84);
            if (prio <= 1) {
                static int n = 0;
                if (n < 40) {
                    n++;
                    const char* ln = *(const char**)((uint8_t*)args + 0x08);
                    char nm[64] = "?";
                    if (ln) ReadStr((uintptr_t)ln, nm, sizeof nm);
                    Log("[x2d] hidden X Song Pack 2D layer '%s' (aet %d, prio %d)", nm, *(int32_t*)args, prio);
                }
                if (id) return oAetInit(args, id);   // an update of an existing object: keep consistent
                return 0;
            }
        }
    }
    return oAetInit(args, id);
}

static void InstallAetHook() {
    uint8_t* f = (uint8_t*)0x1402CA220;
    static const uint8_t sig[] = {0x40, 0x53, 0x48, 0x81, 0xEC, 0x90, 0x01, 0x00, 0x00};
    uint8_t buf[sizeof sig];
    // E9 = already hooked by another mod (HideLyrics hides PV 2D effects there): MinHook chains over it
    if (!RPM((uintptr_t)f, buf, sizeof buf) || (memcmp(buf, sig, sizeof sig) && buf[0] != 0xE9)) { Log("[x2d] aet init function mismatch - not hooked"); return; }
    MH_STATUS st = MH_CreateHook(f, (void*)hkAetInit, (void**)&oAetInit);
    if (st == MH_OK) st = MH_EnableHook(f);
    Log("[x2d] aet hook: %s", MH_StatusToString(st));
}


// ---------------------------------------------------------------------------
// VR physics sync: divaVR renders one eye per game frame, so the game runs at
// 2x the headset rate. Skirt/hair physics (osage/cloth) was tuned for ~120 fps;
// at 240 fps it gets twice as many damped steps per second and stops floating.
// We gate the physics' delta_frame: run once per stereo pair with the summed
// time, and pass 0 (= "paused" for the physics) on the other frame.
// ---------------------------------------------------------------------------
typedef float (*GetDeltaFrameFn)();
static GetDeltaFrameFn oGetDeltaFrame = nullptr;
static uintptr_t g_physRet[3] = {0, 0, 0};
static std::atomic<uint32_t> g_frameId{0};
static std::atomic<uint64_t> g_lastFrameTick{0};
static std::mutex g_physMx;
static uint32_t g_physFrame = 0xFFFFFFFF;
static float g_physStep = 0.f, g_physAccum = 0.f;
static int g_physSkips = 0;
static double g_sumD = 0; static uint32_t g_nD = 0;
static float g_gameFps = 0.f;
static uint32_t g_cntRun = 0, g_cntSkip = 0, g_cntPass = 0;
static std::atomic<uint32_t> g_cntFrames{0};

// The game is built with whole-program optimisation: callers of get_delta_frame keep values in
// volatile registers (rcx etc.) across the call because the original function does not touch them.
// A plain C hook clobbers them -> crashes in the osage code (0x14059478F etc.). So the hook entry is an
// asm thunk that saves every volatile register except xmm0 (the return value) around the C part.

extern "C" float GetDeltaFrameImpl(uintptr_t ra);
extern "C" void hkGetDeltaFrameThunk();
__asm__(
    ".text\n"
    ".globl hkGetDeltaFrameThunk\n"
    "hkGetDeltaFrameThunk:\n"
    "  push %rcx\n  push %rdx\n  push %r8\n  push %r9\n  push %r10\n  push %r11\n"
    "  sub $0x78, %rsp\n"
    "  movdqu %xmm1, 0x20(%rsp)\n  movdqu %xmm2, 0x30(%rsp)\n  movdqu %xmm3, 0x40(%rsp)\n"
    "  movdqu %xmm4, 0x50(%rsp)\n  movdqu %xmm5, 0x60(%rsp)\n"
    "  mov 0xA8(%rsp), %rcx\n"            /* return address of the game's call */
    "  call GetDeltaFrameImpl\n"
    "  movdqu 0x20(%rsp), %xmm1\n  movdqu 0x30(%rsp), %xmm2\n  movdqu 0x40(%rsp), %xmm3\n"
    "  movdqu 0x50(%rsp), %xmm4\n  movdqu 0x60(%rsp), %xmm5\n"
    "  add $0x78, %rsp\n"
    "  pop %r11\n  pop %r10\n  pop %r9\n  pop %r8\n  pop %rdx\n  pop %rcx\n"
    "  ret\n");

extern "C" float GetDeltaFrameImpl(uintptr_t ra) {
    float d = oGetDeltaFrame();
    if (ra != g_physRet[0] && ra != g_physRet[1] && ra != g_physRet[2]) return d;
    uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_physMx);
    bool vr = cfg.vrPhysicsSync && now - g_lastEndTick.load() < 300 && now - g_lastFrameTick.load() < 300;
    uint32_t f = g_frameId.load();
    if (f != g_physFrame) {           // first physics call of this game frame: decide once
        g_physFrame = f;
        g_sumD += d; g_nD++;
        if (!vr) { g_physStep = d; g_physAccum = 0.f; g_physSkips = 0; g_cntPass++; }
        else {
            // HFR keeps delta_frame = 1 and shrinks the osage step per frame instead, so one call = one
            // game frame of physics time. Run on a fraction target/gameFps of the frames and pass the
            // number of frames since the last run, so physics time stays real-time.
            float gameFps = g_gameFps > 1.f ? g_gameFps : 240.f;
            g_physSkips++;
            bool due;
            if (cfg.vrPhysicsFps <= 0.f) {
                // once per stereo pair, on the first frame after xrEndFrame: both eyes see the same
                // physics state and the cloth updates at an even rate per eye
                due = g_pairStart.exchange(false) || g_physSkips >= 3;
                g_physAccum = due ? 1.f : 0.f;
            } else {
                g_physAccum += fminf(1.f, fmaxf(10.f, cfg.vrPhysicsFps) / gameFps);
                due = g_physAccum >= 0.999f || g_physSkips >= 8;
            }
            if (due) {
                g_physStep = d * (float)g_physSkips;
                g_physAccum = fmaxf(0.f, g_physAccum - 1.f); if (g_physAccum > 1.f) g_physAccum = 0.f;
                g_physSkips = 0; g_cntRun++;
            } else { g_physStep = 0.f; g_cntSkip++; }
        }
    }
    return g_physStep;
}

static void InstallPhysicsSync() {
    const uintptr_t target = 0x1402B7370;
    const uintptr_t mids[3] = {0x14059495F /*ExOsageBlock::ctrl*/, 0x14059472C /*ExOsageBlock::CtrlStep*/,
                               0x140597201 /*ExClothBlock::ctrl*/};
    int found = 0;
    for (int i = 0; i < 3; i++) {
        uint8_t b[24];
        if (!RPM(mids[i], b, sizeof b)) continue;
        for (int o = 0; o + 5 <= (int)sizeof b; o++) {
            if (b[o] != 0xE8) continue;
            int32_t rel; memcpy(&rel, b + o + 1, 4);
            if (mids[i] + o + 5 + (intptr_t)rel == target) { g_physRet[i] = mids[i] + o + 5; found++; break; }
        }
        Log("[phys] site %d %p -> %s", i, (void*)mids[i], g_physRet[i] ? "ok" : "NOT FOUND");
    }
    uint8_t fb[16] = {};
    RPM(target, fb, sizeof fb);
    Log("[phys] get_delta_frame bytes %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X", fb[0], fb[1], fb[2], fb[3], fb[4], fb[5], fb[6], fb[7], fb[8], fb[9]);
    if (!found) { Log("[phys] no call sites found - physics sync disabled"); return; }
    MH_STATUS st = MH_CreateHook((void*)target, (void*)hkGetDeltaFrameThunk, (void**)&oGetDeltaFrame);
    if (st == MH_OK) st = MH_EnableHook((void*)target);
    Log("[phys] vr physics sync hook: %s (vr_physics_sync=%d)", MH_StatusToString(st), (int)cfg.vrPhysicsSync);
}


// ---------------------------------------------------------------------------
// Motion smoothing. Character motions are baked at 60 fps and stored as keys
// without slopes; the game evaluates them with a zero-tangent Hermite curve,
// i.e. every 1/60 s segment eases in and out. At 60 fps nobody sees it, at
// 180-240 fps the body speeds up and slows down 60 times a second (the
// "characters judder, background is smooth" effect). For keys 1 frame apart
// we use Catmull-Rom tangents from the neighbouring keys instead.
// Two copies of the evaluation exist in the exe; both are patched.
// ---------------------------------------------------------------------------
static std::atomic<uint32_t> g_fcCalls{0}, g_fcSmoothed{0};

static float FcSlope0(const uint8_t* fck, int64_t k, float t) {
    int sum = *(const int32_t*)(fck + 4);
    const uint16_t* num = *(uint16_t* const*)(fck + 0x10);
    const float* val = *(float* const*)(fck + 0x18);
    float p1 = val[k - 1], p2 = val[k];
    float t2 = t * t, t3 = t2 * t;
    g_fcCalls++;
    float f1 = num[k - 1], f2 = num[k], gap = f2 - f1;
    if (!cfg.motionSmooth || gap > cfg.motionSmoothGap + 0.01f || gap <= 0.f)
        return (t * 2.0f - 3.0f) * t2 * (p1 - p2) + p1;
    g_fcSmoothed++;
    float m1 = (k >= 2 && f1 - num[k - 2] > 0) ? (p2 - val[k - 2]) / (f2 - num[k - 2]) * gap : (p2 - p1);
    float m2 = (k + 1 < sum && num[k + 1] - f2 > 0) ? (val[k + 1] - p1) / (num[k + 1] - f1) * gap : (p2 - p1);
    float h00 = 2 * t3 - 3 * t2 + 1, h10 = t3 - 2 * t2 + t, h01 = -2 * t3 + 3 * t2, h11 = t3 - t2;
    return h00 * p1 + h10 * m1 + h01 * p2 + h11 * m2;
}

static void PutU64(std::vector<uint8_t>& v, uint64_t x) { for (int i = 0; i < 8; i++) v.push_back((uint8_t)(x >> (8 * i))); }
static void PutJmpAbs(std::vector<uint8_t>& v, uint64_t to) { uint8_t j[] = {0xFF, 0x25, 0, 0, 0, 0}; v.insert(v.end(), j, j + 6); PutU64(v, to); }

static bool PatchSite(uintptr_t site, size_t len, const uint8_t* expect, size_t expLen, const std::vector<uint8_t>& stub) {
    uint8_t cur[64];
    if (!RPM(site, cur, expLen) || memcmp(cur, expect, expLen)) return false;
    uint8_t* mem = (uint8_t*)VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!mem) return false;
    memcpy(mem, stub.data(), stub.size());
    std::vector<uint8_t> patch;
    PutJmpAbs(patch, (uint64_t)mem);
    while (patch.size() < len) patch.push_back(0x90);
    DWORD old;
    if (!VirtualProtect((void*)site, len, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy((void*)site, patch.data(), len);
    VirtualProtect((void*)site, len, old, &old);
    FlushInstructionCache(GetCurrentProcess(), (void*)site, len);
    return true;
}

static void InstallMotionSmooth() {
    // site 1: get_fcurve_value_u16 (0x1403F3C60), FC_SPLINE_SLOPE_0 branch
    static const uint8_t exp1[] = {0xF3,0x0F,0x10,0x44,0x8A,0xFC, 0xF3,0x0F,0x58,0xE4, 0x0F,0x28,0xD8, 0xF3,0x0F,0x5C,0x1C,0x8A};
    std::vector<uint8_t> s1 = {0x41,0x50, 0x41,0x53, 0x48,0x83,0xEC,0x20, 0x48,0x89,0xCA, 0x4C,0x89,0xD9, 0x0F,0x28,0xD4, 0x48,0xB8};
    PutU64(s1, (uint64_t)&FcSlope0);
    uint8_t s1b[] = {0xFF,0xD0, 0x48,0x83,0xC4,0x20, 0x41,0x5B, 0x41,0x58, 0x0F,0x28,0xD8};
    s1.insert(s1.end(), s1b, s1b + sizeof s1b);
    PutJmpAbs(s1, 0x1403F3E5F);
    bool ok1 = PatchSite(0x1403F3DD2, 0x1403F3DFA - 0x1403F3DD2, exp1, sizeof exp1, s1);
    // site 2: inlined copy in get_fcurve_value (0x1403F3FC0)
    static const uint8_t exp2[] = {0x49,0x8B,0x02, 0xF3,0x0F,0x58,0xC4, 0xF3,0x0F,0x10,0x4C,0x88,0xFC, 0x0F,0x28,0xD9};
    std::vector<uint8_t> s2 = {0x41,0x50, 0x41,0x52, 0x48,0x83,0xEC,0x30, 0x0F,0x11,0x6C,0x24,0x20, 0x48,0x89,0xCA, 0x49,0x8D,0x4A,0xE8, 0x0F,0x28,0xD4, 0x48,0xB8};
    PutU64(s2, (uint64_t)&FcSlope0);
    uint8_t s2b[] = {0xFF,0xD0, 0x0F,0x10,0x6C,0x24,0x20, 0x48,0x83,0xC4,0x30, 0x41,0x5A, 0x41,0x58, 0xF3,0x0F,0x11,0x06, 0x45,0x89,0x42,0xF0};
    s2.insert(s2.end(), s2b, s2b + sizeof s2b);
    PutJmpAbs(s2, 0x1403F4288);
    bool ok2 = PatchSite(0x1403F41CD, 0x1403F4204 - 0x1403F41CD, exp2, sizeof exp2, s2);
    Log("[motion] smoothing patch: site1 %s, site2 %s (motion_smooth=%d, gap<=%.0f)", ok1 ? "ok" : "FAILED", ok2 ? "ok" : "FAILED",
        (int)cfg.motionSmooth, cfg.motionSmoothGap);
}


// ---------------------------------------------------------------------------
// Pause probe: what keeps running while the game is paused?
//   camtick = calls of 0x1402FA9F0 (copies camera data -> render camera, only called by the camera tick)
//   setpos  = PV script camera keyframes (stop when the PV stops)
// The camtick hook is a 2-instruction asm thunk (count + jump) so no register is touched.
// ---------------------------------------------------------------------------
extern "C" { uint64_t g_cntCamTick = 0; void* g_oCamCopy = nullptr; void hkCamCopyThunk(); }
__asm__(
    ".text\n"
    ".globl hkCamCopyThunk\n"
    "hkCamCopyThunk:\n"
    "  lock incq g_cntCamTick(%rip)\n"
    "  jmp *g_oCamCopy(%rip)\n");
static void InstallPauseProbe() {
    const uintptr_t t = 0x1402FA9F0;
    uint8_t b[4] = {};
    RPM(t, b, 4);
    MH_STATUS st = MH_CreateHook((void*)t, (void*)hkCamCopyThunk, &g_oCamCopy);
    if (st == MH_OK) st = MH_EnableHook((void*)t);
    Log("[probe] camera copy hook %s (bytes %02X %02X %02X %02X)", MH_StatusToString(st), b[0], b[1], b[2], b[3]);
}
static std::atomic<uint32_t> g_cntDraw{0};
static bool CursorShown() { CURSORINFO ci = {sizeof ci}; return GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING); }
static void PauseProbeTick() {
    static uint64_t t0 = GetTickCount64(); static uint32_t frames = 0, endPrev = 0; static uint64_t camPrev = 0;
    static uint32_t setPrev = 0; static Vec3 lastRender = {};
    frames++;
    uint64_t now = GetTickCount64();
    if (now - t0 < 1000) return;
    t0 = now;
    uint32_t endNow = g_cntEndTotal.load(); uint64_t camNow = __atomic_load_n(&g_cntCamTick, __ATOMIC_RELAXED);
    uint32_t setNow = g_cntSetPos.load();
    Vec3 rp = *(Vec3*)0x141575300;   // render camera (first vec3)
    float dm = sqrtf((rp.x - lastRender.x) * (rp.x - lastRender.x) + (rp.y - lastRender.y) * (rp.y - lastRender.y) + (rp.z - lastRender.z) * (rp.z - lastRender.z));
    lastRender = rp;
    Vec3 cd = *(Vec3*)0x14CC2B590;   // camera data (what FreeCamVR writes)
    static Vec3 lastCd = {};
    float dc = sqrtf((cd.x - lastCd.x) * (cd.x - lastCd.x) + (cd.y - lastCd.y) * (cd.y - lastCd.y) + (cd.z - lastCd.z) * (cd.z - lastCd.z));
    lastCd = cd;
    Log("[probe] 1s: frames %u, xrEndFrame %u, camtick %llu, pv-setpos %u, cam data moved %.3f, render cam moved %.3f, freecam %s, updates %u, focused %u, input frames %u, draws %u, cursor %s",
        frames, endNow - endPrev, (unsigned long long)(camNow - camPrev), setNow - setPrev, dc, dm, g_active ? "on" : "off", g_cntUpdate, g_cntFocused, g_cntInput, g_cntDraw.exchange(0), CursorShown() ? "SHOWN" : "hidden");
    g_cntUpdate = g_cntFocused = g_cntInput = 0;
    frames = 0; endPrev = endNow; camPrev = camNow; setPrev = setNow;
}


// ---------------------------------------------------------------------------
// Freeze (route B, 2026-11-24): the game's own pause stops drawing 3D (draws drop to ~8/frame), so
// instead we stop TIME ourselves. The game runs "ctrl" (game logic) and "disp" (rendering) as separate
// steps; 0x1402B6AC0 is the ctrl step: a plain list of argument-less subsystem calls. We replace it
// with a replica that can skip some of those calls while frozen; disp keeps running every frame,
// so FreeCamVR / VR head tracking keep working on a frozen scene.
// Which calls hold the game logic is learned at runtime: the calls during which the PV camera
// script (setPos) or the cloth/hair physics run are the ones to skip (config freeze_mask overrides).
// ---------------------------------------------------------------------------

// call counters for the main-loop functions (which path does this build actually run?)
extern "C" { uint64_t g_fnCnt[8] = {}; void* g_fnOrig[8] = {};
void cntThunk0(); void cntThunk1(); void cntThunk2(); void cntThunk3(); void cntThunk4(); void cntThunk5(); void cntThunk6(); void cntThunk7(); }
__asm__(".text\n"
    ".globl cntThunk0\n"
    "cntThunk0:\n"
    "  lock incq g_fnCnt+0(%rip)\n"
    "  jmp *g_fnOrig+0(%rip)\n"
    ".globl cntThunk1\n"
    "cntThunk1:\n"
    "  lock incq g_fnCnt+8(%rip)\n"
    "  jmp *g_fnOrig+8(%rip)\n"
    ".globl cntThunk2\n"
    "cntThunk2:\n"
    "  lock incq g_fnCnt+16(%rip)\n"
    "  jmp *g_fnOrig+16(%rip)\n"
    ".globl cntThunk3\n"
    "cntThunk3:\n"
    "  lock incq g_fnCnt+24(%rip)\n"
    "  jmp *g_fnOrig+24(%rip)\n"
    ".globl cntThunk4\n"
    "cntThunk4:\n"
    "  lock incq g_fnCnt+32(%rip)\n"
    "  jmp *g_fnOrig+32(%rip)\n"
    ".globl cntThunk5\n"
    "cntThunk5:\n"
    "  lock incq g_fnCnt+40(%rip)\n"
    "  jmp *g_fnOrig+40(%rip)\n"
    ".globl cntThunk6\n"
    "cntThunk6:\n"
    "  lock incq g_fnCnt+48(%rip)\n"
    "  jmp *g_fnOrig+48(%rip)\n"
    ".globl cntThunk7\n"
    "cntThunk7:\n"
    "  lock incq g_fnCnt+56(%rip)\n"
    "  jmp *g_fnOrig+56(%rip)\n"
);
static const uintptr_t kCntFns[8] = {0x1402B7870, 0x1402B6A90, 0x1402B6AC0, 0x1402A5250, 0x1402B6B50, 0x140440250, 0x1402C9410, 0x1404C6500};
static void InstallFnCounters() {
    void (*th[8])() = {cntThunk0, cntThunk1, cntThunk2, cntThunk3, cntThunk4, cntThunk5, cntThunk6, cntThunk7};
    for (int i = 0; i < 8; i++) {
        uint8_t b[8] = {}; RPM(kCntFns[i], b, 8);
        MH_STATUS st = MH_CreateHook((void*)kCntFns[i], (void*)th[i], &g_fnOrig[i]);
        if (st == MH_OK) st = MH_EnableHook((void*)kCntFns[i]);
        Log("[fncnt] %p %s (bytes %02X %02X %02X %02X %02X)", (void*)kCntFns[i], MH_StatusToString(st), b[0], b[1], b[2], b[3], b[4]);
    }
}


static const uintptr_t kCtrlFn = 0x1402B6AC0;
static const uintptr_t kCtrlCalls[] = {
    0x1404C6500, 0x140504A90, 0x1404CC510, 0x1402C9410, 0x1402C4B90, 0x14043B250, 0x1402FB210, 0x140322160,
    0x14050D960 /* only if byte [0x1414AB980] != 0 */, 0x1404D7940, 0x1403A6CB0, 0x140454820, 0x1402A5250,
    0x1402A18A0 /* ecx = 0 */, 0x1405AA0C0, 0x140460840, 0x14045A5D0, 0x1405F0130, 0x14014CEF0, 0x1402AC7E0,
    0x1402B72D0, 0x140440250};
static const int kNCtrl = (int)(sizeof kCtrlCalls / sizeof kCtrlCalls[0]);
static volatile int* g_ctrlIdxP = nullptr;   // lives in the stub page (must be within rel32 reach of the stubs)
#define g_ctrlIdx (g_ctrlIdxP ? *g_ctrlIdxP : -1)
static std::atomic<uint32_t> g_ctrlHits[32];            // logic seen inside call i (setPos / physics)
static std::atomic<bool> g_frozen{false};
static std::atomic<uint64_t> g_lastOnFrame{0};
static uint32_t g_learnMask = 0;
static bool g_freezeOk = false;

static void NoteLogicHit() { int i = g_ctrlIdx; if (i >= 0 && i < 32) g_ctrlHits[i]++; }

static uint32_t FreezeMask() { return cfg.freezeMask ? cfg.freezeMask : g_learnMask; }

// divaVR (safetyhook) already patched the entry of 0x1402B6AC0 (jmp + int3 over the first call), so the
// function cannot be replaced. Instead every `call target` inside it is redirected to a tiny stub:
//     mov dword [g_ctrlIdx], i ; cmp byte [skip_i], 0 ; jne skip ; jmp [target] ; skip: ret
// The stubs touch no register (only flags), so the game's register usage across the calls is kept.
static uint8_t* g_stubMem = nullptr;
static volatile uint8_t* g_skipFlags = nullptr;
static volatile uint32_t* g_stubCnt = nullptr;     // per call index execution count (in the stub page)   // one byte per call index, lives in the stub page
static volatile uint8_t* g_inTask = nullptr;        // 1 while a redirected logic call runs (stub page +0xD80)
static uintptr_t* g_stubTargets = nullptr;          // call targets (stub page +0xC00)
static int g_patched = 0;

static uint8_t* AllocNear(uintptr_t addr, size_t size) {
    SYSTEM_INFO si; GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity;
    for (uintptr_t a = (addr - 0x70000000) & ~(gran - 1); a < addr + 0x70000000; ) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void*)a, &mbi, sizeof mbi)) { a += gran; continue; }
        if (mbi.State == MEM_FREE) {
            void* p = VirtualAlloc((void*)a, size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (p) return (uint8_t*)p;
            a += gran; continue;
        }
        uintptr_t n = ((uintptr_t)mbi.BaseAddress + mbi.RegionSize + gran - 1) & ~(gran - 1);
        a = n > a ? n : a + gran;
    }
    return nullptr;
}

static void ApplySkipFlags() {
    if (!g_skipFlags) return;
    uint32_t mask = g_frozen.load() ? FreezeMask() : 0;
    for (int i = 0; i < kNCtrl; i++) g_skipFlags[i] = (mask >> i) & 1;
}

// The frame's logic step is 0x1402B68C0 (stack scan 2026-11-24: motion evaluation runs under it, called
// from the main loop at 0x1402B78DC). Like ReDIVA's app ctrl it does
//     run = !(get_pause() && check_pause_enable());   // 0x1402B7650 = byte [0x1414ABB92]
//     if (run) ctrl_mode();                            // call 0x1402C4A40 at 0x1402B698B
//     if (run) ctrl_task();                            // call 0x1402C9140 at 0x1402B69C6 (PV, characters, motion)
// i.e. the game's own debug pause, which keeps rendering. Freeze skips exactly these two calls.
static const uintptr_t kFreezeSites[2][2] = {{0x1402B698B, 0x1402C4A40}, {0x1402B69C6, 0x1402C9140}};
static void InstallFreeze() {
    if (g_freezeOk) return;
    if (!g_stubMem) {
        g_stubMem = AllocNear(0x1402B68C0, 0x1000);
        if (!g_stubMem) { Log("[freeze] no memory near the game code"); return; }
        g_skipFlags = g_stubMem + 0xF00;
        g_stubCnt = (volatile uint32_t*)(g_stubMem + 0xE00);
        g_ctrlIdxP = (volatile int*)(g_stubMem + 0xD00);
        g_inTask = g_stubMem + 0xD80;
        g_stubTargets = (uintptr_t*)(g_stubMem + 0xC00);
        memset((void*)g_skipFlags, 0, 64); memset((void*)g_stubCnt, 0, 128); *g_ctrlIdxP = -1; *g_inTask = 0;
    }
    int ok = 0;
    for (int idx = 0; idx < 2; idx++) {
        uintptr_t site = kFreezeSites[idx][0], t = kFreezeSites[idx][1];
        uint8_t b[5];
        if (!RPM(site, b, 5) || b[0] != 0xE8 || site + 5 + *(int32_t*)(b + 1) != t) {
            Log("[freeze] call site %p does not call %p (bytes %02X %02X %02X %02X %02X)", (void*)site, (void*)t, b[0], b[1], b[2], b[3], b[4]);
            continue;
        }
        uint8_t* q = g_stubMem + idx * 0x80;
        uint8_t* st = q;
        g_stubTargets[idx] = t;
        // lock inc dword [cnt] ; cmp byte [skip],0 ; jne skip ; mov byte [inTask],1 ; sub rsp,28h ;
        // call [target] ; add rsp,28h ; mov byte [inTask],0 ; ret ; skip: ret
        // (a real call with shadow space: the callee may use the caller's home area)
        auto rel = [](const volatile void* to, const uint8_t* end) { return (int32_t)((intptr_t)to - (intptr_t)end); };
        q[0] = 0xF0; q[1] = 0xFF; q[2] = 0x05; { int32_t d = rel(g_stubCnt + idx, q + 7); memcpy(q + 3, &d, 4); } q += 7;
        q[0] = 0x80; q[1] = 0x3D; { int32_t d = rel(g_skipFlags + idx, q + 7); memcpy(q + 2, &d, 4); } q[6] = 0; q += 7;
        q[0] = 0x75; q[1] = 0x1D; q += 2;
        q[0] = 0xC6; q[1] = 0x05; { int32_t d = rel(g_inTask, q + 7); memcpy(q + 2, &d, 4); } q[6] = 1; q += 7;
        q[0] = 0x48; q[1] = 0x83; q[2] = 0xEC; q[3] = 0x28; q += 4;
        q[0] = 0xFF; q[1] = 0x15; { int32_t d = rel(g_stubTargets + idx, q + 6); memcpy(q + 2, &d, 4); } q += 6;
        q[0] = 0x48; q[1] = 0x83; q[2] = 0xC4; q[3] = 0x28; q += 4;
        q[0] = 0xC6; q[1] = 0x05; { int32_t d = rel(g_inTask, q + 7); memcpy(q + 2, &d, 4); } q[6] = 0; q += 7;
        q[0] = 0xC3; q += 1;
        q[0] = 0xC3;
        int32_t nrel = (int32_t)((intptr_t)st - (intptr_t)(site + 5));
        DWORD old;
        if (VirtualProtect((void*)(site + 1), 4, PAGE_EXECUTE_READWRITE, &old)) {
            memcpy((void*)(site + 1), &nrel, 4);
            VirtualProtect((void*)(site + 1), 4, old, &old);
            FlushInstructionCache(GetCurrentProcess(), (void*)site, 5);
            ok++;
        }
    }
    g_freezeOk = ok == 2;
    Log("[freeze] %d/2 logic calls redirected -> freeze %s (P / Quest right B)", ok, g_freezeOk ? "available" : "NOT available");
}


// ---- freeze audio: the PV clock follows the music, so the music has to stop too. The game plays sound
// through WASAPI; we record its IAudioClient objects (hooked Start/Release) and Stop/Start them.
#include <mmdeviceapi.h>
#include <audioclient.h>
typedef HRESULT(STDMETHODCALLTYPE* ACStartFn)(IAudioClient*);
typedef ULONG(STDMETHODCALLTYPE* ACReleaseFn)(IAudioClient*);
static ACStartFn oACStart = nullptr, oACStop = nullptr;
static ACReleaseFn oACRelease = nullptr;
static std::mutex g_acMx;
static std::vector<IAudioClient*> g_acList;
static bool g_audioPaused = false;
static HRESULT STDMETHODCALLTYPE hkACStart(IAudioClient* c) {
    { std::lock_guard<std::mutex> lk(g_acMx); if (std::find(g_acList.begin(), g_acList.end(), c) == g_acList.end()) g_acList.push_back(c); }
    return oACStart(c);
}
static ULONG STDMETHODCALLTYPE hkACRelease(IAudioClient* c) {
    ULONG r = oACRelease(c);
    if (r == 0) { std::lock_guard<std::mutex> lk(g_acMx); g_acList.erase(std::remove(g_acList.begin(), g_acList.end(), c), g_acList.end()); }
    return r;
}
static DWORD WINAPI AudioHookThread(LPVOID) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* en = nullptr; IMMDevice* dev = nullptr; IAudioClient* ac = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en);
    if (SUCCEEDED(hr)) hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    if (SUCCEEDED(hr)) hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&ac);
    if (SUCCEEDED(hr) && ac) {
        void** vt = *(void***)ac;
        MH_STATUS a = MH_CreateHook(vt[10], (void*)hkACStart, (void**)&oACStart);
        MH_STATUS b = MH_CreateHook(vt[2], (void*)hkACRelease, (void**)&oACRelease);
        oACStop = (ACStartFn)vt[11];
        if (a == MH_OK) MH_EnableHook(vt[10]);
        if (b == MH_OK) MH_EnableHook(vt[2]);
        Log("[freeze] audio hooks: Start %s, Release %s", MH_StatusToString(a), MH_StatusToString(b));
    } else Log("[freeze] audio hooks failed (hr 0x%08lX)", (unsigned long)hr);
    if (ac) ac->Release();
    if (dev) dev->Release();
    if (en) en->Release();
    return 0;
}
static void PauseAudio(bool pause) {
    if (!oACStart || !oACStop || pause == g_audioPaused) return;
    std::lock_guard<std::mutex> lk(g_acMx);
    Log("[freeze] %s %zu audio client(s)", pause ? "pausing" : "resuming", g_acList.size());
    for (IAudioClient* c : g_acList) {
        HRESULT hr = pause ? oACStop(c) : oACStart(c);
        Log("[freeze] audio client %p %s -> 0x%08lX", (void*)c, pause ? "Stop" : "Start", (unsigned long)hr);
    }
    g_audioPaused = pause;
}

static void SetFrozen(bool on) {
    if (!g_freezeOk) { Log("[freeze] not available"); return; }
    LARGE_INTEGER now;
    (oQpc ? oQpc : QueryPerformanceCounter)(&now);
    if (on) {
        if (!g_qpcFreezeStart) g_qpcFreezeStart = now.QuadPart;
    } else {
        if (g_qpcFreezeStart) { g_qpcHeld = g_qpcHeld + (now.QuadPart - g_qpcFreezeStart); g_qpcFreezeStart = 0; }
        if (!g_qpcFreq.QuadPart) QueryPerformanceFrequency(&g_qpcFreq);
        Log("[freeze] game clock held back by %.1f s in total", (double)g_qpcHeld / (double)g_qpcFreq.QuadPart);
    }
    g_frozen = on;
    g_frozenFlag = on; if (on) g_freezeStart = GetTickCount64();
    g_frozenCam = on;
    if (g_skipFlags) { g_skipFlags[0] = on; g_skipFlags[1] = on; }
    PauseAudio(on);
    Log("[freeze] %s", on ? "FROZEN" : "running");
}

static void FreezeInput(bool vrBtn) {
    static bool prev = false;
    if (vrBtn && !prev) SetFrozen(!g_frozen.load());
    prev = vrBtn;
}

// keyboard + watchdog on its own thread: works even if rendering ever stalls while frozen
static DWORD WINAPI FreezeThread(LPVOID) {
    bool prev = false;
    for (;;) {
        Sleep(20);
        bool d = cfg.keyFreeze && (GetAsyncKeyState(cfg.keyFreeze) & 0x8000) && GameFocused();
        if (d && !prev) SetFrozen(!g_frozen.load());
        prev = d;
        static int released = 0;
        if (!g_frozen.load()) { released = 0; continue; }
        uint64_t stall = GetTickCount64() - g_lastOnFrame.load();
        if (stall < 100) { released = 0; FrozenSiteReset(); continue; }
        // rendering has stopped: a game thread is probably spin-waiting on the held clock.
        // Give the hottest QPC call site(s) of the stall real time instead of unfreezing.
        if ((stall > 250 && released == 0) || (stall > 800 && released == 1)) {
            LONG best = 0;
            for (auto& f : g_fzSites) if (f.ra && f.n > best) best = f.n;
            char line[512]; int n = snprintf(line, sizeof line, "[freeze] rendering stalled %llu ms; busiest QPC callers:", (unsigned long long)stall);
            for (auto& f : g_fzSites) {
                if (!f.ra || !f.n) continue;
                bool hot = best >= 100 && f.n * 4 >= best && g_rtSiteCount < 16;
                bool known = false;
                for (int i = 0; i < g_rtSiteCount; i++) if (g_rtSites[i] == f.ra) known = true;
                if (hot && !known) { g_rtSites[g_rtSiteCount] = f.ra; InterlockedIncrement(&g_rtSiteCount); }
                if (n < 440) n += snprintf(line + n, sizeof line - n, " %llX=%ld%s", (unsigned long long)f.ra, (long)f.n, hot ? "(real time)" : "");
            }
            Log("%s", line);
            FrozenSiteReset();
            released++;
        }
        if (stall > 1500) {
            SetFrozen(false);
            Log("[freeze] rendering stalled while frozen -> unfrozen automatically");
        }
    }
}

static void CtrlProfileLog() {
    static uint64_t t0 = GetTickCount64();
    if (GetTickCount64() - t0 < 10000 || !g_freezeOk || !g_stubCnt) return;
    t0 = GetTickCount64();
    Log("[freeze] 10s: ctrl_mode calls %u, ctrl_task calls %u, %s", g_stubCnt[0], g_stubCnt[1], g_frozen.load() ? "FROZEN" : "running");
    g_stubCnt[0] = g_stubCnt[1] = 0;
}


static void PhysicsConfigPoll() {
    static uint64_t last = 0; static FILETIME lastWrite = {};
    uint64_t now = GetTickCount64();
    if (now - last < 1000) return;
    last = now;
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW((g_modDir + L"config.toml").c_str(), GetFileExInfoStandard, &a)) return;
    if (CompareFileTime(&a.ftLastWriteTime, &lastWrite) == 0) return;
    bool first = lastWrite.dwLowDateTime == 0 && lastWrite.dwHighDateTime == 0;
    lastWrite = a.ftLastWriteTime;
    if (first) return;
    float oldFps = cfg.vrPhysicsFps; bool oldSync = cfg.vrPhysicsSync;
    FILE* f = _wfopen((g_modDir + L"config.toml").c_str(), L"r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        std::string l = line; size_t h = l.find('#'); if (h != std::string::npos) l = l.substr(0, h);
        size_t eq = l.find('='); if (eq == std::string::npos) continue;
        std::string k = Trim(l.substr(0, eq)), v = Trim(l.substr(eq + 1));
        if (k == "vr_physics_fps") cfg.vrPhysicsFps = (float)atof(v.c_str());
        if (k == "vr_physics_sync") cfg.vrPhysicsSync = (v == "true");
        if (k == "motion_smooth") cfg.motionSmooth = (v == "true");
    }
    fclose(f);
    Log("[cfg] reloaded: motion_smooth=%d", (int)cfg.motionSmooth);
    if (oldFps != cfg.vrPhysicsFps || oldSync != cfg.vrPhysicsSync)
        Log("[phys] config reloaded: vr_physics_sync=%d vr_physics_fps=%.0f", (int)cfg.vrPhysicsSync, cfg.vrPhysicsFps);
}

static double g_ftPrev = 0, g_ftMax = 0; static uint32_t g_ftSlow = 0;
static void PhysicsFrameTick() {
    PhysicsConfigPoll();
    double tnow = QpcMs();
    if (g_ftPrev > 0) {
        double ft = tnow - g_ftPrev;
        if (ft > g_ftMax) g_ftMax = ft;
        float fps = ft > 0.1 ? (float)(1000.0 / ft) : 1000.f;
        g_gameFps = g_gameFps > 0 ? g_gameFps + (fps - g_gameFps) * 0.02f : fps;
        int64_t pn = g_dispPeriodNs.load();
        if (pn > 0 && ft > pn / 1e6 * 0.5 * 1.5) g_ftSlow++;   // a game frame longer than 1.5x half a headset frame
    }
    g_ftPrev = tnow;
    // motion diagnostics: per-frame movement of the locked character's bone
    {
        static double winStart = 0; static int winFrames = -1, wins = 0; static Vec3 prevP; static double prevT = 0;
        static uint32_t prevEnd = 0;
        uint32_t endNow = g_cntEnd.load();
        bool endedThisFrame = endNow != prevEnd; prevEnd = endNow;
        if (g_robOk && g_lockedId >= 0 && wins < 6) {
            Vec3 p;
            if (CharaBonePos(g_lockedId, p)) {
                if (winFrames < 0 && tnow - winStart > 10000) { winFrames = 0; winStart = tnow; Log("[motion] window %d start (t ms, dt ms, move mm, mm per ms, xrEndFrame in this frame)", wins); }
                if (winFrames >= 0) {
                    if (winFrames > 0) {
                        float dx = p.x - prevP.x, dy = p.y - prevP.y, dz = p.z - prevP.z;
                        float mm = sqrtf(dx * dx + dy * dy + dz * dz) * 1000.f;
                        double dtm = tnow - prevT;
                        Log("[motion] %8.2f %6.2f %7.3f %7.3f %d", tnow - winStart, dtm, mm, dtm > 0 ? mm / dtm : 0.0, (int)endedThisFrame);
                    }
                    if (++winFrames > 120) { winFrames = -1; wins++; }
                }
                prevP = p; prevT = tnow;
            }
        }
    }
    g_frameId++; g_lastFrameTick = GetTickCount64();
    uint32_t n = ++g_cntFrames;
    static uint64_t t0 = GetTickCount64(); static int reports = 0;
    uint64_t now = GetTickCount64();
    if (reports < 1000 && now - t0 >= 5000) {
        std::lock_guard<std::mutex> lk(g_physMx);
        Log("[phys] 5s: frames %u, xrEndFrame %u, physics run %u / skip %u / normal %u, avg delta_frame %.3f, target %.0f/s",
            n, g_cntEnd.load(), g_cntRun, g_cntSkip, g_cntPass, g_nD ? g_sumD / g_nD : 0.0, cfg.vrPhysicsFps);
        Log("[motion] 5s: key evaluations %u, smoothed %u (motion_smooth=%d)", g_fcCalls.exchange(0), g_fcSmoothed.exchange(0), (int)cfg.motionSmooth);
        Log("[perf] headset %.1f Hz, game %.0f fps, longest frame %.1f ms, slow frames %u, xrWaitFrame avg %.2f ms max %.1f ms",
            g_dispPeriodNs.load() > 0 ? 1e9 / g_dispPeriodNs.load() : 0.0, n / 5.0, g_ftMax, g_ftSlow,
            g_waitN ? g_waitMsSum / g_waitN : 0.0, g_waitMsMax);
        g_ftMax = 0; g_ftSlow = 0; g_waitMsSum = 0; g_waitN = 0; g_waitMsMax = 0;
        g_sumD = 0; g_nD = 0;
        g_cntFrames = 0; g_cntEnd = 0; g_cntRun = g_cntSkip = g_cntPass = 0; t0 = now; reports++;
    }
}

// ---------------------------------------------------------------------------
// DivaModLoader exports
// ---------------------------------------------------------------------------
static bool g_ok = false;


// ---------------------------------------------------------------------------
// Hands for other mods (2026-11-29). Tracking -> game world is calibrated every frame instead of
// guessing divaVR's mapping: divaVR writes each eye's camera into the camera data before the camera
// tick, and the tick's camera copy (0x1402FA9F0, only called from the tick) sees it. A register-only
// thunk copies those 32 bytes (position, focus, roll, fov) into a 2-slot ring (left/right eye
// alternate). With the eye poses from xrLocateViews (already world-scaled) that gives rotation,
// scale and offset of the tracking space in the game world.
// ---------------------------------------------------------------------------
extern "C" { volatile uint64_t g_camCapSeq = 0; uint8_t g_camCap[2][32]; void* g_camCapSrc = nullptr; void* g_oCamCap = nullptr; void hkCamCaptureThunk(); }
asm(".text\n"
    ".globl hkCamCaptureThunk\n"
    "hkCamCaptureThunk:\n"
    "  push %rax\n  push %rcx\n  push %rdx\n"
    "  mov g_camCapSrc(%rip), %rdx\n"
    "  test %rdx, %rdx\n  jz 1f\n"
    "  mov g_camCapSeq(%rip), %rax\n  and $1, %eax\n  shl $5, %eax\n"
    "  lea g_camCap(%rip), %rcx\n  add %rax, %rcx\n"
    "  mov (%rdx), %rax\n  mov %rax, (%rcx)\n"
    "  mov 8(%rdx), %rax\n  mov %rax, 8(%rcx)\n"
    "  mov 16(%rdx), %rax\n  mov %rax, 16(%rcx)\n"
    "  mov 24(%rdx), %rax\n  mov %rax, 24(%rcx)\n"
    "  lock incq g_camCapSeq(%rip)\n"
    "1:\n  pop %rdx\n  pop %rcx\n  pop %rax\n"
    "  jmp *g_oCamCap(%rip)\n");
static void InstallCamCapture() {
    if (!g_cam) return;
    g_camCapSrc = (void*)g_cam;
    const uintptr_t t = 0x1402FA9F0;
    MH_STATUS st = MH_CreateHook((void*)t, (void*)hkCamCaptureThunk, &g_oCamCap);
    if (st == MH_OK) st = MH_EnableHook((void*)t);
    Log("[hands] eye camera capture hook: %s", MH_StatusToString(st));
}

struct FcvHand { int valid; float pos[3]; float axis[3][3]; float squeeze, trigger; };   // axis[c] = world direction of hand x/y/z
struct FcvHands { int version; int calibrated; float scale; float head[3]; FcvHand hand[2]; int upper[2]; };   // v2: upper = Y (left) / B (right)

static void QuatToMat(const float q[4], float m[3][3]) {   // columns m[c][r]
    float x = q[0], y = q[1], z = q[2], w = q[3];
    m[0][0] = 1 - 2 * (y * y + z * z); m[0][1] = 2 * (x * y + z * w);     m[0][2] = 2 * (x * z - y * w);
    m[1][0] = 2 * (x * y - z * w);     m[1][1] = 1 - 2 * (x * x + z * z); m[1][2] = 2 * (y * z + x * w);
    m[2][0] = 2 * (x * z + y * w);     m[2][1] = 2 * (y * z - x * w);     m[2][2] = 1 - 2 * (x * x + y * y);
}
static Vec3 V3(float x, float y, float z) { return Vec3{x, y, z}; }
static Vec3 Vadd(Vec3 a, Vec3 b) { return V3(a.x + b.x, a.y + b.y, a.z + b.z); }
static Vec3 Vsub(Vec3 a, Vec3 b) { return V3(a.x - b.x, a.y - b.y, a.z - b.z); }
static Vec3 Vmul(Vec3 a, float k) { return V3(a.x * k, a.y * k, a.z * k); }
static float Vdot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static Vec3 Vcross(Vec3 a, Vec3 b) { return V3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
static Vec3 Vunit(Vec3 a) { float l = sqrtf(Vdot(a, a)); return l > 1e-6f ? Vmul(a, 1.f / l) : V3(0, 0, 0); }

static int FillHands(FcvHands* out);
// v1 export: the Miku Interaction Stage release (2026-11-30) declares the struct WITHOUT upper[2] and
// passes a stack variable of that size; writing the v2 size overran its stack (wild pointers, crashes).
// So FreeCamVR_GetHands writes exactly the v1 layout; v2 callers use FreeCamVR_GetHands2.
struct FcvHandsV1 { int version; int calibrated; float scale; float head[3]; FcvHand hand[2]; };
static_assert(sizeof(FcvHandsV1) == offsetof(FcvHands, upper), "v1 layout");
extern "C" __declspec(dllexport) int FreeCamVR_GetHands(FcvHandsV1* out) {
    if (!out) return 0;
    FcvHands full;
    int r = FillHands(&full);
    memcpy(out, &full, sizeof *out);
    out->version = 1;
    return r;
}
extern "C" __declspec(dllexport) int FreeCamVR_GetHands2(FcvHands* out) { return out ? FillHands(out) : 0; }
static int FillHands(FcvHands* out) {
    memset(out, 0, sizeof *out);
    out->version = 2;
    uint64_t seq = g_camCapSeq;
    if (seq < 2 || !g_xrSetupDone) return 0;
    XrInput in;
    { std::lock_guard<std::mutex> lk(g_xrMutex); in = g_xrIn; }
    if (!in.headValid) return 0;
    const float* a = (const float*)g_camCap[(seq - 1) & 1];
    const float* b = (const float*)g_camCap[seq & 1];
    Vec3 pa = V3(a[0], a[1], a[2]), pb = V3(b[0], b[1], b[2]);
    // world camera basis of the latest eye
    Vec3 f = Vunit(Vsub(V3(a[3], a[4], a[5]), pa));
    if (Vdot(f, f) < .5f) return 0;
    Vec3 right = Vunit(Vcross(f, V3(0, 1, 0)));
    if (Vdot(right, right) < .5f) right = V3(1, 0, 0);
    Vec3 up = Vcross(right, f);
    float tq[3][3];
    QuatToMat(in.headQ, tq);   // tracking eye: x right, y up, -z forward
    // R = Rworld * Rtrack^T, try both roll signs, keep the one that keeps gravity up
    float R[3][3] = {};
    float bestUp = -2.f;
    for (int sgn = -1; sgn <= 1; sgn += 2) {
        float rr = a[6] * sgn * 3.14159265f / 180.f, c = cosf(rr), s = sinf(rr);
        Vec3 rx = Vadd(Vmul(right, c), Vmul(up, s)), ry = Vsub(Vmul(up, c), Vmul(right, s)), rz = Vmul(f, -1.f);
        Vec3 wc[3] = {rx, ry, rz};
        float M[3][3];   // M[r][c] = sum_k W[k][r] * T[k][c]  (columns k of W, T)
        for (int r = 0; r < 3; r++) for (int cc = 0; cc < 3; cc++) {
            float sum = 0;
            for (int k = 0; k < 3; k++) {
                float w = k == 0 ? (r == 0 ? wc[0].x : r == 1 ? wc[0].y : wc[0].z) : k == 1 ? (r == 0 ? wc[1].x : r == 1 ? wc[1].y : wc[1].z)
                                                                                           : (r == 0 ? wc[2].x : r == 1 ? wc[2].y : wc[2].z);
                sum += w * tq[k][cc];
            }
            M[r][cc] = sum;
        }
        float upness = M[1][1];   // world y of tracking up
        if (upness > bestUp) { bestUp = upness; memcpy(R, M, sizeof R); }
        if (fabsf(a[6]) < 1e-4f) break;
    }
    float sepW = sqrtf(Vdot(Vsub(pa, pb), Vsub(pa, pb)));
    float scale = in.eyeSep > .02f ? sepW / in.eyeSep : 1.f;
    Vec3 headW = Vmul(Vadd(pa, pb), .5f);
    if (!(scale > .2f && scale < 5.f)) { scale = 1.f; headW = pa; }
    out->calibrated = 1;
    out->scale = scale;
    out->head[0] = headW.x; out->head[1] = headW.y; out->head[2] = headW.z;
    for (int h = 0; h < 2; h++) {
        FcvHand& o = out->hand[h];
        o.squeeze = in.squeeze[h]; o.trigger = in.trigger[h];
        out->upper[h] = h ? in.mode : in.up;
        if (!in.handValid[h]) continue;
        float d[3] = {in.handP[h][0] - in.eyeC[0], in.handP[h][1] - in.eyeC[1], in.handP[h][2] - in.eyeC[2]};
        for (int r = 0; r < 3; r++) o.pos[r] = (r == 0 ? headW.x : r == 1 ? headW.y : headW.z) + scale * (R[r][0] * d[0] + R[r][1] * d[1] + R[r][2] * d[2]);
        float hm[3][3];
        QuatToMat(in.handQ[h], hm);
        for (int cc = 0; cc < 3; cc++) for (int r = 0; r < 3; r++) o.axis[cc][r] = R[r][0] * hm[cc][0] + R[r][1] * hm[cc][1] + R[r][2] * hm[cc][2];
        o.valid = 1;
    }
    return 1;
}

extern "C" __declspec(dllexport) void Init() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&Init, &self);
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(self, buf, MAX_PATH);
    g_modDir = buf;
    g_modDir = g_modDir.substr(0, g_modDir.find_last_of(L"\\/") + 1);
    g_log = _wfopen((g_modDir + L"FreeCamVR.log").c_str(), L"w");
    Log("FreeCamVR init");
    LoadConfig();
    g_vrZoom = fmaxf(0.25f, fminf(10.f, cfg.vrZoom));

    g_mode = cfg.startMode;
    if (MH_Initialize() != MH_OK) { Log("MH_Initialize failed"); return; }
    g_ok = InstallGameHooks();
    g_robOk = InitRob();
    InstallAetHook();
    InstallPhysicsSync();
    InstallMotionSmooth();
    InstallFreeze();
    InstallQpcProfile();
    InstallCamCapture();
    CreateThread(nullptr, 0, AudioHookThread, nullptr, 0, nullptr);
    CreateThread(nullptr, 0, FreezeThread, nullptr, 0, nullptr);
    TryInstallXrHooks();
    ScaleDivaVRCachedResolution();
    if (g_ok && cfg.startEnabled) { g_mode = MODE_FREE; CaptureFromGame(); g_active = true; } // follow/orbit need a script frame first
}

// ---- draw-call probe: patch the immediate context's vtable (pointer swap, so it chains with any
// code hook another mod put on the same functions) and count draws per second.
typedef void(__stdcall* DrawIdxFn)(void*, UINT, UINT, INT);
typedef void(__stdcall* DrawFn)(void*, UINT, UINT);
typedef void(__stdcall* DrawIdxInstFn)(void*, UINT, UINT, UINT, INT, UINT);
static DrawIdxFn oDrawIdx = nullptr; static DrawFn oDraw = nullptr; static DrawIdxInstFn oDrawIdxInst = nullptr;
static void __stdcall pDrawIdx(void* c, UINT a, UINT b, INT d) { g_cntDraw++; oDrawIdx(c, a, b, d); }
static void __stdcall pDraw(void* c, UINT a, UINT b) { g_cntDraw++; oDraw(c, a, b); }
static void __stdcall pDrawIdxInst(void* c, UINT a, UINT b, UINT d, INT e, UINT f) { g_cntDraw++; oDrawIdxInst(c, a, b, d, e, f); }
static void InstallDrawProbe(void* swapChain) {
    static bool done = false;
    if (done || !swapChain) return;
    done = true;
    // IDXGISwapChain::GetDevice (vtable 7) -> ID3D11Device; ID3D11Device::GetImmediateContext (vtable 40)
    void** sv = *(void***)swapChain;
    typedef HRESULT(__stdcall* GetDevFn)(void*, const GUID&, void**);
    static const GUID IID_D3D11Dev = {0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}};
    void* dev = nullptr;
    if (FAILED(((GetDevFn)sv[7])(swapChain, IID_D3D11Dev, &dev)) || !dev) { Log("[probe] no d3d11 device"); return; }
    void** dv = *(void***)dev;
    void* ctx = nullptr;
    ((void(__stdcall*)(void*, void**))dv[40])(dev, &ctx);
    if (!ctx) { Log("[probe] no context"); return; }
    void** cv = *(void***)ctx;
    DWORD old;
    if (VirtualProtect(&cv[12], 9 * sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
        oDrawIdx = (DrawIdxFn)cv[12]; cv[12] = (void*)pDrawIdx;
        oDraw = (DrawFn)cv[13]; cv[13] = (void*)pDraw;
        oDrawIdxInst = (DrawIdxInstFn)cv[20]; cv[20] = (void*)pDrawIdxInst;
        VirtualProtect(&cv[12], 9 * sizeof(void*), old, &old);
        Log("[probe] draw counter installed");
    }
    ((ULONG(__stdcall*)(void*))(*(void***)ctx)[2])(ctx);
    ((ULONG(__stdcall*)(void*))dv[2])(dev);
}

extern "C" __declspec(dllexport) void OnFrame(void* swapChain) {
    PhysicsFrameTick();
    g_lastOnFrame = GetTickCount64();
    { static int n = 0; if (!g_freezeOk && ++n % 180 == 0 && n <= 180 * 20) InstallFreeze(); }
    CtrlProfileLog();
    QpcProfileLog();
    if (!g_ok) return;
    TryInstallXrHooks();
    UpdateCamera();
}

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID) { return TRUE; }
