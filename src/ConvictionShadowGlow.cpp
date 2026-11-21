// ConvictionShadowGlow - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, Conviction_game.exe
// retail 1.04 and Ubisoft Connect 2015; addresses below are retail, the Ubisoft ones are in the tables).
//
// The glowing parts of the player's model (goggle lights, suit lights of every story / Deniable Ops
// skin, glowing gear the player carries) go dark while the player stands in light and glow while
// he is hidden in the dark. It is the same light / shadow state the game uses for its black-and-white
// "hidden" filter, so the glow tells you exactly what the enemies see.
//
// How the renderer draws emissive (LeadD3DRender, timestamp 0x4C097A39):
//   * Every material that glows multiplies its brightness by a per-object float, l3d::GeomNode +0x154
//     (1.0 by default, set in the GeomNode constructor; the draw context's first field is the node):
//       EmissiveMaterialImpl setup +0xCDC4   intensity = node+0x154 * EmissiveScale (props +0x4C)
//       BackpackMaterialImpl setup +0x9E59   node+0x154 * Emissive Strength (props +0xEC)
//       particle / volumetric particle / light beam setups (+0x13860, +0x16EB6, +0xF891)
//     No other renderer code reads it, so changing it per node dims only that object's glow, and the
//     shared material data (other characters wearing the same material) is left alone.
//   * EmissiveMaterial also keeps a floor: intensity = max(node+0x154 * EmissiveScale, FlickerMinScale
//     (props +0x6C)). The goggle material has EmissiveScale 5.0 and FlickerMinScale 3.5, so the node
//     value alone can only dim it to 70 %. The plugin hooks the floor load (+0xCE62, movss xmm1,
//     [esi+6Ch]) and scales the floor by the same factor for the player's nodes only; lamps and other
//     world objects keep their floor.
//   * Each AActor holds its node at +0x360 (vtable l3d::GeomNode, Lead3DEngine +0x3F75C).
//
// Light state (Conviction_game.exe):
//   * AEPlayerPawn +0xA3C bit 0x200 = HIDDEN (in shadow). The pawn's light update sets it next to
//     0x56B233, which fades the black-and-white filter in (0x8333E0(1.0, fade +0x1108)), and clears it
//     next to 0x56B326, which fades it out (0x8333E0(0)). Raw bit: +0x67C bit 3. v1 read it the wrong
//     way round (dark when hidden, glowing in light).
//   * +0xA44 bit 0x40 = the light / shadow system is active for the pawn (cleared in sequences); while
//     it is clear the glow stays normal.
//
// What gets changed: every frame (engine tick, UGameEngine vtable 0x10B7FEC +0x5C, chained) the plugin
// walks the level's actor list (local pawn +0x134 = ULevel, +0x28 = Actors), takes every player pawn
// (Actor +0x64 bit 0x100000) and every actor owned by one (Actor +0x7C owner chain: guns, gadgets,
// goggles), and writes its node +0x154 = game value * glow factor. The factor fades toward
// [Glow] Lit or Dark. A value the game itself writes later is taken as the new game value. Objects
// that stop belonging to a player (a dropped gun) get the game value back.
//
// Only render data is touched, so it is safe in co-op (nothing enters the lockstep simulation). In
// co-op each player's glow follows that player's own light state.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <share.h>
#include "scc.h"

using scc::g_log;
using scc::IsGameProcess;
using scc::OpenLog;
using scc::Log;
using scc::CheckBytes;
using scc::PatchSlot;
using scc::WriteCodeAtomic;

namespace {

// ---------------------------------------------------------------------------------------------
// Addresses (exe: retail 1.04, Ubisoft Connect 2015; struct offsets and LeadD3DRender / Lead3DEngine
// RVAs are the same in both builds)
// ---------------------------------------------------------------------------------------------
const DWORD VT_GameEngine = scc::VA(0x010B7FEC, 0x010B8044);
constexpr DWORD SLOT_Tick = 0x5C;                // void __thiscall(engine, float dt), ret 4
const DWORD FN_Tick = scc::VA(0x0079F0D9, 0x0079F601);
constexpr DWORD SLOT_LocalController = 0x128;    // APlayerController* __thiscall(engine)
const DWORD FN_LocalController = scc::VA(0x00796F8A, 0x00797210);

constexpr DWORD PC_Pawn = 0x388;
constexpr DWORD ACTOR_Flags64 = 0x64;            // bit 0x100000: player pawn
constexpr DWORD BIT_PlayerPawn = 0x100000;
constexpr DWORD ACTOR_Owner = 0x7C;
constexpr DWORD ACTOR_Level = 0x134;             // ULevel*
constexpr DWORD ACTOR_Node = 0x360;              // l3d::GeomNode*
constexpr DWORD LEVEL_Actors = 0x28;             // TArray<AActor*> {data, count, max}
constexpr DWORD PAWN_A3C = 0xA3C;                // bit 0x200: hidden (black-and-white filter on)
constexpr DWORD BIT_Hidden = 0x200;
constexpr DWORD PAWN_A44 = 0xA44;                // bit 0x40: light / shadow system active
constexpr DWORD BIT_LightSystem = 0x40;
constexpr DWORD NODE_Emissive = 0x154;           // float, emissive intensity multiplier
constexpr DWORD RVA_GeomNodeVtbl = 0x3F75C;      // Lead3DEngine.dll (.?AUGeomNode@l3d@@)

struct Sig {
    DWORD retail, ubi;
    const char* hex;
    const char* what;
};
const Sig kSigs[] = {
    {0x00796F8A, 0x00797210, "8B 81 9C 01 00 00 56 33 F6 3B C6 75", "GetLocalController"},
    {0x0079F0D9, 0x0079F601, "55 8D 6C 24 8C 81 EC 0C 01 00 00 53 56 57 33 FF", "UGameEngine::Tick"},
    // light update: or [esi+0A3Ch],200h after "filter in" (hidden); and [esi+0A3Ch],0FFFFFDFFh after "filter out"
    {0x0056D4D7, 0x0056D9FE, "81 8E 3C 0A 00 00 00 02 00 00", "light update: hidden set"},
    {0x0056D4FB, 0x0056DA22, "81 A6 3C 0A 00 00 FF FD FF FF", "light update: hidden clear"},
    // light update entry: test byte [esi+0A44h],40h
    {0x0056D3EA, 0x0056D911, "F6 86 44 0A 00 00 40", "light update: system test"},
};

// LeadD3DRender: the emissive material setup reads [[ctx]+0x154] (checked, not patched).
struct DllSig {
    DWORD rva;
    const char* hex;
    const char* what;
};
const DllSig kRenderSigs[] = {
    {0xCE50, "8B 45 0C 8B 00 F3 0F 10 80 54 01 00 00 F3 0F 59 46 4C", "EmissiveMaterial node intensity"},
    // movss xmm1,[esi+6Ch] (FlickerMinScale); comiss xmm1,xmm0; jbe; movaps xmm0,xmm1 -- hooked
    {0xCE62, "F3 0F 10 4E 6C 0F 2F C8 76 03 0F 28 C1", "EmissiveMaterial intensity floor"},
    {0x9ED4, "8B 45 0C 8B 00 F3 0F 10 80 54 01 00 00 F3 0F 59 86 EC 00 00 00", "BackpackMaterial node intensity"},
};

// ---------------------------------------------------------------------------------------------
// Render-side table: the player's nodes and their glow factor, read by the floor hook on the render
// thread. Lock-free: the game thread rewrites entries in place, then the count. The hook only compares
// pointers (never dereferences an entry), so a stale entry costs at most one frame of a wrong floor.
// ---------------------------------------------------------------------------------------------
constexpr DWORD RVA_FloorHook = 0xCE62;          // 5 bytes replaced by jmp; resumes at +0xCE67
constexpr int kMaxGlow = 256;

}  // namespace

extern "C" {
DWORD g_sgNode[256];
float g_sgFactor[256];
volatile DWORD g_sgCount = 0;
DWORD g_sgBack = 0;
}

namespace {

// eax = l3d::GeomNode, esi = EmissiveMaterialProps. Replaces movss xmm1,[esi+6Ch].
__declspec(naked) void FloorCave() {
    __asm {
        movss xmm1, dword ptr [esi + 6Ch]
        push ecx
        mov ecx, g_sgCount
    next:
        test ecx, ecx
        jz done
        dec ecx
        cmp eax, dword ptr g_sgNode[ecx * 4]
        jne next
        mulss xmm1, dword ptr g_sgFactor[ecx * 4]
    done:
        pop ecx
        jmp dword ptr [g_sgBack]
    }
}

bool HookFloor(BYTE* render) {
    BYTE* p = render + RVA_FloorHook;
    BYTE code[5] = {0xE9, 0, 0, 0, 0};
    *reinterpret_cast<DWORD*>(code + 1) = reinterpret_cast<DWORD>(&FloorCave) - (reinterpret_cast<DWORD>(p) + 5);
    g_sgBack = reinterpret_cast<DWORD>(p) + 5;
    // The render thread may be running this code right now: swap the 5 bytes in one locked write
    // (under the shared patch lock), so it sees either the old movss or the whole jmp.
    return WriteCodeAtomic(reinterpret_cast<DWORD>(p), code, sizeof(code));
}

// ---------------------------------------------------------------------------------------------
// Config / log
// ---------------------------------------------------------------------------------------------
struct Config {
    bool enable = true;
    float lit = 0.0f;           // glow factor while in light
    float dark = 1.0f;          // glow factor while hidden
    float fadeToDark = 0.35f;   // seconds from full glow to Lit (entering light)
    float fadeToLight = 0.6f;   // seconds from Lit to full glow (entering shadow)
    bool gear = true;           // also items the player owns
    bool allPlayers = true;     // also the co-op partner
    bool log = true;
};
Config g_cfg;
char g_dir[MAX_PATH], g_ini[MAX_PATH];
FILETIME g_iniTime = {};
DWORD g_lastIniCheck = 0;

float IniFloat(const char* sec, const char* key, float def, float lo, float hi) {
    char buf[64], d[32];
    snprintf(d, sizeof(d), "%g", def);
    GetPrivateProfileStringA(sec, key, d, buf, sizeof(buf), g_ini);
    char* end = nullptr;
    float v = (float)strtod(buf, &end);
    if (end == buf) v = def;
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return v;
}

// Brightness keys are percentages in the INI (Lit=0, Dark=100).
void LoadConfig() {
    g_cfg.enable = GetPrivateProfileIntA("Glow", "Enable", 1, g_ini) != 0;
    g_cfg.lit = IniFloat("Glow", "Lit", 0.f, 0.f, 400.f) / 100.f;
    g_cfg.dark = IniFloat("Glow", "Dark", 100.f, 0.f, 400.f) / 100.f;
    g_cfg.fadeToDark = IniFloat("Glow", "FadeOut", 0.35f, 0.f, 10.f);
    g_cfg.fadeToLight = IniFloat("Glow", "FadeIn", 0.6f, 0.f, 10.f);
    g_cfg.gear = GetPrivateProfileIntA("Glow", "Gear", 1, g_ini) != 0;
    g_cfg.allPlayers = GetPrivateProfileIntA("Glow", "CoopPartner", 1, g_ini) != 0;
    g_cfg.log = GetPrivateProfileIntA("Glow", "Log", 1, g_ini) != 0;
}

bool IniChanged() {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExA(g_ini, GetFileExInfoStandard, &a)) return false;
    if (CompareFileTime(&a.ftLastWriteTime, &g_iniTime) == 0) return false;
    g_iniTime = a.ftLastWriteTime;
    return true;
}

inline DWORD U32(BYTE* p, DWORD off) { return *reinterpret_cast<volatile DWORD*>(p + off); }
inline BYTE* PTR(BYTE* p, DWORD off) { return reinterpret_cast<BYTE*>(U32(p, off)); }
inline volatile float& F32(BYTE* p, DWORD off) { return *reinterpret_cast<volatile float*>(p + off); }

bool Readable(const void* p) { return reinterpret_cast<DWORD>(p) >= 0x10000 && !(reinterpret_cast<DWORD>(p) & 3); }

using TickFn = void(__fastcall*)(BYTE* eng, void*, float dt);
using PtrFn = BYTE*(__fastcall*)(BYTE* self, void*);
TickFn g_origTick = reinterpret_cast<TickFn>(FN_Tick);
DWORD g_geomVtbl = 0;
bool g_renderChecked = false, g_renderOk = false;

// ---------------------------------------------------------------------------------------------
// Per-player glow state
// ---------------------------------------------------------------------------------------------
constexpr int kMaxPlayers = 4;
struct Player {
    BYTE* pawn;
    float factor;
    int lastLight;  // -1 unknown, 0 shadow, 1 light, 2 system off
    bool seen;
};
Player g_players[kMaxPlayers];

// Nodes the plugin has written: actor, node, the game's own value, and what the plugin wrote.
struct Mod {
    BYTE* actor;
    BYTE* node;
    float base;
    float written;
    float factor;
    bool seen;
};
constexpr int kMaxMods = 256;
Mod g_mods[kMaxMods];
int g_modCount = 0;

// Open-addressing index actor -> g_mods slot (rebuilt when g_mods changes shape).
constexpr int kHash = 1024;
short g_hash[kHash];
void RebuildHash() {
    for (int i = 0; i < kHash; ++i) g_hash[i] = -1;
    for (int m = 0; m < g_modCount; ++m) {
        DWORD h = (reinterpret_cast<DWORD>(g_mods[m].actor) >> 4) & (kHash - 1);
        while (g_hash[h] >= 0) h = (h + 1) & (kHash - 1);
        g_hash[h] = (short)m;
    }
}
int FindMod(BYTE* actor) {
    DWORD h = (reinterpret_cast<DWORD>(actor) >> 4) & (kHash - 1);
    while (g_hash[h] >= 0) {
        if (g_mods[g_hash[h]].actor == actor) return g_hash[h];
        h = (h + 1) & (kHash - 1);
    }
    return -1;
}

Player* PlayerFor(BYTE* pawn) {
    Player* freeSlot = nullptr;
    for (Player& p : g_players) {
        if (p.pawn == pawn) return &p;
        if (!p.pawn && !freeSlot) freeSlot = &p;
    }
    if (!freeSlot) return nullptr;
    freeSlot->pawn = pawn;
    freeSlot->factor = 1.f;  // starts at the vanilla glow and fades from there
    freeSlot->lastLight = -1;
    freeSlot->seen = false;
    Log("Player pawn %p", pawn);
    return freeSlot;
}

bool IsGeomNode(BYTE* node) {
    __try {
        return Readable(node) && U32(node, 0) == g_geomVtbl;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Writes base * factor to the node and remembers it. A node first seen gets its current value as base.
void ApplyNode(BYTE* actor, BYTE* node, float factor) {
    int m = FindMod(actor);
    if (m >= 0 && g_mods[m].node != node) {
        // The actor got a new node (mesh swap): forget the old one, it is not ours to restore.
        g_mods[m].node = node;
        g_mods[m].base = F32(node, NODE_Emissive);
        g_mods[m].written = g_mods[m].base;
    }
    if (m < 0) {
        if (g_modCount >= kMaxMods) return;
        m = g_modCount++;
        g_mods[m] = {actor, node, F32(node, NODE_Emissive), 0.f, 1.f, false};
        g_mods[m].written = g_mods[m].base;
        RebuildHash();
    }
    Mod& md = g_mods[m];
    md.seen = true;
    md.factor = factor;
    float cur = F32(node, NODE_Emissive);
    if (cur != md.written) md.base = cur;  // the game changed it
    float v = md.base * factor;
    if (v != cur) F32(node, NODE_Emissive) = v;
    md.written = v;
}

void RestoreMod(int m) {
    Mod& md = g_mods[m];
    __try {
        if (IsGeomNode(md.node) && PTR(md.actor, ACTOR_Node) == md.node && F32(md.node, NODE_Emissive) == md.written)
            F32(md.node, NODE_Emissive) = md.base;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void DropMod(int m) {
    g_mods[m] = g_mods[--g_modCount];
}

// The player pawn an actor belongs to: itself, or the first player pawn in its owner chain.
BYTE* OwningPlayer(BYTE* actor) {
    BYTE* a = actor;
    for (int depth = 0; depth < 4 && Readable(a); ++depth) {
        if (U32(a, ACTOR_Flags64) & BIT_PlayerPawn) return a;
        if (!g_cfg.gear) return nullptr;
        a = PTR(a, ACTOR_Owner);
    }
    return nullptr;
}

void UpdatePlayer(Player& p, float dt) {
    int state = 2;
    __try {
        if (U32(p.pawn, PAWN_A44) & BIT_LightSystem) state = (U32(p.pawn, PAWN_A3C) & BIT_Hidden) ? 0 : 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    if (state != p.lastLight) {
        Log("Pawn %p: %s", p.pawn, state == 1 ? "in light" : state == 0 ? "in shadow" : "light system off");
        p.lastLight = state;
    }
    float target = state == 1 ? g_cfg.lit : state == 0 ? g_cfg.dark : 1.f;
    float span = fabsf(g_cfg.dark - g_cfg.lit);
    if (span < 0.01f) span = 1.f;
    float secs = target < p.factor ? g_cfg.fadeToDark : g_cfg.fadeToLight;
    float step = secs > 0.f ? span * dt / secs : 1e9f;
    if (p.factor < target) p.factor = (p.factor + step > target) ? target : p.factor + step;
    else if (p.factor > target) p.factor = (p.factor - step < target) ? target : p.factor - step;
}

void PublishFloorTable() {
    int n = g_modCount < kMaxGlow ? g_modCount : kMaxGlow;
    if ((DWORD)n < g_sgCount) g_sgCount = n;  // shrink first so the hook never reads past the end
    for (int m = 0; m < n; ++m) {
        g_sgNode[m] = reinterpret_cast<DWORD>(g_mods[m].node);
        g_sgFactor[m] = g_mods[m].factor;
    }
    g_sgCount = n;
}

void RestoreAll() {
    g_sgCount = 0;
    for (int m = 0; m < g_modCount; ++m) RestoreMod(m);
    g_modCount = 0;
    RebuildHash();
}

DWORD g_lastCount = 0;
BYTE* g_modLevel = nullptr;  // the level the tracked nodes belong to
DWORD g_modGen = 0;          // scc::LevelGen() when they were picked

void Apply(BYTE* eng, float dt) {
    if (dt <= 0.f || dt > 0.5f) dt = 0.016f;
    BYTE* pawn = nullptr;
    BYTE* level = nullptr;
    __try {
        BYTE* pc = reinterpret_cast<PtrFn>(FN_LocalController)(eng, nullptr);
        // The controller is an actor of the level too, so the level is known even while the local
        // pawn is gone (co-op death / spectating).
        level = pc ? PTR(pc, ACTOR_Level) : nullptr;
        pawn = pc ? PTR(pc, PC_Pawn) : nullptr;
        if (pawn && !(U32(pawn, ACTOR_Flags64) & BIT_PlayerPawn)) pawn = nullptr;
        if (pawn) level = PTR(pawn, ACTOR_Level);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        pawn = nullptr;
        level = nullptr;
    }
    if (!Readable(level)) level = nullptr;
    // No controller this frame (loading, a transient null): keep the records and touch nothing. Only a
    // different level, or a map load (which can reuse the address), means the old actors are gone.
    if (!level) {
        g_sgCount = 0;  // no floor scaling until the nodes are known again
        return;
    }
    DWORD gen = scc::LevelGen();
    if (level != g_modLevel || gen != g_modGen) {
        g_sgCount = 0;
        g_modCount = 0;
        RebuildHash();
        memset(g_players, 0, sizeof(g_players));
        g_modLevel = level;
        g_modGen = gen;
    }
    if (!pawn || !level || !g_cfg.enable) {
        // Same level, but no local pawn (or switched off): give the game values back first, so the
        // scaled values never become the new base and the dimming does not compound.
        if (g_modCount) RestoreAll();
        return;
    }

    for (Player& p : g_players) p.seen = false;
    for (int m = 0; m < g_modCount; ++m) g_mods[m].seen = false;

    bool walked = false;  // false if the walk faulted part-way: then "not seen" means nothing
    __try {
        BYTE** actors = reinterpret_cast<BYTE**>(PTR(level, LEVEL_Actors));
        DWORD count = U32(level, LEVEL_Actors + 4);
        if (!Readable(actors) || count > 400000) return;
        for (DWORD i = 0; i < count; ++i) {
            BYTE* a = actors[i];
            if (!Readable(a)) continue;
            BYTE* owner = OwningPlayer(a);
            if (owner && owner != pawn && !g_cfg.allPlayers) owner = nullptr;
            if (!owner) {
                if (g_modCount) {
                    int m = FindMod(a);
                    if (m >= 0) {  // no longer a player's (dropped): give the game value back
                        RestoreMod(m);
                        g_mods[m].seen = true;
                        g_mods[m].actor = nullptr;
                    }
                }
                continue;
            }
            Player* pl = PlayerFor(owner);
            if (!pl) continue;
            if (!pl->seen) {
                pl->seen = true;
                UpdatePlayer(*pl, dt);
            }
            BYTE* node = PTR(a, ACTOR_Node);
            if (IsGeomNode(node)) ApplyNode(a, node, pl->factor);
        }
        walked = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }

    // Drop records of actors that left the list (destroyed) or were restored above. After a faulted
    // walk the unseen ones are kept (still scaled; the next frame sees them again), because dropping
    // them unrestored would make the scaled value their new base.
    bool changed = false;
    for (int m = g_modCount - 1; m >= 0; --m)
        if (!g_mods[m].actor || (walked && !g_mods[m].seen)) {
            DropMod(m);
            changed = true;
        }
    if (changed) RebuildHash();
    PublishFloorTable();
    if (walked)
        for (Player& p : g_players)
            if (p.pawn && !p.seen) p.pawn = nullptr;

    if ((DWORD)g_modCount != g_lastCount) {
        g_lastCount = g_modCount;
        Log("Glowing objects tracked: %d", g_modCount);
    }
}

bool g_tickSeen = false;

void __fastcall Hook_Tick(BYTE* eng, void* edx, float dt) {
    if (!g_tickSeen) {
        g_tickSeen = true;
        Log("Engine tick running (engine %p)", eng);
    }
    __try {
        if (!g_renderChecked) {
            HMODULE r = GetModuleHandleA("LeadD3DRender.dll");
            if (r) {
                g_renderChecked = true;
                int rb = scc::RenderBuild(r);
                g_renderOk = rb != 0;
                if (rb) Log("LeadD3DRender.dll: %s", scc::BuildName(rb));
                else Log("LeadD3DRender.dll is an unknown build: plugin off");
                for (const DllSig& s : kRenderSigs)
                    if (rb && !CheckBytes(reinterpret_cast<DWORD>(r) + s.rva, s.hex)) {
                        Log("LeadD3DRender signature mismatch at +%05lX (%s): plugin off", s.rva, s.what);
                        g_renderOk = false;
                    }
                if (g_renderOk) {
                    if (HookFloor(reinterpret_cast<BYTE*>(r)))
                        Log("LeadD3DRender %p checked; glow floor hooked at +%05lX", r, RVA_FloorHook);
                    else {
                        Log("VirtualProtect failed at LeadD3DRender+%05lX: plugin off", RVA_FloorHook);
                        g_renderOk = false;
                    }
                }
            }
        }
        DWORD now = GetTickCount();
        if (now - g_lastIniCheck > 500) {
            g_lastIniCheck = now;
            if (IniChanged()) {
                LoadConfig();
                Log("INI (re)loaded: Enable=%d Lit=%.0f%% Dark=%.0f%% FadeOut=%.2fs FadeIn=%.2fs Gear=%d CoopPartner=%d",
                    g_cfg.enable, g_cfg.lit * 100.f, g_cfg.dark * 100.f, g_cfg.fadeToDark, g_cfg.fadeToLight,
                    g_cfg.gear, g_cfg.allPlayers);
                if (g_modCount) RestoreAll();  // re-pick the set with the new options
            }
        }
        if (g_renderOk) Apply(eng, dt);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_origTick(eng, edx, dt);
}

// ---------------------------------------------------------------------------------------------
// Install
// ---------------------------------------------------------------------------------------------
bool Install() {
    if (!scc::GameBuild()) {
        Log("Not available on %s", scc::BuildName(scc::GameBuild()));
        return false;
    }
    bool ok = true;
    for (const Sig& s : kSigs) {
        DWORD va = scc::VA(s.retail, s.ubi);
        if (!CheckBytes(va, s.hex)) {
            Log("Signature mismatch at %08lX (%s)", va, s.what);
            ok = false;
        }
    }
    HMODULE eng3d = GetModuleHandleA("Lead3DEngine.dll");
    if (!eng3d) {
        Log("Lead3DEngine.dll not loaded");
        ok = false;
    } else {
        g_geomVtbl = reinterpret_cast<DWORD>(eng3d) + RVA_GeomNodeVtbl;
        // RTTI check: vtable[-1] -> complete object locator -> type descriptor ".?AUGeomNode@l3d@@"
        __try {
            BYTE* col = reinterpret_cast<BYTE*>(*reinterpret_cast<DWORD*>(g_geomVtbl - 4));
            const char* n = reinterpret_cast<const char*>(PTR(col, 0xC) + 8);
            if (strcmp(n, ".?AUGeomNode@l3d@@") != 0) {
                Log("Lead3DEngine GeomNode vtable not at +%05lX", RVA_GeomNodeVtbl);
                ok = false;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("Lead3DEngine GeomNode vtable unreadable");
            ok = false;
        }
    }
    const DWORD* vt = reinterpret_cast<const DWORD*>(VT_GameEngine);
    if (vt[SLOT_LocalController / 4] != FN_LocalController) {
        Log("UGameEngine vtable does not match");
        ok = false;
    }
    DWORD tick = vt[SLOT_Tick / 4];
    if (tick != FN_Tick) {
        if (tick >= 0x400000 && tick < 0x1600000) {
            Log("UGameEngine::Tick slot holds %08lX, expected %08lX", tick, FN_Tick);
            ok = false;
        } else {
            Log("UGameEngine::Tick already wrapped by another plugin (%08lX): chaining", tick);
        }
    }
    if (!ok) return false;
    g_origTick = reinterpret_cast<TickFn>(tick);
    return PatchSlot(VT_GameEngine, SLOT_Tick, reinterpret_cast<void*>(&Hook_Tick));
}

}  // namespace

// Re-reads this mod's INI and applies every setting that can change while the game runs.
// Called by Conviction.Sync on the game thread (the same thread as Hook_Tick) whenever the INI
// changes. Returns 1. Same as the tick's own INI check: IniChanged() takes the new file time so the
// tick does not reload a second time, and the tracked nodes are restored so the next tick re-picks
// them with the new options. Enable works both ways: the hooks stay in and Apply() checks it.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    IniChanged();
    LoadConfig();
    if (g_modCount) RestoreAll();
    Log("Settings reloaded (Conviction.Sync): Enable=%d Lit=%.0f%% Dark=%.0f%% FadeOut=%.2fs FadeIn=%.2fs Gear=%d CoopPartner=%d",
        g_cfg.enable, g_cfg.lit * 100.f, g_cfg.dark * 100.f, g_cfg.fadeToDark, g_cfg.fadeToLight, g_cfg.gear,
        g_cfg.allPlayers);
    return 1;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);

    if (!IsGameProcess()) return TRUE;

    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* slash = strrchr(g_dir, '\\')) *slash = '\0';
    snprintf(g_ini, sizeof(g_ini), "%s\\ConvictionShadowGlow.ini", g_dir);
    IniChanged();
    LoadConfig();
    if (g_cfg.log) {
        g_log = OpenLog(g_dir, "ConvictionShadowGlow");
    }
    RebuildHash();
    Log("ConvictionShadowGlow 3 loaded: Enable=%d Lit=%.0f%% Dark=%.0f%% FadeOut=%.2fs FadeIn=%.2fs Gear=%d CoopPartner=%d",
        g_cfg.enable, g_cfg.lit * 100.f, g_cfg.dark * 100.f, g_cfg.fadeToDark, g_cfg.fadeToLight, g_cfg.gear,
        g_cfg.allPlayers);
    Log("Game build: %s", scc::BuildName(scc::GameBuild()));
    if (!Install()) {
        Log("Unsupported game build; nothing was changed");
        return TRUE;
    }
    if (!scc::InstallLevelGen()) Log("Map-load counter not hooked; map changes go by the level pointer only");
    Log("Hooks installed");
    return TRUE;
}
