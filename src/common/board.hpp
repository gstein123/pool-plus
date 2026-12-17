// vodkafix: the scoreboard over the overhead view (Option A: a bar across the top of the screen).
// The 9-ball side fills it from its tick, the camera says whether the overhead view is up, and VISE's overlay
// draws it from its render thread (no natives there): the two share only the copy below, under a lock.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

#include <vise.h>

namespace poolplus::board {

enum Group { kOpen = 0, kSolids = 1, kStripes = 2 };

struct State {
    bool game = false;     // a pool game is being followed
    bool nine = false;     // 9-ball (else 8-ball)
    int you = kOpen;       // 8-ball: your group (solids or stripes, kept once you are on the 8)
    bool youOn8 = false, oppOn8 = false;
    int shooter = -1;      // 0 you, 1 the opponent, -1 not known
    bool on[16] = {};      // by ball number: on the table
    int nineOn = 0;        // 9-ball: the lowest ball on the table
};

inline std::mutex g_lock;
inline State g_state;
inline std::atomic<bool> g_overhead{false};  // the camera: our overhead view is the one shown
inline std::atomic<bool> g_enabled{true};    // [vodkafix] scoreboard
inline std::atomic<bool> g_hidden{false};    // the G key

inline void publish(const State& s) {
    std::lock_guard<std::mutex> l(g_lock);
    g_state = s;
}
inline void clear() {
    std::lock_guard<std::mutex> l(g_lock);
    g_state = State{};
}
inline bool showing() { return g_enabled && !g_hidden && g_overhead; }

// ---- drawing ------------------------------------------------------------------------------------------
struct Rgb { float r, g, b; };
inline constexpr Rgb kBall[9] = {{0.95f, 0.95f, 0.91f}, {0.95f, 0.76f, 0.0f},  {0.12f, 0.31f, 0.85f},
                                 {0.84f, 0.15f, 0.12f}, {0.36f, 0.16f, 0.53f}, {0.95f, 0.42f, 0.11f},
                                 {0.05f, 0.48f, 0.23f}, {0.48f, 0.12f, 0.12f}, {0.07f, 0.07f, 0.07f}};
inline constexpr Rgb kGold{0.95f, 0.76f, 0.0f};

struct Pen {
    const vise_draw_api_v1* d;
    float k;  // pixels per design pixel (the design is 1080 tall)
    void rect(float x, float y, float w, float h, Rgb c, float a, float round) const {
        d->draw_rect(d->ctx, x * k, y * k, w * k, h * k, c.r, c.g, c.b, a, round * k);
    }
    void outline(float x, float y, float w, float h, Rgb c, float a, float round, float t) const {
        d->draw_rect_outline(d->ctx, x * k, y * k, w * k, h * k, c.r, c.g, c.b, a, round * k, t * k);
    }
    void line(float x1, float y1, float x2, float y2, Rgb c, float a, float t) const {
        d->draw_line(d->ctx, x1 * k, y1 * k, x2 * k, y2 * k, c.r, c.g, c.b, a, t * k);
    }
    // Text "px" design pixels tall; returns its width in design pixels. align: VISE_TEXT_ALIGN_*.
    float text(float x, float y, const char* s, float px, Rgb c, float a, int32_t align, bool draw = true) const {
        vise_str_view_t v{s, std::strlen(s)};
        float w = 0, h = 0;
        d->measure_text(d->ctx, v, 1.0f, &w, &h);
        float scale = h > 0.5f ? px * k / h : 1.0f;
        if (draw) d->draw_text(d->ctx, x * k, y * k, v, scale, c.r, c.g, c.b, a, align);
        return w * scale / k;
    }
    float width(const char* s, float px) const { return text(0, 0, s, px, Rgb{1, 1, 1}, 0, VISE_TEXT_ALIGN_LEFT, false); }
};

inline void ball(const Pen& p, float x, float y, float size, int n, bool potted) {
    float a = potted ? 0.28f : 1.0f;
    bool stripe = n >= 9;
    Rgb c = kBall[stripe ? n - 8 : n];
    p.rect(x, y, size, size, stripe ? kBall[0] : c, a, size * 0.5f);
    if (stripe) p.rect(x + size * 0.05f, y + size * 0.17f, size * 0.9f, size * 0.66f, c, a, size * 0.3f);
    float in = size * 0.64f;
    p.rect(x + (size - in) * 0.5f, y + (size - in) * 0.5f, in, in, kBall[0], a, in * 0.5f);
    char num[4];
    sprintf_s(num, "%d", n);
    float th = n >= 10 ? size * 0.36f : size * 0.44f;  // two digits a little smaller, inside the white spot
    Rgb ink{0.05f, 0.05f, 0.05f};
    float tx = x + size * 0.5f, ty = y + (size - th) * 0.5f;
    p.text(tx - 0.35f, ty, num, th, ink, a, VISE_TEXT_ALIGN_CENTER);  // drawn twice, a hair apart: bolder
    p.text(tx + 0.35f, ty, num, th, ink, a, VISE_TEXT_ALIGN_CENTER);
    if (potted) p.line(x - 2, y + size * 0.85f, x + size + 2, y + size * 0.15f, Rgb{1.0f, 0.35f, 0.31f}, 0.95f, 2.5f);
}

// One side's box: name, a small line, seven balls. Returns its width.
inline float side(const Pen& p, float x, float y, bool draw, const char* name, const char* info, bool infoGold, int first,
                  const bool* on, bool turn, bool rightAligned) {
    const float pad = 14, ball = 32, gap = 7, nameH = 17, infoH = 13;
    float balls = 7 * ball + 6 * gap;
    float head = p.width(name, nameH) + 10 + p.width(info, infoH);
    float w = std::max(balls, head) + pad * 2;
    if (!draw) return w;
    float h = pad + nameH + 10 + ball + pad;
    if (turn) {
        p.rect(x, y, w, h, kGold, 0.08f, 12);
        p.outline(x, y, w, h, kGold, 1.0f, 12, 2);
    } else {
        p.outline(x, y, w, h, Rgb{1, 1, 1}, 0.15f, 12, 1);
    }
    Rgb white{1, 1, 1};
    Rgb infoC = infoGold ? kGold : Rgb{0.78f, 0.78f, 0.80f};
    if (!rightAligned) {
        float nw = p.text(x + pad, y + pad, name, nameH, white, 1, VISE_TEXT_ALIGN_LEFT);
        p.text(x + pad + nw + 10, y + pad + (nameH - infoH) * 0.7f, info, infoH, infoC, 1, VISE_TEXT_ALIGN_LEFT);
    } else {
        float nw = p.text(x + w - pad, y + pad, name, nameH, white, 1, VISE_TEXT_ALIGN_RIGHT);
        p.text(x + w - pad - nw - 10, y + pad + (nameH - infoH) * 0.7f, info, infoH, infoC, 1, VISE_TEXT_ALIGN_RIGHT);
    }
    float bx = x + (w - balls) * 0.5f, by = y + pad + nameH + 10;
    for (int i = 0; i < 7; i++)
        board::ball(p, bx + i * (ball + gap), by, ball, first + i, !on[first + i]);
    return w;
}

inline void draw8(const Pen& p, float W, const State& s) {
    const float top = 22, pad = 16;
    const char* turnName = s.shooter == 0 ? "YOUR SHOT" : s.shooter == 1 ? "THEIR SHOT" : "";
    int leftFirst = 1, rightFirst = 9;
    char li[128], ri[128];
    const char *ln, *rn;
    bool lTurn, rTurn, lGold;
    if (s.you == kOpen) {
        ln = "SOLIDS";
        rn = "STRIPES";
        int dl = 0, dr = 0;
        for (int i = 1; i <= 7; i++) dl += s.on[i] ? 0 : 1;
        for (int i = 9; i <= 15; i++) dr += s.on[i] ? 0 : 1;
        sprintf_s(li, "OPEN TABLE - %d DOWN", dl);
        sprintf_s(ri, "%d DOWN", dr);
        lTurn = rTurn = false;
        lGold = false;
    } else {
        bool youSolid = s.you == kSolids;
        leftFirst = youSolid ? 1 : 9;
        rightFirst = youSolid ? 9 : 1;
        int dl = 0, dr = 0;
        for (int i = 0; i < 7; i++) {
            dl += s.on[leftFirst + i] ? 0 : 1;
            dr += s.on[rightFirst + i] ? 0 : 1;
        }
        ln = "YOU";
        rn = "OPPONENT";
        if (s.youOn8) sprintf_s(li, "%s - ON THE 8", youSolid ? "SOLIDS" : "STRIPES");
        else sprintf_s(li, "%s - %d DOWN", youSolid ? "SOLIDS" : "STRIPES", dl);
        if (s.oppOn8) sprintf_s(ri, "ON THE 8 - %s", youSolid ? "STRIPES" : "SOLIDS");
        else sprintf_s(ri, "%s - %d DOWN", youSolid ? "STRIPES" : "SOLIDS", dr);
        if (s.shooter == 0) strcat_s(li, " - YOUR SHOT");
        if (s.shooter == 1) {
            char t[160];
            sprintf_s(t, "THEIR SHOT - %s", ri);
            snprintf(ri, sizeof(ri), "%s", t);
        }
        lTurn = s.shooter == 0;
        rTurn = s.shooter == 1;
        lGold = true;
    }
    float lw = side(p, 0, 0, false, ln, li, lGold, leftFirst, s.on, lTurn, false);
    float rw = side(p, 0, 0, false, rn, ri, false, rightFirst, s.on, rTurn, true);
    const float mid = 96, gap = 16;
    float total = pad + lw + gap + mid + gap + rw + pad;
    float boxH = 14 + 17 + 10 + 32 + 14;
    float x = (W - total) * 0.5f;
    p.rect(x, top, total, boxH + pad * 2, Rgb{0.047f, 0.055f, 0.07f}, 0.86f, 16);
    side(p, x + pad, top + pad, true, ln, li, lGold, leftFirst, s.on, lTurn, false);
    float mx = x + pad + lw + gap;
    ball(p, mx + (mid - 40) * 0.5f, top + pad + 4, 40, 8, !s.on[8]);
    p.text(mx + mid * 0.5f, top + pad + 52, "8-BALL", 12, Rgb{0.75f, 0.75f, 0.78f}, 1, VISE_TEXT_ALIGN_CENTER);
    if (s.you == kOpen && turnName[0])
        p.text(mx + mid * 0.5f, top + pad + 70, turnName, 12, kGold, 1, VISE_TEXT_ALIGN_CENTER);
    side(p, mx + mid + gap, top + pad, true, rn, ri, false, rightFirst, s.on, rTurn, true);
}

inline void draw9(const Pen& p, float W, const State& s) {
    const float top = 22, pad = 16, size = 34, gap = 8;
    char head[64];
    sprintf_s(head, "9-BALL - ON THE %d%s", s.nineOn, s.shooter == 0 ? " - YOUR SHOT" : s.shooter == 1 ? " - THEIR SHOT" : "");
    float balls = 9 * size + 8 * gap;
    float w = std::max(balls, p.width(head, 15)) + pad * 2;
    float h = pad + 15 + 10 + size + pad;
    float x = (W - w) * 0.5f;
    p.rect(x, top, w, h, Rgb{0.047f, 0.055f, 0.07f}, 0.86f, 16);
    if (s.shooter == 0) p.outline(x, top, w, h, kGold, 1.0f, 16, 2);
    p.text(x + w * 0.5f, top + pad, head, 15, s.shooter == 0 ? kGold : Rgb{1, 1, 1}, 1, VISE_TEXT_ALIGN_CENTER);
    float bx = x + (w - balls) * 0.5f;
    for (int n = 1; n <= 9; n++) ball(p, bx + (n - 1) * (size + gap), top + pad + 25, size, n, !s.on[n]);
}

// ---- the settings menu (vodkafix.5) ---------------------------------------------------------------------
// The 9-ball side owns the settings and the keys; it hands the overlay the rows to show.
inline constexpr int kMenuRows = 20;
struct Menu {
    bool open = false;
    int rows = 0, sel = 0;
    char label[kMenuRows][48] = {};
    char value[kMenuRows][24] = {};
    char note[192] = {};  // under the rows: what the selected row does (wrapped to two lines)
    char keys[64] = {};  // the key line at the bottom
};
inline Menu g_menu;  // under g_lock

inline void publishMenu(const Menu& m) {
    std::lock_guard<std::mutex> l(g_lock);
    g_menu = m;
}

inline void drawMenu(const Pen& p, float W, float H, const Menu& m) {
    const float w = 660, rowH = 32, pad = 20, headH = 42;
    float h = pad + headH + m.rows * rowH + 14 + 40 + 12 + 18 + pad;
    float x = 40, y = std::max(40.0f, (H - h) * 0.5f);
    Rgb white{1, 1, 1}, dim{0.72f, 0.72f, 0.75f};
    p.rect(x, y, w, h, Rgb{0.047f, 0.055f, 0.07f}, 0.92f, 16);
    p.outline(x, y, w, h, Rgb{1, 1, 1}, 0.12f, 16, 1);
    p.text(x + pad, y + pad, "POOL+ SETTINGS", 22, white, 1, VISE_TEXT_ALIGN_LEFT);
    float ry = y + pad + headH;
    for (int i = 0; i < m.rows; i++) {
        bool sel = i == m.sel;
        if (sel) {
            p.rect(x + 10, ry - 4, w - 20, rowH - 2, kGold, 0.14f, 8);
            p.outline(x + 10, ry - 4, w - 20, rowH - 2, kGold, 0.9f, 8, 1.5f);
        }
        p.text(x + pad, ry + 3, m.label[i], 17, sel ? white : dim, 1, VISE_TEXT_ALIGN_LEFT);
        char v[40];
        snprintf(v, sizeof(v), sel ? "<  %s  >" : "%s", m.value[i]);
        p.text(x + w - pad, ry + 3, v, 17, sel ? kGold : white, 1, VISE_TEXT_ALIGN_RIGHT);
        ry += rowH;
    }
    ry += 14;
    char a[192], b[192] = "";
    snprintf(a, sizeof(a), "%s", m.note);
    if (p.width(a, 14) > w - pad * 2) {  // two lines: break at the last space that fits
        size_t n = strlen(a), cut = 0;
        for (size_t i = 1; i < n; i++) {
            if (a[i] != ' ') continue;
            char t[192];
            snprintf(t, sizeof(t), "%.*s", static_cast<int>(i), a);
            if (p.width(t, 14) <= w - pad * 2) cut = i;
        }
        if (cut) {
            snprintf(b, sizeof(b), "%s", a + cut + 1);
            a[cut] = 0;
        }
    }
    p.text(x + pad, ry, a, 14, dim, 1, VISE_TEXT_ALIGN_LEFT);
    if (b[0]) p.text(x + pad, ry + 20, b, 14, dim, 1, VISE_TEXT_ALIGN_LEFT);
    ry += 40 + 12;
    p.text(x + pad, ry, m.keys, 14, kGold, 0.9f, VISE_TEXT_ALIGN_LEFT);
}

inline void VISE_CALL onHud(void*, const vise_draw_api_v1* d) {
    if (!d || d->size < sizeof(vise_draw_api_v1) || d->viewport_height < 100) return;
    State s;
    Menu m;
    {
        std::unique_lock<std::mutex> l(g_lock, std::try_to_lock);
        if (!l.owns_lock()) return;
        s = g_state;
        if (g_menu.open) m = g_menu;
    }
    Pen p{d, d->viewport_height / 1080.0f * 1.3f};  // 1.3: the first in-game look was too small to read
    float W = d->viewport_width / p.k, H = d->viewport_height / p.k;
    if (s.game && showing()) {
        if (s.nine) draw9(p, W, s);
        else draw8(p, W, s);
    }
    if (m.open) {
        Pen q{d, d->viewport_height / 1080.0f};  // the menu at 1:1 (it is big already)
        drawMenu(q, d->viewport_width / q.k, d->viewport_height / q.k, m);
    }
}

}  // namespace poolplus::board
