// Pool+: an overhead camera and 9-ball for the pool minigame, one VISE plugin (github.com/letilav0/VISE).
//
// This file only wires VISE's callbacks to the two features, which keep to their own files and state:
//   src\camera\    the overhead view at a pool table (PoolOverhead 2.1 until Pool+ 3.0), [camera] in PoolPlus.ini
//   src\nineball\  9-ball rules and the computer opponent (NineBall 1.8.0 until Pool+ 3.0), the other sections
// Each can be switched off with enabled = 0 in its section. A feature whose old plugin (PoolOverhead.asi,
// NineBall.asi) is loaded as well is switched off, so the two copies never both run.

#include "version.hpp"
#include "common/setup.hpp"
#include "camera/camera.hpp"
#include "nineball/nineball.hpp"
#include "common/board.hpp"  // vodkafix: the scoreboard

#include <cstdio>
#include <string>

namespace {

namespace setup = poolplus::setup;
namespace camera = poolplus::camera;
namespace nineball = poolplus::nineball;

HMODULE g_self;
vise::Host g_host(nullptr);
vise_handle_t g_tick{};
vise_handle_t g_hud{};
bool g_hudOn = false;
bool g_camOn, g_nineOn;
ULONGLONG g_nextCheck;
// vodkafix.9: the master switch (Ctrl+F2, [general] enabled in PoolPlus.ini). Off: every feature stops as at unload
// (the game's camera, aim lines, head string and code all as the game has them) and nothing runs until it is on again.
bool g_master = true;
bool g_masterKeyDown = false;
setup::IniPaths g_ini;
ULONGLONG g_toastUntil = 0;

void logLine(const char* s) {
    if (g_host) g_host.log(VISE_LOG_INFO, s);
}

std::string narrow(const std::wstring& w) {
    std::string s;
    for (wchar_t c : w) s.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    return s;
}

// An old copy of a feature, loaded as its own plugin: that feature of Pool+ stays off (at load, before it
// is attached) or goes off (on a tick: plugins that load after Pool+ are seen there, on the first tick).
void checkOtherCopies(bool ticking) {
    setup::OtherCopies other = setup::findOtherCopies(g_self);
    char msg[400];
    if (g_camOn && !other.camera.empty()) {
        g_camOn = false;
        sprintf_s(msg, "Pool+: WARNING: %s (the old PoolOverhead) is loaded too: Pool+'s camera is off so the two never both run. "
                  "Remove %s from plugins\\ to use Pool+'s.", narrow(other.camera).c_str(), narrow(other.camera).c_str());
        logLine(msg);
        if (ticking) camera::stop();
    }
    if (g_nineOn && !other.nineball.empty()) {
        g_nineOn = false;
        sprintf_s(msg, "Pool+: WARNING: %s (the old NineBall) is loaded too: Pool+'s 9-ball is off so the two never both run. "
                  "Remove %s (and scripts\\nineball_hud.luau) to use Pool+'s.", narrow(other.nineball).c_str(), narrow(other.nineball).c_str());
        logLine(msg);
        if (ticking) nineball::stop("the old NineBall plugin is loaded too");
    }
}

void setMaster(bool on) {
    if (on == g_master) return;
    g_master = on;
    g_toastUntil = GetTickCount64() + 2500;
    WritePrivateProfileStringW(L"general", L"enabled", on ? L"1" : L"0", g_ini.nineball.c_str());
    if (!on) {
        logLine("Pool+: master switch OFF (Ctrl+F2): every feature stopped; the game is as it is without the mod");
        if (g_camOn) camera::stop();
        if (g_nineOn) nineball::stop("the master switch is off");
        return;
    }
    logLine("Pool+: master switch ON (Ctrl+F2): the features are back");
    if (g_camOn) camera::attach(g_host, g_self, g_ini.camera);
    if (g_nineOn) nineball::attach(g_host, g_self, g_ini.nineball);
}

void VISE_CALL onHudAll(void* user, const vise_draw_api_v1* d) {
    if (g_master) poolplus::board::onHud(user, d);
    if (!d || d->size < sizeof(vise_draw_api_v1) || GetTickCount64() > g_toastUntil) return;
    poolplus::board::Pen p{d, d->viewport_height / 1080.0f};
    const char* t = g_master ? "Pool+ ON" : "Pool+ OFF  (Ctrl+F2 turns it back on)";
    float W = d->viewport_width / p.k;
    float w = p.text(0, 0, t, 30, poolplus::board::Rgb{1, 1, 1}, 1, VISE_TEXT_ALIGN_CENTER, false);
    p.rect(W * 0.5f - w * 0.5f - 20, 50, w + 40, 52, poolplus::board::Rgb{0.05f, 0.06f, 0.08f}, 0.85f, 8);
    p.text(W * 0.5f, 61, t, 30, g_master ? poolplus::board::Rgb{0.45f, 0.9f, 0.5f} : poolplus::board::Rgb{1.0f, 0.55f, 0.45f}, 1,
           VISE_TEXT_ALIGN_CENTER);
}

void VISE_CALL onTick(void* user, double dt) {
    ULONGLONG now = GetTickCount64();
    bool down = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_F2) & 0x8000);
    if (down && !g_masterKeyDown) setMaster(!g_master);
    g_masterKeyDown = down;
    if (!g_master) return;
    if (now >= g_nextCheck && (g_camOn || g_nineOn)) {
        g_nextCheck = now + 5000;
        checkOtherCopies(true);
    }
    if (g_camOn) camera::tick(user, dt);
    if (g_nineOn) nineball::tick(user, dt);
}

}  // namespace

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info) {
    const vise::Host api(host);
    if (const auto st = api.check(); st != VISE_OK) return st;
    if (g_host) return VISE_ERR_ALREADY_REGISTERED;
    if (!host->unregister_tick || !api.has_capability("script_tick")) return VISE_ERR_NOT_SUPPORTED;
    if (const auto st = vise::fill_info(info, "Pool+", POOLPLUS_VERSION, "jayem1427"); st != VISE_OK) return st;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&onTick), &g_self);
    g_host = api;

    setup::IniPaths ini = setup::prepareIni(g_self, logLine);
    g_ini = ini;
    g_master = GetPrivateProfileIntW(L"general", L"enabled", 1, ini.nineball.c_str()) != 0;
    g_camOn = GetPrivateProfileIntW(L"camera", L"enabled", 1, ini.camera.c_str()) != 0;
    g_nineOn = GetPrivateProfileIntW(L"nineball", L"enabled", 1, ini.nineball.c_str()) != 0;
    setup::OtherCopies other = setup::findOtherCopies(g_self);
    std::string camWhy = !g_camOn ? " (enabled = 0)" : !other.camera.empty() ? " (" + narrow(other.camera) + " is loaded)" : "";
    std::string nineWhy = !g_nineOn ? " (enabled = 0)" : !other.nineball.empty() ? " (" + narrow(other.nineball) + " is loaded)" : "";
    char msg[400];
    sprintf_s(msg, "Pool+ %s loaded: camera %s%s, 9-ball %s%s", POOLPLUS_VERSION, g_camOn && other.camera.empty() ? "on" : "off",
              camWhy.c_str(), g_nineOn && other.nineball.empty() ? "on" : "off", nineWhy.c_str());
    logLine(msg);
    checkOtherCopies(false);  // the warnings; such a feature is not attached

    if (!g_master) logLine("Pool+: master switch is OFF ([general] enabled = 0): nothing runs until Ctrl+F2");
    if (g_camOn && g_master) camera::attach(api, g_self, ini.camera);
    if (g_nineOn && g_master) nineball::attach(api, g_self, ini.nineball);
    if (g_camOn && g_nineOn) {
        int k8 = 0, k9 = 0, kc = camera::key();
        nineball::keys(k8, k9);
        if (kc != 0 && (kc == k8 || kc == k9)) {
            sprintf_s(msg, "Pool+: WARNING: [camera] key 0x%02X is also a 9-ball key ([game] key_8ball 0x%02X, key_9ball 0x%02X): "
                      "one press does both; give one of them another key in PoolPlus.ini", kc, k8, k9);
            logLine(msg);
        }
    }
    if (const auto st = api.register_tick(onTick, nullptr, &g_tick); st != VISE_OK) {
        camera::detach();
        nineball::detach();
        g_host = vise::Host(nullptr);
        return st;
    }
    // vodkafix: the scoreboard over the overhead view, drawn by VISE's overlay
    if (g_nineOn && g_camOn) {  // vodkafix.9: also the master switch's ON / OFF notice
        if (!api.has_overlay_draw()) {
            logLine("Pool+: scoreboard: this VISE has no overlay drawing (overlay_draw): no scoreboard");
        } else if (const auto st = api.register_hud(onHudAll, nullptr, &g_hud); st == VISE_OK) {
            g_hudOn = true;
            logLine("Pool+: scoreboard: on (shown over the overhead view; G hides / shows it)");
        } else {
            sprintf_s(msg, "Pool+: scoreboard: VISE refused the overlay callback (status %d): no scoreboard", static_cast<int>(st));
            logLine(msg);
        }
    }
    return VISE_OK;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host) {
    if (g_host.get() != host) return;
    (void)g_host.unregister_tick(g_tick);
    if (g_hudOn) (void)g_host.unregister_hud(g_hud);
    g_hudOn = false;
    camera::detach();
    nineball::detach();
    logLine("Pool+: unloaded");
    g_host = vise::Host(nullptr);
}
