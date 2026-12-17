// Pool+ 9-ball: hardware breakpoints on four pool natives. Included by nineball.cpp after research.hpp.
//
// Two users, each behind its own ini switch:
//   * research ([research] trap = 1): "catch the pool script in the act". Notes every distinct script
//     position that calls one of the four natives (caller files), dumps the calling program once (its
//     whole bytecode, for tools\nbresearch.py), and watches the pool script's own state: the object the
//     calling function works on (its first argument), what that points to, and the run state's statics,
//     snapshotted at the plugin's events (shot start, ruling, cue ball moved, game end) and diffed
//     (watch.txt).
//   * the opponent's shot ([nineball] ai_intercept = 1, with ai_nine): when the pool script calls
//     MISC::_HIT_POOL_CUE_BALL for the computer and its line does not reach the lowest ball first, the
//     call's heading and power are replaced by the plugin's plan before the handler reads them, so the
//     computer plays the 9-ball shot from its first frame (src\intercept.hpp decides).
//
// How: the debug registers DR0-DR3 of every thread of the process are set (Get/SetThreadContext from a
// short-lived worker thread) to the four handlers; no code is patched. A vectored exception handler
// answers each hit. It reads; the only memory it writes are the heading, power and strike offset cells of
// one MISC::_HIT_POOL_CUE_BALL call (the arguments the script passes, on the script's value stack), and
// only after the checks in intercept() hold. Anything unexpected and it stands down for the session.

#include <tlhelp32.h>

namespace trap {

struct Target {
    const char* name;
    uintptr_t rva;  // the native's handler (research.hpp kPoolNatives; build 1.0.2.1)
};
const Target kTargets[4] = {
    {"HIT_POOL_CUE_BALL", 0x03E891B0},
    {"STAT_POOL_GAME_ENDED", 0x04464590},
    {"GET_BALL_FIRST_CONTACT_EVENT", 0x03E84D40},
    {"GET_NUMBER_OF_BALL_CUSHION_HITS", 0x03E86940},
};
constexpr int kSlots = 4;
constexpr int kRing = 48;          // distinct callers recorded per session
constexpr LONG kMaxHits = 200000;  // after this many hits, a thread that hits drops its breakpoints
constexpr int kStackWords = 32;
constexpr int kChain = 8;
constexpr ULONG64 kOurDr7 = 0x55;  // L0..L3; RW/LEN 00 = execute, 1 byte
constexpr ULONG64 kSlotDr7Mask = 0xFFFF00FFull;
constexpr uint32_t kPoolProgram = 0x9EDAAB12;  // the pool rules (1.4.0 trap)

// The interpreter (game+0x3DE2550, docs\game-notes.md). Run state: +0x08 thread, +0x18 statics of the
// running program instance, +0x20 the program object they belong to, +0x48 call frame, +0x90 top of the
// value stack. Call frame: +0x00 ip, +0x08 program, +0x10 the function's argument cells, +0x18 its locals.
// The native call (handler 139) passes the handler a context { u64* args, u64* rets, i32 argc, i32 retc }.
constexpr uint64_t kRunThread = 0x08, kRunStatics = 0x18, kRunStaticsOwner = 0x20, kRunFrame = 0x48, kRunTop = 0x90;
constexpr uint64_t kFrameIp = 0x00, kFrameProgram = 0x08, kFrameArgs = 0x10, kFrameLocals = 0x18;
constexpr size_t kRunCopy = 0xA0, kFrameCopy = 0x38;
constexpr int kGprCount = 16;
const char* const kGprName[kGprCount] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                         "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};
const int kStateRegs[] = {5, 3, 6, 7, 12, 13, 14, 15};  // rbp first (the interpreter keeps it there)

// The code the intercept relies on, byte for byte (build 1.0.2.1).
const Sig kIcSigs[] = {
    // MISC::_HIT_POOL_CUE_BALL's handler: the context in rcx, the check on its argc
    {0x03E891B0, 15, {0x56, 0x57, 0x48, 0x83, 0xEC, 0x58, 0x83, 0x79, 0x10, 0x00, 0x48, 0x89, 0xCE, 0x78, 0x58}},
    // ... where it reads its arguments: power from cell 2, heading from cell 1, the sim from cell 0
    {0x03E891F3, 12, {0xC5, 0xFA, 0x10, 0x50, 0x10, 0xC5, 0xFA, 0x10, 0x48, 0x08, 0x8B, 0x08}},
    // the interpreter's native call: handler RVA, argc, retc from the operands
    {0x03DE7411, 20, {0x44, 0x0F, 0xB6, 0x74, 0x24, 0x34, 0x0F, 0xB6, 0x5C, 0x24, 0x35, 0x44, 0x8B, 0x7C, 0x24, 0x30, 0x4C, 0x8D, 0x66, 0xFE}},
    // ... the context on its stack, the call
    {0x03DE7503, 14, {0x48, 0x8D, 0x8C, 0x24, 0xA8, 0x00, 0x00, 0x00, 0xC5, 0xF8, 0x77, 0x41, 0xFF, 0xD7}},
    // a function's argument cells at frame +0x10, the value stack top at run state +0x90
    {0x03DE538E, 15, {0x48, 0x8B, 0x45, 0x48, 0x48, 0x8B, 0x8D, 0x90, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x40, 0x10}},
};

// What the handler found about its caller (plain data).
struct RunInfo {
    int reg = -1;  // -1: no register holds a script run state
    uint64_t run = 0, thread = 0, frame = 0, ip = 0, program = 0, code = 0, args = 0, self = 0, statics = 0, staticsOwner = 0, top = 0;
    uint32_t hash = 0;
};
struct NativeCtx {
    bool ok = false;
    uint64_t addr = 0, args = 0, rets = 0;
    int32_t argc = 0, retc = 0;
    uint64_t cell[8] = {};
};

struct Hit {
    volatile LONG ready;
    int slot;
    DWORD tid;
    uint64_t rip;
    uint64_t gpr[kGprCount];
    uint64_t chain[kChain];
    int nChain;
    int unwound;
    uint64_t stack[kStackWords];
    RunInfo ri;
    NativeCtx nc;
    BYTE run[kRunCopy];
    BYTE frame[kFrameCopy];
    uint64_t fargs[8];  // the calling function's argument cells
    BYTE window[64];    // bytecode from ip - 16
    int haveWindow, haveRun, haveFrame;
};

// Every hit by a script (research): what the state watch and the log need.
struct Ev {
    volatile LONG seq;
    int slot;
    ULONGLONG ms;
    RunInfo ri;
    NativeCtx nc;
};
constexpr int kEvRing = 1024;

// One decision of the intercept.
struct IcRecord {
    ULONGLONG ms;
    int verdict;          // nb::IcVerdict
    bool checked;         // the call passed the structure checks
    const char* why;      // why it was left alone (or "replaced")
    int theirs, sim;
    float heading, power, off[2];
    float newHeading, newPower;
    int target;
    uint64_t ip, code;
};
constexpr int kIcRing = 16;

// ---- shared with the exception handler (plain data only) --------------------------------------------
volatile LONG g_armed;
bool g_resOn, g_icWanted;      // the ini: [research] trap = 1; [nineball] ai_intercept with ai_nine
volatile LONG g_icOn;          // the intercept may act (its code checks passed)
uint64_t g_addr[kSlots];
uint64_t g_threads[64];
volatile LONG g_nThreads;
volatile LONG g_hits, g_slotHits[kSlots];
volatile LONG64 g_seen[kRing * 2];
Hit g_ring[kRing];
volatile LONG g_ringHead;
Ev g_ev[kEvRing];
volatile LONG g_evHead;
IcRecord g_ic[kIcRing];
volatile LONG g_icHead;
volatile DWORD g_ownTid;       // the plugin's own MISC::_HIT_POOL_CUE_BALL call runs on this thread: left alone
struct PlanBox {
    volatile LONG seq;         // odd while the tick writes
    nb::InterceptPlan plan;
    uint64_t simPtr;
};
PlanBox g_plan;

bool vrd(uint64_t a, void* out, size_t n) {
    if (a < 0x10000 || a > 0x7FFFFFFFFFFFull) return false;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(a), out, n, &got) && got == n;
}

// Walks the caller chain from the exception context: the image's unwind data where there is some,
// else the return address on top of the stack. Guarded.
int walk(const CONTEXT* from, uint64_t* out, int cap, int* unwound) {
    static_assert(sizeof(CONTEXT) < 4096, "on the stack");
    CONTEXT ctx;
    memcpy(&ctx, from, sizeof(ctx));
    int n = 0;
    *unwound = 0;
    __try {
        for (int i = 0; i < cap + 1; i++) {
            DWORD64 imageBase = 0;
            PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
            if (fe) {
                PVOID handlerData = nullptr;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fe, &ctx, &handlerData, &establisher, nullptr);
                (*unwound)++;
            } else {
                uint64_t ret = 0;
                if (!vrd(ctx.Rsp, &ret, 8)) break;
                ctx.Rip = ret;
                ctx.Rsp += 8;
            }
            if (ctx.Rip < 0x10000) break;
            if (n < cap) out[n++] = ctx.Rip;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}

// Distinct callers. A script's native calls all return to the same place in the interpreter, so a
// script caller is told apart by its bytecode position. (1.4.0 keyed on the return address, with a slot
// mask that let two natives share a key: STAT_POOL_GAME_ENDED's caller was never written.)
bool seenBefore(int slot, uint64_t where) {
    LONG64 key = static_cast<LONG64>((where << 3) | (static_cast<uint64_t>(slot) << 1) | 1);
    for (int i = 0; i < kRing * 2; i++) {
        LONG64 v = g_seen[i];
        if (v == key) return true;
        if (v == 0) {
            LONG64 was = InterlockedCompareExchange64(&g_seen[i], key, 0);
            if (was == 0) return false;
            if (was == key) return true;
        }
    }
    return true;  // full: treat as seen
}

void findRun(const DWORD64* regs, RunInfo& ri) {
    LONG nt = g_nThreads;
    for (int r : kStateRegs) {
        uint64_t th = 0;
        if (!vrd(regs[r] + kRunThread, &th, 8) || !th) continue;
        bool known = false;
        for (LONG i = 0; i < nt && i < 64; i++) known = known || g_threads[i] == th;
        if (!known) continue;
        ri.reg = r;
        ri.run = regs[r];
        ri.thread = th;
        vrd(ri.run + kRunFrame, &ri.frame, 8);
        vrd(ri.run + kRunStatics, &ri.statics, 8);
        vrd(ri.run + kRunStaticsOwner, &ri.staticsOwner, 8);
        vrd(ri.run + kRunTop, &ri.top, 8);
        vrd(ri.frame + kFrameIp, &ri.ip, 8);
        vrd(ri.frame + kFrameProgram, &ri.program, 8);
        vrd(ri.frame + kFrameArgs, &ri.args, 8);
        vrd(ri.args, &ri.self, 8);
        vrd(ri.program + research::kProgHash, &ri.hash, 4);
        vrd(ri.program + research::kProgCode, &ri.code, 8);
        return;
    }
}

void readCtx(uint64_t addr, NativeCtx& nc) {
    BYTE h[0x18];
    nc.addr = addr;
    if (!vrd(addr, h, sizeof(h))) return;
    memcpy(&nc.args, h, 8);
    memcpy(&nc.rets, h + 8, 8);
    memcpy(&nc.argc, h + 0x10, 4);
    memcpy(&nc.retc, h + 0x14, 4);
    if (nc.argc < 0 || nc.argc > 32 || nc.retc < 0 || nc.retc > 32) return;
    int n = nc.argc < 8 ? nc.argc : 8;
    nc.ok = n == 0 || vrd(nc.args, nc.cell, n * 8ull);
}

bool readPlan(nb::InterceptPlan& out, uint64_t& simPtr) {
    for (int i = 0; i < 4; i++) {
        LONG s = g_plan.seq;
        if (s & 1) continue;
        MemoryBarrier();
        out = g_plan.plan;
        simPtr = g_plan.simPtr;
        MemoryBarrier();
        if (g_plan.seq == s) return true;
    }
    return false;
}

// The only write: heading, power and strike offset of one MISC::_HIT_POOL_CUE_BALL call's arguments.
bool writeShot(uint64_t args, float heading, float power) {
    __try {
        *reinterpret_cast<volatile float*>(args + 8) = heading;
        *reinterpret_cast<volatile float*>(args + 0x10) = power;
        *reinterpret_cast<volatile uint64_t*>(args + 0x18) = 0;  // strike offset 0/0: the aim assumes no spin
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// At MISC::_HIT_POOL_CUE_BALL's first instruction, on the script's thread. Every check must hold:
// a script run state; the pool program; the instruction at the script's ip is a native call of this
// handler with 6 argument cells and no return; the handler's context says the same and its arguments are
// the top 6 cells of that script's value stack; the plan's table exists and stands as planned.
void intercept(const RunInfo& ri, const NativeCtx& nc) {
    if (GetCurrentThreadId() == g_ownTid) return;  // the plugin's own call (the fallback): not the game's
    IcRecord r{};
    r.ms = GetTickCount64();
    r.verdict = nb::kIcLeave;
    r.theirs = -1;
    r.sim = -1;
    r.target = -1;
    r.ip = ri.ip;
    r.code = ri.code;
    const char* why = nullptr;
    if (ri.reg < 0) why = "not called by a script";
    else if (ri.hash != kPoolProgram) why = "not the pool program";
    else {
        BYTE ins[10];
        nb::bc::NativeCall n;
        if (vrd(ri.ip, ins, sizeof(ins))) n = nb::bc::nativeAt(ins);
        if (!n.ok || n.rva != kTargets[0].rva || n.args != 6 || n.rets != 0) why = "the script's instruction is not this native call";
    }
    if (!why && (!nc.ok || nc.argc != 6 || nc.retc != 0)) why = "the call's context does not have 6 arguments";
    if (!why && nc.args + 6 * 8 != ri.top && nc.args + 5 * 8 != ri.top) why = "the arguments are not on the script's value stack";
    if (!why) {
        r.sim = static_cast<int32_t>(nc.cell[0]);
        memcpy(&r.heading, &nc.cell[1], 4);
        memcpy(&r.power, &nc.cell[2], 4);
        memcpy(r.off, &nc.cell[3], 8);
    }
    nb::InterceptPlan p;
    uint64_t simPtr = 0;
    if (!readPlan(p, simPtr)) p.valid = false;
    r.target = p.valid ? p.lowest : -1;
    nb::ShotTable now;
    bool cue = false;
    if (!why && p.valid) {
        BYTE balls[nb::kBalls * 0x80];
        int32_t id = -1;
        BYTE cueByte = 0;
        if (!vrd(simPtr + kSimBalls, balls, sizeof(balls)) || !vrd(simPtr + kSimTail + kTailId, &id, 4) ||
            !vrd(simPtr + kSimTail + kTailCue, &cueByte, 1))
            why = "the table could not be read";
        else if (id != p.sim) why = "the plan's table is gone";
        else {
            cue = cueByte != 0;
            for (int i = 0; i < nb::kBalls; i++) {
                memcpy(&now.pos[i].x, balls + i * 0x80 + kBallPos, 4);
                memcpy(&now.pos[i].y, balls + i * 0x80 + kBallPos + 4, 4);
                now.on[i] = balls[i * 0x80 + kBallOn] == 1;
            }
        }
    }
    r.checked = why == nullptr;
    if (why) {
        r.why = why;
    } else {
        nb::IcDecision d = nb::interceptDecide(p, r.sim, r.heading, r.power, now, cue);
        r.verdict = d.verdict;
        r.why = d.why;
        r.theirs = d.theirs;
        if (d.verdict == nb::kIcReplace) {
            if (writeShot(nc.args, p.heading, p.power)) {
                r.newHeading = p.heading;
                r.newPower = p.power;
            } else {
                r.verdict = nb::kIcLeave;
                r.why = "the arguments could not be written";
            }
        }
    }
    LONG idx = InterlockedIncrement(&g_icHead) - 1;
    g_ic[idx & (kIcRing - 1)] = r;
}

// ---- the rules takeover (1.6.0, [rules] rules = 1): the base writes at each hit -------------------------------
// At MISC::_HIT_POOL_CUE_BALL by the pool program in a 9-ball game (the tick says so through g_rulesNine), before
// the shot moves a ball: the program's code is checked against nb::take::kSigs (once per code start), the game is
// read from the hitting player (nb::take::readView checks its layout), and the base cells are written
// (nb::take::planBase): both groups open, bit 18, ball 8 down and not "on the 8", 10-15 off the table. Each write is
// a compare-and-swap from the value just read. The tick logs every record.
struct RulesRec {
    ULONGLONG ms;
    bool ok;               // the checks held (the writes below were tried)
    const char* why;       // why not
    char detail[160];
    uint64_t self, game, code;
    bool eight;            // 1.7.1: a hit in a game that is not a 9-ball game (only the ball 8 group put back)
    nb::take::View v;      // the objects as read before the writes (1.7.0: logged at the hit)
    int nWrites;
    nb::take::Write writes[nb::take::kMaxBaseWrites];
    bool done[nb::take::kMaxBaseWrites];
    uint32_t found[nb::take::kMaxBaseWrites];  // the value the cell held (a failed compare-and-swap: not `was`)
};
constexpr int kRulesRing = 16;
bool g_rulesOn;                 // the ini: [rules] rules = 1
volatile LONG g_rulesNine;      // the tick: this is a 9-ball game the takeover may act in
volatile uint64_t g_rules8Group; // 1.7.1: the ball 8 group cell this session set "solids" (0 none, or put back)
uint64_t g_rulesCodeOk;         // the code start whose signatures matched (0 none yet)
uint64_t g_rulesCodeBad;        // ... or did not
int g_rulesBadSig = -1;
// vodkafix: open table after the break in 8-ball ([vodkafix] open_table_8ball). At the break's hit (both groups
// open, all fifteen object balls "on the table") bit 18 is set, so the script gives out no groups on the break; at
// the next hit it is cleared again, so the first legal pot after the break decides the groups. 0 before the break,
// 1 bit 18 set by us for the break, 2 done for this game. Reset by the tick when a game ends or is racked again.
bool g_open8;
volatile LONG g_open8State;
RulesRec g_rr[kRulesRing];
volatile LONG g_rrHead;
LONG g_rrRead;

// One cell, compare-and-swap from `was` to `now`. False: it held another value (in *found), or it could not be
// written (*found = 0xFFFFFFFF ... and the caller says so from the address check below).
bool rulesPut(uint64_t a, int width, uint32_t was, uint32_t now, uint32_t* found = nullptr) {
    uint32_t dummy;
    if (!found) found = &dummy;
    *found = 0xFFFFFFFFu;
    if (a < 0x10000 || a > 0x7FFFFFFFFFFFull) return false;
    __try {
        if (width == 1) {
            uint8_t old = static_cast<uint8_t>(_InterlockedCompareExchange8(reinterpret_cast<volatile char*>(a), static_cast<char>(now),
                                                                             static_cast<char>(was)));
            *found = old;
            return old == static_cast<uint8_t>(was);
        }
        uint32_t old = static_cast<uint32_t>(InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(a), static_cast<LONG>(now),
                                                                        static_cast<LONG>(was)));
        *found = old;
        return old == was;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

auto g_vrdFn = [](uint64_t a, void* out, size_t n) { return vrd(a, out, n); };

// The signatures of the program at `code`. -1 all match; else the first that does not.
int rulesCode(uint64_t code) {
    if (code && code == g_rulesCodeOk) return -1;
    if (code && code == g_rulesCodeBad) return g_rulesBadSig;
    int bad = nb::take::checkCode(g_vrdFn, code);
    if (bad < 0) g_rulesCodeOk = code;
    else {
        g_rulesCodeBad = code;
        g_rulesBadSig = bad;
    }
    return bad;
}

void rulesAtHit(const RunInfo& ri, bool nine) {
    RulesRec r{};
    r.eight = !nine;
    r.ms = GetTickCount64();
    r.self = ri.self;
    r.code = ri.code;
    r.why = nullptr;
    if (ri.reg < 0) r.why = "not called by a script";
    else if (ri.hash != nb::take::kPoolProgram) r.why = "not the pool program";
    else {
        int bad = rulesCode(ri.code);
        if (bad >= 0) {
            r.why = "the pool program's code differs from build 1.0.2.1";
            sprintf_s(r.detail, "signature '%s' at code+0x%X", nb::take::kSigs[bad].what, nb::take::kSigs[bad].off);
        }
    }
    nb::take::View& v = r.v;
    if (!r.why) r.why = nb::take::readView(g_vrdFn, ri.self, v, r.detail, sizeof(r.detail));
    r.game = v.game;
    r.ok = r.why == nullptr;
    if (r.ok && !nine) {
        if (nb::take::planRestore8(v, g_rules8Group, r.writes[0])) {
            r.nWrites = 1;
            r.done[0] = rulesPut(r.writes[0].addr, r.writes[0].width, r.writes[0].was, r.writes[0].now, &r.found[0]);
        }
        if (g_open8 && r.nWrites < nb::take::kMaxBaseWrites) {
            bool allOn = true;
            for (int slot = 1; slot < nb::kBalls; slot++) allOn = allOn && v.ball[slot].state == nb::take::kOnTable;
            bool bothOpen = v.group[0] == nb::take::kOpen && v.group[1] == nb::take::kOpen;
            LONG st = g_open8State;
            uint64_t at = v.game + nb::take::kGameFlags;
            int k = r.nWrites;
            if (st == 0 && allOn && bothOpen && !(v.flags & nb::take::kGroupsOut)) {
                r.writes[k] = nb::take::Write{at, 4, v.flags, v.flags | nb::take::kGroupsOut, "open table: bit 18 set for the break (no groups from it)"};
                r.done[k] = rulesPut(at, 4, v.flags, v.flags | nb::take::kGroupsOut, &r.found[k]);
                r.nWrites++;
                if (r.done[k]) g_open8State = 1;
            } else if (st == 1) {
                // the shot after the break: groups may be given out again (whatever the cell holds now)
                if (v.flags & nb::take::kGroupsOut) {
                    r.writes[k] = nb::take::Write{at, 4, v.flags, v.flags & ~nb::take::kGroupsOut, "open table: bit 18 cleared after the break"};
                    r.done[k] = rulesPut(at, 4, v.flags, v.flags & ~nb::take::kGroupsOut, &r.found[k]);
                    r.nWrites++;
                }
                g_open8State = 2;
            } else if (st == 0 && !allOn) {
                g_open8State = 2;  // we came in after the break: leave this game alone
            }
        }
    } else if (r.ok) {
        r.nWrites = nb::take::planBase(v, r.writes, nb::take::kMaxBaseWrites);
        for (int i = 0; i < r.nWrites; i++)
            r.done[i] = rulesPut(r.writes[i].addr, r.writes[i].width, r.writes[i].was, r.writes[i].now, &r.found[i]);
    }
    LONG idx = InterlockedIncrement(&g_rrHead) - 1;
    g_rr[idx & (kRulesRing - 1)] = r;
}

// The records since the last call (oldest first).
int rulesDrain(RulesRec* out, int room) {
    LONG head = g_rrHead;
    if (head - g_rrRead > kRulesRing) g_rrRead = head - kRulesRing;
    int n = 0;
    while (g_rrRead < head && n < room) out[n++] = g_rr[g_rrRead++ & (kRulesRing - 1)];
    return n;
}

LONG CALLBACK onException(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = ep->ContextRecord;
    int slot = -1;
    for (int s = 0; s < kSlots; s++)
        if (g_addr[s] && c->Rip == g_addr[s]) slot = s;
    if (slot < 0) return EXCEPTION_CONTINUE_SEARCH;  // not ours (another breakpoint or a single step)
    c->Dr6 &= ~0xFull;
    c->EFlags |= 0x10000;  // RF: the instruction runs without hitting again
    if (!g_armed) {
        // A breakpoint left behind (taken off everywhere else, or a worker that ran late): off for this thread.
        c->Dr7 &= ~kSlotDr7Mask;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    LONG n = InterlockedIncrement(&g_hits);
    InterlockedIncrement(&g_slotHits[slot]);
    if (n > kMaxHits) {
        c->Dr7 &= ~kSlotDr7Mask;  // this thread stops hitting
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    const DWORD64 regs[kGprCount] = {c->Rax, c->Rcx, c->Rdx, c->Rbx, c->Rsp, c->Rbp, c->Rsi, c->Rdi,
                                     c->R8,  c->R9,  c->R10, c->R11, c->R12, c->R13, c->R14, c->R15};
    RunInfo ri;
    findRun(regs, ri);
    NativeCtx nc;
    readCtx(c->Rcx, nc);  // each of the four handlers takes its context in rcx
    if ((g_resOn || g_rulesOn) && ri.reg >= 0) {
        LONG e = InterlockedIncrement(&g_evHead) - 1;
        Ev& ev = g_ev[e & (kEvRing - 1)];
        ev.seq = 0;
        MemoryBarrier();
        ev.slot = slot;
        ev.ms = GetTickCount64();
        ev.ri = ri;
        ev.nc = nc;
        MemoryBarrier();
        ev.seq = e + 1;
    }
    if (slot == 0 && g_icOn) intercept(ri, nc);  // after the event: the event keeps the script's own arguments
    // The plugin's own call (the 1.4 way, nativeHit) is not the script's hit: leave it to the takeover,
    // as intercept() does, or the takeover stands down on it ("not called by a script").
    if (slot == 0 && g_rulesOn && GetCurrentThreadId() != g_ownTid) rulesAtHit(ri, g_rulesNine != 0);
    if (!g_resOn) return EXCEPTION_CONTINUE_EXECUTION;
    uint64_t caller = 0;
    vrd(c->Rsp, &caller, 8);
    if (seenBefore(slot, ri.reg >= 0 ? ri.ip : caller)) return EXCEPTION_CONTINUE_EXECUTION;
    LONG idx = InterlockedIncrement(&g_ringHead) - 1;
    if (idx < 0 || idx >= kRing) return EXCEPTION_CONTINUE_EXECUTION;
    Hit& h = g_ring[idx];
    h.slot = slot;
    h.tid = GetCurrentThreadId();
    h.rip = c->Rip;
    for (int i = 0; i < kGprCount; i++) h.gpr[i] = regs[i];
    h.nChain = walk(c, h.chain, kChain, &h.unwound);
    for (int i = 0; i < kStackWords; i++)
        if (!vrd(c->Rsp + i * 8ull, &h.stack[i], 8)) h.stack[i] = 0;
    h.ri = ri;
    h.nc = nc;
    if (ri.reg >= 0) {
        h.haveRun = vrd(ri.run, h.run, sizeof(h.run));
        h.haveFrame = vrd(ri.frame, h.frame, sizeof(h.frame));
        for (int i = 0; i < 8; i++)
            if (!vrd(ri.args + i * 8ull, &h.fargs[i], 8)) h.fargs[i] = 0;
        h.haveWindow = vrd(ri.ip - 16, h.window, sizeof(h.window));
    }
    MemoryBarrier();
    h.ready = 1;
    return EXCEPTION_CONTINUE_EXECUTION;
}

// ---- the tick side --------------------------------------------------------------------------------------
int g_state;          // 0 not armed, 1 armed, 2 off for the session
PVOID g_veh;
bool g_pinned;
int g_processed;
ULONGLONG g_armedAt;
int g_rearms;
std::wstring g_dir;
bool g_dirTried;
LONG g_evRead, g_icRead;
LONG g_evDropped;
uint32_t g_playerPed;  // PLAYER_PED_ID as the tick last saw it (for the log)

struct Job {
    bool set;
    int changed, already, conflicts, failed, threads;
};
Job g_job;  // static: a worker that outlives its wait still has it

DWORD WINAPI worker(LPVOID) {
    Job& j = g_job;
    const DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        j.failed = -1;
        return 1;
    }
    THREADENTRY32 te;
    te.dwSize = sizeof(te);
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
        j.threads++;
        HANDLE h = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!h) {
            j.failed++;
            continue;
        }
        if (SuspendThread(h) == static_cast<DWORD>(-1)) {
            CloseHandle(h);
            j.failed++;
            continue;
        }
        alignas(16) CONTEXT ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        if (GetThreadContext(h, &ctx)) {
            bool ours = ctx.Dr0 == g_addr[0] && ctx.Dr1 == g_addr[1] && ctx.Dr2 == g_addr[2] && ctx.Dr3 == g_addr[3];
            bool used = (ctx.Dr7 & 0xFF) != 0;
            if (j.set) {
                if (used && !ours) {
                    j.conflicts++;  // someone else's breakpoints: left alone
                } else if (ours && (ctx.Dr7 & kOurDr7) == kOurDr7) {
                    j.already++;
                } else {
                    ctx.Dr0 = g_addr[0];
                    ctx.Dr1 = g_addr[1];
                    ctx.Dr2 = g_addr[2];
                    ctx.Dr3 = g_addr[3];
                    ctx.Dr6 = 0;
                    ctx.Dr7 = (ctx.Dr7 & ~kSlotDr7Mask) | kOurDr7;
                    ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
                    if (SetThreadContext(h, &ctx)) j.changed++;
                    else j.failed++;
                }
            } else if (ours) {
                ctx.Dr0 = ctx.Dr1 = ctx.Dr2 = ctx.Dr3 = 0;
                ctx.Dr6 = 0;
                ctx.Dr7 &= ~kSlotDr7Mask;
                ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
                if (SetThreadContext(h, &ctx)) j.changed++;
                else j.failed++;
            }
        } else {
            j.failed++;
        }
        ResumeThread(h);
        CloseHandle(h);
    }
    CloseHandle(snap);
    return 0;
}

// Runs the worker and waits for it. False: it did not finish in time (it may still be running).
bool runJob(bool set) {
    g_job = Job{};
    g_job.set = set;
    HANDLE h = CreateThread(nullptr, 64 * 1024, worker, nullptr, 0, nullptr);
    if (!h) return false;
    DWORD w = WaitForSingleObject(h, 5000);
    CloseHandle(h);
    return w == WAIT_OBJECT_0 && g_job.failed >= 0;
}

std::string where(uint64_t a) {
    char s[160];
    if (a >= g_base && a < g_base + kImageSize) {
        sprintf_s(s, "game+0x%llX", static_cast<unsigned long long>(a - g_base));
        return s;
    }
    HMODULE m = nullptr;
    if (a > 0x10000 && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                          reinterpret_cast<LPCWSTR>(a), &m) && m) {
        wchar_t path[MAX_PATH];
        DWORD n = GetModuleFileNameW(m, path, MAX_PATH);
        const wchar_t* base = path;
        for (DWORD i = 0; i < n; i++)
            if (path[i] == L'\\' || path[i] == L'/') base = path + i + 1;
        sprintf_s(s, "%ls+0x%llX", base, static_cast<unsigned long long>(a - reinterpret_cast<uintptr_t>(m)));
        return s;
    }
    sprintf_s(s, "0x%llX", static_cast<unsigned long long>(a));
    return s;
}

void refreshThreads() {
    research::Thread th[64];
    int n = research::listThreadObjects(th, 64);
    if (n < 0) n = 0;
    g_nThreads = 0;
    MemoryBarrier();
    for (int i = 0; i < n; i++) g_threads[i] = th[i].ptr;
    MemoryBarrier();
    g_nThreads = n;
}

void standDown(const char* why) {
    logf("trap: %s: off for this session", why);
    g_armed = 0;
    g_icOn = 0;
    if (g_state == 1) runJob(false);
    g_state = 2;
}

bool checkTargets() {
    for (int s = 0; s < kSlots; s++) {
        BYTE b[17];
        uintptr_t a = g_base + kTargets[s].rva;
        if (!rd(a - 1, b, sizeof(b))) return false;
        // a function start: padding (int3 / ret / nop) before it, an instruction at it
        bool pad = b[0] == 0xCC || b[0] == 0xC3 || b[0] == 0x90;
        if (!pad || b[1] == 0xCC || b[1] == 0x00) {
            logf("trap: %s at game+0x%llX does not look like a function start (%02X | %02X %02X %02X %02X)", kTargets[s].name,
                 static_cast<unsigned long long>(kTargets[s].rva), b[0], b[1], b[2], b[3], b[4]);
            return false;
        }
        g_addr[s] = a;
    }
    return true;
}

bool wanted() { return g_resOn || g_icWanted || g_rulesOn; }

void arm(const char* when) {
    if (!wanted() || g_state == 2 || g_mem != kMemOk || !g_base) return;
    if (g_state == 0) {
        // The script runtime layout it reads (threads, run state) is research mode's: the same code checks.
        for (const auto& sig : research::kSigs) {
            BYTE b[36];
            if (!rd(g_base + sig.rva, b, sig.n) || memcmp(b, sig.bytes, sig.n) != 0) {
                g_state = 2;
                logf("trap: a script runtime code check differs from build 1.0.2.1: off for this session");
                return;
            }
        }
        if (!checkTargets()) {
            g_state = 2;
            logf("trap: the native handlers are not where build 1.0.2.1 has them: off for this session");
            return;
        }
        if (g_icWanted && !g_icOn) {
            int bad = -1;
            for (int i = 0; i < static_cast<int>(sizeof(kIcSigs) / sizeof(kIcSigs[0])) && bad < 0; i++) {
                BYTE b[36];
                if (!rd(g_base + kIcSigs[i].rva, b, kIcSigs[i].n) || memcmp(b, kIcSigs[i].bytes, kIcSigs[i].n) != 0) bad = i;
            }
            if (bad >= 0) {
                g_icWanted = false;
                logf("trap: intercept: code check %d differs from build 1.0.2.1: the computer's shots are taken over the 1.4 way", bad);
                if (!wanted()) {
                    g_state = 2;
                    return;
                }
            } else {
                g_icOn = 1;
            }
        }
        if (!g_pinned) {
            // The handler must outlive any breakpoint left behind: once armed, the plugin stays loaded
            // until the game exits.
            HMODULE self = nullptr;
            g_pinned = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                                          reinterpret_cast<LPCWSTR>(&onException), &self) != 0;
        }
        if (!g_pinned) {
            g_state = 2;
            g_icOn = 0;
            logf("trap: the plugin could not be kept loaded (pin): off for this session");
            return;
        }
        if (!g_veh) g_veh = AddVectoredExceptionHandler(1, onException);
        if (!g_veh) {
            g_state = 2;
            g_icOn = 0;
            logf("trap: no exception handler could be added: off for this session");
            return;
        }
    }
    refreshThreads();
    MemoryBarrier();
    g_armed = 1;
    if (!runJob(true)) {
        standDown("the thread worker did not finish in 5 s");
        return;
    }
    bool first = g_state == 0;
    g_state = 1;
    if (first) g_armedAt = GetTickCount64();
    logf("trap: armed (%s; %s%s%s%s): %d thread(s), breakpoints set on %d, already on %d, %d with other debug registers in use (left alone), "
         "%d failed; %d script thread object(s) known; handlers %s, %s, %s, %s",
         when, g_resOn ? "research " : "", g_icOn ? "intercept " : "", g_rulesOn ? "rules" : "", "", g_job.threads, g_job.changed,
         g_job.already, g_job.conflicts, g_job.failed, static_cast<int>(g_nThreads), where(g_addr[0]).c_str(), where(g_addr[1]).c_str(),
         where(g_addr[2]).c_str(), where(g_addr[3]).c_str());
    if (first && g_job.changed == 0) standDown("no thread took the breakpoints");
}

void disarm(const char* why) {
    if (g_state != 1) return;
    g_armed = 0;
    bool ok = runJob(false);
    g_state = ok ? 0 : 2;
    if (!ok) g_icOn = 0;
    logf("trap: off (%s): breakpoints taken off %d thread(s)%s; %ld hit(s): %s %ld, %s %ld, %s %ld, %s %ld; %ld distinct caller(s)", why,
         g_job.changed, ok ? "" : " (the worker did not finish: off for this session)", static_cast<long>(g_hits), kTargets[0].name,
         static_cast<long>(g_slotHits[0]), kTargets[1].name, static_cast<long>(g_slotHits[1]), kTargets[2].name,
         static_cast<long>(g_slotHits[2]), kTargets[3].name, static_cast<long>(g_slotHits[3]),
         static_cast<long>(std::min<LONG>(static_cast<LONG>(g_ringHead), kRing)));
}

// ---- the plan for the intercept (written by the tick, read by the handler) ----------------------------------
void icPublish(const nb::InterceptPlan& p, uint64_t simPtr) {
    InterlockedIncrement(&g_plan.seq);
    MemoryBarrier();
    g_plan.plan = p;
    g_plan.simPtr = simPtr;
    MemoryBarrier();
    InterlockedIncrement(&g_plan.seq);
}
void icWithdraw() {
    if (!g_plan.plan.valid) return;
    nb::InterceptPlan none;
    icPublish(none, 0);
}
bool icActive() { return g_icOn && g_state == 1; }
void ownCallBegin() { g_ownTid = GetCurrentThreadId(); }
void ownCallEnd() { g_ownTid = 0; }

// The intercept's decisions since the last call (oldest first).
int icDrain(IcRecord* out, int room) {
    LONG head = g_icHead;
    if (head - g_icRead > kIcRing) g_icRead = head - kIcRing;
    int n = 0;
    while (g_icRead < head && n < room) out[n++] = g_ic[g_icRead++ & (kIcRing - 1)];
    return n;
}

// ---- research: files ------------------------------------------------------------------------------------
FILE* openFile(const wchar_t* name, const wchar_t* mode) {
    if (!g_dirTried) {
        g_dirTried = true;
        std::wstring root = pluginDir() + L"..\\nineball-research\\";
        CreateDirectoryW(root.c_str(), nullptr);
        SYSTEMTIME st;
        GetLocalTime(&st);
        wchar_t sub[64];
        swprintf_s(sub, L"trap-%04d%02d%02d-%02d%02d%02d\\", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        g_dir = root + sub;
        if (!CreateDirectoryW(g_dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) g_dir.clear();
    }
    if (g_dir.empty()) return nullptr;
    FILE* f = nullptr;
    _wfopen_s(&f, (g_dir + name).c_str(), mode);
    return f;
}

FILE* openDump(int idx, const char* name) {
    wchar_t file[96];
    swprintf_s(file, L"caller_%02d_%hs.txt", idx + 1, name);
    return openFile(file, L"w");
}

bool writeBin(const wchar_t* name, const void* p, size_t n) {
    FILE* f = openFile(name, L"wb");
    if (!f) return false;
    size_t done = fwrite(p, 1, n, f);
    fclose(f);
    return done == n;
}

void hexLines(FILE* f, uint64_t at, const BYTE* p, size_t n) {
    for (size_t i = 0; i < n; i += 16) {
        fprintf(f, "  %016llX ", static_cast<unsigned long long>(at + i));
        for (size_t k = i; k < i + 16 && k < n; k++) fprintf(f, " %02X", p[k]);
        fputc('\n', f);
    }
}

float asF(uint64_t cell) {
    float f;
    uint32_t lo = static_cast<uint32_t>(cell);
    memcpy(&f, &lo, 4);
    return f;
}

// The arguments of one of the four natives, as the handler reads them.
std::string argText(int slot, const NativeCtx& nc) {
    char s[400];
    if (!nc.ok) return "context unreadable";
    if (slot == 0 && nc.argc >= 6)
        sprintf_s(s, "sim %d, heading %.3f, power %.3f, offset (%.3f,%.3f), ped 0x%llX/0x%llX", static_cast<int32_t>(nc.cell[0]), asF(nc.cell[1]),
                  asF(nc.cell[2]), asF(nc.cell[3]), asF(nc.cell[3] >> 32), static_cast<unsigned long long>(nc.cell[4]),
                  static_cast<unsigned long long>(nc.cell[5]));
    else if (slot == 3 && nc.argc >= 2)
        sprintf_s(s, "sim %d, ball %d", static_cast<int32_t>(nc.cell[0]), static_cast<int32_t>(nc.cell[1]));
    else {
        int n = sprintf_s(s, "%d argument cell(s):", nc.argc);
        for (int i = 0; i < nc.argc && i < 8 && n > 0 && n < 340; i++)
            n += sprintf_s(s + n, sizeof(s) - n, " %llX(%d|%g)", static_cast<unsigned long long>(nc.cell[i]), static_cast<int32_t>(nc.cell[i]),
                           asF(nc.cell[i]));
    }
    return s;
}

void report(int idx, const Hit& h) {
    const char* name = kTargets[h.slot].name;
    std::string chain;
    for (int i = 0; i < h.nChain; i++) {
        if (i) chain += " <- ";
        chain += where(h.chain[i]);
    }
    std::string kind;
    research::Thread th[64];
    int nt = research::listThreadObjects(th, 64);
    const research::Thread* t = nullptr;
    for (int i = 0; i < nt; i++)
        if (h.ri.reg >= 0 && th[i].ptr == h.ri.thread) t = &th[i];
    char buf[600];
    if (h.ri.reg >= 0) {
        long long off = h.ri.code && h.ri.ip >= h.ri.code ? static_cast<long long>(h.ri.ip - h.ri.code) : -1;
        nb::bc::NativeCall nat;
        if (h.haveWindow) nat = nb::bc::nativeAt(h.window + 16);
        sprintf_s(buf, "SCRIPT: thread id %u name 0x%08X, program 0x%llX hash 0x%08X, ip code+0x%llX (%s), run state in %s, self 0x%llX, statics 0x%llX",
                  t ? t->id : 0, t ? t->name : 0, static_cast<unsigned long long>(h.ri.program), h.ri.hash, off,
                  nat.ok ? (nat.rva == kTargets[h.slot].rva ? "the native call of this handler" : "a native call of ANOTHER handler") : "NOT a native call",
                  kGprName[h.ri.reg], static_cast<unsigned long long>(h.ri.self), static_cast<unsigned long long>(h.ri.statics));
        kind = buf;
    } else {
        std::string c0 = h.nChain ? where(h.chain[0]) : "";
        if (c0.rfind("game+", 0) == 0) kind = "GAME CODE (no script run state in the registers)";
        else kind = "NOT THE GAME (" + c0 + "): a VISE plugin or Luau native call";
    }
    logf("trap: %s caller %d: %s | %s | thread %lu | chain %s", name, idx + 1, kind.c_str(), argText(h.slot, h.nc).c_str(), h.tid, chain.c_str());
    FILE* f = openDump(idx, name);
    if (!f) return;
    fprintf(f, "NineBall trap: %s (handler %s), caller %d\n%s\nwindows thread %lu\narguments: %s\n\nregisters at the handler's first instruction:\n",
            name, where(h.rip).c_str(), idx + 1, kind.c_str(), h.tid, argText(h.slot, h.nc).c_str());
    for (int i = 0; i < kGprCount; i++)
        fprintf(f, "  %-3s %016llX  %s\n", kGprName[i], static_cast<unsigned long long>(h.gpr[i]), where(h.gpr[i]).c_str());
    fprintf(f, "\ncaller chain (%d frame(s) from unwind data):\n", h.unwound);
    for (int i = 0; i < h.nChain; i++) fprintf(f, "  %d %016llX %s\n", i, static_cast<unsigned long long>(h.chain[i]), where(h.chain[i]).c_str());
    fprintf(f, "\nstack from rsp:\n");
    for (int i = 0; i < kStackWords; i++) {
        uint64_t v = h.stack[i];
        bool code = v >= g_base && v < g_base + kImageSize;
        fprintf(f, "  +%03X %016llX%s%s\n", i * 8, static_cast<unsigned long long>(v), code ? "  " : "", code ? where(v).c_str() : "");
    }
    fprintf(f, "\nnative call context 0x%llX: args 0x%llX, returns 0x%llX, argc %d, retc %d\n", static_cast<unsigned long long>(h.nc.addr),
            static_cast<unsigned long long>(h.nc.args), static_cast<unsigned long long>(h.nc.rets), h.nc.argc, h.nc.retc);
    if (h.ri.reg >= 0) {
        const RunInfo& r = h.ri;
        fprintf(f, "\nscript run state (%s = %016llX, read in the handler): thread %016llX frame %016llX ip %016llX program %016llX hash %08X code %016llX\n"
                   "  statics %016llX (of program object %016llX), value stack top %016llX, the function's argument cells at %016llX\n",
                kGprName[r.reg], static_cast<unsigned long long>(r.run), static_cast<unsigned long long>(r.thread),
                static_cast<unsigned long long>(r.frame), static_cast<unsigned long long>(r.ip), static_cast<unsigned long long>(r.program), r.hash,
                static_cast<unsigned long long>(r.code), static_cast<unsigned long long>(r.statics), static_cast<unsigned long long>(r.staticsOwner),
                static_cast<unsigned long long>(r.top), static_cast<unsigned long long>(r.args));
        fprintf(f, "the calling function's argument cells (the first is the object it works on):\n");
        for (int i = 0; i < 8; i++)
            fprintf(f, "  [%d] %016llX  (%d | %g)\n", i, static_cast<unsigned long long>(h.fargs[i]), static_cast<int32_t>(h.fargs[i]), asF(h.fargs[i]));
        if (h.haveRun) {
            fprintf(f, "run state (0x%zX bytes, read in the handler):\n", kRunCopy);
            hexLines(f, r.run, h.run, sizeof(h.run));
        }
        if (h.haveFrame) {
            fprintf(f, "call frame (0x38 bytes, read in the handler):\n");
            hexLines(f, r.frame, h.frame, sizeof(h.frame));
        }
        if (h.haveWindow) {
            fprintf(f, "bytecode at the hit (ip - 16 .. ip + 48, as read in the handler):\n");
            hexLines(f, r.ip - 16, h.window, sizeof(h.window));
        }
        static BYTE big[0x800];
        if (r.ip > 0x200 && research::readLoose(r.ip - 0x200, big, 0x400)) {
            fprintf(f, "bytecode ip - 0x200 .. ip + 0x200 (read later; code does not change):\n");
            hexLines(f, r.ip - 0x200, big, 0x400);
        }
        if (r.self && research::readLoose(r.self, big, 0x800)) {
            fprintf(f, "the object at the first argument (0x800 bytes, read later):\n");
            hexLines(f, r.self, big, 0x800);
        }
    }
    fclose(f);
}

// ---- research: the calling program, once per program ---------------------------------------------------
std::vector<uint32_t> g_dumped;

void dumpProgram(const RunInfo& r) {
    if (std::find(g_dumped.begin(), g_dumped.end(), r.hash) != g_dumped.end() || g_dumped.size() > 8) return;
    g_dumped.push_back(r.hash);
    BYTE obj[research::kProgDump];
    if (!research::readLoose(r.program, obj, sizeof(obj))) {
        logf("trap: program 0x%08X: object unreadable", r.hash);
        return;
    }
    uint64_t code = 0, end = 0, refs = 0, statics = 0;
    uint32_t nrefs = 0;
    memcpy(&code, obj + 0xE8, 8);
    memcpy(&end, obj + 0xF0, 8);
    memcpy(&nrefs, obj + 0x144, 4);
    memcpy(&refs, obj + 0x148, 8);
    memcpy(&statics, obj + 0x158, 8);
    size_t codeLen = end > code && end - code < 0x1000000 ? static_cast<size_t>(end - code) : research::readableFrom(code, 0x800000);
    size_t dataLen = end ? research::readableFrom(end, 0x200000) : 0;
    wchar_t name[64];
    swprintf_s(name, L"prog_%08X_obj.bin", r.hash);
    writeBin(name, obj, sizeof(obj));
    std::vector<BYTE> buf(std::max(codeLen, dataLen) + 16);
    size_t gotCode = codeLen ? research::readLoose(code, buf.data(), codeLen) : 0;
    swprintf_s(name, L"prog_%08X_code.bin", r.hash);
    if (gotCode) writeBin(name, buf.data(), codeLen);
    size_t gotData = dataLen ? research::readLoose(end, buf.data(), dataLen) : 0;
    swprintf_s(name, L"prog_%08X_data.bin", r.hash);
    if (gotData) writeBin(name, buf.data(), dataLen);
    swprintf_s(name, L"prog_%08X_info.txt", r.hash);
    if (FILE* f = openFile(name, L"w")) {
        fprintf(f, "program 0x%08X object 0x%llX: code 0x%llX (+0xE8), end of code / data 0x%llX (+0xF0), %u references at 0x%llX (+0x144/+0x148), "
                   "+0x158 0x%llX\ncode %zu bytes written (%zu readable), data %zu bytes (switch tables are at data + their operand)\n"
                   "statics seen in the run state: 0x%llX (owner 0x%llX)\nreferences (24 bytes each):\n",
                r.hash, static_cast<unsigned long long>(r.program), static_cast<unsigned long long>(code), static_cast<unsigned long long>(end), nrefs,
                static_cast<unsigned long long>(refs), static_cast<unsigned long long>(statics), codeLen, gotCode, gotData,
                static_cast<unsigned long long>(r.statics), static_cast<unsigned long long>(r.staticsOwner));
        for (uint32_t i = 0; i < nrefs && i < 256; i++) {
            BYTE e[24];
            if (!rd(refs + i * 24ull, e, sizeof(e))) break;
            uint64_t o, k, z;
            memcpy(&o, e, 8);
            memcpy(&k, e + 8, 8);
            memcpy(&z, e + 16, 8);
            uint32_t hh = 0;
            rd(o + research::kProgHash, &hh, 4);
            fprintf(f, "  ref%u: object 0x%llX (its +0x10: 0x%08X), 0x%016llX, 0x%016llX\n", i, static_cast<unsigned long long>(o), hh,
                    static_cast<unsigned long long>(k), static_cast<unsigned long long>(z));
        }
        fclose(f);
    }
    logf("trap: program 0x%08X written: code %zu bytes, data %zu bytes, %u references (prog_%08X_*.bin; tools\\nbresearch.py funcs / natives / disasm)",
         r.hash, codeLen, gotData, nrefs, r.hash);
}

// ---- research: the state watch ---------------------------------------------------------------------------
// Blocks of the pool script's memory snapshotted at the plugin's events and diffed, 4-byte cells: the
// object the calling functions work on (their first argument), what it points to in the script heap,
// and the run state's statics. A cell that keeps changing is muted after kLoud changes.
struct Block {
    uintptr_t addr = 0;
    size_t size = 0;
    uint64_t type = 0;   // first 8 bytes of an object (its type); must stay the same
    char name[96] = {};
    std::vector<BYTE> last;
    std::vector<uint8_t> changes;
    bool dead = false;
};
constexpr int kMaxBlocks = 32, kLoud = 8, kMaxChildren = 16;
constexpr size_t kStaticsCap = 0x40000;
std::vector<Block> g_blocks;
FILE* g_watch;
int g_watchEvents;
uintptr_t g_heapLo[2], g_heapHi[2];

bool inHeap(uintptr_t a) {
    for (int i = 0; i < 2; i++)
        if (g_heapLo[i] && a >= g_heapLo[i] && a < g_heapHi[i]) return true;
    return false;
}

// An object of the script heap: in one of its regions, 8-aligned, a type whose +0x70 gives a sane size.
size_t objectSize(uintptr_t a, uint64_t& type) {
    if (!a || (a & 7) || !inHeap(a)) return 0;
    if (!rd(a, &type, 8) || !type) return 0;
    uint16_t size = 0;
    if (!rd(type + 0x70, &size, 2) || size < 8 || size > 0x4000) return 0;
    return size + 8;
}

Block* findBlock(uintptr_t a) {
    for (auto& b : g_blocks)
        if (b.addr == a && !b.dead) return &b;
    return nullptr;
}

bool addBlock(uintptr_t a, size_t size, uint64_t type, const char* name) {
    if (g_blocks.size() >= kMaxBlocks || findBlock(a)) return false;
    Block b;
    b.addr = a;
    b.size = size;
    b.type = type;
    strncpy_s(b.name, name, _TRUNCATE);
    b.last.resize(size);
    if (!research::readLoose(a, b.last.data(), size)) return false;
    b.changes.assign(size / 4, 0);
    g_blocks.push_back(std::move(b));
    const Block& nbk = g_blocks.back();
    size_t no = g_blocks.size();
    wchar_t file[96];
    swprintf_s(file, L"block_%02zu_first.bin", no);
    writeBin(file, nbk.last.data(), nbk.size);
    if (g_watch) fprintf(g_watch, "block %zu %s at 0x%llX, 0x%zX bytes%s (block_%02zu_first.bin)\n", no, nbk.name,
                         static_cast<unsigned long long>(a), size, type ? "" : ", not an object", no);
    logf("trap: watch: block %zu: %s at 0x%llX, 0x%zX bytes", no, nbk.name, static_cast<unsigned long long>(a), size);
    return true;
}

void watchFrom(const Ev& e) {
    if (!g_watch) {
        g_watch = openFile(L"watch.txt", L"w");
        if (!g_watch) return;
        fprintf(g_watch, "NineBall trap: the pool script's state at the plugin's events. 'block N +0xOFF: old -> new' in 4-byte cells "
                         "(as int, as float, as hex); a cell is muted after %d changes.\n", kLoud);
        uintptr_t a = 0, b = 0;
        rd(g_base + research::kRvaHeapA, &a, 8);
        rd(g_base + research::kRvaHeapB, &b, 8);
        g_heapLo[0] = a;
        g_heapHi[0] = a ? a + research::kHeapASize : 0;
        g_heapLo[1] = b;
        g_heapHi[1] = b ? b + research::kHeapBSize : 0;
    }
    if (e.ri.hash != kPoolProgram) return;  // only the pool rules' state
    long long off = e.ri.code && e.ri.ip >= e.ri.code ? static_cast<long long>(e.ri.ip - e.ri.code) : -1;
    char name[96];
    uint64_t type = 0;
    size_t sz = objectSize(e.ri.self, type);
    if (sz && !findBlock(e.ri.self)) {
        sprintf_s(name, "self of the caller at code+0x%llX (%s)", off, kTargets[e.slot].name);
        if (addBlock(e.ri.self, sz, type, name)) {
            // what it points to in the script heap, one level
            uintptr_t self = e.ri.self;
            std::vector<BYTE> copy = g_blocks.back().last;
            int kids = 0;
            for (size_t o = 8; o + 8 <= copy.size() && kids < kMaxChildren; o += 8) {
                uint64_t p;
                memcpy(&p, copy.data() + o, 8);
                uint64_t t2 = 0;
                size_t s2 = objectSize(p, t2);
                if (!s2 || p == self || findBlock(p)) continue;
                sprintf_s(name, "object at +0x%zX of 0x%llX", o, static_cast<unsigned long long>(self));
                if (addBlock(p, s2, t2, name)) kids++;
            }
        }
    }
    if (e.ri.statics && !findBlock(e.ri.statics)) {
        size_t n = research::readableFrom(e.ri.statics, kStaticsCap);
        if (n >= 0x40) {
            sprintf_s(name, "statics of the run state (program object 0x%llX)", static_cast<unsigned long long>(e.ri.staticsOwner));
            addBlock(e.ri.statics, n, 0, name);
        }
    }
}

// A plugin event: snapshot every block and write what changed. One line per event in vise.log.
void watchEvent(const char* event, const char* detail) {
    if (!g_resOn || g_blocks.empty() || !g_watch) return;
    g_watchEvents++;
    fprintf(g_watch, "\n== %d %s | %s\n", g_watchEvents, event, detail ? detail : "");
    int total = 0, blocksChanged = 0;
    std::vector<BYTE> cur;
    for (size_t bi = 0; bi < g_blocks.size(); bi++) {
        Block& b = g_blocks[bi];
        if (b.dead) continue;
        if (b.type) {
            uint64_t t = 0;
            if (!rd(b.addr, &t, 8) || t != b.type) {
                b.dead = true;
                fprintf(g_watch, "block %zu: its type changed (moved or freed): no longer watched\n", bi + 1);
                continue;
            }
        }
        cur.assign(b.size, 0);
        research::readLoose(b.addr, cur.data(), b.size);
        int changed = 0;
        for (size_t c = 0; c + 4 <= b.size; c += 4) {
            uint32_t o, n;
            memcpy(&o, b.last.data() + c, 4);
            memcpy(&n, cur.data() + c, 4);
            if (o == n) continue;
            changed++;
            uint8_t& k = b.changes[c / 4];
            if (k < 255) k++;
            if (k > kLoud) continue;
            float fo, fn;
            memcpy(&fo, &o, 4);
            memcpy(&fn, &n, 4);
            fprintf(g_watch, "block %zu +0x%04zX: %d -> %d | %g -> %g | %08X -> %08X%s\n", bi + 1, c, static_cast<int32_t>(o), static_cast<int32_t>(n),
                    fo, fn, o, n, k == kLoud ? "  (muted from now)" : "");
        }
        if (changed) blocksChanged++;
        total += changed;
        b.last.swap(cur);
    }
    fflush(g_watch);
    logf("trap: watch %d (%s): %d cell(s) changed in %d block(s) (watch.txt)", g_watchEvents, event, total, blocksChanged);
}

void watchEnd() {
    if (!g_watch) return;
    for (size_t bi = 0; bi < g_blocks.size(); bi++) {
        Block& b = g_blocks[bi];
        if (b.dead) continue;
        std::vector<BYTE> cur(b.size);
        research::readLoose(b.addr, cur.data(), b.size);
        wchar_t file[96];
        swprintf_s(file, L"block_%02zu_end.bin", bi + 1);
        writeBin(file, cur.data(), cur.size());
    }
    fprintf(g_watch, "\n== the game ended: block_NN_end.bin written\n");
    fflush(g_watch);
    g_blocks.clear();  // a new game makes new objects
}

// The script's hits since the last tick: HIT and STAT always to the log; the cushion and contact calls counted.
int g_quietHits;
void drainEvents() {
    LONG head = g_evHead;
    if (head - g_evRead > kEvRing) {
        g_evDropped += head - g_evRead - kEvRing;
        g_evRead = head - kEvRing;
    }
    while (g_evRead < head) {
        const Ev& e = g_ev[g_evRead & (kEvRing - 1)];
        if (e.seq != g_evRead + 1) break;  // still being written
        Ev copy = e;
        g_evRead++;
        if (g_resOn && copy.ri.hash) dumpProgram(copy.ri);
        if (g_resOn) watchFrom(copy);
        long long off = copy.ri.code && copy.ri.ip >= copy.ri.code ? static_cast<long long>(copy.ri.ip - copy.ri.code) : -1;
        if (copy.slot == 0 || copy.slot == 1) {
            logf("trap: %s from 0x%08X code+0x%llX: %s | self 0x%llX", kTargets[copy.slot].name, copy.ri.hash, off,
                 argText(copy.slot, copy.nc).c_str(), static_cast<unsigned long long>(copy.ri.self));
            if (copy.slot == 1) watchEvent("STAT_POOL_GAME_ENDED", "the pool script reported the game over");
        } else {
            g_quietHits++;
        }
    }
}

void gameFound() {
    if (!wanted()) return;
    g_rearms = 0;
    arm("pool game found");
}

void gameLeft() {
    if (g_resOn) {
        drainEvents();
        watchEvent("game_end", "the plugin saw the game end");
        watchEnd();
        if (g_quietHits) logf("trap: %d cushion / first-contact call(s) by the script in this game", g_quietHits);
        if (g_evDropped) logf("trap: %ld script hit(s) were not looked at (the ring was full)", static_cast<long>(g_evDropped));
        g_quietHits = 0;
        g_evDropped = 0;
    }
    icWithdraw();
    disarm("the pool game ended");
}

// Each script tick: report new callers and the script's hits; put the breakpoints on threads that started
// since (twice).
void tick(ULONGLONG now) {
    LONG head = std::min<LONG>(static_cast<LONG>(g_ringHead), kRing);
    while (g_processed < head && g_ring[g_processed].ready) {
        report(g_processed, g_ring[g_processed]);
        g_processed++;
    }
    if (g_resOn || g_rulesOn) drainEvents();
    if (g_state == 1 && ((g_rearms == 0 && now - g_armedAt > 10000) || (g_rearms == 1 && now - g_armedAt > 60000))) {
        g_rearms++;
        arm(g_rearms == 1 ? "again after 10 s, for new threads" : "again after 60 s, for new threads");
    }
}

void shutdown() {
    icWithdraw();
    g_icOn = 0;
    disarm("the plugin is unloading");
    if (g_state != 2 && g_veh) {
        RemoveVectoredExceptionHandler(g_veh);
        g_veh = nullptr;
    }
    if (g_watch) {
        fclose(g_watch);
        g_watch = nullptr;
    }
}

}  // namespace trap
