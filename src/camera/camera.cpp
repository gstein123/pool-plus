// Pool+ camera (PoolOverhead 2.1 until Pool+ 3.0): press R3 at a pool table for a top-down view of the shot.
//
// One of Pool+'s two features (src\PoolPlus.cpp wires it to VISE: attach, tick, detach). Pressing R3
// (DualSense, read straight from the pad's HID reports; or an Xbox pad's right-stick click
// through XInput) while the game's own camera is looking down at a table puts a scripted camera
// straight above the table, squared to its rails. Only over a pool table: anywhere else R3 does nothing. It stays on, through shots, until R3 is
// pressed again or the player walks away from the table.
//
// Settings in PoolPlus.ini beside the .asi (all optional):
//   [camera]  enabled = 1       read by src\PoolPlus.cpp: 0 = this feature is off
//             height = 2.25     metres above the table surface
//             table_fov = 48    field of view over a table that was found
//             table_drop = 0.24 how far below the player's origin the table surface is
//             near_clip = 1.4   start drawing this far from the camera (past the lamp)
//             key = 0           a keyboard virtual-key code that also works, 0 = none
//             button = r3       r3 or l3
//             flip = 0          1 turns the view round, end for end
//             table_models = 0x85D0327384C390FC   pool table models taken without measuring (comma-
//                               separated 64-bit model keys); any other table counts if it has a pool
//                               table's size and shape; any = every table-like object

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <xinput.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <vise.hpp>
#include <vise_game.hpp>
#include <vise_natives.hpp>

#include "camera.hpp"
#include "../nineball/nineball.hpp"  // vodkafix: inPoolGame()
#include "../common/board.hpp"        // vodkafix: the scoreboard shows only over the overhead view

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "hid.lib")
#pragma comment(lib, "xinput.lib")

namespace {

namespace N = vise::natives;
using vise::NativeHandle;
using vise::Vec3;

HMODULE g_module;
vise::Host g_host(nullptr);
vise::game::NativeInvoker g_inv;

void logLine(const char* s) {
    if (g_host) g_host.log(VISE_LOG_INFO, s);
}

// ---- settings --------------------------------------------------------------
float g_height = 2.25f, g_tableFov = 48.0f, g_tableDrop = 0.24f, g_nearClip = 1.4f;
int g_key = 0;
std::vector<uint64_t> g_tableModels{0x85D0327384C390FCull};  // the bar's pool table
bool g_anyTable = false;
bool g_flip = false;  // turn the fixed view round, end for end
float g_frameHalf = 1.0f;   // vodkafix.4: half the table height in view, from the ini's height and fov
bool g_stayOn = true;  // vodkafix [camera] stay_on: during a pool game keep the overhead view in front when the game switches cameras
BYTE g_dsMask = 0x80;          // DualSense buttons byte: L3 0x40, R3 0x80
WORD g_xiMask = XINPUT_GAMEPAD_RIGHT_THUMB;

// PoolPlus.ini beside the plugin, chosen by src\PoolPlus.cpp (Ignition renames plugins to NNN-<name>.asi
// for the load order, so the ini keeps its own name rather than following the plugin's).
std::wstring g_ini;
std::wstring iniPath() { return g_ini; }

float iniFloat(const std::wstring& ini, const wchar_t* key, float def) {
    wchar_t buf[64];
    wchar_t defs[64];
    swprintf_s(defs, L"%g", def);
    GetPrivateProfileStringW(L"camera", key, defs, buf, 64, ini.c_str());
    return static_cast<float>(_wtof(buf));
}

void loadSettings() {
    std::wstring ini = iniPath();
    g_height = iniFloat(ini, L"height", g_height);
    g_tableDrop = iniFloat(ini, L"table_drop", g_tableDrop);
    g_tableFov = iniFloat(ini, L"table_fov", g_tableFov);
    g_nearClip = iniFloat(ini, L"near_clip", g_nearClip);
    g_key = GetPrivateProfileIntW(L"camera", L"key", 0, ini.c_str());
    wchar_t btn[16];
    GetPrivateProfileStringW(L"camera", L"button", L"r3", btn, 16, ini.c_str());
    if (_wcsicmp(btn, L"l3") == 0) { g_dsMask = 0x40; g_xiMask = XINPUT_GAMEPAD_LEFT_THUMB; }
    // vodkafix.8: "off" = no controller button (the game's own pool camera is on R3 too: both switched at once)
    if (_wcsicmp(btn, L"off") == 0 || _wcsicmp(btn, L"none") == 0) { g_dsMask = 0; g_xiMask = 0; }
    g_flip = GetPrivateProfileIntW(L"camera", L"flip", 0, ini.c_str()) != 0;
    g_stayOn = GetPrivateProfileIntW(L"camera", L"stay_on", 1, ini.c_str()) != 0;
    g_frameHalf = g_height * tanf(g_tableFov * 0.5f / 57.29578f);
    wchar_t models[512];
    GetPrivateProfileStringW(L"camera", L"table_models", L"", models, 512, ini.c_str());
    if (_wcsicmp(models, L"any") == 0) {
        g_anyTable = true;
    } else if (models[0]) {
        g_tableModels.clear();
        for (wchar_t* ctx = nullptr, *t = wcstok_s(models, L", ", &ctx); t; t = wcstok_s(nullptr, L", ", &ctx))
            if (uint64_t m = _wcstoui64(t, nullptr, 0)) g_tableModels.push_back(m);
    }
}

// ---- DualSense stick click from HID input reports ------------------------------------
// Read on the script tick with overlapped reads (no thread of our own, so
// unloading the plugin never leaves code running): each tick drains the
// reports that came in since the last one and keeps the newest.
bool g_dsBtn;
HANDLE g_hid = INVALID_HANDLE_VALUE;
OVERLAPPED g_ov;
BYTE g_report[128];
bool g_pending;
ULONGLONG g_nextOpen;

bool isDualSense(HANDLE h) {
    HIDD_ATTRIBUTES a{sizeof(a)};
    if (!HidD_GetAttributes(h, &a)) return false;
    return a.VendorID == 0x054C && (a.ProductID == 0x0CE6 || a.ProductID == 0x0DF2);
}

HANDLE openDualSense() {
    GUID hid;
    HidD_GetHidGuid(&hid);
    HDEVINFO set = SetupDiGetClassDevsW(&hid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    HANDLE found = INVALID_HANDLE_VALUE;
    SP_DEVICE_INTERFACE_DATA ifd{sizeof(ifd)};
    for (DWORD i = 0; found == INVALID_HANDLE_VALUE && SetupDiEnumDeviceInterfaces(set, nullptr, &hid, i, &ifd); i++) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &ifd, nullptr, 0, &need, nullptr);
        std::vector<BYTE> buf(need);
        auto* det = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, det, need, nullptr, nullptr)) continue;
        // Read access, shared: the game keeps reading the pad as before.
        HANDLE h = CreateFileW(det->DevicePath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        if (isDualSense(h)) found = h; else CloseHandle(h);
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

// The byte holding L1 R1 L2 R2 Create Options L3 R3; L3 is 0x40, R3 0x80.
int buttonsByte(const BYTE* r, DWORD n) {
    if (n >= 64 && r[0] == 0x01) return 9;   // USB
    if (n >= 11 && r[0] == 0x31) return 10;  // Bluetooth, full report
    if (n >= 7 && r[0] == 0x01) return 6;    // Bluetooth, simple report
    return -1;
}

void hidClose() {
    if (g_hid == INVALID_HANDLE_VALUE) return;
    if (g_pending) {
        DWORD got;
        CancelIoEx(g_hid, &g_ov);
        GetOverlappedResult(g_hid, &g_ov, &got, TRUE);  // the read is over before its buffer can go
        g_pending = false;
    }
    CloseHandle(g_hid);
    g_hid = INVALID_HANDLE_VALUE;
    if (g_ov.hEvent) { CloseHandle(g_ov.hEvent); g_ov.hEvent = nullptr; }
    g_dsBtn = false;
}

void hidPoll() {
    if (g_hid == INVALID_HANDLE_VALUE) {
        ULONGLONG now = GetTickCount64();
        if (now < g_nextOpen) return;
        g_nextOpen = now + 2000;  // not there (or unplugged): look again in two seconds
        g_hid = openDualSense();
        if (g_hid == INVALID_HANDLE_VALUE) return;
        g_ov = OVERLAPPED{};
        g_ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_pending = false;
    }
    for (int i = 0; i < 256; i++) {
        DWORD got = 0;
        if (!g_pending) {
            ResetEvent(g_ov.hEvent);
            if (ReadFile(g_hid, g_report, sizeof(g_report), nullptr, &g_ov)) {
                if (!GetOverlappedResult(g_hid, &g_ov, &got, FALSE)) { hidClose(); return; }
            } else if (GetLastError() == ERROR_IO_PENDING) {
                g_pending = true;
                return;  // nothing newer yet
            } else {
                hidClose();
                return;
            }
        } else {
            if (!HasOverlappedIoCompleted(&g_ov)) return;
            g_pending = false;
            if (!GetOverlappedResult(g_hid, &g_ov, &got, FALSE)) { hidClose(); return; }
        }
        int b = buttonsByte(g_report, got);
        if (b >= 0) g_dsBtn = (g_report[b] & g_dsMask) != 0;
    }
}

bool xinputBtn() {
    for (DWORD i = 0; i < XUSER_MAX_COUNT; i++) {
        XINPUT_STATE s{};
        if (XInputGetState(i, &s) == ERROR_SUCCESS && (s.Gamepad.wButtons & g_xiMask)) return true;
    }
    return false;
}

bool held() {
    hidPoll();
    if (g_dsBtn) return true;
    if (g_key && (GetAsyncKeyState(g_key) & 0x8000)) return true;
    static ULONGLONG nextPad;  // XInput polling of empty slots is slow: twice a second is plenty when idle
    static bool padWas;
    ULONGLONG now = GetTickCount64();
    if (padWas || now >= nextPad) {
        padWas = xinputBtn();
        nextPad = now + 500;
    }
    return padWas;
}

// ---- the camera ------------------------------------------------------------
int32_t g_cam = 0;         // 0: none of ours
float g_useFov;
bool g_on;                 // toggled on by the button
Vec3 g_pose;
float g_poseYaw, g_poseFov;
// vodkafix.4: numpad + / - (or ] / [) raise and lower the overhead view while it is up. The view keeps the same piece
// of table in frame (the lens zooms as it goes up) and the lamp stays hidden; the new height is saved in PoolPlus.ini.
float g_liveH = 0;          // the height in use (0: g_height)
float g_tableZ = 0;         // the cloth's height under the view
ULONGLONG g_heightSaveAt = 0;
float liveHeight() { return g_liveH > 0 ? g_liveH : g_height; }
float liveFov(float h) { return 2.0f * atanf(g_frameHalf / h) * 57.29578f; }
float liveNear(float h) { return std::max(0.2f, h - 0.85f); }  // nothing above 0.85 m over the cloth is drawn (the lamp)
// vodkafix.5: the room's ceiling over the table (0 = none found). Above it the game stops drawing the room (the
// overhead view went brown at 4.5 m in the bar), so the view never goes higher than just under it.
float g_ceiling = 0;
float usedHeight() {
    float h = liveHeight();
    if (g_ceiling > 0) h = std::min(h, std::max(1.2f, g_ceiling - 0.15f));
    return h;
}

template <typename R, typename... A>
R call(uint64_t hash, const A&... a) { return g_inv.call<R>(hash, a...); }

bool camExists(int32_t cam) { return cam != 0 && call<bool>(N::CAMERA::DOES_CAM_EXIST, cam); }
bool gameplayCamRendering() { return call<bool>(N::CAMERA::IS_GAMEPLAY_CAM_RENDERING); }

// How far the table's top reaches from its origin along (dx, dy): straight-down rays every 5 cm
// until one finds nothing at the height of the surface (the floor is far below). Rails, balls and
// the cue are on the table and count.
float reach(const NativeHandle& me, float cx, float cy, float surface, float dx, float dy) {
    vise::game::World world(g_inv);
    float d = 0.0f;
    for (float t = 0.05f; t <= 2.5f; t += 0.05f) {
        float x = cx + dx * t, y = cy + dy * t;
        auto hit = world.raycast(Vec3{x, y, surface + 0.3f}, Vec3{x, y, surface - 0.15f}, -1, me, 7);
        if (!hit || !hit->hit) break;
        d = t;
    }
    return d;
}

// What measuring a table model found: whether it is a pool table, where the middle of its top is
// from the model's origin (along its forward and right axes), and which axis is the long one.
struct Shape {
    uint64_t model;
    bool pool;
    float midF, midR;
    bool longForward;
};

// A pool table: a top of pool-table size and shape (about 2.5 x 1.4 m with its rails, twice as long
// as wide), or a model in table_models. Measured once per model and remembered.
const Shape* tableShape(const NativeHandle& me, const NativeHandle& obj, float ox, float oy, float surface, float heading) {
    uint64_t model = call<uint64_t>(N::ENTITY::GET_ENTITY_MODEL, obj);
    static std::vector<Shape> known;
    for (auto& k : known)
        if (k.model == model) return &k;
    bool listed = false;
    for (uint64_t m : g_tableModels) listed = listed || m == model;
    float fx = -sinf(heading), fy = cosf(heading);  // the model's forward axis; right is (fy, -fx)
    float f1 = reach(me, ox, oy, surface, fx, fy), f2 = reach(me, ox, oy, surface, -fx, -fy);
    float r1 = reach(me, ox, oy, surface, fy, -fx), r2 = reach(me, ox, oy, surface, -fy, fx);
    float a = f1 + f2, b = r1 + r2;
    float len = a > b ? a : b, wid = a > b ? b : a;
    bool shaped = len >= 1.8f && len <= 3.4f && wid >= 0.9f && wid <= 2.0f && len >= wid * 1.5f && len <= wid * 2.6f;
    Shape sh{model, shaped || listed, (f1 - f2) * 0.5f, (r1 - r2) * 0.5f, a >= b};
    char msg[240];
    sprintf_s(msg,
              "Pool+ camera: table model 0x%016llX measures %.2f x %.2f m (middle %.2f m forward, %.2f m right of "
              "its origin): %s",
              static_cast<unsigned long long>(model), len, wid, sh.midF, sh.midR,
              shaped ? "a pool table" : listed ? "not pool-table shaped, but in table_models" : "not a pool table");
    logLine(msg);
    if (known.size() >= 256) known.erase(known.begin());
    known.push_back(sh);
    return &known.back();
}

// A straight-down ray at (x, y) through the table surface. True with the table's
// centre, surface height and heading when it hits an object whose origin is well
// below the surface (a table, not a ball resting on it).
bool probeTable(const NativeHandle& me, float x, float y, float surface, float& tx, float& ty, float& tz, float& tyaw) {
    auto hit = vise::game::World(g_inv).raycast(Vec3{x, y, surface + 0.6f}, Vec3{x, y, surface - 0.6f}, -1, me, 7);
    if (!hit || !hit->hit) return false;
    NativeHandle obj = hit->entity;
    if (!obj.valid() || hit->normal.z < 0.9f || !call<bool>(N::ENTITY::IS_ENTITY_AN_OBJECT, obj)) return false;
    Vec3 o = call<Vec3>(N::ENTITY::GET_ENTITY_COORDS, obj, false);
    if (o.z > hit->coords.z - 0.3f) return false;  // a ball or something else lying on the table
    float ox = o.x - x, oy = o.y - y;
    if (ox * ox + oy * oy > 2.5f * 2.5f) return false;
    float th = call<float>(N::ENTITY::GET_ENTITY_HEADING, obj);
    const Shape* sh = tableShape(me, obj, o.x, o.y, hit->coords.z, th);
    if (!sh->pool && !g_anyTable) return false;
    // Centre on the middle of the table's top, not the model's origin.
    float fx = -sinf(th), fy = cosf(th);
    tx = o.x + fx * sh->midF + fy * sh->midR;
    ty = o.y + fy * sh->midF - fx * sh->midR;
    tz = hit->coords.z;
    // Always the same way round: the long sides across the screen, the model's forward end (or, for
    // a table long along its right axis, its right end) on the right of the screen; flip turns it.
    // Screen right is the yaw's right: a yaw of heading + 90 degrees puts forward on the right.
    tyaw = sh->longForward ? th + 1.5707963f : th;
    if (g_flip) tyaw += 3.1415927f;
    return true;
}

bool findTable(const NativeHandle& me, float x, float y, float surface, float& tx, float& ty, float& tz, float& tyaw) {
    // Right where the game camera looks first; then a little to each side, in case a ball is there.
    static const float off[][2] = {{0, 0}, {0.2f, 0}, {-0.2f, 0}, {0, 0.2f}, {0, -0.2f}, {0.4f, 0.4f}, {-0.4f, -0.4f}};
    for (auto& d : off)
        if (probeTable(me, x + d[0], y + d[1], surface, tx, ty, tz, tyaw)) return true;
    return false;
}

// vodkafix.5: straight-up rays from four spots round the table (not its middle, where the lamp hangs), from 1.3 m over
// the cloth (above heads and the cue) to 15 m. The highest hit is taken as the ceiling.
float ceilingOver(const NativeHandle& me, float cx, float cy, float tz, float yaw) {
    vise::game::World world(g_inv);
    float fx = -sinf(yaw), fy = cosf(yaw), rx = cosf(yaw), ry = sinf(yaw);
    static const float off[4][2] = {{0.9f, 0.45f}, {-0.9f, 0.45f}, {0.9f, -0.45f}, {-0.9f, -0.45f}};
    float best = 0;
    int hits = 0;
    for (auto& o : off) {
        float x = cx + rx * o[0] + fx * o[1], y = cy + ry * o[0] + fy * o[1];
        auto hit = world.raycast(Vec3{x, y, tz + 1.3f}, Vec3{x, y, tz + 15.0f}, -1, me, 7);
        if (!hit || !hit->hit) continue;
        hits++;
        best = std::max(best, hit->coords.z - tz);
    }
    static float logged = -1;
    if (best != logged) {
        logged = best;
        char msg[200];
        if (hits)
            sprintf_s(msg, "Pool+ camera: ceiling %.2f m over the table (%d of 4 rays): the overhead view stays below %.2f m", best, hits,
                      std::max(1.2f, best - 0.15f));
        else
            sprintf_s(msg, "Pool+ camera: no ceiling found over the table: the overhead view uses the height as set");
        logLine(msg);
    }
    return hits ? best : 0;
}

// Where the overhead camera goes, from the game camera: the point its view ray
// meets the table surface. False when it isn't looking down at a table near the player.
bool overheadPose(Vec3& pos, float& yaw) {
    if (!gameplayCamRendering()) return false;  // the pool game's own shot camera is on
    NativeHandle me = call<NativeHandle>(N::PLAYER::PLAYER_PED_ID);
    if (!me.valid()) return false;
    if (call<float>(N::ENTITY::GET_ENTITY_SPEED, me) > 0.5f) return false;  // walking or running: not at a table
    Vec3 p = call<Vec3>(N::ENTITY::GET_ENTITY_COORDS, me, false);
    Vec3 c = call<Vec3>(N::CAMERA::GET_FINAL_RENDERED_CAM_COORD);
    Vec3 r = call<Vec3>(N::CAMERA::GET_FINAL_RENDERED_CAM_ROT, int32_t{2});  // radians: x pitch, z yaw
    float pitch = r.x;
    yaw = r.z;
    if (pitch > -0.15f) return false;  // not looking down
    float dx = -sinf(yaw) * cosf(pitch), dy = cosf(yaw) * cosf(pitch), dz = sinf(pitch);
    float surface = p.z - g_tableDrop;
    float t = (surface - c.z) / dz;
    if (t <= 0.0f || t > 5.0f) return false;
    float hx = c.x + dx * t, hy = c.y + dy * t;
    float ddx = hx - p.x, ddy = hy - p.y;
    if (ddx * ddx + ddy * ddy > 3.0f * 3.0f) return false;
    // Best: find the table under that point and square the view to it, long sides across the screen.
    float tx, ty, tz, tyaw;
    if (findTable(me, hx, hy, surface, tx, ty, tz, tyaw)) {
        yaw = tyaw;
        g_tableZ = tz;
        g_ceiling = ceilingOver(me, tx, ty, tz, tyaw);
        float h = usedHeight();
        pos = Vec3{tx, ty, tz + h};
        g_useFov = liveFov(h);
        return true;
    }
    return false;  // not over a pool table: R3 does nothing
}

void startOverhead(const Vec3& pos, float yaw) {
    vise::game::Camera cams(g_inv);
    g_cam = cams.create_camera(vise::game::joaat32("DEFAULT_SCRIPTED_CAMERA"), false);
    if (!camExists(g_cam)) { g_cam = 0; return; }
    cams.set_coord(g_cam, pos, true);
    cams.set_rot(g_cam, Vec3{-1.5707f, 0.0f, yaw}, 2, true);
    cams.set_fov(g_cam, g_useFov);
    // Above the table hangs a lamp: start drawing past it.
    g_inv.invoke_void(N::CAMERA::SET_CAM_NEAR_CLIP, g_cam, std::max(0.2f, g_nearClip + (usedHeight() - g_height)));
    cams.set_active(g_cam, true);
    cams.render_script_cams(true, false, 0, true, false, 0);
}

void stopOverhead() {
    if (g_cam == 0) return;
    vise::game::Camera cams(g_inv);
    if (camExists(g_cam)) {
        // Only hand the view back if ours is still the one shown: if the pool game switched to its
        // own shot camera meanwhile, leave that alone.
        if (call<bool>(N::CAMERA::IS_CAM_ACTIVE, g_cam)) {
            cams.set_active(g_cam, false);
            if (!gameplayCamRendering()) cams.render_script_cams(false, false, 0, true, false, 0);
        }
        cams.destroy_cam(g_cam, false);
    }
    g_cam = 0;
}

// ---- each script tick ------------------------------------------------------
bool g_was;
// The pool game also changes its camera on R3: for a moment after our press, keep ours in front.
ULONGLONG g_holdUntil = 0;
// vodkafix: stay_on. Count the times ours is put back in front; if the game takes the view back nearly every frame,
// stop fighting it (the old way: step aside and come back) until the view is toggled again.
ULONGLONG g_fightFrom = 0;
int g_fights = 0;
bool g_fightOff = false;
bool g_fightLogged = false;

bool keyDown(int vk) {
    if (!(GetAsyncKeyState(vk) & 0x8000)) return false;
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

// The overhead height, now (on the view if it is up) and saved to the ini a moment later.
void applyHeight(float want) {
    float h = std::clamp(want, 1.5f, 15.0f);
    if (h == liveHeight()) return;
    g_liveH = h;
    g_heightSaveAt = GetTickCount64() + 1500;
    h = usedHeight();  // never above the ceiling
    g_poseFov = liveFov(h);
    if (g_tableZ != 0) g_pose.z = g_tableZ + h;
    if (!g_on || g_cam == 0 || !camExists(g_cam)) return;
    vise::game::Camera cams(g_inv);
    g_useFov = g_poseFov;
    cams.set_coord(g_cam, g_pose, true);
    cams.set_fov(g_cam, g_useFov);
    g_inv.invoke_void(N::CAMERA::SET_CAM_NEAR_CLIP, g_cam, std::max(0.2f, g_nearClip + (h - g_height)));
}

// vodkafix.4: raise / lower the overhead view live.
void heightKeys() {
    static ULONGLONG last = 0;
    ULONGLONG now = GetTickCount64();
    float dt = last ? std::min(0.05f, (now - last) / 1000.0f) : 0.0f;
    last = now;
    if (g_heightSaveAt && now >= g_heightSaveAt) {
        g_heightSaveAt = 0;
        float h = liveHeight();
        wchar_t v[32];
        swprintf_s(v, L"%.2f", h);
        WritePrivateProfileStringW(L"camera", L"height", v, g_ini.c_str());
        swprintf_s(v, L"%.1f", liveFov(h));
        WritePrivateProfileStringW(L"camera", L"table_fov", v, g_ini.c_str());
        swprintf_s(v, L"%.2f", g_nearClip + (h - g_height));
        WritePrivateProfileStringW(L"camera", L"near_clip", v, g_ini.c_str());
        char msg[160];
        sprintf_s(msg, "Pool+ camera: height %.2f m (fov %.1f) saved in PoolPlus.ini", h, liveFov(h));
        logLine(msg);
    }
    if (!g_on || g_cam == 0 || !camExists(g_cam)) return;
    int dir = (keyDown(VK_ADD) || keyDown(VK_OEM_6) ? 1 : 0) - (keyDown(VK_SUBTRACT) || keyDown(VK_OEM_4) ? 1 : 0);
    if (!dir || dt <= 0) return;
    applyHeight(liveHeight() * (1.0f + 0.6f * dir * dt));
}

void onTickInner();
void VISE_CALL onTick(void*, double) {
    if (!g_inv.ready()) return;
    onTickInner();
    heightKeys();
    poolplus::board::g_overhead = g_on && g_cam != 0 && call<bool>(N::CAMERA::IS_CAM_RENDERING, g_cam);
}

void onTickInner() {
    bool h = held();
    bool pressed = h && !g_was;
    g_was = h;
    if (pressed) {
        if (g_on) {
            g_on = false;
            stopOverhead();
        } else {
            Vec3 pos;
            float yaw;
            if (overheadPose(pos, yaw)) {
                g_on = true;
                g_pose = pos;
                g_poseYaw = yaw;
                g_poseFov = g_useFov;
                startOverhead(pos, yaw);
                g_holdUntil = GetTickCount64() + 1500;
                g_fightOff = false;
                g_fights = 0;
            }
        }
    } else if (g_on) {
        NativeHandle me = call<NativeHandle>(N::PLAYER::PLAYER_PED_ID);
        Vec3 p = call<Vec3>(N::ENTITY::GET_ENTITY_COORDS, me, false);
        float dx = p.x - g_pose.x, dy = p.y - g_pose.y;
        if (dx * dx + dy * dy > 4.0f * 4.0f) {
            // Walked away from the table: off.
            g_on = false;
            stopOverhead();
        } else if (g_cam != 0 && camExists(g_cam) && GetTickCount64() < g_holdUntil &&
                   !call<bool>(N::CAMERA::IS_CAM_RENDERING, g_cam)) {
            // The same R3 press switched the pool game to its own camera: put ours back in front.
            vise::game::Camera cams(g_inv);
            cams.set_active(g_cam, true);
            cams.render_script_cams(true, false, 0, true, false, 0);
        } else if (g_stayOn && !g_fightOff && g_cam != 0 && camExists(g_cam) && poolplus::nineball::inPoolGame() &&
                   !call<bool>(N::CAMERA::IS_CAM_RENDERING, g_cam)) {
            // vodkafix: in a pool game the stick (aiming) and each shot switch the game to its own camera. Rather than
            // drop ours and rebuild it later (the view jumping back and forth), put ours straight back in front.
            ULONGLONG now = GetTickCount64();
            if (now - g_fightFrom > 2000) {
                g_fightFrom = now;
                g_fights = 0;
            }
            if (++g_fights > 45) {
                g_fightOff = true;
                logLine("Pool+ camera: stay_on: the game takes its camera back nearly every frame here; the overhead view steps aside "
                        "for its camera as before (until the view is toggled again)");
            } else {
                if (!g_fightLogged) {
                    g_fightLogged = true;
                    logLine("Pool+ camera: stay_on: the game switched to its own camera during the pool game; the overhead view stays in front");
                }
                vise::game::Camera cams(g_inv);
                cams.set_active(g_cam, true);
                cams.render_script_cams(true, false, 0, true, false, 0);
            }
        } else if (g_cam != 0 && (!camExists(g_cam) || !call<bool>(N::CAMERA::IS_CAM_RENDERING, g_cam))) {
            // The pool game's shot camera (or a cutscene) took over: drop ours without touching
            // what is shown, and come back once the game's own camera is back.
            if (camExists(g_cam)) vise::game::Camera(g_inv).destroy_cam(g_cam, false);
            g_cam = 0;
        } else if (g_cam == 0 && gameplayCamRendering()) {
            g_useFov = g_poseFov;
            startOverhead(g_pose, g_poseYaw);
        }
    }
}

}  // namespace

namespace poolplus::camera {

void attach(const vise::Host& api, HMODULE module, const std::wstring& ini) {
    g_module = module;
    g_ini = ini;
    loadSettings();
    g_host = api;
    g_inv.bind(api);
    char msg[160];
    sprintf_s(msg, "Pool+ camera: %s toggles the overhead view at a pool table (height %.2f m, fov %.0f)",
              g_dsMask == 0x40 ? "L3" : g_dsMask ? "R3" : "no controller button (keyboard only)", g_height, g_tableFov);
    logLine(msg);
}

void VISE_CALL tick(void* user, double dt) { onTick(user, dt); }

bool overheadOn() { return g_on; }
int padButton() { return g_dsMask == 0x80 ? 1 : g_dsMask == 0x40 ? 2 : 0; }
void setPadButton(int b) {
    g_dsMask = b == 1 ? 0x80 : b == 2 ? 0x40 : 0;
    g_xiMask = b == 1 ? XINPUT_GAMEPAD_RIGHT_THUMB : b == 2 ? XINPUT_GAMEPAD_LEFT_THUMB : 0;
    WritePrivateProfileStringW(L"camera", L"button", b == 1 ? L"r3" : b == 2 ? L"l3" : L"off", g_ini.c_str());
}
bool stayOn() { return g_stayOn; }
void setStayOn(bool on) {
    g_stayOn = on;
    WritePrivateProfileStringW(L"camera", L"stay_on", on ? L"1" : L"0", g_ini.c_str());
}
float height() { return usedHeight(); }
void setHeight(float h) {
    if (g_inv.ready()) applyHeight(h);
}

int key() { return g_key; }

void stop() {
    // From a tick, where natives can be called: hand the game's camera back first.
    if (g_inv.ready()) {
        g_on = false;
        stopOverhead();
    }
    detach();
}

void detach() {
    poolplus::board::g_overhead = false;
    if (!g_host) return;
    hidClose();
    logLine("Pool+ camera: unloaded");
    g_host = vise::Host(nullptr);
    g_inv = vise::game::NativeInvoker();
}

}  // namespace poolplus::camera
