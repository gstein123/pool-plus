// Pool+ 9-ball (NineBall 1.8.0 until Pool+ 3.0): 9-ball for the pool minigame, with a choice of 8-ball or
// 9-ball when a game starts.
//
// One of Pool+'s two features (src\PoolPlus.cpp wires it to VISE: attach, tick, detach), for game build 1.0.2.1.
//
// What it does, and through what:
//   * Finds the pool game. The game keeps one "pool table simulation" per game of pool; the plugin
//     reads the game's list of them (read-only, ReadProcessMemory on our own process, after checking
//     that the game image is build 1.0.2.1 and that the code it relies on is byte for byte the same).
//   * The choice, before the break: the game's own small list menu (the one a fridge or a shop
//     counter opens) with 8-Ball and 9-Ball, or the D-pad (ini), or the keys 8 and 9. Nothing
//     chosen: 8-ball, and the plugin only watches.
//   * 9-ball: puts the balls 1..9 in a diamond and takes 10..15 out of play, with the game's own
//     MISC::_SET_POOL_BALL_POSITION, then calls every shot by the 9-ball rules from the game's own
//     record of the shot (first ball hit, cushions, pockets), and puts the 9 back after a foul.
//   * The game's 8-ball script still runs underneath: it decides who shoots, its own fouls and its
//     own end of game. The plugin cannot change that; README.md says what that means in play.
//
//   * The computer opponent (ai_nine): its shots that would not hit the lowest ball first are replaced
//     by a shot at the lowest ball (src\aim.hpp: pot, straight hit, kicks, last-resort safety).
//   * The calls on screen: by default through the companion Luau script scripts\poolplus_hud.luau,
//     which shows them as the game's own notices (hud_style = luau).
//   * Research mode (ini, off by default; src\research.hpp): writes what the pool script is and
//     what it keeps in memory to files, read-only, so a later version can take the rules over.
//     trap = 1 (src\trap.hpp): hardware breakpoints on four pool natives note who calls them, dump the
//     pool program's bytecode and watch its state at the plugin's events.
//   * ai_intercept (1.5.0; src\trap.hpp, src\intercept.hpp): the computer's shot is replaced inside the
//     game's own MISC::_HIT_POOL_CUE_BALL call, before any ball moves; the 1.4 replay is the fallback.
//
// Everything it sees and decides goes to vise.log with "Pool+ 9-ball:" in front.
// Settings: PoolPlus.ini beside the .asi ([game], [nineball], [ai], [rules], [research], [debug]). The game facts this is built on: docs\game-notes.md.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <xinput.h>
#include <intrin.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include <vise.hpp>
#include <vise_game.hpp>
#include <vise_natives.hpp>

#include "rules.hpp"
#include "aim.hpp"
#include "skill.hpp"
#include "bytecode.hpp"
#include "intercept.hpp"
#include "takeover.hpp"
#include "nineball.hpp"
#include "../common/board.hpp"  // vodkafix: the scoreboard
#include "../camera/camera.hpp"  // vodkafix.5: the menu sets the camera's settings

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
std::wstring g_ini;  // PoolPlus.ini (src\PoolPlus.cpp chooses it)

void logf(const char* fmt, ...) {
    if (!g_host) return;
    char buf[1100];
    int n = sprintf_s(buf, "Pool+ 9-ball: ");
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
    va_end(ap);
    if (m < 0) return;
    size_t len = strnlen(buf, sizeof(buf));
    g_host.log(VISE_LOG_INFO, std::string_view(buf, len));
}

// ---- settings --------------------------------------------------------------------------------------
enum Mode { kChoose, kAlways8, kAlways9 };
enum Picker { kPickMenu, kPickDpad };

Mode g_mode = kChoose;
Picker g_picker = kPickMenu;
int g_menuMs = 10000;
int g_key8 = '8', g_key9 = '9';
float g_tableDist = 4.0f;
bool g_randomRack = true, g_swap89 = false, g_hud = true;
int g_restMs = 800;
bool g_log8 = true, g_logThreads = true, g_verbose = true;
enum HudStyle { kHudLog, kHudHint, kHudPrompt, kHudBottom, kHudLuau };
HudStyle g_hudStyle = kHudLuau;
std::wstring g_hudKindW = L"tip";
bool g_trapWanted;  // [research] trap = 1: hardware breakpoints on four pool natives (src\trap.hpp)
bool g_aiNine = true;  // aim the computer's shots at the lowest ball (see aiTakeOver)
bool g_aiIntercept = true;  // ... from inside the game's own call, before any ball moves (src\trap.hpp intercept)
bool g_rulesWanted = true;  // [rules] rules = 1: the pool script plays 9-ball rules in 9-ball games (src\takeover.hpp)
float g_hudSeconds = 3.5f;
bool g_enforce = true;  // put the cue ball back where it stopped after a legal shot (see enforceCue)
int g_difficulty = nb::kSkillDefault;  // [ai] difficulty 0..100: the computer's skill (src\skill.hpp); 100 = the 1.7.1 planner
uint64_t g_skillSeed;                  // [ai] seed, 0 = from the clock at load (logged)
bool g_marker = true;                  // [nineball] ball_marker: a pulsing light over the ball on, on your turn
int g_markerMs = 3000;                 // [nineball] marker_seconds

std::wstring pluginDir() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(g_module, p, MAX_PATH);
    std::wstring s = p;
    size_t slash = s.find_last_of(L"\\/");
    s.resize(slash == std::wstring::npos ? 0 : slash + 1);
    return s;
}

// PoolPlus.ini beside the plugin, whatever the plugin file is called (Ignition renames plugins).
std::wstring iniStr(const std::wstring& ini, const wchar_t* sec, const wchar_t* key, const wchar_t* def) {
    wchar_t buf[128];
    GetPrivateProfileStringW(sec, key, def, buf, 128, ini.c_str());
    std::wstring s = buf;
    size_t cut = s.find_first_of(L";#");  // a comment after the value
    if (cut != std::wstring::npos) s.resize(cut);
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t')) s.pop_back();
    return s;
}
int iniInt(const std::wstring& ini, const wchar_t* sec, const wchar_t* key, int def) {
    std::wstring s = iniStr(ini, sec, key, L"");
    if (s.empty()) return def;
    wchar_t* end = nullptr;
    long v = wcstol(s.c_str(), &end, 0);  // 0x.. works too
    return end == s.c_str() ? def : static_cast<int>(v);
}
float iniFloat(const std::wstring& ini, const wchar_t* sec, const wchar_t* key, float def) {
    std::wstring s = iniStr(ini, sec, key, L"");
    if (s.empty()) return def;
    wchar_t* end = nullptr;
    double v = wcstod(s.c_str(), &end);
    return end == s.c_str() ? def : static_cast<float>(v);
}
bool usableKey(int vk) {
    // Not the keys other mods on this setup use: B (Pool+'s camera, once PoolOverhead), F4..F11, Page Up/Down (VISE's
    // trainer), Home and Insert (x3GPS).
    if (vk <= 0 || vk > 0xFE) return false;
    if (vk == 'B' || (vk >= VK_F4 && vk <= VK_F11) || vk == VK_PRIOR || vk == VK_NEXT || vk == VK_HOME || vk == VK_INSERT)
        return false;
    return true;
}

// vodkafix settings ([vodkafix] in PoolPlus.ini; every feature can be switched off on its own)
bool g_xGroup = true;        // group_indicator: your group (solids / stripes / on the 8) on screen in 8-ball
int g_xGroupKey = 'G';       // group_key: shows it again (0 = no key)
bool g_xBih = true;          // ball_in_hand_anywhere: after the opponent's foul, move the cue ball anywhere
float g_xBihSpeed = 0.40f;   // ball_in_hand_speed: metres per second the cue ball moves while a direction is held
bool g_xOpen8 = true;        // open_table_8ball: the break gives no groups
bool g_xRail8 = true;        // rail_rule_8ball: after the first contact a ball must go down or touch a cushion
bool g_xBoard = true;        // scoreboard: the bar over the overhead view (B)
int g_xBihTestKey = 0;      // ball_in_hand_test_key: gives you ball in hand on your turn (for trying it out); 0 = none
bool g_xHideObjPath = false;  // hide_object_path: the game's line of where the object ball goes
bool g_xHideCuePath = false;
bool g_xDirectHighlight = true;
bool g_xWatchCpu = true;  // watch_computer: a wide view of the table on the computer's turn instead of the close-up  // direct_highlight_only: the game lights a ball only when the cue ball meets it first, straight  // hide_cue_path: the game's line of where the cue ball goes after contact
int g_xMenuKey = VK_F2;      // menu_key: opens the Pool+ settings menu (0 = no menu)
bool g_xWalkLog = true;      // log_walk: research lines on how the game walks you round the table
bool g_xOppPot = true;       // legal_opponent_pot_8ball: own group hit first, only the other group potted: no foul
float g_xWalk = 3.0f;        // walk_speed: how fast your character walks round the table in a pool game (1 = the game's own)
bool g_walkSet = false;      // the override was set (so it is put back to 1 when the game ends)
bool g_researchWanted, g_researchFull, g_researchDumps;
std::vector<uint32_t> g_probeList;

void loadSettings() {
    const std::wstring& ini = g_ini;
    std::wstring mode = iniStr(ini, L"game", L"mode", L"choose");
    if (mode == L"8" || _wcsicmp(mode.c_str(), L"8ball") == 0) g_mode = kAlways8;
    else if (mode == L"9" || _wcsicmp(mode.c_str(), L"9ball") == 0) g_mode = kAlways9;
    else g_mode = kChoose;  // "choose", and "ask" from version 1.0
    std::wstring picker = iniStr(ini, L"game", L"picker", L"menu");
    g_picker = _wcsicmp(picker.c_str(), L"dpad") == 0 ? kPickDpad : kPickMenu;
    g_menuMs = std::clamp(iniInt(ini, L"game", L"menu_seconds", 10), 2, 20) * 1000;
    int k8 = iniInt(ini, L"game", L"key_8ball", '8'), k9 = iniInt(ini, L"game", L"key_9ball", '9');
    g_key8 = k8 == 0 ? 0 : usableKey(k8) ? k8 : '8';
    g_key9 = k9 == 0 ? 0 : usableKey(k9) ? k9 : '9';
    g_tableDist = std::clamp(iniFloat(ini, L"game", L"table_distance", 4.0f), 1.5f, 15.0f);
    g_randomRack = iniInt(ini, L"nineball", L"random_rack", 1) != 0;
    g_swap89 = iniInt(ini, L"nineball", L"swap_8_and_9", 0) != 0;
    g_hud = iniInt(ini, L"nineball", L"hud", 1) != 0;
    std::wstring style = iniStr(ini, L"nineball", L"hud_style", L"luau");
    g_hudStyle = _wcsicmp(style.c_str(), L"prompt") == 0   ? kHudPrompt
                 : _wcsicmp(style.c_str(), L"bottom") == 0 ? kHudBottom
                 : _wcsicmp(style.c_str(), L"log") == 0    ? kHudLog
                 : _wcsicmp(style.c_str(), L"hint") == 0   ? kHudHint
                                                           : kHudLuau;
    // Which of the game's notices the companion script uses: tip, toast, banner, big, card, or cycle
    // (each call the next kind, the kind's name in front: to find the one at the bottom of the screen).
    g_hudKindW = iniStr(ini, L"nineball", L"hud_kind", L"toast");
    {
        static const wchar_t* kinds[] = {L"tip", L"toast", L"banner", L"big", L"card", L"cycle"};
        bool okKind = false;
        for (const wchar_t* k : kinds) okKind = okKind || _wcsicmp(g_hudKindW.c_str(), k) == 0;
        if (!okKind) g_hudKindW = L"toast";
        for (auto& ch : g_hudKindW) ch = static_cast<wchar_t>(towlower(ch));
    }
    g_trapWanted = iniInt(ini, L"research", L"trap", 0) != 0;
    g_hudSeconds = std::clamp(iniFloat(ini, L"nineball", L"hud_seconds", 3.5f), 1.5f, 8.0f);
    g_enforce = iniInt(ini, L"nineball", L"enforce", 1) != 0;
    g_aiNine = iniInt(ini, L"nineball", L"ai_nine", 1) != 0;
    g_aiIntercept = iniInt(ini, L"nineball", L"ai_intercept", 1) != 0;
    g_rulesWanted = iniInt(ini, L"rules", L"rules", 1) != 0;
    g_restMs = std::clamp(iniInt(ini, L"nineball", L"rest_ms", 800), 300, 5000);
    g_difficulty = nb::clampDifficulty(iniInt(ini, L"ai", L"difficulty", nb::kSkillDefault));
    {
        std::wstring seed = iniStr(ini, L"ai", L"seed", L"0");
        g_skillSeed = wcstoull(seed.c_str(), nullptr, 0);
        if (g_skillSeed == 0) g_skillSeed = GetTickCount64() * 0x9E3779B97F4A7C15ull ^ GetCurrentProcessId();
    }
    g_marker = iniInt(ini, L"nineball", L"ball_marker", 1) != 0;
    g_markerMs = static_cast<int>(std::clamp(iniFloat(ini, L"nineball", L"marker_seconds", 3.0f), 1.0f, 10.0f) * 1000.0f);
    g_xGroup = iniInt(ini, L"vodkafix", L"group_indicator", 1) != 0;
    {
        int k = iniInt(ini, L"vodkafix", L"group_key", 'G');
        g_xGroupKey = k == 0 ? 0 : usableKey(k) ? k : 'G';
    }
    g_xBih = iniInt(ini, L"vodkafix", L"ball_in_hand_anywhere", 1) != 0;
    g_xBihSpeed = std::clamp(iniFloat(ini, L"vodkafix", L"ball_in_hand_speed", 0.40f), 0.05f, 2.0f);
    g_xOpen8 = iniInt(ini, L"vodkafix", L"open_table_8ball", 1) != 0;
    g_xRail8 = iniInt(ini, L"vodkafix", L"rail_rule_8ball", 1) != 0;
    g_xBoard = iniInt(ini, L"vodkafix", L"scoreboard", 1) != 0;
    g_xOppPot = iniInt(ini, L"vodkafix", L"legal_opponent_pot_8ball", 1) != 0;
    g_xWalkLog = iniInt(ini, L"vodkafix", L"log_walk", 1) != 0;
    g_xHideObjPath = iniInt(ini, L"vodkafix", L"hide_object_path", 0) != 0;
    g_xHideCuePath = iniInt(ini, L"vodkafix", L"hide_cue_path", 0) != 0;
    g_xDirectHighlight = iniInt(ini, L"vodkafix", L"direct_highlight_only", 1) != 0;
    g_xWatchCpu = iniInt(ini, L"vodkafix", L"watch_computer", 1) != 0;
    {
        int k = iniInt(ini, L"vodkafix", L"menu_key", VK_F2);
        g_xMenuKey = k != 0 && usableKey(k) ? k : 0;
    }
    {
        int k = iniInt(ini, L"vodkafix", L"ball_in_hand_test_key", 0);
        g_xBihTestKey = k != 0 && usableKey(k) ? k : 0;
    }
    g_xWalk = std::clamp(iniFloat(ini, L"vodkafix", L"walk_speed", 3.0f), 1.0f, 10.0f);
    poolplus::board::g_enabled = g_xBoard;
    g_log8 = iniInt(ini, L"debug", L"log_8ball_shots", 1) != 0;
    g_logThreads = iniInt(ini, L"debug", L"log_script_threads", 1) != 0;
    g_verbose = iniInt(ini, L"debug", L"verbose", 1) != 0;
    g_researchWanted = iniInt(ini, L"research", L"research", 0) != 0;
    g_researchFull = iniInt(ini, L"research", L"full_heap_every_snapshot", 0) != 0;
    g_researchDumps = iniInt(ini, L"research", L"dumps", 0) != 0;
    // probe_cells: offsets (hex or decimal) into the script region, comma separated.
    g_probeList.clear();
    std::wstring cells = iniStr(ini, L"research", L"probe_cells", L"0x4415F0,0x5972C4,0x512EA0,0x54415C");
    for (size_t at = 0; at < cells.size() && g_probeList.size() < 24;) {
        size_t end = cells.find(L',', at);
        if (end == std::wstring::npos) end = cells.size();
        wchar_t* stop = nullptr;
        unsigned long v = wcstoul(cells.substr(at, end - at).c_str(), &stop, 0);
        if (stop && stop != cells.c_str() && v < 0x1000000ul && (v & 3) == 0) g_probeList.push_back(static_cast<uint32_t>(v));
        at = end + 1;
    }
}

// ---- the pad: DualSense from its HID reports, an Xbox pad through XInput ---------------------------
// Read on the script tick with overlapped reads (no thread of our own), and only while the choice
// is on screen. The device is opened shared, so the game and other plugins keep reading it.
struct Pad {
    bool left = false, right = false, up = false, down = false;
    float lx = 0, ly = 0;  // vodkafix: the left stick, -1..1, right and up positive
    bool l3 = false, l1 = false, r1 = false, create = false;
};

HANDLE g_hid = INVALID_HANDLE_VALUE;
OVERLAPPED g_ov;
BYTE g_report[128];
bool g_pending;
ULONGLONG g_nextOpen;
bool g_dsValid;
BYTE g_dsHat = 8, g_dsBtn = 0;
BYTE g_dsLX = 128, g_dsLY = 128;  // vodkafix: the left stick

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
        if (need < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) continue;
        std::vector<BYTE> buf(need);
        auto* det = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, det, need, nullptr, nullptr)) continue;
        HANDLE h = CreateFileW(det->DevicePath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        if (isDualSense(h)) found = h; else CloseHandle(h);
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

// The byte holding L1 R1 L2 R2 Create Options L3 R3; the byte before it has the D-pad in its low
// four bits (0 up, 2 right, 4 down, 6 left, the odd numbers between, 8 nothing).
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
    g_dsValid = false;
    g_dsHat = 8;
    g_dsBtn = 0;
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
        if (!g_ov.hEvent) { CloseHandle(g_hid); g_hid = INVALID_HANDLE_VALUE; return; }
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
        if (b >= 1) {
            g_dsBtn = g_report[b];
            g_dsHat = g_report[b - 1] & 0x0F;
            int sx = b == 6 ? 1 : b - 8;  // the left stick's X byte (Y follows)
            g_dsLX = g_report[sx];
            g_dsLY = g_report[sx + 1];
            g_dsValid = true;
        }
    }
}

Pad readPad() {
    Pad p;
    hidPoll();
    if (g_dsValid) {
        BYTE h = g_dsHat;
        p.up = h == 7 || h == 0 || h == 1;
        p.right = h >= 1 && h <= 3;
        p.down = h >= 3 && h <= 5;
        p.left = h >= 5 && h <= 7;
        p.l1 = (g_dsBtn & 0x01) != 0;
        p.r1 = (g_dsBtn & 0x02) != 0;
        p.create = (g_dsBtn & 0x10) != 0;
        p.l3 = (g_dsBtn & 0x40) != 0;
        p.lx = (static_cast<int>(g_dsLX) - 128) / 127.0f;
        p.ly = (128 - static_cast<int>(g_dsLY)) / 127.0f;
    }
    // XInput: asking an empty slot is slow, so the empty ones are asked again only twice a second.
    static ULONGLONG nextFull;
    static bool connected[XUSER_MAX_COUNT];
    ULONGLONG now = GetTickCount64();
    bool full = now >= nextFull;
    if (full) nextFull = now + 500;
    for (DWORD i = 0; i < XUSER_MAX_COUNT; i++) {
        if (!full && !connected[i]) continue;
        XINPUT_STATE s{};
        connected[i] = XInputGetState(i, &s) == ERROR_SUCCESS;
        if (!connected[i]) continue;
        WORD b = s.Gamepad.wButtons;
        p.left = p.left || (b & XINPUT_GAMEPAD_DPAD_LEFT);
        p.right = p.right || (b & XINPUT_GAMEPAD_DPAD_RIGHT);
        p.up = p.up || (b & XINPUT_GAMEPAD_DPAD_UP);
        p.down = p.down || (b & XINPUT_GAMEPAD_DPAD_DOWN);
        p.l3 = p.l3 || (b & XINPUT_GAMEPAD_LEFT_THUMB);
        p.l1 = p.l1 || (b & XINPUT_GAMEPAD_LEFT_SHOULDER);
        p.r1 = p.r1 || (b & XINPUT_GAMEPAD_RIGHT_SHOULDER);
        p.create = p.create || (b & XINPUT_GAMEPAD_BACK);
        float x = s.Gamepad.sThumbLX / 32767.0f, y = s.Gamepad.sThumbLY / 32767.0f;
        if (std::hypot(x, y) > std::hypot(p.lx, p.ly)) {
            p.lx = x;
            p.ly = y;
        }
    }
    return p;
}

// A key, only while the game's window is the one in front.
bool keyHeld(int vk) {
    if (vk == 0 || !(GetAsyncKeyState(vk) & 0x8000)) return false;
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

// ---- the game's pool state, read-only ---------------------------------------------------------------
// Offsets for game build 1.0.2.1 (docs\game-notes.md). Nothing is read until the image at g_base has
// that build's time stamp and size and the code below is byte for byte what these offsets came from.
constexpr DWORD kImageTimeStamp = 0x6AF783D4, kImageSize = 0x0B06D000;
constexpr uintptr_t kRvaSimList = 0x09DC5D20;  // pointer to { sims**, u16 count, u16 room, i32, i32 }
constexpr uintptr_t kSimPockets = 0x20;        // 6 x { x, y, z, radius }
constexpr uintptr_t kSimTable = 0x5E8;         // the table object, 0 until the script names it
constexpr uintptr_t kSimBallObj = 0x600;       // 16 x 16 bytes; the object is the second 8
constexpr uintptr_t kSimBalls = 0x700;         // 16 x 0x80
constexpr uintptr_t kBallPos = 0x30, kBallVel = 0x40, kBallPocket = 0x64, kBallOn = 0x68;
constexpr uintptr_t kSimShots = 0x1700;        // 16 x 0xBB90: 300 positions, 300 x RawEvent, frame count
constexpr uintptr_t kShotSize = 0xBB90, kShotEvents = 0x12C0, kShotFrames = 0xBB80;
constexpr uintptr_t kSimTail = 0xBD020;        // table axes and origin, then the shot state
constexpr size_t kTailSize = 0xD0;
constexpr size_t kTailPower = 0x80, kTailHeading = 0x84, kTailId = 0xA8, kTailFrame = 0xAC;
constexpr size_t kTailAiming = 0xBC, kTailHit = 0xBD, kTailCue = 0xBE;

struct Sig {
    uintptr_t rva;
    int n;
    BYTE bytes[36];
};
const Sig kSigs[] = {
    // START_POOL_TABLE_SIMULATION's body: mov rcx,[the sim list]
    {0x03E94FF0, 8, {0x48, 0x8B, 0x0D, 0x29, 0x0D, 0xF3, 0x05, 0xE9}},
    // find a sim by its id: the list's layout and the id at +0xBD0C8
    {0x03909240, 35, {0x66, 0x85, 0xD2, 0x74, 0x1B, 0x0F, 0xB7, 0xD2, 0x45, 0x31, 0xC9, 0x4A, 0x8B, 0x04, 0xC9, 0x44, 0x39, 0x80,
                      0xC8, 0xD0, 0x0B, 0x00, 0x74, 0x0A, 0x49, 0xFF, 0xC1, 0x4C, 0x39, 0xCA, 0x75, 0xEB, 0x31, 0xC0, 0xC3}},
    // pocket position: pockets at +0x20, table axes at +0xBD020
    {0x0390A190, 15, {0x44, 0x89, 0xC0, 0xC5, 0xF8, 0x28, 0x81, 0x20, 0xD0, 0x0B, 0x00, 0x48, 0xC1, 0xE0, 0x04}},
    // "is this ball in a pocket": balls at +0x700, 0x80 each, pocket at +0x64
    {0x03900E70, 19, {0x48, 0x63, 0xC2, 0x48, 0xC1, 0xE0, 0x07, 0x83, 0xBC, 0x01, 0x64, 0x07, 0x00, 0x00, 0x00, 0x0F, 0x99, 0xC0, 0xC3}},
    // "take this ball out of play": z at +0x38 becomes -0.1835, the on-table byte at +0x68 becomes 0
    {0x03900000, 27, {0x48, 0x63, 0xC2, 0x48, 0xC1, 0xE0, 0x07, 0xC7, 0x84, 0x01, 0x38, 0x07, 0x00, 0x00, 0x6D, 0xE7, 0x3B, 0xBE,
                      0xC6, 0x84, 0x01, 0x68, 0x07, 0x00, 0x00, 0x00, 0xC3}},
};

uintptr_t g_base;
enum MemState { kMemUnknown, kMemOk, kMemNo };
MemState g_mem = kMemUnknown;
int g_memTries;
ULONGLONG g_memNext;

// Reading our own process through ReadProcessMemory: a bad address is an error code, never a fault.
bool rd(uintptr_t addr, void* out, size_t n) {
    if (addr < 0x10000 || n == 0) return false;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(addr), out, n, &got) && got == n;
}

bool isGameImage(uintptr_t base) {
    BYTE h[0x400];
    if (!rd(base, h, sizeof(h)) || h[0] != 'M' || h[1] != 'Z') return false;
    DWORD pe;
    memcpy(&pe, h + 0x3C, 4);
    if (pe > sizeof(h) - 0x60 || memcmp(h + pe, "PE\0\0", 4) != 0) return false;
    WORD machine;
    DWORD stamp, size;
    memcpy(&machine, h + pe + 4, 2);
    memcpy(&stamp, h + pe + 8, 4);
    memcpy(&size, h + pe + 24 + 56, 4);
    return machine == 0x8664 && stamp == kImageTimeStamp && size == kImageSize;
}

// VISE writes "matched target image: ... base=0x..." to vise.log (one folder up) when it starts.
uintptr_t baseFromViseLog() {
    std::wstring path = pluginDir() + L"..\\vise.log";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return 0;
    std::string text(65536, '\0');
    DWORD got = 0;
    if (!ReadFile(f, text.data(), static_cast<DWORD>(text.size()), &got, nullptr)) got = 0;
    CloseHandle(f);
    text.resize(got);
    size_t line = text.find("matched target image:");
    if (line == std::string::npos) return 0;
    size_t eol = text.find('\n', line);
    size_t at = text.find("base=0x", line);
    if (at == std::string::npos || (eol != std::string::npos && at > eol)) return 0;
    return static_cast<uintptr_t>(_strtoui64(text.c_str() + at + 5, nullptr, 16));
}

uintptr_t scanForImage() {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uintptr_t a = reinterpret_cast<uintptr_t>(si.lpMinimumApplicationAddress);
    const uintptr_t end = reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress);
    MEMORY_BASIC_INFORMATION mbi;
    while (a < end && VirtualQuery(reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi)) == sizeof(mbi)) {
        uintptr_t b = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        if (mbi.State == MEM_COMMIT && mbi.AllocationBase == mbi.BaseAddress && mbi.RegionSize >= 0x1000 &&
            !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) && isGameImage(b))
            return b;
        uintptr_t next = b + mbi.RegionSize;
        if (next <= a) break;
        a = next;
    }
    return 0;
}

bool sigsMatch(uintptr_t base, int& bad) {
    for (int i = 0; i < static_cast<int>(sizeof(kSigs) / sizeof(kSigs[0])); i++) {
        BYTE b[36];
        if (!rd(base + kSigs[i].rva, b, kSigs[i].n) || memcmp(b, kSigs[i].bytes, kSigs[i].n) != 0) {
            bad = i;
            return false;
        }
    }
    return true;
}

// True once the game's pool state can be read. Tried a few times, then given up for the session.
bool memReady(ULONGLONG now) {
    if (g_mem != kMemUnknown) return g_mem == kMemOk;
    if (now < g_memNext) return false;
    g_memNext = now + 3000;
    g_memTries++;
    const char* how = "its module name";
    uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"game_scarlett_master.exe"));
    if (!base || !isGameImage(base)) {
        how = "vise.log";
        base = baseFromViseLog();
        if (!base || !isGameImage(base)) {
            how = "a search of this process";
            base = scanForImage();
        }
    }
    if (!base) {
        logf("memory: no image of game build 1.0.2.1 found in this process (try %d of 3)", g_memTries);
        if (g_memTries >= 3) {
            g_mem = kMemNo;
            logf("memory: giving up: the plugin can see that a pool game runs (through natives) but not the balls, so 9-ball is off");
        }
        return false;
    }
    int bad = -1;
    if (!sigsMatch(base, bad)) {
        g_mem = kMemNo;
        logf("memory: game image at 0x%016llX (found by %s) is build 1.0.2.1 but code check %d differs: 9-ball is off",
             static_cast<unsigned long long>(base), how, bad);
        return false;
    }
    g_base = base;
    g_mem = kMemOk;
    logf("memory: game image 1.0.2.1 at 0x%016llX (found by %s), all %d code checks match",
         static_cast<unsigned long long>(base), how, static_cast<int>(sizeof(kSigs) / sizeof(kSigs[0])));
    return true;
}

struct SimRef {
    uintptr_t ptr = 0;
    int id = -1;
};

// The pool simulations that exist now. -1: the list could not be read or makes no sense.
int listSims(SimRef* out, int room) {
    uintptr_t list = 0;
    if (!rd(g_base + kRvaSimList, &list, 8)) return -1;
    if (!list) return 0;  // the game has not made its list yet
    BYTE m[0x18];
    if (!rd(list, m, sizeof(m))) return -1;
    uintptr_t arr;
    WORD count;
    memcpy(&arr, m, 8);
    memcpy(&count, m + 8, 2);
    if (count == 0) return 0;
    if (count > 64 || !arr) return -1;
    int n = 0;
    for (int i = 0; i < count && n < room; i++) {
        uintptr_t p = 0;
        int32_t id = -1;
        if (!rd(arr + i * 8ull, &p, 8) || !p || !rd(p + kSimTail + kTailId, &id, 4) || id < 0 || id > 1023) return -1;
        out[n].ptr = p;
        out[n].id = id;
        n++;
    }
    return n;
}

struct Ball {
    float x = 0, y = 0, z = 0;     // table coordinates
    float vx = 0, vy = 0, vz = 0;
    int pocket = -1;
    bool on = false;               // on the bed
    bool obj = false;              // the script gave this slot a ball object
};

struct Snap {
    Ball b[nb::kBalls];
    float right[3] = {}, fwd[3] = {}, up[3] = {}, origin[3] = {};  // the table in the world
    int frame = 0;         // frames since the last hit (stops at 299)
    bool aiming = false, hit = false, cue = false;
    float power = 0, heading = 0;
    float spin[2] = {};    // +0xBD090: the strike offset of the last hit, as the game scaled it
    bool table = false;
    int objs = 0, onCount = 0;
};

bool finite3(const float* f) {
    return std::isfinite(f[0]) && std::isfinite(f[1]) && std::isfinite(f[2]) && std::fabs(f[0]) < 1e6f &&
           std::fabs(f[1]) < 1e6f && std::fabs(f[2]) < 1e6f;
}

bool readSnap(const SimRef& sim, Snap& s) {
    static BYTE balls[nb::kBalls * 0x80];
    BYTE objs[nb::kBalls * 0x10];
    BYTE tail[kTailSize];
    uintptr_t table = 0;
    if (!rd(sim.ptr + kSimBalls, balls, sizeof(balls)) || !rd(sim.ptr + kSimBallObj, objs, sizeof(objs)) ||
        !rd(sim.ptr + kSimTail, tail, sizeof(tail)) || !rd(sim.ptr + kSimTable, &table, 8))
        return false;
    int32_t id;
    memcpy(&id, tail + kTailId, 4);
    if (id != sim.id) return false;  // not the simulation we were following any more
    s = Snap{};
    memcpy(s.right, tail + 0x00, 12);
    memcpy(s.fwd, tail + 0x10, 12);
    memcpy(s.up, tail + 0x20, 12);
    memcpy(s.origin, tail + 0x30, 12);
    if (!finite3(s.right) || !finite3(s.fwd) || !finite3(s.up) || !finite3(s.origin)) return false;
    memcpy(&s.power, tail + kTailPower, 4);
    memcpy(&s.heading, tail + kTailHeading, 4);
    memcpy(s.spin, tail + 0x70, 8);
    memcpy(&s.frame, tail + kTailFrame, 4);
    s.aiming = (tail[kTailAiming] & 1) != 0;
    s.hit = tail[kTailHit] == 1;
    s.cue = tail[kTailCue] != 0;
    s.table = table != 0;
    for (int i = 0; i < nb::kBalls; i++) {
        const BYTE* p = balls + i * 0x80;
        float pos[3], vel[3];
        memcpy(pos, p + kBallPos, 12);
        memcpy(vel, p + kBallVel, 12);
        if (!finite3(pos)) return false;
        Ball& b = s.b[i];
        b.x = pos[0]; b.y = pos[1]; b.z = pos[2];
        if (finite3(vel)) { b.vx = vel[0]; b.vy = vel[1]; b.vz = vel[2]; }
        memcpy(&b.pocket, p + kBallPocket, 4);
        b.on = p[kBallOn] == 1;
        uintptr_t o;
        memcpy(&o, objs + i * 0x10 + 8, 8);
        b.obj = o != 0;
        s.objs += b.obj;
        s.onCount += b.on;
    }
    return true;
}

void toWorld(const Snap& s, float x, float y, float& wx, float& wy) {
    wx = s.origin[0] + s.right[0] * x + s.fwd[0] * y;
    wy = s.origin[1] + s.right[1] * x + s.fwd[1] * y;
}

// One ball's frames of the last shot. Returns the number of frames, -1 if it could not be read.
int readShot(const SimRef& sim, int ball, nb::RawEvent* ev) {
    uintptr_t rec = sim.ptr + kSimShots + ball * kShotSize;
    int32_t frames = 0;
    if (!rd(rec + kShotFrames, &frames, 4)) return -1;
    if (frames <= 0) return 0;
    if (frames > nb::kMaxFrames) frames = nb::kMaxFrames;
    if (!rd(rec + kShotEvents, ev, static_cast<size_t>(frames) * sizeof(nb::RawEvent))) return -1;
    return frames;
}

// ---- natives -----------------------------------------------------------------------------------------
// The argument layouts are read from the game's own native handlers (docs\game-notes.md).

// MISC::_GET_POCKET_POSITION_ON_POOL_TABLE(sim, pocket 0..5, out) -> bool. The handler writes four
// floats with an aligned store, so the buffer is 16-byte aligned. No such sim: false, nothing done.
bool nativePocket(int sim, int pocket, float out[3]) {
    if (sim < 0 || pocket < 0 || pocket > 5) return false;
    alignas(16) float v[4] = {};
    auto ok = g_inv.try_call<bool>(N::MISC::_GET_POCKET_POSITION_ON_POOL_TABLE, static_cast<int32_t>(sim),
                                   static_cast<int32_t>(pocket), &v[0]);
    if (!ok.has_value() || !*ok) return false;
    out[0] = v[0]; out[1] = v[1]; out[2] = v[2];
    return true;
}

// MISC::_SET_POOL_BALL_POSITION(sim, ball, x and y packed in one cell): world x and y. For an object
// ball the game takes the place as it is; outside the bed it takes the ball out of play.
// Called for slots 1..15 (the rack) and, from enforceCue only, for slot 0 (the cue ball; the handler
// looks the slot up like any other and the next reading must show the ball there).
bool nativeSetBall(int sim, int slot, float wx, float wy) {
    if (sim < 0 || slot < 0 || slot >= nb::kBalls || !std::isfinite(wx) || !std::isfinite(wy)) return false;
    return g_inv.invoke_void(N::MISC::_SET_POOL_BALL_POSITION, static_cast<int32_t>(sim), static_cast<int32_t>(slot),
                             vise::game::detail::pack_f32_pair(wx, wy));
}

// MISC::_PLACE_POOL_BALLS(sim, false): the game's own 8-ball rack. Only used to undo a failed 9-ball rack.
bool nativeDefaultRack(int sim) {
    if (sim < 0) return false;
    return g_inv.invoke_void(N::MISC::_PLACE_POOL_BALLS, static_cast<int32_t>(sim), false);
}

bool playerPos(Vec3& p) {
    auto me = g_inv.try_call<NativeHandle>(N::PLAYER::PLAYER_PED_ID);
    if (!me.has_value() || !me->valid()) return false;
    auto c = g_inv.try_call<Vec3>(N::ENTITY::GET_ENTITY_COORDS, *me, false);
    if (!c.has_value() || !vise::game::is_finite(*c)) return false;
    p = *c;
    return true;
}

// The game's hint box, through VISE (VISE::_SHOW_HINT(title, body, seconds, 0, 0, 0, 0) -> id).
uint64_t g_hintHash;
int g_hintState;  // 0 not looked up, 1 there, 2 not there

// The game's hint box shows a large panel with a picture; kept as hud_style = hint.
void hintBox(const char* title, const char* body, float seconds) {
    if (g_hintState == 0) {
        g_hintState = g_host.resolve_native_name("VISE::_SHOW_HINT", &g_hintHash) == VISE_OK && g_hintHash ? 1 : 2;
        if (g_hintState == 2) logf("hud: VISE::_SHOW_HINT is not offered by this VISE: nothing is shown on screen, see this log");
    }
    if (g_hintState != 1) return;
    vise::NativeCall nc;
    nc.push_u64(reinterpret_cast<uintptr_t>(title));
    nc.push_u64(reinterpret_cast<uintptr_t>(body));
    nc.push_f32(seconds);
    for (int i = 0; i < 4; i++) nc.push_u32(0);
    if (!g_inv.call_raw(g_hintHash, nc)) {
        logf("hud: the hint call failed");
        return;
    }
    int id = nc.return_i32();
    if (id == 0) logf("hud: the game made no hint (id 0)");
    else if (g_verbose) logf("hud: hint id %d", id);
}

// A one-line note: the game's interaction prompt (the small line near the bottom of the screen, the
// recipe of VISE's own prompt_helpers.luau): PLAYER::_REGISTER_STANDALONE_INTERACTION on the player with
// the plain press definition, VISE::_SET_INTERACTION_PROMPT_TEXT for the words, _GRANT_INTERACTION to show
// it, and _UNREGISTER_STANDALONE_INTERACTION when the time is up. No picture. Its button does nothing.
constexpr int32_t kPromptDefinition = static_cast<int32_t>(0x86466347u);
int g_promptId;
ULONGLONG g_promptUntil;
uint64_t g_promptSetText;
int g_promptState, g_promptFails;  // 0 not looked up, 1 there, 2 not usable
std::string g_promptKept[4];
int g_promptKeptAt;

void promptRemove() {
    if (!g_promptId) return;
    (void)g_inv.invoke_void(N::PLAYER::_UNREGISTER_STANDALONE_INTERACTION, g_promptId);
    g_promptId = 0;
}

bool promptShow(const char* text, float seconds, ULONGLONG now) {
    if (g_promptState == 0)
        g_promptState = g_host.resolve_native_name("VISE::_SET_INTERACTION_PROMPT_TEXT", &g_promptSetText) == VISE_OK && g_promptSetText ? 1 : 2;
    if (g_promptState != 1) return false;
    promptRemove();
    auto me = g_inv.try_call<NativeHandle>(N::PLAYER::PLAYER_PED_ID);
    if (!me.has_value() || !me->valid()) return false;
    vise::NativeCall reg;
    reg.push_i32(kPromptDefinition);
    reg.push_vec3(Vec3{0.0f, 0.0f, 0.0f});
    reg.push_handle(*me);
    reg.push_vec3(Vec3{0.0f, 0.0f, 0.0f});
    reg.push_bool(true);
    reg.push_bool(false);
    reg.push_i32(0);
    reg.push_bool(false);
    if (!g_inv.call_raw(N::PLAYER::_REGISTER_STANDALONE_INTERACTION, reg)) return false;
    int id = reg.return_i32();
    if (id == 0) return false;
    std::string& kept = g_promptKept[g_promptKeptAt];
    g_promptKeptAt = (g_promptKeptAt + 1) % 4;
    kept = text;  // a NUL-ended copy that stays alive after the call
    vise::NativeCall st;
    st.push_i32(id);
    st.push_u64(reinterpret_cast<uintptr_t>(kept.c_str()));
    bool textOk = g_inv.call_raw(g_promptSetText, st);
    bool granted = g_inv.invoke_void(N::PLAYER::_GRANT_INTERACTION, id);
    g_promptId = id;
    g_promptUntil = now + static_cast<ULONGLONG>(seconds * 1000.0f);
    if (!granted || !textOk) {
        logf("hud: prompt %d: %s", id, !granted ? "the grant failed" : "the text could not be set");
        promptRemove();
        return false;
    }
    if (g_verbose) logf("hud: prompt %d for %.1f s", id, seconds);
    return true;
}

// ---- hud_style = bottom: the line near the bottom centre of the screen ---------------------------------
// The game's own bottom-centre instruction line ("Take your shot", "Wait your turn") is drawn by the
// pool script through the game's HUD message system: PLAY_HUD_MESSAGE_nn take a script heap object
// and VISE builds those messages only for Luau (vise.gameui), so a plugin cannot post one. What a plugin
// can do: the same interaction prompt as hud_style = prompt, but placed at a world point just in front
// of the camera that the game's own projection (HUD::GET_HUD_SCREEN_POSITION_FROM_WORLD_POSITION) puts at
// the bottom centre of the screen, and moved when the camera moves. Every step is logged ("hud bottom:").
// Not seen in the game yet; if it does not show, hud_style = hint is the readable fallback.
constexpr float kBottomX = 0.5f, kBottomY = 0.84f;
int g_bottomId;
ULONGLONG g_bottomUntil, g_bottomNextCheck;
vise::Vec3 g_bottomAt;
std::string g_bottomText;
int g_bottomMoves, g_bottomFails, g_bottomLogged;
bool g_bottomDegrees, g_bottomUnitKnown;

bool project(const vise::Vec3& p, float& sx, float& sy, int& status) {
    sx = sy = -1.0f;
    auto st = g_inv.try_call<int32_t>(N::HUD::GET_HUD_SCREEN_POSITION_FROM_WORLD_POSITION, p, &sx, &sy);
    if (!st.has_value()) return false;
    status = *st;
    return std::isfinite(sx) && std::isfinite(sy);
}

bool onBottom(float sx, float sy) {
    return std::fabs(sx - kBottomX) < 0.12f && sy > 0.72f && sy < 0.95f;
}

// A world point that the game projects near (kBottomX, kBottomY). The camera's rotation is taken as
// radians (as GET_GAMEPLAY_CAM_ROT gives it) and as degrees; the projection decides which is right.
bool bottomPoint(vise::Vec3& out, float& sx, float& sy) {
    auto cam = g_inv.try_call<vise::Vec3>(N::CAMERA::GET_FINAL_RENDERED_CAM_COORD);
    auto rot = g_inv.try_call<vise::Vec3>(N::CAMERA::GET_FINAL_RENDERED_CAM_ROT, static_cast<int32_t>(2));
    auto fov = g_inv.try_call<float>(N::CAMERA::GET_FINAL_RENDERED_CAM_FOV);
    if (!cam.has_value() || !rot.has_value() || !vise::game::is_finite(*cam) || !vise::game::is_finite(*rot)) {
        if (g_bottomLogged++ < 3) logf("hud bottom: the camera could not be read");
        return false;
    }
    float vfov = fov.has_value() && std::isfinite(*fov) && *fov > 5.0f && *fov < 130.0f ? *fov : 50.0f;
    float bestScore = 1e9f;
    vise::Vec3 best{};
    float bx = -1, by = -1;
    bool bestDeg = false;
    for (int unit = 0; unit < 2; unit++) {
        bool deg = unit == 1;
        if (g_bottomUnitKnown && deg != g_bottomDegrees) continue;
        float k = deg ? nb::kPi / 180.0f : 1.0f;
        float pitch = rot->x * k, yaw = rot->z * k;
        float fx = -std::sin(yaw) * std::cos(pitch), fy = std::cos(yaw) * std::cos(pitch), fz = std::sin(pitch);
        // right = forward x world up, up = right x forward
        float rx = fy, ry = -fx, rl = std::sqrt(rx * rx + ry * ry);
        if (rl < 1e-4f) continue;
        rx /= rl;
        ry /= rl;
        float ux = -fz * ry, uy = fz * rx, uz = rx * fy - ry * fx;
        const float dist = 1.2f;
        float down = dist * std::tan(vfov * 0.5f * nb::kPi / 180.0f) * 0.68f;
        for (int pass = 0; pass < 3; pass++) {
            vise::Vec3 p{cam->x + fx * dist - ux * down, cam->y + fy * dist - uy * down, cam->z + fz * dist - uz * down};
            float px, py;
            int st = 0;
            if (!project(p, px, py, st)) break;
            float score = std::fabs(px - kBottomX) + std::fabs(py - kBottomY);
            if (g_verbose && g_bottomLogged < 12) {
                g_bottomLogged++;
                logf("hud bottom: cam (%.2f,%.2f,%.2f) rot (%.2f,%.2f,%.2f) as %s, fov %.1f: point %d projects to (%.3f,%.3f) status %d",
                     cam->x, cam->y, cam->z, rot->x, rot->y, rot->z, deg ? "degrees" : "radians", vfov, pass, px, py, st);
            }
            if (score < bestScore) {
                bestScore = score;
                best = p;
                bx = px;
                by = py;
                bestDeg = deg;
            }
            // Move the point by how far its projection is off (the screen's y runs down).
            if (py > 0.5f && py < 1.5f && std::fabs(py - kBottomY) > 0.02f) down *= (kBottomY - 0.5f) / (py - 0.5f);
            else break;
        }
    }
    if (bestScore > 0.2f || !onBottom(bx, by)) {
        if (g_bottomLogged++ < 6) logf("hud bottom: no point found that projects to the bottom centre (best (%.3f,%.3f))", bx, by);
        return false;
    }
    if (!g_bottomUnitKnown) {
        g_bottomUnitKnown = true;
        g_bottomDegrees = bestDeg;
        logf("hud bottom: the camera rotation reads as %s", bestDeg ? "degrees" : "radians");
    }
    out = best;
    sx = bx;
    sy = by;
    return true;
}

void bottomRemove() {
    if (!g_bottomId) return;
    (void)g_inv.invoke_void(N::PLAYER::_UNREGISTER_STANDALONE_INTERACTION, g_bottomId);
    g_bottomId = 0;
}

// Registers the prompt at a world point (no entity), with the words, and shows it.
bool bottomPlace(const std::string& text) {
    if (g_promptState == 0)
        g_promptState = g_host.resolve_native_name("VISE::_SET_INTERACTION_PROMPT_TEXT", &g_promptSetText) == VISE_OK && g_promptSetText ? 1 : 2;
    if (g_promptState != 1) {
        logf("hud bottom: VISE::_SET_INTERACTION_PROMPT_TEXT is not offered by this VISE");
        return false;
    }
    vise::Vec3 at;
    float sx, sy;
    if (!bottomPoint(at, sx, sy)) return false;
    bottomRemove();
    vise::NativeCall reg;
    reg.push_i32(kPromptDefinition);
    reg.push_vec3(at);
    reg.push_handle(NativeHandle{});
    reg.push_vec3(vise::Vec3{0.0f, 0.0f, 0.0f});
    reg.push_bool(false);
    reg.push_bool(false);
    reg.push_i32(0);
    reg.push_bool(false);
    if (!g_inv.call_raw(N::PLAYER::_REGISTER_STANDALONE_INTERACTION, reg) || reg.return_i32() == 0) {
        logf("hud bottom: the game made no interaction at (%.2f,%.2f,%.2f)", at.x, at.y, at.z);
        return false;
    }
    int id = reg.return_i32();
    g_bottomText = text;
    vise::NativeCall st;
    st.push_i32(id);
    st.push_u64(reinterpret_cast<uintptr_t>(g_bottomText.c_str()));
    bool textOk = g_inv.call_raw(g_promptSetText, st);
    bool granted = g_inv.invoke_void(N::PLAYER::_GRANT_INTERACTION, id);
    g_bottomId = id;
    if (!textOk || !granted) {
        logf("hud bottom: interaction %d: %s", id, !granted ? "the grant failed" : "the text could not be set");
        bottomRemove();
        return false;
    }
    g_bottomAt = at;
    if (g_verbose) logf("hud bottom: interaction %d at (%.2f,%.2f,%.2f), on screen at (%.3f,%.3f)", id, at.x, at.y, at.z, sx, sy);
    return true;
}

bool bottomShow(const char* text, float seconds, ULONGLONG now) {
    if (!bottomPlace(text)) return false;
    g_bottomUntil = now + static_cast<ULONGLONG>(seconds * 1000.0f);
    g_bottomNextCheck = now + 250;
    return true;
}

// Each script tick: take the note down when its time is up.
void hudTick(ULONGLONG now) {
    if (g_promptId && now >= g_promptUntil) promptRemove();
    if (!g_bottomId) return;
    if (now >= g_bottomUntil) {
        bottomRemove();
        if (g_verbose) logf("hud bottom: taken down (moved with the camera %d time(s))", g_bottomMoves);
        g_bottomMoves = 0;
        return;
    }
    if (now < g_bottomNextCheck) return;
    g_bottomNextCheck = now + 250;
    float sx, sy;
    int st = 0;
    if (project(g_bottomAt, sx, sy, st) && onBottom(sx, sy)) return;
    // The camera moved: put the line in front of it again (at most 4 times a second).
    std::string text = g_bottomText;
    if (bottomPlace(text)) g_bottomMoves++;
    else bottomRemove();
}

// ---- hud_style = luau: the calls handed to a Luau script ------------------------------------------------
// The game's own notices (VISE's vise.gameui: tip, toast, banner, ...) are open to Luau scripts only, and
// vise-luau's vise_luau_queue_source cannot be used while it watches the scripts folder (it answers
// "unavailable"; VISE's README: one or the other). So the plugin keeps a small mailbox in a page of its
// own, at the first of a few fixed addresses that is free, and the companion script
// scripts\poolplus_hud.luau (in this repository) reads it each tick with vise.memory.read (a checked
// read) and shows each new call with vise.gameui.notice. Nothing of the game's is written.
// Layout (version 2, 1.8.0; 512 bytes): "POOLPLUS" (Pool+ 3.0; NineBall 1.8.0 wrote "NINEBALL"), u32 version 2, u32 seq, f32 seconds, u32 process id,
// char kind[16], char title[32], char text[180], u32 seq again (seq is odd while the plugin writes); then the
// settings the script shows in vise-menu: u32 stSeq, i32 difficulty, u32 flags (bit 0 ball marker, bit 1 shot calls
// on screen), u32 the script's settings number the plugin applied last, u32 stSeq again (odd while written).
constexpr uintptr_t kMailboxAt[] = {0x4E4E42000000ull, 0x5E4E42000000ull, 0x6E4E42000000ull, 0x3E4E42000000ull};
struct Mailbox {
    char magic[8];
    uint32_t version;
    volatile uint32_t seq;
    float seconds;
    uint32_t pid;
    char kind[16];
    char title[32];
    char text[180];
    volatile uint32_t seqTail;
    volatile uint32_t stSeq;
    int32_t difficulty;
    uint32_t flags;
    uint32_t applied;
    volatile uint32_t stSeqTail;
    char spare[236];
};
static_assert(sizeof(Mailbox) == 512, "the companion script reads 512 bytes");
static_assert(offsetof(Mailbox, seq) == 12 && offsetof(Mailbox, seconds) == 16 && offsetof(Mailbox, pid) == 20 && offsetof(Mailbox, kind) == 24 &&
                  offsetof(Mailbox, title) == 40 && offsetof(Mailbox, text) == 72 && offsetof(Mailbox, seqTail) == 252 &&
                  offsetof(Mailbox, stSeq) == 256 && offsetof(Mailbox, difficulty) == 260 && offsetof(Mailbox, flags) == 264 &&
                  offsetof(Mailbox, applied) == 268 && offsetof(Mailbox, stSeqTail) == 272,
              "the offsets scripts\\poolplus_hud.luau reads");
Mailbox* g_box;
bool g_boxTried;
std::string g_hudKind = "tip";
uint32_t g_menuApplied;  // the script's settings number last applied (settingsTick)

// The settings block: what the script's vise-menu page shows.
void mailboxState() {
    if (!g_box) return;
    uint32_t s = g_box->stSeq;
    if (s & 1) s++;
    g_box->stSeq = s + 1;
    MemoryBarrier();
    g_box->difficulty = g_difficulty;
    g_box->flags = (g_marker ? 1u : 0u) | (g_hud ? 2u : 0u);
    g_box->applied = g_menuApplied;
    MemoryBarrier();
    g_box->stSeqTail = s + 2;
    MemoryBarrier();
    g_box->stSeq = s + 2;
}

bool mailboxOpen() {
    if (g_box) return true;
    if (g_boxTried) return false;
    g_boxTried = true;
    for (uintptr_t at : kMailboxAt) {
        void* p = VirtualAlloc(reinterpret_cast<void*>(at), 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!p) continue;
        if (reinterpret_cast<uintptr_t>(p) != at) {
            VirtualFree(p, 0, MEM_RELEASE);
            continue;
        }
        g_box = static_cast<Mailbox*>(p);
        memcpy(g_box->magic, "POOLPLUS", 8);
        g_box->version = 2;
        g_box->pid = GetCurrentProcessId();
        g_box->seq = g_box->seqTail = 0;
        g_box->stSeq = g_box->stSeqTail = 0;
        mailboxState();
        logf("hud luau: mailbox at 0x%llX (version 2); scripts\\poolplus_hud.luau shows the calls as game notices (kind %s)",
             static_cast<unsigned long long>(at), g_hudKind.c_str());
        return true;
    }
    logf("hud luau: none of the mailbox addresses is free: the hint box is used (hud_style = hint)");
    return false;
}

void mailboxClose() {
    if (!g_box) return;
    g_box->magic[0] = 0;
    VirtualFree(g_box, 0, MEM_RELEASE);
    g_box = nullptr;
}

bool mailboxPost(const char* title, const char* text, float seconds) {
    if (!mailboxOpen()) return false;
    uint32_t s = g_box->seq;
    if (s & 1) s++;
    g_box->seq = s + 1;  // odd: being written
    MemoryBarrier();
    g_box->seconds = seconds;
    strncpy_s(g_box->kind, g_hudKind.c_str(), _TRUNCATE);
    strncpy_s(g_box->title, title, _TRUNCATE);
    strncpy_s(g_box->text, text, _TRUNCATE);
    MemoryBarrier();
    g_box->seqTail = s + 2;
    MemoryBarrier();
    g_box->seq = s + 2;
    if (g_verbose) logf("hud luau: posted call %u (%s, %.1f s)", (s + 2) / 2, g_hudKind.c_str(), seconds);
    return true;
}

// ---- settings changed in vise-menu (1.8.0) -----------------------------------------------------------------
// The companion script keeps a Pool+ page in vise-menu's Extensions (vise.menu, VISE's menu_bridge): the
// opponent's difficulty (easier / harder in steps of 5: vise-menu's script items are buttons and switches, it has
// no slider for scripts), the ball marker and the shot calls. A script cannot write files other than its own
// storage (vise.storage: <scripts>\.data\poolplus_hud.json), so it stores {seq, difficulty, marker, calls} there
// and the plugin reads that file when it changes, applies the values at once, writes them to PoolPlus.ini and tells
// the script through the mailbox. The number the file has when the plugin loads is old news (PoolPlus.ini wins).
std::wstring g_menuFile;
FILETIME g_menuStamp;
ULONGLONG g_menuNext;
bool g_menuBaseline;

// The number after "key": in a flat JSON text, or false.
bool jsonNumber(const std::string& j, const char* key, double& out) {
    std::string k = std::string("\"") + key + "\"";
    size_t at = j.find(k);
    if (at == std::string::npos) return false;
    at = j.find(':', at + k.size());
    if (at == std::string::npos) return false;
    const char* p = j.c_str() + at + 1;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (strncmp(p, "true", 4) == 0) { out = 1; return true; }
    if (strncmp(p, "false", 5) == 0) { out = 0; return true; }
    char* end = nullptr;
    double v = strtod(p, &end);
    if (end == p || !std::isfinite(v)) return false;
    out = v;
    return true;
}

bool readSmallFile(const std::wstring& path, std::string& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    static char buf[65536];
    DWORD got = 0;
    BOOL ok = ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(h);
    if (!ok) return false;
    out.assign(buf, got);
    return true;
}

void iniWrite(const wchar_t* sec, const wchar_t* key, int value) {
    wchar_t v[16];
    swprintf_s(v, L"%d", value);
    if (!WritePrivateProfileStringW(sec, key, v, g_ini.c_str()))
        logf("settings: PoolPlus.ini could not be written (%lu): the change holds for this session only", GetLastError());
}

void settingsTick(ULONGLONG now) {
    if (now < g_menuNext) return;
    g_menuNext = now + 1000;
    if (g_menuFile.empty()) {
        // vise.storage keeps the script's values in <scripts_dir>\.data\poolplus_hud.json; scripts_dir is vise.ini's
        // (relative to VISE's folder, the one above plugins\), "scripts" by default
        std::wstring root = pluginDir() + L"..\\";
        std::wstring dir = iniStr(root + L"vise.ini", L"vise", L"scripts_dir", L"scripts");
        if (dir.empty()) dir = L"scripts";
        bool absolute = dir.size() > 1 && (dir[1] == L':' || (dir[0] == L'\\' && dir[1] == L'\\'));
        g_menuFile = (absolute ? dir : root + dir) + L"\\.data\\poolplus_hud.json";
        logf("settings: the vise-menu page's values are read from %ls", g_menuFile.c_str());
    }
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(g_menuFile.c_str(), GetFileExInfoStandard, &fa)) {
        g_menuBaseline = true;  // no file yet: whatever comes later is new
        return;
    }
    if (CompareFileTime(&fa.ftLastWriteTime, &g_menuStamp) == 0) return;
    std::string j;
    if (!readSmallFile(g_menuFile, j)) return;  // being replaced: next second
    g_menuStamp = fa.ftLastWriteTime;
    double seq = 0, d = 0, m = 0, c = 0;
    if (!jsonNumber(j, "seq", seq)) return;
    uint32_t n = static_cast<uint32_t>(seq);
    if (!g_menuBaseline) {
        g_menuBaseline = true;
        g_menuApplied = n;
        mailboxState();
        logf("settings: the vise-menu page's stored settings (number %u) are older than this session: PoolPlus.ini's are used", n);
        return;
    }
    if (n == g_menuApplied) return;
    g_menuApplied = n;
    int oldD = g_difficulty;
    bool oldM = g_marker, oldC = g_hud;
    if (jsonNumber(j, "difficulty", d)) g_difficulty = nb::clampDifficulty(static_cast<int>(d + 0.5));
    if (jsonNumber(j, "marker", m)) g_marker = m != 0;
    if (jsonNumber(j, "calls", c)) g_hud = c != 0;
    if (g_difficulty != oldD) iniWrite(L"ai", L"difficulty", g_difficulty);
    if (g_marker != oldM) iniWrite(L"nineball", L"ball_marker", g_marker ? 1 : 0);
    if (g_hud != oldC) iniWrite(L"nineball", L"hud", g_hud ? 1 : 0);
    mailboxState();
    logf("settings: from vise-menu (number %u): difficulty %d -> %d, ball marker %d -> %d, shot calls %d -> %d; saved to PoolPlus.ini", n, oldD,
         g_difficulty, oldM, g_marker, oldC, g_hud);
}

void hint(const char* titleIn, const char* bodyIn, float seconds) {
    logf("hud: [%s] %s", titleIn, bodyIn);
    if (!g_hud || g_hudStyle == kHudLog) return;
    if (g_hudStyle == kHudLuau) {
        // 1.8.0: never the hint box here (it is the big grey-purple panel); without the mailbox the call is in this log only
        if (!mailboxPost(titleIn, bodyIn, std::min(seconds, g_hudSeconds))) {
            static bool told;
            if (!told) logf("hud luau: no mailbox: the calls are in this log only");
            told = true;
        }
        return;
    }
    if (g_hudStyle == kHudHint) {
        // The text is kept alive here in case the hint box reads it after the call returns.
        static std::string kept[16];
        static int keptAt;
        std::string& t = kept[keptAt];
        std::string& b = kept[keptAt + 1];
        keptAt = (keptAt + 2) % 16;
        t = titleIn;
        b = bodyIn;
        hintBox(t.c_str(), b.c_str(), seconds);
        return;
    }
    if (g_hudStyle == kHudBottom) {
        char line[160];
        _snprintf_s(line, _TRUNCATE, "%s: %s", titleIn, bodyIn);
        if (g_bottomFails < 3 && bottomShow(line, std::min(seconds, g_hudSeconds), GetTickCount64())) {
            g_bottomFails = 0;
            return;
        }
        if (g_bottomFails < 3 && ++g_bottomFails >= 3)
            logf("hud bottom: failed 3 times in a row: the hint box is used from here (hud_style = hint)");
        else if (g_bottomFails < 3)
            logf("hud bottom: not shown (%d); the hint box shows this call", g_bottomFails);
        static std::string kept[8];
        static int keptAt;
        std::string& t = kept[keptAt];
        std::string& b = kept[keptAt + 1];
        keptAt = (keptAt + 2) % 8;
        t = titleIn;
        b = bodyIn;
        hintBox(t.c_str(), b.c_str(), seconds);
        return;
    }
    if (g_promptState == 2 || g_promptFails >= 3) return;
    char line[100];
    _snprintf_s(line, _TRUNCATE, "%s: %s", titleIn, bodyIn);
    if (!promptShow(line, std::min(seconds, g_hudSeconds), GetTickCount64())) {
        if (++g_promptFails >= 3) logf("hud: the prompt line failed 3 times: nothing more is shown on screen, see this log (hud_style = hint brings the hint box back)");
        else logf("hud: the prompt line could not be shown (%d)", g_promptFails);
    } else {
        g_promptFails = 0;
    }
}

// The scripts that started since the last look: one of them is the pool game's.
std::vector<uint32_t> g_threadsBefore;
bool listThreads(std::vector<uint32_t>& out) {
    out.clear();
    if (!g_inv.invoke_void(N::SCRIPT::SCRIPT_THREAD_ITERATOR_RESET)) return false;
    for (int i = 0; i < 512; i++) {
        auto id = g_inv.try_call<int32_t>(N::SCRIPT::SCRIPT_THREAD_ITERATOR_GET_NEXT_THREAD_ID);
        if (!id.has_value() || *id <= 0) break;
        auto name = g_inv.try_call<uint32_t>(N::SCRIPT::GET_NAME_OF_SCRIPT_WITH_THIS_ID, *id);
        if (name.has_value() && *name) out.push_back(*name);
    }
    return true;
}
void logNewThreads() {
    std::vector<uint32_t> now;
    if (!listThreads(now)) return;
    std::string s;
    int n = 0;
    for (uint32_t h : now)
        if (std::find(g_threadsBefore.begin(), g_threadsBefore.end(), h) == g_threadsBefore.end() && n < 24) {
            char t[16];
            sprintf_s(t, " 0x%08X", h);
            s += t;
            n++;
        }
    logf("scripts: %d running; name hashes not running at the last idle look (%d):%s", static_cast<int>(now.size()), n,
         n ? s.c_str() : " none");
}

// ---- the game's list menu (the small list a fridge or a shop counter opens) ---------------------------
// Driven the way VISE's own scripts\lib\list_menu_helpers.luau does it: two text labels are lent our
// words, the rows are inserted, the list is opened in mid-screen; up/down/accept/cancel are the
// game's own menu controls. Gameplay input is off while the list is open, so it never stays open
// longer than menu_seconds.
constexpr uint32_t kMenuLabel[2] = {vise::game::joaat32("INTERACT_DEFUSE"), vise::game::joaat32("INTERACT_THREATEN")};
constexpr uint32_t kMenuUp = vise::game::joaat32("INPUT_GAME_MENU_UP"), kMenuDown = vise::game::joaat32("INPUT_GAME_MENU_DOWN");
constexpr uint32_t kMenuAccept = vise::game::joaat32("INPUT_GAME_MENU_ACCEPT"), kMenuCancel = vise::game::joaat32("INPUT_GAME_MENU_CANCEL");
const char* const kMenuWords[2] = {"8-Ball", "9-Ball"};

bool g_menuOpen, g_menuFailed, g_labelsLent;
int g_menuRow, g_menuSync;
ULONGLONG g_menuUntil;
uint64_t g_setLabel, g_clearLabel;
int g_labelNatives;  // 0 not looked up, 1 there, 2 not there

bool labelNatives() {
    if (g_labelNatives == 0)
        g_labelNatives = g_host.resolve_native_name("VISE::_SET_TEXT_LABEL", &g_setLabel) == VISE_OK && g_setLabel &&
                                 g_host.resolve_native_name("VISE::_CLEAR_TEXT_LABEL", &g_clearLabel) == VISE_OK && g_clearLabel
                             ? 1
                             : 2;
    return g_labelNatives == 1;
}

void giveLabelsBack() {
    if (!g_labelsLent || !labelNatives()) return;
    for (uint32_t label : kMenuLabel) {
        vise::NativeCall nc;
        nc.push_u32(label);
        (void)g_inv.call_raw(g_clearLabel, nc);
    }
    g_labelsLent = false;
}

bool g_menuHeld[4];
bool padState(uint64_t fn, uint32_t control) {
    auto v = g_inv.try_call<bool>(fn, static_cast<int32_t>(0), control);
    return v.has_value() && *v;
}

void menuClose(const char* why) {
    if (g_menuOpen) {
        bool ok = g_inv.invoke_void(N::HUD::_CLOSE_LIST_MENU);
        logf("menu: closed (%s)%s", why, ok ? "" : ": the close call FAILED");
        g_menuOpen = false;
    }
    giveLabelsBack();
}

bool menuOpen(ULONGLONG now) {
    if (g_menuFailed) return false;
    const char* step = "text labels are not offered by this VISE";
    bool ok = labelNatives();
    if (ok) {
        g_labelsLent = true;
        for (int i = 0; i < 2 && ok; i++) {
            vise::NativeCall nc;
            nc.push_u32(kMenuLabel[i]);
            nc.push_u64(reinterpret_cast<uintptr_t>(kMenuWords[i]));
            ok = g_inv.call_raw(g_setLabel, nc) && nc.return_bool();
            step = "a text label could not be set";
        }
    }
    if (ok) {
        ok = g_inv.invoke_void(N::TASK::_TASK_CLEAR_LIST_MENU_ITEMS);
        step = "the list could not be emptied";
    }
    for (int i = 0; i < 2 && ok; i++) {
        vise::NativeCall text;  // HUD::_CREATE_LOCALIZED_TEXT(0, label, 0) -> text
        text.push_i32(0);
        text.push_u32(kMenuLabel[i]);
        text.push_u64(0);
        step = "the game made no text for a row";
        ok = g_inv.call_raw(N::HUD::_CREATE_LOCALIZED_TEXT, text) && text.return_u64() != 0;
        if (!ok) break;
        vise::NativeCall row;  // HUD::_INSERT_LIST_MENU_ITEM(text, true, enabled, true, -1)
        row.push_u64(text.return_u64());
        row.push_bool(true);
        row.push_bool(true);
        row.push_bool(true);
        row.push_i32(-1);
        step = "a row could not be added";
        ok = g_inv.call_raw(N::HUD::_INSERT_LIST_MENU_ITEM, row);
    }
    if (ok) {
        (void)g_inv.invoke_void(N::HUD::_SET_ENTITY_LIST_MENU_HIGHLIGHT, static_cast<int32_t>(0));
        vise::NativeCall open;  // HUD::_OPEN_LIST_MENU_AT_COORDS(0, 0, 0, 0.0, 0): a plain list in mid-screen
        open.push_vec3(Vec3{0.0f, 0.0f, 0.0f});
        open.push_f32(0.0f);
        open.push_i32(0);
        step = "the list could not be opened";
        ok = g_inv.call_raw(N::HUD::_OPEN_LIST_MENU_AT_COORDS, open);
    }
    if (!ok) {
        logf("menu: not shown: %s; the D-pad is used instead", step);
        (void)g_inv.invoke_void(N::TASK::_TASK_CLEAR_LIST_MENU_ITEMS);
        giveLabelsBack();
        g_menuFailed = true;
        return false;
    }
    g_menuOpen = true;
    g_menuRow = 0;
    // A button already down when the list opens is not a press on the list.
    const uint32_t ctl[4] = {kMenuUp, kMenuDown, kMenuAccept, kMenuCancel};
    for (int i = 0; i < 4; ++i) g_menuHeld[i] = padState(N::PAD::IS_CONTROL_PRESSED, ctl[i]);
    g_menuSync = 5;  // a highlight set just before opening is sometimes ignored: set it again soon
    g_menuUntil = now + g_menuMs;
    logf("menu: shown (8-Ball, 9-Ball), closes by itself after %d s", g_menuMs / 1000);
    return true;
}

// A press, seen either as "just pressed" or as the button going down between two ticks: a "just
// pressed" lasts one game frame and a quick tap can fall between two plugin ticks, while the held
// state lasts as long as the finger is on the button. One press counts once.
// pad: the same button read straight from the controller (DualSense HID or XInput), so a press the
// game's control system misses still counts. Both sources feed one held state, so one press counts once.
bool menuPressed(int which, uint32_t control, bool pad = false) {
    bool held = padState(N::PAD::IS_CONTROL_PRESSED, control) || pad;
    bool just = padState(N::PAD::IS_CONTROL_JUST_PRESSED, control);
    bool edge = (held || just) && !g_menuHeld[which];
    g_menuHeld[which] = held;
    return edge;
}

// 0 nothing yet; 8 or 9 picked. Back and the time-out are 8.
int menuTick(ULONGLONG now) {
    if (!g_menuOpen) return 0;
    Pad pad = readPad();
    bool up = menuPressed(0, kMenuUp, pad.up), down = menuPressed(1, kMenuDown, pad.down);
    if (up != down) {
        g_menuRow ^= 1;  // two rows, and the game wraps at both ends
        g_menuSync = 15;
        g_menuUntil = now + g_menuMs;
        logf("menu: %s highlighted (%s)", kMenuWords[g_menuRow], up ? "up" : "down");
    }
    if (menuPressed(2, kMenuAccept)) {
        int game = g_menuRow == 1 ? 9 : 8;
        menuClose("picked");
        return game;
    }
    if (menuPressed(3, kMenuCancel)) {
        menuClose("back");
        return 8;
    }
    if (now >= g_menuUntil) {
        menuClose("not answered in time");
        return 8;
    }
    if (g_menuSync > 0 && --g_menuSync == 0) (void)g_inv.invoke_void(N::HUD::_SET_ENTITY_LIST_MENU_HIGHLIGHT, static_cast<int32_t>(g_menuRow));
    return 0;
}

#include "research.hpp"
#include "trap.hpp"

// ---- following one pool game -----------------------------------------------------------------------
enum Phase { kIdle, kPre, kPlay9, kOver9, kWatch8 };
const char* const kPhaseNames[] = {"idle", "before the break", "9-ball", "9-ball over", "8-ball"};

Phase g_phase = kIdle;
SimRef g_sim;
Snap g_prev, g_rest, g_before;      // last tick, last tick at rest, before the shot in progress
bool g_prevValid, g_restValid;
int g_readFails;
ULONGLONG g_nextScan, g_nextThreads;
bool g_scanned;                     // one look at the sim list has been taken
int g_farLoggedId = -1;

// before the break
bool g_nine;                        // the 9-ball rack is on the table
bool g_mayChoose;                   // mode = choose: the menu, the D-pad or the keys may change the game
bool g_dpadOn;                      // the D-pad is listened to
bool g_pending9;                    // 9-ball is wanted; waiting until the table can be racked
ULONGLONG g_pendingUntil, g_pendingNext;
bool g_wasLeft, g_wasRight, g_wasKey8, g_wasKey9;
Snap g_baseline;                    // the game's own layout: where 8-ball goes back to

// the shot in progress
bool g_inShot, g_shotMoved, g_leftRack;
ULONGLONG g_shotStart, g_lastMove, g_lastCueLog, g_lastDriftLog;
int g_shots;                        // shots seen in this game
bool g_sawShot;
bool g_cueSeen = true;              // the player's cue was active since the last shot (the break is the player's)
bool g_byPlayer = true;             // the shot in progress (or the last one) is the player's
int g_youShots, g_oppShots;
bool g_aiOff;                       // ai_nine stood down for this game
int g_aiTaken, g_aiLeft, g_aiFails;
bool g_aiCheck;                     // check on the next tick that our shot is the one being played
nb::ShotChoice g_aiPlan;
nb::InterceptPlan g_icPlan;         // ai_intercept: the plan last handed to the trap
bool g_icReplaced;                  // the trap replaced the computer's shot; the next shot start is ours
trap::IcRecord g_icLast;

void icWithdraw() {
    if (!g_icPlan.valid) return;
    g_icPlan = nb::InterceptPlan{};
    trap::icWithdraw();
}

// 9-ball
nb::Roles g_roles;
nb::RackPlan g_plan;                // the layout last put on the table by the plugin
bool g_verify;                      // check on the next tick that it is there
int g_reracks, g_reparks;
int g_ruled;

void logBalls(const char* what, const Snap& s) {
    for (int half = 0; half < 2; half++) {
        char line[700];
        int n = 0;
        for (int i = half * 8; i < half * 8 + 8; i++) {
            const Ball& b = s.b[i];
            if (b.on) n += sprintf_s(line + n, sizeof(line) - n, " %d:(%+.3f,%+.3f)", i, b.x, b.y);
            else n += sprintf_s(line + n, sizeof(line) - n, " %d:off%s(%+.2f,%+.2f,%+.2f p%d)", i, b.obj ? "" : "-noobj", b.x, b.y, b.z, b.pocket);
        }
        logf("balls %s [%s]%s", what, half ? "8-15" : "0-7", line);
    }
}

// The state in one line, for the research files.
const char* facts(const Snap& s) {
    static char buf[420];
    unsigned on = 0, pocketed = 0;
    for (int i = 0; i < nb::kBalls; i++) {
        on |= (s.b[i].on ? 1u : 0u) << i;
        pocketed |= (s.b[i].pocket >= 0 ? 1u : 0u) << i;
    }
    sprintf_s(buf, "phase=%s nine=%d shot=%d ruled=%d aiming=%d cue_active=%d frame=%d on_table=0x%04X pocketed=0x%04X cue_ball=(%.3f,%.3f)",
              kPhaseNames[g_phase], g_nine, g_shots, g_ruled, s.aiming, s.cue, s.frame, on, pocketed, s.b[0].x, s.b[0].y);
    return buf;
}

nb::TableState tableState(const Snap& s) {
    nb::TableState t;
    for (int i = 0; i < nb::kBalls; i++) {
        t.on[i] = s.b[i].on;
        t.pocket[i] = s.b[i].pocket;
    }
    return t;
}

bool allOn(const Snap& s) {
    return s.objs == nb::kBalls && s.onCount == nb::kBalls;
}

// The object balls stand in the game's own 8-ball rack (the cue ball may be anywhere).
bool isDefaultRack(const Snap& s) {
    if (!allOn(s)) return false;
    for (int i = 1; i < nb::kBalls; i++)
        if (std::fabs(s.b[i].x - nb::kDefaultRack[i].x) > 0.005f || std::fabs(s.b[i].y - nb::kDefaultRack[i].y) > 0.005f)
            return false;
    return true;
}

bool sameObjectBalls(const Snap& a, const Snap& b) {
    for (int i = 1; i < nb::kBalls; i++) {
        if (a.b[i].on != b.b[i].on) return false;
        if (a.b[i].on && (std::fabs(a.b[i].x - b.b[i].x) > 0.005f || std::fabs(a.b[i].y - b.b[i].y) > 0.005f)) return false;
    }
    return true;
}

// The object balls are where the plan put them.
int planMismatches(const Snap& s, bool log) {
    int wrong = 0;
    for (int slot = 1; slot < nb::kBalls; slot++) {
        const Ball& b = s.b[slot];
        bool ok = g_plan.parked[slot] ? !b.on
                                      : b.on && std::fabs(b.x - g_plan.pos[slot].x) < 0.002f && std::fabs(b.y - g_plan.pos[slot].y) < 0.002f;
        if (ok) continue;
        wrong++;
        if (log)
            logf("rack: slot %d is %s at (%+.4f,%+.4f,%+.4f), wanted %s (%+.4f,%+.4f)", slot, b.on ? "on the table" : "off the table", b.x, b.y,
                 b.z, g_plan.parked[slot] ? "out of play" : "on the table at", g_plan.pos[slot].x, g_plan.pos[slot].y);
    }
    return wrong;
}

// The pockets as the game's native gives them against the same from the table read from memory:
// if they agree, the natives and the memory are talking about the same table, and a rack is laid
// out in the right place. Returns the largest difference in metres, or a negative number if the
// native gave nothing or the simulation has no pockets yet.
float pocketCheck(const SimRef& sim, const Snap& s) {
    float local[6][4];
    if (!rd(sim.ptr + kSimPockets, local, sizeof(local))) return -1.0f;
    float worst = 0.0f;
    for (int i = 0; i < 6; i++) {
        if (std::fabs(local[i][0] - nb::kPocket[i].x) > 0.002f || std::fabs(local[i][1] - nb::kPocket[i].y) > 0.002f) return -2.0f;
        float w[3];
        if (!nativePocket(sim.id, i, w)) return -3.0f;
        float mx, my;
        toWorld(s, nb::kPocket[i].x, nb::kPocket[i].y, mx, my);
        worst = std::max(worst, std::max(std::fabs(w[0] - mx), std::fabs(w[1] - my)));
    }
    // The table's axes must be unit length and square to each other.
    float lr = std::hypot(s.right[0], s.right[1]), lf = std::hypot(s.fwd[0], s.fwd[1]);
    float dot = s.right[0] * s.fwd[0] + s.right[1] * s.fwd[1];
    if (std::fabs(lr - 1.0f) > 0.01f || std::fabs(lf - 1.0f) > 0.01f || std::fabs(dot) > 0.01f) return -4.0f;
    return worst;
}

// Targeted logging of the candidate cells (research = 1, dumps = 0): a line in vise.log.
void probeAt(const char* event, const Snap& s) {
    if (g_researchWanted && !g_researchDumps) research::probe(event, facts(s));
}

// Keeping the cue ball where a legal shot left it (enforce = 1). The game's 8-ball script moves it
// between shots; the 9-ball ruling says whether that is wanted.
struct CueKeep {
    bool armed = false, pending = false;
    nb::XY rest;
    int tries = 0;
    ULONGLONG at = 0;
};
CueKeep g_keep;
int g_keepFails;       // restores that did not hold in this game
bool g_keepOff;        // stood down for this game

void resetShotTracking() {
    g_keep = CueKeep{};
    g_inShot = false;
    g_shotMoved = false;
    g_prevValid = false;
    g_restValid = false;
}

void stopChoosing(const char* why) {
    menuClose(why);
    hidClose();
    g_dpadOn = false;
    g_mayChoose = false;
    g_pending9 = false;
}

// Something is not as expected: stop touching the game, keep watching it as 8-ball.
void standDown(const char* why) {
    logf("stand down: %s; the game is left alone from here (8-ball)", why);
    stopChoosing("stand down");
    g_phase = kWatch8;
    g_verify = false;
}

// ---- the racks -------------------------------------------------------------------------------------
bool applyPlan(const Snap& s, bool onlyParked) {
    int moved = 0;
    for (int slot = 1; slot < nb::kBalls; slot++) {
        if (onlyParked && !g_plan.parked[slot]) continue;
        float wx, wy;
        toWorld(s, g_plan.pos[slot].x, g_plan.pos[slot].y, wx, wy);
        if (!nativeSetBall(g_sim.id, slot, wx, wy)) {
            logf("rack: the call for slot %d failed after %d ball(s) were moved", slot, moved);
            if (moved > 0 && !onlyParked) {
                bool ok = nativeDefaultRack(g_sim.id);
                logf("rack: asked the game for its own 8-ball rack again: %s", ok ? "call made" : "call failed");
            }
            return false;
        }
        moved++;
        if (g_verbose && !onlyParked)
            logf("rack: slot %d -> table (%+.4f,%+.4f) world (%.3f,%.3f)%s", slot, g_plan.pos[slot].x, g_plan.pos[slot].y, wx, wy,
                 g_plan.parked[slot] ? " out of play" : "");
    }
    return true;
}

// 9-ball on the table. False: not possible now (said in the log).
bool rackNine(const Snap& s, ULONGLONG now) {
    if (!allOn(s) || !s.table || g_inShot) {
        logf("rack: not now (balls with objects %d, on the table %d, table %d, shot in progress %d)", s.objs, s.onCount, s.table, g_inShot);
        return false;
    }
    float diff = pocketCheck(g_sim, s);
    if (diff < 0.0f || diff >= 0.003f) {
        logf("rack: the table from natives and from memory do not agree (%.4f): no 9-ball rack", diff);
        return false;
    }
    int order[7] = {2, 3, 4, 5, 6, 7, 8};
    if (g_randomRack) {
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        std::mt19937 rng(static_cast<uint32_t>(q.QuadPart ^ (q.QuadPart >> 32) ^ now));
        std::shuffle(order, order + 7, rng);
    }
    if (!nb::makeRack(g_roles, order, g_plan)) return false;
    logf("rack: table check %.4f m; setting the 9-ball rack (2-8 in the order %d %d %d %d %d %d %d)", diff, order[0], order[1], order[2],
         order[3], order[4], order[5], order[6]);
    if (!applyPlan(s, false)) {
        standDown("the game did not take the 9-ball rack");
        return false;
    }
    g_nine = true;
    g_verify = true;
    resetShotTracking();
    return true;
}

// Back to the game's own layout, as it stood when the game was found.
bool rackEight(const Snap& s) {
    if (g_inShot) return false;
    for (int slot = 1; slot < nb::kBalls; slot++) {
        g_plan.pos[slot] = nb::XY{g_baseline.b[slot].x, g_baseline.b[slot].y};
        g_plan.parked[slot] = false;
    }
    logf("rack: putting the game's own 8-ball rack back");
    if (!applyPlan(s, false)) {
        standDown("the game did not take its 8-ball rack back");
        return false;
    }
    g_nine = false;
    g_verify = true;
    resetShotTracking();
    return true;
}

void verifyRack(const Snap& s) {
    g_verify = false;
    int wrong = planMismatches(s, true);
    logBalls(g_nine ? "after the 9-ball rack" : "after the 8-ball rack", s);
    if (wrong) {
        bool ok = nativeDefaultRack(g_sim.id);
        logf("rack: %d ball(s) are not where the rack put them; asked the game for its own 8-ball rack: %s", wrong, ok ? "call made" : "call failed");
        g_nine = false;
        standDown("the rack did not hold");
        hint("POOL", "8-ball (the rack could not be changed)", 3.0f);
        return;
    }
    if (g_nine) {
        logf("rack: 9-ball rack verified: 1 on the foot spot, 9 in the middle%s, slots 10-15 out of play",
             g_swap89 ? " (the black 8-ball plays the 9, the striped 9 plays the 8)" : "");
        hint("9-BALL", g_swap89 ? "Lowest ball first. The black ball is the 9." : "Lowest ball first. The 9 wins.", 2.5f);
    } else {
        logf("rack: 8-ball rack verified");
        hint("8-BALL", "The game's own rack.", 2.0f);
    }
}

// The player's choice (or the ini's). Only before the break.
void wantGame(int game, const char* how, const Snap& s, ULONGLONG now) {
    logf("choice: %d-ball (%s)", game, how);
    if (game == 9) {
        if (g_nine) return;
        if (!rackNine(s, now) && g_phase == kPre) {
            g_pending9 = true;  // the table is not ready yet: keep trying for a while
            g_pendingUntil = now + 15000;
        }
    } else {
        g_pending9 = false;
        if (g_nine) rackEight(s);
        else if (g_dpadOn) hint("8-BALL", "The game's own rack.", 2.0f);
    }
}

// ---- shots -----------------------------------------------------------------------------------------
enum ShotEvent { kNone, kStarted, kEnded };

// A shot starts when the game restarts its frame counter (it does at every hit of the cue ball) and
// is over when no ball on the table has changed place for rest_ms. Ball velocities are not used:
// the game leaves the last value in them when it stops simulating.
ShotEvent trackShot(const Snap& s, ULONGLONG now) {
    bool moved = false, cueJump = false;
    if (g_prevValid) {
        for (int i = 0; i < nb::kBalls; i++) {
            const Ball& a = g_prev.b[i];
            const Ball& b = s.b[i];
            if (a.on != b.on) moved = true;
            else if (b.on && (std::fabs(b.x - a.x) > 0.0001f || std::fabs(b.y - a.y) > 0.0001f)) moved = true;
        }
        float dx = s.b[0].x - g_prev.b[0].x, dy = s.b[0].y - g_prev.b[0].y;
        cueJump = dx * dx + dy * dy > 0.02f * 0.02f || s.b[0].on != g_prev.b[0].on;
    }
    bool hit = g_prevValid && s.frame >= 0 && s.frame != g_prev.frame && (s.frame < g_prev.frame || g_prev.frame < 0);
    if (g_prevValid && s.hit != g_prev.hit) logf("turn: hit flag %d->%d (frame %d)", g_prev.hit, s.hit, s.frame);
    if (!g_inShot && s.cue) g_cueSeen = true;
    if (!g_inShot) {
        if (!hit) {
            // Not a shot: note what the game does between shots.
            if (g_prevValid) {
                if (s.aiming != g_prev.aiming || s.cue != g_prev.cue) {
                    logf("turn: aiming %d->%d, cue %d->%d (frame %d)", g_prev.aiming, s.aiming, g_prev.cue, s.cue, s.frame);
                    const char* what = s.aiming != g_prev.aiming ? (s.aiming ? "aiming_on" : "aiming_off") : (s.cue ? "cue_on" : "cue_off");
                    research::event(what, facts(s));
                    trap::watchEvent(what, facts(s));
                }
                if (cueJump && now - g_lastCueLog > 1500) {
                    g_lastCueLog = now;
                    logf("cue ball: put at (%+.3f,%+.3f) %s by the game with no shot in progress (was (%+.3f,%+.3f) %s)", s.b[0].x, s.b[0].y,
                         s.b[0].on ? "on" : "off", g_prev.b[0].x, g_prev.b[0].y, g_prev.b[0].on ? "on" : "off");
                    research::event("cue_ball_moved", facts(s));
                    trap::watchEvent("cue_ball_moved", facts(s));
                } else if (moved && !cueJump && now - g_lastDriftLog > 3000) {
                    g_lastDriftLog = now;
                    logf("balls: something moved with no hit seen (frame %d)", s.frame);
                }
            }
            if (!moved) {
                g_rest = s;
                g_restValid = true;
            }
            return kNone;
        }
        g_inShot = true;
        g_shotMoved = moved;
        g_shotStart = now;
        g_lastMove = now;
        g_before = g_restValid ? g_rest : g_prevValid ? g_prev : s;
        g_shots++;
        g_sawShot = true;
        g_byPlayer = nb::playersShot(g_cueSeen);
        g_cueSeen = false;
        (g_byPlayer ? g_youShots : g_oppShots)++;
        logf("shot %d: hit (frame counter %d -> %d): power %.3f, heading %.3f, strike offset (%.3f,%.3f); by %s", g_shots, g_prev.frame,
             s.frame, s.power, s.heading, s.spin[0], s.spin[1], g_byPlayer ? "you (your cue was active since the last shot)" : "the opponent (no cue of yours since the last shot)");
        probeAt("shot_start", s);
        trap::watchEvent(g_byPlayer ? "shot_start_yours" : "shot_start_opponent", facts(s));
        return kStarted;
    }
    if (hit && now - g_shotStart > 500) logf("shot %d: another hit while the balls were still moving (frame %d -> %d)", g_shots, g_prev.frame, s.frame);
    if (moved) {
        g_lastMove = now;
        g_shotMoved = true;
    }
    // A hit with nothing moving yet: give the balls three seconds to start.
    if (!g_shotMoved && now - g_shotStart < 3000) g_lastMove = now;
    bool timeout = now - g_shotStart > 45000;
    if (timeout) logf("shot %d: still not at rest after 45 s: taken as over", g_shots);
    if ((now - g_lastMove >= static_cast<ULONGLONG>(g_restMs) && now - g_shotStart >= 400) || timeout) {
        g_inShot = false;
        return kEnded;
    }
    return kNone;
}

const char* evName(int t) {
    return t == nb::kEvCushion ? "cushion" : t == nb::kEvBall ? "ball" : t == nb::kEvPocket ? "pocket" : "?";
}

// What the game recorded for the shot that has just ended. False if it could not be read.
bool readFacts(nb::ShotFacts& f, bool log = true) {
    static nb::RawEvent ev[nb::kMaxFrames];
    int frames = readShot(g_sim, 0, ev);
    if (frames < 0) return false;
    nb::scanCueBall(ev, frames, f);
    for (int ball = 0; ball < nb::kBalls; ball++) {
        if (ball > 0) frames = readShot(g_sim, ball, ev);
        if (frames < 0) return false;
        nb::scanBall(ball, ev, frames, f);
        if (!g_verbose || !log) continue;
        char line[900];
        int n = 0, shown = 0;
        for (int k = 0; k < frames && shown < 14; k++)
            for (int j = 0; j < 4 && shown < 14; j++) {
                if (ev[k].type[j] < 0) continue;
                n += sprintf_s(line + n, sizeof(line) - n, " f%d:%s(%d)@(%+.2f,%+.2f)", k, evName(ev[k].type[j]), nb::eventOther(ev[k], j),
                               ev[k].pos[j][0], ev[k].pos[j][1]);
                shown++;
            }
        if (shown) logf("shot %d: ball %d, %d frame(s):%s", g_shots, ball, frames, line);
    }
    return true;
}

void describeShot(const nb::ShotFacts& f, const Snap& s, ULONGLONG now) {
    char down[120] = "";
    int n = 0;
    for (int i = 0; i < nb::kBalls; i++)
        if (nb::wentDown(i, tableState(g_before), tableState(s), f)) n += sprintf_s(down + n, sizeof(down) - n, " %d", i);
    logf("shot %d: ended after %llu ms (frame %d): first ball hit: slot %d at frame %d; cushion after contact: %d; cue ball cushions: %d; slots down:%s",
         g_shots, static_cast<unsigned long long>(now - g_shotStart), s.frame, f.firstHit, f.contactFrame, f.railAfter, f.cushions[0],
         n ? down : " none");
    logBalls("after the shot", s);
}

// ---- the rules takeover (1.6.0/1.7.0, [rules] rules = 1; src\takeover.hpp) ----------------------------------
// In a 9-ball game the pool script is made to rule by 9-ball: the trap's hit breakpoint writes the base cells
// (no groups, the 8 a normal ball, 10-15 off the table) at every hit; this tick keeps them, writes the turn bits by
// the 9-ball ruling of the shot so far while the script has the shot in motion, then the final ruling after the
// balls stop until the script has taken it, and on a legal 9 the winner and game over, exactly as the script's own
// "legal 8" path does. Every write is a compare-and-swap from the value just read and is logged; a failed one is
// logged with the value found. Any check that fails: the takeover stands down for the game (the script plays its
// own 8-ball rules again).
//
// The log lines that let one game settle what is left (1.7.0): "rules: hit N" (both players and their index, the
// flags, then "balls:" the 16 ball entries as read), "rules: fact:" (every ball that goes into a pocket or off the
// bed, with the time since the hit), "rules: rest:" (each change of the flags, shooter, game over, winner and the
// script's two timers from the moment the script stops the shot until it has ruled), "rules: rest: closed" (how and
// when the script took the ruling, with the bits it had), "rules: LATE" (the 9-ball ruling changed after the script
// had ruled), "rules: bih:" (the cue ball placed by the game, with its distance to the 8 and the 9), "rules: nudge"
// (the cue ball moved off a ball), "rules: ai-bih" (bit 5 set more than 3.5 s into the computer's shot).
struct RulesState {
    bool off = false;          // stood down for this game
    bool seen = false;         // a hit with good checks: the objects are known
    uint64_t self = 0, game = 0, code = 0;
    int shooterSide = -1;      // the shooter of the shot in progress: 0 you, 1 the opponent (the script's view)
    uint8_t shooterIndex = 0;
    int32_t winnerBefore = -1;
    bool ourOver = false;      // the takeover set game over in this shot
    int expectSide = -1;       // who the last ruling wants on the next shot
    bool expectEnd = false;    // the last ruling was a win: the script should end the game
    int writes = 0, failed = 0;
    int hits = 0;
    // 1.7.0: the shot as the script sees it
    bool armed = false;        // a shot is being followed (from its hit until the script has ruled it)
    bool breakShot = false;    // the shot is the break
    uint64_t shooterAtHit = 0;
    uint32_t turnTimerMotion = 0;  // +0x200 while bit 27 was set
    bool sawMotion = false;    // bit 27 seen set in this shot
    ULONGLONG hitMs = 0, restAt = 0;
    bool restOpen = false, restDone = false;
    int consumed = 0;          // take::Consumed
    uint32_t lastBits = 0;     // bits 5/6 as they stood at the last tick (after the takeover's write)
    uint32_t bitsAtConsume = 0;
    bool consumeSeen = false;  // the script ruled while the window was open (not before the first tick of it)
    struct Seen {
        uint32_t flags = 0, wait = 0, turn = 0;
        uint64_t shooter = 0;
        uint8_t over = 0;
        int32_t winner = 0;
        uint32_t want = 0;
    } lastRest;
    bool lastRestValid = false;
    float lastSpeed = -1.0f;   // the largest ball speed (script's balls) at the last tick in motion
    bool nearRestSeen = false;  // latched for the shot (1.7.1)
    bool aiStopSeen = false;    // the computer's shot practically stopped (latched; 1.7.1)
    bool heldLogged = false, winWaitLogged = false;
    unsigned factOff = 0, factPocket = 0;  // slots already reported
    bool aiBihLogged = false, winMissLogged = false;
    bool ball8GroupLogged = false;
    bool eightLogged = false;  // 1.7.1: the first hit of a game that is not 9-ball was logged
    // the cue ball guard
    bool cueRefValid = false;  // a "bih:" line was written in this shot
    int cueStill = 0, nudges = 0;
    ULONGLONG lastNudge = 0, lastBih = 0;
};
RulesState g_rl;

// ---- vodkafix: 8-ball group indicator, rail rule, ball in hand anywhere -------------------------------------
// In 8-ball games the plugin already reads both players' groups and the game's rule flags at every hit
// (trap.hpp rulesAtHit). From that player object the tick reads them again: your group is shown when it is given
// out (and on demand), and the game's flags tell whose foul a shot was.
uint64_t g_eightSelf = 0;        // a player object of the 8-ball game in progress (from its last hit)
int32_t g_eightGroup = nb::take::kOpen;
ULONGLONG g_eightNextRead = 0;
bool g_eightKeyDown = false;
int g_eightYou = 0;        // the board: your group (board::kSolids / kStripes), kept once you are on the 8
bool g_eightYouOn8 = false, g_eightOppOn8 = false;
int g_eightShooter = -1;   // 0 you, 1 the opponent (from the game's view)

struct EightShot {
    bool armed = false;      // a shot of this game is being followed
    bool isBreak = false;    // all fifteen object balls were on the table before it
    bool nearRest = false;   // latched: the balls are about to stop
    bool wrote = false;      // we set bit 5 for "no rail after contact"
    bool oppFoul = false;    // the game ruled (or is ruling) a foul by the opponent: ball in hand for you
    bool checked = false;    // after our foul write: did the game pass the turn?
    int32_t group = 0;       // the shooter's group when the shot was hit
    int cleared = 0;         // times we took back the game's foul for potting the other group
    ULONGLONG nextFoulLook = 0;
    ULONGLONG endMs = 0;
    int side = -1;           // 0 you, 1 the opponent
    ULONGLONG hitMs = 0;
};
EightShot g_e8;

// Ball in hand anywhere (both games): after the opponent's foul, once your cue is up, the D-pad (or numpad 8/4/6/2)
// moves the cue ball anywhere on the bed, clear of the other balls, with the game's own MISC::_SET_POOL_BALL_POSITION.
struct BallInHand {
    bool armed = false, told = false, placed = false, inputSeen = false, stuckLogged = false;
    ULONGLONG armedMs = 0, cueDownMs = 0;
    bool test = false;          // armed by the test key (H again drops it)
    ULONGLONG gameMoveMs = 0;   // the last time the game itself moved the cue ball (its own "move cue ball" mode)
    nb::XY seen{};              // where the cue ball was last tick
    bool haveSeen = false;
    ULONGLONG lastMs = 0, putAt = 0;
    nb::XY target{};
    int fixes = 0;
};
BallInHand g_bih;
bool g_pmOpen = false;  // vodkafix.5: the settings menu is open (its keys are not ball-in-hand moves)
int g_boardShooter9 = -1;  // the board: whose shot in 9-ball
void walkReset();

// ---- vodkafix.8: the aim lines ----------------------------------------------------------------------------
// The game's predicted paths are not the pool script's: the engine's trajectory component (function 0x336D610 of
// build 1.0.2.1) asks the pool simulation for two point lists each frame and draws them. 0x390A440 builds the cue
// ball's line: the cue ball, a midpoint, the contact (the ghost ball) and, when a ball is hit, a 4th point where the
// cue ball goes after the contact ("mov ebp, 4" at 0x390B16B; 3 = the line ends at the contact, banks kept). Then
// 0x390A1E0 builds the object ball's line from the hit ball (called at 0x336D9CC; "xor eax, eax" in its place = no
// points, no line). Each patch is 5 bytes of the game's code, checked against the original before it is written,
// switched live and put back when the plugin unloads.
struct CodePatch {
    uint32_t rva;
    uint8_t orig[5], mod[5];
    const char* what;
    bool on, bad;
};
CodePatch g_cpObj{0x336D9CC, {0xE8, 0x0F, 0xC8, 0x59, 0x00}, {0x31, 0xC0, 0x0F, 0x1F, 0x00}, "the object ball's line", false, false};
CodePatch g_cpCue{0x390B16B, {0xBD, 0x04, 0x00, 0x00, 0x00}, {0xBD, 0x03, 0x00, 0x00, 0x00}, "the cue ball's line after contact", false, false};

void codePatch(CodePatch& p, bool want) {
    if (p.bad || want == p.on || !g_base) return;
    uint8_t* at = reinterpret_cast<uint8_t*>(g_base + p.rva);
    uint8_t cur[5];
    if (!rd(reinterpret_cast<uintptr_t>(at), cur, 5)) return;
    const uint8_t* from = want ? p.orig : p.mod;
    const uint8_t* to = want ? p.mod : p.orig;
    if (memcmp(cur, from, 5) != 0) {
        p.bad = true;
        logf("aim lines: the game's code at +0x%X is not as expected (%02X %02X %02X %02X %02X): %s stays as the game draws it", p.rva, cur[0], cur[1],
             cur[2], cur[3], cur[4], p.what);
        return;
    }
    DWORD old = 0;
    if (!VirtualProtect(at, 5, PAGE_EXECUTE_READWRITE, &old)) {
        p.bad = true;
        logf("aim lines: the game's code could not be made writable (%lu): %s stays", GetLastError(), p.what);
        return;
    }
    memcpy(at, to, 5);
    DWORD tmp;
    VirtualProtect(at, 5, old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), at, 5);
    p.on = want;
    logf("aim lines: %s %s", p.what, want ? "hidden" : "shown again");
}

// vodkafix.8: the lit ball. 0x390A440 also picks the ball the aim reaches (its contact, the ghost ball, the object
// ball's line and the light all follow from it): it searches the straight line from the cue ball towards the end of
// the predicted path, so after a bank it can pick a ball the cue ball never meets first (the 7 behind the 14). At
// 0x390AD87 it stores that ball's id (r14d). The 8 bytes there ("mov rax, [rsp+0x2F8]") become a jump to a few bytes
// of the plugin's: if r14d is not the ball the plugin worked out (straight from the cue ball along the aim, the first
// ball met; written every tick) it becomes -1 (no ball: nothing lit, no contact, no object line), then the moved
// instruction and back. Only while a pool game is followed; the original bytes go back after.
struct Cave {
    uint8_t* mem = nullptr;
    volatile LONG* allowed = nullptr;  // the ball id the plugin allows (-2: none)
    volatile LONG* runs = nullptr;     // vodkafix.9: times the game went through the site
    volatile LONG* blocks = nullptr;   // times it picked a ball the plugin did not allow
    volatile LONG* seen = nullptr;     // the last ball id the game picked there
    bool on = false, bad = false;
};
Cave g_cave;
constexpr uint32_t kCaveSite = 0x390AD87;
const uint8_t kCaveOrig[8] = {0x48, 0x8B, 0x84, 0x24, 0xF8, 0x02, 0x00, 0x00};

bool caveBuild() {
    if (g_cave.mem) return true;
    uintptr_t site = g_base + kCaveSite;
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity;
    for (uintptr_t d = 0x10000000; d < 0x70000000 && !g_cave.mem; d += gran * 16) {  // within +-2 GB of the site
        for (int sign = -1; sign <= 1 && !g_cave.mem; sign += 2) {
            uintptr_t want = (sign < 0 ? site - d : site + d) & ~(gran - 1);
            g_cave.mem = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(want), 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
        }
    }
    if (!g_cave.mem) return false;
    uint8_t* a = g_cave.mem;
    g_cave.allowed = reinterpret_cast<volatile LONG*>(a + 0x80);
    g_cave.runs = reinterpret_cast<volatile LONG*>(a + 0x84);
    g_cave.blocks = reinterpret_cast<volatile LONG*>(a + 0x88);
    g_cave.seen = reinterpret_cast<volatile LONG*>(a + 0x8C);
    *g_cave.allowed = -2;
    int k = 0;
    auto rel32 = [](uintptr_t from, uintptr_t to) { return static_cast<int32_t>(static_cast<intptr_t>(to) - static_cast<intptr_t>(from)); };
    auto ripTo = [&](volatile LONG* to) {
        int32_t d = rel32(reinterpret_cast<uintptr_t>(a + k + 4), reinterpret_cast<uintptr_t>(to));
        memcpy(a + k, &d, 4), k += 4;
    };
    a[k++] = 0x44, a[k++] = 0x89, a[k++] = 0x35, ripTo(g_cave.seen);  // mov [rip+seen], r14d
    a[k++] = 0xF0, a[k++] = 0xFF, a[k++] = 0x05, ripTo(g_cave.runs);  // lock inc dword [rip+runs]
    a[k++] = 0x44, a[k++] = 0x3B, a[k++] = 0x35, ripTo(g_cave.allowed);  // cmp r14d, [rip+allowed]
    a[k++] = 0x74, a[k++] = 0x0D;  // je +13
    a[k++] = 0xF0, a[k++] = 0xFF, a[k++] = 0x05, ripTo(g_cave.blocks);  // lock inc dword [rip+blocks]
    a[k++] = 0x41, a[k++] = 0xBE, a[k++] = 0xFF, a[k++] = 0xFF, a[k++] = 0xFF, a[k++] = 0xFF;  // mov r14d, -1
    int32_t r;
    memcpy(a + k, kCaveOrig, 8), k += 8;                                                    // mov rax, [rsp+0x2F8]
    a[k++] = 0xE9;                                                                           // jmp site+8
    r = rel32(reinterpret_cast<uintptr_t>(a + k + 4), site + 8);
    memcpy(a + k, &r, 4), k += 4;
    FlushInstructionCache(GetCurrentProcess(), a, k);
    return true;
}

void caveSet(bool want) {
    if (g_cave.bad || want == g_cave.on || !g_base) return;
    uint8_t* at = reinterpret_cast<uint8_t*>(g_base + kCaveSite);
    uint8_t cur[8];
    if (!rd(reinterpret_cast<uintptr_t>(at), cur, 8)) return;
    uint8_t patch[8];
    if (want) {
        if (memcmp(cur, kCaveOrig, 8) != 0) {
            g_cave.bad = true;
            logf("aim lines: the game's code at +0x%X is not as expected: the lit ball stays the game's", kCaveSite);
            return;
        }
        if (!caveBuild()) {
            g_cave.bad = true;
            logf("aim lines: no memory near the game's code for the lit-ball check: the lit ball stays the game's");
            return;
        }
        patch[0] = 0xE9;
        int32_t r = static_cast<int32_t>(reinterpret_cast<intptr_t>(g_cave.mem) - static_cast<intptr_t>(reinterpret_cast<uintptr_t>(at) + 5));
        memcpy(patch + 1, &r, 4);
        patch[5] = patch[6] = patch[7] = 0x90;
    } else {
        if (cur[0] != 0xE9) return;
        memcpy(patch, kCaveOrig, 8);
    }
    DWORD old = 0;
    if (!VirtualProtect(at, 8, PAGE_EXECUTE_READWRITE, &old)) {
        g_cave.bad = true;
        return;
    }
    memcpy(at, patch, 8);
    DWORD tmp;
    VirtualProtect(at, 8, old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), at, 8);
    g_cave.on = want;
    logf("aim lines: %s", want ? "a ball is lit only when the cue ball meets it first, straight (no bank)" : "the lit ball is the game's again");
}

// Each tick of a followed game: the ball the cue ball meets first, straight along the aim (the plugin's own geometry).
void caveTick(const Snap& s) {
    bool want = g_xDirectHighlight && g_sim.ptr;
    caveSet(want);
    if (!g_cave.on || !g_cave.allowed) return;
    LONG allow = -2;
    if (!g_inShot && s.b[0].on) {
        nb::XY balls[nb::kBalls];
        bool on[nb::kBalls];
        for (int i = 0; i < nb::kBalls; i++) {
            balls[i] = nb::XY{s.b[i].x, s.b[i].y};
            on[i] = s.b[i].on;
        }
        int slot = nb::firstContact(balls, on, s.heading);
        int32_t id = -1;
        if (slot > 0 && rd(g_sim.ptr + 0x700 + static_cast<uintptr_t>(slot) * 0x80 + 0x60, &id, 4)) allow = id;
    }
    InterlockedExchange(g_cave.allowed, allow);
    static ULONGLONG lastLog = 0;
    static LONG lastRuns = 0;
    static int logs = 0;
    ULONGLONG now = GetTickCount64();
    if (logs < 80 && now - lastLog > 3000 && !g_inShot) {
        LONG runs = *g_cave.runs;
        if (runs != lastRuns) {
            lastLog = now;
            logs++;
            logf("aim lines: research: the lit-ball spot ran %ld times (blocked %ld), the game's ball id %ld, ours %ld, heading %.2f", runs - lastRuns,
                 static_cast<long>(InterlockedExchange(g_cave.blocks, 0)), static_cast<long>(*g_cave.seen), static_cast<long>(allow), s.heading);
            lastRuns = runs;
        }
    }
}

// ---- vodkafix.8: watch the computer's shots ------------------------------------------------------------------
// On the computer's turn the pool game cuts to a close-up of the opponent's face. With watch_computer on, the plugin
// shows its own camera instead: up on a long side of the table (the side away from the cue ball, so the shooter is
// not in the way), looking down at the middle of the bed, from the computer's aim until its balls stop. When the
// player's cue comes up, or the overhead view is on, the game's camera is back.
int g_watchCam = 0;
bool g_watchOn = false;
int g_watchFights = 0;
ULONGLONG g_watchFightFrom = 0;

void watchStop(const char* why) {
    if (!g_watchOn && !g_watchCam) return;
    vise::game::Camera cams(g_inv);
    if (g_watchCam) {
        if (g_inv.try_call<bool>(N::CAMERA::DOES_CAM_EXIST, g_watchCam).value_or(false)) {
            cams.set_active(g_watchCam, false);
            cams.render_script_cams(false, false, 0, true, false, 0);
            cams.destroy_cam(g_watchCam, false);
        }
    }
    g_watchCam = 0;
    g_watchOn = false;
    logf("watch: the game's camera is back (%s)", why);
}

void watchTick(const Snap& s, ULONGLONG now) {
    // whose turn: the game's own shooter (its player objects), not "no cue up yet" (also true for a moment when the
    // turn stays yours); during a shot, whoever hit it
    bool cpuTurn = false;
    if ((g_phase == kWatch8 || g_phase == kPlay9) && !s.cue) {
        if (g_inShot) cpuTurn = !g_byPlayer;
        else {
            uint64_t self = g_phase == kWatch8 ? g_eightSelf : g_rl.self;
            nb::take::View v;
            char why[160];
            if (self && nb::take::readView([](uint64_t a, void* out, size_t n) { return rd(static_cast<uintptr_t>(a), out, n); }, self, v, why,
                                           sizeof(why)) == nullptr)
                cpuTurn = v.shooterSide() == 1 && !g_cueSeen;
        }
    }
    bool want = g_xWatchCpu && cpuTurn && g_shots >= 1 && !poolplus::camera::overheadOn() && !g_pmOpen;
    if (!want) {
        if (g_watchOn) watchStop(!g_xWatchCpu ? "turned off" : poolplus::camera::overheadOn() ? "the overhead view" : "your turn");
        return;
    }
    vise::game::Camera cams(g_inv);
    if (!g_watchOn) {
        // the table in the world: origin mid-bed, right across, fwd along, up
        float side = s.b[0].on && s.b[0].x > 0 ? -1.0f : 1.0f;  // the long side away from the cue ball
        float back = 2.1f, high = 1.7f;
        // a wall or a pillar on that side: the clearer side, closer in if need be
        {
            vise::game::World world(g_inv);
            auto me = g_inv.try_call<NativeHandle>(N::PLAYER::PLAYER_PED_ID);
            Vec3 c{s.origin[0] + s.up[0] * 1.0f, s.origin[1] + s.up[1] * 1.0f, s.origin[2] + s.up[2] * 1.0f};
            auto room = [&](float sd) {
                Vec3 to{c.x + s.right[0] * sd * back + s.up[0] * (high - 1.0f), c.y + s.right[1] * sd * back + s.up[1] * (high - 1.0f),
                        c.z + s.right[2] * sd * back + s.up[2] * (high - 1.0f)};
                auto h = world.raycast(c, to, -1, me.value_or(NativeHandle{}), 7);
                if (!h || !h->hit) return back;
                float d = std::sqrt((h->coords.x - c.x) * (h->coords.x - c.x) + (h->coords.y - c.y) * (h->coords.y - c.y) +
                                    (h->coords.z - c.z) * (h->coords.z - c.z));
                return d - 0.3f;
            };
            float a = room(side), b = room(-side);
            if (b > a + 0.3f) {
                side = -side;
                a = b;
            }
            back = std::clamp(a, 1.0f, back);
        }
        Vec3 pos{s.origin[0] + s.right[0] * side * back + s.up[0] * high, s.origin[1] + s.right[1] * side * back + s.up[1] * high,
                 s.origin[2] + s.right[2] * side * back + s.up[2] * high};
        float dx = s.origin[0] - pos.x, dy = s.origin[1] - pos.y, dz = s.origin[2] - pos.z;
        float yaw = std::atan2(-dx, dy), pitch = std::atan2(dz, std::hypot(dx, dy));
        g_watchCam = cams.create_camera(vise::game::joaat32("DEFAULT_SCRIPTED_CAMERA"), false);
        if (!g_inv.try_call<bool>(N::CAMERA::DOES_CAM_EXIST, g_watchCam).value_or(false)) {
            g_watchCam = 0;
            return;
        }
        cams.set_coord(g_watchCam, pos, true);
        cams.set_rot(g_watchCam, Vec3{pitch, 0.0f, yaw}, 2, true);
        cams.set_fov(g_watchCam, 55.0f);
        cams.set_active(g_watchCam, true);
        cams.render_script_cams(true, false, 0, true, false, 0);
        g_watchOn = true;
        g_watchFights = 0;
        logf("watch: the computer's turn: a wide view of the table (from the %s side)", side > 0 ? "+x" : "-x");
        return;
    }
    // the game cuts to its close-up: ours back in front (and give up if it takes the view back nearly every frame)
    if (!g_inv.try_call<bool>(N::CAMERA::IS_CAM_RENDERING, g_watchCam).value_or(true)) {
        if (now - g_watchFightFrom > 2000) {
            g_watchFightFrom = now;
            g_watchFights = 0;
        }
        if (++g_watchFights > 45) {
            watchStop("the game takes its camera back every frame here");
            g_xWatchCpu = false;  // for this session
            return;
        }
        cams.set_active(g_watchCam, true);
        cams.render_script_cams(true, false, 0, true, false, 0);
    }
}

void aimLinesTick() {
    codePatch(g_cpObj, g_xHideObjPath);
    codePatch(g_cpCue, g_xHideCuePath);
}

// ---- vodkafix.7: ball in hand anywhere, the game's own way -------------------------------------------------
// The game's "move cue ball" mode (A on the cue ball, the stick moves it, A places it) is script function 0x16B61A
// of the pool program. Each step it works out the new spot, asks _IS_POINT_IN_SCRIPT_AREA (the area behind the head
// string) and checks the gap to the nearest ball; both answers meet at one conditional jump (code+0x16BEE7) that
// skips the three _SET_POOL_BALL_POSITION calls when the spot is refused. With the jump's target moved to the next
// instruction (4 operand bytes; the bytes are checked first) every spot is taken. The plugin then does the two
// checks the game no longer makes: the ball stays on the cloth, and off the other balls. Not on the break (the
// kitchen stays for the break). The original bytes go back at every hit and when the game ends.
// In the overhead view the stick moves the ball by the screen (up = up) instead of by your character's facing.
// vodkafix.8: that was the wrong function (0x16B61A is not the player's placing; its patch let the cue ball onto
// other balls and moved no head string). The player's "move cue ball" is 0x1EEEA2: each step it reads the cue ball's
// position, asks _IS_POINT_IN_SCRIPT_AREA (the box behind the head string the script attaches to the table at
// 0x1EF388) and, when the ball is outside, snaps it to _GET_CLOSEST_POINT_IN_SCRIPT_AREA before
// _SET_POOL_BALL_POSITION. A 1-byte JUMP at the snap block's first instruction (0x1EFB72) to the position call
// (0x1EFBC5) leaves the ball where the stick put it. The game's own spacing from the other balls is untouched.
constexpr uint32_t kPlaceAt = 0x1EFB72;
const uint8_t kPlaceSig[17] = {0x3c, 0x25, 0x11, 0x1f, 0xcd, 0xe5, 0x2f, 0x82, 0x99, 0xee, 0xb5, 0xd7, 0x32, 0xa1, 0x7a, 0x08, 0x38};  // code+0x1EFB64
const uint8_t kPlaceOrig[3] = {0x7a, 0x08, 0x38};  // op002 + the first bytes of the snap block
const uint8_t kPlaceNew[3] = {0x69, 0x19, 0x70};   // JUMP -> 0x1EFBC5
struct Place {
    bool patched = false, bad = false;
    uint64_t at = 0;  // the operand's address while patched
    nb::XY good{}, last{};
    bool haveGood = false, haveLast = false;
    ULONGLONG placingUntil = 0, lastMs = 0;
    bool told = false;
    int lastOn = -1;          // vodkafix.9: research, the cue ball's "on the bed" byte while placing
    int logged = 0;
    ULONGLONG logMs = 0;
};
Place g_place;

bool placeWrite(uint64_t at, const uint8_t* bytes) {
    DWORD old = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(at), 3, PAGE_EXECUTE_READWRITE, &old)) return false;
    bool ok = true;
    __try {
        memcpy(reinterpret_cast<void*>(at), bytes, 3);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    DWORD tmp;
    VirtualProtect(reinterpret_cast<void*>(at), 3, old, &tmp);
    return ok;
}

void placePatch(bool want, const char* why) {
    if (want == g_place.patched || g_place.bad) return;
    if (!want) {
        uint8_t cur[3];
        if (rd(g_place.at, cur, 3) && memcmp(cur, kPlaceNew, 3) == 0) placeWrite(g_place.at, kPlaceOrig);
        g_place.patched = false;
        logf("ball in hand: the head string is back (%s)", why);
        return;
    }
    uint64_t code = g_rl.code;
    static bool toldNoCode = false;
    if (!code || trap::rulesCode(code) >= 0) {  // only on the pool program this build knows
        if (!toldNoCode) logf("ball in hand: anywhere waits: the pool script's code is not known yet (code 0x%llX)", static_cast<unsigned long long>(code));
        toldNoCode = true;
        return;
    }
    uint8_t sig[17];
    if (!rd(code + kPlaceAt - 14, sig, sizeof(sig)) || memcmp(sig, kPlaceSig, sizeof(sig)) != 0) {
        g_place.bad = true;
        logf("ball in hand: the bytes at code+0x%X are not the expected ones: anywhere stays off this session", kPlaceAt);
        return;
    }
    g_place.at = code + kPlaceAt;
    if (!placeWrite(g_place.at, kPlaceNew)) {
        g_place.bad = true;
        logf("ball in hand: the script could not be changed (protect/write failed): anywhere stays off this session");
        return;
    }
    g_place.patched = true;
    logf("ball in hand: the head string snap is off: the whole table is open to the game's own \"move cue ball\" (%s)", why);
}

void placeReset() {
    placePatch(false, "the game ended");
    bool bad = g_place.bad;
    g_place = Place{};
    g_place.bad = bad;
}

void placeTick(const Snap& s, ShotEvent ev, ULONGLONG now) {
    if (ev == kStarted) {
        placePatch(false, "a shot");
        g_place.haveGood = g_place.haveLast = false;
        g_place.lastOn = -1;
        return;
    }
    bool want = g_xBih && !g_inShot && g_shots >= 1;  // vodkafix.8: not off for a moment when the ball is pushed into a rail
    placePatch(want, "after the break, between shots");
    if (!g_place.patched || g_inShot) return;
    // vodkafix.9: the vodkafix.8 log never saw the game's "move cue ball" move it: while it is held, its "on the bed"
    // byte is likely 0. A cue ball at bed height near the table is followed all the same; one in a pocket (z -0.15) is not.
    const Ball& cb = s.b[0];
    bool cueHere = cb.on || (cb.z > -0.08f && cb.z < 0.3f && std::fabs(cb.x) < 0.9f && std::fabs(cb.y) < 1.5f);
    if (g_place.logged < 60 && ((cb.on ? 1 : 0) != g_place.lastOn || (cueHere && now - g_place.logMs > 1000 && g_place.haveLast &&
                                                                       std::hypot(cb.x - g_place.last.x, cb.y - g_place.last.y) > 0.002f))) {
        g_place.logged++;
        g_place.logMs = now;
        logf("ball in hand: research: cue ball on %d, at (%+.3f,%+.3f,%+.3f), overhead %d", cb.on ? 1 : 0, cb.x, cb.y, cb.z,
             poolplus::board::g_overhead ? 1 : 0);
    }
    g_place.lastOn = cb.on ? 1 : 0;
    if (!cueHere) return;
    nb::XY cur{s.b[0].x, s.b[0].y};
    nb::XY others[nb::kBalls];
    int m = 0;
    for (int i = 1; i < nb::kBalls; i++)
        if (s.b[i].on) others[m++] = nb::XY{s.b[i].x, s.b[i].y};
    float step = g_place.haveLast ? std::hypot(cur.x - g_place.last.x, cur.y - g_place.last.y) : 0.0f;
    if (step > 0.0005f && step < 0.08f) {  // a small move with no shot: the game's own "move cue ball" at work
        if (now > g_place.placingUntil) logf("ball in hand: the game's \"move cue ball\" is moving it");
        g_place.placingUntil = now + 400;
    }
    bool placing = now < g_place.placingUntil;
    float dt = g_place.lastMs ? std::min(0.05f, (now - g_place.lastMs) / 1000.0f) : 0.0f;
    g_place.lastMs = now;
    // vodkafix.8: the cushion lines as balls really rest against them in this game (logged rests reach |x| 0.587 and
    // |y| 1.204; the plugin's 9-ball limits, 0.570 / 1.185, refused the game's own spot behind the head string)
    constexpr float kMaxX = 0.588f, kMaxY = 1.210f;
    auto onCloth = [&](nb::XY p) { return std::fabs(p.x) <= kMaxX && std::fabs(p.y) <= kMaxY; };
    auto valid = [&](nb::XY p) { return onCloth(p) && nb::cueSpotFree(others, m, p); };
    // the nearest good spot to p: on the cloth, clear of the balls
    auto nearestValid = [&](nb::XY p, nb::XY& out) {
        nb::XY c{std::clamp(p.x, -kMaxX, kMaxX), std::clamp(p.y, -kMaxY, kMaxY)};
        if (valid(c)) {
            out = c;
            return true;
        }
        for (float r = 0.005f; r <= 0.40f; r += 0.005f)
            for (int k = 0; k < 36; k++) {
                float a = k * 0.174533f;
                nb::XY q{std::clamp(c.x + r * std::cos(a), -kMaxX, kMaxX), std::clamp(c.y + r * std::sin(a), -kMaxY, kMaxY)};
                if (valid(q)) {
                    out = q;
                    return true;
                }
            }
        return false;
    };
    // The overhead view: the stick by the screen. The game moved it by your facing this tick; that is replaced.
    if (placing && poolplus::board::g_overhead && dt > 0 && !g_pmOpen) {
        Pad p = readPad();
        float mag = std::hypot(p.lx, p.ly);
        if (mag > 0.25f) {
            auto rot = g_inv.try_call<vise::Vec3>(N::CAMERA::GET_FINAL_RENDERED_CAM_ROT, int32_t{2});
            float rl = std::hypot(s.right[0], s.right[1]), fl = std::hypot(s.fwd[0], s.fwd[1]);
            if (rot.has_value() && rl > 1e-4f && fl > 1e-4f) {
                float k = std::min(1.0f, (mag - 0.25f) / 0.75f) / mag;
                float sx = p.lx * k, sy = p.ly * k, yaw = rot->z;
                float wx = (std::cos(yaw) * sx - std::sin(yaw) * sy) * g_xBihSpeed * dt;
                float wy = (std::sin(yaw) * sx + std::cos(yaw) * sy) * g_xBihSpeed * dt;
                float tdx = (wx * s.right[0] + wy * s.right[1]) / (rl * rl), tdy = (wx * s.fwd[0] + wy * s.fwd[1]) / (fl * fl);
                nb::XY from = g_place.haveGood ? g_place.good : cur;
                nb::XY to = from;
                if (!nearestValid(nb::XY{from.x + tdx, from.y + tdy}, to)) to = from;  // slides along a cushion or a ball
                float px, py;
                toWorld(s, to.x, to.y, px, py);
                if (nativeSetBall(g_sim.id, 0, px, py)) {
                    if (!g_place.told) logf("ball in hand: the overhead view moves it by the screen");
                    g_place.told = true;
                    g_place.good = g_place.last = to;
                    g_place.haveGood = g_place.haveLast = true;
                    return;
                }
            }
        }
    }
    // Every tick (the game no longer refuses a spot): off the cloth or onto a ball goes back to the last good spot, or
    // to the nearest good one if there is none yet.
    // Only while the game's "move cue ball" is at work and for 1.5 s after (A places it): a ball that came to rest
    // against another after a shot is the game's and is left alone.
    // vodkafix.9: and at any time between shots when it is plainly wrong (past the cushion line, or well into another
    // ball): with the head-string snap off, nothing of the game's keeps it on the bed in the overhead view.
    auto plainlyWrong = [&](nb::XY p) {
        if (std::fabs(p.x) > kMaxX + 0.004f || std::fabs(p.y) > kMaxY + 0.004f) return true;
        for (int i = 0; i < m; i++)
            if (std::hypot(others[i].x - p.x, others[i].y - p.y) < nb::kBallD * 0.85f) return true;
        return false;
    };
    bool inWindow = g_place.placingUntil && now < g_place.placingUntil + 1500;
    if ((!valid(cur) && inWindow) || plainlyWrong(cur)) {
        // vodkafix.8: the nearest good spot to where it was pushed (it stops against the cushion or the ball, and slides
        // along it), not the last good spot (that could be 30 cm back: the ball jumped)
        nb::XY to;
        bool have = nearestValid(cur, to);
        if (!have && g_place.haveGood && valid(g_place.good)) {
            to = g_place.good;
            have = true;
        }
        if (have) {
            float px, py;
            toWorld(s, to.x, to.y, px, py);
            if (nativeSetBall(g_sim.id, 0, px, py)) {
                static ULONGLONG told = 0;
                if (now - told > 3000) {
                    told = now;
                    logf("ball in hand: (%+.3f,%+.3f) is %s: back to (%+.3f,%+.3f)", cur.x, cur.y, onCloth(cur) ? "on another ball" : "off the cloth", to.x,
                         to.y);
                }
                g_place.good = g_place.last = to;
                g_place.haveGood = g_place.haveLast = true;
                return;
            }
        }
    }
    if (valid(cur)) {
        g_place.good = cur;
        g_place.haveGood = true;
    }
    g_place.last = cur;
    g_place.haveLast = true;
}

// ---- vodkafix.6: the aim guide hunt (an experiment, from the menu) -------------------------------------------
// The game's aim lines (where the object ball goes, where the cue ball goes) have no native to turn them off. They
// are drawn by the engine while the pool simulation aims; the flags that drive them are likely in the sim's last
// bytes, next to "aiming enabled" (+0xBD0DC, set by MISC::_SET_POOL_AIMING_ENABLED). The menu picks one of those
// bytes and holds it at 0 or 1 every tick; you watch which lines go. Not the hit-pending or cue-active bytes
// (+0xBD0DD, +0xBD0DE): those start shots. Each change is logged with the byte's own value.
const uint32_t kGuideCand[] = {0xBD0DC, 0xBD0DF, 0xBD0D0, 0xBD0D1, 0xBD0D2, 0xBD0D3, 0xBD0D4, 0xBD0D5, 0xBD0D6, 0xBD0D7,
                               0xBD0D8, 0xBD0D9, 0xBD0DA, 0xBD0DB, 0xBD0E0, 0xBD0E1, 0xBD0E2, 0xBD0E3, 0xBD0E4, 0xBD0E5,
                               0xBD0E6, 0xBD0E7, 0xBD0E8, 0xBD0E9, 0xBD0EA, 0xBD0EB, 0xBD0EC, 0xBD0ED, 0xBD0EE, 0xBD0EF};
constexpr int kGuideN = static_cast<int>(sizeof(kGuideCand) / sizeof(kGuideCand[0]));
int g_ghSel = 0;     // which byte
int g_ghForce = -1;  // -1 the game's own, 0 or 1 held
bool g_ghDumped = false;

int ghRead(int sel) {
    uint8_t b = 0;
    if (!g_sim.ptr || !rd(g_sim.ptr + kGuideCand[sel], &b, 1)) return -1;
    return b;
}

void ghTick() {
    if (!g_sim.ptr) return;
    if (!g_ghDumped) {  // once a game: the sim's last 0x60 bytes, for the notes
        g_ghDumped = true;
        uint8_t t[0x60];
        if (rd(g_sim.ptr + 0xBD090, t, sizeof(t))) {
            char line[0x60 * 3 + 1];
            for (int i = 0; i < 0x60; i++) sprintf_s(line + i * 3, 4, "%02X ", t[i]);
            logf("guide hunt: sim +0xBD090..+0xBD0EF: %s", line);
        }
    }
    if (g_ghForce < 0) return;
    int cur = ghRead(g_ghSel);
    if (cur < 0 || cur == g_ghForce) return;
    trap::rulesPut(g_sim.ptr + kGuideCand[g_ghSel], 1, static_cast<uint32_t>(cur), static_cast<uint32_t>(g_ghForce));
}


const char* eightGroupLine(int32_t g) {
    return g == nb::take::kSolids ? "You are SOLIDS (1-7)." : g == nb::take::kStripes ? "You are STRIPES (9-15)."
         : g == nb::take::kOnThe8 ? "Your group is cleared: you are on the 8." : "Open table: no groups yet.";
}

void eightGroupSeen(int32_t g) {
    if (g == g_eightGroup) return;
    int32_t was = g_eightGroup;
    g_eightGroup = g;
    logf("8-ball: your group %s -> %s", nb::take::groupName(was), nb::take::groupName(g));
    if (g_xGroup && g != nb::take::kOpen && !poolplus::board::showing()) hint("8-BALL", eightGroupLine(g), 4.0f);
}

void eightReset() {
    g_eightYou = 0;
    g_eightYouOn8 = g_eightOppOn8 = false;
    g_eightShooter = -1;
    g_eightSelf = 0;
    g_eightGroup = nb::take::kOpen;
    g_eightKeyDown = false;
    g_e8 = EightShot{};
}

void bihReset() {
    if (g_bih.armed && !g_mayChoose) hidClose();
    g_bih = BallInHand{};
}

void bihArm(const char* why) {
    if (!g_xBih || g_bih.armed) return;
    g_bih = BallInHand{};
    g_bih.armed = true;
    logf("ball in hand: yours (%s): the game's own \"move cue ball\" places it anywhere on the table", why);
}

bool rulesActive() { return g_rulesWanted && g_rl.seen && !g_rl.off; }

void rulesReset() {
    g_rl = RulesState{};
    trap::g_rulesNine = 0;
}

void rulesStandDown(const char* why, const char* detail) {
    if (g_rl.off) return;
    g_rl.off = true;
    trap::g_rulesNine = 0;
    logf("rules: stand down for this game: %s%s%s; nothing more is written, the pool script plays its own 8-ball rules from here "
         "(%d write(s) made in this game)",
         why, detail && *detail ? ": " : "", detail ? detail : "", g_rl.writes);
}

const char* sideName(int side) { return side == 0 ? "yours" : side == 1 ? "the opponent's" : "nobody's"; }

bool rulesWrite(const nb::take::Write& w, const char* when) {
    uint32_t found = 0;
    bool ok = trap::rulesPut(w.addr, w.width, w.was, w.now, &found);
    (ok ? g_rl.writes : g_rl.failed)++;
    if (ok && nb::take::isGroup8Write(w)) trap::g_rules8Group = w.addr;
    if (ok)
        logf("rules: %s: write %s: [0x%llX] %0*X -> %0*X: done", when, w.what, static_cast<unsigned long long>(w.addr), w.width * 2, w.was,
             w.width * 2, w.now);
    else
        logf("rules: %s: write %s: [0x%llX] %0*X -> %0*X: NOT done, the cell held %0*X (tried again next tick)", when, w.what,
             static_cast<unsigned long long>(w.addr), w.width * 2, w.was, w.width * 2, w.now, w.width * 2, found);
    return ok;
}

// "balls: 0 c T | 1 s T | ..." (group o/s/t/8/c, state T on the table / D down / X off the table)
void rulesLogBalls(const char* when, const nb::take::View& v) {
    char line[400];
    int n = 0;
    for (int i = 0; i < nb::kBalls; i++)
        n += sprintf_s(line + n, sizeof(line) - n, "%s%d %c%c", i ? " | " : "", i, nb::take::groupCode(v.ball[i].group), nb::take::stateCode(v.ball[i].state));
    logf("rules: balls %s: %s", when, line);
}

// The records of the hit breakpoint (trap.hpp rulesAtHit).
void rulesDrainHits() {
    trap::RulesRec recs[trap::kRulesRing];
    int n = trap::rulesDrain(recs, trap::kRulesRing);
    for (int i = 0; i < n; i++) {
        const trap::RulesRec& r = recs[i];
        if (r.eight) {  // 1.7.1: a game that is not 9-ball: only the ball 8 group is put back
            if (!r.ok) {
                if (!g_rl.eightLogged)
                    logf("rules: 8-ball game: at the hit: the checks did not hold (%s%s%s): the ball 8 group is not looked at", r.why ? r.why : "?",
                         r.detail[0] ? ": " : "", r.detail);
                g_rl.eightLogged = true;
                continue;
            }
            const nb::take::View& v = r.v;
            g_eightSelf = r.self;  // vodkafix: 8-ball group indicator
            eightGroupSeen(v.group[0]);
            if (!g_rl.eightLogged || r.nWrites) {
                logf("rules: 8-ball game: at the hit: flags 0x%08X (bit 29 %d), game over %u, winner %d; the ball 8 group %s; this session's ball 8 "
                     "write %s",
                     v.flags, (v.flags >> 29) & 1, v.over, v.winner, nb::take::groupName(v.ball[8].group),
                     trap::g_rules8Group ? "still to be put back" : "none (or put back)");
                rulesLogBalls("at the hit of an 8-ball game", v);
            }
            g_rl.eightLogged = true;
            for (int k = 0; k < r.nWrites; k++) {
                const nb::take::Write& w = r.writes[k];
                logf("rules: 8-ball game: at the hit: write %s: [0x%llX] %08X -> %08X: %s (the cell held %08X)", w.what,
                     static_cast<unsigned long long>(w.addr), w.was, w.now, r.done[k] ? "done" : "NOT done", r.found[k]);
                bool restore8 = w.was == static_cast<uint32_t>(nb::take::kSolids) && w.now == static_cast<uint32_t>(nb::take::kOnThe8);  // vodkafix: not the open-table writes
                if (restore8 && (r.done[k] || r.found[k] == static_cast<uint32_t>(nb::take::kOnThe8))) trap::g_rules8Group = 0;
            }
            if (r.ok && r.code) g_rl.code = r.code;  // vodkafix.8: the code address in 8-ball games too (ball in hand anywhere)
            continue;
        }
        g_rl.hits++;
        if (!r.ok) {
            logf("rules: at the hit: the checks did not hold: %s%s%s (player 0x%llX, code 0x%llX); nothing written", r.why ? r.why : "?",
                 r.detail[0] ? ": " : "", r.detail, static_cast<unsigned long long>(r.self), static_cast<unsigned long long>(r.code));
            rulesStandDown("a check at the hit failed", r.why);
            continue;
        }
        if (!g_rl.seen || r.game != g_rl.game)
            logf("rules: at the hit: pool program 0x%08X, code at 0x%llX: all %d code signatures match; game object 0x%llX (from player 0x%llX) "
                 "laid out as mapped",
                 nb::take::kPoolProgram, static_cast<unsigned long long>(r.code), nb::take::kNumSigs, static_cast<unsigned long long>(r.game),
                 static_cast<unsigned long long>(r.self));
        g_rl.seen = true;
        g_rl.self = r.self;
        g_rl.game = r.game;
        g_rl.code = r.code;
        const nb::take::View& v = r.v;
        logf("rules: hit %d: you 0x%llX index %u (group %s), the opponent 0x%llX index %u (group %s); shooter %s (from player 0x%llX); "
             "flags 0x%08X (bit 29 %d), game over %u, winner %d, timers 0x%X/0x%X",
             g_rl.hits, static_cast<unsigned long long>(v.player[0]), v.index[0], nb::take::groupName(v.group[0]),
             static_cast<unsigned long long>(v.player[1]), v.index[1], nb::take::groupName(v.group[1]), sideName(v.shooterSide()),
             static_cast<unsigned long long>(r.self), v.flags, (v.flags >> 29) & 1, v.over, v.winner, v.waitTimer, v.turnTimer);
        rulesLogBalls("at the hit (before the writes)", v);
        if (!g_rl.ball8GroupLogged && v.ball[8].group != nb::take::kOnThe8 && v.ball[8].group != nb::take::kSolids) {
            g_rl.ball8GroupLogged = true;
            logf("rules: ball 8's group is 0x%08X (%s), not 'on the 8': left as it is (hitting the 8 first may be a foul to the script; the "
                 "rest-time ruling below clears it if 9-ball says legal)",
                 static_cast<unsigned>(v.ball[8].group), nb::take::groupName(v.ball[8].group));
        }
        for (int k = 0; k < r.nWrites; k++) {
            const nb::take::Write& w = r.writes[k];
            (r.done[k] ? g_rl.writes : g_rl.failed)++;
            if (r.done[k] && nb::take::isGroup8Write(w)) trap::g_rules8Group = w.addr;
            if (r.done[k])
                logf("rules: at the hit: write %s: [0x%llX] %0*X -> %0*X: done", w.what, static_cast<unsigned long long>(w.addr), w.width * 2, w.was,
                     w.width * 2, w.now);
            else
                logf("rules: at the hit: write %s: [0x%llX] %0*X -> %0*X: NOT done, the cell held %0*X (tried again from the tick)", w.what,
                     static_cast<unsigned long long>(w.addr), w.width * 2, w.was, w.width * 2, w.now, w.width * 2, r.found[k]);
        }
    }
}

bool rulesView(nb::take::View& v) {
    char why[160];
    const char* bad = nb::take::readView([](uint64_t a, void* out, size_t n) { return rd(static_cast<uintptr_t>(a), out, n); }, g_rl.self, v, why,
                                         sizeof(why));
    if (bad) {
        rulesStandDown(bad, why);
        return false;
    }
    if (v.game != g_rl.game) {
        rulesStandDown("the player points at another game object", nullptr);
        return false;
    }
    return true;
}

// The largest speed of the balls the script rests on (on the bed and "on the table" in its ball table), and
// whether any of them moved more than 3 mm since the last reading.
float scriptSpeed(const Snap& s, const nb::take::View& v, bool& movedMuch) {
    float best = 0.0f;
    movedMuch = false;
    for (int i = 0; i < nb::kBalls; i++) {
        if (!s.b[i].on || v.ball[i].state != nb::take::kOnTable) continue;
        best = std::max(best, std::hypot(s.b[i].vx, s.b[i].vy));
        if (g_prevValid && g_prev.b[i].on && std::hypot(s.b[i].x - g_prev.b[i].x, s.b[i].y - g_prev.b[i].y) > 0.003f) movedMuch = true;
    }
    return best;
}

nb::TableState motionTableOf(const Snap& s, const nb::ShotFacts& f) {
    nb::XY pos[nb::kBalls];
    for (int i = 0; i < nb::kBalls; i++) pos[i] = nb::XY{s.b[i].x, s.b[i].y};
    return nb::motionTable(tableState(s), pos, f);
}

// "fact:" lines: each ball that leaves the bed in this shot, as a pocket or not (yet).
void rulesFacts(const Snap& s, const nb::ShotFacts& f, ULONGLONG now) {
    for (int i = 0; i < nb::kBalls; i++) {
        if (!g_before.b[i].on || s.b[i].on) continue;
        bool pocket = s.b[i].pocket >= 0 || f.pocketEv[i];
        unsigned bit = 1u << i;
        if (pocket ? (g_rl.factPocket & bit) : (g_rl.factOff & bit)) continue;
        (pocket ? g_rl.factPocket : g_rl.factOff) |= bit;
        logf("rules: fact: +%llu ms slot %d %s (pocket %d, event %d) at (%+.3f,%+.3f,%+.3f)%s", static_cast<unsigned long long>(now - g_rl.hitMs), i,
             pocket ? "in a pocket" : "off the bed, no pocket", s.b[i].pocket, f.pocketEv[i], s.b[i].x, s.b[i].y, s.b[i].z,
             pocket ? "" : nb::nearPocket(s.b[i].x, s.b[i].y) ? " (near a pocket: not taken as jumped while the balls move)" : " (jumped)");
    }
}

void rulesRestLine(const nb::take::View& v, uint32_t want, ULONGLONG now, int consumed) {
    RulesState::Seen cur;
    cur.flags = v.flags;
    cur.wait = v.waitTimer;
    cur.turn = v.turnTimer;
    cur.shooter = v.shooter;
    cur.over = v.over;
    cur.winner = v.winner;
    cur.want = want;
    const RulesState::Seen& l = g_rl.lastRest;
    if (g_rl.lastRestValid && !consumed && l.flags == cur.flags && l.wait == cur.wait && l.turn == cur.turn && l.shooter == cur.shooter &&
        l.over == cur.over && l.winner == cur.winner && l.want == cur.want)
        return;
    g_rl.lastRest = cur;
    g_rl.lastRestValid = true;
    logf("rules: rest: +%llu ms after the rest (+%llu ms after the hit): flags 0x%08X (5:%d 6:%d 9:%d 18:%d 27:%d), shooter %s, game over %u, "
         "winner %d, wait timer 0x%X, turn timer 0x%X (0x%X in motion); 9-ball wants 0x%08X%s%s",
         static_cast<unsigned long long>(now - g_rl.restAt), static_cast<unsigned long long>(now - g_rl.hitMs), v.flags,
         (v.flags & nb::take::kFoul) != 0, (v.flags & nb::take::kLegalPot) != 0, (v.flags & nb::take::kBreakDone) != 0,
         (v.flags & nb::take::kGroupsOut) != 0, (v.flags & nb::take::kInMotion) != 0,
         v.shooter == g_rl.shooterAtHit ? "the same" : sideName(v.shooterSide()), v.over, v.winner, v.waitTimer, v.turnTimer,
         g_rl.turnTimerMotion, want, consumed ? "; script ruled: " : "", consumed ? nb::take::consumedName(consumed) : "");
}

// The cue ball: "bih:" when the game puts it somewhere while the script has no shot in motion (a jump of more than
// 2 cm between two readings); moved off a ball it overlaps (the 8, which the script keeps "down", or any other)
// once everything has stood still for two readings.
void rulesCueGuard(const Snap& s, const nb::take::View& v, ULONGLONG now) {
    if (g_phase != kPlay9 || !g_prevValid) return;
    const Ball& c = s.b[0];
    const Ball& p = g_prev.b[0];
    nb::XY cue{c.x, c.y};
    const int eight = g_roles.slotOf(8), nine = g_roles.slotOf(9);
    auto dist = [&](int slot) { return s.b[slot].on && c.on ? std::hypot(s.b[slot].x - c.x, s.b[slot].y - c.y) : -1.0f; };
    bool jump = c.on != p.on || std::hypot(c.x - p.x, c.y - p.y) > 0.02f;
    // 1.7.1: not in the first second after a hit (the script sets bit 27 a few ticks after the cue ball starts: shot 2 of
    // 1.7.0 logged the struck cue ball as "put at"); only the log line, the nudge below needs two still readings anyway
    bool logOk = nb::bihLogAllowed(false, now - g_rl.hitMs, g_rl.hitMs != 0);
    if (jump && logOk && (now - g_rl.lastBih >= 1000 || !g_rl.cueRefValid)) {
        g_rl.lastBih = now;
        g_rl.cueRefValid = true;
        logf("rules: bih: the cue ball was put at (%+.3f,%+.3f) %s (was (%+.3f,%+.3f) %s); the 8 %s at (%+.3f,%+.3f) d8 %.3f, the 9 %s at "
             "(%+.3f,%+.3f) d9 %.3f; flags 0x%08X, shooter %s",
             c.x, c.y, c.on ? "on" : "off", p.x, p.y, p.on ? "on" : "off", nb::take::stateName(v.ball[eight].state), s.b[eight].x, s.b[eight].y,
             dist(eight), nb::take::stateName(v.ball[nine].state), s.b[nine].x, s.b[nine].y, dist(nine), v.flags, sideName(v.shooterSide()));
    }
    bool still = c.on && p.on && !jump && std::hypot(c.x - p.x, c.y - p.y) < 0.0005f;
    for (int i = 1; i < nb::kBalls && still; i++)
        if (s.b[i].on != g_prev.b[i].on || (s.b[i].on && std::hypot(s.b[i].x - g_prev.b[i].x, s.b[i].y - g_prev.b[i].y) > 0.0005f)) still = false;
    if (!still) {
        g_rl.cueStill = 0;
        return;
    }
    if (++g_rl.cueStill < 2) return;
    nb::XY others[nb::kBalls];
    int slotOf[nb::kBalls];
    int m = 0;
    for (int i = 1; i < nb::kBalls; i++)
        if (s.b[i].on) {
            slotOf[m] = i;
            others[m++] = nb::XY{s.b[i].x, s.b[i].y};
        }
    int k = nb::cueOverlap(others, m, cue);
    if (k < 0 || now - g_rl.lastNudge < 300) return;
    g_rl.lastNudge = now;
    int hitSlot = slotOf[k];
    if (g_rl.nudges >= 12) {
        if (g_rl.nudges++ == 12) logf("rules: nudge: the cue ball overlaps slot %d again; 12 nudges in this game: no more", hitSlot);
        return;
    }
    nb::XY to;
    g_rl.nudges++;
    if (!nb::freeCueSpot(others, m, cue, to)) {
        logf("rules: nudge: the cue ball (%+.3f,%+.3f) overlaps slot %d (%s) and no free place was found near it", cue.x, cue.y, hitSlot,
             nb::take::stateName(v.ball[hitSlot].state));
        return;
    }
    float wx, wy;
    toWorld(s, to.x, to.y, wx, wy);
    bool ok = nativeSetBall(g_sim.id, 0, wx, wy);
    logf("rules: nudge: the cue ball (%+.3f,%+.3f) overlaps slot %d (%s, %.3f m apart): moved to (%+.3f,%+.3f): %s", cue.x, cue.y, hitSlot,
         nb::take::stateName(v.ball[hitSlot].state), std::hypot(others[k].x - cue.x, others[k].y - cue.y), to.x, to.y, ok ? "call made" : "call FAILED");
}

void rulesTick(const Snap& s, ShotEvent ev, ULONGLONG now) {
    bool nineGame = g_rulesWanted && g_nine && !g_rl.off && (g_phase == kPre || g_phase == kPlay9);
    trap::g_rulesNine = nineGame ? 1 : 0;
    if (!g_rulesWanted) return;
    rulesDrainHits();
    if (!nineGame || !g_rl.seen) return;
    if (trap::rulesCode(g_rl.code) >= 0) {
        rulesStandDown("the pool program's code no longer matches", nullptr);
        return;
    }
    nb::take::View v;
    if (!rulesView(v)) return;
    // the base: groups open, bit 18, ball 8 down and not "on the 8", 10-15 off the table
    nb::take::Write w[nb::take::kMaxBaseWrites];
    int n = nb::take::planBase(v, w, nb::take::kMaxBaseWrites);
    for (int i = 0; i < n; i++) rulesWrite(w[i], "keeping the base");
    if (n && !rulesView(v)) return;
    if (ev == kStarted) {
        if (g_rl.armed && !g_rl.restDone)
            logf("rules: shot %d: the next hit came before the script had ruled the last shot (window %s)", g_shots, g_rl.restOpen ? "open" : "not open");
        g_rl.shooterSide = v.shooterSide();
        g_rl.shooterIndex = v.index[g_rl.shooterSide];
        g_rl.winnerBefore = v.winner;
        g_rl.ourOver = false;
        g_rl.armed = true;
        g_rl.breakShot = g_shots == 1;
        g_rl.shooterAtHit = v.shooter;
        g_rl.turnTimerMotion = v.turnTimer;
        g_rl.sawMotion = (v.flags & nb::take::kInMotion) != 0;
        g_rl.hitMs = now;
        g_rl.restAt = 0;
        g_rl.restOpen = g_rl.restDone = false;
        g_rl.consumed = 0;
        g_rl.consumeSeen = false;
        g_rl.lastBits = v.flags & (nb::take::kFoul | nb::take::kLegalPot);
        g_rl.bitsAtConsume = 0;
        g_rl.lastRestValid = false;
        g_rl.lastSpeed = -1.0f;
        g_rl.nearRestSeen = false;
        g_rl.aiStopSeen = g_rl.heldLogged = g_rl.winWaitLogged = false;
        g_rl.factOff = g_rl.factPocket = 0;
        g_rl.aiBihLogged = g_rl.winMissLogged = false;
        g_rl.cueRefValid = false;
        bool asRuled = g_rl.expectSide < 0 || g_rl.expectSide == g_rl.shooterSide;
        logf("rules: shot %d%s is %s to the pool script (player index %u; the plugin's cue reading says %s)%s%s", g_shots, g_rl.breakShot ? " (the break)" : "",
             sideName(g_rl.shooterSide), g_rl.shooterIndex, g_byPlayer ? "yours" : "the opponent's",
             g_rl.expectSide < 0 ? "" : asRuled ? ": as the last ruling wanted" : ": NOT as the last ruling wanted, it wanted ",
             g_rl.expectSide < 0 || asRuled ? "" : sideName(g_rl.expectSide));
        g_rl.expectSide = -1;
    }
    bool motion = (v.flags & nb::take::kInMotion) != 0;
    if (!motion && ev != kStarted) rulesCueGuard(s, v, now);
    if (!g_rl.armed || g_rl.restDone || g_rl.shooterSide < 0) return;
    if (motion && !g_rl.restOpen) {
        g_rl.sawMotion = true;
        g_rl.turnTimerMotion = v.turnTimer;
    }
    nb::ShotFacts f;
    if (!readFacts(f, false)) return;
    rulesFacts(s, f, now);
    if (motion && !g_rl.restOpen) {
        // The shot is in motion as far as the script knows: the verdict of the shot so far.
        nb::Ruling r = nb::rule(g_roles, tableState(g_before), motionTableOf(s, f), f, g_rl.breakShot);
        bool movedMuch = false;
        float speed = scriptSpeed(s, v, movedMuch);
        ULONGLONG since = now - g_rl.hitMs;
        // 1.7.1: latched for the shot, so a provisional foul is not withdrawn by one reading that moved (shot 7 of 1.7.0:
        // set +5687, cleared +5812, set again +5890)
        bool nearRestNow = speed < 0.10f && !movedMuch && since > 300;
        if (nearRestNow && !g_rl.nearRestSeen) {
            g_rl.nearRestSeen = true;
            logf("rules: shot %d: the balls are about to stop (+%llu ms, largest speed %.4f): fouls that wait for the rest are written now (%s)", g_shots,
                 static_cast<unsigned long long>(since), speed, r.provisionalFoul() ? "there is one" : "none");
        }
        bool nearRest = g_rl.nearRestSeen;
        bool aiShot = g_rl.shooterSide == 1;
        if (aiShot && !g_rl.aiStopSeen && speed < nb::kAiStopSpeed && !movedMuch && since > 300) {
            g_rl.aiStopSeen = true;
            logf("rules: shot %d: the computer's shot is about to end (+%llu ms, largest speed %.4f): its foul may be written now (%s)", g_shots,
                 static_cast<unsigned long long>(since), speed, r.foul ? "there is one" : "none");
        }
        bool aiShort = aiShot && nb::aiShortShot(static_cast<float>(since), speed);
        bool aiEnding = g_rl.aiStopSeen || aiShort;
        g_rl.lastSpeed = speed;
        nb::MotionBits mb = nb::motionBits(r, nearRest, aiShot, aiEnding);
        if (mb.held && !g_rl.heldLogged) {
            g_rl.heldLogged = true;
            logf("rules: ai-hold: shot %d (+%llu ms, largest speed %.4f): the computer's foul (%s%s%s%s) is held until its shot is about to end (19382B "
                 "hands you the ball when bit 5 is set more than 3.5 s into its shot)",
                 g_shots, static_cast<unsigned long long>(since), speed, r.scratch ? "scratch " : "", r.wrongBall ? "wrong ball " : "",
                 r.jumpedBall ? "jumped ball " : "", r.provisionalFoul() ? "no hit / no cushion" : "");
        }
        // The end first when a foul undoes the win (1.7.1): game over back to 0 before the winner and before bit 5, so the
        // script never sees bit 5 with game over still 1 (19AB16 would give the game to the other player).
        nb::take::EndWrite e = nb::take::planEnd(r, g_rl.ourOver, v.over, v.winner, g_rl.shooterIndex, g_rl.winnerBefore);
        if (e.write && e.over == 0) {
            char when[96];
            sprintf_s(when, "shot %d so far: a foul after the 9 went down: the game goes on", g_shots);
            bool ok = rulesWrite(nb::take::Write{v.game + nb::take::kGameOver, 1, v.over, 0, "game over = 0"}, when);
            if (ok) {
                v.over = 0;
                g_rl.ourOver = false;
                ok = rulesWrite(nb::take::Write{v.game + nb::take::kGameWinner, 4, static_cast<uint32_t>(v.winner), static_cast<uint32_t>(e.winner),
                                                "winner back as it was"},
                                when);
                if (ok) v.winner = e.winner;
            }
            if (!ok) return;  // bit 5 waits until game over is back to 0
        }
        uint32_t want = nb::take::motionFlags(v.flags, r, nearRest, aiShot, aiEnding);
        if (want != v.flags) {
            char when[140];
            bool withdraw = (v.flags & nb::take::kFoul) && !(want & nb::take::kFoul);
            sprintf_s(when, "shot %d so far (+%llu ms): %s", g_shots, static_cast<unsigned long long>(since),
                      mb.foul ? "foul" : mb.held ? "a foul held (the computer's shot)" : (mb.keep || r.win) ? "a ball down, legal so far" : "nothing to keep the table");
            if (withdraw)
                logf("rules: shot %d: bit 5 withdrawn (+%llu ms): the ruling so far changed to %s%s", g_shots, static_cast<unsigned long long>(since),
                     nb::take::verdictName(r), mb.held ? " (a foul held for the computer's shot)" : "");
            if (rulesWrite(nb::take::Write{v.game + nb::take::kGameFlags, 4, v.flags, want, "game flags: bit 5 foul / bit 6 keep the table"}, when))
                v.flags = want;
        }
        g_rl.lastBits = v.flags & (nb::take::kFoul | nb::take::kLegalPot);
        if (g_rl.shooterSide == 1 && !g_rl.aiBihLogged && since > 3500 && (v.flags & nb::take::kFoul)) {
            g_rl.aiBihLogged = true;
            logf("rules: ai-bih: bit 5 is set %llu ms into the computer's shot while the balls still move (19382B hands you the ball now; largest "
                 "speed %.4f); 9-ball so far: %s%s%s%s",
                 static_cast<unsigned long long>(since), speed, r.scratch ? "scratch " : "", r.wrongBall ? "wrong ball " : "",
                 r.jumpedBall ? "jumped ball " : "", r.provisionalFoul() ? "(a foul that waits for the rest)" : "");
        }
        if (!e.write || e.over != 1) return;
        // The win: only once the cue ball can no longer follow the 9 into a pocket (1.7.1).
        bool settled = nb::cueSettled(nb::XY{s.b[0].x, s.b[0].y}, nb::XY{s.b[0].vx, s.b[0].vy}, s.b[0].on);
        if (!settled) {
            if (!g_rl.winWaitLogged) {
                g_rl.winWaitLogged = true;
                logf("rules: shot %d so far (+%llu ms): the 9 is down on a legal shot; the win waits until the cue ball (%+.3f,%+.3f), speed %.3f, "
                     "can no longer reach a pocket",
                     g_shots, static_cast<unsigned long long>(since), s.b[0].x, s.b[0].y, std::hypot(s.b[0].vx, s.b[0].vy));
            }
            return;
        }
        char when[96];
        sprintf_s(when, "shot %d so far: the 9 is down on a legal shot", g_shots);
        bool ok = rulesWrite(nb::take::Write{v.game + nb::take::kGameWinner, 4, static_cast<uint32_t>(v.winner), static_cast<uint32_t>(e.winner),
                                             "winner = the shooter's player index"},
                             when);
        if (ok) ok = rulesWrite(nb::take::Write{v.game + nb::take::kGameOver, 1, v.over, e.over, "game over = 1"}, when);
        if (ok) g_rl.ourOver = true;
        return;
    }
    if (motion) return;  // bit 27 set again after the rest (not expected): wait
    if (!g_rl.sawMotion && now - g_rl.hitMs < 1500) return;  // the script has not taken up the shot yet
    // After the rest: the final ruling, again each tick until the script has taken it (1.7.0).
    if (!g_rl.restOpen) {
        g_rl.restOpen = true;
        g_rl.restAt = now;
        const int nineSlot = g_roles.slotOf(9), eightSlot = g_roles.slotOf(8);
        const Ball& b8 = s.b[eightSlot];
        logf("rules: shot %d: the script stopped the shot (bit 27 clear) +%llu ms after the hit; largest speed at the last reading in motion %.4f; "
             "the plugin's own reading %s; 9 down %d, cue pocket event %d, game over %u, bit 5 %d, bit 6 %d; slot 8 %s at (%+.3f,%+.3f) speed %.4f",
             g_shots, static_cast<unsigned long long>(now - g_rl.hitMs), g_rl.lastSpeed, g_inShot ? "still waits for the balls (rest_ms)" : "is at rest",
             nb::wentDown(nineSlot, tableState(g_before), tableState(s), f), f.pocketEv[0], v.over, (v.flags & nb::take::kFoul) != 0,
             (v.flags & nb::take::kLegalPot) != 0, b8.on ? "on" : "off", b8.x, b8.y, std::hypot(b8.vx, b8.vy));
        rulesLogBalls("at the rest", v);
    }
    nb::TableState after = g_inShot ? motionTableOf(s, f) : tableState(s);
    nb::Ruling r = nb::rule(g_roles, tableState(g_before), after, f, g_rl.breakShot);
    uint32_t want = nb::take::verdictFlags(v.flags, r);
    int c = nb::take::restConsumed(v, g_rl.shooterAtHit, g_rl.turnTimerMotion, now - g_rl.restAt);
    rulesRestLine(v, want, now, c);
    if (c != nb::take::kNotYet) {
        g_rl.restDone = true;
        g_rl.consumed = c;
        g_rl.consumeSeen = now > g_rl.restAt;
        g_rl.bitsAtConsume = g_rl.lastBits;
        logf("rules: rest: closed after %llu ms: %s; the bits the script had: foul %d, keep %d; 9-ball now: %s%s",
             static_cast<unsigned long long>(now - g_rl.restAt), nb::take::consumedName(c), (g_rl.bitsAtConsume & nb::take::kFoul) != 0,
             (g_rl.bitsAtConsume & nb::take::kLegalPot) != 0, nb::take::verdictName(r),
             g_rl.consumeSeen ? "" : " (the script ruled before the first tick after the rest: the bits written while in motion counted)");
        return;
    }
    if (r.valid && r.win && v.over != 1 && !g_rl.winMissLogged) {
        g_rl.winMissLogged = true;
        logf("rules: rest: the 9 is down on a legal shot but game over is not set at the rest: the script rules a normal turn (no write now: the "
             "script ends a game only while the shot is in motion)");
    }
    if (want != v.flags) {
        char when[96];
        sprintf_s(when, "shot %d after the rest (+%llu ms): %s", g_shots, static_cast<unsigned long long>(now - g_rl.restAt), nb::take::verdictName(r));
        if (rulesWrite(nb::take::Write{v.game + nb::take::kGameFlags, 4, v.flags, want, "game flags: bit 5 foul / bit 6 keep the table (final)"}, when))
            v.flags = want;
    }
    g_rl.lastBits = v.flags & (nb::take::kFoul | nb::take::kLegalPot);
}

// The plugin's ruling of a shot that ended (after rest_ms): what the script should do next.
void rulesShotEnded(const nb::Ruling& r) {
    if (!rulesActive() || !r.valid || g_rl.shooterSide < 0) return;
    nb::take::View v;
    if (!rulesView(v)) return;
    g_rl.expectEnd = r.win;
    g_rl.expectSide = r.win ? -1 : (r.foul || !r.keepsTurn) ? 1 - g_rl.shooterSide : g_rl.shooterSide;
    uint32_t want = nb::take::verdictFlags(0, r) & (nb::take::kFoul | nb::take::kLegalPot);
    bool late = g_rl.restDone && (g_rl.consumed == nb::take::kByShooter || g_rl.consumed == nb::take::kByTimer) && !r.win &&
                want != g_rl.bitsAtConsume;
    logf("rules: shot %d over: ruled %s; the pool script now has: flags 0x%08X (foul %d, keep %d, groups out %d), game over %d, winner %d, "
         "shooter %s, groups %s/%s, ball 8 %s, ball 9 %s; the script took the ruling: %s; %d write(s) in this game so far%s",
         g_shots, nb::take::verdictName(r), v.flags, (v.flags & nb::take::kFoul) != 0, (v.flags & nb::take::kLegalPot) != 0,
         (v.flags & nb::take::kGroupsOut) != 0, v.over, v.winner, sideName(v.shooterSide()), nb::take::groupName(v.group[0]),
         nb::take::groupName(v.group[1]), nb::take::stateName(v.ball[8].state), nb::take::stateName(v.ball[9].state),
         g_rl.restDone ? nb::take::consumedName(g_rl.consumed) : "NOT YET (window still open)", g_rl.writes,
         r.win ? (v.over == 1 ? "; the game should end now with that winner (look for STAT_POOL_GAME_ENDED)"
                              : "; game over is NOT set: the takeover missed the end")
               : "");
    if (late) {
        logf("rules: LATE: the 9-ball ruling of shot %d changed after the pool script had ruled it: the script had foul %d / keep %d, 9-ball says "
             "foul %d / keep %d (%s); the turn stays as the script gave it",
             g_shots, (g_rl.bitsAtConsume & nb::take::kFoul) != 0, (g_rl.bitsAtConsume & nb::take::kLegalPot) != 0, (want & nb::take::kFoul) != 0,
             (want & nb::take::kLegalPot) != 0, nb::take::verdictName(r));
        hint("9-BALL", "A ball dropped after the game had already passed the turn: the turn stays as the game gave it.", 4.0f);
    }
}

// The 9 put back on the table by the plugin: its entry "on the table" again (1.7.0).
void rulesRespot(int slot) {
    if (!rulesActive()) return;
    nb::take::View v;
    if (!rulesView(v)) return;
    nb::take::Write w;
    if (!nb::take::planRespot(v, slot, w)) {
        logf("rules: respot: slot %d is already 'on the table' in the script's ball table", slot);
        return;
    }
    rulesWrite(w, "the 9 re-spotted");
}


// 1.7.1: the ball 8 group this session set "solids" back to "on the 8" (the next game may be 8-ball; the script does not
// reset groups between games). Compare-and-swap from solids; if it fails the next 8-ball game's hit tries again.
void rulesRestore8(const char* when) {
    uint64_t a = trap::g_rules8Group;
    if (!a) return;
    uint32_t found = 0;
    bool ok = trap::rulesPut(a, 4, static_cast<uint32_t>(nb::take::kSolids), static_cast<uint32_t>(nb::take::kOnThe8), &found);
    logf("rules: %s: write ball 8 group solids -> on the 8 (8-ball again): [0x%llX] %08X -> %08X: %s (the cell held %08X)%s", when,
         static_cast<unsigned long long>(a), static_cast<uint32_t>(nb::take::kSolids), static_cast<uint32_t>(nb::take::kOnThe8),
         ok ? "done" : "NOT done", found, ok || found == static_cast<uint32_t>(nb::take::kOnThe8) ? "" : "; tried again at the next 8-ball hit");
    if (ok || found == static_cast<uint32_t>(nb::take::kOnThe8)) trap::g_rules8Group = 0;
}

void nineBallRuling(const nb::ShotFacts& f, const Snap& s) {
    nb::Ruling r = nb::rule(g_roles, tableState(g_before), tableState(s), f, g_shots == 1);
    rulesShotEnded(r);
    // 1.7.1: the 9 dropped after the pool script had ruled (no game over was written): spot it, the turn stays as the
    // script gave it.
    bool late9 = false;
    if (r.valid && r.win && rulesActive()) {
        nb::take::View v;
        if (rulesView(v) && nb::lateNine(r, g_rl.restDone || g_rl.restOpen, v.over == 1)) {
            late9 = true;
            r.win = false;
            r.respotNine = true;
            nb::TableState next = tableState(s);
            next.on[g_roles.slotOf(9)] = true;
            r.nextLowest = nb::lowestOn(g_roles, next);
            logf("rules: LATE 9: the 9 went down after the pool script had ruled shot %d (game over %u, the script took the ruling: %s): it is "
                 "spotted again and the turn stays as the script gave it",
                 g_shots, v.over, g_rl.restDone ? nb::take::consumedName(g_rl.consumed) : "not yet");
        }
    }
    if (!r.valid) {
        logf("ruling: no 9-ball ball was on the table before shot %d: nothing to rule", g_shots);
        return;
    }
    g_ruled++;
    char down[64] = "";
    int n = 0;
    for (int i = 0; i < r.nPocketed; i++) n += sprintf_s(down + n, sizeof(down) - n, "%s%d", i ? ", " : "", r.pocketed[i]);
    char why[160] = "";
    n = 0;
    if (r.scratch) n += sprintf_s(why + n, sizeof(why) - n, "cue ball down, ");
    if (r.noHit) n += sprintf_s(why + n, sizeof(why) - n, "no ball hit, ");
    if (r.wrongBall) {
        if (r.firstRole) n += sprintf_s(why + n, sizeof(why) - n, "hit the %d first (the %d was on), ", r.firstRole, r.lowest);
        else n += sprintf_s(why + n, sizeof(why) - n, "hit a ball that is not in the game, ");
    }
    if (r.noRail) n += sprintf_s(why + n, sizeof(why) - n, "no cushion after the hit, ");
    if (r.jumpedBall) n += sprintf_s(why + n, sizeof(why) - n, "a ball off the table, ");
    if (r.badBreak) n += sprintf_s(why + n, sizeof(why) - n, "bad break (%d balls to a cushion), ", r.breakRails);
    if (n >= 2) why[n - 2] = '\0';
    char off[64] = "";
    n = 0;
    for (int i = 0; i < r.nJumped; i++) n += sprintf_s(off + n, sizeof(off) - n, "%s%d", i ? ", " : "", r.jumped[i]);
    logf("ruling %d (shot %d%s, %s): %s | on: %d | first hit: %d | down: %s | off the table: %s | scratch %d, no hit %d, wrong ball %d, no cushion %d, "
         "jumped %d, bad break %d (%d to a cushion) | 9 down %d, 9 off %d | next on: %d",
         g_ruled, g_shots, r.isBreak ? ", the break" : "", g_byPlayer ? "yours" : "the opponent's",
         r.win ? "WIN" : r.foul ? "FOUL" : r.keepsTurn ? "LEGAL, keeps the table" : "LEGAL, turn passes", r.lowest, r.firstRole,
         r.nPocketed ? down : "none", r.nJumped ? off : "none", r.scratch, r.noHit, r.wrongBall, r.noRail, r.jumpedBall, r.badBreak, r.breakRails,
         r.nineDown, r.nineJumped, r.nextLowest);

    g_keep = CueKeep{};
    if (g_enforce && !g_keepOff && !late9 && nb::keepCueAfter(r, s.b[0].on)) {
        g_keep.armed = true;
        g_keep.rest = nb::XY{s.b[0].x, s.b[0].y};
        logf("enforce: legal shot: the cue ball is to stay at (%+.3f,%+.3f) if the game moves it", g_keep.rest.x, g_keep.rest.y);
    }
    probeAt("ruling", s);
    {
        char d[200];
        sprintf_s(d, "%s by %s; next on %d; %s", r.win ? "WIN" : r.foul ? "FOUL" : r.keepsTurn ? "LEGAL keeps" : "LEGAL passes",
                  g_byPlayer ? "you" : "the opponent", r.nextLowest, facts(s));
        trap::watchEvent("ruling", d);
    }
    char body[300];
    if (r.win) {
        g_phase = kOver9;
        hint("9-BALL", g_byPlayer ? "The 9 is down on a legal shot: you win the rack." : "The 9 is down on a legal shot: the opponent wins the rack.", 6.0f);
        logf("game: 9-ball rack won by %s at shot %d; %s; Pool+ only watches from here and logs what the game does next",
             g_byPlayer ? "you" : "the opponent", g_shots,
             rulesActive() ? "the rules takeover told the pool script (winner and game over, see the rules: lines)"
                           : "the game's own script does not know (rules takeover off): it plays on by 8-ball rules");
        return;
    }
    if (r.respotNine) {
        nb::XY others[nb::kBalls];
        int m = 0;
        int nine = g_roles.slotOf(9);
        for (int i = 0; i < nb::kBalls; i++)
            if (i != nine && s.b[i].on) others[m++] = nb::XY{s.b[i].x, s.b[i].y};
        nb::XY spot;
        if (nb::findSpot(others, m, spot)) {
            float wx, wy;
            toWorld(s, spot.x, spot.y, wx, wy);
            bool ok = nativeSetBall(g_sim.id, nine, wx, wy);
            logf("respot: the 9 (slot %d) back at table (%+.4f,%+.4f): %s", nine, spot.x, spot.y, ok ? "call made" : "call FAILED");
            if (ok) rulesRespot(nine);  // 1.7.0: the script sees it again (placing the cue ball, resting the balls)
        } else {
            logf("respot: no free place on the long string for the 9: it stays down");
        }
    }
    const char* who = g_byPlayer ? "You" : "Opponent";
    if (late9)
        sprintf_s(body, "The 9 dropped after the game had ruled the shot: it is re-spotted, the turn stays as the game gave it. On: %d.", r.nextLowest);
    else if (r.foul)
        sprintf_s(body, "%s: foul, %s. %s ball in hand.%s On: %d.", who, why, g_byPlayer ? "Opponent has" : "You have",
                  r.respotNine ? " 9 re-spotted." : "", r.nextLowest);
    else if (r.keepsTurn) sprintf_s(body, "%s: legal, %s down, shoots again. On: %d.", who, down, r.nextLowest);
    else sprintf_s(body, "%s: legal, nothing down, turn passes. On: %d.", who, r.nextLowest);
    hint("9-BALL", body, 4.0f);
    if (!late9 && r.foul && !r.win && !g_byPlayer) bihArm("9-ball: the opponent's foul");  // vodkafix
}

void shotEnded(const Snap& s, ULONGLONG now) {
    if (!g_shotMoved) {
        logf("shot %d: the frame counter restarted but no ball moved in 3 s: not a shot", g_shots);
        g_shots--;
        return;
    }
    bool watchOnly = g_phase != kPlay9;
    if (!watchOnly || g_log8) {
        nb::ShotFacts f;
        if (!readFacts(f)) {
            logf("shot %d: the game's record of the shot could not be read", g_shots);
            if (!watchOnly) standDown("the shot record could not be read");
        } else {
            describeShot(f, s, now);
            if (!watchOnly) nineBallRuling(f, s);
        }
    }
    research::event("shot_end", facts(s));
    trap::watchEvent("shot_end", facts(s));
}

// ---- each script tick ------------------------------------------------------------------------------
void follow(const SimRef& sim, const Snap& s, bool fresh, ULONGLONG now);

// Before the break: the choice, and keeping the chosen rack in place.
void preTick(const Snap& s, ULONGLONG now) {
    if (g_inShot) {
        if (!g_shotMoved) return;
        // The break is on its way: the choice is over.
        g_phase = g_nine ? kPlay9 : kWatch8;
        logf("game: the break has been taken: this game is %d-ball", g_nine ? 9 : 8);
        stopChoosing("the break");
        g_verify = false;
        return;
    }
    if (g_verify) {
        verifyRack(s);
        return;
    }
    // The game placed the balls again (it does while it sets a game up).
    if (g_nine) {
        if (planMismatches(s, false) > 0) {
            if (g_reracks < 3) {
                g_reracks++;
                logf("rack: the game moved the balls before the break (time %d): setting the 9-ball rack again", g_reracks);
                logBalls("as the game put them", s);
                if (applyPlan(s, false)) g_verify = true;
            } else {
                g_nine = false;
                standDown("the game keeps moving the balls back");
            }
            return;
        }
    } else if (!sameObjectBalls(s, g_baseline) && allOn(s)) {
        logf("game: the game placed the balls again before any shot; taking that as its layout");
        logBalls("placed again", s);
        g_baseline = s;
    }
    if (g_pending9) {
        if (now < g_pendingNext) return;
        g_pendingNext = now + 500;
        if (rackNine(s, now)) {
            g_pending9 = false;
        } else if (g_phase == kPre && now >= g_pendingUntil) {
            g_pending9 = false;
            logf("rack: the table was not ready for 15 s: 8-ball");
            hint("POOL", "8-ball (the 9-ball rack could not be set)", 3.0f);
        }
        return;
    }
    if (!g_mayChoose) return;
    bool k8 = keyHeld(g_key8), k9 = keyHeld(g_key9);
    bool p8 = k8 && !g_wasKey8, p9 = k9 && !g_wasKey9;
    g_wasKey8 = k8;
    g_wasKey9 = k9;
    int want = 0;
    const char* how = "key";
    if (p8) want = 8;
    if (p9) want = 9;
    if (g_menuOpen) {
        if (want) menuClose("a key chose");
        else if ((want = menuTick(now)) != 0) how = "menu";
    } else if (g_dpadOn) {
        Pad p = readPad();
        bool pl = p.left && !g_wasLeft, pr = p.right && !g_wasRight;
        g_wasLeft = p.left;
        g_wasRight = p.right;
        if (!want && pl != pr) {
            want = pr ? 9 : 8;
            how = pr ? "D-pad right" : "D-pad left";
        }
    }
    if (want) wantGame(want, how, s, now);
}

// Following a simulation from now on.
void follow(const SimRef& sim, const Snap& s, bool fresh, ULONGLONG now) {
    g_sim = sim;
    g_baseline = s;
    g_shots = 0;
    g_sawShot = false;
    g_leftRack = false;
    g_ruled = 0;
    g_keepFails = 0;
    g_keepOff = false;
    g_aiOff = false;
    g_aiTaken = g_aiLeft = g_aiFails = 0;
    g_aiCheck = false;
    g_icReplaced = false;
    icWithdraw();
    rulesReset();
    eightReset();  // vodkafix: a new game: no group, no ball in hand, the break still to come
    bihReset();
    g_boardShooter9 = -1;
    trap::g_open8State = 0;
    g_cueSeen = true;
    g_byPlayer = true;
    g_youShots = g_oppShots = 0;
    g_reracks = 0;
    g_reparks = 0;
    g_verify = false;
    g_readFails = 0;
    g_nine = false;
    g_pending9 = false;
    g_mayChoose = false;
    g_dpadOn = false;
    resetShotTracking();
    g_roles.swap89 = g_swap89;
    if (!fresh) {
        g_phase = kWatch8;
        logf("game: sim %d is already under way (not in the opening rack): left as it is, 8-ball", sim.id);
        return;
    }
    g_phase = kPre;
    if (g_mode == kAlways8) {
        g_phase = kWatch8;
        logf("choice: 8-ball (mode = 8 in PoolPlus.ini)");
    } else if (g_mode == kAlways9) {
        logf("choice: 9-ball (mode = 9 in PoolPlus.ini)");
        g_pending9 = true;
        g_pendingUntil = now + 15000;
    } else {
        g_mayChoose = true;
        g_wasKey8 = keyHeld(g_key8);
        g_wasKey9 = keyHeld(g_key9);
        if (g_picker == kPickMenu && menuOpen(now)) return;
        g_dpadOn = true;
        g_nextOpen = 0;
        Pad p = readPad();
        g_wasLeft = p.left;
        g_wasRight = p.right;
        logf("choice: 8-ball unless D-pad right (or the 9 key) before the break");
        hint("8-BALL", "D-pad right: 9-ball.", 2.5f);
    }
}

void leave(const char* why, const Snap* last) {
    logf("game: sim %d left (%s); it was in '%s' with %d shot(s) seen (%d yours, %d the opponent's), %d ruled; ai_nine took %d opponent "
         "shot(s) over and left %d alone",
         g_sim.id, why, kPhaseNames[g_phase], g_shots, g_youShots, g_oppShots, g_ruled, g_aiTaken, g_aiLeft);
    if (g_restValid) logBalls("at the last reading", g_rest);
    research::gameEnded(last ? facts(*last) : g_restValid ? facts(g_rest) : "no last reading");
    icWithdraw();
    g_icReplaced = false;
    if (g_rulesWanted && (g_rl.seen || g_rl.off))
        logf("rules: game left: %d write(s), %d not done, %d hit record(s)%s", g_rl.writes, g_rl.failed, g_rl.hits, g_rl.off ? "; stood down" : "");
    rulesRestore8("the game was left");
    rulesReset();
    trap::gameLeft();
    eightReset();  // vodkafix
    bihReset();
    trap::g_open8State = 0;
    poolplus::board::clear();
    g_boardShooter9 = -1;
    walkReset();
    g_ghForce = -1;  // vodkafix.6
    g_ghDumped = false;
    placeReset();  // vodkafix.7
    caveSet(false);  // vodkafix.8
    watchStop("the game ended");
    stopChoosing("the game ended");
    g_phase = kIdle;
    g_sim = SimRef{};
    g_nine = false;
    resetShotTracking();
}

// The game racked again on the same simulation (a rematch): start over with the choice.
bool newRack(const Snap& s, ULONGLONG now) {
    if (!g_sawShot || !g_leftRack || g_inShot || !isDefaultRack(s)) return false;
    logf("game: sim %d is back in the opening 8-ball rack after %d shot(s): a new game", g_sim.id, g_shots);
    research::event("new_rack", facts(s));
    stopChoosing("a new rack");
    follow(g_sim, s, true, now);
    return true;
}

// After a legal shot, put the cue ball back where it stopped if the game moved it (its 8-ball script
// gives ball in hand by its own rules). Slot 0 is set with the game's own MISC::_SET_POOL_BALL_POSITION;
// the next reading must show it there, or the plugin stands down for the rest of the game.
void enforceCue(const Snap& s, ULONGLONG now) {
    if (!g_enforce || g_keepOff || !g_keep.armed || g_inShot) return;
    const Ball& c = s.b[0];
    if (g_keep.pending) {
        if (now - g_keep.at < 40) return;
        g_keep.pending = false;
        if (nb::cueBack(g_keep.rest, c.on, c.x, c.y)) {
            g_keepFails = 0;
            logf("enforce: the cue ball is back at (%+.3f,%+.3f)", c.x, c.y);
            probeAt("cue_restored", s);
            return;
        }
        logf("enforce: the cue ball did not stay: it is at (%+.3f,%+.3f) %s", c.x, c.y, c.on ? "on" : "off");
        if (++g_keepFails >= 2) {
            g_keepOff = true;
            logf("enforce: the game does not take the cue ball back: off for the rest of this game");
            return;
        }
    }
    if (!nb::cueMoved(g_keep.rest, c.on, c.x, c.y)) return;
    if (g_keep.tries >= 3) return;
    nb::XY others[nb::kBalls];
    int m = 0;
    for (int i = 1; i < nb::kBalls; i++)
        if (s.b[i].on) others[m++] = nb::XY{s.b[i].x, s.b[i].y};
    if (!nb::cueSpotFree(others, m, g_keep.rest)) {
        logf("enforce: a ball stands where the cue ball stopped: left to the game");
        g_keep.armed = false;
        return;
    }
    g_keep.tries++;
    float wx, wy;
    toWorld(s, g_keep.rest.x, g_keep.rest.y, wx, wy);
    logf("enforce: the game moved the cue ball to (%+.3f,%+.3f) %s after a legal shot: putting it back at (%+.3f,%+.3f) (try %d)", c.x, c.y,
         c.on ? "on" : "off", g_keep.rest.x, g_keep.rest.y, g_keep.tries);
    probeAt("cue_moved", s);
    if (nativeSetBall(g_sim.id, 0, wx, wy)) {
        g_keep.pending = true;
        g_keep.at = now;
    } else {
        logf("enforce: the call failed: off for the rest of this game");
        g_keepOff = true;
    }
}

// ---- the computer opponent's 9-ball shot (ai_nine = 1) --------------------------------------------------
// The game's pool script picks the computer's shot by 8-ball rules and plays it with
// MISC::_HIT_POOL_CUE_BALL(sim, heading, power, strike offset, ped). Its handler only stores the heading
// (+0xBD0A4) and power (+0xBD0A0), sets the hit pending, clears the shot records and restarts the frame
// counter; the next simulation step sends the cue ball. The plugin sees the hit one tick later (frame 1 or
// 2), before the cue ball has reached any ball. If the computer is not aiming at the lowest ball, the
// plugin puts the cue ball back where it stood (MISC::_SET_POOL_BALL_POSITION, which also stops it) and
// plays its own shot at the lowest ball through the same MISC::_HIT_POOL_CUE_BALL: a ghost-ball aim at the
// best open pocket, else a full hit on the ball. No memory is written. The next reading must show the
// game's heading and power at ours; twice not, and it stops for the game.

bool nativeHit(int sim, float heading, float power) {
    vise::NativeCall nc;  // MISC::_HIT_POOL_CUE_BALL(sim, heading, power, strike offset x/y in one cell, ped)
    nc.push_i32(sim);
    nc.push_f32(heading);
    nc.push_f32(power);
    nc.push_u64(vise::game::detail::pack_f32_pair(0.0f, 0.0f));
    nc.push_handle(NativeHandle{});  // no ped: the handler then passes 0 for its ped flag
    trap::ownCallBegin();            // the intercept leaves the plugin's own call alone
    bool ok = g_inv.call_raw(N::MISC::_HIT_POOL_CUE_BALL, nc);
    trap::ownCallEnd();
    return ok;
}

// ---- ai_intercept (1.5.0): the computer's shot replaced inside the game's own call -----------------------
// While the balls are at rest and it is not the player's turn (no cue of theirs since the last shot), the
// plugin works out its shot at the lowest ball for the table as it stands and hands it to the trap (a
// plan). When the pool script then calls MISC::_HIT_POOL_CUE_BALL, the trap's handler checks the call
// (src\trap.hpp intercept) and, if the computer's own line does not reach the lowest ball first, writes the
// plan's heading and power into the call's arguments before the native reads them. No ball has moved.
// The plan is withdrawn as soon as the player's cue is active, a shot starts or the game is left.

// 1.8.0: the planned shot as a player of [ai] difficulty plays it (src\skill.hpp), logged. The seed is the
// session's (logged at load; [ai] seed) mixed with the shot number and the table, so a game can be replayed.
uint32_t g_skillPlans;
nb::ShotChoice skilled(const nb::XY* balls, const bool* on, int target, int lowest, const nb::ShotChoice& planned) {
    if (g_difficulty >= 100) return planned;
    uint64_t seed = g_skillSeed ^ (static_cast<uint64_t>(g_shots) * 0x9E3779B97F4A7C15ull) ^ (static_cast<uint64_t>(++g_skillPlans) << 40);
    for (int i = 0; i < nb::kBalls; i++) {
        uint32_t bx, by;
        memcpy(&bx, &balls[i].x, 4);
        memcpy(&by, &balls[i].y, 4);
        seed = (seed ^ bx) * 0x100000001B3ull ^ by;
    }
    nb::SkillOut o = nb::applySkill(balls, on, target, planned, g_difficulty, seed);
    logf("ai: skill %d: planned %s heading %.2f power %.2f -> played %s heading %.2f (%+.2f deg, sigma %.2f, %d draw(s)) power %.2f (x%.2f)%s; "
         "by the model: first %d, %s%s%s",
         g_difficulty, nb::shotKindName(planned.kind), planned.heading, planned.power, o.safety ? "SAFE INSTEAD:" : nb::shotKindName(o.shot.kind),
         o.shot.heading, o.aimErr, o.sigma, o.draws, o.shot.power, o.powerScale, o.keptFoul ? ", a foul kept" : o.keptScratch ? ", a scratch kept" : "",
         o.first == target ? lowest : o.first, o.shot.kind == nb::kShotPot ? (o.potted ? "pots" : "MISSES the pot") : "no pot tried",
         o.legal ? ", legal" : ", a FOUL", o.cueIn ? ", cue ball in" : "");
    return o.shot;
}

nb::ShotTable shotTable(const Snap& s) {
    nb::ShotTable t;
    for (int i = 0; i < nb::kBalls; i++) {
        t.pos[i] = nb::XY{s.b[i].x, s.b[i].y};
        t.on[i] = s.b[i].on;
    }
    return t;
}

void icPlanTick8(const Snap& s);
// Each tick while following a 9-ball game: publish, keep or withdraw the plan.
void icPlanTick(const Snap& s) {
    if (g_phase == kWatch8) {  // vodkafix.7: the computer's 8-ball shots too
        icPlanTick8(s);
        return;
    }
    if (!g_aiNine || g_aiOff || !trap::icActive() || g_phase != kPlay9 || g_inShot || g_cueSeen || s.cue || !g_prevValid) {
        icWithdraw();
        return;
    }
    nb::ShotTable now = shotTable(s);
    if (!nb::sameTable(now, shotTable(g_prev), 0.0001f)) {  // still moving
        icWithdraw();
        return;
    }
    if (g_icPlan.valid && g_icPlan.sim == g_sim.id && nb::sameTable(now, g_icPlan.table, 0.0005f)) return;  // planned already
    int lowest = nb::lowestOn(g_roles, tableState(s));
    if (lowest == 0) {
        icWithdraw();
        return;
    }
    int target = g_roles.slotOf(lowest);
    nb::ShotChoice planned = nb::chooseShot(now.pos, now.on, target);
    if (planned.kind == nb::kShotNone) {
        icWithdraw();
        return;
    }
    nb::ShotChoice c = skilled(now.pos, now.on, target, lowest, planned);
    nb::InterceptPlan p;
    p.valid = true;
    p.sim = g_sim.id;
    p.target = target;
    p.lowest = lowest;
    p.table = now;
    p.heading = c.heading;
    p.power = c.power;
    p.kind = c.kind;
    // 1.8.0: below 100 every computer shot is the skill's, its own good line too; not the break (g_shots 0: the next
    // shot is the first), where the game's own hard break at the 1 stands as in 1.7.1
    p.always = g_difficulty < 100 && g_shots > 0;
    g_icPlan = p;
    g_aiPlan = c;
    trap::icPublish(p, g_sim.ptr);
    if (g_verbose)
        logf("ai: plan for the computer's next shot: %s at the %d, heading %.2f, power %.2f, margin %.1f; the cue ball by the model %s at "
             "(%+.2f,%+.2f)%s%s; %d pot(s) turned down for the cue ball (%s%d)",
             nb::shotKindName(c.kind), lowest, c.heading, c.power, c.margin, c.cueIn ? "IN a pocket" : "up", c.cueRest.x, c.cueRest.y,
             c.risky ? ", risky" : "", c.cueNear ? ", near a pocket" : "", c.rejected,
             p.always ? "played whatever the computer aims at: difficulty " : "used only if its own line misses the ", p.always ? g_difficulty : lowest);
}

// vodkafix.7: the computer's 8-ball shot. The game's own 8-ball opponent picks its shots and its skill is the game's;
// with ai_nine on, the plugin plans the computer's shot at the best ball of its group (or the 8 once its group is
// down; any ball but the 8 on an open table), plays it at [ai] difficulty and hands it to the same intercept. Not on
// the break, and not before the plugin has read the game's groups (the first hit).
void icPlanTick8(const Snap& s) {
    if (!g_aiNine || g_aiOff || !trap::icActive() || g_inShot || g_cueSeen || s.cue || !g_prevValid || g_shots < 1 || !g_eightSelf ||
        g_eightShooter != 1) {
        icWithdraw();
        return;
    }
    nb::ShotTable now = shotTable(s);
    if (!nb::sameTable(now, shotTable(g_prev), 0.0001f)) {
        icWithdraw();
        return;
    }
    if (g_icPlan.valid && g_icPlan.sim == g_sim.id && nb::sameTable(now, g_icPlan.table, 0.0005f)) return;
    // the computer's balls: the other group from yours
    int lo = 1, hi = 15;
    bool eightOnly = g_eightOppOn8;
    if (!eightOnly && g_eightYou == poolplus::board::kSolids) lo = 9;
    if (!eightOnly && g_eightYou == poolplus::board::kStripes) hi = 7;
    nb::ShotChoice best;
    float bestScore = -1e9f;
    for (int b = eightOnly ? 8 : lo; b <= (eightOnly ? 8 : hi); b++) {
        if ((!eightOnly && b == 8) || !now.on[b]) continue;
        nb::ShotChoice c = nb::chooseShot(now.pos, now.on, b);
        if (c.kind == nb::kShotNone) continue;
        float score = (c.kind == nb::kShotPot ? 100.0f : 0.0f) + c.margin - (c.cueIn ? 200.0f : 0.0f) - (c.risky ? 20.0f : 0.0f);
        if (score > bestScore) {
            bestScore = score;
            best = c;
            best.target = b;
        }
    }
    if (best.kind == nb::kShotNone) {
        icWithdraw();
        return;
    }
    int target = best.target;
    nb::ShotChoice c = skilled(now.pos, now.on, target, target, best);
    nb::InterceptPlan p;
    p.valid = true;
    p.sim = g_sim.id;
    p.target = target;
    p.lowest = target;
    p.table = now;
    p.heading = c.heading;
    p.power = c.power;
    p.kind = c.kind;
    p.always = true;  // in 8-ball every computer shot after the break is the plugin's, at [ai] difficulty
    g_icPlan = p;
    g_aiPlan = c;
    trap::icPublish(p, g_sim.ptr);
    logf("ai: 8-ball plan for the computer: %s at the %d (of %s), heading %.2f, power %.2f, margin %.1f, difficulty %d", nb::shotKindName(c.kind),
         target, eightOnly ? "the 8" : lo == 9 ? "stripes" : hi == 7 ? "solids" : "an open table", c.heading, c.power, c.margin, g_difficulty);
}

// The trap's decisions since the last tick, to the log.
void icDrainLog() {
    trap::IcRecord recs[trap::kIcRing];
    int n = trap::icDrain(recs, trap::kIcRing);
    for (int i = 0; i < n; i++) {
        const trap::IcRecord& r = recs[i];
        if (r.verdict == nb::kIcReplace) {
            g_icReplaced = true;
            g_icLast = r;
            logf("ai: the computer's MISC::_HIT_POOL_CUE_BALL (code+0x%llX): its line (heading %.2f, power %.2f, offset (%.3f,%.3f)) reaches slot %d "
                 "first, slot %d is on: replaced in the call by heading %.2f, power %.2f, offset 0 (before any ball moved)%s",
                 static_cast<unsigned long long>(r.ip - r.code), r.heading, r.power, r.off[0], r.off[1], r.theirs, r.target, r.newHeading, r.newPower,
                 r.theirs == r.target ? "; its line was at the right ball, the difficulty's shot is played" : "");
        } else if (r.checked) {
            logf("ai: MISC::_HIT_POOL_CUE_BALL from the pool script (heading %.2f, power %.2f): left alone: %s%s", r.heading, r.power, r.why,
                 r.theirs >= 0 ? "" : "");
        } else {
            logf("ai: MISC::_HIT_POOL_CUE_BALL: left alone: %s", r.why);
        }
    }
}

void aiTakeOver(const Snap& s) {
    if (!g_aiNine || g_aiOff || g_byPlayer || g_phase != kPlay9) return;
    const Snap& b = g_before;
    char why[160] = "";
    float cx = s.b[0].x - b.b[0].x, cy = s.b[0].y - b.b[0].y;
    if (s.frame < 0 || s.frame > 3) sprintf_s(why, "the hit was seen late (frame %d)", s.frame);
    else if (!b.b[0].on || !s.b[0].on) sprintf_s(why, "the cue ball is not on the table");
    else if (!sameObjectBalls(b, s)) sprintf_s(why, "an object ball has already moved");
    else if (cx * cx + cy * cy > 0.30f * 0.30f) sprintf_s(why, "the cue ball has already gone %.2f m", std::sqrt(cx * cx + cy * cy));
    if (why[0]) {
        logf("ai: shot %d is the opponent's: left alone (%s)", g_shots, why);
        return;
    }
    nb::XY balls[nb::kBalls];
    bool on[nb::kBalls];
    for (int i = 0; i < nb::kBalls; i++) {
        balls[i] = nb::XY{b.b[i].x, b.b[i].y};
        on[i] = b.b[i].on;
    }
    int lowest = nb::lowestOn(g_roles, tableState(b));
    if (lowest == 0) return;
    int target = g_roles.slotOf(lowest);
    int theirs = nb::firstContact(balls, on, s.heading);
    if (theirs == target && (g_difficulty >= 100 || g_shots <= 1)) {  // 1.8.0: below 100 the skill's shot all the same (not the break)
        g_aiLeft++;
        logf("ai: shot %d: the opponent aims at the %d already (heading %.2f, power %.2f): left alone", g_shots, lowest, s.heading, s.power);
        return;
    }
    nb::ShotChoice plan = nb::chooseShot(balls, on, target);
    if (plan.kind == nb::kShotNone) {
        logf("ai: shot %d: no shot could be worked out for the %d (cue ball or ball not on the bed): the opponent's shot stands", g_shots, lowest);
        return;
    }
    plan = skilled(balls, on, target, lowest, plan);
    char how[200];
    switch (plan.kind) {
        case nb::kShotPot:
            sprintf_s(how, "pocket %d, cut %.1f, ghost ball (%+.3f,%+.3f)", plan.pocket, plan.cut, plan.aim.x, plan.aim.y);
            break;
        case nb::kShotKick:
        case nb::kShotKick2:
        case nb::kShotBest:
            sprintf_s(how, "%d cushion(s)%s%s at (%+.3f,%+.3f)%s%s", plan.cushions, plan.cushions ? ": " : "",
                      plan.cushions ? nb::kRailName[plan.rail[0]] : "", plan.railAt[0].x, plan.railAt[0].y, plan.cushions > 1 ? " then " : "",
                      plan.cushions > 1 ? nb::kRailName[plan.rail[1]] : "");
            break;
        case nb::kShotSafety:
            sprintf_s(how, "LAST RESORT: nothing reaches the %d first; slot %d is in the way", lowest, plan.blocker);
            break;
        default: sprintf_s(how, "straight, path %.2f m", plan.length); break;
    }
    float wx, wy;
    toWorld(b, b.b[0].x, b.b[0].y, wx, wy);
    logf("ai: shot %d: the opponent aimed at slot %d (heading %.2f, power %.2f, offset (%.3f,%.3f)); the %d is on: our shot: %s, heading %.2f, "
         "power %.2f, margin %.2f deg, path %.2f m, %s, from (%+.3f,%+.3f)",
         g_shots, theirs, s.heading, s.power, s.spin[0], s.spin[1], lowest, nb::shotKindName(plan.kind), plan.heading, plan.power, plan.margin,
         plan.length, how, b.b[0].x, b.b[0].y);
    if (!nativeSetBall(g_sim.id, 0, wx, wy) || !nativeHit(g_sim.id, plan.heading, plan.power)) {
        logf("ai: a call failed: off for the rest of this game");
        g_aiOff = true;
        return;
    }
    g_aiPlan = plan;
    g_aiCheck = true;
    g_aiTaken++;
}

// vodkafix.8: the computer's 8-ball shot, the 1.4 way (the intercept is off under VODKA: "code check 3 differs").
// The best ball of the computer's group (the 8 once its group is down; any ball but the 8 on an open table), played
// at [ai] difficulty, replayed one tick after the game's own hit as in 9-ball. Not the break.
void aiTakeOver8(const Snap& s) {
    if (!g_aiNine || g_aiOff || g_byPlayer || g_phase != kWatch8 || g_shots <= 1) return;
    const Snap& b = g_before;
    char why[160] = "";
    float cx = s.b[0].x - b.b[0].x, cy = s.b[0].y - b.b[0].y;
    if (s.frame < 0 || s.frame > 3) sprintf_s(why, "the hit was seen late (frame %d)", s.frame);
    else if (!b.b[0].on || !s.b[0].on) sprintf_s(why, "the cue ball is not on the table");
    else if (!sameObjectBalls(b, s)) sprintf_s(why, "an object ball has already moved");
    else if (cx * cx + cy * cy > 0.30f * 0.30f) sprintf_s(why, "the cue ball has already gone %.2f m", std::sqrt(cx * cx + cy * cy));
    if (why[0]) {
        logf("ai: 8-ball shot %d is the computer's: left alone (%s)", g_shots, why);
        return;
    }
    nb::XY balls[nb::kBalls];
    bool on[nb::kBalls];
    for (int i = 0; i < nb::kBalls; i++) {
        balls[i] = nb::XY{b.b[i].x, b.b[i].y};
        on[i] = b.b[i].on;
    }
    int lo = 1, hi = 15;
    bool eightOnly = g_eightOppOn8;
    if (!eightOnly && g_eightYou == poolplus::board::kSolids) lo = 9;
    if (!eightOnly && g_eightYou == poolplus::board::kStripes) hi = 7;
    if (!eightOnly) {  // its group all down: the 8 (the player object may lag)
        bool any = false;
        for (int i = lo; i <= hi; i++)
            if (i != 8 && on[i]) any = true;
        if (!any && (lo == 9 || hi == 7)) eightOnly = true;
    }
    nb::ShotChoice best;
    float bestScore = -1e9f;
    for (int t = eightOnly ? 8 : lo; t <= (eightOnly ? 8 : hi); t++) {
        if ((!eightOnly && t == 8) || !on[t]) continue;
        nb::ShotChoice c = nb::chooseShot(balls, on, t);
        if (c.kind == nb::kShotNone) continue;
        float score = (c.kind == nb::kShotPot ? 100.0f : 0.0f) + c.margin - (c.cueIn ? 200.0f : 0.0f) - (c.risky ? 20.0f : 0.0f);
        if (score > bestScore) {
            bestScore = score;
            best = c;
            best.target = t;
        }
    }
    if (best.kind == nb::kShotNone) {
        logf("ai: 8-ball shot %d: no shot worked out for the computer: its own shot stands", g_shots);
        return;
    }
    int target = best.target;
    nb::ShotChoice plan = skilled(balls, on, target, target, best);
    float wx, wy;
    toWorld(b, b.b[0].x, b.b[0].y, wx, wy);
    logf("ai: 8-ball shot %d: the computer aimed at slot %d (heading %.2f, power %.2f); ours: %s at the %d (%s), heading %.2f, power %.2f, "
         "margin %.1f, difficulty %d",
         g_shots, nb::firstContact(balls, on, s.heading), s.heading, s.power, nb::shotKindName(plan.kind), target,
         eightOnly ? "the 8" : lo == 9 ? "stripes" : hi == 7 ? "solids" : "open table", plan.heading, plan.power, plan.margin, g_difficulty);
    if (!nativeSetBall(g_sim.id, 0, wx, wy) || !nativeHit(g_sim.id, plan.heading, plan.power)) {
        logf("ai: a call failed: off for the rest of this game");
        g_aiOff = true;
        return;
    }
    g_aiPlan = plan;
    g_aiCheck = true;
    g_aiTaken++;
}

// The tick after aiTakeOver: the game must show our heading and power.
void aiVerify(const Snap& s) {
    if (!g_aiCheck) return;
    g_aiCheck = false;
    bool ok = nb::headingGap(s.heading, g_aiPlan.heading) < 0.05f && std::fabs(s.power - g_aiPlan.power) < 0.01f;
    logf("ai: next reading: heading %.2f, power %.2f, frame %d, cue ball (%+.3f,%+.3f): %s", s.heading, s.power, s.frame, s.b[0].x, s.b[0].y,
         ok ? "our shot is being played" : "NOT our shot");
    if (ok) {
        g_aiFails = 0;
        return;
    }
    if (++g_aiFails >= 2) {
        g_aiOff = true;
        logf("ai: the game did not take our shot twice: off for the rest of this game");
    }
}

// ---- the ball on, shown on your turn (1.8.0, [nineball] ball_marker) ------------------------------------------
// When your turn begins (your cue becomes active) and when the ball on changes while it is your turn, a warm light
// pulses over the ball on for marker_seconds and fades out: GRAPHICS::DRAW_LIGHT_WITH_RANGE(position, r, g, b,
// range, intensity), a light for the frame it is called in (VISE's native list has no ABI note for it; the
// argument order is the long-known one). Never on the computer's turn, during a shot or after the game. Three
// failed calls in a row: off for the session.
int g_markBall;           // the ball lit for (0 none)
bool g_markTurn;          // it was your turn at the last tick
ULONGLONG g_markStart;
int g_markFails;
bool g_markDead;
uint32_t g_markCalls;

void markerTick(const Snap& s, ULONGLONG now) {
    bool turn = g_marker && !g_markDead && g_phase == kPlay9 && !g_inShot && s.cue;
    if (!turn) {
        g_markTurn = false;
        g_markBall = 0;
        return;
    }
    int lowest = nb::lowestOn(g_roles, tableState(s));
    if (lowest <= 0) return;
    if (!g_markTurn || lowest != g_markBall) {
        g_markTurn = true;
        g_markBall = lowest;
        g_markStart = now;
        if (g_verbose) logf("marker: your turn, the %d is on: a light pulses over it for %.1f s", lowest, g_markerMs / 1000.0f);
    }
    ULONGLONG t = now - g_markStart;
    if (t >= static_cast<ULONGLONG>(g_markerMs)) return;
    int slot = g_roles.slotOf(lowest);
    if (slot <= 0 || slot >= nb::kBalls || !s.b[slot].on) return;
    const Ball& b = s.b[slot];
    float sec = static_cast<float>(t) / 1000.0f, left = static_cast<float>(g_markerMs - t);
    float pulse = 0.5f - 0.5f * std::cos(2.0f * nb::kPi * 1.5f * sec);  // 1.5 flashes a second, from dark
    float fade = std::min(1.0f, left / (g_markerMs / 3.0f));             // the last third fades out
    float h = b.z + 0.12f;                                               // 12 cm over the ball's centre
    Vec3 at{s.origin[0] + s.right[0] * b.x + s.fwd[0] * b.y + s.up[0] * h, s.origin[1] + s.right[1] * b.x + s.fwd[1] * b.y + s.up[1] * h,
            s.origin[2] + s.right[2] * b.x + s.fwd[2] * b.y + s.up[2] * h};
    if (!vise::game::is_finite(at)) return;
    bool ok = g_inv.invoke_void(N::GRAPHICS::DRAW_LIGHT_WITH_RANGE, at, static_cast<int32_t>(255), static_cast<int32_t>(214),
                                static_cast<int32_t>(120), 0.30f, 0.5f + 9.5f * pulse * fade);
    if (ok) {
        g_markFails = 0;
        if (g_markCalls++ == 0) logf("marker: first light drawn at (%.2f,%.2f,%.2f) over the %d", at.x, at.y, at.z, lowest);
        return;
    }
    if (++g_markFails >= 3) {
        g_markDead = true;
        logf("marker: GRAPHICS::DRAW_LIGHT_WITH_RANGE failed 3 times in a row: the marker is off for this session");
    }
}

void play9Tick(const Snap& s, ShotEvent ev, ULONGLONG now) {
    if (ev == kStarted) {
        g_keep = CueKeep{};
        icDrainLog();
        if (g_icReplaced) {
            g_icReplaced = false;
            g_aiTaken++;
            g_aiPlan.heading = g_icLast.newHeading;
            g_aiPlan.power = g_icLast.newPower;
            logf("ai: shot %d taken over before it started (in the game's own call): heading %.2f, power %.2f", g_shots, s.heading, s.power);
            g_aiCheck = true;  // aiVerify: the game must show our heading and power
            return;
        }
        aiTakeOver(s);  // the 1.4 way: the shot replayed one tick after the hit
        return;
    }
    if (g_aiCheck && ev == kNone) aiVerify(s);
    if (ev == kEnded) {
        shotEnded(s, now);
        return;
    }
    if (g_inShot) return;
    if (newRack(s, now)) return;
    enforceCue(s, now);
    // The balls taken out of play must stay out.
    bool back = false;
    for (int slot = 10; slot < nb::kBalls; slot++) back = back || s.b[slot].on;
    if (!back) return;
    if (g_reparks < 5) {
        g_reparks++;
        logf("rack: a ball of 10-15 is back on the table (time %d): taking it out again", g_reparks);
        logBalls("as the game put them", s);
        if (!applyPlan(s, true)) standDown("the game did not take the balls out again");
    } else {
        standDown("the game keeps putting the balls 10-15 back");
    }
}

// vodkafix: the 8-ball game, each tick. Any read that fails is simply skipped; the game is never stopped for it.
void eightTick(const Snap& s, ShotEvent ev, ULONGLONG now) {
    nb::take::View v;
    bool haveV = false;
    if (g_eightSelf) {
        char why[160];
        haveV = nb::take::readView([](uint64_t a, void* out, size_t n) { return rd(static_cast<uintptr_t>(a), out, n); }, g_eightSelf, v, why,
                                   sizeof(why)) == nullptr;
    }
    // your group, read four times a second, so it shows as soon as it is given out
    if (haveV && now >= g_eightNextRead) {
        g_eightNextRead = now + 250;
        eightGroupSeen(v.group[0]);
    }
    if (haveV) {
        auto asBoard = [](int32_t g) { return g == nb::take::kSolids ? poolplus::board::kSolids : g == nb::take::kStripes ? poolplus::board::kStripes : 0; };
        if (asBoard(v.group[0])) g_eightYou = asBoard(v.group[0]);
        else if (!g_eightYou && asBoard(v.group[1])) g_eightYou = asBoard(v.group[1]) == poolplus::board::kSolids ? poolplus::board::kStripes : poolplus::board::kSolids;
        g_eightYouOn8 = v.group[0] == nb::take::kOnThe8;
        g_eightOppOn8 = v.group[1] == nb::take::kOnThe8;
        if (!g_inShot) g_eightShooter = v.shooterSide();
    }
    if (ev == kStarted) {
        g_e8 = EightShot{};
        g_e8.armed = true;
        g_e8.hitMs = now;
        g_e8.side = haveV ? v.shooterSide() : (g_byPlayer ? 0 : 1);
        int onBefore = 0;
        for (int i = 1; i < nb::kBalls; i++) onBefore += g_before.b[i].on ? 1 : 0;
        g_e8.isBreak = onBefore == 15;
        g_e8.group = haveV && g_e8.side >= 0 ? v.group[g_e8.side] : nb::take::kOpen;
    }
    if (!g_e8.armed || !haveV) return;
    if (ev == kEnded) g_e8.endMs = now;
    if (g_e8.wrote && !g_e8.checked && g_e8.endMs && now - g_e8.endMs > 2500 && !g_inShot) {
        g_e8.checked = true;
        bool passed = v.shooterSide() != g_e8.side;
        logf("8-ball: rail rule: after the foul write the turn %s", passed ? "passed (the game took the foul)" : "did NOT pass (the game ignored the write)");
        (void)passed;  // vodkafix.6: log only (the side read here can lag the game's ruling)
    }
    // vodkafix.3: the bar game calls a foul when a ball of the other group goes down, even after a legal first contact.
    // Real 8-ball: no foul (the turn passes unless one of yours went down too). While the shot runs and for a moment
    // after it, bit 5 is taken back when everything else about the shot was legal.
    if (g_xOppPot && !g_e8.isBreak && !g_e8.wrote && g_e8.cleared < 40 && (v.flags & nb::take::kFoul) && (g_inShot || (g_e8.endMs && now - g_e8.endMs < 2000)) &&
        now >= g_e8.nextFoulLook) {
        g_e8.nextFoulLook = now + 50;
        nb::ShotFacts f;
        if (readFacts(f, false)) {
            int first = f.firstHit;
            bool firstOk = first >= 1 && first <= 15 &&
                           (g_e8.group == nb::take::kSolids   ? first <= 7
                            : g_e8.group == nb::take::kStripes ? first >= 9
                            : g_e8.group == nb::take::kOnThe8  ? first == 8
                                                               : first != 8);
            bool scratch = f.pocketEv[0] || (g_before.b[0].on && !s.b[0].on);
            bool eightDown = f.pocketEv[8] || (g_before.b[8].on && !s.b[8].on);
            bool otherDown = false, offBed = false;
            for (int i = 1; i < nb::kBalls; i++) {
                if (i == 8) continue;
                bool mine = g_e8.group == nb::take::kSolids ? i <= 7 : g_e8.group == nb::take::kStripes ? i >= 9 : true;
                if (f.pocketEv[i] && !mine) otherDown = true;
                if (!f.pocketEv[i] && g_before.b[i].on && !s.b[i].on) offBed = true;
            }
            bool groupsSet = g_e8.group == nb::take::kSolids || g_e8.group == nb::take::kStripes;
            if (groupsSet && firstOk && otherDown && !scratch && !eightDown && !offBed) {
                char when[96];
                sprintf_s(when, "8-ball shot %d: own group first, the other group potted", g_shots);
                if (rulesWrite(nb::take::Write{v.game + nb::take::kGameFlags, 4, v.flags, v.flags & ~nb::take::kFoul,
                                               "game flags: bit 5 taken back (potting the other group is no foul)"}, when)) {
                    if (g_e8.cleared++ == 0 && g_e8.side == 0) hint("8-BALL", "No foul: you hit your own ball first. Their ball stays down.", 4.0f);
                    if (g_e8.cleared == 1 && g_e8.side == 1) hint("8-BALL", "No foul: they hit their own ball first. Your ball stays down.", 4.0f);
                    v.flags &= ~nb::take::kFoul;
                    g_e8.oppFoul = false;  // it was no foul after all: no ball in hand for anyone
                }
            }
        }
    }
    // the opponent's foul, as the game rules it (bit 5 is set while the balls move or when they stop, and cleared when
    // the turn passes): ball in hand for you once the turn is yours
    if (g_e8.side == 1 && (v.flags & nb::take::kFoul)) g_e8.oppFoul = true;
    if (g_e8.oppFoul && !g_inShot && v.shooterSide() == 0) {
        g_e8.oppFoul = false;
        bihArm("8-ball: the opponent's foul");
    }
    // the rail rule: after the first contact a ball must go into a pocket or touch a cushion (not on the break)
    if (!g_xRail8 || g_e8.isBreak || !g_inShot || !(v.flags & nb::take::kInMotion)) return;
    float speed = 0.0f;
    for (int i = 0; i < nb::kBalls; i++)
        if (s.b[i].on) speed = std::max(speed, std::hypot(s.b[i].vx, s.b[i].vy));
    ULONGLONG since = now - g_e8.hitMs;
    if (!g_e8.nearRest && speed < 0.10f && since > 300) g_e8.nearRest = true;
    if (!g_e8.nearRest) return;  // the shot's events are read only once the balls are about to stop
    nb::ShotFacts f;
    if (!readFacts(f, false)) return;
    bool potted = false, offBed = false;
    for (int i = 1; i < nb::kBalls; i++) {
        if (f.pocketEv[i]) potted = true;
        else if (g_before.b[i].on && !s.b[i].on) offBed = true;
    }
    bool scratch = f.pocketEv[0] || (g_before.b[0].on && !s.b[0].on);
    bool noRail = f.firstHit >= 0 && !potted && !offBed && !scratch && !f.railAfter;
    char when[96];
    if (noRail && !g_e8.wrote && !(v.flags & nb::take::kFoul)) {
        sprintf_s(when, "8-ball shot %d (+%llu ms): no rail after contact", g_shots, static_cast<unsigned long long>(since));
        uint32_t want = (v.flags | nb::take::kFoul) & ~nb::take::kLegalPot;
        if (rulesWrite(nb::take::Write{v.game + nb::take::kGameFlags, 4, v.flags, want, "game flags: bit 5 foul (no rail after contact)"}, when)) {
            g_e8.wrote = true;
            if (g_e8.side == 1) g_e8.oppFoul = true;
            hint("8-BALL", g_e8.side == 1 ? "Opponent: foul, no rail after contact. You have ball in hand."
                                         : "You: foul, no rail after contact. Opponent has ball in hand.", 4.0f);
        }
    } else if (g_e8.wrote && f.railAfter && !potted && !offBed && !scratch && (v.flags & nb::take::kFoul)) {
        // a ball touched a cushion after all (it was still rolling): the foul we set is taken back
        sprintf_s(when, "8-ball shot %d (+%llu ms): a cushion after all", g_shots, static_cast<unsigned long long>(since));
        if (rulesWrite(nb::take::Write{v.game + nb::take::kGameFlags, 4, v.flags, v.flags & ~nb::take::kFoul, "game flags: bit 5 taken back"}, when)) {
            g_e8.wrote = false;
            if (g_e8.side == 1) g_e8.oppFoul = false;
            hint("8-BALL", "A cushion after all: no foul.", 3.0f);
        }
    }
}

// vodkafix: ball in hand anywhere, each tick of a 9-ball or 8-ball game.
void bihTick(const Snap& s, ShotEvent ev, ULONGLONG now) {
    if (ev == kStarted) {
        if (g_bih.armed) logf("ball in hand: over (a hit)");
        bihReset();
        return;
    }
    if (!g_xBih || !g_bih.armed || g_inShot || !s.b[0].on) return;
    // 3.0.0-vodkafix.3: no longer waits for the game's "cue up" flag (it flickers while the game runs its own
    // ball-in-hand placement); armed means it is your shot until your next hit.
    if (!g_bih.armedMs) g_bih.armedMs = now;
    if (g_pmOpen) {
        g_bih.lastMs = now;
        return;
    }
    if (!g_bih.told) {
        g_bih.told = true;
        hint("BALL IN HAND", g_bih.test ? "Test: I J K L moves the cue ball (up = up on screen). H again drops it."
                                        : "A on the cue ball, then the left stick moves it anywhere (up = up on screen).",
             6.0f);
    }
    float dt = g_bih.lastMs ? static_cast<float>(now - g_bih.lastMs) / 1000.0f : 0.0f;
    g_bih.lastMs = now;
    dt = std::min(dt, 0.05f);
    Pad p = readPad();
    bool kr = keyHeld(VK_NUMPAD6) || keyHeld('L'), kl = keyHeld(VK_NUMPAD4) || keyHeld('J');
    bool ku = keyHeld(VK_NUMPAD8) || keyHeld('I'), kd = keyHeld(VK_NUMPAD2) || keyHeld('K');
    // vodkafix.6: no D-pad (in the game, down cycles the camera and right switches character)
    float sx = static_cast<float>((kr ? 1 : 0) - (kl ? 1 : 0));
    float sy = static_cast<float>((ku ? 1 : 0) - (kd ? 1 : 0));
    // The left stick too, but only while the game's own "move cue ball" mode is on (A on the cue ball after a foul).
    // vodkafix.5: that mode is seen by the game moving the cue ball itself; the stick walks you otherwise (vodkafix.4
    // took the stick whenever the cue was down, so the ball followed you round the table). The game moves the ball
    // with the same stick by its own camera; that move is undone below (from = target).
    nb::XY now0{s.b[0].x, s.b[0].y};
    bool gameMoved = g_bih.placed ? nb::cueMoved(g_bih.target, true, now0.x, now0.y, 0.002f)
                                  : g_bih.haveSeen && nb::cueMoved(g_bih.seen, true, now0.x, now0.y, 0.002f);
    if (gameMoved) {
        if (!g_bih.gameMoveMs || now - g_bih.gameMoveMs > 2000) logf("ball in hand: the game's own \"move cue ball\" mode seen");
        g_bih.gameMoveMs = now;
    }
    g_bih.seen = now0;
    g_bih.haveSeen = true;
    float mag = std::hypot(p.lx, p.ly);
    bool placing = g_bih.gameMoveMs && now - g_bih.gameMoveMs < 500;
    bool stick = placing && mag > 0.25f && sx == 0.0f && sy == 0.0f;
    if (stick) {
        float m = std::min(1.0f, (mag - 0.25f) / 0.75f) / mag;
        sx = p.lx * m;
        sy = p.ly * m;
    }
    if ((sx || sy) && !g_bih.inputSeen) {
        g_bih.inputSeen = true;
        logf("ball in hand: input seen (%s%s%s); cue flag %d", "",
             (kr || kl || ku || kd) ? " keyboard" : "", stick ? " left stick" : "", s.cue);
    }
    if (!g_bih.inputSeen && !g_bih.stuckLogged && now - g_bih.armedMs > 8000) {
        g_bih.stuckLogged = true;
        int xi = 0;
        for (DWORD i = 0; i < XUSER_MAX_COUNT; i++) {
            XINPUT_STATE st{};
            if (XInputGetState(i, &st) == ERROR_SUCCESS) xi++;
        }
        logf("ball in hand: 8 s and no direction pressed seen: DualSense HID %s, XInput pads %d (if you pressed the D-pad, the plugin "
             "cannot see your controller: use the numpad or I J K L)", g_dsValid ? "read" : "not read", xi);
    }
    nb::XY others[nb::kBalls];
    int m = 0;
    for (int i = 1; i < nb::kBalls; i++)
        if (s.b[i].on) others[m++] = nb::XY{s.b[i].x, s.b[i].y};
    nb::XY cur{s.b[0].x, s.b[0].y};
    if ((sx != 0.0f || sy != 0.0f) && dt > 0.0f) {
        // screen directions from the camera's yaw (radians, as the overhead camera uses it), then into the table's axes
        auto rot = g_inv.try_call<vise::Vec3>(N::CAMERA::GET_FINAL_RENDERED_CAM_ROT, int32_t{2});
        if (!rot.has_value()) {
            if (!g_bih.stuckLogged) logf("ball in hand: the camera's rotation could not be read");
            g_bih.stuckLogged = true;
            return;
        }
        float yaw = rot->z;
        float wx = std::cos(yaw) * sx - std::sin(yaw) * sy;  // right * sx + forward * sy
        float wy = std::sin(yaw) * sx + std::cos(yaw) * sy;
        float len = std::hypot(wx, wy);
        if (len < 1e-4f) return;
        float step = g_xBihSpeed * dt * std::min(1.0f, len) / len;  // full speed at full tilt (a diagonal D-pad is not faster)
        wx *= step;
        wy *= step;
        float rl = std::hypot(s.right[0], s.right[1]), fl = std::hypot(s.fwd[0], s.fwd[1]);
        if (rl < 1e-4f || fl < 1e-4f) return;
        float tdx = (wx * s.right[0] + wy * s.right[1]) / (rl * rl);  // toWorld's inverse (right and fwd at right angles)
        float tdy = (wx * s.fwd[0] + wy * s.fwd[1]) / (fl * fl);
        // from where we last put it: whatever the game did to it since (its own stick move) does not count
        nb::XY from = g_bih.placed ? g_bih.target : cur;
        nb::XY tries[3] = {{from.x + tdx, from.y + tdy}, {from.x + tdx, from.y}, {from.x, from.y + tdy}};
        bool moved = false;
        for (nb::XY to : tries) {
            to.x = std::clamp(to.x, -nb::kCueMaxX, nb::kCueMaxX);
            to.y = std::clamp(to.y, -nb::kCueMaxY, nb::kCueMaxY);
            if (std::fabs(to.x - from.x) < 1e-5f && std::fabs(to.y - from.y) < 1e-5f) continue;
            if (!nb::cueSpotFree(others, m, to)) continue;
            float px, py;
            toWorld(s, to.x, to.y, px, py);
            if (!nativeSetBall(g_sim.id, 0, px, py)) {
                logf("ball in hand: the call failed: off until the next shot");
                g_bih.armed = false;
                return;
            }
            if (!g_bih.placed) logf("ball in hand: you move the cue ball (from (%+.3f,%+.3f))", from.x, from.y);
            g_bih.placed = true;
            g_bih.target = to;
            g_bih.putAt = now;
            g_bih.fixes = 0;
            moved = true;
            break;
        }
        if (!moved && !g_bih.placed && !g_bih.stuckLogged) {
            g_bih.stuckLogged = true;
            logf("ball in hand: a direction is held but no free spot that way from (%+.3f,%+.3f)", from.x, from.y);
        }
        return;
    }
    // Not moving: if the game took the cue ball away from where you left it, put it back (a few times at most).
    if (g_bih.placed && !placing && now - g_bih.putAt > 100 && nb::cueMoved(g_bih.target, s.b[0].on, cur.x, cur.y) && g_bih.fixes < 8 &&
        nb::cueSpotFree(others, m, g_bih.target)) {
        float px, py;
        toWorld(s, g_bih.target.x, g_bih.target.y, px, py);
        g_bih.fixes++;
        logf("ball in hand: the game moved the cue ball to (%+.3f,%+.3f): back to (%+.3f,%+.3f) (try %d)", cur.x, cur.y, g_bih.target.x,
             g_bih.target.y, g_bih.fixes);
        if (nativeSetBall(g_sim.id, 0, px, py)) g_bih.putAt = now;
    }
}

// vodkafix: the scoreboard's copy of the game (drawn by VISE's overlay while the overhead view is up), and the G key:
// with the overhead view up it hides / shows the board; without it, in 8-ball, it shows your group as a notice.
// vodkafix: walk_speed. Between shots the game walks your character round the table to the cue ball; the move rate
// override (set again every frame, as the game wants it) makes that walk faster. Back to 1 when the game ends.
void walkTick() {
    if (g_xWalk <= 1.01f) return;
    auto me = g_inv.try_call<NativeHandle>(N::PLAYER::PLAYER_PED_ID);
    if (!me.has_value() || !me->valid()) return;
    g_inv.invoke_void(N::PED::SET_PED_MOVE_RATE_OVERRIDE, *me, g_xWalk);
    if (!g_walkSet) logf("walk: your character walks round the table at %.1fx (walk_speed)", g_xWalk);
    g_walkSet = true;
}
// vodkafix.4: research for "walk round the table freely": how the game moves your character between shots (normal
// walking, which a script could take over, or an animation along the table). Up to 80 lines a game, only while
// the character moves. [vodkafix] log_walk = 0 turns it off.
int g_walkLines = 0;
ULONGLONG g_walkNext = 0;
Vec3 g_walkLast{};
bool g_walkHave = false;
void walkLog(ULONGLONG now) {
    if (!g_xWalkLog || g_walkLines >= 80 || now < g_walkNext) return;
    g_walkNext = now + 200;
    auto me = g_inv.try_call<NativeHandle>(N::PLAYER::PLAYER_PED_ID);
    if (!me.has_value() || !me->valid()) return;
    auto c = g_inv.try_call<Vec3>(N::ENTITY::GET_ENTITY_COORDS, *me, false);
    if (!c.has_value()) return;
    float moved = g_walkHave ? std::hypot(c->x - g_walkLast.x, c->y - g_walkLast.y) : 0.0f;
    bool first = !g_walkHave;
    g_walkLast = *c;
    g_walkHave = true;
    if (!first && moved < 0.02f) return;
    auto hd = g_inv.try_call<float>(N::ENTITY::GET_ENTITY_HEADING, *me);
    auto sp = g_inv.try_call<float>(N::ENTITY::GET_ENTITY_SPEED, *me);
    auto wk = g_inv.try_call<bool>(N::TASK::IS_PED_WALKING, *me);
    auto st = g_inv.try_call<bool>(N::TASK::IS_PED_STILL, *me);
    auto mb = g_inv.try_call<float>(N::TASK::GET_PED_DESIRED_MOVE_BLEND_RATIO, *me);
    auto at = g_inv.try_call<bool>(N::ENTITY::IS_ENTITY_ATTACHED, *me);
    g_walkLines++;
    logf("walk: (%.2f,%.2f,%.2f) heading %.1f, moved %.2f m in 0.2 s, speed %.2f, walking %d, still %d, move blend %.2f, attached %d%s",
         c->x, c->y, c->z, hd.value_or(-1.0f), moved, sp.value_or(-1.0f), wk.value_or(false), st.value_or(false), mb.value_or(-1.0f),
         at.value_or(false), g_inShot ? " (shot in motion)" : "");
}

void walkReset() {
    g_walkLines = 0;
    g_walkHave = false;
    if (!g_walkSet) return;
    g_walkSet = false;
    auto me = g_inv.try_call<NativeHandle>(N::PLAYER::PLAYER_PED_ID);
    if (me.has_value() && me->valid()) g_inv.invoke_void(N::PED::SET_PED_MOVE_RATE_OVERRIDE, *me, 1.0f);
}

void boardTick(const Snap& s) {
    namespace bd = poolplus::board;
    static bool keyWas = false;
    bool down = g_xGroupKey && keyHeld(g_xGroupKey);
    if (down && !keyWas) {
        if (g_xBoard && bd::g_overhead) bd::g_hidden = !bd::g_hidden;
        else if (g_xGroup && g_phase == kWatch8) hint("8-BALL", eightGroupLine(g_eightGroup), 3.0f);
    }
    keyWas = down;
    static bool testWas = false;
    bool test = g_xBihTestKey && keyHeld(g_xBihTestKey);
    if (false && test && !testWas && !g_inShot && (g_phase == kWatch8 || g_phase == kPlay9)) {  // vodkafix.7: retired
        if (g_bih.armed && g_bih.test) {  // vodkafix.5: H again drops the ball where it is
            logf("ball in hand: dropped (the test key again)");
            hint("BALL IN HAND", "Dropped.", 2.0f);
            bihReset();
        } else if (!g_bih.armed) {
            bihArm("the test key");
            g_bih.test = true;
        }
    }
    testWas = test;
    if (!g_xBoard) return;
    bd::State b;
    b.game = true;
    b.nine = g_nine && (g_phase == kPlay9 || g_phase == kPre || g_phase == kOver9);
    if (b.nine) {
        for (int n = 1; n <= 9; n++) {
            int slot = g_roles.slotOf(n);
            b.on[n] = slot >= 0 && s.b[slot].on;
            if (!b.nineOn && b.on[n]) b.nineOn = n;
        }
        if (g_inShot) g_boardShooter9 = g_byPlayer ? 0 : 1;
        else if (s.cue) g_boardShooter9 = 0;
        else if (g_rl.expectSide >= 0) g_boardShooter9 = g_rl.expectSide;
        b.shooter = g_boardShooter9;
    } else {
        for (int n = 1; n < nb::kBalls; n++) b.on[n] = s.b[n].on;
        b.you = g_eightYou;
        b.youOn8 = g_eightYouOn8;
        b.oppOn8 = g_eightOppOn8;
        b.shooter = g_eightShooter;
    }
    bd::publish(b);
}

void engagedTick(const SimRef* sims, int n, ULONGLONG now) {
    const SimRef* mine = nullptr;
    for (int i = 0; i < n; i++)
        if (sims[i].id == g_sim.id) mine = &sims[i];
    if (!mine) {
        leave("the game ended its pool simulation", nullptr);
        return;
    }
    g_sim = *mine;
    Snap s;
    if (!readSnap(g_sim, s)) {
        if (++g_readFails >= 10) {
            logf("memory: the state of sim %d could not be read 10 times in a row", g_sim.id);
            leave("unreadable", nullptr);
        }
        return;
    }
    g_readFails = 0;
    ShotEvent ev = trackShot(s, now);
    if (!g_leftRack && !isDefaultRack(s)) g_leftRack = true;
    rulesTick(s, ev, now);
    if (g_phase == kWatch8) {  // vodkafix
        if (ev == kStarted && !trap::icActive()) aiTakeOver8(s);  // vodkafix.8: the computer's skill in 8-ball, the 1.4 way
        if (g_aiCheck && ev == kNone) aiVerify(s);
        eightTick(s, ev, now);
    }
    else eightReset();
    if (g_phase == kWatch8 || g_phase == kPlay9) placeTick(s, ev, now);  // vodkafix.7 (bihTick: the 3.0.0-vodkafix.3-.6 mover, retired)
    else placePatch(false, "not in a game");
    if (g_phase != kIdle) {  // vodkafix
        boardTick(s);
        walkTick();
        walkLog(now);
        ghTick();
        caveTick(s);  // vodkafix.8
        watchTick(s, now);
    }
    switch (g_phase) {
        case kPre:
            if (ev == kEnded) shotEnded(s, now);  // a hit that moved nothing
            else preTick(s, now);
            break;
        case kPlay9: play9Tick(s, ev, now); break;
        case kOver9:
        case kWatch8:
            if (ev == kEnded) shotEnded(s, now);
            else if (!g_inShot) newRack(s, now);
            break;
        case kIdle: break;
    }
    if (g_phase != kIdle) {
        icDrainLog();
        icPlanTick(s);
    }
    markerTick(s, now);
    g_prev = s;
    g_prevValid = true;
}

void idleTick(const SimRef* sims, int n, ULONGLONG now) {
    bool first = !g_scanned;
    g_scanned = true;
    if (n == 0) {
        g_farLoggedId = -1;
        if (now >= g_nextThreads) {
            g_nextThreads = now + 5000;
            if (g_logThreads) listThreads(g_threadsBefore);
            research::idle();
        }
        return;
    }
    Vec3 me;
    if (!playerPos(me)) return;
    const SimRef* best = nullptr;
    Snap bestSnap;
    float bestDist = 1e9f;
    for (int i = 0; i < n; i++) {
        Snap s;
        if (!readSnap(sims[i], s)) continue;
        // Ready to look at: the script has named the table and all 16 balls.
        if (!s.table || s.objs != nb::kBalls) continue;
        float d = std::hypot(s.origin[0] - me.x, s.origin[1] - me.y);
        if (d < bestDist) {
            bestDist = d;
            best = &sims[i];
            bestSnap = s;
        }
    }
    if (!best) return;
    if (bestDist > g_tableDist) {
        if (g_farLoggedId != best->id) {
            g_farLoggedId = best->id;
            logf("game: pool sim %d exists %.1f m away (table at %.1f,%.1f,%.1f): not followed unless you come within %.1f m", best->id,
                 bestDist, bestSnap.origin[0], bestSnap.origin[1], bestSnap.origin[2], g_tableDist);
        }
        return;
    }
    bool opening = isDefaultRack(bestSnap);
    // A game that was already there when the plugin first looked, or that the player walked up to,
    // counts as new only while it still stands in the opening rack.
    bool fresh = opening || (!first && g_farLoggedId != best->id && allOn(bestSnap));
    logf("game: pool sim %d found (%d in the game's list): table at (%.2f,%.2f,%.2f), you are %.1f m away; balls with objects %d, on the table %d; "
         "%s; aiming %d, cue %d, frame %d%s",
         best->id, n, bestSnap.origin[0], bestSnap.origin[1], bestSnap.origin[2], bestDist, bestSnap.objs, bestSnap.onCount,
         opening ? "the game's opening 8-ball rack" : allOn(bestSnap) ? "all balls up but NOT in the game's opening rack" : "balls already down",
         bestSnap.aiming, bestSnap.cue, bestSnap.frame, first ? "; it was there when Pool+ first looked" : "");
    if (g_verbose) logBalls("when found", bestSnap);
    if (g_logThreads) logNewThreads();
    // The research files first: reading the script heap takes a moment, and the choice list is on a timer.
    research::gameFound(best->id, best->ptr, facts(bestSnap));
    trap::gameFound();
    follow(*best, bestSnap, fresh, GetTickCount64());
}

// Without the memory layer: say when a pool game starts and ends (found through a native), nothing more.
int g_probeId = -1, g_probeNext;
bool g_probeTold;
void nativeOnlyTick() {
    float w[3];
    if (g_probeId >= 0) {
        if (nativePocket(g_probeId, 0, w)) return;
        logf("game: pool sim %d is gone (seen through natives only)", g_probeId);
        g_probeId = -1;
        return;
    }
    for (int i = 0; i < 128; i++) {
        int id = g_probeNext;
        g_probeNext = (g_probeNext + 1) & 1023;
        if (!nativePocket(id, 0, w)) continue;
        g_probeId = id;
        logf("game: pool sim %d exists (pocket 0 at %.2f,%.2f,%.2f), seen through natives only: the balls cannot be read, so this game is 8-ball",
             id, w[0], w[1], w[2]);
        if (!g_probeTold && g_mode != kAlways8) {
            g_probeTold = true;
            hint("POOL", "9-ball is not available with this game build.", 4.0f);
        }
        return;
    }
}

// ---- vodkafix.5: the settings menu (F2) ------------------------------------------------------------------
// Every Pool+ fix as a row: arrows (or the numpad, or the D-pad) choose and change, the change is used at once and
// saved to PoolPlus.ini. Drawn by VISE's overlay (src\common\board.hpp).
void iniWriteF(const wchar_t* sec, const wchar_t* key, float value) {
    wchar_t v[24];
    swprintf_s(v, L"%.2f", value);
    WritePrivateProfileStringW(sec, key, v, g_ini.c_str());
}

struct MenuRow {
    const char* label;
    const char* note;
    void (*show)(char* out, size_t n);
    void (*change)(int dir);
};

const char* onOff(bool b) { return b ? "On" : "Off"; }
void flipVf(bool& b, const wchar_t* key) {
    b = !b;
    iniWrite(L"vodkafix", key, b ? 1 : 0);
}

const MenuRow kMenu[] = {
    {"Computer skill", "0 = beginner, 35 = casual, 70 = club player, 100 = near perfect. The mod plays the computer's shots, 8-ball and 9-ball.",
     [](char* o, size_t n) { snprintf(o, n, "%d", g_difficulty); },
     [](int d) {
         g_difficulty = nb::clampDifficulty(g_difficulty + 5 * d);
         iniWrite(L"ai", L"difficulty", g_difficulty);
     }},
    {"Scoreboard in overhead view", "The bar of both players' balls while the B view is up. G hides it for now.",
     [](char* o, size_t n) { snprintf(o, n, "%s", onOff(g_xBoard)); },
     [](int) {
         flipVf(g_xBoard, L"scoreboard");
         poolplus::board::g_enabled = g_xBoard;
     }},
    {"Group notice", "\"You are SOLIDS\" pops up when groups are given (not over the scoreboard).",
     [](char* o, size_t n) { snprintf(o, n, "%s", onOff(g_xGroup)); }, [](int) { flipVf(g_xGroup, L"group_indicator"); }},
    {"Ball in hand anywhere", "The game's own \"move cue ball\" (A, stick, A) works on the whole table, not just behind the head string.",
     [](char* o, size_t n) { snprintf(o, n, "%s", onOff(g_xBih)); },
     [](int) {
         flipVf(g_xBih, L"ball_in_hand_anywhere");
         if (!g_xBih) placePatch(false, "turned off in the menu");
     }},
    {"Ball in hand speed (overhead)", "How fast the stick moves the cue ball in the overhead view (metres per second).",
     [](char* o, size_t n) { snprintf(o, n, "%.1f", g_xBihSpeed); },
     [](int d) {
         g_xBihSpeed = std::clamp(std::round((g_xBihSpeed + 0.1f * d) * 10.0f) / 10.0f, 0.1f, 2.0f);
         iniWriteF(L"vodkafix", L"ball_in_hand_speed", g_xBihSpeed);
     }},
    {"Open table after the break", "The break never decides solids / stripes. From the next game.",
     [](char* o, size_t n) { snprintf(o, n, "%s", onOff(g_xOpen8)); },
     [](int) {
         flipVf(g_xOpen8, L"open_table_8ball");
         trap::g_open8 = g_xOpen8;
     }},
    {"Cushion after contact", "After the first hit a ball must go in or touch a cushion, or it is a foul. (9-ball: always on.)",
     [](char* o, size_t n) { snprintf(o, n, "%s", onOff(g_xRail8)); }, [](int) { flipVf(g_xRail8, L"rail_rule_8ball"); }},
    {"Potting their ball is legal", "Hit your own ball first and their ball can drop: no foul, the turn passes.",
     [](char* o, size_t n) { snprintf(o, n, "%s", onOff(g_xOppPot)); }, [](int) { flipVf(g_xOppPot, L"legal_opponent_pot_8ball"); }},
    {"Aim line: object ball path", "The game's line of where the ball you hit will go.",
     [](char* o, size_t n) { snprintf(o, n, "%s", g_cpObj.bad ? "n/a" : g_xHideObjPath ? "Hidden" : "Shown"); },
     [](int) { flipVf(g_xHideObjPath, L"hide_object_path"); }},
    {"Aim line: cue ball after contact", "The game's line of where the cue ball goes after it hits. The line to the ball and banks stay.",
     [](char* o, size_t n) { snprintf(o, n, "%s", g_cpCue.bad ? "n/a" : g_xHideCuePath ? "Hidden" : "Shown"); },
     [](int) { flipVf(g_xHideCuePath, L"hide_cue_path"); }},
    {"Lit ball: direct hits only", "A ball lights up only when the cue ball meets it first, straight. Not through a bank or past another ball.",
     [](char* o, size_t n) { snprintf(o, n, "%s", g_cave.bad ? "n/a" : onOff(g_xDirectHighlight)); },
     [](int) { flipVf(g_xDirectHighlight, L"direct_highlight_only"); }},
    {"Overhead view: controller button", "The game's own camera change is on R3 too. Off = keyboard key only (B by default).",
     [](char* o, size_t n) {
         int b = poolplus::camera::padButton();
         snprintf(o, n, "%s", b == 1 ? "R3" : b == 2 ? "L3" : "Off");
     },
     [](int d) { poolplus::camera::setPadButton((poolplus::camera::padButton() + (d > 0 ? 1 : 2)) % 3); }},
    {"Watch the computer's shots", "On its turn, a wide view of the table instead of the close-up of the opponent's face.",
     [](char* o, size_t n) { snprintf(o, n, "%s", onOff(g_xWatchCpu)); }, [](int) { flipVf(g_xWatchCpu, L"watch_computer"); }},
    {"Overhead view stays up", "Keep the B view when you aim or shoot, instead of the game's own camera.",
     [](char* o, size_t n) { snprintf(o, n, "%s", onOff(poolplus::camera::stayOn())); },
     [](int) { poolplus::camera::setStayOn(!poolplus::camera::stayOn()); }},
    {"Overhead view height", "Higher = the aim lines match the balls better. Too high: the room goes dark.",
     [](char* o, size_t n) { snprintf(o, n, "%.2f m", poolplus::camera::height()); },
     [](int d) { poolplus::camera::setHeight(poolplus::camera::height() + 0.25f * d); }},
    {"Ball highlight", "The mod's light over the ball you are on (9-ball), at the start of your turn.",
     [](char* o, size_t n) { snprintf(o, n, "%s", onOff(g_marker)); },
     [](int) {
         g_marker = !g_marker;
         iniWrite(L"nineball", L"ball_marker", g_marker ? 1 : 0);
     }},
    {"Shot call messages", "The \"You: legal, 3 down\" / foul messages after each shot (9-ball).",
     [](char* o, size_t n) { snprintf(o, n, "%s", onOff(g_hud)); },
     [](int) {
         g_hud = !g_hud;
         iniWrite(L"nineball", L"hud", g_hud ? 1 : 0);
     }},
};
constexpr int kMenuCount = static_cast<int>(sizeof(kMenu) / sizeof(kMenu[0]));
static_assert(kMenuCount <= poolplus::board::kMenuRows, "more rows than the overlay holds");

int g_pmSel = 0;
bool g_pmWasKey = false;
int g_pmHeld = 0;  // the direction held: 1 up, 2 down, 3 left, 4 right
ULONGLONG g_pmRepeatAt = 0;

void pmTick(ULONGLONG now) {
    if (!g_xMenuKey) return;
    bool key = keyHeld(g_xMenuKey) && !keyHeld(VK_CONTROL);  // vodkafix.9: Ctrl+F2 is the master switch
    if (key && !g_pmWasKey) {
        g_pmOpen = !g_pmOpen;
        g_pmHeld = 0;
        logf("menu: %s", g_pmOpen ? "open" : "closed");
        if (!g_pmOpen) poolplus::board::publishMenu(poolplus::board::Menu{});
    }
    g_pmWasKey = key;
    if (!g_pmOpen) return;
    if (keyHeld(VK_BACK) || keyHeld(VK_ESCAPE)) {
        g_pmOpen = false;
        poolplus::board::publishMenu(poolplus::board::Menu{});
        return;
    }
    Pad p = readPad();
    int dir = (keyHeld(VK_UP) || keyHeld(VK_NUMPAD8) || p.up)       ? 1
            : (keyHeld(VK_DOWN) || keyHeld(VK_NUMPAD2) || p.down)   ? 2
            : (keyHeld(VK_LEFT) || keyHeld(VK_NUMPAD4) || p.left)   ? 3
            : (keyHeld(VK_RIGHT) || keyHeld(VK_NUMPAD6) || p.right) ? 4
                                                                    : 0;
    bool act = false;
    if (dir != g_pmHeld) {
        g_pmHeld = dir;
        g_pmRepeatAt = now + 400;
        act = dir != 0;
    } else if (dir && now >= g_pmRepeatAt) {
        g_pmRepeatAt = now + 110;
        act = true;
    }
    if (act) {
        if (dir == 1) g_pmSel = (g_pmSel + kMenuCount - 1) % kMenuCount;
        if (dir == 2) g_pmSel = (g_pmSel + 1) % kMenuCount;
        if (dir == 3 || dir == 4) {
            kMenu[g_pmSel].change(dir == 4 ? 1 : -1);
            char v[24];
            kMenu[g_pmSel].show(v, sizeof(v));
            logf("menu: %s -> %s (saved in PoolPlus.ini)", kMenu[g_pmSel].label, v);
        }
    }
    poolplus::board::Menu m;
    m.open = true;
    m.rows = kMenuCount;
    m.sel = g_pmSel;
    for (int i = 0; i < kMenuCount; i++) {
        snprintf(m.label[i], sizeof(m.label[i]), "%s", kMenu[i].label);
        kMenu[i].show(m.value[i], sizeof(m.value[i]));
    }
    snprintf(m.note, sizeof(m.note), "%s", kMenu[g_pmSel].note);
    snprintf(m.keys, sizeof(m.keys), "Up/Down choose   Left/Right change   F2 close");
    poolplus::board::publishMenu(m);
}

void VISE_CALL onTick(void*, double) {
    if (!g_inv.ready()) return;
    ULONGLONG now = GetTickCount64();
    pmTick(now);  // vodkafix.5
    hudTick(now);
    // settingsTick(now): the vise-menu page is off since Pool+ 3.0.0; PoolPlus.ini alone sets difficulty etc.
    trap::tick(now);
    if (g_phase == kIdle) {
        if (now < g_nextScan) return;
        g_nextScan = now + 250;
    }
    if (!memReady(now)) {
        if (g_mem == kMemNo) nativeOnlyTick();
        return;
    }
    aimLinesTick();  // vodkafix.8
    SimRef sims[8];
    int n = listSims(sims, 8);
    if (n < 0) {
        static ULONGLONG told;
        if (now - told > 10000) {
            told = now;
            logf("memory: the game's list of pool simulations could not be read");
        }
        if (g_phase != kIdle && ++g_readFails >= 10) leave("the list of simulations is unreadable", nullptr);
        return;
    }
    if (g_phase == kIdle) idleTick(sims, n, now);
    else engagedTick(sims, n, now);
}

}  // namespace

namespace poolplus::nineball {

bool inPoolGame() { return g_host && g_phase != kIdle; }

void attach(const vise::Host& api, HMODULE module, const std::wstring& ini) {
    g_module = module;
    g_ini = ini;
    loadSettings();
    g_hudKind.clear();
    for (wchar_t ch : g_hudKindW) g_hudKind.push_back(static_cast<char>(ch));
    research::g_on = g_researchWanted;
    research::g_full = g_researchFull;
    research::g_dumps = g_researchDumps;
    research::g_probeCells = g_probeList;
    trap::g_resOn = g_trapWanted;
    trap::g_rulesOn = g_rulesWanted;
    trap::g_open8 = g_xOpen8;
    trap::g_icWanted = g_aiNine && g_aiIntercept;
    g_host = api;
    g_inv.bind(api);
    logf("loaded: mode %s, picker %s (%d s), keys 0x%02X/0x%02X, table within %.1f m, random rack %d, swap 8 and 9 %d, hud %d (%s%s%s, %.1f s), enforce %d, ai_nine %d, ai_intercept %d, rules %d, research %d%s%s; difficulty %d (seed 0x%llX), ball marker %d (%.1f s)",
         g_mode == kChoose ? "choose" : g_mode == kAlways8 ? "8" : "9", g_picker == kPickMenu ? "menu" : "dpad", g_menuMs / 1000,
         g_key8, g_key9, g_tableDist, g_randomRack, g_swap89, g_hud,
         g_hudStyle == kHudPrompt ? "prompt" : g_hudStyle == kHudHint ? "hint" : g_hudStyle == kHudBottom ? "bottom" : g_hudStyle == kHudLuau ? "luau" : "log",
         g_hudStyle == kHudLuau ? ", kind " : "", g_hudStyle == kHudLuau ? g_hudKind.c_str() : "", g_hudSeconds, g_enforce,
         g_aiNine, g_aiNine && g_aiIntercept, g_rulesWanted, g_researchWanted,
         g_researchWanted ? (g_researchDumps ? " with dumps" : ", probe lines only") : "", g_trapWanted ? ", trap 1 (hardware breakpoints on 4 pool natives)" : "",
         g_difficulty, static_cast<unsigned long long>(g_skillSeed), g_marker, g_markerMs / 1000.0f);
    if (g_rulesWanted && g_swap89) {
        g_rulesWanted = false;
        trap::g_rulesOn = false;
        logf("rules = 1 but swap_8_and_9 = 1: the rules takeover is built for the black 8 as the 8; off (set swap_8_and_9 = 0 to use it)");
    }
    if (g_rulesWanted)
        logf("rules = 1: in 9-ball games the pool script is made to play 9-ball (no groups, the 8 a normal ball, balls 10-15 off the table, "
             "turns and fouls by the 9-ball ruling while the balls move and after they stop, the game won on the 9); every write is logged as a "
             "rules: line; 8-ball games are left alone (but for the 8's group put back if a 9-ball game changed it)");
    if (g_hudStyle == kHudLuau) mailboxOpen();  // early, so the companion script finds it before the first call (and the menu its settings)
}

void VISE_CALL tick(void* user, double dt) { onTick(user, dt); }

void keys(int& key8, int& key9) {
    key8 = g_key8;
    key9 = g_key9;
}

void stop(const char* why) {
    // From a tick, where natives can be called: a game being followed is left as at its end.
    logf("off: %s", why);
    if (g_inv.ready() && g_phase != kIdle) leave(why, nullptr);
    detach();
}

void detach() {
    if (!g_host) return;
    hidClose();
    codePatch(g_cpObj, false);  // vodkafix.8: the game's aim lines as they were
    codePatch(g_cpCue, false);
    caveSet(false);
    placePatch(false, "the plugin unloads");
    trap::shutdown();
    mailboxClose();
    research::close();
    // Natives cannot be called from here, so a list that is open at this very moment stays until
    // the game closes it. It is open for a few seconds at the start of a pool game only.
    logf("unloaded%s", g_menuOpen ? " (the choice list was open)" : "");
    g_host = vise::Host(nullptr);
    g_inv = vise::game::NativeInvoker();
}

}  // namespace poolplus::nineball
