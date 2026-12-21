// MEO native plugin — MEO.dll (CommonLibSSE-NG).
//
// M3a: THE PLAYABLE SOCKET CORE. The M2 equip-anything scaffold is gone;
// socketing is now deliberate and catalog-driven:
//   - MEO.esp ships the gem MISC items (14 weapon gems x 5 levels) and the
//     Gem Pouch lesser power. The DLL grants the power natively (no Papyrus
//     anywhere; the ESP's script-era VMAD references stay unshipped/harmless).
//   - Cast Gem Pouch with a weapon drawn -> the first gem in inventory is
//     socketed into it: "Fire I Glass Dagger" + a real created enchantment at
//     the catalog magnitude for that gem/level. The gem item is consumed.
//   - Catalog is EMBEDDED at build time (native/GemCatalog.h, generated from
//     data/gem_catalog.json) — no runtime JSON, nothing to mis-path.
//
// M4b: EVERY UNIQUE GEM OWNS ITS OWN GEM XP POOL (DESIGN §3). Casting the
// pouch on a weapon holding our gem prompts Unsocket/Swap; unsocketing
// returns THE gem — a real instance (level-correct MISC + ExtraUniqueID +
// the same co-save record, keyed by the gem form) carrying its banked XP.
// The record follows the gem between socketed and loose; instance gems are
// listed individually with progress ("Fire II (250/900)").
//
// M6: NATIVE ImGui GEM MENU (the M5 ContainerMenu was scrapped same-day:
// the engine REWRITES ExtraUniqueID on container transfer, orphaning
// banked-XP records — see ENGINE_NOTES §1). The pouch power now opens an
// ImGui overlay drawn from a DXGI-present hook: left pane lists every
// socketable weapon instance, right pane lists loose gems; selecting an
// item highlights its socketed gem (click = unsocket) and clicking another
// gem socketes/swaps ATOMICALLY. Gems never leave the player's inventory,
// so instance identity stays stable (the M4b-proven flows). These are
// MEO's first code hooks — render + input only, no gameplay hooks; the
// pattern is copied from D7ry/wheeler (proven on AE).
//
// ── SAVE-SAFETY RULES (from v0.7.0 every update must load older saves) ──
//   1. Co-save 'GEMS' schema is VERSIONED. Readers for every shipped version
//      stay forever; writers write only the newest. Never reorder/remove
//      fields — extend via a version bump + migration in LoadCallback.
//   2. Socket identity in the co-save is the gem's STABLE STRING gid (catalog
//      key), never an array index — indexes change, gids don't.
//   3. Record key is (baseFormID, uniqueID): engine uniqueIDs are only unique
//      PER BASE FORM (a favorited dagger and a favorited sword can share
//      uid 108) — uid alone would collide.
//   4. MEO.esp FormIDs are frozen (generator constants). Forms are only ever
//      ADDED, never renumbered or deleted.
//   5. Created enchantments (FF forms) are engine-persisted in the save and
//      self-contained — a DLL update never invalidates an already-socketed
//      item; the co-save record is what levels/rebuilds it.
//
// The proven M2 stamp recipe (all engine flows, per the standing rule):
//   ExtraUniqueID -> ExtraTextDisplayData (forced SetName + engine
//   display-name builder reconcile; NO BRACKETS — Lorerim's UI strips leading
//   [...] tags from the activate rollover) -> created enchantment via
//   BGSCreatedObjectManager::AddWeaponEnchantment -> ExtraEnchantment ->
//   Actor::UpdateWeaponAbility when worn.

#include <spdlog/sinks/basic_file_sink.h>

// M6 ImGui menu (render/input hooks). d3d11.h pulls windows.h — NG itself
// never includes it, so guard against the min/max macros ourselves.
#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <d3d11.h>
#include <dxgi.h>
// wingdi.h #defines GetObject -> GetObjectW, which hijacks
// RE::BGSDefaultObjectManager::GetObject<T>(). Drop the macro.
#ifdef GetObject
#    undef GetObject
#endif

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <thread>
#include <future>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <cstdlib>
#include <deque>
#include <format>
#include <fstream>
#include <random>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "GemCatalog.h"
#include "MEO_API.h"  // SKSE inter-plugin C++ API (v1) — consumer header + IMEO

namespace {

// ── Co-save state ─────────────────────────────────────────────────────
struct SocketRecord {
    std::string  gid;    // stable catalog identity
    std::uint8_t level;  // 1..5
    float        xp;
    // v12 (ABI v3): for a LOOSE gem record (slot 0), which actor's OWN inventory
    // physically holds this instance. 0 = the player / shared pouch (legacy and
    // the only value MEO's own menu ever writes). Non-zero = a follower, set by
    // GiveGemInstanceToActor for the inter-plugin SocketGem/UnsocketGem API, so
    // RecoverStrandedGems never mistakes a follower-held gem for a stranded one.
    // Meaningless for socketed-in-item records (they travel with the item).
    RE::FormID   holderRefID = 0;
};
// key = (baseFormID << 24) | (uniqueID << 8) | slot  — multi-socket (m13):
// one item instance (base,uid) can hold up to kMaxSockets gems, one per slot.
// Loose gem records always use slot 0. See save-safety rule 3.
constexpr int kMaxSockets = 2;
// Gold a socketed gem adds to its item, by tier I..V (m38c, marth: "scale with
// gem tier"). The engine turns this into the item's price via the enchant value
// formula — see RebuildInstanceEnchant. Scaled by fSocketValueMult (INI).
constexpr int kSocketTierValue[5] = { 40, 75, 120, 190, 300 };
using InstKey = std::uint64_t;
constexpr InstKey MakeKey(RE::FormID a_base, std::uint16_t a_uid, std::uint8_t a_slot = 0) {
    return (static_cast<InstKey>(a_base) << 24) | (static_cast<InstKey>(a_uid) << 8) | a_slot;
}
std::unordered_map<InstKey, SocketRecord> g_sockets;
std::uint16_t g_nextUID = 0x9000;  // our range, clear of engine-assigned ids
bool          g_starterGranted = false;

// S3: mint a fresh instance uid in MEO's reserved range [0x9000, 0xFFFF]. Never
// re-enters the engine-assigned low range on a uint16 wrap, and never returns a
// (base,uid) that already has a live record — so a wrapped uid can't clobber a
// real socket via operator[] (a long playthrough can mint tens of thousands of
// uids through ConvertInventory/NPC stamping and reach the wrap).
std::uint16_t MintUID(RE::FormID a_base) {
    for (int scanned = 0; scanned <= (0xFFFF - 0x9000); ++scanned) {
        if (g_nextUID < 0x9000) {
            g_nextUID = 0x9000;  // uint16 wrap (or a stray value) -> back to our floor
        }
        const std::uint16_t uid = g_nextUID++;  // always >= 0x9000; wraps 0xFFFF->0
        bool collide = false;
        for (int s = 0; s < kMaxSockets; ++s) {
            if (g_sockets.contains(MakeKey(a_base, uid, static_cast<std::uint8_t>(s)))) {
                collide = true;
                break;
            }
        }
        if (!collide) {
            return uid;
        }
    }
    // Every uid in our range is live for this base (practically impossible). Return a
    // reserved-range value rather than 0 (which is an engine uid) and log loudly.
    spdlog::error("[uid] mint exhausted MEO range for base {:08X}", a_base);
    return g_nextUID < 0x9000 ? 0x9000 : g_nextUID;
}

constexpr std::uint32_t kSerID = 'MEO1';
constexpr std::uint32_t kRecGems = 'GEMS';
constexpr std::uint32_t kSerVersion = 12;  // v12: + loose-record holderRefID. v11: + discoveredGems. v10: handPlacedMask. v9: supportScaffold.

// Single source of truth for the plugin version — surfaced in the load log and
// the console print, exposed to Papyrus via GetDLLVersion() below, and read by
// MEO_GenerateESP.py to stamp the MCM Debug-page "Version" readout at build time
// (so DLL, log, console, and menu can never disagree).
constexpr const char* kMEOVersion = "1.0.21";  // gem effects stay true per list: rank-ladder kin filter + per-list magnitude units

// ── Catalog resolved against the live load order (kDataLoaded) ───────
constexpr const char* kPluginName = "MEO.esp";
constexpr RE::FormID  kPouchSpellID = 0x803;  // MEO.esp-local
constexpr RE::FormID  kEchoShareSpellID = 0x809;  // m36: legacy single Echo share (kept for v1.0.9a cleanup)
constexpr RE::FormID  kMarkerSelfMgefID = 0x801;  // inert marker MGEF (filler for unused pool slots)
constexpr RE::FormID  kEchoPoolBaseID   = 0x820;  // m37c: Echo share ability POOL base (0x820..)
constexpr int         kEchoPoolSize     = 8;      // max simultaneous recipients (player + teammates)
constexpr int         kEchoPoolEffects  = 4;      // max distinct shares one recipient can carry

// m21 recipe riders; m22: rider set comes from the per-list calibration file
// when it names the family (installer derives it from the list's own generic
// recipe lines), else from the compiled catalog defaults.
struct RtRider {
    RE::EffectSetting* mgef = nullptr;
    float              ratio = 0.0f;
    float              absMag = 0.0f;  // m32: flat-magnitude rider
    float              dur = 0.0f;
};

struct ResolvedGem {
    const meo::GemDef*                  def = nullptr;
    RE::EffectSetting*                  mgef = nullptr;   // null = disabled (missing master)
    std::array<RE::EffectSetting*, 5>   mgefLv{};  // m28: rank ladder (defaults to mgef)
    float                               unitFactor = 1.0f;  // m52c: catalog units -> this list's MGEF units
    std::vector<std::pair<int, std::string>> lvNotes;  // m29: "level N unlocks ..." lines
    std::string                         liveName;  // m27: winning MGEF renamed the effect
    std::array<RtRider, 4>              riders{};  // m25: Squire-style recipes carry 3
    int                                 nRiders = 0;
    std::array<RE::TESObjectMISC*, 5>   items{};
    bool                                minted = false;  // Phase 3: runtime family from the
                                                         // calibration "minted" section —
                                                         // CONVERSION-ONLY, never in spawn pools
};
std::vector<ResolvedGem>                          g_gems;
// m27 (marth confirmed the 'pen' in game): Requiem-style lists REPURPOSE
// vanilla MGEFs at their original FormKeys (0x07A0FB 'Fortify Light Armor'
// is now 'Fortify Armor Penetration'), so catalog labels can lie. The gem's
// spoken name follows the WINNING record: relabel when neither name
// contains the other (formatting differences like 'Fire' vs 'Fire Damage'
// stay; semantic swaps don't).
const char* GemName(const ResolvedGem& a_rg) {
    return a_rg.liveName.empty() ? a_rg.def->name : a_rg.liveName.c_str();
}
std::unordered_map<RE::FormID, std::pair<int, int>> g_gemByItem;  // item -> {gemIdx, level}
std::unordered_map<std::string_view, int>         g_gemByGid;
// ABI v4 (IMEO::GetGemTheme, any thread): set once, AFTER ResolveCatalog() returns
// at kDataLoaded. g_gems / g_gemByGid / g_mintedDefs are never written after that,
// so a reader that observes true (acquire) may read them without a lock.
std::atomic<bool>                                 g_catalogReady{ false };
std::vector<int>                                  g_lootableGems;  // weapon-domain, world-weapon stamps
std::vector<int>                                  g_corpseGems;    // weapon+armor, corpse drops
std::vector<int>                                  g_supportGems;   // m36h: support gems (boss-loot pool)
RE::SpellItem*                                    g_pouchSpell = nullptr;
RE::SpellItem*                                    g_echoShareSpell = nullptr;  // m36: legacy single share (cleanup only)
std::array<RE::SpellItem*, kEchoPoolSize>         g_echoPool{};  // m37c: Echo share ability pool (one per recipient)
RE::EffectSetting*                                g_markerSelfMgef = nullptr;  // m37c: inert filler for unused pool slots

// ── m19: themed NPC spawn pools (DESIGN §3 "Post-strip gem economy") ──
// Enemy archetype × gem theme weights build per-archetype weighted pools
// (index 0 = weapon-domain gems, 1 = armor-domain). S-tier (spawnWeight 1)
// takes an extra ×0.5 on enemies — rarer than world drops, per design.
enum class Arch : int { kWarrior = 0, kMage, kRogue, kUndead, kCount };
// [arch][theme]; theme order = meo::Theme (Fire Frost Shock Arcane Drain
// Martial Roguish Holy Utility).
constexpr float kArchThemeW[4][9] = {
    /*Warrior*/ { 0.30f, 0.30f, 0.30f, 0.05f, 0.20f, 1.00f, 0.20f, 0.10f, 0.0f },
    /*Mage*/    { 0.70f, 0.70f, 0.70f, 1.00f, 0.50f, 0.10f, 0.10f, 0.20f, 0.0f },
    /*Rogue*/   { 0.20f, 0.20f, 0.20f, 0.10f, 0.50f, 0.40f, 1.00f, 0.00f, 0.0f },
    /*Undead*/  { 0.15f, 1.00f, 0.15f, 0.40f, 0.80f, 0.50f, 0.10f, 0.00f, 0.0f },
};
std::vector<int> g_npcPool[4][2];       // [arch][isArmor] -> weighted gem indices
RE::BGSKeyword*  g_kwNPC = nullptr;     // ActorTypeNPC (humanoids only)
RE::BGSKeyword*  g_kwUndead = nullptr;  // ActorTypeUndead
float g_magnitudeMult = 1.0f;  // [XP] fMagnitudeMult master power scale; used by StampInstance below, set by ReadConfig (MCM)
bool  g_fullGemNames = false;  // [UI] bFullGemNames — full effect names in socketed-item titles (default OFF = shorthand); ShortGemName/RebuildInstanceEnchant use it (declared up top) (m40)
// [XP] bConvertPlayerEnchants — m51, marth's ruling 2026-07-17. Adopting a
// player/foreign instance enchant into gems (m26) is the catch-all that stops
// stray enchanted gear slipping past MEO, so it defaults ON. MEO can't tell a
// genuine player enchant from one an enchantment-TRANSFER mod injected (EDU
// class) — both are uid-less created FF enchants on a socketable base — and
// marth rules there's no innate support for other enchanting overhauls, so the
// escape hatch is the player's, not ours. Read by ConvertInstanceEnchant.
bool  g_convertPlayerEnchants = true;

// m52 (marth): whether enchanted generic loot MEO has no gem family for is left
// alone (true — today's behavior, and the safe default) or stripped to plain
// gear (false). Uniques/artifacts/quest items are NEVER in scope regardless —
// the strip acts only on the same generic class the conversion loop already
// touches. Read by the loot-conversion path. NOTE: the strip action itself is
// pending (needs the un-gemmable classification + Fable review); this global and
// its plumbing exist so the MCM control ships, but OFF is currently inert.
bool  g_allowUncoveredGenerics = true;

// Option A shorthand (m40, marth): trim the boilerplate from gem names in
// socketed-item titles so multi-gem names stay readable — strip a trailing
// " Damage" and a leading "Fortify ", abbreviate "Resist " -> "Res ".
// bFullGemNames restores the full effect names.
inline std::string ShortGemName(const char* a_full) {
    std::string s = a_full ? a_full : "";
    if (g_fullGemNames || s.empty()) {
        return s;
    }
    if (s.rfind("Fortify ", 0) == 0) {
        // Drop "Fortify " — EXCEPT for Magicka/Stamina, which would then read the
        // same as the "Magicka Damage"/"Stamina Damage" gems (both -> "Magicka"/
        // "Stamina"). Keeping "Fortify " on just those two preserves the distinction.
        const std::string rest = s.substr(8);
        if (rest != "Magicka" && rest != "Stamina") {
            s = rest;
        }
    } else if (s.rfind("Resist ", 0) == 0) {
        s.replace(0, 7, "Res ");
    }
    const std::string dmg = " Damage";
    if (s.size() > dmg.size() &&
        s.compare(s.size() - dmg.size(), dmg.size(), dmg) == 0) {
        s.erase(s.size() - dmg.size());
    }
    return s.empty() ? std::string(a_full) : s;  // never strip a name to nothing
}
float g_socketValueMult = 1.0f; // [Balance] fSocketValueMult — scale on per-tier socketed-item gold; RebuildInstanceEnchant uses it (declared up top like g_magnitudeMult) (m38c)
static inline std::uint64_t NowMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

// ── [snd] Windowed mute of the enchanted-unsheathe hum ────────────────
// The load/vendor "racket" is the vanilla MAGEnchantedUnsheathe sound (SNDR
// 0x001037D6-9). MEO's bulk gear conversion makes dozens of worn enchanted items
// materialize at once — worst on the black-screen load-in — so that one sound
// stacks into a racket. We PROVED exhaustively (v14-v22) that on load it reaches
// audio via an engine/other-mod path OUTSIDE every interceptable funnel: not the
// enchant-shader shimmer (ShaderReferenceEffect::Init), not any of the 40
// BuildSoundDataFromDescriptor call sites (form or non-form descriptors), not any
// of the 66 BSSoundHandle::Play call sites, not an indirect pointer table, and not
// any mod DLL's own code (grepped all 18 SKSE plugins). So instead of intercepting
// the PLAY (unfindable), we mute the SOUND ITSELF at its source for the brief
// window MEO is active: while the window is open we max out the 4 SNDR forms'
// static attenuation (inaudible); when it closes we restore the originals exactly.
// This is emitter-AGNOSTIC (works no matter who plays it) and fully reversible, so
// a normal weapon draw OUTSIDE the window hums exactly as vanilla — the cue is
// preserved. A deliberate, tightly-scoped, reversible tweak of engine form data
// (a pragmatic exception to "follow engine flows", marth-approved) — never a
// synthesized play. The window opens on MEO's own actions (rebuild sweep on load,
// per enchant build, worn re-equip, vendor convert) and is generously sized to
// blanket the async tail. Single-writer: only the D3D-present tick touches the
// attenuation; MEO's main-thread actions just bump an atomic deadline.
constexpr RE::FormID     kEnchHumSndr[4]     = { 0x001037D6, 0x001037D7, 0x001037D8, 0x001037D9 };
constexpr std::uint16_t  kSilentAttenuation  = 0xFFFF;  // centibel attenuation cap = inaudible
std::atomic<std::uint64_t> g_soundMuteUntilMs{ 0 };     // window deadline (ms)
static RE::BGSStandardSoundDef* g_magDef[4]     = {};   // cached SNDR standard-defs
static std::uint16_t            g_magOrigAtten[4] = {}; // saved originals (guarded by g_magMx)
static std::atomic<bool>        g_magMuted{ false };    // fast flag; transitions under g_magMx
static std::mutex               g_magMx;                // guards the attenuation writes + origs

// Cache the 4 MAGEnchantedUnsheathe standard sound defs. Idempotent; safe to call
// from kDataLoaded (main menu) AND lazily at kPreLoadGame (covers first load).
static void CacheEnchHumSndr() {
    for (int i = 0; i < 4; ++i) {
        if (g_magDef[i]) {
            continue;
        }
        if (auto* f = RE::TESForm::LookupByID<RE::BGSSoundDescriptorForm>(kEnchHumSndr[i])) {
            g_magDef[i] = static_cast<RE::BGSStandardSoundDef*>(f->soundDescriptor);
        }
    }
}

// Silence the 4 SNDR forms NOW (idempotent). Called immediately on the main thread
// from every mute trigger — a load beginning (kPreLoadGame) or a MEO action — so the
// forms are muted BEFORE the first (async) hum, not a render-frame later.
static void ApplyEnchHumMute() {
    std::lock_guard<std::mutex> lk(g_magMx);
    if (g_magMuted.load(std::memory_order_relaxed)) {
        return;
    }
    int touched = 0;
    for (int i = 0; i < 4; ++i) {
        if (!g_magDef[i]) {
            continue;
        }
        auto& atten = g_magDef[i]->soundCharacteristics.staticAttenuation;
        g_magOrigAtten[i] = atten;
        atten             = kSilentAttenuation;
        ++touched;
    }
    g_magMuted.store(true, std::memory_order_relaxed);
    spdlog::info("[snd] enchant-hum muted (staticAttenuation on {} SNDR forms)", touched);
}

// Restore the originals exactly (idempotent). Called from the D3D-present tick when
// the window closes.
static void RestoreEnchHumMute() {
    std::lock_guard<std::mutex> lk(g_magMx);
    if (!g_magMuted.load(std::memory_order_relaxed)) {
        return;
    }
    // Re-check under the lock: a concurrent OpenEnchHumMuteWindow can bump the deadline
    // into the future between the render tick's check and here (its ApplyEnchHumMute
    // early-returns because we're still muted), so don't restore a re-opened window.
    if (NowMs() < g_soundMuteUntilMs.load(std::memory_order_relaxed)) {
        return;
    }
    for (int i = 0; i < 4; ++i) {
        if (g_magDef[i]) {
            g_magDef[i]->soundCharacteristics.staticAttenuation = g_magOrigAtten[i];
        }
    }
    g_magMuted.store(false, std::memory_order_relaxed);
    spdlog::info("[snd] enchant-hum restored");
}

// Extend the window to at least now+dur AND apply the mute immediately (main thread).
// Used by MEO's actions (rebuild/convert/re-equip/vendor) and by kPreLoadGame.
static inline void OpenEnchHumMuteWindow(std::uint64_t a_durMs) {
    const std::uint64_t until = NowMs() + a_durMs;
    std::uint64_t       cur   = g_soundMuteUntilMs.load(std::memory_order_relaxed);
    while (until > cur &&
           !g_soundMuteUntilMs.compare_exchange_weak(cur, until, std::memory_order_relaxed)) {
    }
    ApplyEnchHumMute();
}

// Set the window end directly (may SHORTEN) — kPostLoadGame uses this to restore a
// few seconds after the load actually completes, rather than at the long fallback.
static inline void SetEnchHumMuteDeadline(std::uint64_t a_durMs) {
    g_soundMuteUntilMs.store(NowMs() + a_durMs, std::memory_order_relaxed);
}

// Per-frame from the D3D-present hook (render thread): restore once the window closes.
static void TickEnchHumMute() {
    if (g_magMuted.load(std::memory_order_relaxed) &&
        NowMs() >= g_soundMuteUntilMs.load(std::memory_order_relaxed)) {
        RestoreEnchHumMute();
    }
}

// ── M3d forms (all IDs extracted from the real Lorerim masters) ───────
constexpr RE::FormID kPouchContID = 0x8FE;        // MEO.esp CONT (frozen) — M5 Gem Pouch menu
constexpr RE::FormID kMentorGemID = 0x8FF;        // MEO.esp MISC (frozen, outside gem range)
constexpr RE::FormID kSoulCairnWorldID = 0x001408;// Dawnguard.esm WRLD DLC01SoulCairn
constexpr RE::FormID kBossLocRefTypeID = 0x0130F7;// Skyrim.esm LCRT "Boss"
constexpr RE::FormID kDragonKeywordID = 0x035D59; // Skyrim.esm KYWD ActorTypeDragon
constexpr RE::FormID kReusableSoulGemKW = 0x0ED2F1;// Skyrim.esm KYWD ReusableSoulGem
RE::TESObjectCONT*      g_pouchCont = nullptr;
// m27 (marth: gems must not clutter the player's inventory): every gem the
// player owns lives in a hidden persistent container ref — the Gem Pouch
// made literal. Created once per save (co-save v7 keeps the ref id), gems
// route here on arrival; the menu reads it; socketing consumes from it.
RE::FormID g_pouchRefID = 0;
bool       g_pouchCreatedThisLoad = false;  // gates the stranded-gem recovery
RE::TESObjectREFR* PouchRef() {
    if (!g_pouchRefID) {
        return nullptr;
    }
    auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(g_pouchRefID);
    return (ref && ref->GetBaseObject() == g_pouchCont && !ref->IsDeleted()) ? ref : nullptr;
}
void EnsurePouchRef() {
    if (PouchRef() || !g_pouchCont) {
        return;
    }
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        return;
    }
    // forcePersist = TRUE (2026-07-10 field loss: a temp+disabled ref was
    // engine-purged mid-play FOUR times in one session, annihilating its
    // contents — 17 gems. Only a genuinely persistent ref survives.)
    auto ref = player->PlaceObjectAtMe(g_pouchCont, true);
    if (!ref) {
        spdlog::error("[pouch] container ref creation failed - gems stay in inventory");
        return;
    }
    ref->formFlags |= RE::TESObjectREFR::RecordFlags::kPersistent;
    ref->Disable();  // never visible
    const bool recreated = g_pouchRefID != 0;
    g_pouchRefID = ref->GetFormID();
    g_pouchCreatedThisLoad = true;
    spdlog::info("[pouch] hidden gem container created {:08X}{}", g_pouchRefID,
                 recreated ? " (previous ref DEAD — recovery pass will run)" : "");
}
// m32c: when the pouch had to be recreated, its contents died with the old
// ref — but the RECORDS live in the co-save. Any loose-gem record whose uid
// exists in neither the player nor the pouch is re-minted with its banked
// level and XP. m32d: runs on EVERY load (not just pouch creation) to catch a
// looted-but-alive pouch; a healthy load strands nothing and this no-ops.
void GiveGemInstance(int a_gemIdx, int a_level, float a_xp);
void Notify(const std::string& a_msg);
void RecoverStrandedGems() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* pouch = PouchRef();
    if (!player || !pouch) {
        return;
    }
    std::unordered_set<InstKey> live;
    auto collect = [&](RE::TESObjectREFR* a_h) {
        for (const auto& [obj, data] : a_h->GetInventory(
                 [](RE::TESBoundObject& o) { return o.Is(RE::FormType::Misc); })) {
            if (data.first <= 0 || !g_gemByItem.contains(obj->GetFormID()) ||
                !data.second || !data.second->extraLists) {
                continue;
            }
            for (auto* xl : *data.second->extraLists) {
                if (auto* xid = xl ? xl->GetByType<RE::ExtraUniqueID>() : nullptr) {
                    live.insert(MakeKey(obj->GetFormID(), xid->uniqueID));
                }
            }
        }
    };
    collect(player);
    collect(pouch);
    struct Rz { int idx; int level; float xp; InstKey key; };
    std::vector<Rz> res;
    for (const auto& [key, rec] : g_sockets) {
        if ((key & 0xFF) != 0) {
            continue;  // gem instances bank in slot 0
        }
        const auto base = static_cast<RE::FormID>(key >> 24);
        if (!g_gemByItem.contains(base) || live.contains(key)) {
            continue;  // not a loose-gem record, or its gem is accounted for (player/pouch)
        }
        auto gemIt = g_gemByGid.find(rec.gid);
        if (gemIt == g_gemByGid.end()) {
            continue;
        }
        // v12/ABI v3: a loose record can legitimately live in a FOLLOWER's own
        // inventory (SocketGem/UnsocketGem give-back). It is absent from `live`
        // (player+pouch) but is NOT stranded — audit it only against its holder.
        // Never recovering a follower-held gem is what stops the dup-on-load bug.
        if (rec.holderRefID != 0) {
            auto* holder = RE::TESForm::LookupByID<RE::Actor>(rec.holderRefID);
            if (!holder || !holder->Is3DLoaded()) {
                continue;  // holder absent/unloaded — cannot verify loss; leave it be
            }
            const auto uid = static_cast<std::uint16_t>((key >> 8) & 0xFFFF);
            bool       held = false;
            for (const auto& [obj, data] : holder->GetInventory(
                     [](RE::TESBoundObject& o) { return o.Is(RE::FormType::Misc); })) {
                if (obj->GetFormID() != base || data.first <= 0 || !data.second ||
                    !data.second->extraLists) {
                    continue;
                }
                for (auto* xl : *data.second->extraLists) {
                    if (auto* xid = xl ? xl->GetByType<RE::ExtraUniqueID>() : nullptr;
                        xid && xid->uniqueID == uid) {
                        held = true;
                        break;
                    }
                }
                if (held) {
                    break;
                }
            }
            if (held) {
                continue;  // still on the loaded follower — not stranded
            }
            // fall through: a LOADED holder that no longer carries it → genuinely
            // lost; recover the banked XP to the pouch (the safety net still works).
        }
        res.push_back({ gemIt->second, rec.level, rec.xp, key });
    }
    for (const auto& r : res) {
        spdlog::info("[pouch] RECOVERING stranded gem '{}' L{} xp={:.0f}",
                     g_gems[r.idx].def->gid, r.level, r.xp);
        g_sockets.erase(r.key);
        GiveGemInstance(r.idx, r.level, r.xp);
    }
    if (!res.empty()) {
        Notify(std::format("MEO: recovered {} lost gem(s) into your pouch, XP intact.",
                           res.size()));
        spdlog::info("[pouch] {} stranded gem(s) recovered", res.size());
    }
}

RE::ExtraDataList* FindInstanceXList(RE::TESObjectREFR* a_owner, RE::TESBoundObject* a_form,
                                    std::uint16_t a_uid);  // defined below

// m36l (marth cleanup): one-shot removal of ALL loose support gems from the
// player + the pouch, for wiping test-scaffold gems off a save. Dev-only,
// gated on bPurgeSupportGems, run once per load. Erases their loose (slot-0)
// co-save records first so RecoverStrandedGems can't re-add them. Socketed
// support gems are left alone (unsocket them first if you want those gone too).
void PurgeLooseSupportGems() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        return;
    }
    // Drop loose support-gem records (slot 0) so recovery won't resurrect them.
    std::erase_if(g_sockets, [](const auto& kv) {
        if ((kv.first & 0xFF) != 0) {
            return false;  // socketed slot — keep
        }
        auto gi = g_gemByGid.find(kv.second.gid);
        return gi != g_gemByGid.end() && g_gems[gi->second].def->isSupport;
    });
    int removed = 0;
    auto purge = [&](RE::TESObjectREFR* h) {
        if (!h) {
            return;
        }
        std::vector<std::pair<RE::TESBoundObject*, std::int32_t>> hits;
        for (const auto& [obj, data] : h->GetInventory(
                 [](RE::TESBoundObject& o) { return o.Is(RE::FormType::Misc); })) {
            auto it = g_gemByItem.find(obj->GetFormID());
            if (data.first > 0 && it != g_gemByItem.end() &&
                g_gems[it->second.first].def->isSupport) {
                hits.emplace_back(obj, data.first);
            }
        }
        for (auto& [obj, n] : hits) {
            h->RemoveItem(obj, n, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
            removed += n;
        }
    };
    purge(player);
    purge(PouchRef());
    if (removed > 0) {
        spdlog::info("[purge] removed {} loose support gem(s) from inventory + pouch", removed);
        Notify(std::format("MEO: removed {} support gem(s).", removed));
    } else {
        spdlog::info("[purge] no loose support gems to remove");
    }
}

void RouteGemsToPouch() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* pouch = PouchRef();
    if (!player || !pouch) {
        return;
    }
    // Snapshot first (moving invalidates the inventory iterator). XP instances
    // (uid + slot-0 record) move ONE AT A TIME so each hop's uid rewrite is
    // unambiguous; plain gems (no record) batch freely.
    struct Inst { RE::TESBoundObject* obj; std::uint16_t uid; SocketRecord rec; };
    std::vector<Inst>                                     instances;
    std::vector<std::pair<RE::TESBoundObject*, std::int32_t>> plains;
    for (const auto& [obj, data] : player->GetInventory(
             [](RE::TESBoundObject& o) { return o.Is(RE::FormType::Misc); })) {
        if (data.first <= 0 || !g_gemByItem.contains(obj->GetFormID())) {
            continue;
        }
        std::int32_t plain = data.first;
        if (data.second && data.second->extraLists) {
            for (auto* xl : *data.second->extraLists) {
                auto* xid = xl ? xl->GetByType<RE::ExtraUniqueID>() : nullptr;
                if (!xid) {
                    continue;
                }
                auto recIt = g_sockets.find(MakeKey(obj->GetFormID(), xid->uniqueID));
                if (recIt != g_sockets.end()) {
                    instances.push_back({ obj, xid->uniqueID, recIt->second });
                    plain -= std::max(xl->GetCount(), 1);
                }
            }
        }
        if (plain > 0) {
            plains.emplace_back(obj, plain);
        }
    }
    int moved = 0;
    for (auto& [obj, n] : plains) {
        player->RemoveItem(obj, n, RE::ITEM_REMOVE_REASON::kRemove, nullptr, pouch);
        moved += n;
    }
    // The engine rewrites a moved instance's uid (m19), and MISC gems aren't
    // enchanted so the event-driven rekey (enchant-only) never followed them:
    // the record stranded and the gem read as PLAIN, merging with the no-XP
    // stack (marth 2026-07-12). Diffing the pouch's uid-set across a single
    // move pins the arriving uid deterministically — rewrite or not — so the
    // record follows by hand, here, for MISC gems.
    auto pouchUids = [&](RE::FormID a_base, std::vector<std::uint16_t>& out) {
        auto* ch = pouch->GetInventoryChanges();
        if (!ch || !ch->entryList) {
            return;
        }
        for (auto* e : *ch->entryList) {
            if (!e || !e->object || e->object->GetFormID() != a_base || !e->extraLists) {
                continue;
            }
            for (auto* xl : *e->extraLists) {
                if (auto* xid = xl ? xl->GetByType<RE::ExtraUniqueID>() : nullptr) {
                    out.push_back(xid->uniqueID);
                }
            }
        }
    };
    for (auto& in : instances) {
        const RE::FormID base = in.obj->GetFormID();
        auto* xl = FindInstanceXList(player, in.obj, in.uid);
        if (!xl) {
            continue;  // vanished mid-pass; RecoverStrandedGems reclaims the record
        }
        std::vector<std::uint16_t> before;
        pouchUids(base, before);
        g_sockets.erase(MakeKey(base, in.uid));
        player->RemoveItem(in.obj, 1, RE::ITEM_REMOVE_REASON::kRemove, xl, pouch);
        std::vector<std::uint16_t> after;
        pouchUids(base, after);
        std::uint16_t newUid = in.uid;
        for (auto u : after) {
            if (std::find(before.begin(), before.end(), u) == before.end()) {
                newUid = u;
                break;
            }
        }
        g_sockets[MakeKey(base, newUid)] = in.rec;
        ++moved;
        if (newUid != in.uid) {
            spdlog::info("[pouch] gem {:08X} record followed uid {} -> {} (L{} xp {:.0f})",
                         base, in.uid, newUid, in.rec.level, in.rec.xp);
        }
    }
    if (moved > 0) {
        spdlog::info("[pouch] {} gem(s) tucked away", moved);
    }
}
RE::TESObjectMISC*      g_mentorGem = nullptr;
RE::TESWorldSpace*      g_soulCairn = nullptr;    // null = Dawnguard absent
RE::BGSLocationRefType* g_bossRefType = nullptr;
RE::BGSKeyword*         g_dragonKeyword = nullptr;
RE::BGSKeyword*         g_reusableSoulGemKW = nullptr;
bool                    g_mentorGranted = false;  // co-save v4
bool                    g_armorStarterGranted = false;  // co-save v6
// DESIGN §3 soul-feed Gem XP by soul size (petty..grand; black counts grand).
// m26b (marth 2026-07-10): soul feeding was power-leveling gems (a grand
// soul = half a level-I threshold) — cut ~80%. Socketed gem POWER is
// untouched ("skill gems are perfect"); this is only the soul->XP rate.
// Destroy-reclaim uses the same table, so the soul<->XP exchange stays
// symmetric. Enchanting SKILL xp per soul (kSoulSkillXP) unchanged.
constexpr float kSoulFeedXP[5] = { 1.0f, 2.5f, 5.0f, 12.0f, 40.0f };
// Filled vanilla soul gems (Skyrim.esm), petty..grand — gem destruction
// reclaims 1/10 of banked Gem XP into the largest of these it can afford.
constexpr RE::FormID kFilledSoulGemIDs[5] = { 0x02E4E3, 0x02E4E5, 0x02E4F3, 0x02E4FB, 0x02E4FF };
RE::TESSoulGem*      g_filledSoulGems[5] = {};

// MEO perks (DESIGN §6). MEO.esp-local FormIDs 0x810.. — see MEO_GenerateESP.
constexpr RE::FormID kPerkAttuneBase = 0x810;  // 0x810..0x814 = Attunement 1..5
constexpr RE::FormID kPerkGemCutter  = 0x815;
constexpr RE::FormID kPerkSoulFeeder = 0x816;
constexpr RE::FormID kPerkTwinned    = 0x817;  // Twinned Fitting: chest 2nd socket
constexpr RE::FormID kPerkJeweler    = 0x818;  // Master Jeweler: weapon 2nd socket
constexpr RE::FormID kPerkPyrestone  = 0x819;  // Pyrestone Affinity: Fire/Chaos +25% (m34)
constexpr RE::FormID kPerkFroststone = 0x81A;  // Froststone Affinity: Frost/Chaos +25%
constexpr RE::FormID kPerkStormstone = 0x81B;  // Stormstone Affinity: Shock/Chaos +25%
constexpr RE::FormID kPerkFacet      = 0x81C;  // Facet Insight: skill/attribute armor gems +25%
RE::BGSPerk* g_perkAttune[5] = {};
RE::BGSPerk* g_perkGemCutter = nullptr;
RE::BGSPerk* g_perkSoulFeeder = nullptr;
RE::BGSPerk* g_perkTwinned = nullptr;
RE::BGSPerk* g_perkJeweler = nullptr;
RE::BGSPerk* g_perkPyrestone = nullptr;   // m34 elemental affinities + Facet Insight
RE::BGSPerk* g_perkFroststone = nullptr;
RE::BGSPerk* g_perkStormstone = nullptr;
RE::BGSPerk* g_perkFacet = nullptr;
// m33: vanilla/Requiem "Arcane Blacksmith" (Skyrim.esm 0x05218E, overridden
// in place by Requiem). The engine hardcodes tempering of ENCHANTED items to
// this perk by FormID (it carries no entry points), so the only way to let
// socketed weapons be improved without it is to grant it. MEO converts all
// generic enchanted loot to sockets, so in practice this only frees socketed
// gear (+ artifacts) — marth's ruling 2026-07-12.
RE::BGSPerk* g_perkArcaneBlacksmith = nullptr;
bool         g_meoGrantedArcane = false;  // co-save v8: MEO added the perk (revocable)
bool         g_supportScaffoldGranted = false;  // co-save v9: test-scaffold support gems handed out
std::uint8_t g_handPlacedMask = 0;              // co-save v10: bitmask of hand-placed support gems dropped (m36i)
std::unordered_set<std::string> g_discoveredGems;  // co-save v11: gem gids the player has studied (m37 Enchanting XP)
bool g_needSeedDiscoveries = false;             // m37: pre-v11 save loaded — seed held gems silently, no XP burst
bool g_treeMode = false;  // MEO perks present in the WINNING enchanting tree (m51b) — never a plugin-name check
// Cached from the player's perks (refreshed on load + menu close).
int  g_attuneRank = 0;      // 0..5 → +5% gem magnitude per rank (v1.0.6 marth: was +8%, top-end too high)
bool g_hasGemCutter = false;  // +50% Gem XP
bool g_hasSoulFeeder = false; // soul feeding is twice as potent
bool g_hasTwinned = false;    // chest armor holds 2 linked gems
bool g_hasJeweler = false;    // weapons hold 2 linked gems
bool g_hasPyrestone = false;  // Fire/Chaos +25% (m34)
bool g_hasFroststone = false; // Frost/Chaos +25%
bool g_hasStormstone = false; // Shock/Chaos +25%
bool g_hasFacet = false;      // skill/attribute armor gems +25%

void SetupLog() {
    auto logDir = SKSE::log::log_directory();
    if (!logDir) {
        SKSE::stl::report_and_fail("MEO: unable to resolve the SKSE log directory");
    }
    auto logPath = *logDir / "MEO.log";
    auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(logPath.string(), true);
    auto logger = std::make_shared<spdlog::logger>("global", std::move(sink));
    spdlog::set_default_logger(std::move(logger));
    spdlog::set_level(spdlog::level::info);
    spdlog::flush_on(spdlog::level::info);
}

// ── m22: per-list calibration (installer-derived rider recipes) ───────
// The installer reads the load order's own generic loot lines and writes
// SKSE/Plugins/MEO/meo_calibration.json. A family named there gets EXACTLY
// that rider set (an empty list clears the compiled default — the list's
// recipe is authoritative); families absent keep compiled defaults.
struct CalRider {
    std::string plugin;
    RE::FormID  fid = 0;
    float       ratio = 0.0f;   // ratio mode: magnitude = primary x ratio
    float       absMag = 0.0f;  // m32 absolute mode: flat magnitude (dur-anchored primaries)
    float       dur = 0.0f;
};
std::unordered_map<std::string, std::vector<CalRider>> g_calibration;
// m28: rank ladder — gem level -> the list's kin MGEF of that tier (higher
// ranks carry protection keywords the list's spells check on the target).
struct CalLevel { std::string plugin; RE::FormID fid = 0; };
std::unordered_map<std::string, std::array<CalLevel, 5>> g_calLevels;
// m35b: per-list magnitude curve derived by the installer from THIS load
// order's own enchant strengths (marth: derive, don't hardcode). Overrides
// the compiled catalog curve when present; families absent keep the default.
std::unordered_map<std::string, std::array<float, 5>> g_calCurves;

// m23 loot conversion (marth: covered enchanted generics CONVERT, never
// vanish): at spawn/acquire, "Iron Sword of Embers" becomes an Iron Sword
// with a Fire gem socketed and ACTIVE, level I/II rolled with the same
// sliders as loose drops. The installer derives this table per list.
struct CalConversion {
    std::string plugin;
    RE::FormID  fid = 0;
    std::string basePlugin;
    RE::FormID  baseFid = 0;
    std::string family;
};
std::vector<CalConversion> g_calConversions;

struct ConvTarget {
    RE::TESBoundObject* base = nullptr;
    int                 gemIdx = -1;
};
std::unordered_map<RE::FormID, ConvTarget> g_convert;  // runtime item id -> target

// m52 uncovered-generic strip (bAllowUncoveredGenerics OFF): enchanted generics
// MEO cannot cleanly convert. Synthesis TAGS them (never destroys); the DLL swaps
// the enchanted base for the plain base at runtime ONLY when the toggle is OFF —
// same base-swap machinery as conversion, minus the gem. Never an ExtraDataList
// strip (these are base-enchanted forms, not instance enchants). Artifacts/
// uniques/quest are never tagged (no StripBase target in the installer).
struct CalUncovered {
    std::string plugin;      RE::FormID fid = 0;
    std::string basePlugin;  RE::FormID baseFid = 0;
};
std::vector<CalUncovered> g_calUncovered;
std::unordered_map<RE::FormID, RE::TESBoundObject*> g_stripUncovered;  // ench base id -> plain base

// m52: a base is worth sweeping if it converts, OR (toggle OFF) it strips. The
// pre-check gates (cell-attach, container-sink) use this so a strip-only holder
// isn't skipped as "nothing to do".
inline bool NeedsSweep(RE::FormID a_id) {
    return g_convert.contains(a_id) ||
           (!g_allowUncoveredGenerics && g_stripUncovered.contains(a_id));
}
// Defined far below with the conversion sweeps; ReadConfig's ON->OFF strip task
// (above that definition) needs the declaration first — single TU, no header.
int ConvertInventory(RE::TESObjectREFR* a_holder);

// ── Phase 3: minted (runtime) gem families ────────────────────────────
// The installer's MintFamilies promotes uncovered enchant clusters onto the
// ESP's reserved pool (MISC 0xB00+, INVARIANTS 23/26) and describes them in
// the calibration's additive "minted" section. The DLL registers each as a
// full gem family at data-load: same leveling/socket/convert machinery,
// but CONVERSION-ONLY (never pushed into spawn/vendor pools — marth
// 2026-07-16). Co-saves store the minted gid string, so a family that
// vanishes (mod removed, calibration regenerated) leaves dormant records —
// exactly the curated missing-master behavior.
struct CalMinted {
    std::string gid, name, plugin, domain, theme, gclass;
    RE::FormID  mgefID = 0;
    std::array<float, 5>      curve{};
    std::array<RE::FormID, 5> forms{};
    float dur = 0.0f;
    float xpMult = 1.0f;
    // Multi-effect recipes (marth: parity): real companions adopted at mint
    // time, carried exactly like curated calibration riders (ratio vs the
    // primary; ratio 0 = scripted zero-magnitude proc).
    std::vector<CalRider> riders;
};
std::vector<CalMinted> g_calMinted;
// Owned, ADDRESS-STABLE backing for runtime GemDefs: kGems entries are
// static and ResolvedGem::def / g_gemByGid string_views alias them; minted
// defs get the same lifetime guarantee from a deque (elements never move)
// + strings that are never touched after registration.
struct MintedDef {
    meo::GemDef def{};
    std::string gid, name, plugin;
};
std::deque<MintedDef> g_mintedDefs;

// Reserved pool floor: minted families may only bind MISC forms at/above
// this — anything below is curated/frozen space a corrupt calibration must
// never be able to capture.
constexpr RE::FormID kPoolFloor = 0xB00;

static void LoadCalibration() {
    constexpr const char* kPath = "Data/SKSE/Plugins/MEO/meo_calibration.json";
    std::ifstream f(kPath);
    if (!f) {
        spdlog::info("no calibration file ({}) — compiled rider defaults in force", kPath);
        return;
    }
    // m35: reset before load so a re-read never accumulates stale entries.
    g_calibration.clear();
    g_calLevels.clear();
    g_calCurves.clear();
    g_calConversions.clear();
    g_calUncovered.clear();
    g_calMinted.clear();
    nlohmann::json j;
    try {
        f >> j;
    } catch (const std::exception& ex) {
        spdlog::error("calibration JSON unreadable ({}): {} — compiled defaults in force",
                      kPath, ex.what());
        return;
    }
    // m35: families and conversions parse INDEPENDENTLY — a typo in one
    // family's rider must not take the whole 10k-row conversion table down
    // with it (that reverts loot conversion to nothing, silently).
    try {
        for (const auto& [fam, val] : j.at("families").items()) {
            std::vector<CalRider> rs;
            for (const auto& r : val.at("riders")) {
                CalRider cr;
                cr.plugin = r.at("plugin").get<std::string>();
                cr.fid = static_cast<RE::FormID>(
                    std::stoul(r.at("fid").get<std::string>(), nullptr, 16));
                cr.ratio = r.value("ratio", 0.0f);
                cr.absMag = r.value("mag", 0.0f);  // m32: absolute recipes
                cr.dur = r.value("dur", 0.0f);
                rs.push_back(std::move(cr));
            }
            g_calibration[fam] = std::move(rs);
            if (val.contains("levels")) {
                std::array<CalLevel, 5> lv{};
                int i = 0;
                for (const auto& l : val.at("levels")) {
                    if (i >= 5) {
                        break;
                    }
                    lv[i].plugin = l.at("plugin").get<std::string>();
                    lv[i].fid = static_cast<RE::FormID>(
                        std::stoul(l.at("fid").get<std::string>(), nullptr, 16));
                    ++i;
                }
                g_calLevels[fam] = lv;
            }
            if (val.contains("curve")) {  // m35b: per-list magnitude curve
                std::array<float, 5> cv{};
                int i = 0;
                for (const auto& m : val.at("curve")) {
                    if (i >= 5) {
                        break;
                    }
                    cv[i++] = m.get<float>();
                }
                if (i == 5) {
                    g_calCurves[fam] = cv;
                }
            }
        }
    } catch (const std::exception& ex) {
        spdlog::error("calibration families parse failed ({}): {} — riders/ladders default",
                      kPath, ex.what());
        g_calibration.clear();
        g_calLevels.clear();   // m35: keep ladders and riders consistent
        g_calCurves.clear();
    }
    try {
        if (j.contains("conversions")) {
            for (const auto& c : j.at("conversions")) {
                CalConversion cc;
                cc.plugin = c.at("plugin").get<std::string>();
                cc.fid = static_cast<RE::FormID>(
                    std::stoul(c.at("fid").get<std::string>(), nullptr, 16));
                cc.basePlugin = c.at("basePlugin").get<std::string>();
                cc.baseFid = static_cast<RE::FormID>(
                    std::stoul(c.at("baseFid").get<std::string>(), nullptr, 16));
                cc.family = c.at("family").get<std::string>();
                g_calConversions.push_back(std::move(cc));
            }
        }
    } catch (const std::exception& ex) {
        spdlog::error("calibration conversions parse failed ({}): {} — no loot conversion",
                      kPath, ex.what());
        g_calConversions.clear();
    }
    // m52 uncovered-strip tag — own try/catch, failure clears only itself (a dead
    // section = strip feature inert, nothing destroyed). Same shape as conversions.
    try {
        if (j.contains("uncovered")) {
            for (const auto& u : j.at("uncovered")) {
                CalUncovered cu;
                cu.plugin = u.at("plugin").get<std::string>();
                cu.fid = static_cast<RE::FormID>(
                    std::stoul(u.at("fid").get<std::string>(), nullptr, 16));
                cu.basePlugin = u.at("basePlugin").get<std::string>();
                cu.baseFid = static_cast<RE::FormID>(
                    std::stoul(u.at("baseFid").get<std::string>(), nullptr, 16));
                g_calUncovered.push_back(std::move(cu));
            }
        }
    } catch (const std::exception& ex) {
        spdlog::error("calibration uncovered parse failed ({}): {} — no uncovered strip",
                      kPath, ex.what());
        g_calUncovered.clear();
    }
    // Phase 3 "minted" section — parsed PER ENTRY, unlike the families block
    // above: one malformed minted family must cost only itself, never the
    // whole section (and never riders/ladders/conversions — those blocks
    // already parsed). Absent section = nothing minted, zero-cost.
    if (j.contains("minted")) {
        int bad = 0;
        for (const auto& [gid, v] : j.at("minted").items()) {
            try {
                CalMinted cm;
                cm.gid = gid;
                // Namespace guard (INVARIANTS 26): the co-save gid space is
                // shared with curated gids; only the installer's x_ shape may
                // arrive here.
                if (cm.gid.rfind("x_", 0) != 0) {
                    throw std::runtime_error("gid not in the minted x_ namespace");
                }
                cm.name = v.at("name").get<std::string>();
                cm.plugin = v.at("plugin").get<std::string>();
                cm.domain = v.at("domain").get<std::string>();
                if (cm.domain != "weapon" && cm.domain != "armor") {
                    throw std::runtime_error("domain must be weapon|armor");
                }
                cm.theme = v.value("theme", std::string("ARCANE"));
                cm.gclass = v.value("gclass", std::string("LINEAR"));
                cm.mgefID = static_cast<RE::FormID>(
                    std::stoul(v.at("mgef").get<std::string>(), nullptr, 16));
                int i = 0;
                for (const auto& m : v.at("curve")) {
                    if (i >= 5) break;
                    cm.curve[i++] = m.get<float>();
                }
                if (i != 5) {
                    throw std::runtime_error("curve must be 5 positive floats");
                }
                for (int k = 0; k < 5; ++k) {  // ALL five, not just L1 (F2)
                    if (cm.curve[k] <= 0.0f) {
                        throw std::runtime_error("curve must be 5 positive floats");
                    }
                }
                const auto& forms = v.at("forms");
                for (int lv = 1; lv <= 5; ++lv) {
                    auto fid = static_cast<RE::FormID>(std::stoul(
                        forms.at(std::to_string(lv)).get<std::string>(), nullptr, 16));
                    // Pool-floor guard: a corrupt/hand-edited calibration must
                    // never bind a minted family onto curated/frozen forms.
                    if (fid < kPoolFloor) {
                        throw std::runtime_error("form below the reserved pool floor");
                    }
                    cm.forms[lv - 1] = fid;
                }
                cm.dur = v.value("duration", 0.0f);
                cm.xpMult = v.value("xp_mult", 1.0f);
                if (v.contains("riders")) {
                    for (const auto& r : v.at("riders")) {
                        if (cm.riders.size() >= 4) {
                            spdlog::warn("minted '{}': >4 riders — extras dropped", gid);
                            break;
                        }
                        CalRider cr;
                        cr.plugin = r.at("plugin").get<std::string>();
                        cr.fid = static_cast<RE::FormID>(
                            std::stoul(r.at("fid").get<std::string>(), nullptr, 16));
                        cr.ratio = r.value("ratio", 0.0f);
                        cr.absMag = r.value("mag", 0.0f);
                        cr.dur = r.value("dur", 0.0f);
                        cm.riders.push_back(std::move(cr));
                    }
                }
                g_calMinted.push_back(std::move(cm));
            } catch (const std::exception& ex) {
                ++bad;
                spdlog::warn("minted '{}' rejected: {} — family skipped", gid, ex.what());
            }
        }
        if (!g_calMinted.empty() || bad) {
            spdlog::info("calibration: {} minted famil(ies) parsed, {} rejected",
                         g_calMinted.size(), bad);
        }
    }
    spdlog::info("calibration: {} family recipe(s), {} conversion(s) loaded from {}",
                 g_calibration.size(), g_calConversions.size(), kPath);
}

// Phase 3: minted-family enum mapping. Theme only drives the elemental-
// affinity perk multiplier for minted gems (they join no spawn pools);
// unknown strings land on Arcane, the neutral bucket.
meo::Theme MintedTheme(const std::string& s) {
    if (s == "FIRE")  return meo::Theme::kFire;
    if (s == "FROST") return meo::Theme::kFrost;
    if (s == "SHOCK") return meo::Theme::kShock;
    if (s == "DRAIN") return meo::Theme::kDrain;
    return meo::Theme::kArcane;
}
meo::GemClass MintedClass(const std::string& s) {
    return s == "ABSORB" ? meo::GemClass::kAbsorb : meo::GemClass::kLinear;
}

// m51 F5: is this enchant one MEO built? Same signature DispelStaleGemEffects
// has trusted since m24b — an engine-created (FF) enchantment carrying
// kCostOverride, which MEO sets unconditionally in RebuildInstanceEnchant and a
// vanilla player-crafted enchant never has. Used to exempt MEO's own self-heal
// from the bConvertPlayerEnchants toggle: the toggle is about FOREIGN enchants.
bool IsMEOBuiltEnchant(const RE::EnchantmentItem* a_ench) {
    return a_ench && a_ench->GetFormID() >= 0xFF000000u &&
           a_ench->data.flags.any(RE::EnchantmentItem::EnchantmentFlag::kCostOverride);
}

// m51 F3 / ENGINE_NOTES §2 trap 5: the instance name WITHOUT the temper suffix.
// `displayName` carries "(Fine)" once the engine's GetDisplayName reconcile has
// run; `customNameLength` is the length without it, and is only meaningful when
// the name really is a custom override. Any string surgery on an instance name
// must go through here — a raw displayName compare silently fails on every
// tempered item.
std::string NameWithoutTemper(const RE::ExtraTextDisplayData* a_xText) {
    if (!a_xText) return {};
    const char* dn = a_xText->displayName.c_str();
    if (!dn || !*dn) return {};
    std::string s(dn);
    // IsPlayerSet() IS the ownerInstance == kCustomName test, and spells the
    // scoped enumerator correctly (a bare RE::ExtraTextDisplayData::kCustomName
    // does not compile — scoped-enum enumerators aren't injected into the class).
    if (a_xText->IsPlayerSet()) {
        const auto n = static_cast<std::size_t>(a_xText->customNameLength);
        if (n > 0 && n <= s.size()) s.resize(n);
    }
    return s;
}

// m51 F-T1: does the winning skill perk tree actually contain this perk?
// Breadth-first over the node graph; the tree is a DAG (nodes can share
// children), so a visited set is required or a diamond re-walks forever.
bool TreeContainsPerk(const RE::BGSSkillPerkTreeNode* a_root, const RE::BGSPerk* a_perk) {
    if (!a_root || !a_perk) return false;
    std::vector<const RE::BGSSkillPerkTreeNode*> queue{ a_root };
    std::unordered_set<const RE::BGSSkillPerkTreeNode*> seen{ a_root };
    for (std::size_t i = 0; i < queue.size(); ++i) {
        const auto* node = queue[i];
        if (node->perk == a_perk) return true;
        for (const auto* kid : node->children) {
            if (kid && seen.insert(kid).second) queue.push_back(kid);
        }
    }
    return false;
}

float GemBaseMag(const meo::GemDef* a_def, int a_lvIdx);  // m52c: defined below

void ResolveCatalog() {
    auto* dh = RE::TESDataHandler::GetSingleton();
    if (!dh) {
        spdlog::error("TESDataHandler missing — catalog not resolved");
        return;
    }
    g_echoShareSpell = dh->LookupForm<RE::SpellItem>(kEchoShareSpellID, kPluginName);  // m36
    if (!g_echoShareSpell) {
        spdlog::warn("Echo share spell {:X} not found — armor follower-share disabled", kEchoShareSpellID);
    } else {
        // m37b: armor Echo shares a CONSTANT-EFFECT/SELF gem effect (e.g. FortifyCarry).
        // Such effects apply ONLY as an ability — a fire-and-forget CAST never delivers
        // them (why armor Echo-share never worked). Retype our DLL-owned scratch share
        // spell to a constant-effect self ABILITY at load so AddSpell auto-applies its
        // (runtime-rewritten) effect to recipients. Extends the approved "DLL rewrites
        // this one scratch spell at runtime" exception (see INVARIANTS).
        g_echoShareSpell->data.spellType   = RE::MagicSystem::SpellType::kAbility;
        g_echoShareSpell->data.castingType = RE::MagicSystem::CastingType::kConstantEffect;
        g_echoShareSpell->data.delivery    = RE::MagicSystem::Delivery::kSelf;
    }
    // m37c (Phase B): the Echo share ability POOL — one dedicated spell per recipient
    // so distinct shares never collide on one form. Retype each to a constant-effect
    // self ability at load (before StartEchoHeartbeat), same as the legacy spell.
    for (int i = 0; i < kEchoPoolSize; ++i) {
        g_echoPool[i] = dh->LookupForm<RE::SpellItem>(kEchoPoolBaseID + i, kPluginName);
        if (g_echoPool[i]) {
            g_echoPool[i]->data.spellType   = RE::MagicSystem::SpellType::kAbility;
            g_echoPool[i]->data.castingType = RE::MagicSystem::CastingType::kConstantEffect;
            g_echoPool[i]->data.delivery    = RE::MagicSystem::Delivery::kSelf;
        } else {
            spdlog::warn("Echo pool spell {:X} missing — regenerate MEO.esp (Phase B pool)", kEchoPoolBaseID + i);
        }
    }
    g_markerSelfMgef = dh->LookupForm<RE::EffectSetting>(kMarkerSelfMgefID, kPluginName);  // m37c filler
    g_pouchSpell = dh->LookupForm<RE::SpellItem>(kPouchSpellID, kPluginName);
    if (!g_pouchSpell) {
        spdlog::error("Gem Pouch power not found in {} — is the ESP enabled?", kPluginName);
    }
    int ok = 0;
    // m46: compiled family names, lowercased — the relabel guard below must
    // never let a family relabel INTO a name another curated family owns.
    std::unordered_set<std::string> famNames;
    for (const auto& d : meo::kGems) {
        std::string n(d.name);
        for (auto& c : n) c = static_cast<char>(std::tolower(c));
        famNames.insert(std::move(n));
    }
    // m52 (marth's deck: Chaos shows as Fire, Fire shows unknown): every
    // catalog gem's base MGEF, so a ladder rung that IS another family's
    // effect (name-kin collided across families) can be refused below.
    std::unordered_map<RE::EffectSetting*, std::string_view> baseMgefs;
    for (const auto& d2 : meo::kGems) {
        if (d2.isSupport) continue;
        if (auto* bm = dh->LookupForm<RE::EffectSetting>(d2.mgefID, d2.plugin)) {
            baseMgefs.emplace(bm, d2.gid);
        }
    }
    // m52c (audit: units): every positive magnitude the list's own enchants use per
    // MGEF, so a gem's curve units (percent vs fraction) can be matched to the list's.
    std::unordered_map<const RE::EffectSetting*, std::vector<float>> enchMags;
    for (auto* en : dh->GetFormArray<RE::EnchantmentItem>()) {
        if (!en) continue;
        for (auto* ef : en->effects) {
            if (ef && ef->baseEffect && ef->effectItem.magnitude > 0.0f) {
                enchMags[ef->baseEffect].push_back(ef->effectItem.magnitude);
            }
        }
    }
    for (const auto& def : meo::kGems) {
        ResolvedGem rg;
        rg.def = &def;
        rg.mgef = dh->LookupForm<RE::EffectSetting>(def.mgefID, def.plugin);
        rg.mgefLv.fill(rg.mgef);
        if (auto lvIt = g_calLevels.find(def.gid); lvIt != g_calLevels.end() && rg.mgef) {
            std::string ladder;
            int hiddenRungs = 0;
            int condRungs = 0;   // m52c
            int shapeRungs = 0;  // m52c
            std::string_view foreign;  // gid of another gem whose base effect a rung IS
            for (int l = 0; l < 5; ++l) {
                if (auto* m = dh->LookupForm<RE::EffectSetting>(lvIt->second[l].fid,
                                                               lvIt->second[l].plugin)) {
                    // m52: older calibration carries Thaumaturgy's hidden
                    // Spell-Strike perk MGEFs on the top rungs — keep the
                    // previous level's effect instead.
                    // m52c (audit: Chaos Frost/Shock parts won L4-5): a conditioned rung on
                    // an unconditioned base, or a rung with another archetype/AV than the
                    // base, is a different effect — same treatment as a hidden rung.
                    const bool hiddenRung =
                        m->data.flags.any(RE::EffectSetting::EffectSettingData::Flag::kHideInUI);
                    const bool condRung = m != rg.mgef && m->conditions.head && !rg.mgef->conditions.head;
                    const bool shapeRung = m != rg.mgef &&
                                           (m->data.archetype != rg.mgef->data.archetype ||
                                            m->data.primaryAV != rg.mgef->data.primaryAV);
                    if (hiddenRung || condRung || shapeRung) {
                        if (hiddenRung) {
                            ++hiddenRungs;
                        } else if (condRung) {
                            ++condRungs;
                        } else {
                            ++shapeRungs;
                        }
                        if (l > 0) rg.mgefLv[l] = rg.mgefLv[l - 1];
                    } else {
                        rg.mgefLv[l] = m;
                        if (m != rg.mgef) {
                            if (auto bit = baseMgefs.find(m); bit != baseMgefs.end()) {
                                foreign = bit->second;
                            }
                        }
                    }
                }
            }
            if (!foreign.empty()) {
                spdlog::info("[catalog] '{}' ladder dropped: rung is '{}''s base effect", def.gid, foreign);
                rg.mgefLv.fill(rg.mgef);
                hiddenRungs = condRungs = shapeRungs = 0;
            } else if (hiddenRungs || condRungs || shapeRungs) {
                spdlog::info("[catalog] '{}' ladder: {} hidden, {} conditioned, {} foreign-shape rung(s) rejected",
                             def.gid, hiddenRungs, condRungs, shapeRungs);
            }
            for (int l = 0; l < 5; ++l) {
                ladder += std::format("{}{}", l ? "/" : "", rg.mgefLv[l] == rg.mgef ? "-" : "+");
            }
            for (int l = 1; l < 5; ++l) {  // m29: name what each new rung grants
                if (!rg.mgefLv[l] || rg.mgefLv[l] == rg.mgefLv[l - 1]) {
                    continue;
                }
                const char* d = rg.mgefLv[l]->magicItemDescription.c_str();
                if (!d || !*d) {
                    continue;
                }
                std::string s(d);
                if (const auto dot = s.find(". "); dot != std::string::npos) {
                    s = s.substr(dot + 2);  // drop the base stat sentence
                } else {
                    continue;  // single-sentence description: no side grant
                }
                std::erase(s, '<');
                std::erase(s, '>');
                while (!s.empty() && (s.back() == ' ' || s.back() == '.')) {
                    s.pop_back();
                }
                if (!s.empty()) {
                    rg.lvNotes.emplace_back(l + 1, s + ".");
                }
            }
            if (ladder.find('+') != std::string::npos) {
                spdlog::info("[catalog] '{}' rank ladder active ({})", def.gid, ladder);
            }
        }
        if (rg.mgef) {
            // m52c (audit: units): the gem curve is in catalog units; the list's MGEF may
            // store fractions (0.2 = 20%) or percent (20). Majority vote over the list's
            // own enchant magnitudes on this base MGEF (same rule as the generator).
            if (auto mit = enchMags.find(rg.mgef); mit != enchMags.end() && !mit->second.empty()) {
                float cmax = 0.0f;
                for (int l = 0; l < 5; ++l) cmax = std::max(cmax, GemBaseMag(&def, l));
                std::size_t nLow = 0, nHigh = 0;
                for (float v : mit->second) {
                    nLow += v <= 1.0f;
                    nHigh += v > 1.5f;
                }
                const std::size_t n = mit->second.size();
                if (cmax > 1.0f && nLow * 2 > n) {
                    rg.unitFactor = 0.01f;
                    spdlog::info("[catalog] '{}' units: list stores fractions ({}/{} enchants <= 1) -> engine x0.01",
                                 def.gid, nLow, n);
                } else if (cmax <= 1.0f && nHigh * 2 > n) {
                    rg.unitFactor = 100.0f;
                    spdlog::info("[catalog] '{}' units: list stores percent ({}/{} enchants > 1.5) -> engine x100",
                                 def.gid, nHigh, n);
                }
            }
            const char* live = rg.mgef->GetName();
            if (live && *live) {
                std::string a(live), b(def.name);
                auto lower = [](std::string s) {
                    for (auto& c : s) c = static_cast<char>(std::tolower(c));
                    return s;
                };
                a = lower(a); b = lower(b);
                if (a.find(b) == std::string::npos && b.find(a) == std::string::npos) {
                    // m46 (marth's deck: chaos presented as a second 'Fire
                    // Damage'): the m27 relabel is for single-effect identity
                    // swaps (the validated armor-pen case). A COMPONENT rename
                    // must not rebrand a multi-component recipe (chaos's fire
                    // primary got renamed; the family is still tri-element),
                    // and a relabel must never LAND ON a name another curated
                    // family owns — that's two families with one face.
                    if (def.nRiders > 0) {
                        spdlog::info("[catalog] '{}' relabel to '{}' suppressed: "
                                     "multi-component recipe keeps its family name",
                                     def.name, live);
                    } else if (famNames.contains(a)) {
                        spdlog::info("[catalog] '{}' relabel to '{}' suppressed: "
                                     "collides with another family's name",
                                     def.name, live);
                    } else {
                        rg.liveName = live;
                        spdlog::info("[catalog] '{}' relabeled '{}' — the list renamed its effect",
                                     def.name, live);
                    }
                }
            }
        }
        if (!rg.mgef && !def.isSupport) {  // support gems have NO MGEF by design (inert alone) — not "disabled"
            spdlog::warn("gem '{}' disabled: MGEF {:06X} not found in {}", def.gid, def.mgefID, def.plugin);
        }
        if (auto cal = g_calibration.find(def.gid); cal != g_calibration.end()) {
            for (const auto& cr : cal->second) {
                if (rg.nRiders >= 4) {
                    spdlog::warn("gem '{}': calibration has >4 riders — extras dropped", def.gid);
                    break;
                }
                auto* m = dh->LookupForm<RE::EffectSetting>(cr.fid, cr.plugin);
                if (!m) {
                    spdlog::warn("gem '{}' calibration rider {:06X} not found in {} — skipped",
                                 def.gid, cr.fid, cr.plugin);
                    continue;
                }
                rg.riders[rg.nRiders++] = { m, cr.ratio, cr.absMag, cr.dur };
            }
            if (def.nRiders > 0 && rg.nRiders == 0) {
                spdlog::info("gem '{}': calibration cleared compiled rider default "
                             "(this list's recipe is plain)", def.gid);
            }
        } else {
            for (int r = 0; r < def.nRiders; ++r) {
                auto* m = dh->LookupForm<RE::EffectSetting>(def.riders[r].mgefID,
                                                            def.riders[r].plugin);
                if (!m) {
                    spdlog::warn("gem '{}' rider {:06X} not found in {} — rider skipped",
                                 def.gid, def.riders[r].mgefID, def.riders[r].plugin);
                    continue;
                }
                rg.riders[rg.nRiders++] = { m, def.riders[r].ratio, 0.0f, def.riders[r].duration };
            }
        }
        const int levels = def.singleLevel ? 1 : 5;
        RE::TESObjectMISC* prev = nullptr;
        for (int lv = 0; lv < levels; ++lv) {
            rg.items[lv] = dh->LookupForm<RE::TESObjectMISC>(def.gemItem[lv], kPluginName);
            // Gems are not sellable (marth): they live in the hidden pouch so a
            // vendor never sees them, and a zero gold value closes any transient
            // window where one sits in visible inventory. The ESP bakes 0 too.
            if (rg.items[lv]) {
                rg.items[lv]->value = 0;
            }
            // Short-curve gems (e.g. Muffle) pad higher levels with the top
            // form; map each distinct form to its FIRST level only. m36: support
            // gems have no MGEF (inert alone) but are still real socketable
            // items, so register them by isSupport too.
            if (rg.items[lv] && (rg.mgef || rg.def->isSupport) && rg.items[lv] != prev) {
                g_gemByItem[rg.items[lv]->GetFormID()] = { static_cast<int>(g_gems.size()), lv + 1 };
                if (!rg.liveName.empty()) {  // m27: item names follow the live effect
                    rg.items[lv]->fullName = RE::BSFixedString(
                        (levels == 1) ? std::format("{} Gem", rg.liveName)
                                      : std::format("{} {}", rg.liveName, meo::kRoman[lv]));
                }
            }
            prev = rg.items[lv];
        }
        g_gemByGid[def.gid] = static_cast<int>(g_gems.size());
        if (rg.mgef || def.isSupport) {  // supports register + function via isSupport — count them live
            ++ok;
        }
        g_gems.push_back(rg);
    }
    // ── Phase 3 second pass: register minted families from the calibration ──
    // Same machinery as compiled families (socket, level, convert, perks),
    // with three differences: the GemDef lives in g_mintedDefs (owned,
    // address-stable — g_gemByGid string_views and ResolvedGem::def alias
    // it), items are the ESP's reserved pool forms (renamed at runtime, the
    // baked "Uncut Gem" is only the no-calibration fallback face), and the
    // family NEVER enters spawn/vendor pools (rg.minted, marth 2026-07-16).
    int mintedOk = 0;
    for (const auto& cm : g_calMinted) {
        if (g_gemByGid.contains(cm.gid)) {
            spdlog::warn("minted '{}' skipped: gid already registered", cm.gid);
            continue;
        }
        bool formClash = false;
        for (int lv = 0; lv < 5; ++lv) {
            auto* it = dh->LookupForm<RE::TESObjectMISC>(cm.forms[lv], kPluginName);
            if (it && g_gemByItem.contains(it->GetFormID())) {
                formClash = true;
            }
        }
        if (formClash) {  // two families on one slot = two species on one form
            spdlog::warn("minted '{}' skipped: pool form already bound to another family "
                         "(corrupt assignments/calibration?)", cm.gid);
            continue;
        }
        auto& md = g_mintedDefs.emplace_back();
        md.gid = cm.gid;
        md.name = cm.name;
        md.plugin = cm.plugin;
        auto& d = md.def;
        d.gid = md.gid.c_str();
        d.name = md.name.c_str();
        d.plugin = md.plugin.c_str();
        d.mgefID = cm.mgefID;
        for (int lv = 0; lv < 5; ++lv) {
            d.magnitude[lv] = cm.curve[lv];
            d.gemItem[lv] = cm.forms[lv];
        }
        d.duration = cm.dur;
        d.xpMult = cm.xpMult;
        d.singleLevel = false;
        d.spawnWeight = 0;  // belt-and-suspenders: pools also skip rg.minted
        d.isArmor = (cm.domain == "armor");
        d.theme = MintedTheme(cm.theme);
        d.gclass = MintedClass(cm.gclass);
        d.isSupport = false;
        d.nRiders = 0;

        ResolvedGem rg;
        rg.def = &d;
        rg.minted = true;
        rg.mgef = dh->LookupForm<RE::EffectSetting>(d.mgefID, d.plugin);
        // F1 (Fable review): resolve ALL 5 pool forms BEFORE going live. A
        // family with a live MGEF but missing forms would convert and socket,
        // then destroy gem+XP on unsocket (GiveGemInstance null-form no-op
        // AFTER the record is erased). Stale-ESP-vs-newer-calibration is the
        // exact drift class that ships in the field — register DISABLED.
        std::array<RE::TESObjectMISC*, 5> its{};
        bool formsOk = true;
        for (int lv = 0; lv < 5; ++lv) {
            its[lv] = dh->LookupForm<RE::TESObjectMISC>(d.gemItem[lv], kPluginName);
            formsOk = formsOk && its[lv] != nullptr;
        }
        if (!formsOk && rg.mgef) {
            spdlog::warn("minted '{}' disabled: pool form(s) missing — MEO.esp older "
                         "than the calibration?", d.gid);
            rg.mgef = nullptr;
        } else if (!rg.mgef) {
            // Enchant mod removed but calibration is stale: register disabled
            // (dense indexes, conversions skip it, StampInstance refuses it) —
            // the curated missing-master posture exactly.
            spdlog::warn("minted '{}' disabled: MGEF {:06X} not found in {}",
                         d.gid, d.mgefID, d.plugin);
        }
        rg.mgefLv.fill(rg.mgef);
        // Adopted riders (live families only — disabled minted carry none),
        // resolved exactly like curated calibration riders.
        if (rg.mgef) {
            for (const auto& cr : cm.riders) {
                if (rg.nRiders >= 4) {
                    break;  // parse already warned
                }
                auto* rm = dh->LookupForm<RE::EffectSetting>(cr.fid, cr.plugin);
                if (!rm) {
                    spdlog::warn("minted '{}' rider {:06X} not found in {} — rider skipped",
                                 d.gid, cr.fid, cr.plugin);
                    continue;
                }
                rg.riders[rg.nRiders++] = { rm, cr.ratio, cr.absMag, cr.dur };
            }
        }
        // Minted pool forms ALWAYS need their runtime name (the ESP bakes the
        // placeholder). Prefer the live MGEF name — the calibration name was
        // sampled at patch time and the list may have renamed since (m27).
        const char* live = rg.mgef ? rg.mgef->GetName() : nullptr;
        rg.liveName = (live && *live) ? live : md.name;
        // F4: strip a leading [Tag] group — minted deliberately targets
        // un-curated modded effects where bracket tags are common, and
        // Lorerim-class UI suites strip them from names (rename trap 3 /
        // INVARIANT 4, the M2i lesson).
        if (!rg.liveName.empty() && rg.liveName.front() == '[') {
            if (auto e = rg.liveName.find(']'); e != std::string::npos) {
                std::size_t s = e + 1;
                while (s < rg.liveName.size() && rg.liveName[s] == ' ') {
                    ++s;
                }
                if (s < rg.liveName.size()) {
                    rg.liveName = rg.liveName.substr(s);
                }
            }
        }
        RE::TESObjectMISC* prev = nullptr;
        for (int lv = 0; lv < 5; ++lv) {
            rg.items[lv] = its[lv];
            if (rg.items[lv]) {
                rg.items[lv]->value = 0;  // same not-sellable rule as curated gems
            }
            if (rg.items[lv] && rg.mgef && rg.items[lv] != prev) {
                g_gemByItem[rg.items[lv]->GetFormID()] = { static_cast<int>(g_gems.size()), lv + 1 };
                rg.items[lv]->fullName = RE::BSFixedString(
                    std::format("{} {}", rg.liveName, meo::kRoman[lv]));
            }
            prev = rg.items[lv];
        }
        g_gemByGid[d.gid] = static_cast<int>(g_gems.size());
        if (rg.mgef) {
            ++mintedOk;
            spdlog::info("[catalog] minted '{}' live: '{}' {} {} rider(s), slot forms {:06X}..{:06X}",
                         d.gid, rg.liveName, cm.domain, rg.nRiders, d.gemItem[0], d.gemItem[4]);
        }
        g_gems.push_back(std::move(rg));
    }
    if (!g_calMinted.empty()) {
        spdlog::info("[catalog] minted families: {} live of {} parsed",
                     mintedOk, g_calMinted.size());
    }
    // Weighted spawn pools: each gem is pushed spawnWeight times so a uniform
    // pick becomes a tier rarity curve (S rarest — see SPAWN_WEIGHT). Corpse
    // drops pull weapon+armor; world-weapon stamps pull weapon-domain only.
    for (std::size_t i = 0; i < g_gems.size(); ++i) {
        if (g_gems[i].minted) {
            continue;  // Phase 3: minted = conversion-only, never a world/corpse drop
        }
        if (g_gems[i].def->isSupport) {
            g_supportGems.push_back(static_cast<int>(i));  // m36h: boss-loot pool (tier I)
            continue;
        }
        if (g_gems[i].mgef && !g_gems[i].def->singleLevel) {
            for (int w = 0, n = std::max<int>(g_gems[i].def->spawnWeight, 1); w < n; ++w) {
                g_corpseGems.push_back(static_cast<int>(i));
                if (!g_gems[i].def->isArmor) {
                    g_lootableGems.push_back(static_cast<int>(i));
                }
            }
        }
    }
    // m19: per-archetype themed pools — copies = spawnWeight × theme weight × 4,
    // with S-tier (spawnWeight 1) halved again so rares are rarer on enemies
    // than in world drops (anti-farm, DESIGN §3 post-strip economy).
    for (int a = 0; a < static_cast<int>(Arch::kCount); ++a) {
        for (std::size_t i = 0; i < g_gems.size(); ++i) {
            const auto* def = g_gems[i].def;
            if (g_gems[i].minted) {
                continue;  // Phase 3: conversion-only (spawnWeight 0 would zero copies anyway)
            }
            if (!g_gems[i].mgef || def->singleLevel) {
                continue;
            }
            const float tw = kArchThemeW[a][static_cast<int>(def->theme)];
            const float sPenalty = (def->spawnWeight <= 1) ? 0.5f : 1.0f;
            const int copies = static_cast<int>(std::lround(def->spawnWeight * tw * 4.0f * sPenalty));
            for (int w = 0; w < copies; ++w) {
                g_npcPool[a][def->isArmor ? 1 : 0].push_back(static_cast<int>(i));
            }
        }
    }
    g_kwNPC = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("ActorTypeNPC");
    g_kwUndead = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("ActorTypeUndead");
    if (!g_kwNPC) {
        spdlog::warn("[npc] ActorTypeNPC keyword not found — enemy socket spawns disabled");
    }
    // M3d forms. Skyrim.esm forms are unconditional; Dawnguard gates Mentor.
    g_pouchCont = dh->LookupForm<RE::TESObjectCONT>(kPouchContID, kPluginName);
    if (!g_pouchCont) {
        spdlog::error("Gem Pouch container 0x{:X} not found in {} — ESP older than the DLL?",
                      kPouchContID, kPluginName);
    }
    g_mentorGem = dh->LookupForm<RE::TESObjectMISC>(kMentorGemID, kPluginName);
    g_soulCairn = dh->LookupForm<RE::TESWorldSpace>(kSoulCairnWorldID, "Dawnguard.esm");
    g_bossRefType = dh->LookupForm<RE::BGSLocationRefType>(kBossLocRefTypeID, "Skyrim.esm");
    g_dragonKeyword = dh->LookupForm<RE::BGSKeyword>(kDragonKeywordID, "Skyrim.esm");
    g_reusableSoulGemKW = dh->LookupForm<RE::BGSKeyword>(kReusableSoulGemKW, "Skyrim.esm");
    for (int i = 0; i < 5; ++i) {
        g_filledSoulGems[i] = dh->LookupForm<RE::TESSoulGem>(kFilledSoulGemIDs[i], "Skyrim.esm");
        g_perkAttune[i] = dh->LookupForm<RE::BGSPerk>(kPerkAttuneBase + i, kPluginName);
    }
    g_perkGemCutter = dh->LookupForm<RE::BGSPerk>(kPerkGemCutter, kPluginName);
    g_perkSoulFeeder = dh->LookupForm<RE::BGSPerk>(kPerkSoulFeeder, kPluginName);
    g_perkTwinned = dh->LookupForm<RE::BGSPerk>(kPerkTwinned, kPluginName);
    g_perkJeweler = dh->LookupForm<RE::BGSPerk>(kPerkJeweler, kPluginName);
    g_perkPyrestone = dh->LookupForm<RE::BGSPerk>(kPerkPyrestone, kPluginName);
    g_perkFroststone = dh->LookupForm<RE::BGSPerk>(kPerkFroststone, kPluginName);
    g_perkStormstone = dh->LookupForm<RE::BGSPerk>(kPerkStormstone, kPluginName);
    g_perkFacet = dh->LookupForm<RE::BGSPerk>(kPerkFacet, kPluginName);
    g_perkArcaneBlacksmith = dh->LookupForm<RE::BGSPerk>(0x05218E, "Skyrim.esm");
    // Tree mode: the installer-generated patch replaces the enchanting perk
    // tree with MEO's perks, so the player earns them with perk points and
    // the interim skill-based auto-grant must stand down.
    // m51 F-T1: "presence is not integrity" (ANTI_PATTERNS). A patch file being
    // LOADED does not mean its AVEnchanting tree WON: another enchanting overhaul
    // (Ordinator, Vokrii, Thaumaturgy, Master of One...) loading after it takes the
    // whole record, tree included, and MEO's perks vanish from the UI. Standing
    // down auto-grant on presence alone left the player unable to earn Attunement
    // by ANY route — silent, permanent, and indistinguishable from "gems are weak".
    // So resolve the WINNING tree and require it to actually contain our perk.
    // m51b (marth): NO PLUGIN-NAME GATE. The old check was
    // `LookupModByName("MEO - Patch.esp")` — the filename the RETIRED standalone
    // exe wrote. Synthesis names a group's output plugin after the GROUP (the same
    // fact behind the MEO.esp shadowing guard), so that file does not exist on a
    // modern install: tree mode was DEAD for every Synthesis user since v1.0.5,
    // the patcher put MEO's perks in the tree, and the DLL kept granting them free
    // by skill anyway. Whether the perk is in the WINNING tree is the whole
    // question, and it doesn't care what anyone named their output plugin.
    //
    // NOT LookupByEditorID for the AVIF: that map only holds form types that store
    // an editorID at runtime (~15 of them; ActorValueInfo is NOT one) — it would
    // compile clean and nullptr for every user, then read as "someone overrode us".
    // po3 Tweaks caches all editorIDs and LoreRim ships it, so the deck would have
    // PASSED a check broken for everyone else. ENGINE_NOTES §9. Ask the engine's
    // own AV table instead.
    auto* avl = RE::ActorValueList::GetSingleton();
    const auto* avEnch = avl ? avl->GetActorValue(RE::ActorValue::kEnchanting) : nullptr;
    g_treeMode = false;
    for (auto* p : g_perkAttune) {  // any rank vouches for the tree
        if (avEnch && p && TreeContainsPerk(avEnch->perkTree, p)) { g_treeMode = true; break; }
    }
    // Bad load order stays a SILENT failure by design (marth 2026-07-19): one log
    // line, no in-game nagging. The auto-grant fallback is what keeps Attunement
    // reachable — that is the fix, not the messaging.
    spdlog::info("[perks] MEO perks in the winning enchanting tree: {} — {}",
                 g_treeMode ? "yes" : "no",
                 g_treeMode ? "tree mode, auto-grant off"
                            : "granting by Enchanting skill (run the MEO patcher and load "
                              "its output after other enchanting overhauls to use the tree)");
    // m23: resolve the loot-conversion table against the live load order.
    // NOT LookupForm<TESBoundObject>: that template gates on T::FORMTYPE, and
    // TESBoundObject is an intermediate class with no FORMTYPE of its own
    // (inherits TESForm's FormType::None), so it rejects EVERY real form —
    // shipped as 0.31.0's "0 live, 10146 skipped". Look up as TESForm and
    // As<> down, the cast MenuUnsocket/DestroyGem already prove in the field.
    int convOk = 0, convItemMiss = 0, convBaseMiss = 0, convGemMiss = 0;
    for (const auto& cc : g_calConversions) {
        auto* itemForm = dh->LookupForm(cc.fid, cc.plugin);
        auto* baseForm = dh->LookupForm(cc.baseFid, cc.basePlugin);
        auto* item = itemForm ? itemForm->As<RE::TESBoundObject>() : nullptr;
        auto* base = baseForm ? baseForm->As<RE::TESBoundObject>() : nullptr;
        const auto gid = g_gemByGid.find(cc.family);
        if (!item) { ++convItemMiss; continue; }
        if (!base) { ++convBaseMiss; continue; }
        if (gid == g_gemByGid.end() || !g_gems[gid->second].mgef) { ++convGemMiss; continue; }
        g_convert[item->GetFormID()] = { base, gid->second };
        ++convOk;
    }
    // m35 (audit): drop any row whose TARGET base is itself a conversion
    // source — that would re-arm the arrival sink every pass (item dup / hang).
    int convCyclic = 0;
    for (auto it = g_convert.begin(); it != g_convert.end();) {
        if (it->second.base && g_convert.contains(it->second.base->GetFormID())) {
            it = g_convert.erase(it);
            ++convCyclic;
        } else {
            ++it;
        }
    }
    if (convCyclic > 0) {
        spdlog::warn("[convert] dropped {} cyclic conversion(s) — target was also a source", convCyclic);
    }
    if (convOk + convItemMiss + convBaseMiss + convGemMiss > 0) {
        spdlog::info("[convert] table resolved: {} live, {} skipped (item {}, base {}, gem {})",
                     convOk, convItemMiss + convBaseMiss + convGemMiss,
                     convItemMiss, convBaseMiss, convGemMiss);
    }
    // m52: resolve the uncovered-strip table the same way. Two integrity guards:
    // (1) DISJOINTNESS — if a fid is already a conversion source, conversion wins
    // (an item with a family must never be stripped); (2) never-remove-without-
    // replace — a row whose plain-base target is unresolvable is dropped, so the
    // strip can only ever swap to a live form, never delete-and-vanish. A target
    // that is itself a strip/convert source is dropped (cyclic).
    g_stripUncovered.clear();
    int upOk = 0, upItemMiss = 0, upBaseMiss = 0, upConvWins = 0;
    for (const auto& cu : g_calUncovered) {
        auto* itemForm = dh->LookupForm(cu.fid, cu.plugin);
        auto* item = itemForm ? itemForm->As<RE::TESBoundObject>() : nullptr;
        if (!item) { ++upItemMiss; continue; }
        if (g_convert.contains(item->GetFormID())) { ++upConvWins; continue; }
        auto* baseForm = dh->LookupForm(cu.baseFid, cu.basePlugin);
        auto* base = baseForm ? baseForm->As<RE::TESBoundObject>() : nullptr;
        if (!base) { ++upBaseMiss; continue; }  // never remove without a live replacement
        g_stripUncovered[item->GetFormID()] = base;
        ++upOk;
    }
    int upCyclic = 0;
    for (auto it = g_stripUncovered.begin(); it != g_stripUncovered.end();) {
        const auto tid = it->second->GetFormID();
        if (g_stripUncovered.contains(tid) || g_convert.contains(tid)) {
            it = g_stripUncovered.erase(it);
            ++upCyclic;
        } else {
            ++it;
        }
    }
    if (upOk + upItemMiss + upBaseMiss + upConvWins + upCyclic > 0) {
        spdlog::info("[strip] uncovered table resolved: {} live, skipped (item {}, base {}, "
                     "conv-wins {}, cyclic {})",
                     upOk, upItemMiss, upBaseMiss, upConvWins, upCyclic);
    }
    spdlog::info("catalog resolved: {}/{} gems live (+{} minted), {} socketable gem items, pouch={}, "
                 "mentor={}, soulCairn={}, bossType={}",
                 ok, std::size(meo::kGems), mintedOk, g_gemByItem.size(),
                 g_pouchSpell ? "ok" : "MISSING", g_mentorGem ? "ok" : "MISSING",
                 g_soulCairn ? "ok" : "absent", g_bossRefType ? "ok" : "MISSING");
}

// Sockets an item can hold (m13 multi-socket). Boots are excluded upstream
// (ineligible). Gloves are dual by default; chest needs Twinned Fitting and
// weapons need Master Jeweler (3b-2 socket perks). Everything else is single.
int SocketCapacity(RE::TESBoundObject* a_obj) {
    if (auto* armo = a_obj ? a_obj->As<RE::TESObjectARMO>() : nullptr) {
        if (armo->HasPartOf(RE::BGSBipedObjectForm::BipedObjectSlot::kHands)) {
            return 2;  // gloves
        }
        if (g_hasTwinned && armo->HasPartOf(RE::BGSBipedObjectForm::BipedObjectSlot::kBody)) {
            return 2;  // Twinned Fitting: chest
        }
        return 1;
    }
    if (a_obj && a_obj->Is(RE::FormType::Weapon) && g_hasJeweler) {
        return 2;  // Master Jeweler: weapons
    }
    return 1;
}

// Rebuild an instance's SINGLE combined enchantment from ALL its filled socket
// slots. One created enchant carries one Effect per gem; the name lists them.
// No filled slots -> strip the enchant + name. Caller applies the worn ability.
// This is the multi-socket core: every socket/unsocket/level-up rebuilds here.
// m34 (DESIGN §6): elemental affinities + Facet Insight, each +25%. Chaos is
// every element, so all three affinities stack on it. Facet Insight covers
// skill (SKILL) and attribute (LINEAR) armor gems — not resist/utility.
// m35b: base magnitude — the installer's per-list derived curve if present,
// else the compiled catalog default. All magnitude reads go through here.
float GemBaseMag(const meo::GemDef* a_def, int a_lvIdx) {
    const int li = std::clamp(a_lvIdx, 0, 4);
    if (auto it = g_calCurves.find(a_def->gid); it != g_calCurves.end()) {
        return it->second[li];
    }
    return a_def->magnitude[li];
}

float GemPerkMult(const meo::GemDef* a_def) {
    if (!a_def) {
        return 1.0f;
    }
    float m = 1.0f;
    const bool chaos = std::strcmp(a_def->gid, "chaos") == 0;
    if (g_hasPyrestone && (a_def->theme == meo::Theme::kFire || chaos)) m += 0.25f;
    if (g_hasFroststone && (a_def->theme == meo::Theme::kFrost || chaos)) m += 0.25f;
    if (g_hasStormstone && (a_def->theme == meo::Theme::kShock || chaos)) m += 0.25f;
    if (g_hasFacet && a_def->isArmor &&
        (a_def->gclass == meo::GemClass::kSkill || a_def->gclass == meo::GemClass::kLinear)) {
        m += 0.25f;
    }
    return m;
}

bool IsWornXList(const RE::ExtraDataList* a_xl);  // defined below

// m35c (DESIGN §"Stacking cap"): across ALL worn gear, only the two
// highest-level instances of a given effect (gid) contribute; the 3rd+ copy
// is fully inert. Returns the worn instance-keys that ARE active (top 2 per
// gid). Rebuilds consult this so a single stat caps at 2 x V regardless of
// how many pieces carry it — socket layout adds breadth, not runaway.
// LIMITATION (v1.0.6): enforced at REBUILD time only (socket/unsocket/level/
// load) — a plain equip swap fires no rebuild, so a 3rd copy can transiently
// over-apply until the next socket action/load. This player-inventory scan is
// also why the cap needs applyCap/owner-gating (its absence caused build-B1's
// NPC-gear strip). Both go away in the v1.0.7 runtime tally-cap — see
// Docs/ROADMAP-1.0.7-tally-cap.md (reconcile over the active-effect list).
std::unordered_set<InstKey> WornActiveEffectKeys() {
    std::unordered_set<InstKey> active;
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* changes = player ? player->GetInventoryChanges() : nullptr;
    if (!changes || !changes->entryList) {
        return active;
    }
    struct Inst { InstKey key; std::string gid; int level; };
    std::unordered_map<std::string, std::vector<Inst>> byGid;
    for (auto* entry : *changes->entryList) {
        if (!entry || !entry->object || !entry->extraLists) {
            continue;
        }
        for (auto* xl : *entry->extraLists) {
            if (!xl || !IsWornXList(xl)) {
                continue;
            }
            auto* xid = xl->GetByType<RE::ExtraUniqueID>();
            if (!xid) {
                continue;
            }
            for (int s = 0; s < kMaxSockets; ++s) {
                const InstKey k = MakeKey(entry->object->GetFormID(), xid->uniqueID,
                                          static_cast<std::uint8_t>(s));
                auto it = g_sockets.find(k);
                if (it != g_sockets.end()) {
                    byGid[it->second.gid].push_back({ k, it->second.gid, it->second.level });
                }
            }
        }
    }
    for (auto& [gid, v] : byGid) {
        std::sort(v.begin(), v.end(), [](const Inst& a, const Inst& b) {
            return a.level != b.level ? a.level > b.level : a.key > b.key;  // stable, level desc
        });
        for (std::size_t i = 0; i < v.size() && i < 2; ++i) {
            active.insert(v[i].key);
        }
    }
    return active;
}

// m35c: how many worn socketed instances share this effect. The cap only
// redistributes (needs a full worn rebuild) when this exceeds 2; otherwise
// the cheap single-item path is correct.
int WornGidCount(std::string_view a_gid) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* changes = player ? player->GetInventoryChanges() : nullptr;
    if (!changes || !changes->entryList) {
        return 0;
    }
    int n = 0;
    for (auto* entry : *changes->entryList) {
        if (!entry || !entry->object || !entry->extraLists) {
            continue;
        }
        for (auto* xl : *entry->extraLists) {
            if (!xl || !IsWornXList(xl)) {
                continue;
            }
            auto* xid = xl->GetByType<RE::ExtraUniqueID>();
            if (!xid) {
                continue;
            }
            for (int s = 0; s < kMaxSockets; ++s) {
                auto it = g_sockets.find(MakeKey(entry->object->GetFormID(), xid->uniqueID,
                                                 static_cast<std::uint8_t>(s)));
                if (it != g_sockets.end() && it->second.gid == a_gid) {
                    ++n;
                }
            }
        }
    }
    return n;
}

// m36: the element rule (Echo; mirrors the element perks): Fire/Frost/Shock/Chaos
// gems. Theme buckets kFire/kFrost/kShock hold both the damage (weapon) and resist
// (armor) gems of that element; Chaos lives in kArcane so it's matched by gid.
// Focus does NOT use this — see FocusBoosts (decided by class).
bool IsElementalGem(const ResolvedGem* a_rg) {
    if (!a_rg) {
        return false;
    }
    const auto t = a_rg->def->theme;
    return t == meo::Theme::kFire || t == meo::Theme::kFrost || t == meo::Theme::kShock ||
           std::string_view(a_rg->def->gid) == "chaos";
}

// Focus boosts any linked gem whose effect scales by magnitude, decided by
// catalog class (never by gid): skill, linear (incl. minted gems), resist, absorb.
// Binary/control/stagger/soul-trap gems are excluded: a % lift is meaningless
// (on/off) or moves a level/fraction threshold rather than strength.
bool FocusBoosts(const ResolvedGem* a_rg) {
    if (!a_rg || !a_rg->def || a_rg->def->isSupport) {
        return false;
    }
    switch (a_rg->def->gclass) {
        case meo::GemClass::kSkill:
        case meo::GemClass::kLinear:
        case meo::GemClass::kResist:
        case meo::GemClass::kAbsorb:
            return true;
        default:
            return false;
    }
}

// m36: an item is LINKED when exactly one support gem shares it with exactly one
// normal gem (the pairing that lets the support transform the normal, DESIGN §5).
bool ItemIsLinked(RE::FormID a_base, std::uint16_t a_uid) {
    int support = 0, normal = 0;
    for (int s = 0; s < kMaxSockets; ++s) {
        auto it = g_sockets.find(MakeKey(a_base, a_uid, static_cast<std::uint8_t>(s)));
        if (it == g_sockets.end()) {
            continue;
        }
        auto gi = g_gemByGid.find(it->second.gid);
        if (gi == g_gemByGid.end()) {
            continue;
        }
        (g_gems[gi->second].def->isSupport ? support : normal)++;
    }
    return support == 1 && normal == 1;
}

// m36: does this item instance already hold a Conduit? A Conduit is the adapter
// that lets its item accept an OFF-domain normal gem (DESIGN §5).
bool ItemHasConduit(RE::FormID a_base, std::uint16_t a_uid) {
    for (int s = 0; s < kMaxSockets; ++s) {
        auto it = g_sockets.find(MakeKey(a_base, a_uid, static_cast<std::uint8_t>(s)));
        if (it == g_sockets.end()) {
            continue;
        }
        auto gi = g_gemByGid.find(it->second.gid);
        if (gi != g_gemByGid.end() && g_gems[gi->second].def->isSupport &&
            g_gems[gi->second].def->supportType == meo::SupportType::kConduit) {
            return true;
        }
    }
    return false;
}

// m36: Conduit maps a linked OFF-domain gem onto the catalog's same-theme
// sibling of the ITEM's domain, and applies that sibling's own per-list
// calibrated effect (a Fire Damage weapon gem in armor -> the Resist Fire armor
// gem). Reusing the sibling's curve keeps units honest (no damage-vs-resist
// transfer). nullptr = no clean mapping for this theme -> the gem stays inert.
const ResolvedGem* ConduitSibling(const ResolvedGem* a_normal, bool a_itemIsArmor) {
    if (!a_normal) {
        return nullptr;
    }
    for (const auto& g : g_gems) {
        if (g.def->isSupport || !g.mgef || g.minted) {
            // minted: conversion-only — auto-derived curves stay out of the
            // Conduit's implicit cross-domain mapping (curated families cover
            // every theme in both domains anyway, so this is unreachable in
            // practice; the guard makes it policy).
            continue;
        }
        if (g.def->isArmor == a_itemIsArmor && g.def->theme == a_normal->def->theme) {
            return &g;
        }
    }
    return nullptr;
}

// m50 (deck load-CTD 2026-07-17, MEO.dll+0x7C4EB): CommonLibSSE-NG's
// ExtraDataList::RemoveByType NULL-DEREFS when the removal EMPTIES the list —
// its head-removal loop re-derefs the new head with no null check (`while
// (GetData()->GetType() == type)` after `GetData() = GetData()->next`), and the
// trailing prev/cur walk then derefs `GetData()->next` on the emptied list.
// Any xlist that is exactly {kEnchantment, kTextDisplayData} detonates it —
// and that is precisely the shape a container-minted converted item (m47/m48
// recipe) has once the engine's per-container uid rewrite has cost it its
// ExtraUniqueID node across a save/load (field case: bought 'Res Shock I Iron
// Boots' 00012E4B, kPostLoadGame ConvertInventory sweep -> ConvertInstance
// Enchant strip). Replacement with identical semantics, null-safe end to end:
// GetByType + Remove both guard the empty list and take the engine's own
// BSReadWriteLock; delete matches what NG's RemoveByType does per node
// (virtual scalar-deleting dtor). One node per type is an engine invariant
// (the presence BITFIELD can only encode presence, not multiplicity), so the
// loop runs at most once per type in practice; the break is defensive —
// never delete a node that failed to unlink.
void SafeRemoveAllByType(RE::ExtraDataList* a_xList, RE::ExtraDataType a_type) {
    if (!a_xList) {
        return;
    }
    while (auto* node = a_xList->GetByType(a_type)) {
        if (!a_xList->Remove(a_type, node)) {
            break;
        }
        delete node;
    }
}

// m37 (Echo aura): bidirectional follower-share. Each SOURCE actor's shared Echo
// payload is cached and only recomputed when a socket/equip change flags us dirty
// (marth: don't scan every tick — scan when sockets switch).
struct EchoPayload { RE::EffectSetting* mgef = nullptr; float mag = 0.0f; std::string_view gid; };
std::unordered_map<RE::FormID, EchoPayload> g_echoPayloads;  // source actor FormID -> shared effect (main-thread only)
std::unordered_map<RE::FormID, std::uint64_t> g_echoApplied;  // recipient FormID -> applied share-set signature (main-thread only)
std::unordered_map<RE::FormID, int>           g_echoPoolIdx;  // recipient FormID -> pool slot index (stable while receiving)
std::atomic<bool> g_echoDirty{true};  // set on socket/equip change (any thread); heartbeat capture-and-clears

// m53: a weapon's enchant magic effect is NOT gated by the engine's friendly-
// fire rules — it lands on whatever the blade contacts: enemies, allies, the
// player, AND the wielder (a melee scrum, or impact catching the swinger). The
// engine's friendly-fire toggle and Precision only suppress the *physical* hit,
// never the enchant's magic effect (field-confirmed: a follower's Magicka Damage
// gem drained a nearby ally AND its own wielder). Every MEO weapon gem is
// detrimental-to-target, so we bake an "enemies only" gate onto each minted
// WEAPON effect: two ANDed conditions evaluated on the struck actor (Subject /
// kSelf) —
//   Subject.GetIsID(Player)      == 0   (never the player)
//   Subject.GetPlayerTeammate    == 0   (never a follower — and never the
//                                         wielder himself, a teammate)
// An enemy is neither, so both pass and the effect applies as before. (Armor
// gems are constant-self on the wearer — never gated.) This is the same intent
// as the Echo weapon-AoE teammate skip, applied to the static enchant.
//
// IDEMPOTENT: AddWeaponEnchantment dedupes to a SHARED FF form (ENGINE_NOTES §8)
// and RebuildInstanceEnchant re-runs constantly (load reapply, cap redistribute,
// MCM/transfers), so a naive prepend would grow the condition chain without
// bound on that shared form (the retired m35d/m19f restamp class). Minted effect
// entries are born bare, so a non-null conditions.head means "already gated" —
// skip. (Never copy incoming CTDA either — none exists on our mints.)
static void GateWeaponEffectToEnemies(RE::Effect* a_ef) {
    if (!a_ef || a_ef->conditions.head) {
        return;  // null, or already gated (idempotent on the deduped shared form)
    }
    // Player NPC_ base (0x7) — resolves post-kDataLoaded on every rebuild path;
    // cache it. If it ever fails to resolve, skip gating this build rather than
    // pass GetIsID(nullptr) (which would silently degrade to teammate-only).
    static RE::TESForm* s_playerBase = RE::TESForm::LookupByID(0x00000007);
    if (!s_playerBase) {
        spdlog::error("[m53] Player base 0x7 unresolved — weapon effect left ungated");
        return;
    }
    using OpCode = RE::CONDITION_ITEM_DATA::OpCode;
    using FID    = RE::FUNCTION_DATA::FunctionID;
    auto make = [](FID a_fn, void* a_param0) -> RE::TESConditionItem* {
        auto* it = new RE::TESConditionItem();
        it->next = nullptr;
        it->data.comparisonValue.f = 0.0f;
        it->data.flags.opCode = OpCode::kEqualTo;  // function result == 0 → passes
        it->data.flags.isOR = false;               // AND with the rest of the chain
        it->data.flags.usesAliases = false;
        it->data.flags.global = false;
        it->data.flags.usePackData = false;
        it->data.flags.swapTarget = false;
        it->data.object = RE::CONDITIONITEMOBJECT::kSelf;  // run on the struck actor
        it->data.functionData.function = a_fn;
        it->data.functionData.params[0] = a_param0;
        it->data.functionData.params[1] = nullptr;
        return it;
    };
    auto* cNotPlayer   = make(FID::kGetIsID, s_playerBase);  // Subject.GetIsID(Player)==0
    auto* cNotTeammate = make(FID::kGetPlayerTeammate, nullptr);  // Subject.GetPlayerTeammate==0
    cNotPlayer->next   = cNotTeammate;
    cNotTeammate->next = nullptr;              // bare by construction (guard above)
    a_ef->conditions.head = cNotPlayer;        // publish next before head (benign vs readers)
}

void RebuildInstanceEnchant(RE::TESBoundObject* a_base, RE::ExtraDataList* a_xList,
                            RE::Actor* a_owner = nullptr) {
    auto* xid = a_xList ? a_xList->GetByType<RE::ExtraUniqueID>() : nullptr;
    if (!a_base || !xid) {
        return;
    }
    if (a_base->Is(RE::FormType::Armor)) {  // m37: only armor rebuilds can affect Echo-share
        g_echoDirty = true;                 // worn socket state may have changed -> recompute next tick
    }
    const std::uint16_t uid = xid->uniqueID;
    const bool          isArmor = a_base->Is(RE::FormType::Armor);

    struct Filled { const ResolvedGem* rg; int lvIdx; };
    // m35c: worn items enforce the 2-of-a-kind stacking cap; a 3rd+ copy of
    // an effect across worn gear contributes nothing.
    const bool worn = IsWornXList(a_xList);
    // m38e: the 2-of-a-kind cap is a PLAYER stat-stacking limit. Applying it to a
    // follower/NPC-worn item would STRIP the enchant — WornActiveEffectKeys scans
    // the player's inventory only, so a non-player key is never "active" and every
    // gem caps out. Cap only player-worn items; nullptr owner = legacy player/
    // non-worn callers, unchanged.
    const bool applyCap = worn && (!a_owner || a_owner->IsPlayerRef());
    const std::unordered_set<InstKey> active = applyCap ? WornActiveEffectKeys()
                                                        : std::unordered_set<InstKey>{};
    std::vector<Filled> filled;
    // m36: a support gem (Echo/Conduit/Focus) has no effect of its own. When
    // exactly ONE support shares the item with exactly ONE normal gem it is
    // LINKED and transforms that normal gem; a lone support, or two supports,
    // is inert. Supports are collected apart from the effect-producing normals.
    const ResolvedGem* support = nullptr;
    int supportCount = 0;
    int supportTier = 1;
    for (int slot = 0; slot < kMaxSockets; ++slot) {
        const InstKey key = MakeKey(a_base->GetFormID(), uid, static_cast<std::uint8_t>(slot));
        auto it = g_sockets.find(key);
        if (it == g_sockets.end()) {
            continue;
        }
        auto gemIt = g_gemByGid.find(it->second.gid);
        if (gemIt == g_gemByGid.end()) {
            continue;
        }
        const ResolvedGem* rg = &g_gems[gemIt->second];
        if (rg->def->isSupport) {
            ++supportCount;
            support = rg;
            supportTier = std::clamp<int>(it->second.level, 1, 3);
            continue;  // no direct effect
        }
        if (!rg->mgef) {
            continue;  // disabled normal gem (missing master)
        }
        if (applyCap && !active.contains(key)) {
            continue;  // m35c: capped 3rd+ same-effect copy — inert
        }
        filled.push_back({ rg, std::clamp<int>(it->second.level, 1, 5) - 1 });
    }
    const bool linked = (supportCount == 1 && filled.size() == 1);
    if (!linked) {
        support = nullptr;  // inert unless it's a clean 1-support + 1-normal pair
    }
    // m36: an OFF-domain normal gem only has an effect through a linked Conduit
    // adapting it. Without that (Conduit removed, or not linked) it must stay
    // inert — never apply its native cross-domain effect (a weapon damage MGEF
    // riding armor could damage the wearer).
    const bool conduitLinked =
        support && support->def->supportType == meo::SupportType::kConduit;
    if (!conduitLinked) {
        std::erase_if(filled, [&](const Filled& f) { return f.rg->def->isArmor != isArmor; });
    }
    if (filled.empty()) {  // no normal gem left — return the item to plain (a
        SafeRemoveAllByType(a_xList, RE::ExtraDataType::kEnchantment);      // lone or
        SafeRemoveAllByType(a_xList, RE::ExtraDataType::kTextDisplayData);  // double
        return;                                                            // support is inert
    }
    // m36: Focus lifts a linked magnitude-scaling gem (skill/linear/resist/absorb
    // class) by +20/35/50% by tier.
    float supportMag = 1.0f;
    if (support && support->def->supportType == meo::SupportType::kFocus &&
        FocusBoosts(filled[0].rg)) {
        supportMag = 1.0f + support->def->tierParam[supportTier - 1];
    }
    // m36: Conduit adapts a linked OFF-domain gem — its effect is replaced by the
    // same-theme sibling of the ITEM's domain, at that sibling's own calibrated
    // magnitude × Conduit's transfer ratio (tierParam). A same-domain gem passes
    // through unchanged; an off-domain gem with no clean sibling is inert.
    const ResolvedGem* conduitTarget = nullptr;
    float              conduitRatio = 1.0f;
    if (support && support->def->supportType == meo::SupportType::kConduit &&
        filled[0].rg->def->isArmor != isArmor) {
        conduitTarget = ConduitSibling(filled[0].rg, isArmor);
        conduitRatio = support->def->tierParam[supportTier - 1];
        if (!conduitTarget) {  // off-domain gem, no mapping for this theme — inert
            SafeRemoveAllByType(a_xList, RE::ExtraDataType::kEnchantment);
            SafeRemoveAllByType(a_xList, RE::ExtraDataType::kTextDisplayData);
            return;
        }
    }
    // m36: Echo on a WEAPON gives the linked on-hit effect an area (AoE) that
    // grows with tier. Start with the obvious damaging elemental gems (marth);
    // more gems opt in as their linkage is added. (Armor Echo = follower-share,
    // a runtime heartbeat handled separately.)
    int echoArea = 0;
    if (support && support->def->supportType == meo::SupportType::kEcho &&
        !isArmor && IsElementalGem(filled[0].rg)) {
        echoArea = static_cast<int>(std::lround(support->def->tierParam[supportTier - 1] * 15.0f));
    }
    // m36: spell out the linkage so "kind of works" reports have a paper trail.
    if (support) {
        const char* type = support->def->supportType == meo::SupportType::kFocus     ? "Focus"
                           : support->def->supportType == meo::SupportType::kConduit  ? "Conduit"
                           : support->def->supportType == meo::SupportType::kEcho     ? "Echo"
                                                                                      : "?";
        spdlog::info("[link] {:08X}/{} {} T{} + '{}' L{} ({}): focusMag={:.2f} conduit->{} echoArea={} "
                     "elemental={}",
                     a_base->GetFormID(), uid, type, supportTier, filled[0].rg->def->gid,
                     filled[0].lvIdx + 1, isArmor ? "armor" : "weapon", supportMag,
                     conduitTarget ? conduitTarget->def->gid : "-", echoArea,
                     IsElementalGem(filled[0].rg));
    } else if (supportCount > 0) {
        spdlog::info("[link] {:08X}/{} has {} support(s) but is NOT linked (need exactly 1 support "
                     "+ 1 normal) — support inert", a_base->GetFormID(), uid, supportCount);
    }

    // One primary effect per filled socket, plus that gem's recipe riders
    // (m21, marth: gems mirror the load order's elemental recipe — frost
    // carries slow, shock carries magicka bite — at ratio × primary).
    // m36: when Conduit remaps, the single effect is the sibling's (no riders).
    std::size_t nEff = 0;
    for (const auto& f : filled) {
        nEff += 1;
        if (!conduitTarget) {
            for (int r = 0; r < f.rg->nRiders; ++r) {
                nEff += f.rg->riders[r].mgef != nullptr;
            }
        }
    }
    RE::BSTArray<RE::Effect> effects;
    effects.resize(nEff);
    std::string namePart;
    std::size_t e = 0;
    int         premiumGold = 0;  // m38c: gold this socket adds, summed by tier
    for (std::size_t i = 0; i < filled.size(); ++i) {
        // m36: Conduit substitutes the item-domain sibling gem for effect
        // purposes; the normal gem's LEVEL still drives the tier.
        const ResolvedGem* eg = conduitTarget ? conduitTarget : filled[i].rg;
        const int          lvIdx = filled[i].lvIdx;
        premiumGold += kSocketTierValue[std::clamp(lvIdx, 0, 4)];
        // Master power scale (MCM) × Gem Attunement (+5%/rank) × affinity/
        // Facet Insight (+25% each, DESIGN §6); × Focus boost or Conduit ratio.
        const float baseMag =
            GemBaseMag(eg->def, lvIdx) * g_magnitudeMult *
            (1.0f + 0.05f * g_attuneRank) * GemPerkMult(eg->def);
        const float primaryMag = conduitTarget ? baseMag * conduitRatio : baseMag * supportMag;
        auto& eff = effects[e++];
        eff.baseEffect = eg->mgefLv[lvIdx];  // m28: rank ladder
        eff.effectItem.magnitude = primaryMag * eg->unitFactor;  // m52c: list units (riders keep unscaled primaryMag)
        eff.effectItem.area = echoArea;  // m36: Echo weapon AoE (0 otherwise)
        eff.effectItem.duration = static_cast<std::uint32_t>(eg->def->duration);
        eff.cost = 0.0f;
        if (!conduitTarget) {
            for (int r = 0; r < filled[i].rg->nRiders; ++r) {
                const auto& rd = filled[i].rg->riders[r];
                if (!rd.mgef) {
                    continue;
                }
                auto& reff = effects[e++];
                reff.effectItem.magnitude =
                    rd.absMag > 0.0f
                        ? rd.absMag * g_magnitudeMult * (1.0f + 0.05f * g_attuneRank) *
                              GemPerkMult(filled[i].rg->def) * supportMag  // m32/m34; m36 Focus

                        : primaryMag * rd.ratio;
                reff.effectItem.area = echoArea;  // m36: rider shares the AoE
                reff.effectItem.duration = static_cast<std::uint32_t>(rd.dur);
                reff.baseEffect = rd.mgef;
                reff.cost = 0.0f;
            }
        }
        if (!namePart.empty()) {
            namePart += " + ";
        }
        namePart += std::format("{} {}", ShortGemName(GemName(*eg)), meo::kRoman[lvIdx]);
    }
    auto* com = RE::BGSCreatedObjectManager::GetSingleton();
    // [snd] each runtime enchant build can trigger the stacked unsheathe hum a few
    // frames later (async) — hold the mute window open across the whole burst + tail.
    OpenEnchHumMuteWindow(4000);
    auto* ench = isArmor ? com->AddArmorEnchantment(effects) : com->AddWeaponEnchantment(effects);
    if (!ench) {
        spdlog::error("[rebuild] Add{}Enchantment null on {:08X}/{}",
                      isArmor ? "Armor" : "Weapon", a_base->GetFormID(), uid);
        return;
    }
    // m53: gate every minted weapon effect to enemies (never allies/player/self).
    if (!isArmor) {
        for (auto* ef : ench->effects) {
            GateWeaponEffectToEnemies(ef);
        }
    }
    // Gold value scales with gem tier (m38c, marth). The engine prices an
    // enchanted item as base + fEnchantmentPointsMult*MaxCharge (WEAPONS) or
    // base + fEnchantmentEffectPointsMult*EnchantmentCost (ARMOR). The gem stays
    // free in play, so we route the premium through the field the engine ISN'T
    // spending: weapons keep costOverride 0 (never drain) and carry value in the
    // charge; constant-effect armor never spends charge, so it carries value in
    // costOverride. (The old flat charge=0xFFFF is what ballooned weapons to 20k+
    // — 0.x*65535. It was never part of MEO's item signature; see DispelStale-
    // GemEffects, which keys on FF-form + kCostOverride + gem-MGEF, not the cost.)
    const float premium = static_cast<float>(premiumGold) * g_socketValueMult;
    auto*       gmst = RE::GameSettingCollection::GetSingleton();
    auto        gmstF = [&](const char* n, float dflt) {
        auto* s = gmst ? gmst->GetSetting(n) : nullptr;
        return s ? s->GetFloat() : dflt;
    };
    std::uint16_t charge = 0;
    ench->data.flags.set(RE::EnchantmentItem::EnchantmentFlag::kCostOverride);
    if (isArmor) {
        const float mult = gmstF("fEnchantmentEffectPointsMult", 0.5f);
        ench->data.costOverride =
            mult > 0.0f ? static_cast<std::int32_t>(premium / mult + 0.5f) : 0;
        charge = 0;  // constant-effect armor never spends charge
    } else {
        const float mult = gmstF("fEnchantmentPointsMult", 0.6f);
        ench->data.costOverride = 0;  // weapons must never drain
        const float c = mult > 0.0f ? premium / mult : 0.0f;
        charge = static_cast<std::uint16_t>(std::clamp(c, 0.0f, 65535.0f));
    }
    if (auto* xEnch = a_xList->GetByType<RE::ExtraEnchantment>()) {
        xEnch->enchantment = ench;
        xEnch->charge = charge;
        xEnch->removeOnUnequip = false;
    } else {
        a_xList->Add(new RE::ExtraEnchantment(ench, charge, false));
    }
    // m36: a linked support prefixes the name so the pairing is legible on the
    // item itself, e.g. "Focus III · Fire II Sword".
    if (support) {
        namePart = std::format("{} {} \xC2\xB7 {}", ShortGemName(GemName(*support)),
                               meo::kRoman[supportTier - 1], namePart);
    }
    // Forced name + engine reconcile (M2d/M2h; no brackets M2i).
    const char*       baseName = a_base->GetName();
    const std::string newName = std::format("{} {}", namePart,
                                            (baseName && *baseName) ? baseName : "Item");
    auto* xText = a_xList->GetByType<RE::ExtraTextDisplayData>();
    if (xText) {
        xText->displayNameText = nullptr;
        xText->ownerQuest = nullptr;
        xText->SetName(newName.c_str());
    } else {
        xText = new RE::ExtraTextDisplayData(newName.c_str());
        a_xList->Add(xText);
    }
    float health = 1.0f;
    if (auto* xHealth = a_xList->GetByType<RE::ExtraHealth>()) {
        health = xHealth->health;
    }
    xText->GetDisplayName(a_base, health);
    std::string mags;
    for (std::size_t i = 0; i < effects.size(); ++i) {
        mags += std::format("{}{:.1f}", i ? "/" : "", effects[i].effectItem.magnitude);
    }
    spdlog::info("[rebuild] {:08X}/{}: '{}' ({} gem(s), mag {})", a_base->GetFormID(), uid,
                 newName, filled.size(), mags);
}

// Socket one gem into slot a_slot, then rebuild the instance's combined enchant.
// Returns the uid (minted if absent), or 0 on failure. Caller does the worn
// ability + gem consumption. a_xp carries banked XP through a level-up re-stamp.
std::uint16_t StampInstance(RE::TESBoundObject* a_base, RE::ExtraDataList* a_xList,
                            int a_gemIdx, int a_level, std::uint8_t a_slot = 0, float a_xp = 0.0f,
                            RE::Actor* a_owner = nullptr) {
    if (a_gemIdx < 0 || a_gemIdx >= static_cast<int>(g_gems.size()) || !a_base || !a_xList ||
        (!g_gems[a_gemIdx].mgef && !g_gems[a_gemIdx].def->isSupport)) {  // m36: supports have no mgef
        return 0;
    }
    std::uint16_t uid = 0;
    if (auto* xid = a_xList->GetByType<RE::ExtraUniqueID>()) {
        uid = xid->uniqueID;  // engine-assigned is fine: key includes baseID
    } else {
        uid = MintUID(a_base->GetFormID());
        a_xList->Add(new RE::ExtraUniqueID(a_base->GetFormID(), uid));
    }
    const int lvIdx = std::clamp(a_level, 1, 5) - 1;
    g_sockets[MakeKey(a_base->GetFormID(), uid, a_slot)] =
        SocketRecord{ g_gems[a_gemIdx].def->gid, static_cast<std::uint8_t>(lvIdx + 1), a_xp };
    // m38e/build-B1: forward the owner so the 2-of-a-kind cap is applied ONLY to
    // player-worn gear. MaybeStampNPCGear stamps a WORN NPC xList; with a nullptr
    // owner RebuildInstanceEnchant's `applyCap = worn && !owner` fired true, and
    // WornActiveEffectKeys (player inventory only) never contained the NPC's key
    // → the just-written enchant was stripped, the item returned to plain, and its
    // g_sockets record orphaned permanently in the co-save. A real owner (or an
    // explicitly non-player owner) makes applyCap false, so NPC gear keeps its gem.
    RebuildInstanceEnchant(a_base, a_xList, a_owner);
    return uid;
}

// ── Pouch cast -> socket the first inventory gem into the drawn weapon ─
void Notify(const std::string& a_msg) {
    RE::DebugNotification(a_msg.c_str());
}

// Worn weapon instance (right hand preferred). Returns false if none drawn.
bool FindWornWeapon(RE::InventoryEntryData*& a_entry, RE::ExtraDataList*& a_xList, bool& a_left) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* changes = player ? player->GetInventoryChanges() : nullptr;
    if (!changes || !changes->entryList) {
        return false;
    }
    a_entry = nullptr;
    for (auto* entry : *changes->entryList) {
        if (!entry || !entry->object || !entry->object->Is(RE::FormType::Weapon) || !entry->extraLists) {
            continue;
        }
        for (auto* xList : *entry->extraLists) {
            if (!xList) {
                continue;
            }
            const bool right = xList->HasType(RE::ExtraDataType::kWorn);
            const bool left = xList->HasType(RE::ExtraDataType::kWornLeft);
            if ((right || left) && (!a_entry || (right && a_left))) {
                a_entry = entry;
                a_xList = xList;
                a_left = !right;
            }
        }
    }
    return a_entry != nullptr;
}

// Weapon-base eligibility, shared by the gem menu and world-loot rolls.
// All engine-owned verdicts: GetPlayable() rejects non-playable WEAPs
// (Dawnguard's Aetherium Crest is one), IsHandToHandMelee() rejects
// unarmed pseudo-weapons, IsBound() rejects conjured weapons, and
// MagicDisallowEnchanting is the enchanting table's own artifact rule —
// if the table refuses the item, a gem does too.
bool IsSocketableWeaponBase(const RE::TESObjectWEAP* a_weap) {
    if (!a_weap || a_weap->formEnchanting || !a_weap->GetPlayable() ||
        a_weap->IsHandToHandMelee() || a_weap->IsBound() ||
        a_weap->HasKeywordString("MagicDisallowEnchanting")) {
        return false;
    }
    // m19d (marth: "no socketed pickaxes"): tools and nameless bases are out.
    // Byte-diffed Skyrim.esm — vanilla gives tools NO semantic marker (same
    // animType/skill as war axes; the plain Pickaxe even carries
    // WeapTypeWarAxe; Woodcutter's Axe has no WeapType* at all), so a name
    // blocklist is the honest option.
    const char* n = a_weap->GetName();
    if (!n || !*n) {
        return false;  // nameless pseudo-weapons (trap/effect bases)
    }
    static constexpr const char* kToolWords[] = { "Pickaxe", "Pick Axe", "Woodcutter",
                                                  "Wood Axe", "Woodsman" };
    for (const char* w : kToolWords) {
        if (std::strstr(n, w)) {
            return false;
        }
    }
    return true;
}

// Armor-base eligibility (M8b armor gems). Socketable slots per DESIGN §4:
// head, body, hands, amulet, ring, feet — same engine verdicts as weapons
// (playable, not base-enchanted, table allows it). Boots (kFeet) get ONE
// socket (m38c, marth: they get converted, so they need a slot — but just one;
// SocketCapacity falls kFeet through to return 1).
bool IsSocketableArmorBase(const RE::TESObjectARMO* a_armo) {
    if (!a_armo || a_armo->formEnchanting || !a_armo->GetPlayable() ||
        a_armo->HasKeywordString("MagicDisallowEnchanting")) {
        return false;
    }
    // NB: HasPartOf() is .all() (every bit must match), so it must be called
    // per-slot and OR'd — a combined mask would demand one piece fill all slots.
    using S = RE::BGSBipedObjectForm::BipedObjectSlot;
    // kHair: vanilla-line helmets occupy biped slot 31 (Hair), not 30 —
    // head gear was silently ineligible until 2026-07-10 (marth's helmet
    // "became unslotted" once its conversion record was removed).
    // kCirclet (slot 42): circlets occupy their own slot, not kHead — without
    // this they were hidden from the socketing menu, refused instance conversion
    // ("not socketable gear"), and never stamped on NPCs, even though the
    // installer's table already converts base-enchanted circlets (m36f, Fable).
    // kShield (slot 39): shields are off-hand armor and were omitted here entirely
    // (same class as kHair/kCirclet). The installer converts enchanted shields
    // with no slot filter, so a shield DID convert + get a socket record — but the
    // DLL hid it from the pouch menu and refused unsocket, making the gem invisible
    // and unrecoverable in-game (marth, 2026-07-15). SocketCapacity already returns
    // 1 for a shield (DESIGN off-hand budget), so this is the only change needed.
    return a_armo->HasPartOf(S::kHead) || a_armo->HasPartOf(S::kHair) ||
           a_armo->HasPartOf(S::kBody) || a_armo->HasPartOf(S::kHands) ||
           a_armo->HasPartOf(S::kAmulet) || a_armo->HasPartOf(S::kRing) ||
           a_armo->HasPartOf(S::kCirclet) || a_armo->HasPartOf(S::kFeet) ||
           a_armo->HasPartOf(S::kShield);
}

// Re-apply a socketed instance's ability to an already-worn item after a
// (re-)stamp. Weapons take a hand; worn armor uses the slotless call.
void ApplyWornAbility(RE::Actor* a_owner, RE::TESBoundObject* a_base,
                      RE::ExtraDataList* a_xList, bool a_left) {
    if (!a_owner || !a_base) {
        return;
    }
    if (a_base->Is(RE::FormType::Armor)) {
        a_owner->UpdateArmorAbility(a_base, a_xList);
    } else {
        a_owner->UpdateWeaponAbility(a_base, a_xList, a_left);
    }
}

// m23c (marth's stale-Resist-Fire report): Update*Ability REPLACES a worn
// ability when an enchant extra is present, but when the extra is GONE it
// early-outs without unregistering — removing the LAST gem from a worn item
// left its constant effect active until a real unequip. The engine's own
// complete teardown is the equip cycle (m16-proven, m17b field-validated),
// and behind the open menu its one-frame blink is invisible.
// S4: bases with an equip cycle IN FLIGHT (main-thread only). Between this
// function's unequip and equip the item is transiently unworn; DispelStaleGem-
// Effects consults this set so that item's own live enchant still vouches for
// its active effect mid-cycle (keeps the m26e race closed) without letting a
// genuinely unworn backpack spare vouch (which reopened the m24b escalated-skill
// bug when allowance was counted inventory-wide).
std::unordered_map<RE::FormID, int> g_equipCyclingBases;

void EquipCycleWorn(RE::Actor* a_owner, RE::TESBoundObject* a_base, RE::ExtraDataList* a_xList) {
    auto* em = RE::ActorEquipManager::GetSingleton();
    if (!em || !a_owner || !a_base || !a_xList) {
        return;
    }
    // DEFENSIVE (2026-08): don't run an unequip/re-equip cycle while the actor is IN or
    // ENTERING furniture. Seated/lean/crouch furniture uses a SYNCHRONIZED enter-loop
    // transition (BSSynchronizedClipGenerator) that wants a stable anim-graph state
    // through the sit-down -> seated-loop hand-off; an equip event emits graph state
    // changes that could disturb that window, so MEO stays out of it. Skip for ANY
    // non-normal sit/sleep state; the worn ability refreshes on the next cycle once
    // standing. Standing crafting stations are idle-only (sit-state kNormal), so the
    // forge/enchanter are unaffected. Chokepoint guard — covers every caller.
    // NOTE: this was first written chasing a Fire III furniture-eject report; that eject
    // was later RULED NOT MEO (the socketed enchant is a well-formed vanilla on-hit fire
    // effect, and it reproduced with the DLL disabled). Retained purely as hardening.
    if (auto* st = a_owner->AsActorState()) {
        const auto ss = st->GetSitSleepState();
        if (ss != RE::SIT_SLEEP_STATE::kNormal) {  // in or entering furniture (sit/lean/sleep)
            spdlog::info("[equip] skip cycle — {:08X} in/entering furniture (sit-state {})",
                         a_owner->GetFormID(), static_cast<int>(ss));
            return;
        }
    }
    const RE::BGSEquipSlot* slot = nullptr;
    // Only ONE-HANDED weapons take an explicit hand slot here. A TWO-HANDED weapon
    // (bow/crossbow/greatsword/2h-axe) occupies BOTH hands and is worn as kWorn
    // (never kWornLeft), so the right/left pick below would force it kRightHandEquip
    // -- a SLOT MISMATCH whose applyNow un/re-equip completes only the PROCESS half
    // (combat slot set) and skips the ExtraWorn stamp + the 3D/biped attach: the
    // weapon still FIRES but is INVISIBLE and shows UNEQUIPPED, baked into the save
    // (m36 ReapplyFollowerSockets re-runs this every load, so it can't be cleared by
    // hand), worst on bows. Leave slot=nullptr for two-handers so the engine resolves
    // the weapon's OWN BothHands slot and equips it fully; one-handers keep the
    // hand-preserving pick (they can be dual-wielded, so the worn hand matters).
    if (auto* weap = a_base->As<RE::TESObjectWEAP>();
        weap && weap->GetWeaponType() != RE::WEAPON_TYPE::kTwoHandSword
             && weap->GetWeaponType() != RE::WEAPON_TYPE::kTwoHandAxe
             && weap->GetWeaponType() != RE::WEAPON_TYPE::kBow
             && weap->GetWeaponType() != RE::WEAPON_TYPE::kCrossbow) {
        if (auto* dom = RE::BGSDefaultObjectManager::GetSingleton()) {
            // NEVER dom->GetObject<T>() on our NG pin (3.7.0 / c4ab853d): it inlines
            // IsObjectInitialized(), which reads objectInit (a bool[] at +0xB80 on
            // SE/AE) through REL::RelocateMember<bool*> — it LOADS the bools as a
            // POINTER and dereferences it (mov where lea was meant). On SE 1.5.97
            // +0xB80 IS that array, so the load yields 0x0101010101010101 and the
            // deref is a guaranteed CTD — 100% reproducible on any worn socketed
            // WEAPON (v1.0.7-beta2 field report, MEO.dll+0x4A62A). AE survives only
            // by accident (that offset happens to hold a real TESForm*). Upstream
            // fixed it in 054cbcd4 (2024) but that is in NO tagged NG release, so
            // every MEO build carries it. Index the DOM's own objects[] instead —
            // same engine data, no broken inline (follow-engine-flows intact).
            const auto idx = static_cast<std::size_t>(
                a_xList->HasType(RE::ExtraDataType::kWornLeft)
                    ? RE::DEFAULT_OBJECT::kLeftHandEquip
                    : RE::DEFAULT_OBJECT::kRightHandEquip);
            if (auto* f = dom->objects[idx]) {
                slot = f->As<RE::BGSEquipSlot>();
            }
        }
    }
    const RE::FormID base = a_base->GetFormID();
    ++g_equipCyclingBases[base];
    em->UnequipObject(a_owner, a_base, a_xList, 1, slot, false, false, false, true);
    em->EquipObject(a_owner, a_base, a_xList, 1, slot, false, false, false, true);
    if (auto it = g_equipCyclingBases.find(base);
        it != g_equipCyclingBases.end() && --it->second <= 0) {
        g_equipCyclingBases.erase(it);
    }
    OpenEnchHumMuteWindow(3000);  // [snd] silence the re-equip's enchant hum this burst
}

// ── M4b: every unique gem owns its own Gem XP pool (DESIGN §3) ────────
// Unsocketing returns THE gem: a loose gem with banked XP is a real
// instance — level-correct MISC form + ExtraUniqueID + the same co-save
// record shape, keyed (gemItemFormID, uid). The record follows the gem
// between socketed and loose; distinct instances never stack (their extra
// data prevents it). Zero-XP and mastered (V) gems need no record and come
// back as plain stackable items.

// Cumulative Gem XP needed for this gem's NEXT level (0 = none: level V).
float NextThreshold(const meo::GemDef* a_def, int a_level) {
    const int topLevel = a_def->isSupport ? 3 : 5;  // m36: supports master at III
    return (a_level >= 1 && a_level < topLevel) ? meo::kXPThresholds[a_level - 1] * a_def->xpMult
                                                : 0.0f;
}

// ── M3b: kill Gem XP -> level-ups -> re-stamp; mastered gems birth ────
// DESIGN §3 (currency is "Gem XP", never "AP"): 1 per player kill to every
// socketed gem on worn weapons; cumulative thresholds in kXPThresholds
// (content-budget calibrated, see BALANCE.md) x the gem's xpMult. Level V =
// mastered: births one level-I copy of itself and stops accruing.
// M3d: boss/dragon kills pay fBossXPMult; follower kills feed the
// follower's own worn gems; soul feeding via the pouch prompt; Mentor Gem
// (doubles the carrier's Gem XP — interim whole-inventory aura until the
// multi-socket model makes it true pairing) granted on Soul Cairn arrival.
// TODO MCM: option to block socket/unsocket while drawn (cosmetic fix for
// FX-mod redraw lag — the real effect applies/removes instantly, verified
// M4b); full version also blocks it in combat. Known issues until then.
float g_xpPerKill = 1.0f;         // [Dev] fXPPerKill in SKSE/Plugins/MEO.ini
float g_gemDropChance = 0.03f;    // [Loot] fGemDropChance — corpse gem on player kill
float g_worldSocketChance = 0.05f;// [Loot] fWorldSocketChance — world weapon born socketed
float g_gemLevel2Chance = 0.02f;  // [Loot] fGemLevel2Chance — spawned gem is level II not I
float g_npcSocketChance = 0.05f;  // [Loot] fNPCSocketChance — enemy spawns with a socketed piece (m19)
float g_vendorGemChance = 0.04f;  // [Loot] fVendorGemChance — per stock item, vendor adds a gem (m19b)
float g_supportDropChance = 0.03f;// [Loot] fSupportDropChance — support gem on a lvl15+ boss/dragon kill (m36h, very rare)
int   g_supportMinLevel = 15;     // [Loot] iSupportMinLevel — no support gems before this player level
float g_bossXPMult = 10.0f;       // [XP] fBossXPMult — boss/dragon kill multiplier
float g_followerXpShare = 0.5f;   // [XP] fFollowerXpShare — bug3: fraction of a PLAYER kill's gem-xp also granted to each nearby follower's equipped gems (0 = off). Followers rarely get engine kill-credit, so their gems never level off their own kills; this shares the player's.
float g_followerXpRange = 4096.0f;// [XP] fFollowerXpRange — max distance (units) from the player for a follower to receive the kill-xp share (0 = any loaded follower). ~58 m default = participated-in-the-fight radius.
bool  g_xpNotify = true;          // [UI] bXPNotify — "Gem XP +N" on kills
bool  g_enableLogging = true;     // [Debug] bEnableLogging — write MEO.log (default on); ReadConfig sets the spdlog level (m38d)
bool  g_gemSounds = true;         // [UI] bGemSounds — socket / remove / level-up sound effects (one toggle)
bool  g_stationTakeover = true;   // [UI] bStationTakeover — gem menu REPLACES the vanilla enchanting menu
// m54 (marth: Winterhold QE "Enchanted to Meet You"): one-shot pass-through — the next
// enchanting-bench CraftingMenu open is left VANILLA (no hide, no gem menu). Set by the
// station menu's "Vanilla Enchanter" button, consumed by MenuSink, auto-cleared on timeout.
std::atomic<bool> g_vanillaStationOnce{ false };
int   g_menuStyle = 0;            // [UI] iMenuStyle — gem menu skin 0..3 (m24 MCM dropdown)
bool  g_temperNoPerk = true;      // [UI] bTemperNoPerk — socketed gear tempers w/o Arcane Blacksmith (m33)

// ── Gem sound effects (bGemSounds: ONE toggle for socket / remove / level-up) ──────
// 2D UI sounds through the engine's audio manager, on the main thread (menu actions run
// in SKSE tasks; GrantGemXP is a game-thread path). FormID-only, no editor-ID lookups.
// All are Skyrim.esm SNDR records (verified against the ESM):
//  * socket   = 0x000C8C71 UIEnchantingItemCreate, fallback 0x0003C751 UIMenuOKSD
//  * remove   = 0x000C8C77 UIEnchantingLearnEffect, fallback 0x0003C752 UIMenuCancelSD
//  * level-up = 0x0003C7CF UISkillIncreaseSD (the descriptor of SOUN 0x00018538)
// NONE are the MAGEnchantedUnsheathe hum SNDRs (kEnchHumSndr 0x1037D6..9) that the
// windowed mute (OpenEnchHumMuteWindow) attenuates, so they are never swallowed by it.
static bool PlayUiHandle(RE::BSSoundHandle& a_h) {
    if (!a_h.IsValid()) {
        return false;
    }
    a_h.SetVolume(1.0f);
    return a_h.Play();
}

static bool PlayUiSndr(RE::FormID a_id) {
    auto* d = RE::TESForm::LookupByID<RE::BGSSoundDescriptorForm>(a_id);
    auto* am = RE::BSAudioManager::GetSingleton();
    if (!d || !am) {
        return false;
    }
    RE::BSSoundHandle h;
    if (!am->BuildSoundDataFromDescriptor(h, d)) {
        return false;
    }
    return PlayUiHandle(h);
}

enum class GemSfx { kSocket, kRemove, kLevelUp };

static void PlayGemSfx(GemSfx a_kind) {
    if (!g_gemSounds) {
        return;
    }
    static std::atomic<std::uint64_t> s_lastLevelUpMs{ 0 };
    static bool                       s_logged[3] = { false, false, false };
    static const char* const          kNames[3] = { "socket", "remove", "level-up" };
    const int                         k = static_cast<int>(a_kind);
    RE::FormID                        ids[2] = { 0, 0 };
    switch (a_kind) {
    case GemSfx::kSocket:  ids[0] = 0x000C8C71; ids[1] = 0x0003C751; break;
    case GemSfx::kRemove:  ids[0] = 0x000C8C77; ids[1] = 0x0003C752; break;
    case GemSfx::kLevelUp: ids[0] = 0x0003C7CF; break;
    }
    if (a_kind == GemSfx::kLevelUp) {
        // At most one level-up cue per half second: a batch (kill XP fanning across
        // many worn gems / followers) must not stack into a wall of chimes.
        const std::uint64_t now = NowMs();
        const std::uint64_t last = s_lastLevelUpMs.load(std::memory_order_relaxed);
        if (last != 0 && now - last < 500) {
            return;
        }
        s_lastLevelUpMs.store(now, std::memory_order_relaxed);
    }
    for (RE::FormID id : ids) {
        if (id && PlayUiSndr(id)) {
            if (!s_logged[k]) {
                s_logged[k] = true;
                spdlog::info("[sfx] {} sound played (SNDR {:08X})", kNames[k], id);
            }
            return;
        }
    }
    if (!s_logged[k]) {
        s_logged[k] = true;
        spdlog::warn("[sfx] {} sound: no SNDR resolved", kNames[k]);
    }
}

// v1.0.6 (marth): every XP MCM slider is a MULTIPLIER that READS 1.0 = intended
// balance; the real per-event rate is baked into a k* constant below and scaled by
// the 1.0-default multiplier. So the slider is a clean "×N from tuned", not a raw rate.
float g_enchSkillXPMult = 1.0f;   // [XP] fEnchSkillXP — ×mult on kSoulSkillXP (soul-fed skill xp) (m25)
float g_discoverSkillXP = 1.0f;   // [XP] fDiscoverSkillXP — ×mult on kDiscoverSkillXP (v1.0.6 marth: slider reads 1.0)
float g_destroySkillXP  = 20.0f;  // [XP] fDestroySkillXP — Enchanting SKILL xp per gem destroyed (× level) (m37, dev ini)
float g_levelSkillXP    = 12.0f;  // [XP] fLevelSkillXP — Enchanting SKILL xp per gem level gained (× new level) (m37, dev ini)
float g_gemXpSkillXP    = 1.0f;   // [XP] INI key fGemKillXpMult (renamed from fGemXpSkillXP v1.0.6) — ×mult on kGemKillSkillXP (slider reads 1.0, up to 10×)
constexpr float kDiscoverSkillXP = 10.0f;  // baked base: Enchanting SKILL xp per NEW gem family discovered (v1.0.6, was 50 — batched too hot)
constexpr float kGemKillSkillXP  = 0.001f; // baked base: Enchanting SKILL xp per point of Gem XP earned from a kill (v1.0.6, was 0.01/0.05)
// NB: socketing grants NO skill xp on purpose — socket/unsocket would be a farm loop (marth).
// g_socketValueMult [Balance] fSocketValueMult is declared up top (RebuildInstanceEnchant uses it)
bool  g_debugAllPerks = false;    // [Debug] bDebugAllPerks — force every MEO perk ON for testing (m36)
bool  g_purgeSupportGems = false; // [Debug] bPurgeSupportGems — one-shot: strip all support gems from inv+pouch (m36l cleanup)
// g_magnitudeMult [XP] fMagnitudeMult is declared up top (StampInstance uses it)

// Apply one INI file's key=value lines onto the config globals. Tolerates the
// MCM Helper format: a leading UTF-8 BOM and [Section] headers (no '=' → skipped;
// keys are globally unique so sections are informational only).
static void ApplyIniFile(const char* a_path) {
    std::ifstream ini(a_path);
    if (!ini) {
        return;
    }
    auto trim = [](std::string s) {
        s.erase(0, s.find_first_not_of(" \t\r"));
        s.erase(s.find_last_not_of(" \t\r") + 1);
        return s;
    };
    std::string line;
    while (std::getline(ini, line)) {
        if (line.rfind("\xEF\xBB\xBF", 0) == 0) {
            line.erase(0, 3);  // UTF-8 BOM (MCM Helper writes one)
        }
        const auto eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string key = trim(line.substr(0, eq));
        const std::string valStr = trim(line.substr(eq + 1));
        char*             end = nullptr;
        const float       val = std::strtof(valStr.c_str(), &end);
        if (end == valStr.c_str()) {  // N2: nothing parsed — skip, don't silently apply 0.0
            spdlog::warn("[ini] {}: unparseable value '{}' — keeping default", key, valStr);
            continue;
        }
        if (key == "fXPPerKill")              g_xpPerKill = val;
        else if (key == "fGemDropChance")     g_gemDropChance = val;
        else if (key == "fWorldSocketChance") g_worldSocketChance = val;
        else if (key == "fGemLevel2Chance")   g_gemLevel2Chance = val;
        else if (key == "fNPCSocketChance")   g_npcSocketChance = val;
        else if (key == "fSupportDropChance")  g_supportDropChance = val;
        else if (key == "iSupportMinLevel")    g_supportMinLevel = static_cast<int>(val);
        else if (key == "fVendorGemChance")   g_vendorGemChance = val;
        else if (key == "fBossXPMult")        g_bossXPMult = val;
        else if (key == "fFollowerXpShare")   g_followerXpShare = val;   // bug3
        else if (key == "fFollowerXpRange")   g_followerXpRange = val;   // bug3
        else if (key == "fMagnitudeMult")     g_magnitudeMult = val;
        else if (key == "bXPNotify")          g_xpNotify = val != 0.0f;
        else if (key == "bFullGemNames")     g_fullGemNames = val != 0.0f;
        else if (key == "bConvertPlayerEnchants") g_convertPlayerEnchants = val != 0.0f;
        else if (key == "bAllowUncoveredGenerics") g_allowUncoveredGenerics = val != 0.0f;
        else if (key == "bEnableLogging")     g_enableLogging = val != 0.0f;
        else if (key == "bStationTakeover")   g_stationTakeover = val != 0.0f;
        else if (key == "bGemSounds")         g_gemSounds = val != 0.0f;
        else if (key == "iMenuStyle")         g_menuStyle = std::clamp(static_cast<int>(val), 0, 3);
        else if (key == "bTemperNoPerk")      g_temperNoPerk = val != 0.0f;
        else if (key == "fEnchSkillXP")       g_enchSkillXPMult = val;
        else if (key == "fDiscoverSkillXP")   g_discoverSkillXP = val;
        else if (key == "fDestroySkillXP")    g_destroySkillXP = val;
        else if (key == "fLevelSkillXP")      g_levelSkillXP = val;
        else if (key == "fGemKillXpMult")     g_gemXpSkillXP = val;  // v1.0.6: renamed from fGemXpSkillXP (was an absolute rate; now a ×mult). The rename orphans any stale MCM-persisted absolute value (e.g. 0.01) so it can't be misread as a 0.01× multiplier that silently zeroes the kill-XP trickle. Keep the .py MCM key (fGemKillXpMult) in lockstep with this string.
        else if (key == "fSocketValueMult")   g_socketValueMult = val;
        else if (key == "bDebugAllPerks")     g_debugAllPerks = val != 0.0f;
        else if (key == "bPurgeSupportGems")  g_purgeSupportGems = val != 0.0f;
    }
}

// Legacy SKSE/Plugins/MEO.ini is a dev/seed file; the MCM's own settings file
// (written by MCM Helper) is read last so it wins. Called at load and re-called
// live on menu close (ReloadConfigIfChanged) so MCM edits apply immediately.
void ReadConfig() {
    const bool wasAllow = g_allowUncoveredGenerics;
    ApplyIniFile("Data/SKSE/Plugins/MEO.ini");
    ApplyIniFile("Data/MCM/Settings/MEO.ini");
    // m52 live toggle: on ON->OFF, strip the player's already-owned uncovered gear
    // immediately (one queued sweep, main thread). Everything else catches up on
    // its natural trigger (container arrival, cell attach, vendor open, next load).
    // OFF->ON needs nothing — source-resumes (marth): new drops just stop being
    // stripped; already-stripped instances stay plain (no per-instance restore).
    if (wasAllow && !g_allowUncoveredGenerics && !g_stripUncovered.empty()) {
        SKSE::GetTaskInterface()->AddTask([]() {
            auto* pc = RE::PlayerCharacter::GetSingleton();
            // P3 belt: the FIRST ReadConfig (kDataLoaded) sees wasAllow=default-true,
            // so an ini already set OFF looks like a transition — but there's no
            // save yet. parentCell is null at the main menu; the real work is the
            // kPostLoadGame sweep. Only sweep an in-world player.
            if (pc && pc->parentCell) {
                spdlog::info("[strip] toggle ON->OFF — sweeping player inventory");
                ConvertInventory(pc);
            }
        });
    }
    // m38d: bEnableLogging gates ALL file logging in one place — flip the spdlog
    // level rather than guard every call site. Default on; MCM re-reads on menu
    // close, so toggling takes effect immediately.
    spdlog::set_level(g_enableLogging ? spdlog::level::info : spdlog::level::off);
    if (g_xpPerKill != 1.0f) {
        spdlog::warn("DEV: fXPPerKill={} override", g_xpPerKill);
    }
    spdlog::info("config: drop={:.3f} world={:.3f} lvl2={:.3f} xp={:.2f} boss={:.1f} mag={:.2f} notify={} skin={}",
                 g_gemDropChance, g_worldSocketChance, g_gemLevel2Chance, g_xpPerKill,
                 g_bossXPMult, g_magnitudeMult, g_xpNotify, g_menuStyle);
}

// DESIGN §6 perks. Until the C# installer replaces the load order's enchanting
// tree with MEO's, auto-grant MEO perks by the player's Enchanting skill
// (Attunement 1..5 at 0/20/40/60/80, Gem Cutter at 20, Soul Feeder at 40),
// then cache what the player actually holds. Effects live in StampInstance
// (magnitude), AwardKillXP (Gem Cutter) and FeedSoulToGem (Soul Feeder).
void RefreshPerks() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* avo = player ? player->AsActorValueOwner() : nullptr;
    if (!player || !avo) {
        return;
    }
    const float skill = avo->GetBaseActorValue(RE::ActorValue::kEnchanting);
    if (!g_treeMode) {
        auto grant = [&](RE::BGSPerk* p, bool want) {
            if (p && want && !player->HasPerk(p)) {
                player->AddPerk(p, 1);
            }
        };
        const int rank = 1 + (skill >= 20) + (skill >= 40) + (skill >= 60) + (skill >= 80);
        for (int i = 0; i < 5; ++i) {
            grant(g_perkAttune[i], i < rank);
        }
        grant(g_perkGemCutter, skill >= 20.0f);
        grant(g_perkSoulFeeder, skill >= 40.0f);
        grant(g_perkTwinned, skill >= 70.0f);   // DESIGN §6 Corpus-tier req
        grant(g_perkJeweler, skill >= 100.0f);  // DESIGN §6 Extra Effect req
        grant(g_perkPyrestone, skill >= 30.0f);   // Fire Enchanter req (m34)
        grant(g_perkFroststone, skill >= 40.0f);  // Frost Enchanter req
        grant(g_perkStormstone, skill >= 50.0f);  // Storm Enchanter req
        grant(g_perkFacet, skill >= 50.0f);       // Insightful Enchanter req
    }
    g_attuneRank = 0;
    for (int i = 0; i < 5; ++i) {
        if (g_perkAttune[i] && player->HasPerk(g_perkAttune[i])) {
            ++g_attuneRank;
        }
    }
    g_hasGemCutter = g_perkGemCutter && player->HasPerk(g_perkGemCutter);
    g_hasSoulFeeder = g_perkSoulFeeder && player->HasPerk(g_perkSoulFeeder);
    g_hasTwinned = g_perkTwinned && player->HasPerk(g_perkTwinned);
    g_hasJeweler = g_perkJeweler && player->HasPerk(g_perkJeweler);
    g_hasPyrestone = g_perkPyrestone && player->HasPerk(g_perkPyrestone);
    g_hasFroststone = g_perkFroststone && player->HasPerk(g_perkFroststone);
    g_hasStormstone = g_perkStormstone && player->HasPerk(g_perkStormstone);
    g_hasFacet = g_perkFacet && player->HasPerk(g_perkFacet);
    // m36 debug (marth): force every MEO perk ON for testing without grinding
    // Enchanting or spending points. Overrides only the CACHED flags — no perks
    // are added to the player, so toggling it off (menu close → RefreshPerks)
    // reverts to what's actually held. Grants both dual-socket perks (Twinned +
    // Master Jeweler) so chest and weapons become dual/linkable too.
    if (g_debugAllPerks) {
        g_attuneRank = 5;
        g_hasGemCutter = g_hasSoulFeeder = g_hasTwinned = g_hasJeweler = true;
        g_hasPyrestone = g_hasFroststone = g_hasStormstone = g_hasFacet = true;
        spdlog::warn("[perks] DEBUG bDebugAllPerks=ON — all MEO perks forced (attune 5, "
                     "both socket perks, affinities, facet, cutter, feeder)");
    }
    spdlog::info("[perks] enchanting={:.0f} treeMode={} attuneRank={} gemCutter={} soulFeeder={} twinned={} jeweler={} pyre={} frost={} storm={} facet={}",
                 skill, g_treeMode, g_attuneRank, g_hasGemCutter, g_hasSoulFeeder, g_hasTwinned, g_hasJeweler,
                 g_hasPyrestone, g_hasFroststone, g_hasStormstone, g_hasFacet);
}

// Menu snapshot rows + shared state (declared here so MenuSink can read
// g_menu.station; the menu is built/drawn much further down).
struct MenuItemRow {
    std::string   label;
    RE::FormID    base = 0;
    std::uint16_t uid = 0;       // 0 = plain stack (xList materialized on socket)
    bool          worn = false;
    bool          isArmor = false;    // gates which gems can socket into it
    bool          hasConduit = false; // m36: a Conduit here adapts off-domain gems
    int           capacity = 1;       // socket slots this item has (1 or 2)
    std::string   slotGem[2];         // per-slot gem label; empty = empty slot
    int           slotGemIdx[2] = { -1, -1 };  // m29: rung notes in tooltips
    int           slotLevel[2] = { 0, 0 };
    int           slotTheme[2] = { -1, -1 };  // Theme index for the accent swatch
    float         slotXp[2] = { 0.0f, 0.0f };
    float         slotNeed[2] = { 0.0f, 0.0f };  // 0 = mastered / never levels
};
struct MenuSoulRow {
    std::string label;   // "Grand Soul Gem  x3"
    RE::FormID  base = 0;
    int         soul = 1;   // contained soul 1..5 — the feed tier
};
struct MenuGemRow {
    std::string   label;
    RE::FormID    base = 0;
    std::uint16_t uid = 0;       // instance with banked XP, else 0
    bool          isArmor = false;
    bool          isSupport = false;  // m36: support gem — fits any dual-socket item
    int           gemIdx = -1;   // m29: rung notes in tooltips
    int           level = 1;
    int           theme = -1;    // Theme index for the accent swatch
    float         xp = -1.0f;    // banked XP (instance rows); -1 = plain gem
    float         need = 0.0f;
};
// Mouse drag-and-drop payload (ImGui "MEO_GEM"): identity of the dragged loose gem,
// copied by value so a snapshot rebuild mid-drag can't dangle (the drop re-resolves it
// inside MenuSocket exactly like a click).
struct GemDragPayload {
    RE::FormID    base = 0;
    std::uint16_t uid = 0;
    bool          isArmor = false;    // domain, for the targets' compatibility peek
    bool          isSupport = false;  // support gems need a dual-socket item
};
// Pending mouse press on a loose-gem row (draw thread only). A press only RECORDS the
// click; the action runs when the left button is released anywhere (a raw-delta cursor
// can leave the row between press and release), unless the press became a drag. Identity
// is base+uid plus the owning tab/item, so a snapshot rebuild or tab change drops it.
struct PendingGemClick {
    bool          active = false;
    RE::FormID    gemBase = 0;
    std::uint16_t gemUid = 0;
    int           tab = 0;
    RE::FormID    itemBase = 0;
    std::uint16_t itemUid = 0;
};
PendingGemClick g_pendingGem;
struct MenuState {
    std::mutex               lock;
    std::atomic<bool>        open{ false };
    std::atomic<bool>        busy{ false };      // an action task is in flight
    std::atomic<bool>        wantClose{ false }; // set by input, consumed by draw
    std::atomic<bool>        station{ false };   // opened at an enchanting station (feed/destroy)
    std::vector<MenuItemRow> items;
    std::vector<MenuGemRow>  gems;
    std::vector<MenuSoulRow> souls;   // m25 station redesign: feed fuel list
    int                      selItem = 0;
    int                      selSlot = -1;  // m25: station mode's selected socket
    // m19e: selection is IDENTITY, not index — rows are label-sorted and a
    // socket/unsocket changes the label, moving the row. After each rebuild
    // the index is re-derived from (base, uid); a raw index silently landed
    // on a DIFFERENT item (marth: "frost disappeared", phantom-empty sockets).
    RE::FormID               selBase = 0;
    std::uint16_t            selUid = 0;
    // Follower pouch tabs (xp/hooks 2026-07-28, marth's design): ONE shared pouch;
    // tabs only switch WHOSE gear the left pane shows. Tab 0 is always the player
    // (its items live in `items` above — the untouched player path). followerTabs
    // holds one entry per nearby teammate. activeTab: 0 = player, 1.. = followerTabs
    // index+1. Tabs switch on the triggers (LT/RT); follower socketing is Stage 2.
    struct FollowerTab {
        std::string              name;      // follower display name
        RE::FormID               refID = 0; // Stage 2 socket target (re-resolved at action time;
                                            // a stored refID, not a handle, so a released handle
                                            // can't silently degrade the target to the player)
        std::vector<MenuItemRow> items;     // that follower's socketable gear
    };
    std::string              playerTabName;   // player->GetName() (marth: "use player name")
    std::vector<FollowerTab> followerTabs;
    int                      activeTab = 0;   // 0 = player; 1.. = followerTabs[activeTab-1]
};
MenuState g_menu;

void OpenGemMenu(bool a_station = false);  // defined with the render hooks below
void ReclaimStrandedForMenu();             // xp/hooks — defined after the reclaim helpers
void HealUidlessMeoItems(RE::Actor* a_player);  // m53c — durable-uid heal, defined below
void ApplyTemperPerk();                    // m33b — defined before EnsurePlayerSetup
void DispelStaleGemEffects();              // m24b/c — defined with the load-refresh code
void StockVendorGems();                    // m19b — defined with the loot rolls below
int  ConvertInventory(RE::TESObjectREFR* a_holder);  // m38 — defined with conversion below
int  ConvertVendorPersonalStock(RE::Actor* a_vendor);  // m48 — defined with conversion below
bool g_postLoadSweep = false;  // true ONLY around the load sweep + the pouch-open sweep —
                               // gates ConvertInventory's LOSSLESS adopt/transplant (INVARIANT 8f)
void CloseGemMenu();
extern std::atomic<std::uint32_t> g_reapplyPending;  // m19e/S2 — defined with the load reapply below
void RunDeferredReapply(int a_delayMs);
void ReapplyWornSockets(bool a_rebuild, bool a_reequip, bool a_diag);  // m35c cap redistribution

// Live MCM apply: SkyUI's Mod Configuration menu is hosted in the Journal
// (pause) menu, and MCM Helper persists ModSettings to MEO.ini when it closes.
// Re-reading the INI on that close makes slider/toggle changes take effect
// immediately. Also: opening an ENCHANTING station's Crafting Menu opens the
// gem menu in station mode (soul feeding / destruction, DESIGN §3).
class MenuSink : public RE::BSTEventSink<RE::MenuOpenCloseEvent> {
public:
    static MenuSink* GetSingleton() {
        static MenuSink singleton;
        return &singleton;
    }
    RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event,
                                          RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override {
        if (!a_event) {
            return RE::BSEventNotifyControl::kContinue;
        }
        if (!a_event->opening && a_event->menuName == RE::JournalMenu::MENU_NAME) {
            ReadConfig();
            RefreshPerks();  // pick up Enchanting skill-ups (interim auto-grant)
            ApplyTemperPerk();  // m33: MCM toggle takes effect on menu close
        } else if (!a_event->opening && a_event->menuName == RE::LoadingMenu::MENU_NAME) {
            // m19e: gameplay just resumed after a load — NOW the worn-socket
            // re-equip can take (a blind post-load timer fired during long
            // loading screens and was swallowed; see ScheduleReapplyWornSockets).
            // S2: consume the pending generation (0 = none / already consumed by
            // the fallback). exchange(0) claims it so the fallback thread for this
            // same generation then no-ops.
            if (g_reapplyPending.exchange(0) != 0) {
                // Two equip-cycle passes (m35d retired the old blinkless refresh —
                // both passes now run the idempotent unequip/re-equip, which cannot
                // accumulate). A late 2nd pass is insurance: +1.5s was field-
                // swallowed during the post-load fade (2026-07-09).
                RunDeferredReapply(5000);
                RunDeferredReapply(12000);
            }
        } else if (a_event->opening && a_event->menuName == RE::DialogueMenu::MENU_NAME) {
            // m19e: stock at DIALOGUE open — stocking at BarterMenu open
            // mutated the merchant chest while the barter UI was building
            // its item list and broke it (Belethor, 2026-07-09). By the time
            // the player picks the trade line, stock is settled.
            SKSE::GetTaskInterface()->AddTask([]() { StockVendorGems(); });
        } else if (a_event->opening && a_event->menuName == RE::BarterMenu::MENU_NAME) {
            // m38: the engine restocks the vendor from its leveled lists as the
            // BARTER menu opens — i.e. AFTER the m19e dialogue-open sweep — so the
            // freshly re-rolled enchanted generics land unconverted (deck test
            // 2026-07-13: the chest converted fine at dialogue time, then restock
            // dropped "of Burning"/"Minor Archery"/"Minor Alteration"/... back on
            // top). Sweep again here. Defer two frames so the barter list is fully
            // built before we mutate the chest (mutating mid-build is exactly the
            // m19e breakage), then let the engine rebuild the list via its own
            // inventory-update signal — the same one a buy/sell emits.
            SKSE::GetTaskInterface()->AddTask([]() {
                SKSE::GetTaskInterface()->AddTask([]() {
                    auto* mtm = RE::MenuTopicManager::GetSingleton();
                    auto  speaker = mtm ? mtm->speaker.get()
                                        : RE::NiPointer<RE::TESObjectREFR>{};
                    auto* vendor = speaker ? speaker->As<RE::Actor>() : nullptr;
                    if (!vendor) {
                        return;
                    }
                    RE::TESObjectREFR* target = vendor;  // fallback: sells own inventory
                    if (auto* base = vendor->GetActorBase()) {
                        for (auto& fr : base->factions) {
                            if (fr.faction && fr.faction->IsVendor() &&
                                fr.faction->vendorData.merchantContainer) {
                                target = fr.faction->vendorData.merchantContainer;
                                break;
                            }
                        }
                    }
                    int n = ConvertInventory(target);
                    // m48: also sweep the vendor's personal sellables (barter
                    // menu shows them beside the chest). Skip when target==vendor
                    // (ConvertInventory already swept the actor).
                    if (vendor != target) {
                        n += ConvertVendorPersonalStock(vendor);
                    }
                    if (n > 0) {
                        // Rebuild the open barter list from the now-converted stock
                        // by calling the game's OWN inventory-update routine — the
                        // same one a buy/sell fires (call the engine's function, as
                        // SKSE does — never hand-repaint the UI). CommonLibSSE-NG
                        // 3.7.0 predates RE::SendUIMessage::SendInventoryUpdateMessage,
                        // so bind the relocation it uses (SE 51911 / AE 52849).
                        static REL::Relocation<void(RE::TESObjectREFR*,
                                                    const RE::TESBoundObject*)>
                            sendInvUpdate{ RELOCATION_ID(51911, 52849) };
                        // v1.0.2 refreshed only the merchant CHEST — but the barter
                        // UI is bound to a different ref (usually the vendor actor,
                        // with the chest redirected behind GetMerchantContainer), so
                        // a chest-targeted update was ignored and the first open
                        // stayed stale (reopen worked because the chest was already
                        // converted by then). Refresh the ref the menu is actually
                        // bound to, plus the vendor and chest as belt-and-suspenders.
                        RE::TESObjectREFR* bound = nullptr;
                        if (auto p = RE::TESObjectREFR::LookupByHandle(
                                RE::BarterMenu::GetTargetRefHandle())) {
                            bound = p.get();
                        }
                        sendInvUpdate(target, nullptr);
                        if (bound && bound != target) {
                            sendInvUpdate(bound, nullptr);
                        }
                        if (vendor != target && vendor != bound) {
                            sendInvUpdate(vendor, nullptr);
                        }
                        spdlog::info("[vendor] barter sweep: {} converted; refreshed "
                                     "chest {:08X} vendor {:08X} bound {:08X}",
                                     n, target->GetFormID(), vendor->GetFormID(),
                                     bound ? bound->GetFormID() : 0u);
                    } else {
                        // Diagnosability (ANTI_PATTERNS: success-only logging made
                        // a live sweep indistinguishable from a dead one — this
                        // hunt was blind for two visits). Log the zero-case too.
                        spdlog::info("[vendor] barter sweep: 0 convertible "
                                     "(chest {:08X} vendor {:08X})",
                                     target->GetFormID(), vendor->GetFormID());
                    }
                });
            });
        } else if (!a_event->opening && a_event->menuName == RE::CraftingMenu::MENU_NAME) {
            // Overlay mode only: leaving the vanilla enchanting UI takes the gem
            // menu with it. In takeover mode (m18) the crafting menu closing IS
            // our own dismissal — the gem menu stands alone and closes itself.
            if (g_menu.station.load() && !g_stationTakeover) {
                SKSE::GetTaskInterface()->AddTask([]() { CloseGemMenu(); });
            }
        } else if (a_event->opening && a_event->menuName == RE::CraftingMenu::MENU_NAME) {
            SKSE::GetTaskInterface()->AddTask([]() {
                auto* player = RE::PlayerCharacter::GetSingleton();
                auto  furn = player ? player->GetOccupiedFurniture() : RE::ObjectRefHandle{};
                auto  ref = furn.get();
                auto* base = ref ? ref->GetBaseObject() : nullptr;
                auto* f = base ? base->As<RE::TESFurniture>() : nullptr;
                using BT = RE::TESFurniture::WorkBenchData::BenchType;
                if (f && f->workBenchData.benchType == BT::kEnchanting) {
                    if (g_vanillaStationOnce.exchange(false)) {
                        // m54: player asked for the vanilla enchanter this visit — leave
                        // the engine's menu alone (quest mods that watch vanilla enchant/
                        // disenchant need it; results still convert to gems afterwards).
                        spdlog::info("[station] vanilla enchanter pass-through");
                        return;
                    }
                    if (g_stationTakeover) {
                        // MEO replaces enchanting: dismiss the vanilla menu
                        // and let the gem menu own the station (m18).
                        if (auto* q = RE::UIMessageQueue::GetSingleton()) {
                            q->AddMessage(RE::CraftingMenu::MENU_NAME,
                                          RE::UI_MESSAGE_TYPE::kHide, nullptr);
                        }
                    }
                    OpenGemMenu(true);
                }
            });
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};

bool IsWornXList(const RE::ExtraDataList* a_xl);  // defined below

// ── m37: Enchanting SKILL xp from regular play (not just soul feeding) ──
// Non-abusable sources (marth): DISCOVER a new gem family (one-time), DESTROY a
// gem, gem LEVEL-UPS (from kills), and a tiny per-kill TRICKLE proportional to
// Gem XP earned. Socketing grants NOTHING (socket/unsocket would be a farm loop).
void GrantEnchantingXP(float a_xp) {
    if (a_xp <= 0.0f || g_enchSkillXPMult <= 0.0f) {
        return;
    }
    if (auto* p = RE::PlayerCharacter::GetSingleton()) {
        p->AddSkillExperience(RE::ActorValue::kEnchanting, a_xp * g_enchSkillXPMult);
    }
}

// First time the player possesses a gem of a family, they "study" it: one-time
// Enchanting xp + notify, persisted in g_discoveredGems (co-save v11).
void DiscoverGem(const ResolvedGem& a_rg) {
    std::string gid(a_rg.def->gid);
    if (g_discoveredGems.count(gid)) {
        return;
    }
    g_discoveredGems.insert(gid);
    GrantEnchantingXP(kDiscoverSkillXP * g_discoverSkillXP);
    Notify(std::format("You study a new gem: {}. (Enchanting rises.)", GemName(a_rg)));
    spdlog::info("[discover] '{}' — +{:.1f} Enchanting xp", gid,
                 kDiscoverSkillXP * g_discoverSkillXP * g_enchSkillXPMult);
}

// Scan the player's inventory + pouch and discover any new gem family.
void CheckGemDiscoveries() {
    auto scan = [](RE::TESObjectREFR* a_h) {
        if (!a_h) {
            return;
        }
        for (const auto& [obj, data] : a_h->GetInventory(
                 [](RE::TESBoundObject& o) { return o.Is(RE::FormType::Misc); })) {
            if (data.first <= 0) {
                continue;
            }
            auto it = g_gemByItem.find(obj->GetFormID());
            if (it != g_gemByItem.end()) {
                DiscoverGem(g_gems[it->second.first]);
            }
        }
    };
    scan(RE::PlayerCharacter::GetSingleton());
    scan(PouchRef());
}

// Pre-v11 save upgrade: mark every gem family already held or socketed as
// discovered WITHOUT xp/notify, so only genuinely-new finds grant afterward.
void SeedDiscoveries() {
    auto seed = [](RE::TESObjectREFR* a_h) {
        if (!a_h) {
            return;
        }
        for (const auto& [obj, data] : a_h->GetInventory(
                 [](RE::TESBoundObject& o) { return o.Is(RE::FormType::Misc); })) {
            if (data.first > 0) {
                auto it = g_gemByItem.find(obj->GetFormID());
                if (it != g_gemByItem.end()) {
                    g_discoveredGems.insert(std::string(g_gems[it->second.first].def->gid));
                }
            }
        }
    };
    seed(RE::PlayerCharacter::GetSingleton());
    seed(PouchRef());
    for (const auto& [key, rec] : g_sockets) {
        g_discoveredGems.insert(rec.gid);
    }
    spdlog::info("[discover] seeded {} already-known gem families (pre-v11 save)",
                 g_discoveredGems.size());
}

// Add Gem XP to one socketed worn instance; handles the level-up re-stamp,
// notifications (named for followers), and mastered births. a_rec must be
// the live g_sockets entry (StampInstance rewrites the same key — the
// reference stays valid).
bool GrantGemXP(RE::Actor* a_owner, RE::TESBoundObject* a_base, RE::ExtraDataList* a_xList,
                bool a_left, SocketRecord& a_rec, int a_gemIdx, float a_xp,
                std::uint16_t a_uid) {
    const auto& rg = g_gems[a_gemIdx];
    const bool  isSupport = rg.def->isSupport;
    const int   maxLevel = isSupport ? 3 : 5;  // m36: supports cap at tier III
    if ((!rg.mgef && !isSupport) || rg.def->xpMult <= 0.0f ||
        a_rec.level < 1 || a_rec.level >= maxLevel) {  // xp/hooks-S4: guard level<1 too — kXPThresholds[level-1] would underflow
        return false;  // single-level / disabled / mastered gems never level
    }
    // m36: a support gem earns XP only while LINKED to a working normal gem; an
    // inert, unlinked support gains nothing (DESIGN §5).
    if (isSupport && !ItemIsLinked(a_base->GetFormID(), a_uid)) {
        return false;
    }
    a_rec.xp += a_xp;
    const float need = meo::kXPThresholds[a_rec.level - 1] * rg.def->xpMult;
    spdlog::info("[xp] {:08X}/{} {} L{}: {:.0f}/{:.0f}", a_base->GetFormID(), a_uid,
                 a_rec.gid, a_rec.level, a_rec.xp, need);
    if (a_rec.xp < need) {
        return true;
    }
    const int newLevel = a_rec.level + 1;
    // a_rec is the live g_sockets slot entry; bump its level (xp stays cumulative)
    // and rebuild the instance's combined enchant from all slots.
    a_rec.level = static_cast<std::uint8_t>(newLevel);
    RebuildInstanceEnchant(a_base, a_xList, a_owner);  // m38e: owner gates the cap
    if (IsWornXList(a_xList)) {  // non-worn (fed at a station) re-applies on equip
        // m35c: a level-up shifts cap ranking; redistribute across worn gear
        // only when the effect actually has >2 worn copies (player only).
        if (a_owner->IsPlayerRef() && WornGidCount(a_rec.gid) > 2) {
            ReapplyWornSockets(true, true, false);
        } else {
            ApplyWornAbility(a_owner, a_base, a_xList, a_left);
        }
        if (a_owner->IsPlayerRef()) {
            DispelStaleGemEffects();  // m24c: replace can leave the old-level ability stacking
        }
    }
    PlayGemSfx(GemSfx::kLevelUp);  // debounced; shares the bGemSounds toggle
    const bool isPlayer = a_owner->IsPlayerRef();
    if (isPlayer) {  // m37: a gem reaching a new level is Enchanting practice (× the level)
        GrantEnchantingXP(g_levelSkillXP * newLevel);
    }
    const char* who = a_owner->GetName();
    Notify(isPlayer
               ? std::format("Your {} gem has grown to {}.", GemName(rg), meo::kRoman[newLevel - 1])
               : std::format("{}'s {} gem has grown to {}.", who && *who ? who : "Your follower",
                             GemName(rg), meo::kRoman[newLevel - 1]));
    if (isPlayer) {  // m29: crossing a rank rung announces what it grants
        for (const auto& [lv, note] : rg.lvNotes) {
            if (lv == newLevel) {
                Notify(std::format("Rank attained — {}", note));
            }
        }
    }
    if (newLevel == 5 && rg.items[0]) {
        // The mastered gem births a fresh L1 copy. For the PLAYER it lands in
        // inventory and ContainerSink routes it to the pouch. For a FOLLOWER, send it
        // to the PLAYER (→ shared pouch) instead of the follower's pack: the deep
        // dive (2026-07-28) proved THIS line is the ONLY native path that deposits a
        // loose gem into a living follower — with follower gem-leveling now enabled
        // it fires routinely, and a follower has no pouch and never clears births, so
        // depositing here is exactly the "followers accumulate gems" source. Routing
        // to the one shared pouch fixes the accumulation at its root (marth's design).
        RE::TESObjectREFR* birthTo = a_owner;
        if (!isPlayer) {
            if (auto* pc = RE::PlayerCharacter::GetSingleton()) {
                birthTo = pc;  // 0x14 → ContainerSink → RouteGemsToPouch (shared pouch)
            }
        }
        birthTo->AddObjectToContainer(rg.items[0], nullptr, 1, nullptr);
        Notify(isPlayer ? std::format("Your mastered {} gem births a new gem.", GemName(rg))
                        : std::format("{}'s mastered {} gem births a new gem — sent to your pouch.",
                                      who && *who ? who : "Your follower", GemName(rg)));
        spdlog::info("[birth] mastered '{}' birthed a level-I copy → {}", a_rec.gid,
                     isPlayer ? "owner" : "player pouch (follower birth)");
    }
    return true;
}

// Award kill Gem XP to every socketed gem on a_owner's worn weapons.
// M3d: followers earn into their own gems (pass the follower); a Mentor Gem
// anywhere in the owner's inventory doubles the gain (interim whole-carrier
// aura — becomes true socket pairing with the multi-socket model).
void AwardKillXP(RE::Actor* a_owner, float a_ap) {
    auto* changes = a_owner ? a_owner->GetInventoryChanges() : nullptr;
    if (!changes || !changes->entryList) {
        return;
    }
    float xp = a_ap;
    if (g_mentorGem) {
        for (auto* entry : *changes->entryList) {
            if (entry && entry->object == g_mentorGem && entry->countDelta > 0) {
                xp *= 2.0f;
                break;
            }
        }
    }
    // DESIGN §6: the carrier's Enchanting skill (incl. Fortify Enchanting from
    // gear/potions) scales Gem XP gain — x(1 + AV/100). Enchanting now grows a
    // gem, so investing in it pays off directly.
    if (auto* avo = a_owner->AsActorValueOwner()) {
        xp *= 1.0f + std::max(0.0f, avo->GetActorValue(RE::ActorValue::kEnchanting)) / 100.0f;
    }
    if (g_hasGemCutter && a_owner->IsPlayerRef()) {  // Gem Cutter: +50% Gem XP
        xp *= 1.5f;
    }
    // build-S3/xp-S1: snapshot every (worn item, filled slot) target BEFORE
    // granting. GrantGemXP can synchronously AddObjectToContainer (mastered-gem
    // birth at the L4->5 crossing) and run ReapplyWornSockets' equip cycle — both
    // mutate the very entryList/extraLists this loop walks. On a BSSimpleList
    // head-insert the walker can revisit the head entry (a second, double XP tick
    // that frame, which can chain another level-up), and equip events fire into
    // other SKSE mods that may mutate the inventory under the live iterator.
    // Collect first, then award — the pattern ReapplyWornSockets already uses.
    struct KillTarget {
        RE::TESBoundObject* object;
        RE::ExtraDataList*  xl;
        bool                left;
        InstKey             key;
        int                 gemIdx;
        std::uint16_t       uid;
    };
    std::vector<KillTarget> targets;
    for (auto* entry : *changes->entryList) {
        if (!entry || !entry->object || !entry->extraLists ||
            !(entry->object->Is(RE::FormType::Weapon) || entry->object->Is(RE::FormType::Armor))) {
            continue;
        }
        for (auto* xList : *entry->extraLists) {
            if (!xList) {
                continue;
            }
            const bool right = xList->HasType(RE::ExtraDataType::kWorn);
            const bool left = xList->HasType(RE::ExtraDataType::kWornLeft);
            if (!right && !left) {
                continue;
            }
            auto* xid = xList->GetByType<RE::ExtraUniqueID>();
            if (!xid) {
                continue;
            }
            // Every filled socket slot on this worn item is a target.
            for (int slot = 0; slot < kMaxSockets; ++slot) {
                const InstKey key = MakeKey(entry->object->GetFormID(), xid->uniqueID,
                                            static_cast<std::uint8_t>(slot));
                auto it = g_sockets.find(key);
                if (it == g_sockets.end()) {
                    continue;
                }
                auto gemIt = g_gemByGid.find(it->second.gid);
                if (gemIt == g_gemByGid.end()) {
                    continue;
                }
                targets.push_back({ entry->object, xList, left, key, gemIt->second, xid->uniqueID });
            }
        }
    }
    int awarded = 0;
    for (auto& t : targets) {
        // Re-find the record each time: a prior target's level-up may have
        // rewritten g_sockets (the record ref must be fresh, not a stale one).
        auto it = g_sockets.find(t.key);
        if (it == g_sockets.end()) {
            continue;
        }
        if (GrantGemXP(a_owner, t.object, t.xl, t.left, it->second, t.gemIdx, xp, t.uid)) {
            ++awarded;
        }
    }
    // m37: tiny Enchanting trickle for the player — the Gem XP a kill puts into
    // your gems is enchanting practice. Once per kill (not × gem count, so more
    // sockets isn't a faster grind); accumulates over normal combat.
    if (awarded > 0 && a_owner->IsPlayerRef()) {
        GrantEnchantingXP(xp * kGemKillSkillXP * g_gemXpSkillXP);
    }
    // "Gem XP +N" HUD feedback (player only; bXPNotify, MCM toggle later).
    if (awarded > 0 && g_xpNotify && a_owner->IsPlayerRef()) {
        Notify(awarded == 1 ? std::format("Gem XP +{:.0f}", xp)
                            : std::format("Gem XP +{:.0f} (x{} gems)", xp, awarded));
    }
}

// Bug 3 (marth's ruling 2026-07-28): a follower almost never gets the engine's
// kill CREDIT (actorKiller), so its equipped gems never level off its own kills.
// When the PLAYER lands a kill, share a reduced slice of that kill's Gem XP to
// each NEARBY follower's socketed gems — mirrors the Echo follower-share so
// companions actually progress. Teammate-only, range-gated to the player (i.e.
// participated in the fight), and self-contained: AwardKillXP awards into the
// follower's OWN worn gems (its player-only cosmetic branches simply don't fire).
void AwardFollowerKillShare(float a_xp) {
    if (g_followerXpShare <= 0.0f || a_xp <= 0.0f) {
        return;
    }
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* lists = RE::ProcessLists::GetSingleton();
    if (!player || !lists) {
        return;
    }
    const float        shareXp = a_xp * g_followerXpShare;
    const RE::NiPoint3 pp = player->GetPosition();
    // Snapshot the recipients FIRST, then award — AwardKillXP -> GrantGemXP can
    // synchronously AddObjectToContainer (mastered-gem birth) and Update*Ability,
    // firing events into other SKSE mods that could add/remove a high-process actor
    // and invalidate this BSTArray iterator mid-walk. Same "collect first, then act"
    // invariant AwardKillXP itself uses over the inventory entryList (INVARIANTS #6).
    std::vector<RE::NiPointer<RE::Actor>> targets;
    for (auto& handle : lists->highActorHandles) {
        auto a = handle.get();
        if (!a || a.get() == player || !a->IsPlayerTeammate() || a->IsDead()) {
            continue;
        }
        if (g_followerXpRange > 0.0f && a->GetPosition().GetDistance(pp) > g_followerXpRange) {
            continue;  // too far from the fight to share the kill
        }
        targets.push_back(a);
    }
    for (auto& a : targets) {
        AwardKillXP(a.get(), shareXp);
    }
    if (!targets.empty()) {
        spdlog::info("[xp] shared {:.1f} kill-xp to {} nearby follower(s) (frac {:.2f})",
                     shareXp, static_cast<int>(targets.size()), g_followerXpShare);
    }
}

// ── M6: the native ImGui gem menu ─────────────────────────────────────
// Render pattern (verified from D7ry/wheeler source, NG 3.7 API): a
// write_call<5> thunk after renderer init grabs device/context/swapchain
// from RE::BSGraphics::Renderer and initializes the ImGui win32+dx11
// backends; a thunk on the DXGI-present call renders our frame. Input is a
// thunk on the input-dispatch call: while the menu is open every event is
// translated for ImGui and swallowed (the game sees nothing). All engine
// mutation is deferred to SKSE tasks (main thread); the draw thread only
// reads a mutex-guarded snapshot.

// Live ExtraDataList of instance (a_form, a_uid) in a_owner's inventory
// (the proven M4b re-find).
RE::ExtraDataList* FindInstanceXList(RE::TESObjectREFR* a_owner, RE::TESBoundObject* a_form,
                                     std::uint16_t a_uid) {
    auto* changes = a_owner ? a_owner->GetInventoryChanges() : nullptr;
    if (!changes || !changes->entryList) {
        return nullptr;
    }
    for (auto* entry : *changes->entryList) {
        if (!entry || entry->object != a_form || !entry->extraLists) {
            continue;
        }
        for (auto* xl : *entry->extraLists) {
            if (!xl) {
                continue;
            }
            if (auto* xid = xl->GetByType<RE::ExtraUniqueID>(); xid && xid->uniqueID == a_uid) {
                return xl;
            }
        }
    }
    return nullptr;
}

// Hand the player a gem at the given level carrying its banked XP (M4b
// recipe: spawn a real reference, stamp its engine-owned extraList, pick
// it up — extras survive player pickup; proven).
// Core give-back. a_dest is the CONTAINER that receives a maxed/plain gem;
// a_placeActor is the actor used to mint a banked-XP instance (PlaceObjectAtMe +
// PickUpObject into its own inventory). GiveGemInstance routes to the shared
// player pouch (MEO's own menu — UNCHANGED); GiveGemInstanceToActor routes to a
// specific actor's OWN inventory (the ABI-v3 follower API). The gem is always
// player-OWNED so a later loot is never witnessed theft (m17b).
static void GiveGemInstanceCore(RE::TESObjectREFR* a_dest, RE::Actor* a_placeActor,
                                int a_gemIdx, int a_level, float a_xp) {
    auto*       player = RE::PlayerCharacter::GetSingleton();
    const auto& rg = g_gems[a_gemIdx];
    int         lvIdx = std::clamp(a_level, 1, 5) - 1;
    while (lvIdx > 0 && !rg.items[lvIdx]) {
        --lvIdx;  // singleLevel curated gems only populate items[0] (F1b) —
                  // a converted L2 Soul Trap/Waterbreathing record hands back
                  // the highest populated form instead of a null no-op
    }
    auto* gemForm = rg.items[lvIdx];
    if (!player || !a_dest || !a_placeActor || !gemForm) {
        return;
    }
    if (a_xp <= 0.0f || a_level >= 5) {
        a_dest->AddObjectToContainer(gemForm, nullptr, 1, nullptr);  // m27: no bag clutter
        return;
    }
    auto ref = a_placeActor->PlaceObjectAtMe(gemForm, false);
    if (!ref) {
        spdlog::error("[menu] PlaceObjectAtMe failed for '{}' — plain gem given instead", rg.def->gid);
        a_placeActor->AddObjectToContainer(gemForm, nullptr, 1, nullptr);  // byte-parity: old gave to placeActor
        return;
    }
    auto&               xl = ref->extraList;
    // A PlaceObjectAtMe ref has NO owner, so ownership falls back to the
    // cell/location owner — picking it up in town, witnessed, was THEFT
    // (marth's 100g bounty on gem swaps near guards, m17b). Own it first.
    xl.SetOwner(player->GetActorBase());
    const std::uint16_t uid = MintUID(gemForm->GetFormID());
    xl.Add(new RE::ExtraUniqueID(gemForm->GetFormID(), uid));
    const std::string name = std::format("{} ({:.0f}/{:.0f})", gemForm->GetName(), a_xp,
                                          NextThreshold(rg.def, a_level));
    auto* xText = new RE::ExtraTextDisplayData(name.c_str());
    xl.Add(xText);
    xText->GetDisplayName(gemForm, 1.0f);
    // v12: record WHO holds it — non-player placeActor (a follower via the API) so
    // RecoverStrandedGems audits the record against that holder, not the pouch.
    const RE::FormID holder = a_placeActor->IsPlayerRef() ? 0 : a_placeActor->GetFormID();
    g_sockets[MakeKey(gemForm->GetFormID(), uid)] =
        SocketRecord{ rg.def->gid, static_cast<std::uint8_t>(lvIdx + 1), a_xp, holder };
    a_placeActor->PickUpObject(ref.get(), 1, false, false);
    // m51 F-A1 class: PickUpObject can refuse SILENTLY (3D not loaded, mid-attach —
    // likelier for a follower than the player). Never leave a world ref carrying a
    // live loose record: RecoverStrandedGems would then duplicate it into the pouch.
    // Delete the ref, drop the record, hand back a plain gem (banked XP forgone, but
    // no strand/dup). The player-at-a-station happy path is unaffected.
    if (!FindInstanceXList(a_placeActor, gemForm, uid)) {
        g_sockets.erase(MakeKey(gemForm->GetFormID(), uid));
        ref->Disable();
        ref->SetDelete(true);
        a_dest->AddObjectToContainer(gemForm, nullptr, 1, nullptr);
        spdlog::warn("[gem] PickUpObject refused for '{}' {:08X}/{} — plain gem given, XP forgone",
                     rg.def->gid, gemForm->GetFormID(), uid);
        return;
    }
    spdlog::info("[menu] gem instance {:08X}/{}: '{}' as '{}'", gemForm->GetFormID(), uid,
                 rg.def->gid, name);
}

void GiveGemInstance(int a_gemIdx, int a_level, float a_xp) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        return;
    }
    auto* pouch = PouchRef();
    GiveGemInstanceCore(pouch ? pouch : static_cast<RE::TESObjectREFR*>(player), player,
                        a_gemIdx, a_level, a_xp);
}

// ABI v3: hand a returned/evicted gem to a specific actor's OWN inventory (never
// the shared pouch). Used only by the follower-facing SocketGem/UnsocketGem API.
void GiveGemInstanceToActor(RE::Actor* a_dest, int a_gemIdx, int a_level, float a_xp) {
    if (a_dest) {
        GiveGemInstanceCore(a_dest, a_dest, a_gemIdx, a_level, a_xp);
    }
}

// ── Menu state: draw thread reads, SKSE tasks write ───────────────────

bool IsWornXList(const RE::ExtraDataList* a_xl) {
    return a_xl->HasType(RE::ExtraDataType::kWorn) ||
           a_xl->HasType(RE::ExtraDataType::kWornLeft);
}

// xp/hooks (follower pouch tabs, Stage 1): collect an actor's socketable gear as
// MenuItemRows for that actor's tab. READ-ONLY by design — unlike the player path
// it NEVER mints a uid onto plain gear (a follower's gear must not be mutated just
// by opening the pouch; Stage-2 socketing will mint on demand). Lists each of the
// actor's OURS-socketed instances (a g_sockets record on its uid) with per-slot gem
// detail, plus one row per eligible plain (un-socketed) gear so it's visible.
void CollectSocketableItems(RE::TESObjectREFR* a_holder, std::vector<MenuItemRow>& a_out) {
    if (!a_holder) {
        return;
    }
    auto inv = a_holder->GetInventory([](RE::TESBoundObject& o) {
        return o.Is(RE::FormType::Weapon) || o.Is(RE::FormType::Armor);
    });
    for (const auto& [obj, data] : inv) {
        if (data.first <= 0 || !obj) {
            continue;
        }
        const bool  isArmor = obj->Is(RE::FormType::Armor);
        const bool  eligible = isArmor ? IsSocketableArmorBase(obj->As<RE::TESObjectARMO>())
                                       : IsSocketableWeaponBase(obj->As<RE::TESObjectWEAP>());
        const char* baseName = obj->GetName();
        if (!baseName || !*baseName) {
            continue;
        }
        std::int32_t socketed = 0;
        if (data.second && data.second->extraLists) {
            for (auto* xl : *data.second->extraLists) {
                if (!xl) {
                    continue;
                }
                if (!xl->HasType(RE::ExtraDataType::kEnchantment)) {
                    // A WORN but UN-socketed eligible piece (e.g. gear the follower
                    // just equipped): surface it as its own "(worn)" row so the player
                    // sees what they're wearing and can socket it. The player tab gets
                    // this for free (worn gear is pre-minted); the follower collector
                    // is read-only, so emit it WITHOUT minting (uid may be 0 — Stage-2
                    // socketing mints in place). Count it so the plain-pool aggregate
                    // below excludes it (marth's MFO report; Fable Issue-5).
                    if (eligible && IsWornXList(xl)) {
                        socketed += std::max(xl->GetCount(), 1);
                        auto*       wxid = xl->GetByType<RE::ExtraUniqueID>();
                        MenuItemRow row;
                        row.base = obj->GetFormID();
                        row.isArmor = isArmor;
                        row.worn = true;
                        row.uid = wxid ? wxid->uniqueID : 0;
                        row.capacity = SocketCapacity(obj);
                        row.label = std::string(baseName) + "  (worn)";
                        a_out.push_back(std::move(row));
                    }
                    continue;  // other plain units → plain pool below
                }
                // ANY enchanted unit is distinct — exclude it from the plain pool
                // whether or not it's ours (a follower's own player-enchant too), so
                // it's never mislabeled as plain socketable (Fable Stage-1 Issue-1;
                // mirrors the player collector). Only OURS gets a detail row.
                socketed += std::max(xl->GetCount(), 1);
                auto* xid = xl->GetByType<RE::ExtraUniqueID>();
                if (!xid) {
                    continue;  // enchanted, never stamped by us
                }
                bool ours = false;
                for (int s = 0; s < kMaxSockets; ++s) {
                    if (g_sockets.contains(MakeKey(obj->GetFormID(), xid->uniqueID,
                                                   static_cast<std::uint8_t>(s)))) {
                        ours = true;
                        break;
                    }
                }
                if (!ours) {
                    continue;  // foreign/player enchant — excluded, no row
                }
                MenuItemRow row;
                row.base = obj->GetFormID();
                row.isArmor = isArmor;
                row.worn = IsWornXList(xl);
                row.uid = xid->uniqueID;
                row.capacity = SocketCapacity(obj);
                for (int s = 0; s < row.capacity && s < kMaxSockets; ++s) {
                    auto it = g_sockets.find(MakeKey(row.base, xid->uniqueID,
                                                     static_cast<std::uint8_t>(s)));
                    if (it == g_sockets.end()) {
                        continue;
                    }
                    if (auto gemIt = g_gemByGid.find(it->second.gid); gemIt != g_gemByGid.end()) {
                        const auto& rg = g_gems[gemIt->second];
                        if (rg.def->isSupport &&
                            rg.def->supportType == meo::SupportType::kConduit) {
                            row.hasConduit = true;
                        }
                        row.slotGem[s] = std::format("{} {}", GemName(rg),
                                                     meo::kRoman[it->second.level - 1]);
                        row.slotGemIdx[s] = gemIt->second;
                        row.slotLevel[s] = it->second.level;
                        row.slotTheme[s] = static_cast<int>(rg.def->theme);
                        row.slotXp[s] = it->second.xp;
                        row.slotNeed[s] = NextThreshold(rg.def, it->second.level);
                    } else {
                        row.slotGem[s] = "gem from a missing master";
                    }
                }
                row.label = baseName;
                if (row.worn) {
                    row.label += "  (worn)";
                }
                a_out.push_back(std::move(row));
            }
        }
        if (eligible && data.first - socketed > 0) {
            MenuItemRow row;
            row.base = obj->GetFormID();
            row.isArmor = isArmor;
            row.capacity = SocketCapacity(obj);
            row.label = baseName;
            if (data.first - socketed > 1) {
                row.label += std::format("  x{}", data.first - socketed);
            }
            a_out.push_back(std::move(row));
        }
    }
}

// Main thread only. Rebuilds both panes from the live inventory. Weapon
// instances without a uid get one stamped eagerly (Wheeler does the same
// for all weapons/armor) so every listed row has a stable identity.
void BuildMenuSnapshot() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        return;
    }
    std::vector<MenuItemRow> items;
    std::vector<MenuGemRow>  gems;
    std::vector<MenuSoulRow> souls;
    // m27: one collector, two containers — gems normally live in the
    // pouch, but anything still in transit through the player's bags
    // (route task pending) is listed too so nothing ever vanishes.
    auto collectGemRows = [&](RE::TESBoundObject* obj, std::int32_t a_total,
                              RE::InventoryEntryData* a_entry) {
                auto it = g_gemByItem.find(obj->GetFormID());
                if (it == g_gemByItem.end()) {
                    return;
                }
                std::int32_t plain = a_total;
                if (a_entry && a_entry->extraLists) {
                    for (auto* xl : *a_entry->extraLists) {
                        if (!xl) {
                            continue;
                        }
                        plain -= std::max(xl->GetCount(), 1);
                        auto* xid = xl->GetByType<RE::ExtraUniqueID>();
                        auto  recIt = xid ? g_sockets.find(MakeKey(obj->GetFormID(), xid->uniqueID))
                                          : g_sockets.end();
                        if (recIt == g_sockets.end()) {
                            ++plain;  // no banked record: behaves as a plain gem
                            continue;
                        }
                        const auto& rg = g_gems[it->second.first];
                        MenuGemRow  row;
                        row.base = obj->GetFormID();
                        row.isArmor = rg.def->isArmor;
                        row.isSupport = rg.def->isSupport;
                        row.uid = xid->uniqueID;
                        row.label = obj->GetName();
                        row.gemIdx = it->second.first;
                        row.level = recIt->second.level;
                        row.theme = static_cast<int>(rg.def->theme);
                        row.xp = recIt->second.xp;
                        row.need = NextThreshold(rg.def, recIt->second.level);
                        gems.push_back(std::move(row));
                    }
                }
                if (plain > 0) {
                    MenuGemRow row;
                    row.base = obj->GetFormID();
                    row.isArmor = g_gems[it->second.first].def->isArmor;
                    row.isSupport = g_gems[it->second.first].def->isSupport;
                    row.label = obj->GetName();
                    if (plain > 1) {
                        row.label += std::format("  x{}", plain);
                    }
                    row.gemIdx = it->second.first;
                    row.level = it->second.second;
                    row.theme = static_cast<int>(g_gems[it->second.first].def->theme);
                    gems.push_back(std::move(row));
                }

    };
    auto inv = player->GetInventory([](RE::TESBoundObject& o) {
        return o.Is(RE::FormType::Weapon) || o.Is(RE::FormType::Armor) ||
               o.Is(RE::FormType::Misc) || o.Is(RE::FormType::SoulGem);  // m25: fuel list
    });
    for (const auto& [obj, data] : inv) {
        if (data.first <= 0) {
            continue;
        }
        const bool isWeap = obj->Is(RE::FormType::Weapon);
        const bool isArmor = obj->Is(RE::FormType::Armor);
        if (isWeap || isArmor) {
            // Ineligible bases are hidden — but an instance that already
            // holds one of our gems stays listed so the gem can come back.
            const bool eligible = isWeap
                ? IsSocketableWeaponBase(obj->As<RE::TESObjectWEAP>())
                : IsSocketableArmorBase(obj->As<RE::TESObjectARMO>());
            const char* baseName = obj->GetName();
            if (!baseName || !*baseName) {
                continue;
            }
            std::int32_t instances = 0;
            if (data.second && data.second->extraLists) {
                for (auto* xl : *data.second->extraLists) {
                    if (!xl) {
                        continue;
                    }
                    const std::int32_t cnt = std::max(xl->GetCount(), 1);
                    auto* xid = xl->GetByType<RE::ExtraUniqueID>();
                    MenuItemRow row;
                    row.base = obj->GetFormID();
                    row.isArmor = isArmor;
                    row.worn = IsWornXList(xl);
                    if (xl->HasType(RE::ExtraDataType::kEnchantment)) {
                        // Enchanted units are distinct — never part of the plain pool.
                        instances += cnt;
                        if (!xid) {
                            continue;  // enchanted, never stamped by us
                        }
                        // Ours only if at least one socket slot has a record;
                        // otherwise it's a player/base enchant — not socketable.
                        bool ours = false;
                        for (int s = 0; s < kMaxSockets; ++s) {
                            if (g_sockets.contains(MakeKey(row.base, xid->uniqueID,
                                                           static_cast<std::uint8_t>(s)))) {
                                ours = true;
                                break;
                            }
                        }
                        if (!ours) {
                            continue;
                        }
                    } else {
                        if (!eligible) {
                            continue;
                        }
                        // A stack sharing one extraList (count > 1) must NOT become
                        // a single instance row: stamping it would enchant every unit
                        // for one gem. Leave those in the plain pool (below).
                        if (cnt > 1) {
                            continue;
                        }
                        instances += cnt;  // a genuine singleton instance
                        if (!xid) {
                            xid = new RE::ExtraUniqueID(obj->GetFormID(), MintUID(obj->GetFormID()));
                            xl->Add(xid);
                        }
                    }
                    row.uid = xid->uniqueID;
                    row.capacity = SocketCapacity(obj);
                    for (int s = 0; s < row.capacity && s < kMaxSockets; ++s) {
                        auto it = g_sockets.find(MakeKey(row.base, xid->uniqueID,
                                                         static_cast<std::uint8_t>(s)));
                        if (it == g_sockets.end()) {
                            continue;
                        }
                        if (auto gemIt = g_gemByGid.find(it->second.gid); gemIt != g_gemByGid.end()) {
                            const auto& rg = g_gems[gemIt->second];
                            if (rg.def->isSupport &&
                                rg.def->supportType == meo::SupportType::kConduit) {
                                row.hasConduit = true;  // m36: adapts off-domain gems
                            }
                            row.slotGem[s] = std::format("{} {}", GemName(rg),
                                                         meo::kRoman[it->second.level - 1]);
                            row.slotGemIdx[s] = gemIt->second;
                            row.slotLevel[s] = it->second.level;
                            row.slotTheme[s] = static_cast<int>(rg.def->theme);
                            row.slotXp[s] = it->second.xp;
                            row.slotNeed[s] = NextThreshold(rg.def, it->second.level);
                        } else {
                            row.slotGem[s] = "gem from a missing master";
                        }
                    }
                    row.label = baseName;
                    if (row.worn) {
                        row.label += "  (worn)";
                    }
                    items.push_back(std::move(row));
                }
            }
            if (eligible && data.first - instances > 0) {
                MenuItemRow row;
                row.base = obj->GetFormID();
                row.isArmor = isArmor;
                row.capacity = SocketCapacity(obj);
                row.label = baseName;
                if (data.first - instances > 1) {
                    row.label += std::format("  x{}", data.first - instances);
                }
                items.push_back(std::move(row));
            }
        } else if (auto* sg = obj->As<RE::TESSoulGem>(); sg) {
            // m25 station redesign: the right pane's fuel list. Reusable gems
            // (Azura's Star) stay excluded, matching the feed path.
            if (g_reusableSoulGemKW && sg->HasKeyword(g_reusableSoulGemKW)) {
                continue;
            }
            const int   baseSoul = static_cast<int>(sg->GetContainedSoul());
            std::int32_t plainCnt = data.first;
            std::array<std::int32_t, 6> bySoul{};
            if (data.second && data.second->extraLists) {
                for (auto* xs : *data.second->extraLists) {
                    if (!xs) {
                        continue;
                    }
                    const std::int32_t c = std::max(xs->GetCount(), 1);
                    int s = baseSoul;
                    if (auto* es = xs->GetByType<RE::ExtraSoul>()) {
                        s = static_cast<int>(es->GetContainedSoul());
                    }
                    if (s >= 1 && s <= 5) {
                        bySoul[s] += c;
                    }
                    plainCnt -= c;
                }
            }
            if (plainCnt > 0 && baseSoul >= 1 && baseSoul <= 5) {
                bySoul[baseSoul] += plainCnt;
            }
            for (int s = 1; s <= 5; ++s) {
                if (bySoul[s] <= 0) {
                    continue;
                }
                MenuSoulRow row;
                row.base = obj->GetFormID();
                row.soul = s;
                row.label = obj->GetName();
                if (bySoul[s] > 1) {
                    row.label += std::format("  x{}", bySoul[s]);
                }
                souls.push_back(std::move(row));
            }
        } else {
            collectGemRows(obj, data.first, data.second.get());
        }
    }
    if (auto* pouch = PouchRef()) {
        for (const auto& [obj, data] : pouch->GetInventory(
                 [](RE::TESBoundObject& o) { return o.Is(RE::FormType::Misc); })) {
            if (data.first > 0) {
                collectGemRows(obj, data.first, data.second.get());
            }
        }
    }
    std::sort(items.begin(), items.end(), [](const MenuItemRow& a, const MenuItemRow& b) {
        if (a.worn != b.worn) {
            return a.worn;
        }
        return a.label < b.label;
    });
    std::sort(gems.begin(), gems.end(), [](const MenuGemRow& a, const MenuGemRow& b) {
        return a.label < b.label;
    });
    // Follower pouch tabs (Stage 1, read-only): one tab per NEARBY teammate (all of
    // them, even gem-less, per marth), built with the no-mint collector. The shared
    // pouch (gems/souls) is unchanged — tabs only switch whose gear the left pane
    // shows. Same nearby-range as the kill-XP share.
    std::string pName;
    if (const char* pn = player->GetName()) {
        pName = pn;
    }
    if (pName.empty()) {
        pName = "You";
    }
    std::vector<MenuState::FollowerTab> fTabs;
    if (auto* lists = RE::ProcessLists::GetSingleton()) {
        const RE::NiPoint3 pp = player->GetPosition();
        for (auto& handle : lists->highActorHandles) {
            auto a = handle.get();
            if (!a || a.get() == player || !a->IsPlayerTeammate() || a->IsDead()) {
                continue;
            }
            if (g_followerXpRange > 0.0f && a->GetPosition().GetDistance(pp) > g_followerXpRange) {
                continue;  // same "nearby" radius as the kill-XP share (0 = any loaded)
            }
            MenuState::FollowerTab tab;
            const char* nm = a->GetName();
            tab.name = (nm && *nm) ? nm : "Follower";
            tab.refID = a->GetFormID();  // Stage 2 socket target (stored refID, not a handle)
            CollectSocketableItems(a.get(), tab.items);
            std::sort(tab.items.begin(), tab.items.end(),
                      [](const MenuItemRow& x, const MenuItemRow& y) {
                          if (x.worn != y.worn) {
                              return x.worn;
                          }
                          return x.label < y.label;
                      });
            fTabs.push_back(std::move(tab));
        }
    }
    std::scoped_lock lk(g_menu.lock);
    std::sort(souls.begin(), souls.end(), [](const MenuSoulRow& a, const MenuSoulRow& b) {
        return a.soul != b.soul ? a.soul < b.soul : a.label < b.label;
    });
    g_menu.items = std::move(items);
    g_menu.souls = std::move(souls);
    g_menu.gems = std::move(gems);
    g_menu.playerTabName = std::move(pName);
    g_menu.followerTabs = std::move(fTabs);
    g_menu.activeTab = std::clamp(g_menu.activeTab, 0,
                                  static_cast<int>(g_menu.followerTabs.size()));
    // Re-derive the selection against the ACTIVE tab's items (player or follower),
    // so a socket/unsocket rebuild on a follower tab keeps its selection (Stage 2).
    std::vector<MenuItemRow>& reItems =
        (g_menu.activeTab == 0 || g_menu.followerTabs.empty())
            ? g_menu.items
            : g_menu.followerTabs[std::clamp(g_menu.activeTab - 1, 0,
                                             static_cast<int>(g_menu.followerTabs.size()) - 1)]
                  .items;
    int found = -1;
    if (g_menu.selBase) {  // re-locate the selected ITEM after the resort
        for (int i = 0; i < static_cast<int>(reItems.size()); ++i) {
            if (reItems[i].base == g_menu.selBase && reItems[i].uid == g_menu.selUid) {
                found = i;
                break;
            }
        }
    }
    g_menu.selItem = (found >= 0) ? found
                                  : std::clamp(g_menu.selItem, 0,
                                               std::max(0, static_cast<int>(reItems.size()) - 1));
    if (found < 0 && g_menu.selItem < static_cast<int>(reItems.size()) &&
        !reItems.empty()) {  // keep identity in sync with the fallback row
        g_menu.selBase = reItems[g_menu.selItem].base;
        g_menu.selUid = reItems[g_menu.selItem].uid;
    }
}

// ── Menu actions (SKSE tasks — main thread; all M4b-proven flows) ─────
// Stage 2: a_ownerRefID names WHOSE gear the socketed item is on (0 = player). The
// gem itself always returns to the shared pouch (GiveGemInstance → player pouch) —
// followers have no pouch. Only the ITEM lookup + rebuild/equip target the owner.
void MenuUnsocket(RE::FormID a_base, std::uint16_t a_uid, std::uint8_t a_slot,
                  RE::FormID a_ownerRefID = 0) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    RE::Actor* owner = player;
    if (a_ownerRefID) {
        auto* r = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_ownerRefID);
        owner = r ? r->As<RE::Actor>() : nullptr;
    }
    auto* form = RE::TESForm::LookupByID<RE::TESBoundObject>(a_base);
    auto  it = g_sockets.find(MakeKey(a_base, a_uid, a_slot));
    auto* xl = (form && owner) ? FindInstanceXList(owner, form, a_uid) : nullptr;
    if (!player || !owner || it == g_sockets.end() || !xl) {
        spdlog::warn("[menu] unsocket failed: {:08X}/{}[{}] rec={} xl={}", a_base, a_uid, a_slot,
                     it != g_sockets.end(), xl != nullptr);
        return;
    }
    const SocketRecord rec = it->second;
    auto gemIt = g_gemByGid.find(rec.gid);
    // A gem form for this record must resolve (Phase 3 F1: disabled minted /
    // stale-ESP families) — otherwise GiveGemInstance below would silently
    // no-op AFTER the erase and the gem+XP would be destroyed, not returned.
    // Walk down like GiveGemInstance does (F1b): singleLevel curated gems
    // only populate items[0], and converted records can legitimately be L2.
    int li = std::clamp<int>(rec.level, 1, 5) - 1;
    if (gemIt != g_gemByGid.end()) {
        while (li > 0 && !g_gems[gemIt->second].items[li]) {
            --li;
        }
    }
    if (gemIt == g_gemByGid.end() || !g_gems[gemIt->second].items[li]) {
        Notify("That gem's essence is missing from this load order.");
        return;
    }
    g_sockets.erase(it);
    // Rebuild from whatever slots remain (strips the enchant + name if none).
    RebuildInstanceEnchant(form, xl, owner);  // owner-correct: no follower cap-strip
    if (IsWornXList(xl)) {
        EquipCycleWorn(owner, form, xl);  // m23c: real teardown — Update alone
                                          // leaves the removed gem's ability live
        // m35c cap redistribution is a PLAYER stat-stacking concern only.
        if (owner->IsPlayerRef() && WornGidCount(rec.gid) >= 2) {
            ReapplyWornSockets(true, true, false);
        }
    }
    spdlog::info("[menu] unsocketed {:08X}/{}[{}]: '{}' L{} xp={:.0f}", a_base, a_uid, a_slot,
                 rec.gid, rec.level, rec.xp);
    GiveGemInstance(gemIt->second, rec.level, rec.xp);
    const auto& rg = g_gems[gemIt->second];
    Notify(std::format("{} {} returned to your pouch.", GemName(rg), meo::kRoman[rec.level - 1]));
    PlayGemSfx(GemSfx::kRemove);
}

// M10 (stage 2b): destroy a socketed gem at a station, reclaiming 1/10 of its
// banked Gem XP as the largest filled soul gem it affords (the only investment
// sink that recovers anything). The gem itself is gone — not returned.
void DestroyGem(RE::FormID a_base, std::uint16_t a_uid, std::uint8_t a_slot) {
    static const char* kSoulNames[5] = { "petty", "lesser", "common", "greater", "grand" };
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* form = RE::TESForm::LookupByID<RE::TESBoundObject>(a_base);
    auto  it = g_sockets.find(MakeKey(a_base, a_uid, a_slot));
    auto* xl = form ? FindInstanceXList(player, form, a_uid) : nullptr;
    if (!player || it == g_sockets.end() || !xl) {
        return;
    }
    const SocketRecord rec = it->second;
    const float        reclaim = rec.xp / 10.0f;
    int                tier = -1;
    for (int i = 0; i < 5; ++i) {
        if (reclaim >= kSoulFeedXP[i]) {
            tier = i;
        }
    }
    g_sockets.erase(it);
    RebuildInstanceEnchant(form, xl);  // rebuild from remaining slots (or strip)
    if (IsWornXList(xl)) {
        EquipCycleWorn(player, form, xl);  // m23c: same stale-ability teardown as unsocket
        if (WornGidCount(rec.gid) >= 2) {  // m35c: destroying may un-cap a 3rd copy elsewhere
            ReapplyWornSockets(true, true, false);
        }
    }
    if (tier >= 0 && g_filledSoulGems[tier]) {
        player->AddObjectToContainer(g_filledSoulGems[tier], nullptr, 1, nullptr);
        Notify(std::format("Gem destroyed — its essence yields a {} soul gem.", kSoulNames[tier]));
    } else {
        Notify("Gem destroyed — too little essence to reclaim a soul.");
    }
    GrantEnchantingXP(g_destroySkillXP * rec.level);  // m37: breaking a gem down teaches its craft (× level)
    spdlog::info("[destroy] {:08X}/{} '{}' L{} xp={:.0f} -> soul tier {}", a_base, a_uid, rec.gid,
                 rec.level, rec.xp, tier);
}

// Stage 2: a_ownerRefID names WHOSE gear receives the gem (0 = player). The GEM
// always comes from the shared pouch (player's pouch) — followers have no pouch;
// only the ITEM (find/mint/rebuild/equip) targets the owner, with the owner passed
// to StampInstance so the player-only 2-of-a-kind cap never strips follower gear.
void MenuSocket(RE::FormID a_itemBase, std::uint16_t a_itemUid, RE::FormID a_gemBase,
                std::uint16_t a_gemUid, int a_targetSlot = -1, RE::FormID a_ownerRefID = 0,
                bool a_preferWorn = true) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    RE::Actor* owner = player;
    if (a_ownerRefID) {
        auto* r = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_ownerRefID);
        owner = r ? r->As<RE::Actor>() : nullptr;
    }
    auto* itemForm = RE::TESForm::LookupByID<RE::TESBoundObject>(a_itemBase);
    auto* gemForm = RE::TESForm::LookupByID<RE::TESObjectMISC>(a_gemBase);
    auto  gemMapIt = g_gemByItem.find(a_gemBase);
    if (!player || !owner || !itemForm || !gemForm || gemMapIt == g_gemByItem.end()) {
        return;
    }
    const bool gemIsSupport = g_gems[gemMapIt->second.first].def->isSupport;
    const bool gemIsArmor   = g_gems[gemMapIt->second.first].def->isArmor;
    // Support gems (m36) are domain-agnostic but only work in a dual-socket
    // (linked) item. The normal-gem domain rule is checked AFTER the uid is
    // known, because a Conduit in the item relaxes it (off-domain adapter).
    if (gemIsSupport && SocketCapacity(itemForm) < 2) {
        Notify("Support gems only work in a linked (dual-socket) item.");
        return;
    }
    RE::ExtraDataList* xl = nullptr;
    if (a_itemUid) {
        xl = FindInstanceXList(owner, itemForm, a_itemUid);
    } else {
        // Stage 2: a follower's WORN gear is displayed without a minted uid (the
        // collector is read-only). Socketing it must NOT drop/unequip it, so mint
        // the uid IN PLACE onto its existing worn xList. (Player worn gear is already
        // pre-minted at display time, so this branch is a follower path in practice.)
        // a_preferWorn=false means the player picked a SPARE (unworn) row for a base
        // whose worn copy is also uid-less — skip the worn-first scan so the spare is
        // minted, not the equipped piece (Fable Issue-1, worn/spare same-base UI).
        if (a_preferWorn) {
        if (auto* changes = owner->GetInventoryChanges(); changes && changes->entryList) {
            for (auto* e : *changes->entryList) {
                if (!e || e->object != itemForm || !e->extraLists) {
                    continue;
                }
                for (auto* xw : *e->extraLists) {
                    // Never mint onto a worn xList carrying a FOREIGN enchant (Fable
                    // Issue-1): a player/base-enchanted worn item has kEnchantment +
                    // no uid, and minting there would strand a stray uid on gear MEO
                    // doesn't own and then abort at the "already enchanted" guard.
                    if (xw && IsWornXList(xw) && !xw->GetByType<RE::ExtraUniqueID>() &&
                        !xw->HasType(RE::ExtraDataType::kEnchantment)) {
                        const std::uint16_t uid = MintUID(a_itemBase);
                        xw->Add(new RE::ExtraUniqueID(a_itemBase, uid));
                        xl = xw;
                        spdlog::info("[menu] minted worn instance {:08X}/{} in place", a_itemBase,
                                     uid);
                        break;
                    }
                }
                if (xl) {
                    break;
                }
            }
        }
        }  // a_preferWorn (skipped for a spare row so the drop-mint below runs)
        if (!xl) {
            // A never-touched plain (UNWORN) stack: run one unit through the proven
            // drop-stamp-pickup flow so the ENGINE mints its extra list (NG 3.7
            // declares but does not export the ExtraDataList constructor, and
            // hand-building one would break the engine-flows rule anyway).
            const auto dropped = owner->RemoveItem(itemForm, 1, RE::ITEM_REMOVE_REASON::kDropping,
                                                   nullptr, nullptr);
            if (auto ref = dropped.get()) {
                ref->extraList.SetOwner(owner->GetActorBase());  // never theft (m17b)
                const std::uint16_t uid = MintUID(a_itemBase);
                ref->extraList.Add(new RE::ExtraUniqueID(a_itemBase, uid));
                owner->PickUpObject(ref.get(), 1, false, false);
                xl = FindInstanceXList(owner, itemForm, uid);
                if (xl) {
                    spdlog::info("[menu] minted instance {:08X}/{} via drop/pickup", a_itemBase, uid);
                } else {
                    // m51 F-A1: PickUpObject can refuse SILENTLY (mid-attach actor,
                    // 3D not loaded). Never leave the item as a dropped world ref —
                    // delete it and hand the plain item back (no g_sockets record
                    // exists yet), then the abort below leaves the gem untouched.
                    ref->Disable();
                    ref->SetDelete(true);
                    owner->AddObjectToContainer(itemForm, nullptr, 1, nullptr);
                    spdlog::warn("[menu] PickUpObject refused for {:08X} — item returned, "
                                 "socket aborted", a_itemBase);
                }
            }
        }
    }
    if (!xl) {
        Notify("That item is no longer in your inventory.");
        return;
    }
    // Multi-socket placement. Our own combined enchant doesn't block — only a
    // foreign (player/base) one. m35e (marth: swap without removing first): when
    // a_targetSlot names a slot that already holds one of OUR gems, we evict it
    // to the pouch below and stamp the replacement in its place — the "remove +
    // apply" the player would otherwise do by hand, in one click. a_targetSlot
    // -1 keeps the old behaviour (fill the first free slot).
    auto* itemXid = xl->GetByType<RE::ExtraUniqueID>();
    const std::uint16_t uid = itemXid ? itemXid->uniqueID : 0;
    const int cap = SocketCapacity(itemForm);
    int  firstFree = -1;
    bool ourSockets = false;
    for (int s = 0; s < cap; ++s) {
        if (g_sockets.contains(MakeKey(a_itemBase, uid, static_cast<std::uint8_t>(s)))) {
            ourSockets = true;
        } else if (firstFree < 0) {
            firstFree = s;
        }
    }
    if (xl->HasType(RE::ExtraDataType::kEnchantment) && !ourSockets) {
        Notify("That item is already enchanted.");
        return;
    }
    const int freeSlot = (a_targetSlot >= 0 && a_targetSlot < cap) ? a_targetSlot : firstFree;
    if (freeSlot < 0) {
        Notify(cap > 1 ? "Every socket is already filled." : "That item's socket is filled.");
        return;
    }
    // m36: one support per item — reject a second support in any OTHER slot (the
    // placement slot itself may hold a support we're swapping out). Two supports
    // would both be inert (DESIGN §5).
    if (gemIsSupport) {
        for (int s = 0; s < cap; ++s) {
            if (s == freeSlot) {
                continue;
            }
            auto sit = g_sockets.find(MakeKey(a_itemBase, uid, static_cast<std::uint8_t>(s)));
            if (sit == g_sockets.end()) {
                continue;
            }
            auto sgi = g_gemByGid.find(sit->second.gid);
            if (sgi != g_gemByGid.end() && g_gems[sgi->second].def->isSupport) {
                Notify("An item can hold only one support gem.");
                return;
            }
        }
    }
    // m36: the normal-gem domain rule — off-domain is allowed ONLY when a Conduit
    // is present in the item to adapt it (DESIGN §5). A plain (Conduit-less) item
    // still refuses a mismatched gem.
    if (!gemIsSupport && gemIsArmor != itemForm->Is(RE::FormType::Armor) &&
        !ItemHasConduit(a_itemBase, uid)) {
        Notify("That gem doesn't fit that kind of gear.");
        return;
    }
    const auto [gemIdx, itemLevel] = gemMapIt->second;
    int          level = itemLevel;
    float        xp = 0.0f;
    bool         hadRec = false;
    SocketRecord saved{};
    RE::TESObjectREFR* gemHolder = player;  // m27: gems normally live in the pouch
    RE::ExtraDataList* gemXL = nullptr;
    std::uint16_t      useUid = a_gemUid;  // m35: the record's actual key (may drift)
    if (a_gemUid) {
        auto* pouch = PouchRef();
        if (pouch) {
            gemXL = FindInstanceXList(pouch, gemForm, a_gemUid);
            if (gemXL) {
                gemHolder = pouch;
            }
        }
        if (!gemXL) {
            gemXL = FindInstanceXList(player, gemForm, a_gemUid);
        }
        // m32h: the menu's uid can drift a frame behind an in-flight pouch
        // route. If the exact uid is gone, re-locate the SAME leveled gem —
        // any recorded instance of this base — and use its current uid.
        if (!gemXL) {
            auto relocate = [&](RE::TESObjectREFR* a_h) -> RE::ExtraDataList* {
                auto* ch = a_h ? a_h->GetInventoryChanges() : nullptr;
                if (!ch || !ch->entryList) {
                    return nullptr;
                }
                for (auto* e : *ch->entryList) {
                    if (!e || e->object != gemForm || !e->extraLists) {
                        continue;
                    }
                    for (auto* xl2 : *e->extraLists) {
                        auto* xid = xl2 ? xl2->GetByType<RE::ExtraUniqueID>() : nullptr;
                        if (xid && g_sockets.contains(MakeKey(a_gemBase, xid->uniqueID))) {
                            useUid = xid->uniqueID;
                            return xl2;
                        }
                    }
                }
                return nullptr;
            };
            gemXL = relocate(pouch);
            if (gemXL) {
                gemHolder = pouch;
            } else {
                gemXL = relocate(player);
            }
            if (gemXL && useUid != a_gemUid) {
                spdlog::info("[menu] gem uid drifted {} -> {} (pouch/inv sync)", a_gemUid, useUid);
            }
        }
        if (auto it = g_sockets.find(MakeKey(a_gemBase, useUid)); it != g_sockets.end()) {
            saved = it->second;
            hadRec = true;
            level = saved.level;
            xp = saved.xp;
            g_sockets.erase(it);
        }
        if (!gemXL) {
            spdlog::warn("[menu] socket gem {:08X}/{} not found in pouch or inventory",
                         a_gemBase, a_gemUid);
            Notify("That gem is no longer in your pouch.");
            if (hadRec) {
                g_sockets[MakeKey(a_gemBase, useUid)] = saved;
            }
            return;
        }
    } else {
        auto holds = [&](RE::TESObjectREFR* a_h) {
            return a_h && !a_h->GetInventoryCounts(
                              [&](RE::TESBoundObject& o) { return &o == gemForm; }).empty();
        };
        if (holds(PouchRef())) {
            gemHolder = PouchRef();
        } else if (!holds(player)) {
            Notify("That gem is no longer in your pouch.");
            return;
        }
    }
    // m35e swap: the target slot may already hold one of our gems (a full-item
    // swap). Return that gem to the pouch before stamping the replacement — the
    // remove half of the one-click swap. Done AFTER the incoming gem is fully
    // resolved so a failed lookup above aborts before we disturb the old gem.
    if (auto occ = g_sockets.find(MakeKey(a_itemBase, uid, static_cast<std::uint8_t>(freeSlot)));
        occ != g_sockets.end()) {
        const SocketRecord oldRec = occ->second;
        auto               oldIt = g_gemByGid.find(oldRec.gid);
        // Guard BEFORE erasing (Phase 3 F1): an evicted gem whose family or
        // gem form can't resolve on THIS load order would be destroyed,
        // not returned — abort the whole swap instead; the incoming gem
        // stays safe in the pouch (restore its loose record like the other
        // abort paths do). Same F1b walk-down as GiveGemInstance for
        // singleLevel curated gems whose records can legitimately be L2.
        int oli = std::clamp<int>(oldRec.level, 1, 5) - 1;
        if (oldIt != g_gemByGid.end()) {
            while (oli > 0 && !g_gems[oldIt->second].items[oli]) {
                --oli;
            }
        }
        if (oldIt == g_gemByGid.end() || !g_gems[oldIt->second].items[oli]) {
            Notify("The socketed gem's essence is missing from this load order.");
            if (hadRec) {
                g_sockets[MakeKey(a_gemBase, useUid)] = saved;
            }
            return;
        }
        g_sockets.erase(occ);
        GiveGemInstance(oldIt->second, oldRec.level, oldRec.xp);
        const auto& oldRg = g_gems[oldIt->second];
        Notify(std::format("{} {} returned to your pouch.", GemName(oldRg),
                           meo::kRoman[std::clamp<int>(oldRec.level, 1, 5) - 1]));
        spdlog::info("[menu] swap: evicted '{}' L{} from {:08X}/{}[{}]", oldRec.gid,
                     oldRec.level, a_itemBase, uid, freeSlot);
    }
    if (!StampInstance(itemForm, xl, gemIdx, level, static_cast<std::uint8_t>(freeSlot), xp,
                       owner)) {  // owner-correct: no follower cap-strip
        if (hadRec) {
            g_sockets[MakeKey(a_gemBase, useUid)] = saved;  // m35: restore under the drift-corrected key
        }
        return;
    }
    if (IsWornXList(xl)) {
        // m35c cap redistribution scans the PLAYER's worn gear — a player concern
        // only; a follower just gets the ability applied to its own worn item.
        if (owner->IsPlayerRef() && WornGidCount(g_gems[gemIdx].def->gid) > 2) {
            ReapplyWornSockets(true, true, false);  // m35c: a 3rd copy — redistribute the cap
        } else {
            ApplyWornAbility(owner, itemForm, xl, xl->HasType(RE::ExtraDataType::kWornLeft));
        }
    }
    gemHolder->RemoveItem(gemForm, 1, RE::ITEM_REMOVE_REASON::kRemove, gemXL, nullptr);
    const auto& rg = g_gems[gemIdx];
    Notify(std::format("{} {} socketed into {}.", GemName(rg), meo::kRoman[level - 1],
                       itemForm->GetName()));
    PlayGemSfx(GemSfx::kSocket);
}

// M10 (stage 2a): consume the smallest filled, non-reusable soul gem and
// grant its Gem XP (DESIGN §3) to one socketed gem. Enchanting-station only.
// a_soulLevel 0 = auto (smallest filled wins); 1..5 = feed exactly that tier
// (m25 station redesign: the player clicks the soul gem to burn).
void FeedSoulToGem(RE::FormID a_itemBase, std::uint16_t a_uid, std::uint8_t a_slot,
                   int a_soulLevel = 0) {
    static const char* kSoulNames[5] = { "petty", "lesser", "common", "greater", "grand" };
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* itemForm = RE::TESForm::LookupByID<RE::TESBoundObject>(a_itemBase);
    if (!player || !itemForm) {
        return;
    }
    auto recIt = g_sockets.find(MakeKey(a_itemBase, a_uid, a_slot));
    if (recIt == g_sockets.end()) {
        Notify("That gem is no longer socketed.");
        return;
    }
    auto* xl = FindInstanceXList(player, itemForm, a_uid);
    if (!xl) {
        Notify("That item is no longer in your inventory.");
        return;
    }
    // Smallest filled soul gem wins (fuel efficiency); Azura's Star etc. skipped.
    auto* changes = player->GetInventoryChanges();
    RE::TESSoulGem*    bestGem = nullptr;
    RE::ExtraDataList* bestXL = nullptr;
    int                bestSoul = 99;
    auto consider = [&](RE::TESSoulGem* sg, RE::ExtraDataList* xs, int soul) {
        if (a_soulLevel > 0 && soul != a_soulLevel) {
            return;  // m25: the menu names the exact tier to burn
        }
        if (soul >= 1 && soul < bestSoul) {
            bestSoul = soul; bestGem = sg; bestXL = xs;
        }
    };
    if (changes && changes->entryList) {
        for (auto* entry : *changes->entryList) {
            if (!entry || !entry->object) {
                continue;
            }
            auto* sg = entry->object->As<RE::TESSoulGem>();
            if (!sg || (g_reusableSoulGemKW && sg->HasKeyword(g_reusableSoulGemKW))) {
                continue;
            }
            const int baseSoul = static_cast<int>(sg->GetContainedSoul());
            bool hadInstance = false;
            if (entry->extraLists) {
                for (auto* xs : *entry->extraLists) {
                    if (!xs) {
                        continue;
                    }
                    hadInstance = true;
                    int s = baseSoul;
                    if (auto* es = xs->GetByType<RE::ExtraSoul>()) {
                        s = static_cast<int>(es->GetContainedSoul());
                    }
                    consider(sg, xs, s);
                }
            }
            if (!hadInstance) {
                consider(sg, nullptr, baseSoul);
            }
        }
    }
    if (!bestGem || bestSoul < 1) {
        Notify("You have no filled soul gems to feed.");
        return;
    }
    const int   idx = std::clamp(bestSoul, 1, 5) - 1;
    const float xp = kSoulFeedXP[idx] * (g_hasSoulFeeder ? 2.0f : 1.0f);  // Soul Feeder: x2
    player->RemoveItem(bestGem, 1, RE::ITEM_REMOVE_REASON::kRemove, bestXL, nullptr);
    // m25 (marth: "this needs to yield more"): soul feeding IS this list's
    // enchanting practice — MEO replaced the vanilla table flow that used to
    // train the skill, so the skill trains here. Roughly a vanilla enchant's
    // worth per soul of the same size, MCM-scalable.
    static constexpr float kSoulSkillXP[5] = { 11.0f, 26.0f, 56.0f, 94.0f, 150.0f };  // v1.0.6 marth: -25% from 15/35/75/125/200 (feeding was leveling Enchanting too fast)
    if (g_enchSkillXPMult > 0.0f) {
        player->AddSkillExperience(RE::ActorValue::kEnchanting,
                                   kSoulSkillXP[idx] * g_enchSkillXPMult);
    }
    auto gemIt = g_gemByGid.find(recIt->second.gid);
    if (gemIt == g_gemByGid.end()) {
        return;
    }
    const bool left = xl->HasType(RE::ExtraDataType::kWornLeft);
    const bool grew = GrantGemXP(player, itemForm, xl, left, recIt->second, gemIt->second, xp, a_uid);
    Notify(grew ? std::format("Fed a {} soul (+{:.0f} Gem XP).", kSoulNames[idx], xp)
                : "That gem is already mastered — the soul is spent for nothing.");
    spdlog::info("[feed] {} soul -> {:08X}/{} : +{:.0f} gem xp, +{:.0f} ench skill xp",
                 kSoulNames[idx], a_itemBase, a_uid, xp,
                 kSoulSkillXP[idx] * g_enchSkillXPMult);
}

void QueueMenuTask(std::function<void()> a_fn) {
    // Belt (beta1 double-fire fix): claim the busy flag atomically so two action
    // rows activated in the SAME frame (e.g. a mouse click and a pad-A on
    // different rows) can't both queue against one snapshot. The single-shot
    // IsItemActivated edges are the primary fix; this closes the same-frame gap.
    if (g_menu.busy.exchange(true)) {
        return;  // an action is already in flight — the pane is about to draw disabled
    }
    SKSE::GetTaskInterface()->AddTask([fn = std::move(a_fn)]() {
        fn();
        // m24c (marth: adding a 2nd gem "changed" the 1st gem's magnitude):
        // Update*Ability's replace can leave the PREVIOUS combined ability
        // alive next to the new one — two Resist Fire entries summing in the
        // effects list. Same engine gap as the unsocket orphan, socket
        // direction. Sweep after every menu action, not just on load.
        DispelStaleGemEffects();
        BuildMenuSnapshot();
        g_menu.busy = false;
    });
}

void CloseGemMenu() {
    const bool wasStation = g_menu.station.load();
    g_menu.open = false;
    g_menu.wantClose = false;
    // m18b: in takeover mode the vanilla CraftingMenu was hidden at open, so
    // its normal exit never runs and the player stays locked at the bench.
    // Force the furniture exit ourselves (the standard forced-idle release).
    if (wasStation && g_stationTakeover) {
        SKSE::GetTaskInterface()->AddTask([]() {
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (player && player->GetOccupiedFurniture()) {
                player->NotifyAnimationGraph("IdleForceDefaultState");
            }
        });
    }
}

// m54: "Vanilla Enchanter" — hand this visit to the engine's own enchanting menu.
// Engine flows only (follow-engine-flows): remember the bench, leave it the way Close
// does (IdleForceDefaultState, via CloseGemMenu), then re-ACTIVATE the same furniture so
// the game seats the player and opens its CraftingMenu itself; MenuSink consumes the
// one-shot flag and leaves that menu vanilla. Re-seating also re-fires quest OnSit
// handlers (Winterhold QE keys its progress off OnSit/OnGetUp at IsEnchanting benches).
void RequestVanillaStation() {
    SKSE::GetTaskInterface()->AddTask([]() {
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto  furn = player ? player->GetOccupiedFurniture() : RE::ObjectRefHandle{};
        if (!furn.get()) {
            spdlog::warn("[station] vanilla enchanter: player isn't at a bench");
            return;
        }
        g_vanillaStationOnce = true;
        CloseGemMenu();  // takeover: forces the furniture exit
        std::thread([furn]() {
            // Re-activate once the exit has settled; retry while still seated.
            for (int attempt = 0; attempt < 6; ++attempt) {
                std::this_thread::sleep_for(std::chrono::milliseconds(700));
                std::promise<bool> done;
                auto               fut = done.get_future();
                SKSE::GetTaskInterface()->AddTask([furn, &done]() {
                    auto* pc = RE::PlayerCharacter::GetSingleton();
                    auto  ref = furn.get();
                    if (!pc || !ref || pc->GetOccupiedFurniture().get()) {
                        done.set_value(false);  // still getting up — try again shortly
                        return;
                    }
                    ref->ActivateRef(pc, 0, nullptr, 1, false);
                    done.set_value(true);
                });
                if (fut.get()) {
                    break;
                }
            }
            // Never leave the flag armed: if the reopen didn't consume it, the NEXT
            // normal bench visit would silently skip the gem menu.
            std::this_thread::sleep_for(std::chrono::milliseconds(4000));
            if (g_vanillaStationOnce.exchange(false)) {
                spdlog::warn("[station] vanilla enchanter: reopen not observed — flag cleared");
            }
        }).detach();
    });
}

void OpenGemMenu(bool a_station);  // declared earlier; defined after the render hooks

// ── Render + input hooks (Wheeler pattern, IDs verified from source) ──
namespace menuhook {

    ID3D11Device*        g_device = nullptr;
    ID3D11DeviceContext* g_context = nullptr;
    std::atomic<bool>    g_d3dReady{ false };
    // Backbuffer size, cached at init. The Win32 backend derives
    // io.DisplaySize from GetClientRect, which under Proton/upscalers can
    // disagree with the render target — ImGui then draws off-center. The
    // present hook overrides DisplaySize with these every frame.
    float g_bbW = 0.0f;
    float g_bbH = 0.0f;
    // m23c: real typefaces, loaded at init scaled to the backbuffer (the
    // upscaled default bitmap font was the menu's biggest visual weakness).
    // Optional files — absent means ImGui default at the legacy global scale.
    ImFont* g_fontBody = nullptr;
    ImFont* g_fontHead = nullptr;
    ImFont* g_fontSans = nullptr;  // Quicksilver skin face (m24)
    // m23c input-quality state (see InputDispatchHook / DrawGemMenu):
    // shout-key close triggers on RELEASE with both edges swallowed, gated on
    // a press seen while open; the cursor position is pushed to ImGui on every
    // open so the first click lands even before the mouse ever moves.
    std::atomic<bool>          g_shoutDownSeen{ false };
    std::atomic<bool>          g_cursorInit{ false };
    // xp/hooks-S2: ImGui's IO event queue is NOT thread-safe. The input-dispatch
    // hook (main/input thread) pushes Add*Event, the WndProc hook (window thread)
    // calls ClearInputKeys, and the present hook (render thread) drains the queue
    // in NewFrame — concurrent push/drain is a data race on a std::vector. This
    // one mutex serializes every ImGui-IO touch across the three threads. Held
    // only around the IO block on each thread (never around the passthrough to
    // the original engine func), so no cross-lock with g_menu's snapshot mutex.
    std::mutex                 g_imguiIoMx;
    std::atomic<float>         g_cursorX{ -1.0f };  // m35: read on render thread, written on input thread
    std::atomic<float>         g_cursorY{ -1.0f };
    std::atomic<std::uint64_t> g_destroyArm{ 0 };  // armed Destroy row (two-click confirm)
    // m32f controller: left-stick nav state (edge-triggered -> dpad keys;
    // ImGui's own nav repeat handles held directions)
    bool g_stickNav[4] = { false, false, false, false };  // up, down, left, right
    // m37d: d-pad/stick LEFT/RIGHT drive pane switching via this request (-1 = items,
    // +1 = gems), NOT ImGui nav. Keeping L/R out of ImGui removes the geometric
    // cross-pane nav that fought the deterministic SetKeyboardFocusHere switch. Set on
    // the input thread (down-edge only), consumed by the render-thread draw.
    std::atomic<int> g_paneReq{ 0 };
    // m37e: the gem menu's gamepad nav is now FULLY MANUAL — ImGui's built-in nav can't
    // reliably cross the scrolled side-by-side panes (two prior fixes stranded on it).
    // Directions/activate are intercepted in the input hook into these edge-triggered
    // requests (down-edge only); the draw consumes them against explicit selection state
    // and draws the highlight itself (never relies on ImGui keyboard focus for the panes).
    std::atomic<bool> g_reqUp{ false }, g_reqDown{ false }, g_reqActivate{ false };
    int g_navZone   = 0;  // 0 = panes, 1 = tab row (draw-thread state)
    int g_activePane = 0; // 0 = items, 1 = gems
    int g_gemSel    = 0;  // selected focusable row in the gems pane
    int g_gemCount  = 0;  // gems-pane focusable row count (recomputed each frame)
    int g_tabSel    = 0;  // highlighted tab while in the tab row (confirmed on A)

    // Accent per GemCatalog Theme (order frozen: kFire..kUtility). The one
    // visual anchor every style direction shares — gems read by color.
    inline constexpr ImVec4 kThemeCol[9] = {
        { 0.90f, 0.42f, 0.18f, 1.0f },  // Fire     — ember
        { 0.45f, 0.72f, 0.88f, 1.0f },  // Frost    — glacial
        { 0.62f, 0.62f, 0.95f, 1.0f },  // Shock    — arc indigo
        { 0.68f, 0.50f, 0.88f, 1.0f },  // Arcane   — violet
        { 0.80f, 0.28f, 0.38f, 1.0f },  // Drain    — crimson
        { 0.78f, 0.72f, 0.58f, 1.0f },  // Martial  — steel-tan
        { 0.52f, 0.70f, 0.42f, 1.0f },  // Roguish  — moss
        { 0.92f, 0.83f, 0.55f, 1.0f },  // Holy     — pale gold
        { 0.42f, 0.72f, 0.65f, 1.0f },  // Utility  — teal
    };
    ImVec4 ThemeCol(int a_theme) {
        return (a_theme >= 0 && a_theme < 9) ? kThemeCol[a_theme]
                                             : ImVec4(0.70f, 0.68f, 0.62f, 1.0f);
    }

    // Socket pip / gem swatch: a small diamond, the mod's own glyph — drawn
    // with primitives so no bundled font has to cover U+25C6.
    void DrawDiamond(ImDrawList* a_dl, ImVec2 a_c, float a_r, ImU32 a_col, bool a_filled) {
        const ImVec2 p0(a_c.x, a_c.y - a_r), p1(a_c.x + a_r, a_c.y),
            p2(a_c.x, a_c.y + a_r), p3(a_c.x - a_r, a_c.y);
        if (a_filled) {
            a_dl->AddQuadFilled(p0, p1, p2, p3, a_col);
        } else {
            a_dl->AddQuad(p0, p1, p2, p3, a_col, 1.4f);
        }
    }

    // m24: four runtime skins, an MCM dropdown away (marth's "diabolical
    // idea" — ship ALL directions, pick live). Palettes are the mockup
    // artifact's values verbatim; the nine gem THEME colors stay fixed
    // across skins so gems always read by color. Square corners and flat
    // fills throughout — ImGui's honest range, closer to Skyrim's UI
    // language than its default debug grey.
    struct MenuSkin {
        const char* name;
        ImVec4      winBg, panel, border, text, dim, sel, accent, btn, track, danger;
        bool        sans;   // Quicksilver: sans face + spaced HUD title
        const char* title;
    };
    inline constexpr MenuSkin kSkins[4] = {
        { "Ebony & Brass",
          { 0.04f, 0.04f, 0.06f, 0.95f }, { 0.07f, 0.07f, 0.10f, 0.95f },
          { 0.55f, 0.48f, 0.27f, 0.60f }, { 0.91f, 0.89f, 0.84f, 1.00f },
          { 0.58f, 0.55f, 0.47f, 1.00f }, { 0.34f, 0.29f, 0.16f, 0.85f },
          { 0.78f, 0.70f, 0.45f, 1.00f }, { 0.13f, 0.11f, 0.07f, 0.90f },
          { 1.00f, 1.00f, 1.00f, 0.08f }, { 0.76f, 0.29f, 0.24f, 1.00f },
          false, "GEM SOCKETING" },
        { "Dwemer Parchment",
          { 0.92f, 0.88f, 0.80f, 0.97f }, { 0.95f, 0.92f, 0.85f, 1.00f },
          { 0.54f, 0.45f, 0.25f, 0.85f }, { 0.21f, 0.17f, 0.12f, 1.00f },
          { 0.48f, 0.43f, 0.34f, 1.00f }, { 0.86f, 0.81f, 0.66f, 1.00f },
          { 0.43f, 0.29f, 0.16f, 1.00f }, { 0.89f, 0.84f, 0.72f, 1.00f },
          { 0.00f, 0.00f, 0.00f, 0.10f }, { 0.55f, 0.23f, 0.18f, 1.00f },
          false, "GEM SOCKETING" },
        { "Soul Cairn",
          { 0.07f, 0.06f, 0.13f, 0.95f }, { 0.10f, 0.08f, 0.19f, 0.95f },
          { 0.35f, 0.31f, 0.55f, 0.70f }, { 0.85f, 0.84f, 0.92f, 1.00f },
          { 0.55f, 0.52f, 0.66f, 1.00f }, { 0.16f, 0.14f, 0.31f, 0.90f },
          { 0.53f, 0.85f, 0.92f, 1.00f }, { 0.13f, 0.10f, 0.23f, 0.90f },
          { 1.00f, 1.00f, 1.00f, 0.08f }, { 0.76f, 0.29f, 0.24f, 1.00f },
          false, "GEM SOCKETING" },
        { "Quicksilver",
          { 0.04f, 0.05f, 0.06f, 0.88f }, { 0.07f, 0.08f, 0.10f, 0.92f },
          { 0.22f, 0.25f, 0.29f, 1.00f }, { 0.83f, 0.85f, 0.88f, 1.00f },
          { 0.47f, 0.50f, 0.54f, 1.00f }, { 0.14f, 0.19f, 0.23f, 0.90f },
          { 0.56f, 0.72f, 0.80f, 1.00f }, { 0.09f, 0.11f, 0.13f, 0.90f },
          { 1.00f, 1.00f, 1.00f, 0.07f }, { 0.76f, 0.29f, 0.24f, 1.00f },
          true, "G E M   S O C K E T I N G" },
    };
    ImVec4 Mix(const ImVec4& a, const ImVec4& b, float t) {
        return { a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w };
    }
    int g_appliedSkin = -1;

    void ApplyMenuStyle(const MenuSkin& s) {
        auto& style = ImGui::GetStyle();
        style.WindowRounding = 0.0f;
        style.ChildRounding = 0.0f;
        style.FrameRounding = 0.0f;
        style.ScrollbarRounding = 0.0f;
        style.WindowBorderSize = 1.0f;
        style.ChildBorderSize = 1.0f;
        style.WindowPadding = ImVec2(18.0f, 14.0f);
        style.ItemSpacing = ImVec2(10.0f, 7.0f);
        style.FramePadding = ImVec2(10.0f, 7.0f);
        style.ScrollbarSize = 14.0f;
        style.SelectableTextAlign = ImVec2(0.0f, 0.5f);
        auto* c = style.Colors;
        c[ImGuiCol_WindowBg]         = s.winBg;
        c[ImGuiCol_ChildBg]          = s.panel;
        c[ImGuiCol_PopupBg]          = s.panel;  // tooltips follow the skin
        c[ImGuiCol_Border]           = s.border;
        c[ImGuiCol_Separator]        = s.border;
        c[ImGuiCol_Text]             = s.text;
        c[ImGuiCol_TextDisabled]     = s.dim;
        c[ImGuiCol_Header]           = s.sel;
        c[ImGuiCol_HeaderHovered]    = Mix(s.sel, s.accent, 0.25f);
        c[ImGuiCol_HeaderActive]     = Mix(s.sel, s.accent, 0.40f);
        c[ImGuiCol_Button]           = s.btn;
        c[ImGuiCol_ButtonHovered]    = Mix(s.btn, s.accent, 0.25f);
        c[ImGuiCol_ButtonActive]     = Mix(s.btn, s.accent, 0.40f);
        c[ImGuiCol_ScrollbarBg]      = s.track;
        c[ImGuiCol_ScrollbarGrab]    = ImVec4(s.dim.x, s.dim.y, s.dim.z, 0.60f);
        c[ImGuiCol_TitleBg]          = s.winBg;
        c[ImGuiCol_TitleBgActive]    = s.winBg;
        c[ImGuiCol_NavHighlight]     = s.accent;  // m32f: controller focus ring
    }

    // ── REMEMBERED WINDOW RECT (port of MFO's WinMem) ───────────────────────
    // pos/size live in Data/SKSE/Plugins/MEO_UI.ini as FRACTIONS of the display
    // (resolution independent), game-root-relative like the plugin's own INI/log
    // so MO2's VFS lands it in overwrite. RENDER THREAD ONLY: the draw captures the
    // live rect each frame, the Present thunk saves once the menu has closed. That
    // covers CloseGemMenu() called from main-thread tasks too, since they only flip
    // g_menu.open and never touch this state. Not the co-save, not the MCM store.
    constexpr const char* kUiPath = "Data/SKSE/Plugins/MEO_UI.ini";
    struct WinMem {
        bool  loaded = false;                  // read attempted
        bool  have = false;                    // stored rect valid
        float x = 0, y = 0, w = 0, h = 0;      // fractions to restore
        bool  dirty = false;                   // live rect differs from baseline
        float lx = 0, ly = 0, lw = 0, lh = 0;  // live fractions
    };
    inline WinMem s_winMem;

    bool ParseWinF(const std::string& a_v, float& a_out) {
        float       f = 0;
        const char* b = a_v.data();
        const char* e = b + a_v.size();
        const auto  r = std::from_chars(b, e, f);
        if (r.ec != std::errc() || r.ptr != e || !std::isfinite(f)) return false;
        a_out = f;
        return true;
    }

    void LoadWinMem() {
        s_winMem.loaded = true;
        std::ifstream in(kUiPath);
        if (!in) return;
        float       v[4] = {};
        bool        got[4] = {};
        int         ver = 0;
        std::string line;
        auto        trim = [](std::string t) {
            const auto a = t.find_first_not_of(" \t\r\n\xEF\xBB\xBF");
            if (a == std::string::npos) return std::string();
            return t.substr(a, t.find_last_not_of(" \t\r\n") - a + 1);
        };
        static const char* names[4] = {"winX", "winY", "winW", "winH"};
        while (std::getline(in, line)) {
            const auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string k = trim(line.substr(0, eq)), val = trim(line.substr(eq + 1));
            for (int i = 0; i < 4; ++i)
                if (k == names[i]) got[i] = ParseWinF(val, v[i]);
            if (k == "version") { float f; if (ParseWinF(val, f)) ver = static_cast<int>(f); }
        }
        if (ver != 1 || !(got[0] && got[1] && got[2] && got[3])) return;
        // Out of range -> centred default. x/y may be negative (parked partly off the
        // left/top edge); the restore clamp fixes it.
        if (v[0] < -1.0f || v[0] > 1.0f || v[1] < -1.0f || v[1] > 1.0f ||
            v[2] < 0.05f || v[2] > 1.0f || v[3] < 0.05f || v[3] > 1.0f) return;
        s_winMem.x = v[0]; s_winMem.y = v[1]; s_winMem.w = v[2]; s_winMem.h = v[3];
        s_winMem.have = true;
    }

    void SaveWinMem() {
        // std::to_chars: locale-independent, so from_chars always reads it back.
        std::string buf = "version=1\n";
        const auto  put = [&buf](const char* a_key, float a_v) {
            char       num[32];
            const auto r = std::to_chars(num, num + sizeof(num), a_v, std::chars_format::fixed, 5);
            buf += a_key; buf += '='; buf.append(num, r.ptr); buf += '\n';
        };
        put("winX", s_winMem.lx); put("winY", s_winMem.ly);
        put("winW", s_winMem.lw); put("winH", s_winMem.lh);
        const std::string tmp = std::string(kUiPath) + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) { spdlog::warn("[menu] could not write {}", tmp); return; }
            out << buf;
            out.close();
            if (out.fail()) { spdlog::warn("[menu] short write to {}", tmp); return; }
        }
        std::error_code ec;
        std::filesystem::rename(tmp, kUiPath, ec);  // replaces an existing file
        if (ec) { spdlog::warn("[menu] rename {} failed: {}", tmp, ec.message()); return; }
        s_winMem.x = s_winMem.lx; s_winMem.y = s_winMem.ly;
        s_winMem.w = s_winMem.lw; s_winMem.h = s_winMem.lh;
        s_winMem.have = true;
    }

    // Called every frame from the Present thunk (render thread) while the menu is closed.
    // ONE attempt per close: dirty is cleared first so a failed save is not retried
    // (and re-logged) every frame.
    void FlushGemMenuWindowMemory() {
        if (s_winMem.dirty) { s_winMem.dirty = false; SaveWinMem(); }
    }

    void DrawGemMenu() {
        auto& io = ImGui::GetIO();
        if (g_menu.wantClose.exchange(false)) {
            CloseGemMenu();
            return;
        }
        io.MouseDrawCursor = true;
        // m24: skin from the MCM dropdown; restyle only when it changes.
        const int       skinIdx = std::clamp(g_menuStyle, 0, 3);
        const MenuSkin& skin = kSkins[skinIdx];
        if (g_appliedSkin != skinIdx) {
            ApplyMenuStyle(skin);
            g_appliedSkin = skinIdx;
            spdlog::info("[menu] skin: {}", skin.name);
        }
        ImFont* fBody = skin.sans ? (g_fontSans ? g_fontSans : g_fontBody) : g_fontBody;
        ImFont* fHead = skin.sans ? fBody : (g_fontHead ? g_fontHead : g_fontBody);
        // With a real typeface the font is baked at backbuffer scale; the
        // global scale is only the legacy fallback for a missing font file.
        io.FontGlobalScale = fBody ? 1.0f : std::max(1.0f, io.DisplaySize.y / 1080.0f);
        if (fBody) {
            ImGui::PushFont(fBody);
        }
        // Restore the remembered rect on each open (Appearing, not Always), else centre.
        // Constraints are the same either way; the window still resizes freely after.
        constexpr float kMinW = 640.0f, kMinH = 420.0f;
        if (!s_winMem.loaded) LoadWinMem();
        if (s_winMem.have) {
            // Size from fractions clamped to the constraint range, then the position
            // clamped so the whole window (so the whole header) stays on this display.
            const float w = std::clamp(s_winMem.w * io.DisplaySize.x, kMinW, std::max(kMinW, io.DisplaySize.x));
            const float h = std::clamp(s_winMem.h * io.DisplaySize.y, kMinH, std::max(kMinH, io.DisplaySize.y));
            const float x = std::clamp(s_winMem.x * io.DisplaySize.x, 0.0f, std::max(0.0f, io.DisplaySize.x - w));
            const float y = std::clamp(s_winMem.y * io.DisplaySize.y, 0.0f, std::max(0.0f, io.DisplaySize.y - h));
            ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_Appearing);
            ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Appearing);
        } else {
            ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f),
                                    ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowSize(ImVec2(io.DisplaySize.x * 0.62f, io.DisplaySize.y * 0.68f),
                                     ImGuiCond_Appearing);
        }
        ImGui::SetNextWindowSizeConstraints(ImVec2(kMinW, kMinH),
                                            ImVec2(io.DisplaySize.x, io.DisplaySize.y));
        if (!ImGui::Begin("Gem Socketing", nullptr,
                          ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar |
                              ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
                              ImGuiWindowFlags_NoMove)) {  // moved only via the header drag strip below  // m37e: all nav is manual — no ImGui cursor on tabs/Close/panes
            ImGui::End();
            if (fBody) {
                ImGui::PopFont();
            }
            return;
        }
        // Remember the live rect (fractions of the display). The first frame of an open
        // is the baseline (what we just set), so merely opening never dirties the file.
        if (io.DisplaySize.x > 0.0f && io.DisplaySize.y > 0.0f) {
            const ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
            const float  fx = wp.x / io.DisplaySize.x, fy = wp.y / io.DisplaySize.y;
            const float  fw = ws.x / io.DisplaySize.x, fh = ws.y / io.DisplaySize.y;
            const bool   differs = std::fabs(fx - s_winMem.lx) > 0.0005f || std::fabs(fy - s_winMem.ly) > 0.0005f ||
                                   std::fabs(fw - s_winMem.lw) > 0.0005f || std::fabs(fh - s_winMem.lh) > 0.0005f;
            const bool   matchesSaved = s_winMem.have && std::fabs(fx - s_winMem.x) <= 0.0005f &&
                                        std::fabs(fy - s_winMem.y) <= 0.0005f &&
                                        std::fabs(fw - s_winMem.w) <= 0.0005f &&
                                        std::fabs(fh - s_winMem.h) <= 0.0005f;
            if (ImGui::IsWindowAppearing()) {
                s_winMem.lx = fx; s_winMem.ly = fy; s_winMem.lw = fw; s_winMem.lh = fh;
                s_winMem.dirty = false;
            } else if (differs) {
                s_winMem.lx = fx; s_winMem.ly = fy; s_winMem.lw = fw; s_winMem.lh = fh;
                s_winMem.dirty = !matchesSaved;
            }
        }
        auto* dl = ImGui::GetWindowDrawList();
        const float lineH = ImGui::GetTextLineHeight();
        // m29 (marth: "gains X at gem level IV" must be readable in game):
        // hovering a gem or a filled socket lists the rank ladder's grants,
        // pulled from each rung MGEF's own description — per-list truth.
        auto gemBasics = [&](int a_idx, int a_level) -> std::string {
            const auto& rg = g_gems[a_idx];
            const int   li = std::clamp(a_level, 1, 5) - 1;
            auto*       m = rg.mgefLv[li] ? rg.mgefLv[li] : rg.mgef;
            // m52c: a factor < 1 means the list stores percent as fractions that the game
            // presents x100, so the catalog value is right; a factor > 1 means the list's
            // own description text is in its larger units (e.g. Requiem's "<mag>% quieter").
            const float mag = GemBaseMag(rg.def, li) * g_magnitudeMult *
                              (1.0f + 0.05f * g_attuneRank) * GemPerkMult(rg.def) *
                              (rg.unitFactor > 1.0f ? rg.unitFactor : 1.0f);
            const char* d = m ? m->magicItemDescription.c_str() : nullptr;
            if (d && *d) {
                std::string s(d);
                if (const auto dot = s.find(". "); dot != std::string::npos) {
                    s = s.substr(0, dot + 1);  // the base line only
                }
                const std::string tok = "<mag>";
                if (const auto p = s.find(tok); p != std::string::npos) {
                    s = s.substr(0, p) + std::format("{:.0f}", mag) + s.substr(p + tok.size());
                }
                std::erase(s, '<');
                std::erase(s, '>');
                return s;
            }
            return std::format("{}: {:.0f}", GemName(rg), mag);
        };
        auto rungTooltip = [&](int a_gemIdx, int a_level, const std::string& a_action) {
            if (!ImGui::IsItemHovered() || ImGui::GetDragDropPayload()) {
                return;  // no row tooltip while a gem is being dragged (drag preview shows instead)
            }
            ImGui::BeginTooltip();
            ImGui::TextUnformatted(a_action.c_str());
            if (a_gemIdx >= 0 && a_gemIdx < static_cast<int>(g_gems.size())) {
                ImGui::TextUnformatted(gemBasics(a_gemIdx, a_level).c_str());  // m32c
            }
            if (a_gemIdx >= 0 && a_gemIdx < static_cast<int>(g_gems.size())) {
                for (const auto& [lv, note] : g_gems[a_gemIdx].lvNotes) {
                    const bool active = a_level >= lv;
                    ImGui::TextColored(active ? skin.accent : ImGui::GetStyleColorVec4(
                                                                  ImGuiCol_TextDisabled),
                                       "Level %s: %s%s", meo::kRoman[lv - 1], note.c_str(),
                                       active ? "  (active)" : "");
                }
            }
            ImGui::EndTooltip();
        };
        {  // Title in the skin's display face, flanked by drawn rules.
            const char* title = skin.title;
            if (fHead) {
                ImGui::PushFont(fHead);
            }
            const ImVec2 ts = ImGui::CalcTextSize(title);
            const float  tx = (ImGui::GetWindowSize().x - ts.x) * 0.5f;
            const ImVec2 wp = ImGui::GetWindowPos();
            const float  ry = wp.y + ImGui::GetCursorPosY() + ts.y * 0.58f;
            const ImU32  rule = ImGui::GetColorU32(ImGuiCol_Separator);
            dl->AddLine(ImVec2(wp.x + 26.0f, ry), ImVec2(wp.x + tx - 18.0f, ry), rule);
            dl->AddLine(ImVec2(wp.x + tx + ts.x + 18.0f, ry),
                        ImVec2(wp.x + ImGui::GetWindowSize().x - 26.0f, ry), rule);
            const float hdrY = ImGui::GetCursorPosY();
            ImGui::SetCursorPosX(tx);
            ImGui::PushStyleColor(ImGuiCol_Text, skin.accent);
            ImGui::TextUnformatted(title);
            ImGui::PopStyleColor();
            // Drag handle: an invisible button over the whole header strip (the window
            // itself is NoMove). Nothing else lives in this strip, so no overlap with
            // tabs/buttons. Mouse only: NoNav on the window keeps it out of manual nav.
            ImGui::SetCursorPos(ImVec2(ImGui::GetStyle().WindowPadding.x, hdrY));
            ImGui::InvisibleButton("##hdrdrag", ImVec2(ImGui::GetContentRegionAvail().x, ts.y));
            if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f)) {
                const ImVec2 cur = ImGui::GetWindowPos(), sz = ImGui::GetWindowSize();
                // keep at least a grabbable chunk of the header on screen
                const float nx = std::clamp(cur.x + io.MouseDelta.x, 120.0f - sz.x, io.DisplaySize.x - 120.0f);
                const float ny = std::clamp(cur.y + io.MouseDelta.y, 0.0f, std::max(0.0f, io.DisplaySize.y - 40.0f));
                ImGui::SetWindowPos(ImVec2(nx, ny));
            }
            if (fHead) {
                ImGui::PopFont();
            }
            ImGui::Spacing();
        }
        std::scoped_lock lk(g_menu.lock);
        const bool  busy = g_menu.busy.load();
        const float footer = ImGui::GetFrameHeightWithSpacing() + 6.0f;
        const float half = ImGui::GetContentRegionAvail().x * 0.5f;
        const float rowH = lineH + 10.0f;
        // ── Follower pouch tabs (Stage 1): "You" + one tab per nearby follower.
        // Triggers (LT/RT) cycle tabs; clicking a tab switches too. Tab 0 is the
        // player (the full socketing UI below); follower tabs render a READ-ONLY view
        // (interactive follower socketing is Stage 2). Switching a tab resets the
        // selection so the panes don't carry a stale player-item highlight.
        const int tabCount = 1 + static_cast<int>(g_menu.followerTabs.size());
        auto pickTab = [&](int t) {
            g_menu.activeTab = t;
            g_menu.selItem = 0;
            g_menu.selBase = 0;
            g_menu.selUid = 0;
            g_menu.selSlot = -1;
            g_navZone = 0;      // m37e: confirming a tab drops you into its panes
            g_activePane = 0;
            g_gemSel = 0;
        };
        if (tabCount > 1) {
            if (!busy) {
                // TRIGGERS switch tabs (RT next / LT prev). NOT LB/RB: the pouch
                // shout key is commonly bound to RB, and the menu's close-toggle
                // intercepts the shout key before ImGui sees it — so RB always
                // closes and could never switch (marth, 2026-07-28).
                if (ImGui::IsKeyPressed(ImGuiKey_GamepadR2, false)) {
                    pickTab((g_menu.activeTab + 1) % tabCount);
                } else if (ImGui::IsKeyPressed(ImGuiKey_GamepadL2, false)) {
                    pickTab((g_menu.activeTab + tabCount - 1) % tabCount);
                }
            }
            for (int t = 0; t < tabCount; ++t) {
                if (t > 0) {
                    ImGui::SameLine();
                }
                // m37e: while in the tab row, highlight the PENDING tab (g_tabSel, A
                // confirms); otherwise highlight the active tab.
                const bool        hl = (g_navZone == 1) ? (t == g_tabSel) : (t == g_menu.activeTab);
                const std::string tname =
                    (t == 0) ? (g_menu.playerTabName.empty() ? "You" : g_menu.playerTabName)
                             : g_menu.followerTabs[t - 1].name;
                if (hl) {
                    ImGui::PushStyleColor(ImGuiCol_Button,
                                          ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
                }
                if (ImGui::Button(std::format("{}##tab{}", tname, t).c_str()) && !busy) {
                    pickTab(t);
                }
                if (hl) {
                    ImGui::PopStyleColor();
                }
            }
            ImGui::Separator();
        }
        g_menu.activeTab = std::clamp(g_menu.activeTab, 0, tabCount - 1);
        // Unified tab render (Stage 2): the SAME two-pane socketing UI serves EVERY
        // tab. `activeItems` is the current tab's gear (player or follower);
        // `activeOwner` is the socket target refID (0 = player). The gem pane is the
        // one shared pouch throughout; station feed/destroy is player-only (the
        // `station` flag below is ANDed with the player tab).
        std::vector<MenuItemRow>& activeItems =
            (g_menu.activeTab == 0 || g_menu.followerTabs.empty())
                ? g_menu.items
                : g_menu.followerTabs[std::clamp(g_menu.activeTab - 1, 0,
                                                 static_cast<int>(g_menu.followerTabs.size()) - 1)]
                      .items;
        RE::FormID activeOwner = 0;  // 0 = player; else the active follower's refID
        if (g_menu.activeTab > 0 && !g_menu.followerTabs.empty()) {
            activeOwner = g_menu.followerTabs[std::clamp(g_menu.activeTab - 1, 0,
                              static_cast<int>(g_menu.followerTabs.size()) - 1)]
                              .refID;
            // A truly-gone follower degrades to a SAFE abort inside MenuSocket/
            // MenuUnsocket (their LookupByID owner-resolve fails), never a player
            // misfire — because activeOwner is the follower's refID, not 0 (Fable Issue-3).
        }
        // ── m37e: MANUAL gamepad navigation. ImGui's built-in nav can't reliably cross
        // the scrolled side-by-side panes (two prior fixes stranded on it), so selection
        // is explicit state and we draw the highlight ourselves. Zones: tab row / panes.
        const int  itemsCount = static_cast<int>(activeItems.size());
        const bool navUp    = g_reqUp.exchange(false);
        const bool navDown  = g_reqDown.exchange(false);
        const bool navAct   = g_reqActivate.exchange(false);
        const int  navLR    = g_paneReq.exchange(0);
        const bool navMoved = navUp || navDown || (navLR != 0);
        bool       gemActivate = false;
        // m54: footer zone (2) = the "Vanilla Enchanter" button, only at a taken-over bench
        // on the player tab. Down past the last row enters it; A activates; Up returns.
        const bool footerNav = g_menu.station.load() && g_stationTakeover && g_menu.activeTab == 0;
        if (tabCount <= 1 && g_navZone == 1) { g_navZone = 0; }  // P1: no tab row exists without followers
        if (g_navZone == 2 && !footerNav) { g_navZone = 0; }
        if (!busy) {
            if (g_navZone == 1) {  // TAB ROW: L/R move highlight, A confirms, Down enters panes
                if (navLR < 0)      { g_tabSel = std::max(0, g_tabSel - 1); }
                else if (navLR > 0) { g_tabSel = std::min(tabCount - 1, g_tabSel + 1); }
                if (navAct)         { pickTab(g_tabSel); }  // also drops back into the panes
                else if (navDown)   { g_navZone = 0; }
            } else if (g_navZone == 2) {  // FOOTER: A = vanilla enchanter, Up = back to panes
                if (navUp)       { g_navZone = 0; }
                else if (navAct) { RequestVanillaStation(); }
            } else {               // PANES
                int&      sel = (g_activePane == 0) ? g_menu.selItem : g_gemSel;
                const int cnt = (g_activePane == 0) ? itemsCount : g_gemCount;
                if (navUp) {
                    if (sel > 0) { --sel; }
                    else if (tabCount > 1) { g_navZone = 1; g_tabSel = g_menu.activeTab; }  // off the top -> tabs (only if tabs exist)
                } else if (navDown && sel < cnt - 1) {
                    ++sel;
                } else if (navDown && footerNav) {
                    g_navZone = 2;  // m54: past the last row -> footer button
                }
                if (navLR > 0 && g_activePane == 0) {        // items -> gems (carry row, clamped)
                    g_activePane = 1;
                    g_gemSel = (g_gemCount > 0) ? std::clamp(g_menu.selItem, 0, g_gemCount - 1) : 0;
                } else if (navLR < 0 && g_activePane == 1) { // gems -> items (carry row, clamped)
                    g_activePane = 0;
                    g_menu.selItem = (itemsCount > 0) ? std::clamp(g_gemSel, 0, itemsCount - 1) : 0;
                } else if (navAct && g_activePane == 0) {    // A on an item -> go pick a gem
                    g_activePane = 1;
                    g_gemSel = (g_gemCount > 0) ? std::clamp(g_menu.selItem, 0, g_gemCount - 1) : 0;
                } else if (navAct && g_activePane == 1) {
                    gemActivate = true;                       // the gems render runs the row's action
                }
            }
        }
        g_menu.selItem = (itemsCount > 0) ? std::clamp(g_menu.selItem, 0, itemsCount - 1) : -1;
        if (g_menu.selItem >= 0 && g_menu.selItem < itemsCount) {  // keep socket-target fields synced
            g_menu.selBase = activeItems[g_menu.selItem].base;
            g_menu.selUid  = activeItems[g_menu.selItem].uid;
        }
        const bool itemsActive = (g_navZone == 0 && g_activePane == 0);
        const bool gemsActive  = (g_navZone == 0 && g_activePane == 1);
        // Mouse drag-and-drop target (call right after the row's last item). a_slot -1 =
        // the click flow's default: first empty socket, else replace socket 1. Runs the
        // SAME MenuSocket call the click handler does (owner/tab + worn flag included);
        // MenuSocket already does the swap-with-evict for a filled target slot (m35e).
        // Mouse-only by construction: ImGui drag state never comes from the manual nav.
        // Compatibility mirror of MenuSocket's rules (domain unless a Conduit is present,
        // support only in a dual-socket item with no other support, capacity > 0).
        // a_slot -1 = item-row drop: needs a FREE slot (a full item takes the drop only on
        // its specific socket row, so a drop on the row never silently replaces socket 1).
        auto gemFits = [&](const MenuItemRow& a_item, int a_slot, const GemDragPayload& g) {
            if (a_item.capacity <= 0) { return false; }
            int target = a_slot;
            if (target < 0) {
                for (int s = 0; s < a_item.capacity && s < kMaxSockets; ++s) {
                    if (a_item.slotGem[s].empty()) { target = s; break; }
                }
                if (target < 0) { return false; }
            }
            if (g.isSupport) {
                if (a_item.capacity < 2) { return false; }
                for (int s = 0; s < a_item.capacity && s < kMaxSockets; ++s) {
                    if (s == target || a_item.slotGem[s].empty()) { continue; }
                    const int gi = a_item.slotGemIdx[s];
                    if (gi >= 0 && gi < static_cast<int>(g_gems.size()) &&
                        g_gems[gi].def->isSupport) {
                        return false;
                    }
                }
                return true;
            }
            return g.isArmor == a_item.isArmor || a_item.hasConduit;
        };
        // a_selectIdx >= 0 (item rows): a successful drop also selects that item so the
        // right pane shows the socketed result.
        auto gemDropTarget = [&](const MenuItemRow& a_item, int a_slot, int a_selectIdx) {
            if (busy || !ImGui::BeginDragDropTarget()) {
                return;
            }
            // Peek first: only compatible targets highlight/accept; the rest stay inert.
            const ImGuiPayload* peek =
                ImGui::AcceptDragDropPayload("MEO_GEM", ImGuiDragDropFlags_AcceptPeekOnly);
            if (peek && peek->DataSize == static_cast<int>(sizeof(GemDragPayload))) {
                GemDragPayload g;
                std::memcpy(&g, peek->Data, sizeof(g));
                const bool fits = gemFits(a_item, a_slot, g);
                if (!fits && peek->IsDelivery()) {
                    SKSE::GetTaskInterface()->AddTask(
                        []() { Notify("That gem doesn't fit there."); });
                }
                if (fits) {
                    const ImGuiPayload* pl = ImGui::AcceptDragDropPayload("MEO_GEM");
                    if (pl) {
                        int target = a_slot;
                        if (target < 0) {
                            target = 0;
                            for (int s = 0; s < a_item.capacity && s < kMaxSockets; ++s) {
                                if (a_item.slotGem[s].empty()) { target = s; break; }
                            }
                        }
                        g_destroyArm = 0;
                        if (a_selectIdx >= 0) {
                            g_menu.selItem = a_selectIdx;
                            g_menu.selBase = a_item.base;
                            g_menu.selUid = a_item.uid;
                            g_menu.selSlot = -1;
                            g_navZone = 0;
                            g_activePane = 0;
                        }
                        const MenuItemRow item = a_item;  // copy for the closure
                        QueueMenuTask([item, g, target, activeOwner]() {
                            MenuSocket(item.base, item.uid, g.base, g.uid, target, activeOwner,
                                       item.worn);
                        });
                    }
                }
            }
            ImGui::EndDragDropTarget();
        };
        // Pending gem click bookkeeping (see PendingGemClick). No button down and no
        // release this frame = stale (menu closed mid-press): drop it.
        const bool mouseReleased = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
        if (g_pendingGem.active &&
            (g_pendingGem.tab != g_menu.activeTab ||
             (!mouseReleased && !ImGui::IsMouseDown(ImGuiMouseButton_Left)))) {
            g_pendingGem.active = false;
        }
        // Drag-start distance for gem rows: larger than ImGui's default so hand jitter
        // on a click never becomes a drag. Scales with the UI scale.
        const float dragThreshold = 14.0f * ImGui::GetIO().FontGlobalScale;
        // Left pane: NEVER disabled — selection is pure UI state (identity-
        // tracked across rebuilds since m19e), and eating clicks during the
        // brief busy window read as "the menu misses clicks" in the field.
        ImGui::BeginChild("items", ImVec2(half - 6.0f, -footer),
                          ImGuiChildFlags_Borders, ImGuiWindowFlags_NoNav);  // m37e: manual nav only
        // m24c (marth: long lists "leave the pane"): rows were drawn through
        // the OUTER window's draw list, which ignores the child's clip rect.
        // Each pane draws through its own list so scrolled-out rows clip.
        auto* dlL = ImGui::GetWindowDrawList();
        ImGui::TextDisabled("SOCKETABLE ITEMS");
        ImGui::Separator();
        for (int i = 0; i < static_cast<int>(activeItems.size()); ++i) {
            const auto&  row = activeItems[i];
            const ImVec2 rp = ImGui::GetCursorScreenPos();
            // Selection acts on mouse PRESS (IsItemClicked), not release:
            // raw-delta cursor motion between press and release could leave
            // the row and cancel a release-click — the missed-click report.
            // Gamepad selection is manual (g_menu.selItem), not the Selectable return.
            ImGui::Selectable(std::format("##item{}", i).c_str(),
                              itemsActive && g_menu.selItem == i, 0, ImVec2(0.0f, rowH));
            if (itemsActive && g_menu.selItem == i && navMoved) {
                ImGui::SetScrollHereY(0.5f);  // m37e: keep the manual selection in view
            }
            if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {  // mouse selects
                g_menu.selItem = i;
                g_menu.selBase = row.base;
                g_menu.selUid = row.uid;
                g_menu.selSlot = -1;  // m25: feed target follows the item
                g_destroyArm = 0;
                g_navZone = 0;
                g_activePane = 0;
            }
            gemDropTarget(row, -1, i);  // drag a gem onto an item row = socket it (first free slot) + select it
            // Socket pips: one diamond per slot, filled+tinted when occupied.
            float cx = rp.x + 12.0f;
            for (int s = 0; s < row.capacity && s < kMaxSockets; ++s) {
                const bool has = !row.slotGem[s].empty();
                const ImU32 col = ImGui::GetColorU32(
                    has ? ThemeCol(row.slotTheme[s])
                        : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                DrawDiamond(dlL, ImVec2(cx, rp.y + rowH * 0.5f), 4.5f, col, has);
                cx += 13.0f;
            }
            dlL->AddText(ImVec2(rp.x + 42.0f, rp.y + (rowH - lineH) * 0.5f),
                        ImGui::GetColorU32(ImGuiCol_Text), row.label.c_str());
        }
        if (activeItems.empty()) {
            ImGui::TextDisabled("No socketable items.");
        }
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("gems", ImVec2(0, -footer),
                          ImGuiChildFlags_Borders, ImGuiWindowFlags_NoNav);  // m37e: manual nav only
        auto* dlR = ImGui::GetWindowDrawList();  // m24c: pane-clipped drawing
        const float innerW = ImGui::GetContentRegionAvail().x;
        if (busy) {
            ImGui::BeginDisabled();
        }
        if (g_menu.selItem >= 0 && g_menu.selItem < static_cast<int>(activeItems.size())) {
            const auto sel = activeItems[g_menu.selItem];  // copy: queue may rebuild
            ImGui::TextDisabled("%s%s", sel.label.c_str(),
                                sel.capacity > 1 ? "  — 2 linked sockets" : "");
            ImGui::Separator();
            // m25 station redesign (marth): at a bench the right pane is
            // SELECT-a-gem (top, highlight like the item pane) + the SOUL GEM
            // list (below) — click a soul to burn it into the selected gem.
            // Pouch mode: click a filled socket to remove; pick a loose gem to
            // socket an empty slot OR swap into a full one (m35e).
            const bool station = g_menu.station.load() && g_menu.activeTab == 0;  // feed/destroy: player only
            int gr = 0;  // m37e: running focusable-row index in the gems pane (manual nav)
            for (int s = 0; s < sel.capacity && s < kMaxSockets; ++s) {
                ImGui::PushID(s);
                const ImVec2 rp = ImGui::GetCursorScreenPos();
                if (sel.slotGem[s].empty()) {
                    // InvisibleButton (full width) instead of a zero-width Dummy so the row has
                    // a real rect for the drag-drop target; NoNav windows, so no nav focus.
                    ImGui::InvisibleButton("##emptyslot", ImVec2(innerW, rowH));
                    if (!station) { gemDropTarget(sel, s, -1); }  // drop a gem = socket this slot
                    DrawDiamond(dlR, ImVec2(rp.x + 12.0f, rp.y + rowH * 0.5f), 4.5f,
                                ImGui::GetColorU32(ImGuiCol_TextDisabled), false);
                    dlR->AddText(ImVec2(rp.x + 28.0f, rp.y + (rowH - lineH) * 0.5f),
                                ImGui::GetColorU32(ImGuiCol_TextDisabled),
                                std::format("Socket {} — empty", s + 1).c_str());
                    ImGui::PopID();
                    continue;
                }
                const ImVec4 tcol = ThemeCol(sel.slotTheme[s]);
                const bool   picked = station && g_menu.selSlot == s;
                const bool   rsel = gemsActive && g_gemSel == gr;
                ImGui::Selectable("##slot", picked || rsel, 0, ImVec2(0.0f, rowH));
                if (rsel && navMoved) { ImGui::SetScrollHereY(0.5f); }
                const bool   act = ImGui::IsItemActivated() || (rsel && gemActivate);  // click or gamepad-A
                if (!station) { gemDropTarget(sel, s, -1); }  // drop a gem = swap into this socket
                ++gr;
                rungTooltip(sel.slotGemIdx[s], sel.slotLevel[s],
                            std::string(station ? "Select " : "Remove ") + sel.slotGem[s]);
                DrawDiamond(dlR, ImVec2(rp.x + 12.0f, rp.y + rowH * 0.5f), 5.0f,
                            ImGui::GetColorU32(tcol), true);
                dlR->AddText(ImVec2(rp.x + 28.0f, rp.y + (rowH - lineH) * 0.5f),
                            ImGui::GetColorU32(tcol), sel.slotGem[s].c_str());
                if (sel.slotNeed[s] > 0.0f) {
                    const std::string xps =
                        std::format("{:.0f} / {:.0f}", sel.slotXp[s], sel.slotNeed[s]);
                    dlR->AddText(ImVec2(rp.x + innerW - ImGui::CalcTextSize(xps.c_str()).x - 8.0f,
                                       rp.y + (rowH - lineH) * 0.5f),
                                ImGui::GetColorU32(ImGuiCol_TextDisabled), xps.c_str());
                    const float bx0 = rp.x + 28.0f;
                    const float bx1 = rp.x + innerW - 8.0f;
                    const float by = rp.y + rowH - 3.0f;
                    dlR->AddRectFilled(ImVec2(bx0, by), ImVec2(bx1, by + 2.0f),
                                      ImGui::GetColorU32(ImGuiCol_ScrollbarBg));
                    dlR->AddRectFilled(
                        ImVec2(bx0, by),
                        ImVec2(bx0 + (bx1 - bx0) *
                                         std::clamp(sel.slotXp[s] / sel.slotNeed[s], 0.0f, 1.0f),
                               by + 2.0f),
                        ImGui::GetColorU32(tcol));
                } else {
                    dlR->AddText(ImVec2(rp.x + innerW - ImGui::CalcTextSize("mastered").x - 8.0f,
                                       rp.y + (rowH - lineH) * 0.5f),
                                ImGui::GetColorU32(ImGuiCol_TextDisabled), "mastered");
                }
                if (act) {
                    if (station) {
                        g_menu.selSlot = s;
                        g_destroyArm = 0;
                    } else {
                        const std::uint8_t slot = static_cast<std::uint8_t>(s);
                        g_destroyArm = 0;
                        QueueMenuTask([sel, slot, activeOwner]() {
                            MenuUnsocket(sel.base, sel.uid, slot, activeOwner);
                        });
                    }
                }
                ImGui::PopID();
            }
            if (station) {
                const bool haveTarget = g_menu.selSlot >= 0 && g_menu.selSlot < sel.capacity &&
                                        !sel.slotGem[g_menu.selSlot].empty();
                if (haveTarget) {
                    const std::uint8_t slot = static_cast<std::uint8_t>(g_menu.selSlot);
                    ImGui::Indent(28.0f);
                    // m37e: Unsocket + Destroy are gamepad-navigable rows too (own gr index,
                    // highlighted via ButtonActive, activated by A OR click).
                    const bool uSel = gemsActive && g_gemSel == gr;
                    if (uSel) { ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive)); }
                    const bool uClick = ImGui::SmallButton("Unsocket");
                    if (uSel) { ImGui::PopStyleColor(); if (navMoved) { ImGui::SetScrollHereY(0.5f); } }
                    ++gr;
                    if (uClick || (uSel && gemActivate)) {
                        g_destroyArm = 0;
                        g_menu.selSlot = -1;
                        QueueMenuTask([sel, slot, activeOwner]() {
                            MenuUnsocket(sel.base, sel.uid, slot, activeOwner);
                        });
                    }
                    ImGui::SameLine();
                    // Destroy stays the menu's one irreversible act — 2-click.
                    const InstKey key = MakeKey(sel.base, sel.uid, slot);
                    const bool    armed = g_destroyArm.load() == key;
                    const bool    dSel = gemsActive && g_gemSel == gr;
                    if (armed) { ImGui::PushStyleColor(ImGuiCol_Text, skin.danger); }
                    if (dSel)  { ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive)); }
                    const bool dClick = ImGui::SmallButton(armed ? "Confirm destroy" : "Destroy");
                    if (dSel)  { ImGui::PopStyleColor(); if (navMoved) { ImGui::SetScrollHereY(0.5f); } }
                    if (armed) { ImGui::PopStyleColor(); }
                    ++gr;
                    if (dClick || (dSel && gemActivate)) {
                        if (armed) {
                            g_destroyArm = 0;
                            g_menu.selSlot = -1;
                            QueueMenuTask([sel, slot]() { DestroyGem(sel.base, sel.uid, slot); });
                        } else {
                            g_destroyArm = key;
                        }
                    }
                    ImGui::Unindent(28.0f);
                }
                ImGui::Separator();
                ImGui::TextDisabled("SOUL GEMS");
                if (!haveTarget) {
                    ImGui::TextDisabled("Select a socketed gem above to feed.");
                }
                int shownSouls = 0;
                for (int i = 0; i < static_cast<int>(g_menu.souls.size()); ++i) {
                    const auto soul = g_menu.souls[i];  // copy for the closure
                    ++shownSouls;
                    const ImVec2 rp = ImGui::GetCursorScreenPos();
                    ImGui::PushID(2000 + i);
                    const bool rsel = gemsActive && g_gemSel == gr;
                    ImGui::Selectable("##soul", rsel, 0, ImVec2(0.0f, rowH));
                    if (rsel && navMoved) { ImGui::SetScrollHereY(0.5f); }
                    const bool act = ImGui::IsItemActivated() || (rsel && gemActivate);
                    ++gr;
                    ImGui::PopID();
                    // Bigger soul = bigger diamond; dimmed until a target gem
                    // is selected above.
                    const ImVec4 sc = skin.accent;
                    DrawDiamond(dlR, ImVec2(rp.x + 12.0f, rp.y + rowH * 0.5f),
                                3.0f + 0.7f * static_cast<float>(soul.soul),
                                ImGui::GetColorU32(ImVec4(sc.x, sc.y, sc.z,
                                                          haveTarget ? 1.0f : 0.45f)),
                                true);
                    dlR->AddText(ImVec2(rp.x + 28.0f, rp.y + (rowH - lineH) * 0.5f),
                                ImGui::GetColorU32(haveTarget ? ImGuiCol_Text
                                                              : ImGuiCol_TextDisabled),
                                soul.label.c_str());
                    const std::string gain = std::format(
                        "+{:.0f} gem xp", kSoulFeedXP[soul.soul - 1] *
                                              (g_hasSoulFeeder ? 2.0f : 1.0f));
                    dlR->AddText(ImVec2(rp.x + innerW - ImGui::CalcTextSize(gain.c_str()).x - 8.0f,
                                       rp.y + (rowH - lineH) * 0.5f),
                                ImGui::GetColorU32(ImGuiCol_TextDisabled), gain.c_str());
                    if (act && haveTarget) {
                        const std::uint8_t slot = static_cast<std::uint8_t>(g_menu.selSlot);
                        const int          tier = soul.soul;
                        QueueMenuTask([sel, slot, tier]() {
                            FeedSoulToGem(sel.base, sel.uid, slot, tier);
                        });
                    }
                }
                if (shownSouls == 0) {
                    ImGui::TextDisabled("No filled soul gems in your inventory.");
                }
            } else {
            ImGui::Separator();
            // m35e (marth): the loose-gem list is ALWAYS shown, even with every
            // socket filled — picking a gem SWAPS it in (remove + apply in one
            // click, the old gem returns to the pouch). Target slot = first
            // empty one; if all are full it's a swap into socket 1 (capacity 1
            // is unambiguous; on a 2-socket item, remove the socket you want
            // gone first to target it precisely).
            int  target = -1;
            for (int s = 0; s < sel.capacity && s < kMaxSockets; ++s) {
                if (sel.slotGem[s].empty()) { target = s; break; }
            }
            const bool swapping = target < 0;
            if (swapping) {
                target = 0;  // all filled → replace socket 1 by default
                if (sel.capacity > 1) {
                    ImGui::TextDisabled("SWAP — replaces socket 1 (remove a socket above to target it)");
                } else {
                    ImGui::TextDisabled("SWAP — pick a gem to replace the current one");
                }
            } else {
                ImGui::TextDisabled(sel.isArmor ? "ARMOR GEMS" : "WEAPON GEMS");
            }
            int shown = 0;
            for (int i = 0; i < static_cast<int>(g_menu.gems.size()); ++i) {
                const auto gem = g_menu.gems[i];  // copy for the closure
                // m36: support gems are ALWAYS listed (they're valid for some
                // item; you should always see them in the pouch) — MenuSocket
                // enforces dual-only. Normal gems stay domain-locked unless a
                // Conduit in the item adapts them.
                if (!gem.isSupport && gem.isArmor != sel.isArmor && !sel.hasConduit) {
                    continue;
                }
                ++shown;
                const ImVec2 rp = ImGui::GetCursorScreenPos();
                ImGui::PushID(1000 + i);
                const bool rsel = gemsActive && g_gemSel == gr;
                // Mouse click = pending-press model: the press only records the click and the
                // release ANYWHERE runs it (a raw-delta cursor can leave the row between press
                // and release; acting on the Selectable's release return missed those clicks).
                // A press that becomes a drag clears the pending click. Gamepad-A is the
                // separate manual gemActivate edge.
                ImGui::Selectable("##gem", rsel, 0, ImVec2(0.0f, rowH));
                if (rsel && navMoved) { ImGui::SetScrollHereY(0.5f); }
                if (!busy && ImGui::IsItemActivated()) {
                    g_pendingGem = { true, gem.base, gem.uid, g_menu.activeTab, sel.base, sel.uid };
                }
                bool act = rsel && gemActivate;
                if (g_pendingGem.active && mouseReleased && g_pendingGem.gemBase == gem.base &&
                    g_pendingGem.gemUid == gem.uid && g_pendingGem.itemBase == sel.base &&
                    g_pendingGem.itemUid == sel.uid) {
                    act = true;
                    g_pendingGem.active = false;
                }
                // Drag source: only once the press began on THIS row and the cursor moved
                // past the larger threshold; once live it stays live (the payload latch).
                const ImGuiPayload* livePl = ImGui::GetDragDropPayload();
                const bool dragLive = livePl && livePl->IsDataType("MEO_GEM");
                if (!busy && ImGui::IsItemActive() &&
                    (dragLive || ImGui::IsMouseDragging(ImGuiMouseButton_Left, dragThreshold)) &&
                    ImGui::BeginDragDropSource()) {
                    const GemDragPayload dp{ gem.base, gem.uid, gem.isArmor, gem.isSupport };
                    ImGui::SetDragDropPayload("MEO_GEM", &dp, sizeof(dp));
                    ImGui::TextUnformatted(gem.label.c_str());
                    ImGui::TextDisabled("Level %s", meo::kRoman[std::clamp(gem.level, 1, 5) - 1]);
                    ImGui::EndDragDropSource();
                    g_pendingGem.active = false;  // it became a drag
                }
                ++gr;
                rungTooltip(gem.gemIdx, gem.level,
                            std::format("{} {}", swapping ? "Swap in" : "Socket", gem.label));
                ImGui::PopID();
                const ImVec4 tcol = ThemeCol(gem.theme);
                // Plain gems get a slightly dimmed swatch; instances with
                // banked XP glow full and show their progress numbers.
                DrawDiamond(dlR, ImVec2(rp.x + 12.0f, rp.y + rowH * 0.5f), 4.5f,
                            ImGui::GetColorU32(ImVec4(tcol.x, tcol.y, tcol.z,
                                                      gem.uid ? 1.0f : 0.72f)),
                            true);
                dlR->AddText(ImVec2(rp.x + 28.0f, rp.y + (rowH - lineH) * 0.5f),
                            ImGui::GetColorU32(ImGuiCol_Text), gem.label.c_str());
                if (gem.xp >= 0.0f && gem.need > 0.0f) {
                    const std::string xps = std::format("{:.0f} / {:.0f}", gem.xp, gem.need);
                    dlR->AddText(
                        ImVec2(rp.x + innerW - ImGui::CalcTextSize(xps.c_str()).x - 8.0f,
                               rp.y + (rowH - lineH) * 0.5f),
                        ImGui::GetColorU32(ImGuiCol_TextDisabled), xps.c_str());
                }
                if (act) {
                    g_destroyArm = 0;
                    QueueMenuTask([sel, gem, target, activeOwner]() {
                        MenuSocket(sel.base, sel.uid, gem.base, gem.uid, target, activeOwner,
                                   sel.worn);  // spare (unworn) row must not mint the worn copy
                    });
                }
            }
            if (shown == 0) {
                ImGui::TextDisabled(sel.isArmor ? "No loose armor gems." : "No loose weapon gems.");
            }
            }
            g_gemCount = gr;  // m37e: focusable rows this frame (slots + souls/loose gems)
            g_gemSel = (gr > 0) ? std::clamp(g_gemSel, 0, gr - 1) : 0;
        } else {
            ImGui::TextDisabled("Select an item.");
            g_gemCount = 0;
        }
        if (busy) {
            ImGui::EndDisabled();
        }
        ImGui::EndChild();
        if (mouseReleased) { g_pendingGem.active = false; }  // fired above or cancelled
        if (busy) {
            ImGui::TextDisabled("Working...");
        } else if (g_menu.station.load() && g_menu.activeTab == 0) {
            ImGui::TextDisabled(g_stationTakeover
                                    ? "Click an item, then a gem. Filled sockets: click to remove; feed souls or "
                                      "destroy here. Pad: Down past the last row for the vanilla enchanter."
                                    : "Click an item, then a gem. Filled sockets: click to remove; feed souls or destroy here.");
        } else {
            ImGui::TextDisabled("Click an item, then a gem to socket it. Pad: stick/d-pad move, "
                                "A select, B close. Esc or the pouch key closes.");
        }
        // m54: at a taken-over bench, offer the engine's own enchanting menu for this
        // visit (quest mods that watch vanilla enchant/disenchant, e.g. Winterhold QE).
        const bool vanillaBtn = g_menu.station.load() && g_stationTakeover && g_menu.activeTab == 0;
        ImGui::SameLine(ImGui::GetContentRegionAvail().x - (vanillaBtn ? 230.0f : 70.0f));
        if (vanillaBtn) {
            const bool padHl = (g_navZone == 2);  // manual-nav highlight (menu is NoNav)
            if (padHl) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
            }
            if (ImGui::Button("Vanilla Enchanter") && !busy) {
                RequestVanillaStation();
            }
            if (padHl) {
                ImGui::PopStyleColor();
            }
            ImGui::SameLine();
        }
        if (ImGui::Button("Close") && !busy) {
            CloseGemMenu();
        }
        ImGui::End();
        if (fBody) {
            ImGui::PopFont();
        }
    }

    struct WndProcHook {
        static LRESULT thunk(HWND a_hwnd, UINT a_msg, WPARAM a_w, LPARAM a_l) {
            if (a_msg == WM_KILLFOCUS && g_d3dReady.load()) {
                std::scoped_lock lk(g_imguiIoMx);  // xp/hooks-S2: serialize vs input/render threads
                ImGui::GetIO().ClearInputKeys();
            }
            return func(a_hwnd, a_msg, a_w, a_l);  // engine wndproc: never under our lock
        }
        static inline WNDPROC func = nullptr;
    };

    struct D3DInitHook {
        static void thunk() {
            func();
            auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
            if (!renderer) {
                spdlog::error("[menu] renderer singleton missing — menu disabled");
                return;
            }
            // The fork's renderer hands out REX::W32 wrappers; they are the same COM
            // interfaces, so cast to the real D3D/DXGI types ImGui expects (as MFO does).
            auto* swapChain = reinterpret_cast<IDXGISwapChain*>(renderer->data.renderWindows[0].swapChain);
            if (!swapChain) {
                spdlog::error("[menu] swapchain missing — menu disabled");
                return;
            }
            DXGI_SWAP_CHAIN_DESC sd{};
            if (swapChain->GetDesc(&sd) < 0) {
                spdlog::error("[menu] IDXGISwapChain::GetDesc failed — menu disabled");
                return;
            }
            g_device = reinterpret_cast<ID3D11Device*>(renderer->data.forwarder);
            g_context = reinterpret_cast<ID3D11DeviceContext*>(renderer->data.context);
            ImGui::CreateContext();
            auto& io = ImGui::GetIO();
            io.IniFilename = nullptr;  // never write imgui.ini into the game dir
            io.ConfigWindowsResizeFromEdges = true;  // explicit so an ImGui bump can't flip it; drag is the header strip (NoMove)
            io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
            io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
            // m23c: bake real typefaces at backbuffer scale (FontGlobalScale
            // on the default bitmap font was blurry at any resolution above
            // 1080p). Both files optional; the draw falls back per-font.
            {
                const float uiScale =
                    std::max(1.0f, static_cast<float>(sd.BufferDesc.Height) / 1080.0f);
                constexpr const char* kBodyTTF = "Data/SKSE/Plugins/MEO/fonts/body.ttf";
                constexpr const char* kHeadTTF = "Data/SKSE/Plugins/MEO/fonts/head.ttf";
                // CJK fallback (Noto Sans JP, OFL). Optional. The game hands us
                // names as UTF-8, and none of the three faces carries CJK glyphs,
                // so on a Japanese install every name drew as the missing-glyph
                // box. Merged into each face RIGHT AFTER that face is added
                // (MergeMode targets Fonts.back()), with SizePixels 0 so it bakes
                // at the host face's size. Latin still resolves in the host first.
                constexpr const char* kCjkOTF = "Data/SKSE/Plugins/MEO/fonts/cjk.otf";
                const bool haveCjk = std::ifstream(kCjkOTF).good();
                int cjkMerged = 0;
                const auto mergeCjk = [&](ImFont* a_host) {
                    if (!a_host || !haveCjk) {
                        return;
                    }
                    ImFontConfig cfg;
                    cfg.MergeMode = true;
                    if (io.Fonts->AddFontFromFileTTF(kCjkOTF, 0.0f, &cfg)) {
                        ++cjkMerged;
                    }
                };
                if (std::ifstream(kBodyTTF).good()) {
                    g_fontBody =
                        io.Fonts->AddFontFromFileTTF(kBodyTTF, std::floor(19.0f * uiScale));
                    mergeCjk(g_fontBody);
                }
                if (std::ifstream(kHeadTTF).good()) {
                    g_fontHead =
                        io.Fonts->AddFontFromFileTTF(kHeadTTF, std::floor(27.0f * uiScale));
                    mergeCjk(g_fontHead);
                }
                constexpr const char* kSansTTF = "Data/SKSE/Plugins/MEO/fonts/sans.ttf";
                if (std::ifstream(kSansTTF).good()) {
                    g_fontSans =
                        io.Fonts->AddFontFromFileTTF(kSansTTF, std::floor(16.5f * uiScale));
                    mergeCjk(g_fontSans);
                }
                if (!g_fontHead) {
                    g_fontHead = g_fontBody;  // head falls back to body, not to default
                }
                spdlog::info("[menu] fonts: body={} head={} sans={} (scale {:.2f})",
                             g_fontBody ? "ok" : "default", g_fontHead ? "ok" : "default",
                             g_fontSans ? "ok" : "default", uiScale);
                if (haveCjk) {
                    spdlog::info("[menu] cjk fallback font: loaded, merged into {} face(s) ({})",
                                 cjkMerged, kCjkOTF);
                } else {
                    spdlog::info("[menu] cjk fallback font: absent ({}) -- Japanese names will "
                                 "draw as boxes", kCjkOTF);
                }
            }
            if (!ImGui_ImplWin32_Init(sd.OutputWindow) || !ImGui_ImplDX11_Init(g_device, g_context)) {
                spdlog::error("[menu] ImGui backend init failed — menu disabled");
                return;
            }
            WndProcHook::func = reinterpret_cast<WNDPROC>(SetWindowLongPtrA(
                sd.OutputWindow, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(WndProcHook::thunk)));
            g_appliedSkin = std::clamp(g_menuStyle, 0, 3);
            ApplyMenuStyle(kSkins[g_appliedSkin]);
            g_bbW = static_cast<float>(sd.BufferDesc.Width);
            g_bbH = static_cast<float>(sd.BufferDesc.Height);
            g_d3dReady.store(true);
            spdlog::info("[menu] ImGui initialized ({}x{})", sd.BufferDesc.Width, sd.BufferDesc.Height);
        }
        static inline REL::Relocation<decltype(thunk)> func;
        static constexpr auto                          id = REL::RelocationID(75595, 77226);
        static constexpr auto                          offset = REL::VariantOffset(0x9, 0x275, 0x0);
    };

    struct DXGIPresentHook {
        static void thunk(std::uint32_t a_p1) {
            func(a_p1);
            TickEnchHumMute();  // [snd] single-writer: apply/restore the windowed enchant-hum mute
            if (!g_d3dReady.load()) {
                return;
            }
            if (!g_menu.open.load()) {
                FlushGemMenuWindowMemory();  // render thread; saves the remembered rect once per close
                return;
            }
            // xp/hooks-S2: NewFrame drains the IO event queue — hold the IO lock
            // across the whole frame so a concurrent Add*Event/ClearInputKeys on
            // the input/window thread can't race the drain.
            std::scoped_lock lk(g_imguiIoMx);
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            if (g_bbW > 0.0f) {
                ImGui::GetIO().DisplaySize = ImVec2(g_bbW, g_bbH);
            }
            // m23c: push the cursor position on open — ImGui only ever
            // learned it from move events, so the first click of a session
            // (or any click before the mouse moved) landed at an invalid
            // position and silently missed.
            if (g_cursorInit.exchange(false)) {
                if (g_cursorX < 0.0f && g_bbW > 0.0f) {
                    g_cursorX = g_bbW * 0.5f;
                    g_cursorY = g_bbH * 0.5f;
                }
                ImGui::GetIO().AddMousePosEvent(g_cursorX, g_cursorY);
            } else if (g_cursorX >= 0.0f) {
                // ONE cursor position source. ImGui_ImplWin32_NewFrame (above) has
                // already queued the OS cursor (its GetCursorPos fallback runs every
                // frame: the WndProc hook never feeds the backend a WM_MOUSEMOVE)
                // behind the raw-delta position the input sink queued, so the drawn
                // cursor and the click point flipped between two positions (double
                // cursor + misclicks). Re-assert the raw-delta position LAST.
                ImGui::GetIO().AddMousePosEvent(g_cursorX, g_cursorY);
            }
            ImGui::NewFrame();
            DrawGemMenu();
            ImGui::EndFrame();
            ImGui::Render();
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        }
        static inline REL::Relocation<decltype(thunk)> func;
        static constexpr auto                          id = REL::RelocationID(75461, 77246);
        static constexpr auto                          offset = REL::Offset(0x9);
    };

    ImGuiKey DIKToImGuiKey(std::uint32_t a_dik) {
        switch (a_dik) {
        case 0xC8: return ImGuiKey_UpArrow;
        case 0xD0: return ImGuiKey_DownArrow;
        case 0xCB: return ImGuiKey_LeftArrow;
        case 0xCD: return ImGuiKey_RightArrow;
        case 0x1C: return ImGuiKey_Enter;
        case 0x12: return ImGuiKey_Enter;  // E = Skyrim activate
        default:   return ImGuiKey_None;
        }
    }

    ImGuiKey GamepadToImGuiKey(std::uint32_t a_key) {
        using K = RE::BSWin32GamepadDevice::Key;
        switch (static_cast<K>(a_key)) {
        case K::kUp:    return ImGuiKey_GamepadDpadUp;
        case K::kDown:  return ImGuiKey_GamepadDpadDown;
        case K::kLeft:  return ImGuiKey_GamepadDpadLeft;
        case K::kRight: return ImGuiKey_GamepadDpadRight;
        case K::kA:     return ImGuiKey_GamepadFaceDown;
        case K::kX:     return ImGuiKey_GamepadFaceLeft;
        case K::kY:     return ImGuiKey_GamepadFaceUp;
        case K::kLeftShoulder:  return ImGuiKey_GamepadL1;
        case K::kRightShoulder: return ImGuiKey_GamepadR1;
        case K::kLeftTrigger:   return ImGuiKey_GamepadL2;  // tab switch (RB is the shout/close key)
        case K::kRightTrigger:  return ImGuiKey_GamepadR2;
        default:        return ImGuiKey_None;
        }
    }

    // The key currently bound to Shout/Power for a device — casting the pouch
    // power opened the menu, so the same key closes it (m18b toggle UX).
    std::uint32_t ShoutKey(RE::INPUT_DEVICE a_device) {
        auto* cm = RE::ControlMap::GetSingleton();
        auto* ue = RE::UserEvents::GetSingleton();
        if (!cm || !ue) {
            return 0xFFFFFFFFu;
        }
        const auto key = cm->GetMappedKey(ue->shout, a_device);
        return key == 0xFF ? 0xFFFFFFFFu : key;  // kInvalid guard
    }

    // Input dispatch thunk: while the menu is open, feed ImGui and swallow
    // everything so the game world stays deaf to it.
    struct InputDispatchHook {
        static void thunk(RE::BSTEventSource<RE::InputEvent*>* a_source, RE::InputEvent** a_events) {
            if (!a_events || !g_menu.open.load() || !g_d3dReady.load()) {
                func(a_source, a_events);
                return;
            }
            auto& io = ImGui::GetIO();
            std::unique_lock ioLk(g_imguiIoMx);  // xp/hooks-S2: serialize Add*Event vs the render-thread drain
            if (g_cursorX < 0.0f) {
                g_cursorX = io.DisplaySize.x * 0.5f;
                g_cursorY = io.DisplaySize.y * 0.5f;
            }
            for (auto* e = *a_events; e; e = e->next) {
                if (e->eventType == RE::INPUT_EVENT_TYPE::kMouseMove) {
                    auto* m = static_cast<RE::MouseMoveEvent*>(e);
                    g_cursorX = std::clamp(g_cursorX + static_cast<float>(m->mouseInputX), 0.0f,
                                           io.DisplaySize.x);
                    g_cursorY = std::clamp(g_cursorY + static_cast<float>(m->mouseInputY), 0.0f,
                                           io.DisplaySize.y);
                    io.AddMousePosEvent(g_cursorX, g_cursorY);
                } else if (e->eventType == RE::INPUT_EVENT_TYPE::kButton) {
                    auto* b = static_cast<RE::ButtonEvent*>(e);
                    if (!b->IsDown() && !b->IsUp()) {
                        continue;
                    }
                    const bool          down = b->IsDown();
                    const std::uint32_t code = b->GetIDCode();
                    switch (b->device.get()) {
                    case RE::INPUT_DEVICE::kMouse:
                        if (code <= 4) {
                            io.AddMouseButtonEvent(static_cast<int>(code), down);
                        } else if (code == 8 && down) {  // wheel up
                            io.AddMouseWheelEvent(0.0f, 1.0f);
                        } else if (code == 9 && down) {  // wheel down
                            io.AddMouseWheelEvent(0.0f, -1.0f);
                        }
                        break;
                    case RE::INPUT_DEVICE::kKeyboard:
                        if ((code == 0x01 || code == 0x0F) && down) {  // Esc / Tab
                            g_menu.wantClose = true;
                        } else if (code == ShoutKey(RE::INPUT_DEVICE::kKeyboard)) {
                            // m23c: close on RELEASE, both edges swallowed.
                            // Closing on the press leaked the release to the
                            // game once the menu shut, and that release cast
                            // the pouch power again — the close-then-instant-
                            // reopen marth hit. Requiring a press seen while
                            // OPEN also keeps the release of the press that
                            // opened the menu from closing it on arrival.
                            if (down) {
                                g_shoutDownSeen = true;
                            } else if (g_shoutDownSeen.exchange(false)) {
                                g_menu.wantClose = true;
                            }
                        } else if (auto key = DIKToImGuiKey(code); key != ImGuiKey_None) {
                            io.AddKeyEvent(key, down);
                        }
                        break;
                    case RE::INPUT_DEVICE::kGamepad:
                        if (static_cast<RE::BSWin32GamepadDevice::Key>(code) ==
                                RE::BSWin32GamepadDevice::Key::kB &&
                            down) {
                            g_menu.wantClose = true;
                        } else if (code == ShoutKey(RE::INPUT_DEVICE::kGamepad)) {
                            if (down) {  // same release-toggle as keyboard
                                g_shoutDownSeen = true;
                            } else if (g_shoutDownSeen.exchange(false)) {
                                g_menu.wantClose = true;
                            }
                        } else if (auto gk = static_cast<RE::BSWin32GamepadDevice::Key>(code);
                                   gk == RE::BSWin32GamepadDevice::Key::kLeft ||
                                   gk == RE::BSWin32GamepadDevice::Key::kRight ||
                                   gk == RE::BSWin32GamepadDevice::Key::kUp ||
                                   gk == RE::BSWin32GamepadDevice::Key::kDown ||
                                   gk == RE::BSWin32GamepadDevice::Key::kA) {
                            // m37e: d-pad + A drive the menu's MANUAL nav (swallowed from
                            // ImGui). Down-edge only. Shoulders/triggers/X/Y still go to ImGui.
                            if (down) {
                                using GK = RE::BSWin32GamepadDevice::Key;
                                if (gk == GK::kLeft)       { g_paneReq = -1; }
                                else if (gk == GK::kRight) { g_paneReq = 1; }
                                else if (gk == GK::kUp)    { g_reqUp = true; }
                                else if (gk == GK::kDown)  { g_reqDown = true; }
                                else                       { g_reqActivate = true; }  // kA
                            }
                        } else if (auto key = GamepadToImGuiKey(code); key != ImGuiKey_None) {
                            io.AddKeyEvent(key, down);
                        }
                        break;
                    default:
                        break;
                    }
                }
                else if (e->eventType == RE::INPUT_EVENT_TYPE::kThumbstick) {
                    // m32f: the left stick navigates like the d-pad. Edge-
                    // triggered at ±0.5 with release at the same threshold —
                    // ImGui's nav repeat takes over while a direction is held.
                    auto* th = static_cast<RE::ThumbstickEvent*>(e);
                    if (th->IsLeft()) {
                        // m37e: the left stick drives the SAME manual menu nav as the
                        // d-pad — edge-triggered on the crossing only, never fed to ImGui.
                        auto stickEdge = [&](int a_i, bool a_on) -> bool {
                            if (g_stickNav[a_i] != a_on) {
                                g_stickNav[a_i] = a_on;
                                return a_on;  // fire only on the ON edge
                            }
                            return false;
                        };
                        if (stickEdge(0, th->yValue > 0.5f))  { g_reqUp = true; }
                        if (stickEdge(1, th->yValue < -0.5f)) { g_reqDown = true; }
                        if (stickEdge(2, th->xValue < -0.5f)) { g_paneReq = -1; }
                        if (stickEdge(3, th->xValue > 0.5f))  { g_paneReq = 1; }
                    }
                }
                // char events: swallowed silently
            }
            ioLk.unlock();        // release before the engine passthrough (never hold across func)
            *a_events = nullptr;  // the game sees no input while the menu is open
            func(a_source, a_events);
        }
        static inline REL::Relocation<decltype(thunk)> func;
        static constexpr auto                          id = REL::RelocationID(67315, 68617);
        static constexpr auto                          offset = REL::Offset(0x7B);
    };

    template <class T>
    void write_thunk_call() {
        auto&                                 trampoline = SKSE::GetTrampoline();
        const REL::Relocation<std::uintptr_t> hook{ T::id, T::offset };
        T::func = trampoline.write_call<5>(hook.address(), T::thunk);
    }

    void Install() {
        SKSE::AllocTrampoline(256);  // menuhook: D3DInit + DXGIPresent + InputDispatch (3 call-hooks)
        write_thunk_call<D3DInitHook>();
        write_thunk_call<DXGIPresentHook>();
        write_thunk_call<InputDispatchHook>();
        spdlog::info("[menu] render + input hooks installed");
    }

}  // namespace menuhook

void OpenGemMenu(bool a_station) {
    if (!menuhook::g_d3dReady.load()) {
        spdlog::error("[menu] open requested but ImGui never initialized");
        Notify("The Gem Pouch menu is unavailable — see MEO.log.");
        return;
    }
    if (g_menu.open.load()) {
        return;
    }
    ReadConfig();  // m24c: MCM Helper flushes iMenuStyle on ITS close — read
                   // fresh at every open so the skin dropdown takes effect now
    // xp/hooks (marth, 2026-07-28 "the perk was supposed to add a socket and did
    // not"): RefreshPerks only fired on JournalMenu close, so a socket-granting
    // perk (Twinned/Master Jeweler) taken through a perk-overhaul's own UI, a skill
    // book, or with this menu already open left g_hasTwinned/g_hasJeweler false —
    // SocketCapacity kept returning 1 until a reload re-ran RefreshPerks. Refresh
    // here so capacity reflects current perks the instant the player goes to socket.
    RefreshPerks();
    EnsurePouchRef();     // m27: gems present in the pouch before the snapshot
    RouteGemsToPouch();
    // xp/hooks (marth, 2026-07-28 "picked-up sword doesn't show in the pouch until
    // another save/load"): an in-session pickup can leave a socketed item record-less
    // (its uid rewritten) before the next load's post-load sweep repairs it, so the
    // snapshot below wouldn't list it. Reclaim the stranded record now, at open, so a
    // just-picked-up item appears immediately.
    // m37f (marth 2026-08-06 "picked-up Paralyze bow / leather bracers aren't in the
    // pouch until a reload"): the adopt-only reclaim below can't handle freshly picked-up
    // ENCHANTED LOOT whose base keeps formEnchanting — only the load-time ConvertInventory
    // sweep converts those. Run that same sweep here so pickup parity with load holds
    // (idempotent: already-converted items are skipped).
    if (auto* pc = RE::PlayerCharacter::GetSingleton()) {
        // CRITICAL (Fable): g_postLoadSweep enables ConvertInventory's LOSSLESS
        // adopt/transplant (INVARIANT 8f). WITHOUT it, a mid-session-stranded MEO gem
        // (uid rekeyed / node died) is re-stamped L1/xp0 = banked-XP loss. Same bracket
        // the kPostLoadGame sweep uses. (NB: ConvertInventory also runs
        // StripUncoveredInventory + a 4s enchant-hum mute window per open — both benign.)
        // m53c: give any UNWORN uid-less MEO item a DURABLE uid (drop/pickup) BEFORE
        // the in-place reclaim below — otherwise ConvertInventory would mint a transient
        // in-place uid that dies on the next save (the vendor "Fire I" bug). Runs first
        // so the durable heal wins; after it, the item has a uid and the sweep skips it.
        HealUidlessMeoItems(pc);
        g_postLoadSweep = true;
        ConvertInventory(pc);
        g_postLoadSweep = false;
    }
    ReclaimStrandedForMenu();  // redundant after the lossless sweep above, but idempotent
    if (g_needSeedDiscoveries) { SeedDiscoveries(); g_needSeedDiscoveries = false; }
    CheckGemDiscoveries();  // m37: study newly-acquired gem families
    g_menu.selBase = 0;  // fresh open: no remembered selection
    g_menu.selUid = 0;
    g_menu.selItem = 0;
    g_menu.selSlot = -1;
    g_menu.activeTab = 0;  // fresh open lands on the player tab (Fable Stage-1 Issue-3)
    BuildMenuSnapshot();
    g_menu.wantClose = false;
    g_menu.station = a_station;
    menuhook::g_shoutDownSeen = false;  // m23c: opening press's release must not close
    for (bool& s : menuhook::g_stickNav) {
        s = false;  // m32f: no stuck stick directions from last open
    }
    menuhook::g_cursorInit = true;      // m23c: seed ImGui's cursor pos this frame
    menuhook::g_destroyArm = 0;
    g_menu.open = true;
    spdlog::info("[menu] opened ({}): {} item(s), {} gem(s)", a_station ? "station" : "pouch",
                 g_menu.items.size(), g_menu.gems.size());
}

// ── M3c: gems enter the world — corpse drops + weapons born socketed ──
// No leveled-list surgery: player kills roll a corpse gem (lootable), and
// world weapon REFERENCES roll a pre-socketed gem the moment their cell
// attaches (TESCellAttachDetachEvent fires PER REFERENCE). World rolls are
// hashed from the refID, so a given reference decides once, forever —
// stable across revisits without storing anything.
std::mt19937 g_rng{ std::random_device{}() };

std::uint32_t HashU32(std::uint32_t x) {
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x;
}

void RollCorpseGem(RE::Actor* a_victim) {
    if (g_corpseGems.empty() || g_gemDropChance <= 0.0f) {
        return;
    }
    if (std::uniform_real_distribution<float>(0.0f, 1.0f)(g_rng) >= g_gemDropChance) {
        return;
    }
    const auto& rg = g_gems[g_corpseGems[
        std::uniform_int_distribution<std::size_t>(0, g_corpseGems.size() - 1)(g_rng)]];
    const int lvl = (std::uniform_real_distribution<float>(0.0f, 1.0f)(g_rng) < g_gemLevel2Chance)
                        ? 2 : 1;
    if (auto* item = rg.items[lvl - 1]) {
        a_victim->AddObjectToContainer(item, nullptr, 1, nullptr);
        spdlog::info("[loot] corpse gem '{}' {} on {:08X}", rg.def->gid, meo::kRoman[lvl - 1],
                     a_victim->GetFormID());
    }
}

// m36h: support gems as rare boss loot (DESIGN §5 "not found before ~level 15").
// On a player boss/dragon kill past iSupportMinLevel, a small chance drops one
// random support gem (tier I) on the corpse. Hand-placed famous locations remain
// the guaranteed per-type source; this is the repeatable RNG backstop.
void RollBossSupportGem(RE::Actor* a_victim) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (g_supportGems.empty() || g_supportDropChance <= 0.0f || !a_victim || !player ||
        player->GetLevel() < g_supportMinLevel) {
        return;
    }
    if (std::uniform_real_distribution<float>(0.0f, 1.0f)(g_rng) >= g_supportDropChance) {
        return;
    }
    const auto& rg = g_gems[g_supportGems[
        std::uniform_int_distribution<std::size_t>(0, g_supportGems.size() - 1)(g_rng)]];
    if (auto* item = rg.items[0]) {  // support gems drop at tier I
        a_victim->AddObjectToContainer(item, nullptr, 1, nullptr);
        spdlog::info("[loot] BOSS support gem '{}' I on {:08X}", rg.def->gid, a_victim->GetFormID());
    }
}

void MaybeStampWorldWeapon(RE::TESObjectREFR* a_ref) {
    auto* base = a_ref->GetBaseObject();
    if (!base || !base->Is(RE::FormType::Weapon) || g_lootableGems.empty() ||
        g_worldSocketChance <= 0.0f) {
        return;
    }
    if (a_ref->IsDeleted() || a_ref->IsDisabled()) {
        return;
    }
    auto& xList = a_ref->extraList;
    if (xList.HasType(RE::ExtraDataType::kEnchantment)) {
        return;  // already socketed (ours or engine)
    }
    if (!IsSocketableWeaponBase(base->As<RE::TESObjectWEAP>())) {
        return;  // base-enchanted, non-playable, unarmed, bound, or artifact
    }
    if (auto* xid = xList.GetByType<RE::ExtraUniqueID>();
        xid && g_sockets.contains(MakeKey(base->GetFormID(), xid->uniqueID))) {
        return;  // recorded already
    }
    // Deterministic per-reference roll (same verdict on every cell attach).
    const std::uint32_t h = HashU32(a_ref->GetFormID() ^ 0x4D454F31u);  // 'MEO1'
    if ((h % 10000) / 10000.0f >= g_worldSocketChance) {
        return;
    }
    const int gemIdx = g_lootableGems[HashU32(h) % g_lootableGems.size()];
    // Deterministic level roll: fGemLevel2Chance of these are born level II.
    const std::uint32_t l2cut = static_cast<std::uint32_t>(g_gemLevel2Chance * 10000.0f);
    const int level = (HashU32(h ^ 0x5A5A5A5Au) % 10000) < l2cut ? 2 : 1;
    if (StampInstance(base, &xList, gemIdx, level)) {
        spdlog::info("[world] ref {:08X} born socketed: {} {} {}", a_ref->GetFormID(),
                     GemName(g_gems[gemIdx]), meo::kRoman[level - 1], base->GetName());
    }
}

// ── m19: enemies spawn wearing socketed gear (DESIGN §3 post-strip economy) ──
// Archetype from the actor's race keyword / dominant base skills — picks which
// themed pool its gem rolls from.
Arch DetectArchetype(RE::Actor* a_actor) {
    if (g_kwUndead && a_actor->GetRace() && a_actor->GetRace()->HasKeyword(g_kwUndead)) {
        return Arch::kUndead;
    }
    auto* avo = a_actor->AsActorValueOwner();
    if (!avo) {
        return Arch::kWarrior;
    }
    auto av = [&](RE::ActorValue v) { return avo->GetBaseActorValue(v); };
    using AV = RE::ActorValue;
    const float mage = std::max({ av(AV::kDestruction), av(AV::kConjuration),
                                  av(AV::kIllusion), av(AV::kAlteration), av(AV::kRestoration) });
    const float rogue = std::max({ av(AV::kSneak), av(AV::kLightArmor), av(AV::kLockpicking) });
    const float warrior = std::max({ av(AV::kOneHanded), av(AV::kTwoHanded),
                                     av(AV::kHeavyArmor), av(AV::kArchery), av(AV::kBlock) });
    if (mage >= rogue && mage >= warrior) {
        return Arch::kMage;
    }
    return rogue > warrior ? Arch::kRogue : Arch::kWarrior;
}

// Deterministic per-reference roll (same discipline as world weapons): a given
// NPC decides once, forever. The gem is LIVE on the enemy (ApplyWornAbility) —
// you fight the effect; at death it converts to a lootable loose gem (below).
// ── m23: loot conversion (marth: covered enchants CONVERT to socketed) ──
// Any actor-held item in the conversion table is swapped for its
// unenchanted base carrying the matching family's gem — level I/II rolled
// with the same fGemLevel2Chance as loose drops, deterministic per
// holder+item. Instance creation uses the proven gem-return flow
// (PlaceObjectAtMe -> stamp the engine-created extraList -> PickUpObject);
// ExtraDataList has no plugin-side constructor. Non-actor containers are
// skipped ON PURPOSE: their items convert the moment they land on an
// actor (looting, purchase, pickup). Idempotent by construction: the
// converted base is not in the table, so a second sweep finds nothing.
RE::ExtraDataList* FindWornXListFor(RE::Actor* a_actor, RE::TESBoundObject* a_base) {
    auto* changes = a_actor->GetInventoryChanges();
    if (!changes || !changes->entryList) {
        return nullptr;
    }
    for (auto* entry : *changes->entryList) {
        if (!entry || entry->object != a_base || !entry->extraLists) {
            continue;
        }
        for (auto* xl : *entry->extraLists) {
            if (xl && IsWornXList(xl)) {
                return xl;
            }
        }
    }
    return nullptr;
}

// m26 (marth's rulings 2026-07-10): pre-MEO PLAYER-MADE enchants convert on
// load like loot. The item already IS the right base, so no remove/re-add —
// strip the old enchant extras and stamp matching family gems into the same
// instance (slots up to capacity). ALL GEMS LEVEL I, no magnitude matching —
// "that's the cost of adding mid-save" (his call: fairness over nostalgia).
// m27b (the helmet, finally named): lists RANK-TIER their fortify MGEFs
// ('Fortify Magicka (Rank II)' is a separate record from the catalog's
// fortifymagicka reference), so pointer identity misses kin effects. Two
// MGEFs with the same mechanical signature are the same gameplay effect —
// the installer's rule, mirrored here.
bool SameEffectSig(const RE::EffectSetting* a_a, const RE::EffectSetting* a_b) {
    using F = RE::EffectSetting::EffectSettingData::Flag;
    return a_a && a_b &&
           a_a->data.archetype == a_b->data.archetype &&
           a_a->data.primaryAV == a_b->data.primaryAV &&
           a_a->data.secondaryAV == a_b->data.secondaryAV &&
           a_a->data.resistVariable == a_b->data.resistVariable &&
           a_a->data.flags.all(F::kDetrimental) == a_b->data.flags.all(F::kDetrimental) &&
           a_a->data.flags.all(F::kHostile) == a_b->data.flags.all(F::kHostile);
}

// xp/hooks (marth's "gem reset to zero XP" data-loss, 2026-07-28): does MGEF
// `a_fx` belong to gem family `a_rg` — its base mgef or ANY ranked-ladder variant
// (mgefLv[], m28)? The family veto used to compare a record's BASE mgef only, but
// RebuildInstanceEnchant emits mgefLv[level-1] for a leveled gem, so once a gem is
// L2+ on a rank-ladder family its own legitimate transfer failed the veto and its
// record was stranded (a data-loss path). Match base OR ranked variant so a ranked
// emission still vouches. RIDERS deliberately do NOT vouch (Fable review): the
// PRIMARY (mgefLv) is always emitted by a genuine MEO enchant, so a rider is never
// needed for a true positive — and rider signatures are generic enough (SameEffectSig
// is archetype+AVs+2 flags) to admit FOREIGN enchants, widening the 8b foreign-
// adoption hole this veto exists to close. Base + ranked only.
bool MgefInGemFamily(const ResolvedGem& a_rg, const RE::EffectSetting* a_fx) {
    if (!a_fx) {
        return false;
    }
    if (a_rg.mgef && (a_fx == a_rg.mgef || SameEffectSig(a_fx, a_rg.mgef))) {
        return true;
    }
    for (auto* lv : a_rg.mgefLv) {
        if (lv && (a_fx == lv || SameEffectSig(a_fx, lv))) {
            return true;
        }
    }
    return false;
}

// m53c: erase accumulated DEAD L1/xp0 orphan records for a base — the residue of
// the pre-fix TRAP-2 re-heal loop (a fresh uid minted each session, the node dying
// each save, records piling up; save-dump-confirmed: two firedamage records on one
// Iron Mace). Only slot-0, level-1, xp-0, single-slot, non-support records whose uid
// is neither the one we just persisted nor live on the owner: they carry NOTHING
// (worthRecovering=false) and re-derive fresh if their item ever reappears. Lossless.
static void ReapDeadBaseRecords(RE::Actor* a_owner, RE::FormID a_base, std::uint16_t a_keepUid) {
    if (!a_owner) {
        return;
    }
    std::unordered_set<std::uint16_t> live;
    auto collect = [&](RE::Actor* a) {
        auto* ch = a ? a->GetInventoryChanges() : nullptr;
        if (!ch || !ch->entryList) {
            return;
        }
        for (auto* e : *ch->entryList) {
            if (!e || !e->object || e->object->GetFormID() != a_base || !e->extraLists) {
                continue;
            }
            for (auto* xl : *e->extraLists) {
                if (auto* id = xl ? xl->GetByType<RE::ExtraUniqueID>() : nullptr) {
                    live.insert(id->uniqueID);
                }
            }
        }
    };
    collect(a_owner);
    // finding-6: also protect LOADED teammates' same-base instances — a follower has no
    // re-derive path (ConvertInventory's instance loop is player-only), so reaping its
    // L1 record would leave that gem invisible in the follower tab until it's transferred.
    if (auto* lists = RE::ProcessLists::GetSingleton()) {
        for (auto& h : lists->highActorHandles) {
            if (auto a = h.get(); a && a->IsPlayerTeammate()) {
                collect(a.get());
            }
        }
    }
    std::vector<InstKey> dead;
    for (const auto& [key, rec] : g_sockets) {
        if (static_cast<RE::FormID>(key >> 24) != a_base || (key & 0xFF) != 0) {
            continue;  // wrong base, or not a slot-0 record
        }
        const auto uid = static_cast<std::uint16_t>((key >> 8) & 0xFFFF);
        if (uid == a_keepUid || live.contains(uid) || rec.level != 1 || rec.xp > 0.0f) {
            continue;  // keep: the persisted one, a live instance, or carries progress
        }
        auto gi = g_gemByGid.find(rec.gid);
        if (gi != g_gemByGid.end() && g_gems[gi->second].def->isSupport) {
            continue;  // support gem — not re-derivable, keep
        }
        bool multi = false;
        for (int s = 1; s < kMaxSockets; ++s) {
            multi = multi || g_sockets.contains(MakeKey(a_base, uid, static_cast<std::uint8_t>(s)));
        }
        if (multi) {
            continue;  // linked pair — carries a layout, keep
        }
        dead.push_back(key);
    }
    for (auto k : dead) {
        g_sockets.erase(k);
    }
    if (!dead.empty()) {
        spdlog::info("[reclaim] reaped {} dead L1/xp0 orphan record(s) for base {:08X}",
                     dead.size(), a_base);
    }
}

int ConvertInstanceEnchant(RE::Actor* a_owner, RE::TESBoundObject* a_base,
                           RE::ExtraDataList* a_xList) {
    auto* xEnch = a_xList->GetByType<RE::ExtraEnchantment>();
    auto* ench = xEnch ? xEnch->enchantment : nullptr;
    if (!ench) {
        return 0;
    }
    // xp/hooks DIAGNOSTIC (marth's "gem reset to zero XP", 2026-07-28): reaching
    // this path with MEO's OWN enchant means a socketed item lost its co-save record
    // (its uid stopped resolving / the node died — §1 TRAP 2). The post-load reclaim
    // (TryAdopt / TryTransplant) restores banked XP from the highest matching strand
    // right after; info-level only, since the common cases (fresh mint, or an
    // immediately-reclaimed record) are NOT losses. Real unrecovered loss now shows
    // as the "[adopt] … family isn't in the live enchant" line in FindStrandedSourceUid.
    if (IsMEOBuiltEnchant(ench)) {
        auto* xid = a_xList->GetByType<RE::ExtraUniqueID>();
        spdlog::info("[reclaim] '{}' base {:08X} uid {} — record-less MEO enchant re-converting; "
                     "post-load reclaim will restore banked XP if any is stranded",
                     a_base->GetName(), a_base->GetFormID(),
                     xid ? std::to_string(xid->uniqueID) : "none");
    }
    // m51 (marth's ruling 2026-07-17): adopting a PLAYER instance enchant is the
    // catch-all that stops stray enchanted gear slipping past MEO, so it stays ON
    // by default. But MEO cannot distinguish a genuine player enchant from one an
    // enchantment-TRANSFER mod injected (EDU-class: absorb an enchant off item A,
    // inject it onto plain item B as a created FF form) — both are uid-less FF
    // enchants on a socketable base. marth: no innate support for other enchanting
    // overhauls; leave it to player discretion. Users of such mods turn this off.
    // F5: the toggle gates FOREIGN enchants only. This same path is the sanctioned
    // self-heal for a converted item whose uid node died across save/load
    // (ENGINE_NOTES §1 TRAP 2 / INVARIANTS 8c) — gating that too would leave such
    // items record-less forever: never leveling, delivery-dead after every load.
    // MEO's own work is identifiable: a created (FF) enchant carrying kCostOverride
    // — which MEO sets unconditionally and a vanilla player enchant never has.
    if (!g_convertPlayerEnchants && !IsMEOBuiltEnchant(ench)) {
        spdlog::info("[convert-miss] '{}' base {:08X} — instance enchant left alone "
                     "(bConvertPlayerEnchants off)", a_base->GetName(), a_base->GetFormID());
        return 0;
    }
    const bool armor = a_base->Is(RE::FormType::Armor);
    const bool eligible = armor ? IsSocketableArmorBase(a_base->As<RE::TESObjectARMO>())
                                : IsSocketableWeaponBase(a_base->As<RE::TESObjectWEAP>());
    if (!eligible) {  // m32c: boots etc. can't socket — converting would strand them
        spdlog::info("[convert-miss] '{}' base {:08X} — not socketable gear, "
                     "player enchant left alone", a_base->GetName(), a_base->GetFormID());
        return 0;
    }
    const int  cap = SocketCapacity(a_base);
    const bool meoEnch = IsMEOBuiltEnchant(ench);  // m53c: gate the rider-absorb + abort WARN
    std::vector<int> picks;
    // m51 LOSSLESS GATE (the instance-path twin of marth's 2026-07-10 ruling for
    // base conversions): this used to silently DESTROY any effect it couldn't map
    // to a family, and any effect past the socket cap — so a two-effect enchant
    // moved onto a one-socket ring lost an effect with only a log line. Now an
    // unmappable or overflowing effect aborts the WHOLE conversion and the item is
    // left exactly as it was. Convert losslessly or not at all.
    std::string lossy;
    std::vector<RE::EffectSetting*> unmapped;
    for (auto* eff : ench->effects) {
        if (!eff || !eff->baseEffect) {
            continue;
        }
        int found = -1;
        for (std::size_t i = 0; i < g_gems.size(); ++i) {
            if (g_gems[i].mgef == eff->baseEffect && g_gems[i].def->isArmor == armor) {
                found = static_cast<int>(i);
                break;
            }
        }
        if (found < 0) {  // ranked/kin variant — signature identity
            for (std::size_t i = 0; i < g_gems.size(); ++i) {
                if (g_gems[i].mgef && g_gems[i].def->isArmor == armor &&
                    SameEffectSig(g_gems[i].mgef, eff->baseEffect)) {
                    found = static_cast<int>(i);
                    break;
                }
            }
        }
        if (found < 0) {
            // Deferred: this may be a RIDER of a family we end up picking, which
            // is no loss at all (RebuildInstanceEnchant re-emits the family's
            // whole recipe, riders included). Judged after picks are final.
            unmapped.push_back(eff->baseEffect);
            continue;
        }
        bool dup = false;
        for (int p : picks) {
            dup = dup || p == found;
        }
        if (!dup && static_cast<int>(picks.size()) < cap) {
            picks.push_back(found);
        } else if (!dup) {
            // m53c: an effect that would land PAST the cap but is actually a RIDER of an
            // already-picked family is PART of that family (RebuildInstanceEnchant emits
            // primary-then-riders), not a second gem — absorb it instead of aborting.
            // Thaumaturgy's "Spell Strike" perk bundles a per-element power-attack bonus
            // into every elemental enchant — e.g. MAG_PerkSpellStrikeFireEffect (FULL
            // "Fire Damage"), Fire's calibration rider — which on re-derive maps to a
            // family of its own and, on a 1-socket item, overflowed here and tripped the
            // lossless gate (marth's vendor "Fire I" report). MEO-built only (we emit
            // primary first) and ONLY in this overflow arm, so a legitimately socketed
            // second gem on a multi-socket item is still picked above, never eaten.
            bool riderOfPicked = false;
            if (meoEnch) {
                for (int p : picks) {
                    for (int r = 0; r < g_gems[p].nRiders && !riderOfPicked; ++r) {
                        auto* rm = g_gems[p].riders[r].mgef;
                        riderOfPicked =
                            rm && (rm == eff->baseEffect || SameEffectSig(rm, eff->baseEffect));
                    }
                }
            }
            if (riderOfPicked) {
                spdlog::info("[reclaim] '{}' base {:08X} — absorbed '{}' as a rider of a picked "
                             "family (not a second gem)", a_base->GetName(), a_base->GetFormID(),
                             eff->baseEffect->GetName());
                continue;
            }
            lossy += std::format("{}'{}' (past cap {})", lossy.empty() ? "" : ", ",
                                 eff->baseEffect->GetName(), cap);
        }
    }
    // F2: forgive unmapped effects that a picked family will re-supply as a rider.
    // Requiem/LoreRim player-made elemental enchants carry rider entries in every
    // created ENCH, and minted multi-effect items re-enter this path via the
    // TRAP-2 self-heal — without this, the gate refuses MEO's own work.
    for (auto* m : unmapped) {
        bool covered = false;
        for (int p : picks) {
            for (int r = 0; r < g_gems[p].nRiders && !covered; ++r) {
                auto* rm = g_gems[p].riders[r].mgef;
                covered = rm && (rm == m || SameEffectSig(rm, m));
            }
        }
        if (!covered) {
            lossy += std::format("{}'{}' (no family)", lossy.empty() ? "" : ", ", m->GetName());
        }
    }
    // m53b: when the enchant is MEO's OWN, an abort here means a converted item
    // (e.g. a vendor-bought "Fire I …") CANNOT re-derive its stranded record — it
    // will never socket or list in the pouch. Elevate to WARN with a distinct tag
    // so the failure is unmistakable in the log (a successful re-derive is silent).
    const bool meoAbort = meoEnch;
    if (!lossy.empty()) {
        spdlog::log(meoAbort ? spdlog::level::warn : spdlog::level::info,
                    "[{}] '{}' base {:08X} — converting would LOSE {} — left enchanted "
                    "(lossless-or-skip){}",
                    meoAbort ? "reclaim-FAIL" : "convert-miss", a_base->GetName(),
                    a_base->GetFormID(), lossy,
                    meoAbort ? " — MEO item can't re-derive its socket record; won't appear "
                               "in the pouch (report this line)"
                             : "");
        return 0;
    }
    if (picks.empty()) {
        spdlog::log(meoAbort ? spdlog::level::warn : spdlog::level::info,
                    "[{}] '{}' base {:08X} — instance enchant matches no gem family, left "
                    "alone; effects:", meoAbort ? "reclaim-FAIL" : "convert-miss",
                    a_base->GetName(), a_base->GetFormID());
        for (auto* eff : ench->effects) {
            if (eff && eff->baseEffect) {
                // names the exact MGEF a new family would need (m26c); m53b: match the
                // header's level/tag so a WARN-only log still carries the effect detail.
                spdlog::log(meoAbort ? spdlog::level::warn : spdlog::level::info,
                            "[{}]   '{}' ({:08X}) mag={:.1f} dur={:.0f}",
                            meoAbort ? "reclaim-FAIL" : "convert-miss", eff->baseEffect->GetName(),
                            eff->baseEffect->GetFormID(), eff->effectItem.magnitude,
                            static_cast<float>(eff->effectItem.duration));
            }
        }
        return 0;
    }
    const bool worn = IsWornXList(a_xList);
    // m51 / F-A2 (marth's ruling 2026-07-17, AMENDS the old "forge rename dies
    // with it"): a converted item keeps its identity — it becomes the SOCKETED
    // version of that item, same name. Capture any CUSTOM display name before the
    // strip so we can recompose "<gems> <customName>" instead of
    // "<gems> <plainBaseName>". Without this, an item whose identity lives in a
    // name override (a renamed forge item, or a unique that a transfer mod re-
    // added as plain-base + name) reads as a completely different item after
    // conversion — the "my gauntlets vanished" report.
    // A name ENDING in the base name is one of OUR composed names (or just the
    // base): not custom — that guard stops re-conversion nesting
    // "One-Handed I One-Handed I ..." on the TRAP-2 self-heal path.
    // KNOWN LIMIT (documented, INVARIANTS 8d): preservation lasts only until the
    // next RebuildInstanceEnchant — an XP level-up, a socket change, or the worn
    // reapply after a load recomposes "<gems> <plainBaseName>" from scratch and
    // the kept name is gone. Persisting it properly needs a co-save field; that's
    // a phase-3-hold decision, not this fix.
    // F3/ENGINE_NOTES §2 trap 5: displayName INCLUDES the temper suffix after the
    // engine's GetDisplayName reconcile ("Frostbite (Fine)"); customNameLength is
    // the length WITHOUT it. Do all surgery on that prefix or every tempered item
    // — exactly the renamed forge gear this feature exists for — fails the
    // ends_with test, loses its name, AND re-reads as custom on the next self-heal,
    // nesting "Fire I Fire I ...". Accepted limitation: a genuine custom name that
    // itself ends with the base name ("Bob's Iron Sword") reads as non-custom and
    // is not preserved — the price of the nesting guard.
    std::string customName;
    // V2: ONLY a kCustomName record is a real rename. The engine lazily creates a
    // text extra for TEMPERED gear too (§2 trap 1) — kUninitialized, holding the
    // DECORATED name "Elven Bow (Fine)". Treating that as custom re-marks the
    // suffix as part of the name and the next GetDisplayName appends a second
    // one: "Fire I Elven Bow (Fine) (Fine)".
    // V3: never re-preserve MEO's own composed name. "Fire I Frostbite" doesn't
    // end with the base name, so the ends_with guard can't see it; on the TRAP-2
    // self-heal path it would capture whole and nest — "Fire I Fire I Frostbite",
    // compounding every heal. Re-converting our own work recomposes from scratch.
    if (auto* xOld = a_xList->GetByType<RE::ExtraTextDisplayData>();
        xOld && xOld->IsPlayerSet() && !IsMEOBuiltEnchant(ench)) {
        std::string s = NameWithoutTemper(xOld);
        const char* bn = a_base->GetName();
        if (!s.empty() && !(bn && *bn && s.ends_with(bn))) {
            customName = std::move(s);
        }
    }
    // m50: NEVER NG RemoveByType here — this xlist can be exactly {ench, text}
    // (a container-minted purchase whose uid node didn't survive save/load),
    // and emptying the list is the exact shape that null-derefs NG's version.
    SafeRemoveAllByType(a_xList, RE::ExtraDataType::kEnchantment);
    SafeRemoveAllByType(a_xList, RE::ExtraDataType::kTextDisplayData);
    std::string what;
    for (std::size_t s = 0; s < picks.size(); ++s) {
        // Forward a_owner (build-B1 future-proof): identical today (this path is
        // player-only, so owner==player == the nullptr behavior), but if follower/
        // NPC conversion is ever enabled it prevents the worn-cap strip returning.
        StampInstance(a_base, a_xList, picks[s], 1, static_cast<std::uint8_t>(s), 0.0f, a_owner);
        if (!what.empty()) {
            what += " + ";
        }
        what += std::format("{} I", GemName(g_gems[picks[s]]));
    }
    // m51 / F-A2: RebuildInstanceEnchant composed "<gems> <plainBaseName>".
    // Swap the trailing base name for the preserved custom one, then re-run the
    // engine's own display-name reconcile (ENGINE_NOTES §2 trap 2 — temperFactor
    // must match ExtraHealth, so never hand-write it).
    if (!customName.empty()) {
        if (auto* xText = a_xList->GetByType<RE::ExtraTextDisplayData>()) {
            // F3: compare against the temper-free prefix — Rebuild already ran
            // GetDisplayName, so displayName here is "Fire I Iron Sword (Fine)"
            // and a raw ends_with(base) would never match on tempered gear.
            std::string composed = NameWithoutTemper(xText);
            const char* bn = a_base->GetName();
            if (!composed.empty() && bn && *bn) {
                const std::size_t bl = std::strlen(bn);
                if (composed.size() > bl && composed.ends_with(bn)) {
                    const std::string kept = composed.substr(0, composed.size() - bl) + customName;
                    xText->displayNameText = nullptr;
                    xText->ownerQuest = nullptr;
                    xText->SetName(kept.c_str());
                    float health = 1.0f;
                    if (auto* xHealth = a_xList->GetByType<RE::ExtraHealth>()) {
                        health = xHealth->health;
                    }
                    xText->GetDisplayName(a_base, health);
                    spdlog::info("[convert]   kept custom name '{}' -> '{}'", customName, kept);
                }
            }
        }
    }
    if (worn && a_owner) {
        EquipCycleWorn(a_owner, a_base, a_xList);  // old ability out, gem live
    }
    spdlog::info("[convert] {:08X} player enchant on '{}' -> {}",
                 a_base->GetFormID(), a_base->GetName(), what);
    return 1;
}

// m37 (conversion blocker: vendor barter stock never converted): this used to
// bail on any non-actor holder, so StockVendorGems's sweep of the merchant
// CONTAINER (a chest ref, not an actor) has been a silent no-op since m23 —
// which is exactly where a low-level player meets "of Major Wielding / Minor
// Alteration / the Major Knight" armor. Now a container holder is swept too,
// via the engine's own flow (StampInstance onto a heap ExtraDataList ->
// AddObjectToContainer, which takes ownership of that list — see m47 below).
// m47 (issue #2): a container ENTRY takes OWNERSHIP of the ExtraDataList*
// passed to AddObjectToContainer. Proven at disassembly (1.6.1170: the
// InventoryChanges worker LINKS the caller's pointer into entry->extraLists —
// there is NO deep copy). So the list must be a relinquishable HEAP list built
// by the ENGINE's own ctor: AE 1.6.629+ has a virtual BaseExtraList, so a
// hand-inited struct or `new RE::ExtraDataList()` is wrong / won't link (NG
// declares but never defines the ctor). Same recipe as Containerize /
// ArcaneDisenchanterNG. This is why m44's `&ref->extraList` (an interior
// pointer into a TESObjectREFR we then delete) was a use-after-free.
RE::ExtraDataList* MakeEngineXList() {
    auto* mem = RE::MemoryManager::GetSingleton()->Allocate(0x20, 0, false);
    if (!mem) {
        return nullptr;
    }
    using ctor_t = RE::ExtraDataList* (*)(void*);
    static REL::Relocation<ctor_t> ctor{ RELOCATION_ID(11437, 11583) };
    return ctor(mem);
}

// m52: strip uncovered enchanted generics to plain gear (bAllowUncoveredGenerics
// OFF). Deliberately SEPARATE from ConvertInventory's conversion logic so the two
// regimes never cross: this only ever touches bases in g_stripUncovered, does a
// pure base-swap (RemoveItem -> AddObjectToContainer plain, no gem, no uid, no
// ExtraDataList surgery, no co-save), and re-equips a worn item so the wearer is
// never left bare. Returns the count stripped. Inherits every holder-level
// protection from its callers (m42 living-NPC border, quest/persistent deferrals).
int StripUncoveredInventory(RE::TESObjectREFR* a_holder) {
    if (!a_holder || g_allowUncoveredGenerics || g_stripUncovered.empty()) {
        return 0;
    }
    auto* actor = a_holder->As<RE::Actor>();
    struct SHit { RE::TESBoundObject* old; RE::TESBoundObject* plain; std::int32_t count; bool worn; };
    std::vector<SHit> hits;
    for (auto& [obj, data] : a_holder->GetInventory()) {
        if (data.first <= 0) continue;
        auto it = g_stripUncovered.find(obj->GetFormID());
        if (it == g_stripUncovered.end()) continue;
        // Skip a unit carrying its OWN instance enchant (an EDU-class inject on
        // top of the base enchant, or MEO's own socket) — stripping the base must
        // never silently destroy a second, unrelated enchant source. Conservative:
        // if any extra list on this stack has kEnchantment, leave the whole stack.
        bool hasInstance = false;
        if (data.second && data.second->extraLists) {
            for (auto* xl : *data.second->extraLists) {
                if (xl && (xl->HasType(RE::ExtraDataType::kEnchantment) ||
                           xl->HasType(RE::ExtraDataType::kAliasInstanceArray))) {
                    hasInstance = true;
                    break;
                }
            }
        }
        if (hasInstance) continue;
        bool worn = data.second && data.second->IsWorn();
        // P2 (Fable): a chest-less vendor is swept as a LIVING actor via the
        // ConvertInventory fallback. A living NPC keeps what it WEARS (m42 border,
        // m48 vendor-unworn rule) — its worn enchant strips at death/loot like
        // conversion, never mid-dialogue off its body. The player is exempt.
        if (worn && actor && !actor->IsDead() && !actor->IsPlayerRef()) continue;
        hits.push_back({ obj, it->second, data.first, worn });
    }
    int stripped = 0;
    for (const auto& h : hits) {
        a_holder->RemoveItem(h.old, h.count, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
        // Plain items stack: one add of the whole count, no per-unit loop, no ref.
        a_holder->AddObjectToContainer(h.plain, nullptr, h.count, nullptr);
        // Re-equip so a living wearer (in practice the player; m42 keeps living
        // NPCs out of these sweeps) is not left with an empty slot. Plain gear, so
        // no ability to apply — this is the whole action, unlike conversion.
        if (actor && !actor->IsDead() && h.worn) {
            RE::ActorEquipManager::GetSingleton()->EquipObject(
                actor, h.plain, nullptr, 1, nullptr, false, false, false, true);
        }
        spdlog::info("[strip] {:08X} '{}'{}: '{}' x{} -> '{}' (uncovered, toggle off)",
                     a_holder->GetFormID(), a_holder->GetName(), actor ? "" : " (container)",
                     h.old->GetName(), h.count, h.plain->GetName());
        stripped += h.count;
    }
    return stripped;
}

// xp/hooks (marth's "gem reset to zero XP" data-loss, 2026-07-28): a socketed
// weapon/armor whose banked-XP record was stranded at a dead uid — the uid was
// rewritten by a CONTAINER transfer (chest/mannequin/follower round-trip; NOT a
// world drop/pickup, which preserves the uid — ENGINE_NOTES §1) and the in-session
// rekey missed it, OR the ExtraUniqueID NODE ITSELF died across save/load (§1 TRAP
// 2). Once saved, the record is dead weight: the next load's ConvertInventory
// finds the live item record-less and ConvertInstanceEnchant re-stamps it at level
// 1 / xp 0, and RecoverStrandedGems is MISC-only so it can't reclaim a worn base —
// the XP is gone. The two helpers below are the LOAD-TIME safety net (caller gates
// on the post-load sweep only: in-session transfers use the better-informed,
// evUid-hinted RekeyTransferredSockets).
//
// Shared candidate finder: the HIGHEST-progress stranded record uid for `a_base`
// whose gem famil(ies) all appear in `a_enchFx` and which sits on NO live instance
// of the base in the owner's inventory. Returns 0 when nothing worth recovering is
// stranded. When several leveled records compete, the highest wins (xp then uid as
// tiebreaks); each reclaim erases the record it claims, so the sweep's next
// record-less same-base item gets the next-highest (marth's ruling 2026-07-28,
// INVARIANTS 8f). Records carrying nothing recreatable (L1/xp0, single non-support
// slot) never compete.
std::uint16_t FindStrandedSourceUid(RE::TESObjectREFR* a_owner, RE::FormID a_base,
                                    std::uint16_t a_liveUid,
                                    const std::vector<const RE::EffectSetting*>& a_enchFx) {
    // Live uids for this base in the owner's inventory — a record on one of these
    // belongs to that live instance and must never be stolen.
    std::unordered_set<std::uint16_t> liveUids;
    if (auto* ch = a_owner->GetInventoryChanges(); ch && ch->entryList) {
        for (auto* e : *ch->entryList) {
            if (!e || !e->object || e->object->GetFormID() != a_base || !e->extraLists) {
                continue;
            }
            for (auto* xl : *e->extraLists) {
                if (auto* id = xl ? xl->GetByType<RE::ExtraUniqueID>() : nullptr) {
                    liveUids.insert(id->uniqueID);
                }
            }
        }
    }
    // Every non-support slot's gem family must appear in the live enchant (base or
    // ranked variant). Mirrors RekeyTransferredSockets::recordMatches.
    auto matches = [&](std::uint16_t uid) {
        bool anyChecked = false;
        for (int s = 0; s < kMaxSockets; ++s) {
            auto it = g_sockets.find(MakeKey(a_base, uid, static_cast<std::uint8_t>(s)));
            if (it == g_sockets.end()) {
                continue;
            }
            auto gi = g_gemByGid.find(it->second.gid);
            if (gi == g_gemByGid.end()) {
                return false;  // unknown gem — can't vouch
            }
            const auto& rg = g_gems[gi->second];
            if (!rg.mgef) {
                continue;  // support gem — no mgef to compare
            }
            anyChecked = true;
            bool inEnch = false;
            for (auto* fx : a_enchFx) {
                if (MgefInGemFamily(rg, fx)) {
                    inEnch = true;
                    break;
                }
            }
            if (!inEnch) {
                return false;
            }
        }
        return anyChecked;
    };
    // Is a candidate uid worth reclaiming, and what is its score (level, then xp)?
    // A single-slot L1/xp0 non-support record carries NOTHING recreatable (a reset
    // to L1/0 loses nothing) so it never competes. But a record that carries
    // something the convert can't rebuild DOES count even at L1/xp0 (Fable B2):
    //   - a multi-gem layout (>=2 filled slots — a linked pair), and
    //   - a support gem (Echo/Conduit/Focus — rare boss loot, mgef-less, so
    //     ConvertInstanceEnchant can never re-mint it from enchant effects).
    auto worthRecovering = [&](std::uint16_t uid, int& a_lvl, float& a_xp) {
        a_lvl = 0;
        a_xp = 0.0f;
        int  filled = 0;
        bool hasSupport = false;
        for (int s = 0; s < kMaxSockets; ++s) {
            auto it = g_sockets.find(MakeKey(a_base, uid, static_cast<std::uint8_t>(s)));
            if (it == g_sockets.end()) {
                continue;
            }
            ++filled;
            a_lvl = std::max<int>(a_lvl, it->second.level);
            a_xp += it->second.xp;
            auto gi = g_gemByGid.find(it->second.gid);
            if (gi != g_gemByGid.end() && g_gems[gi->second].def->isSupport) {
                hasSupport = true;
            }
        }
        return a_lvl > 1 || a_xp > 0.0f || filled >= 2 || hasSupport;
    };
    // marth's ruling 2026-07-28: when >1 leveled record competes (rare), restore
    // the HIGHEST level first; the rest recover onto later same-base items in turn
    // (each reclaim erases the record it claims, so the next record-less item of
    // this base gets the next-highest on the same or a following pass). No skip.
    std::uint16_t best = 0;
    int           bestLvl = 0;
    float         bestXp = 0.0f;
    for (const auto& [key, rec] : g_sockets) {
        if (static_cast<RE::FormID>(key >> 24) != a_base) {
            continue;
        }
        const auto uid = static_cast<std::uint16_t>((key >> 8) & 0xFFFF);
        if (uid == a_liveUid || liveUids.contains(uid) || uid == best) {
            continue;  // live instance, or already the current best
        }
        int   lvl = 0;
        float xp = 0.0f;
        if (!worthRecovering(uid, lvl, xp)) {
            continue;  // duplicate looted gear (L1/0, single non-support slot) — noise
        }
        if (!matches(uid)) {
            // A recoverable record we can't vouch for: an all-support strand (nothing
            // checkable) is the expected/benign case; a strand whose main-gem family
            // is genuinely absent from the live enchant is the only real-loss signal
            // left. Log either way for diagnosis — it was already non-adoptable.
            spdlog::info("[adopt] {:08X}: stranded uid {} (L{} xp {:.0f}) not reclaimed — its "
                         "gem famil(ies) aren't vouched by the live enchant", a_base, uid, lvl, xp);
            continue;
        }
        if (lvl > bestLvl || (lvl == bestLvl && xp > bestXp) ||
            (lvl == bestLvl && xp == bestXp && uid > best)) {  // deterministic tiebreak
            best = uid;
            bestLvl = lvl;
            bestXp = xp;
        }
    }
    return best;  // 0 = no leveled candidate (fresh mint / nothing banked) — no loss
}

// Build the live enchant's effect list AND confirm it is MEO's OWN work (created
// FF + kCostOverride). Foreign enchants must NEVER reclaim a MEO record (INVARIANTS
// 8b): family signature alone can't tell a MEO orphan from an EDU-class inject, and
// the XP-loss class always involves a MEO-built enchant. Returns false (no fx) if
// the enchant is absent or foreign.
bool MeoEnchantEffects(RE::ExtraDataList* a_xList,
                       std::vector<const RE::EffectSetting*>& a_out) {
    auto* xe = a_xList ? a_xList->GetByType<RE::ExtraEnchantment>() : nullptr;
    if (!xe || !xe->enchantment || !IsMEOBuiltEnchant(xe->enchantment)) {
        return false;
    }
    for (auto* eff : xe->enchantment->effects) {
        if (eff && eff->baseEffect) {
            a_out.push_back(eff->baseEffect);
        }
    }
    return !a_out.empty();
}

// Case A — the live item HAS a uid but no record: re-key the stranded record onto
// it (the traveling enchant was built from that record, so re-keying alone keeps
// level/magnitude correct — no rebuild needed). Returns true iff reclaimed.
bool TryAdoptStrandedSocketRecord(RE::TESObjectREFR* a_owner, RE::TESBoundObject* a_base,
                                  RE::ExtraDataList* a_xList) {
    if (!a_owner || !a_base || !a_xList) {
        return false;
    }
    auto* xid = a_xList->GetByType<RE::ExtraUniqueID>();
    if (!xid) {
        return false;  // no instance id to key a reclaimed record onto (case B)
    }
    std::vector<const RE::EffectSetting*> enchFx;
    if (!MeoEnchantEffects(a_xList, enchFx)) {
        return false;  // absent or foreign enchant — never reclaim onto it
    }
    const RE::FormID    base = a_base->GetFormID();
    const std::uint16_t liveUid = xid->uniqueID;
    const std::uint16_t fromUid = FindStrandedSourceUid(a_owner, base, liveUid, enchFx);
    if (!fromUid) {
        return false;
    }
    int moved = 0;
    for (int s = 0; s < kMaxSockets; ++s) {
        auto it = g_sockets.find(MakeKey(base, fromUid, static_cast<std::uint8_t>(s)));
        if (it == g_sockets.end()) {
            continue;
        }
        spdlog::info("[adopt] {:08X}: reclaimed stranded '{}' L{} xp={:.0f} uid {} -> {} (slot {})",
                     base, it->second.gid, it->second.level, it->second.xp, fromUid, liveUid, s);
        // erase-then-insert: an unordered_map insert can rehash and invalidate `it`,
        // so move the value out and drop the iterator BEFORE inserting (Fable review;
        // the safe pattern used by RouteGemsToPouch).
        auto rec = std::move(it->second);
        g_sockets.erase(it);
        g_sockets[MakeKey(base, liveUid, static_cast<std::uint8_t>(s))] = std::move(rec);
        ++moved;
    }
    if (moved > 0) {
        Notify("MEO: recovered a socketed gem's banked XP.");
        return true;
    }
    return false;
}

// Case B — the ExtraUniqueID NODE died across save/load (§1 TRAP 2), so
// ConvertInstanceEnchant already MINTED a fresh uid and stamped the item at L1/xp0.
// Transplant the highest-progress matching stranded record's level/xp onto that
// fresh record, then rebuild so magnitude/name reflect the restored level. Call
// AFTER a successful convert, with the item's freshly-minted uid live on a_xList.
void TryTransplantStrandedXP(RE::TESObjectREFR* a_owner, RE::TESBoundObject* a_base,
                             RE::ExtraDataList* a_xList) {
    auto* xid = a_xList ? a_xList->GetByType<RE::ExtraUniqueID>() : nullptr;
    if (!a_owner || !a_base || !xid) {
        return;
    }
    std::vector<const RE::EffectSetting*> enchFx;
    if (!MeoEnchantEffects(a_xList, enchFx)) {
        return;
    }
    const RE::FormID    base = a_base->GetFormID();
    const std::uint16_t liveUid = xid->uniqueID;
    const std::uint16_t fromUid = FindStrandedSourceUid(a_owner, base, liveUid, enchFx);
    if (!fromUid) {
        return;
    }
    // Replace the fresh L1 record(s) at the live uid wholesale with the stranded
    // originals (restores gid + level + xp + multi-gem layout), erase-then-insert.
    int moved = 0;
    for (int s = 0; s < kMaxSockets; ++s) {
        auto src = g_sockets.find(MakeKey(base, fromUid, static_cast<std::uint8_t>(s)));
        if (src == g_sockets.end()) {
            continue;
        }
        spdlog::info("[adopt] {:08X}: transplanted stranded '{}' L{} xp={:.0f} (uid-node died) "
                     "uid {} -> fresh {} (slot {})",
                     base, src->second.gid, src->second.level, src->second.xp, fromUid, liveUid, s);
        auto rec = std::move(src->second);
        g_sockets.erase(src);
        g_sockets[MakeKey(base, liveUid, static_cast<std::uint8_t>(s))] = std::move(rec);
        ++moved;
    }
    if (moved > 0) {
        auto* actor = a_owner ? a_owner->As<RE::Actor>() : nullptr;
        RebuildInstanceEnchant(a_base, a_xList, actor);
        // RebuildInstanceEnchant swaps the worn enchant to the RESTORED level's form
        // but by contract does NOT reapply the worn ability. The post-load path is
        // trued up later by ScheduleReapplyWornSockets; the menu/pickup path has no
        // such follow-up, so a WORN item would keep the fresh-L1 ability (or, once
        // DispelStaleGemEffects runs, NO ability — allowance 0 for the old form) until
        // re-equip/reload. Full m23c equip cycle reapplies exactly one at the restored
        // level now (idempotent; harmless at the post-load site too). Fable Issue-1.
        if (actor && IsWornXList(a_xList)) {
            EquipCycleWorn(actor, a_base, a_xList);
        }
        Notify("MEO: recovered a socketed gem's banked XP.");
    }
}

// xp/hooks: reclaim runs in exactly two deliberate windows — the kPostLoadGame
// sweep (this flag, around ConvertInventory) and gem-pouch open
// (ReclaimStrandedForMenu). Both are player-driven moments where the player's own
// inventory is the right scope; neither has the evUid hint that makes the
// event-driven RekeyTransferredSockets better for live container transfers, so
// reclaim stays out of ContainerSink and confined to these two.
// (g_postLoadSweep is defined up top with the forward-decl cluster.)

// xp/hooks (marth 2026-07-28): reclaim stranded records for the player's OWN
// record-less socketed gear at gem-pouch open, so an item destranded mid-session
// shows immediately instead of waiting for the next load's sweep. Handles BOTH
// cases, mirroring the kPostLoadGame dispatch:
//   A) uid present, record-less -> re-key the stranded record (TryAdopt).
//   B) uid NODE DIED across save/load (TRAP-2) -> the item arrives with NO uid;
//      convert mints a fresh uid + L1, then transplant restores the banked XP.
//      marth's repro: a socketed sword saved ON THE GROUND then picked up after
//      load is exactly case B — the post-load sweep never saw it (it was a world
//      ref, not in inventory), and its uid node died like any worn TRAP-2 item, so
//      case B MUST run here or the item never lists until another save/load.
// m53c (marth's vendor "Fire I" report, save-dump-diagnosed): heal UNWORN, uid-less
// MEO-enchanted items whose ExtraUniqueID node didn't survive save/load (§1 TRAP 2).
// The in-place uid mint (StampInstance's xl->Add) doesn't persist across the NEXT
// save — the item re-heals every session and dies every save, orphan L1/xp0 records
// piling up (a real Iron Mace carried two firedamage records, item uid-less). Give it
// a DURABLE uid via the engine's own drop-stamp-pickup (the flow MenuSocket uses for
// plain stacks) so the heal STICKS, then let ConvertInstanceEnchant stamp the record
// onto the now-uid'd instance. Worn items dodge this via the load re-equip.
//
// Collect-ONE-then-act, re-snapshotting each pass: drop/pickup mutates the live
// inventory and frees the old xList, so we must not iterate a snapshot across it —
// find one target, break BEFORE any mutation (the captured xList is still live at the
// break), act, re-scan. PLAYER-only (drop/pickup on a non-player/mid-attach actor is
// the m42/m51 crash class); called at pouch open (menu context). Bounded loop.
void HealUidlessMeoItems(RE::Actor* a_player) {
    if (!a_player || !a_player->IsPlayerRef()) {
        return;
    }
    for (int guard = 0; guard < 64; ++guard) {
        RE::TESBoundObject* target = nullptr;
        RE::ExtraDataList*  targetXl = nullptr;  // live at the break — used before any mutation
        for (auto& [obj, data] : a_player->GetInventory()) {
            if (data.first <= 0 || !obj || !data.second || !data.second->extraLists) {
                continue;
            }
            if (!(obj->Is(RE::FormType::Weapon) || obj->Is(RE::FormType::Armor))) {
                continue;
            }
            const bool okBase = obj->Is(RE::FormType::Armor)
                                    ? IsSocketableArmorBase(obj->As<RE::TESObjectARMO>())
                                    : IsSocketableWeaponBase(obj->As<RE::TESObjectWEAP>());
            if (!okBase) {
                continue;
            }
            for (auto* xl : *data.second->extraLists) {
                if (!xl || xl->GetByType<RE::ExtraUniqueID>() || IsWornXList(xl)) {
                    continue;  // already has a uid, or worn (worn self-heals via re-equip)
                }
                std::vector<const RE::EffectSetting*> fx;
                if (MeoEnchantEffects(xl, fx)) {  // MEO-built enchant, uid-less, unworn
                    target = obj;
                    targetXl = xl;
                    break;
                }
            }
            if (target) {
                break;  // stop iterating BEFORE we mutate the inventory
            }
        }
        if (!target) {
            return;  // nothing left to heal
        }
        // Capture the MEO enchant BEFORE the drop: a refused pickup must re-add the item
        // ENCHANTED (the m51 lossless rule), never as a stripped plain item.
        auto*                xePre = targetXl->GetByType<RE::ExtraEnchantment>();
        RE::EnchantmentItem* savedEnch = xePre ? xePre->enchantment : nullptr;
        const std::uint16_t  savedCharge = xePre ? xePre->charge : 0;
        // Drop exactly THIS instance (captured xList — still valid, nothing mutated yet).
        const auto dropped =
            a_player->RemoveItem(target, 1, RE::ITEM_REMOVE_REASON::kDropping, targetXl, nullptr);
        auto ref = dropped.get();
        if (!ref) {
            return;  // couldn't drop — abort, retry next open
        }
        ref->extraList.SetOwner(a_player->GetActorBase());  // never theft (m17b)
        const std::uint16_t uid = MintUID(target->GetFormID());
        ref->extraList.Add(new RE::ExtraUniqueID(target->GetFormID(), uid));
        a_player->PickUpObject(ref.get(), 1, false, false);
        auto* nx = FindInstanceXList(a_player, target, uid);
        if (!nx) {
            // m51 F-A1: PickUpObject refused silently. The dropped ref OWNS the enchant,
            // so deleting it + handing back a plain item would DESTROY it (Fire I -> plain).
            // Re-add enchanted-but-uid-less via the m47 container recipe: genuinely retried
            // next load/open, never stripped.
            ref->Disable();
            ref->SetDelete(true);
            if (auto* xl2 = savedEnch ? MakeEngineXList() : nullptr) {
                xl2->Add(new RE::ExtraEnchantment(savedEnch, savedCharge, false));
                a_player->AddObjectToContainer(target, xl2, 1, nullptr);
            } else {
                a_player->AddObjectToContainer(target, nullptr, 1, nullptr);  // no ench to save
            }
            spdlog::warn("[reclaim] '{}' base {:08X} — PickUpObject refused during TRAP-2 heal; "
                         "item returned enchanted, retried next load/open",
                         target->GetName(), target->GetFormID());
            return;
        }
        spdlog::info("[reclaim] '{}' base {:08X} — minted DURABLE uid {} via drop/pickup "
                     "(TRAP-2 heal)", target->GetName(), target->GetFormID(), uid);
        // Stamp the record on the now-durable uid; then transplant any banked XP a
        // stranded strand for this base holds (a leveled item unequipped long ago —
        // INVARIANTS 8f case B) onto the fresh record BEFORE reaping dead orphans.
        if (ConvertInstanceEnchant(a_player, target, nx) > 0) {
            TryTransplantStrandedXP(a_player, target, nx);
        }
        ReapDeadBaseRecords(a_player, target->GetFormID(), uid);  // reap prior-loop orphans
    }
}

void ReclaimStrandedForMenu() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        return;
    }
    for (auto& [obj, data] : player->GetInventory()) {
        if (data.first <= 0 || !obj || !data.second || !data.second->extraLists) {
            continue;
        }
        if (!(obj->Is(RE::FormType::Weapon) || obj->Is(RE::FormType::Armor))) {
            continue;
        }
        for (auto* xl : *data.second->extraLists) {
            if (!xl || !xl->HasType(RE::ExtraDataType::kEnchantment)) {
                continue;
            }
            if (auto* xid = xl->GetByType<RE::ExtraUniqueID>()) {
                bool ours = false;
                for (int s = 0; s < kMaxSockets; ++s) {
                    if (g_sockets.contains(MakeKey(obj->GetFormID(), xid->uniqueID,
                                                   static_cast<std::uint8_t>(s)))) {
                        ours = true;
                        break;
                    }
                }
                // m53b diag (marth's vendor "Fire I" report): one line per carried,
                // enchanted weapon/armor at pouch open — is it a MEO enchant, and does
                // it already have a record at its live uid? ours=false + meo=true is the
                // stranded-vendor-item signature (reclaim runs next); ours=true + not
                // listed in the pouch points at the MENU collector, not the record.
                if (std::vector<const RE::EffectSetting*> mfx; true) {
                    const bool meo = MeoEnchantEffects(xl, mfx);
                    spdlog::info("[vdiag] '{}' base {:08X} uid {} ours={} meo={}",
                                 obj->GetName(), obj->GetFormID(), xid->uniqueID, ours, meo);
                }
                if (!ours) {
                    // case A: re-key a banked strand onto the live uid. If none is
                    // "worth recovering" — a FRESH L1/xp0 item whose record stranded
                    // on a container/BARTER transfer (a vendor-bought "Fire I Hunting
                    // Bow" whose uid was rewritten on purchase; barter often fires no
                    // TESContainerChangedEvent, so ContainerSink's in-session re-key
                    // never ran) — fall back to re-deriving the record from the item's
                    // OWN MEO enchant, exactly as ConvertInventory's instance loop
                    // does. Without this the item keeps its enchant + name but has NO
                    // g_sockets record: never socketed, never shown in the pouch
                    // (marth's vendor-purchase report, m53b).
                    std::vector<const RE::EffectSetting*> fx;
                    if (!TryAdoptStrandedSocketRecord(player, obj, xl) &&
                        MeoEnchantEffects(xl, fx)) {
                        ConvertInstanceEnchant(player, obj, xl);
                    }
                }
            } else {
                // case B: no uid node (TRAP-2). Only MEO's OWN enchant qualifies
                // (MeoEnchantEffects gates it); convert mints a uid + L1, then
                // transplant restores the banked XP. Idempotent on success: once
                // minted, the next open takes the case-A path and the `ours` check
                // skips it. (A lossless-gate refusal returns 0 and the item stays
                // uid-less, harmlessly re-tried each open — a log line, no state change.)
                std::vector<const RE::EffectSetting*> fx;
                if (MeoEnchantEffects(xl, fx) && ConvertInstanceEnchant(player, obj, xl) > 0) {
                    TryTransplantStrandedXP(player, obj, xl);
                }
            }
        }
    }
}

int ConvertInventory(RE::TESObjectREFR* a_holder) {
    auto* actor = a_holder ? a_holder->As<RE::Actor>() : nullptr;
    if (!a_holder) {
        return 0;
    }
    // m52: the uncovered strip runs first and independently; it has work even when
    // the conversion table is empty, so it must precede the g_convert early-out.
    int converted = StripUncoveredInventory(a_holder);
    if (g_convert.empty()) {
        return converted;
    }
    struct Hit {
        RE::TESBoundObject* old;
        const ConvTarget*   tgt;
        std::int32_t        count;
        bool                worn;
        bool                left;
    };
    std::vector<Hit> hits;
    for (auto& [obj, data] : a_holder->GetInventory()) {
        auto it = g_convert.find(obj->GetFormID());
        if (it == g_convert.end() || data.first <= 0) {
            continue;
        }
        // m54 (Winterhold QE "Enchanted to Meet You"): NEVER convert an item a quest is
        // holding. The base swap replaces the form, so a quest script matching
        // `akBaseItem == <its item>` (the "Old Enchanted Dagger") can never fire again.
        // World refs already defer while aliased; this closes the in-inventory half. The
        // whole entry is skipped: a same-base non-quest copy stays unconverted too (rare).
        if (data.second && data.second->extraLists) {
            bool questHeld = false;
            for (auto* xl : *data.second->extraLists) {
                questHeld = questHeld || (xl && xl->HasType(RE::ExtraDataType::kAliasInstanceArray));
            }
            if (questHeld) {
                spdlog::info("[convert-skip] '{}' {:08X} — held by a quest alias, left as-is",
                             obj->GetName(), obj->GetFormID());
                continue;
            }
        }
        bool worn = false, left = false;
        if (data.second && data.second->IsWorn()) {
            worn = true;
            if (data.second->extraLists) {
                for (auto* xl : *data.second->extraLists) {
                    if (xl && xl->HasType(RE::ExtraDataType::kWornLeft)) {
                        left = true;
                    }
                }
            }
        }
        hits.push_back({ obj, &it->second, data.first, worn, left });
    }
    // [snd] m41: open the enchant-hum mute window ONLY when this sweep will
    // actually convert something — the worn re-equips (and the player instance-
    // enchant path below) are the hum source. Cell-attach now sweeps every
    // container in a cell, so an unconditional open muted legitimate weapon draws
    // for 4s after opening any empty barrel/corpse. Gate it on real work: any hit,
    // or the player path (which can re-equip an instance-enchant conversion).
    if (!hits.empty() || (actor && actor->IsPlayerRef())) {
        OpenEnchHumMuteWindow(4000);
    }
    // 'converted' already holds the strip count from StripUncoveredInventory above.
    // m25d (marth's helmet/cuirass): when the PLAYER sweep misses enchanted
    // gear, say exactly what and why — an enchanted BASE not in the table is
    // an installer question; an INSTANCE enchant (on the copy, not the
    // record) is the player-enchant signature and skipped by design.
    if (actor && actor->IsPlayerRef()) {
        for (auto& [obj, data] : actor->GetInventory()) {
            if (data.first <= 0 || g_convert.contains(obj->GetFormID())) {
                continue;
            }
            RE::EnchantmentItem* baseEnch = nullptr;
            if (auto* w = obj->As<RE::TESObjectWEAP>()) {
                baseEnch = w->formEnchanting;
            } else if (auto* ar = obj->As<RE::TESObjectARMO>()) {
                baseEnch = ar->formEnchanting;
            } else {
                continue;
            }
            if (baseEnch) {
                spdlog::info("[convert-miss] '{}' base {:08X} ench {:08X} — enchanted base "
                             "not in the conversion table",
                             obj->GetName(), obj->GetFormID(), baseEnch->GetFormID());
                continue;
            }
            if (!data.second || !data.second->extraLists) {
                continue;
            }
            for (auto* xl : *data.second->extraLists) {
                if (!xl || !xl->HasType(RE::ExtraDataType::kEnchantment)) {
                    continue;
                }
                if (xl->HasType(RE::ExtraDataType::kAliasInstanceArray)) {
                    continue;  // m54: quest-held instance (e.g. a quest's player-enchanted sword) — never convert
                }
                auto* xid = xl->GetByType<RE::ExtraUniqueID>();
                bool  ours = false;
                for (int s = 0; xid && s < kMaxSockets; ++s) {
                    if (g_sockets.contains(MakeKey(obj->GetFormID(), xid->uniqueID,
                                                   static_cast<std::uint8_t>(s)))) {
                        ours = true;
                        break;
                    }
                }
                if (!ours) {
                    // xp/hooks (post-load sweep only — Fable review): reclaim banked
                    // XP a stranded record would otherwise lose to the L1/xp0 restamp.
                    const bool hadUid = xid != nullptr;
                    // Case B's MEO gate must be read BEFORE convert — after it, the
                    // enchant is MEO-built by construction and the gate is vacuous. A
                    // genuine vanilla-table enchant (uid-less FF) must NOT let a
                    // subset-family stranded MEO record graft onto it (Fable NEW-1
                    // cross-instance steal). Only a MEO-built enchant that lost its
                    // uid node (§1 TRAP 2) is a legitimate transplant target.
                    auto* xePre = xl->GetByType<RE::ExtraEnchantment>();
                    const bool wasMeo = xePre && xePre->enchantment &&
                                        IsMEOBuiltEnchant(xePre->enchantment);
                    if (g_postLoadSweep && hadUid &&
                        TryAdoptStrandedSocketRecord(actor, obj, xl)) {
                        break;  // case A: re-keyed onto the live uid — do NOT convert
                    }
                    const int c = ConvertInstanceEnchant(actor, obj, xl);  // m26: marth's ruling
                    converted += c;
                    if (g_postLoadSweep && !hadUid && wasMeo && c > 0) {
                        // case B (§1 TRAP 2): a MEO enchant whose uid node died; convert
                        // minted a fresh uid at L1/xp0 — restore the stranded XP onto it.
                        TryTransplantStrandedXP(actor, obj, xl);
                    }
                    break;
                }
            }
        }
    }
    const std::uint32_t seed = HashU32(a_holder->GetFormID() ^ 0x4D454F43u);  // 'MEOC'
    const std::uint32_t l2cut = static_cast<std::uint32_t>(g_gemLevel2Chance * 10000.0f);
    for (const auto& hit : hits) {
        a_holder->RemoveItem(hit.old, hit.count, RE::ITEM_REMOVE_REASON::kRemove,
                             nullptr, nullptr);
        for (std::int32_t i = 0; i < hit.count; ++i) {
            const std::uint32_t hi =
                HashU32(seed ^ hit.old->GetFormID() ^ static_cast<std::uint32_t>(i));
            // singleLevel families have no level II — rolling one minted a
            // record whose gem form doesn't exist (the F1b destruction class)
            // and a "Waterbreathing II" name lie.
            const int level = g_gems[hit.tgt->gemIdx].def->singleLevel
                                  ? 1 : ((hi % 10000) < l2cut ? 2 : 1);
            if (actor && !actor->IsDead()) {
                // Living actor (in practice the player): engine pickup flow —
                // PickUpObject CONSUMES the placeholder ref, so its own
                // extraList travels with it correctly. m34c/m17b: stamp
                // ownership ONLY for the player's own place-and-pickup (guards
                // read an unowned pickup near them as theft); enemy/vendor loot
                // stays unowned.
                auto ref = a_holder->PlaceObjectAtMe(hit.tgt->base, false);
                if (!ref) {
                    spdlog::error("[convert] PlaceObjectAtMe failed for '{}' — plain base given",
                                  hit.tgt->base->GetName());
                    a_holder->AddObjectToContainer(hit.tgt->base, nullptr, 1, nullptr);
                    continue;
                }
                auto& xl = ref->extraList;
                if (actor->IsPlayerRef()) {
                    xl.SetOwner(actor->GetActorBase());
                }
                const std::uint16_t phUid =
                    StampInstance(hit.tgt->base, &xl, hit.tgt->gemIdx, level);
                // m51 F-A1: PickUpObject can decline (mid-attach actor, 3D not
                // loaded, engine refusal) and it fails SILENTLY. Unverified, that
                // leaves the stamped placeholder standing in the world — the m44
                // visible-duplicate class — while the player's item is gone. Count
                // before/after; on refusal reap the placeholder and re-mint through
                // the m47 container path (its own heap list — never the ref's
                // interior list, which the ref still owns).
                // Sum the QUANTITY, not the map size: an actor already holding one
                // of that base keeps size()==1 whether the pickup landed or not.
                auto held = [&] {
                    std::int32_t n = 0;
                    for (auto& [obj, cnt] : actor->GetInventoryCounts(
                             [&](RE::TESBoundObject& o) { return &o == hit.tgt->base; })) {
                        n += cnt;
                    }
                    return n;
                };
                const auto before = held();
                actor->PickUpObject(ref.get(), 1, false, false);
                // F6 belt: demand two independent signals before re-granting —
                // count unmoved AND the ref still alive. If the ref IS gone but
                // the count didn't move, something consumed it; re-adding would
                // double-grant, so log and leave it.
                if (held() == before && !ref->IsDeleted()) {
                    spdlog::warn("[convert] PickUpObject refused '{}' on {:08X} — reaping the "
                                 "placeholder and adding directly (no world duplicate)",
                                 hit.tgt->base->GetName(), actor->GetFormID());
                    // F4: the placeholder's stamp already WROTE a socket record.
                    // Reaping the ref without erasing it strands a record keyed to
                    // a uid nothing carries — m49's ratchet fodder, and it would
                    // then take part in every future rekey disambiguation.
                    if (phUid) {
                        for (int s = 0; s < kMaxSockets; ++s) {
                            g_sockets.erase(MakeKey(hit.tgt->base->GetFormID(), phUid,
                                                    static_cast<std::uint8_t>(s)));
                        }
                    }
                    ref->Disable();
                    ref->SetDelete(true);
                    if (auto* xl2 = MakeEngineXList()) {
                        StampInstance(hit.tgt->base, xl2, hit.tgt->gemIdx, level);
                        actor->AddObjectToContainer(hit.tgt->base, xl2, 1, nullptr);
                    } else {
                        actor->AddObjectToContainer(hit.tgt->base, nullptr, 1, nullptr);
                    }
                }
            } else {
                // m47 (issue #2 — replaces the m44 placeholder+reap): corpse or
                // container. NO world ref at all. m44 handed the engine
                // `&ref->extraList` (an interior pointer into the placeholder
                // TESObjectREFR) then deleted the ref — but AddObjectToContainer
                // LINKS that pointer into the container entry (no copy, proven at
                // disasm, 1.6.1170 worker id 16053 +0x484), so the reap freed a
                // list the entry still owned. The dangling list rode looted/
                // bought gear into the player's inventory and any inventory walk
                // (Requiem worn-keyword re-eval, savegame serialize, item
                // destroy) detonated it — a torn 0x2 pointer AV at an engine
                // offset with MEO nowhere on the stack. Fix: mint on a heap list
                // the entry OWNS (engine ctor, MakeEngineXList), no ref.
                auto* xl = MakeEngineXList();
                if (!xl) {
                    a_holder->AddObjectToContainer(hit.tgt->base, nullptr, 1, nullptr);
                    continue;
                }
                StampInstance(hit.tgt->base, xl, hit.tgt->gemIdx, level);
                a_holder->AddObjectToContainer(hit.tgt->base, xl, 1, nullptr);
            }
            ++converted;
        }
        // The list picked this enemy to fight with an enchanted weapon; the
        // converted gem stays worn and ACTIVE (marth's ruling).
        if (actor && !actor->IsDead() && hit.worn) {  // m42: a corpse doesn't wear / re-equip
            RE::ActorEquipManager::GetSingleton()->EquipObject(
                actor, hit.tgt->base, nullptr, 1, nullptr, false, false, false, true);
            OpenEnchHumMuteWindow(3000);  // [snd] silence this NPC's enchant hum this sweep
            if (auto* wxl = FindWornXListFor(actor, hit.tgt->base)) {
                ApplyWornAbility(actor, hit.tgt->base, wxl, hit.left);
            }
        }
        spdlog::info("[convert] {:08X} '{}'{}: '{}' x{} -> '{}' + {} gem",
                     a_holder->GetFormID(), a_holder->GetName(), actor ? "" : " (container)",
                     hit.old->GetName(), hit.count, hit.tgt->base->GetName(),
                     GemName(g_gems[hit.tgt->gemIdx]));
    }
    if (!actor && converted > 0) {  // m37: vendor/container sweeps self-diagnose now
        spdlog::info("[convert] container {:08X} '{}': {} item(s) converted",
                     a_holder->GetFormID(), a_holder->GetName(), converted);
    }
    return converted;
}

// m48 (marth-approved scoped m42 exemption): a vendor's PERSONAL inventory —
// LVLI-rolled sellables on the NPC record (LoreRim citizens carry
// LootCitizenPocketsCommon → enchanted-jewelry ladders), shown in the barter
// menu ALONGSIDE the merchant chest — stopped converting when m42 removed the
// living-NPC ConvertInventory sweep. Restore it NARROWLY: unworn vendor
// sellables at trade time only, converted via the m47 container recipe
// (MakeEngineXList → StampInstance → AddObjectToContainer; NO
// PlaceObjectAtMe/PickUpObject/equip — none of m42's worn-actor crash class).
// WORN gear is skipped entirely (it would need the re-equip path m42 hardened
// against). Called only at dialogue-open (StockVendorGems) and the 2-frame-
// deferred barter task — the m19e-safe windows on a fully-loaded, in-dialogue
// vendor. The barter task's sendInvUpdate repaints the display.
int ConvertVendorPersonalStock(RE::Actor* a_vendor) {
    if (!a_vendor || g_convert.empty()) {
        return 0;
    }
    struct Hit {
        RE::TESBoundObject* old;
        const ConvTarget*   tgt;
        std::int32_t        count;
    };
    std::vector<Hit> hits;
    for (auto& [obj, data] : a_vendor->GetInventory()) {
        auto it = g_convert.find(obj->GetFormID());
        if (it == g_convert.end() || data.first <= 0) {
            continue;
        }
        if (data.second && data.second->IsWorn()) {
            continue;  // worn gear needs the re-equip path (m42 crash class) — skip
        }
        hits.push_back({ obj, &it->second, data.first });
    }
    if (hits.empty()) {
        return 0;
    }
    OpenEnchHumMuteWindow(4000);  // [snd] m41: enchant BUILDS are a hum source
                                  // even with no equip — mirror ConvertInventory's
                                  // container-sweep mute (a vendor conversion at
                                  // dialogue/barter open would otherwise play the SFX)
    const std::uint32_t seed = HashU32(a_vendor->GetFormID() ^ 0x4D454F56u);  // 'MEOV'
    const std::uint32_t l2cut = static_cast<std::uint32_t>(g_gemLevel2Chance * 10000.0f);
    int converted = 0;
    for (const auto& hit : hits) {
        a_vendor->RemoveItem(hit.old, hit.count, RE::ITEM_REMOVE_REASON::kRemove,
                             nullptr, nullptr);
        for (std::int32_t i = 0; i < hit.count; ++i) {
            const std::uint32_t hi =
                HashU32(seed ^ hit.old->GetFormID() ^ static_cast<std::uint32_t>(i));
            const int level = g_gems[hit.tgt->gemIdx].def->singleLevel
                                  ? 1 : ((hi % 10000) < l2cut ? 2 : 1);
            auto* xl = MakeEngineXList();
            if (!xl) {
                a_vendor->AddObjectToContainer(hit.tgt->base, nullptr, 1, nullptr);
                continue;
            }
            StampInstance(hit.tgt->base, xl, hit.tgt->gemIdx, level);
            a_vendor->AddObjectToContainer(hit.tgt->base, xl, 1, nullptr);
            ++converted;
        }
        spdlog::info("[convert] {:08X} '{}' (vendor-personal): '{}' x{} -> '{}' + {} gem",
                     a_vendor->GetFormID(), a_vendor->GetName(), hit.old->GetName(),
                     hit.count, hit.tgt->base->GetName(), GemName(g_gems[hit.tgt->gemIdx]));
    }
    return converted;
}

// m26 (marth: an enchanted name floating over a world item until pickup
// "is jarring"): loose world refs of convertible generics swap IN PLACE at
// cell attach — but only disposable clutter. Persistent and quest-aliased
// refs are exactly the ones scripts point at, so they keep converting on
// pickup (ContainerSink) instead of being replace-and-deleted here.
// m52: strip a loose world item to plain (toggle OFF). Same base-swap-with-
// placement as ConvertWorldRef, same deferrals, minus the gem stamp. Kept
// separate so the proven conversion path stays byte-identical.
void StripWorldRef(RE::TESObjectREFR* a_ref, RE::TESBoundObject* a_base, RE::TESBoundObject* a_plain) {
    // Same three deferrals as conversion — a stripped-on-pickup item still ends
    // up plain, just later, and these refs must not be swapped in place.
    if ((a_ref->formFlags & RE::TESObjectREFR::RecordFlags::kPersistent) != 0) return;
    if (a_ref->extraList.GetCount() > 1) return;
    if (a_ref->extraList.HasType(RE::ExtraDataType::kAliasInstanceArray)) return;
    if (a_ref->extraList.HasType(RE::ExtraDataType::kEnchantment)) return;  // don't destroy an instance enchant
    auto* node3D = a_ref->Get3D();
    if (!node3D) return;  // no visible spot — strips on pickup instead
    const RE::NiPoint3 visiblePos = node3D->world.translate;
    const RE::NiPoint3 shelfAngle = a_ref->data.angle;
    RE::TESForm* const  owner     = a_ref->GetOwner();
    const RE::FormID    srcID     = a_ref->GetFormID();
    auto newRef = a_ref->PlaceObjectAtMe(a_plain, false);
    if (!newRef) return;
    a_ref->Disable();
    a_ref->SetDelete(true);
    if (owner) newRef->extraList.SetOwner(owner);
    newRef->data.angle = shelfAngle;
    newRef->SetPosition(visiblePos);
    spdlog::info("[strip] world ref {:08X} '{}' -> '{}' (uncovered, toggle off)",
                 srcID, a_base->GetName(), a_plain->GetName());
}

void ConvertWorldRef(RE::TESObjectREFR* a_ref) {
    if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted()) {
        return;
    }
    auto* base = a_ref->GetBaseObject();
    if (!base) {
        return;
    }
    auto it = g_convert.find(base->GetFormID());
    if (it == g_convert.end()) {
        // m52: not convertible — strip to plain if tagged uncovered and OFF.
        if (!g_allowUncoveredGenerics) {
            auto su = g_stripUncovered.find(base->GetFormID());
            if (su != g_stripUncovered.end()) StripWorldRef(a_ref, base, su->second);
        }
        return;
    }
    // m36f (Fable): these three deferrals are BY DESIGN — the item still converts,
    // just on pickup, not on the shelf. Logging the reason makes "it's not
    // converting!" reports self-diagnosing (the item is convertible, deferred).
    if ((a_ref->formFlags & RE::TESObjectREFR::RecordFlags::kPersistent) != 0) {
        spdlog::info("[convert-defer] '{}' {:08X} persistent world ref — converts on pickup",
                     base->GetName(), a_ref->GetFormID());
        return;  // scripts/quests may hold this exact ref
    }
    if (a_ref->extraList.GetCount() > 1) {
        spdlog::info("[convert-defer] '{}' {:08X} stacked pile x{} — converts per-unit on pickup",
                     base->GetName(), a_ref->GetFormID(), a_ref->extraList.GetCount());
        return;  // m35: a stacked world pile — PlaceObjectAtMe makes only one,
                 // so converting in place would destroy the rest. Let it convert
                 // per-unit on pickup via the container sink instead.
    }
    if (a_ref->extraList.HasType(RE::ExtraDataType::kAliasInstanceArray)) {
        spdlog::info("[convert-defer] '{}' {:08X} quest-aliased — left as-is (m54: also after pickup)",
                     base->GetName(), a_ref->GetFormID());
        return;  // quest-aliased — same caution
    }
    // m43 (Fable): PlaceObjectAtMe places the replacement at GetPosition() ==
    // data.location — the editor-authored spot. A loose weapon the author embedded
    // in a shelf/table and let havok settle upward at runtime has a data.location
    // that is still the sunken authored value (not rewritten until cell unload),
    // so the replacement lands UNDER THE FLOOR. Snap it to the CURRENT VISIBLE
    // position: the loaded 3D node's world.translate. If the 3D isn't up yet,
    // there's no visible spot to match — defer to the pickup path like the others.
    auto* node3D = a_ref->Get3D();
    if (!node3D) {
        spdlog::info("[convert-defer] '{}' {:08X} 3D not loaded — converts on pickup",
                     base->GetName(), a_ref->GetFormID());
        return;
    }
    // Capture everything we need from the original BEFORE any teardown: its visible
    // spot, shelf pose, owner (theft semantics), and FormID (level RNG stays keyed
    // to the original, so the swap is deterministic).
    const RE::NiPoint3 visiblePos = node3D->world.translate;
    const RE::NiPoint3 shelfAngle = a_ref->data.angle;
    RE::TESForm* const  owner     = a_ref->GetOwner();
    const RE::FormID    srcID     = a_ref->GetFormID();

    // PlaceObjectAtMe reads the original's cell/worldspace, so the original must
    // still be live here.
    auto newRef = a_ref->PlaceObjectAtMe(it->second.base, false);
    if (!newRef) {
        return;
    }
    // m43 (marth): remove the original's collision BEFORE the replacement settles
    // onto the same spot — otherwise two havok bodies share the point and one gets
    // ejected (right back under the floor). newRef has no live havok this tick (its
    // 3D streams in over the next frame or two), so by the time it settles the
    // original is already gone and it drops into empty space. Disable AFTER
    // PlaceObjectAtMe (which needed the original) but BEFORE SetPosition.
    a_ref->Disable();
    a_ref->SetDelete(true);

    if (owner) {
        newRef->extraList.SetOwner(owner);  // pickup keeps the same theft semantics
    }
    const std::uint32_t h = HashU32(srcID ^ 0x4D454F57u);
    const int level =  // singleLevel: no level II exists (see ConvertInventory note)
        g_gems[it->second.gemIdx].def->singleLevel
            ? 1
            : ((h % 10000) < static_cast<std::uint32_t>(g_gemLevel2Chance * 10000.0f) ? 2 : 1);
    StampInstance(it->second.base, &newRef->extraList, it->second.gemIdx, level);
    newRef->data.angle = shelfAngle;  // keep the shelf pose
    newRef->SetPosition(visiblePos);  // land where the player saw it, into now-vacated space
    spdlog::info("[convert] world ref {:08X} '{}' -> '{}' + {} gem",
                 srcID, base->GetName(), it->second.base->GetName(),
                 GemName(g_gems[it->second.gemIdx]));
}

void MaybeStampNPCGear(RE::Actor* a_actor) {
    if (!a_actor || g_npcSocketChance <= 0.0f || !g_kwNPC || a_actor->IsPlayerRef() ||
        a_actor->IsPlayerTeammate() || a_actor->IsDead()) {
        return;
    }
    auto* race = a_actor->GetRace();
    if (!race || !race->HasKeyword(g_kwNPC)) {
        return;  // humanoids only — creatures don't wear gear
    }
    // m19e: ENEMY classes only (marth) — civilians are Unaggressive (0);
    // bandits/Forsworn/raiders are Aggressive+ (>=1). Base AV, not current.
    if (auto* avo = a_actor->AsActorValueOwner();
        !avo || avo->GetBaseActorValue(RE::ActorValue::kAggression) < 1.0f) {
        return;
    }
    const std::uint32_t h = HashU32(a_actor->GetFormID() ^ 0x4D454F32u);  // 'MEO2'
    if ((h % 10000) / 10000.0f >= g_npcSocketChance) {
        return;
    }
    auto* changes = a_actor->GetInventoryChanges();
    if (!changes || !changes->entryList) {
        return;
    }
    struct Cand { RE::TESBoundObject* base; RE::ExtraDataList* xl; bool armor; bool left; };
    std::vector<Cand> cands;
    for (auto* entry : *changes->entryList) {
        if (!entry || !entry->object || !entry->extraLists) {
            continue;
        }
        const bool isW = entry->object->Is(RE::FormType::Weapon);
        const bool isA = entry->object->Is(RE::FormType::Armor);
        if (!isW && !isA) {
            continue;
        }
        for (auto* xl : *entry->extraLists) {
            if (!xl || !IsWornXList(xl)) {
                continue;
            }
            if (auto* xid = xl->GetByType<RE::ExtraUniqueID>()) {
                for (int s = 0; s < kMaxSockets; ++s) {
                    if (g_sockets.contains(MakeKey(entry->object->GetFormID(), xid->uniqueID,
                                                   static_cast<std::uint8_t>(s)))) {
                        return;  // already blessed (re-attach after a save)
                    }
                }
            }
            if (xl->HasType(RE::ExtraDataType::kEnchantment)) {
                continue;  // foreign enchant
            }
            if (isW && !IsSocketableWeaponBase(entry->object->As<RE::TESObjectWEAP>())) {
                continue;
            }
            if (isA && !IsSocketableArmorBase(entry->object->As<RE::TESObjectARMO>())) {
                continue;
            }
            cands.push_back({ entry->object, xl, isA,
                              xl->HasType(RE::ExtraDataType::kWornLeft) });
        }
    }
    if (cands.empty()) {
        return;
    }
    const auto& c = cands[HashU32(h ^ 0xC0FFEEu) % cands.size()];
    const int   arch = static_cast<int>(DetectArchetype(a_actor));
    const auto& pool = g_npcPool[arch][c.armor ? 1 : 0];
    if (pool.empty()) {
        return;
    }
    const int gemIdx = pool[HashU32(h ^ 0xBEEF5A5Au) % pool.size()];
    const std::uint32_t l2cut = static_cast<std::uint32_t>(g_gemLevel2Chance * 10000.0f);
    const int level = (HashU32(h ^ 0x22222222u) % 10000) < l2cut ? 2 : 1;
    // build-B1: pass the NPC as owner so the player-only 2-of-a-kind cap does NOT
    // strip this worn enchant (a nullptr owner made applyCap fire, stripping the
    // gem and orphaning its record — the m19 "enemies spawn socketed" no-op).
    if (StampInstance(c.base, c.xl, gemIdx, level, 0, 0.0f, a_actor)) {
        ApplyWornAbility(a_actor, c.base, c.xl, c.left);  // live on the enemy
        static constexpr const char* kArchNames[] = { "warrior", "mage", "rogue", "undead" };
        spdlog::info("[npc] {:08X} '{}' ({}) spawns with {} {} on {}", a_actor->GetFormID(),
                     a_actor->GetName(), kArchNames[arch], GemName(g_gems[gemIdx]),
                     meo::kRoman[level - 1], c.base->GetName());
    }
}

// m19: enemy gems STAY IN THE GEAR (marth 2026-07-09) — the corpse's socketed
// item is itself the loot; loose corpse gems (fGemDropChance) are a separate
// pool. That makes the §1 uid-rewrite trap unavoidable: any container
// transfer (corpse->player loot, buying, chests) REWRITES ExtraUniqueID and
// would orphan the socket record. This re-key keeps the record alive: on a
// transfer of a base we have records for, find the arriving orphan xList
// (enchanted, record-less) in the new container and the stranded record
// (uid now in neither container), and move the record to the new uid. The
// event's uniqueID field is used as a hint for BOTH possible semantics
// (old-side or new-side uid — unproven which; the [rekey] log line will
// settle it in-game). Ambiguous multi-instance transfers log and skip
// (no corruption — worst case one orphaned instance, the pre-m19 status quo).
void RekeyTransferredSockets(RE::FormID a_base, RE::FormID a_oldC, RE::FormID a_newC,
                             std::uint16_t a_evUid) {
    auto* newRef = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_newC);
    auto* oldRef = a_oldC ? RE::TESForm::LookupByID<RE::TESObjectREFR>(a_oldC) : nullptr;
    if (!newRef) {
        return;
    }
    using UidXl = std::pair<std::uint16_t, RE::ExtraDataList*>;
    auto collect = [a_base](RE::TESObjectREFR* r, std::vector<UidXl>& out) {
        auto* ch = r ? r->GetInventoryChanges() : nullptr;
        if (!ch || !ch->entryList) {
            return;
        }
        for (auto* e : *ch->entryList) {
            if (!e || !e->object || e->object->GetFormID() != a_base || !e->extraLists) {
                continue;
            }
            for (auto* xl : *e->extraLists) {
                if (xl) {
                    if (auto* xid = xl->GetByType<RE::ExtraUniqueID>()) {
                        out.emplace_back(xid->uniqueID, xl);
                    }
                }
            }
        }
    };
    std::vector<UidXl> inNew, inOld;
    collect(newRef, inNew);
    collect(oldRef, inOld);
    auto hasRecord = [a_base](std::uint16_t uid) {
        for (int s = 0; s < kMaxSockets; ++s) {
            if (g_sockets.contains(MakeKey(a_base, uid, static_cast<std::uint8_t>(s)))) {
                return true;
            }
        }
        return false;
    };
    // Arriving orphans: enchanted instances in the NEW container with no record.
    std::vector<UidXl> orphans;
    for (auto& [uid, xl] : inNew) {
        if (!hasRecord(uid) && xl->HasType(RE::ExtraDataType::kEnchantment)) {
            orphans.emplace_back(uid, xl);
        }
    }
    if (orphans.empty()) {
        return;
    }
    // Stranded records: a record uid now present in NEITHER container.
    auto uidPresent = [&](std::uint16_t uid) {
        for (auto& [u, xl] : inNew) { if (u == uid) return true; }
        for (auto& [u, xl] : inOld) { if (u == uid) return true; }
        return false;
    };
    std::vector<std::uint16_t> stranded;
    for (auto& [key, rec] : g_sockets) {
        if (static_cast<RE::FormID>(key >> 24) != a_base) {
            continue;
        }
        const auto uid = static_cast<std::uint16_t>((key >> 8) & 0xFFFF);
        if (!uidPresent(uid) &&
            std::find(stranded.begin(), stranded.end(), uid) == stranded.end()) {
            stranded.push_back(uid);
        }
    }
    if (stranded.empty()) {
        return;
    }
    // Resolve the ARRIVING orphan FIRST (m49): its MEO-built enchant is what
    // lets us disambiguate an ambiguous stranded set by family signature below.
    RE::ExtraDataList* toXl = nullptr;
    std::uint16_t      toUid = 0;
    for (auto& [uid, xl] : orphans) {
        if (uid == a_evUid) {  // event uid named the NEW (arriving) side
            toXl = xl;
            toUid = uid;
        }
    }
    if (!toXl && orphans.size() == 1) {
        toXl = orphans[0].second;
        toUid = orphans[0].first;
    }
    if (!toXl) {
        spdlog::warn("[rekey] {:08X}: ambiguous ({} orphans, evUid={}) — skipped",
                     a_base, orphans.size(), a_evUid);
        return;
    }

    // m51: the family-signature check must guard EVERY adoption path, not just
    // the ambiguous one. m49 only ran it when >1 records were stranded; the
    // COMMON case (evUid names a side, or exactly one stranded + one orphan)
    // adopted with NO verification at all — and the collection predicate can't
    // tell a MEO orphan from a foreign enchanted instance (both are "enchanted,
    // record-less"). Concrete corruption that allowed: player has one stranded
    // record for a base, an enchantment-transfer mod (EDU-class) injects onto
    // ANOTHER item of that same base, a container transfer adopts our record
    // onto THEIR item, and the next rebuild overwrites their enchant with the
    // gem. Hoisted here so both the veto and the disambiguation share it.
    std::vector<const RE::EffectSetting*> enchFx;
    if (auto* xe = toXl->GetByType<RE::ExtraEnchantment>(); xe && xe->enchantment) {
        for (auto* eff : xe->enchantment->effects) {
            if (eff && eff->baseEffect) {
                enchFx.push_back(eff->baseEffect);
            }
        }
    }
    // Does this record set have anything we can vouch on? (all-support or
    // disabled-family records have no mgef to compare — see below)
    auto recordCheckable = [&](std::uint16_t uid) {
        for (int s = 0; s < kMaxSockets; ++s) {
            auto it = g_sockets.find(MakeKey(a_base, uid, static_cast<std::uint8_t>(s)));
            if (it == g_sockets.end()) {
                continue;
            }
            auto gi = g_gemByGid.find(it->second.gid);
            if (gi != g_gemByGid.end() && g_gems[gi->second].mgef) {
                return true;
            }
        }
        return false;
    };
    auto recordMatches = [&](std::uint16_t uid) {
        bool anyChecked = false;
        for (int s = 0; s < kMaxSockets; ++s) {
            auto it = g_sockets.find(MakeKey(a_base, uid, static_cast<std::uint8_t>(s)));
            if (it == g_sockets.end()) {
                continue;
            }
            auto gi = g_gemByGid.find(it->second.gid);
            if (gi == g_gemByGid.end()) {
                return false;  // unknown gem — can't vouch
            }
            const auto& rg = g_gems[gi->second];
            if (!rg.mgef) {
                continue;  // support gem (no mgef of its own) — excluded
            }
            anyChecked = true;
            bool inEnch = false;
            for (auto* fx : enchFx) {
                if (MgefInGemFamily(rg, fx)) {  // xp/hooks: base OR ranked variant (never rider)
                    inEnch = true;
                    break;
                }
            }
            if (!inEnch) {
                return false;  // this record's family isn't in the arriving enchant
            }
        }
        return anyChecked;  // every non-support slot matched, and there was one
    };

    std::uint16_t fromUid = 0;
    if (std::find(stranded.begin(), stranded.end(), a_evUid) != stranded.end()) {
        fromUid = a_evUid;  // event uid named the OLD (stranded) side
    } else if (stranded.size() == 1) {
        fromUid = stranded[0];
    } else {
        // m49: >1 stranded records for this base. One prior orphan poisons EVERY
        // later transfer of the base — the uid ambiguity is a permanent ratchet
        // (marth's field case: an ancient fortifystamina orphan + a bought
        // resistshock boots → skip forever, gem invisible). Disambiguate by
        // family SIGNATURE: the arriving orphan's created enchant names its gem
        // families, so the true source is the stranded record whose gem mgef(s)
        // ALL appear in that enchant. Mis-assignment stays impossible — 0 or >1
        // survivors falls back to the safe skip (§1 doctrine).
        std::vector<std::uint16_t> cand;
        for (auto u : stranded) {
            if (recordMatches(u)) {
                cand.push_back(u);
            }
        }
        if (cand.size() == 1) {
            fromUid = cand[0];
            spdlog::info("[rekey] {:08X}: {} stranded disambiguated by family signature -> uid {}",
                         a_base, stranded.size(), fromUid);
        } else {
            spdlog::warn("[rekey] {:08X}: ambiguous ({} stranded, {} sig-match, evUid={}) — skipped",
                         a_base, stranded.size(), cand.size(), a_evUid);
            return;
        }
    }
    // m51 VETO on the unambiguous paths too: only adopt when the arriving
    // instance's enchant actually contains this record's gem families. When the
    // record set has nothing checkable (all-support, or a family disabled by a
    // missing master) we keep the old permissive behaviour rather than strand a
    // legitimate transfer — the veto can only ever REFUSE a mismatch it can see.
    if (recordCheckable(fromUid) && !recordMatches(fromUid)) {
        spdlog::warn("[rekey] {:08X}: uid {} rejected — arriving enchant doesn't carry its "
                     "gem famil(ies) (foreign/transferred enchant?) — skipped", a_base, fromUid);
        return;
    }
    if (toUid == fromUid) {
        return;  // same instance — nothing to move
    }
    for (int s = 0; s < kMaxSockets; ++s) {
        auto it = g_sockets.find(MakeKey(a_base, fromUid, static_cast<std::uint8_t>(s)));
        if (it == g_sockets.end()) {
            continue;
        }
        // erase-then-insert: an unordered_map insert can rehash and invalidate `it`
        // (Fable review, 2026-07-28 — latent since m19; safe pattern: RouteGemsToPouch).
        auto rec = std::move(it->second);
        g_sockets.erase(it);
        g_sockets[MakeKey(a_base, toUid, static_cast<std::uint8_t>(s))] = std::move(rec);
    }
    spdlog::info("[rekey] {:08X}: uid {} -> {} (evUid={}; {} orphan(s), {} stranded)",
                 a_base, fromUid, toUid, a_evUid, orphans.size(), stranded.size());
}

// ── m19b: vendors sell loose gems (DESIGN §3 post-strip economy) ──────
// Loose gem MISC items are plain stackables — container-transfer-safe (no §1
// uid concerns). Socketed vendor STOCK is deferred until the container-
// transfer re-key (TESContainerChangedEvent) is proven. Deterministic per
// vendor per game day: per stock item, fVendorGemChance of adding one gem
// (tier-weighted corpse pool), capped at 3; skipped while any MEO gem is
// still in stock (no re-roll stacking on menu reopen).
std::unordered_map<RE::FormID, std::uint32_t> g_vendorStockedDay;  // session-only

void StockVendorGems() {
    if (g_vendorGemChance <= 0.0f || g_corpseGems.empty()) {
        return;
    }
    auto* mtm = RE::MenuTopicManager::GetSingleton();
    auto  speaker = mtm ? mtm->speaker.get() : RE::NiPointer<RE::TESObjectREFR>{};
    auto* vendor = speaker ? speaker->As<RE::Actor>() : nullptr;
    if (!vendor) {
        return;
    }
    RE::TESObjectREFR* target = vendor;  // fallback: vendors sell their own inventory
    if (auto* base = vendor->GetActorBase()) {
        for (auto& fr : base->factions) {
            if (fr.faction && fr.faction->IsVendor() &&
                fr.faction->vendorData.merchantContainer) {
                target = fr.faction->vendorData.merchantContainer;
                break;
            }
        }
    }
    // m23: vendor stock is LVLI-generated in place (no container events),
    // so convert enchanted generics here, at dialogue time.
    ConvertInventory(target);
    // m48: the merchant CHEST is swept above; the vendor's own personal
    // sellables (shown in the barter menu too) need the scoped-exemption sweep.
    // Only when a distinct chest exists — else target==vendor and ConvertInventory
    // already handled the actor.
    if (vendor != target) {
        ConvertVendorPersonalStock(vendor);
    }
    int  itemCount = 0;
    bool hasGem = false;
    for (auto& [obj, data] : target->GetInventory()) {
        if (data.first > 0) {
            ++itemCount;
            if (obj && g_gemByItem.contains(obj->GetFormID())) {
                hasGem = true;
            }
        }
    }
    const auto* cal = RE::Calendar::GetSingleton();
    const std::uint32_t day = cal ? static_cast<std::uint32_t>(cal->GetDaysPassed()) : 0;
    // One stocking per vendor per game day: the session map stops a buy-out ->
    // reopen from re-adding the same deterministic picks; the in-stock check
    // covers fresh sessions mid-cycle.
    if (auto it = g_vendorStockedDay.find(target->GetFormID());
        it != g_vendorStockedDay.end() && it->second == day) {
        return;
    }
    g_vendorStockedDay[target->GetFormID()] = day;
    if (hasGem || itemCount == 0) {
        return;  // this restock cycle already has gem stock
    }
    const std::uint32_t h = HashU32(target->GetFormID() ^ (day * 0x9E3779B9u) ^ 0x4D454F33u);
    const std::uint32_t cut = static_cast<std::uint32_t>(g_vendorGemChance * 10000.0f);
    const std::uint32_t l2cut = static_cast<std::uint32_t>(g_gemLevel2Chance * 10000.0f);
    int added = 0;
    for (int i = 0; i < itemCount && added < 3; ++i) {
        if (HashU32(h ^ static_cast<std::uint32_t>(i)) % 10000 >= cut) {
            continue;
        }
        const int gemIdx = g_corpseGems[HashU32(h ^ 0x900Du ^ static_cast<std::uint32_t>(i)) %
                                        g_corpseGems.size()];
        const int level = (HashU32(h ^ 0x33333333u ^ static_cast<std::uint32_t>(i)) % 10000) <
                          l2cut ? 2 : 1;
        if (auto* gemForm = g_gems[gemIdx].items[level - 1]) {
            target->AddObjectToContainer(gemForm, nullptr, 1, nullptr);
            ++added;
            spdlog::info("[vendor] {:08X} stocks {} {}", target->GetFormID(),
                         GemName(g_gems[gemIdx]), meo::kRoman[level - 1]);
        }
    }
}

// m36i: hand-placed support gems — one guaranteed copy per type at a famous,
// NON-respawning container (Fable-verified Skyrim.esm refs). Dropped once per
// save via the v10 co-save bitmask. Master-00 RefIDs (load-order-stable); a
// null/disabled/deleted ref (a heavy overhaul relocated or emptied it) degrades
// to a silent no-op — those players still get support gems from boss loot.
struct HandPlaced { RE::FormID ref; const char* gid; std::uint8_t bit; };
inline constexpr HandPlaced kHandPlaced[] = {
    { 0x000C8996, "focus",   0x01 },  // Avanchnzel Boilery boss chest (Dwemer / the Lexicon)
    { 0x000CE735, "conduit", 0x02 },  // The Midden — Atronach Forge Offering Box (transmutation; persistent ref)
    { 0x00026B6D, "echo",    0x04 },  // Ustengrav Depths boss chest (Jurgen Windcaller — the Voice)
};

// Place the hand-placed gem into a container ref if it now resolves and hasn't
// been placed. a_onlyRef != 0 restricts to that ref (cell-attach); 0 tries all
// currently-resolvable refs (post-load — catches the persistent Offering Box).
void TryPlaceHandPlaced(RE::FormID a_onlyRef = 0) {
    for (const auto& hp : kHandPlaced) {
        if ((g_handPlacedMask & hp.bit) || (a_onlyRef && a_onlyRef != hp.ref)) {
            continue;
        }
        auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(hp.ref);
        if (!ref || ref->IsDisabled() || ref->IsDeleted()) {
            continue;  // cell not loaded yet, or overhaul removed it — retry later / skip
        }
        auto gi = g_gemByGid.find(hp.gid);
        if (gi == g_gemByGid.end() || !g_gems[gi->second].items[0]) {
            continue;
        }
        ref->AddObjectToContainer(g_gems[gi->second].items[0], nullptr, 1, nullptr);  // tier I
        g_handPlacedMask |= hp.bit;
        spdlog::info("[handplaced] '{}' I placed in container {:08X}", hp.gid, hp.ref);
    }
}

class CellAttachSink : public RE::BSTEventSink<RE::TESCellAttachDetachEvent> {
public:
    static CellAttachSink* GetSingleton() {
        static CellAttachSink singleton;
        return &singleton;
    }
    RE::BSEventNotifyControl ProcessEvent(const RE::TESCellAttachDetachEvent* a_event,
                                          RE::BSTEventSource<RE::TESCellAttachDetachEvent>*) override {
        if (!a_event || !a_event->attached || !a_event->reference) {
            return RE::BSEventNotifyControl::kContinue;
        }
        // m36i: a hand-placed support-gem container just loaded — drop its gem
        // once (the boss chests are temporary refs, resolvable only now).
        const RE::FormID rid = a_event->reference->GetFormID();
        for (const auto& hp : kHandPlaced) {
            if (rid == hp.ref && !(g_handPlacedMask & hp.bit)) {
                SKSE::GetTaskInterface()->AddTask([rid]() { TryPlaceHandPlaced(rid); });
                break;
            }
        }
        if (auto* bo = a_event->reference->GetBaseObject();
            bo && (bo->Is(RE::FormType::Weapon) || bo->Is(RE::FormType::Armor))) {
            const RE::ObjectRefHandle handle = a_event->reference->GetHandle();
            SKSE::GetTaskInterface()->AddTask([handle]() {
                if (auto ref = handle.get()) {
                    auto* b = ref->GetBaseObject();
                    if (b && NeedsSweep(b->GetFormID())) {
                        ConvertWorldRef(ref.get());  // m26: no jarring names on shelves
                    } else if (b && b->Is(RE::FormType::Weapon)) {
                        MaybeStampWorldWeapon(ref.get());
                    }
                }
            });
        } else if (a_event->reference->GetBaseObject() &&
                   a_event->reference->GetBaseObject()->Is(RE::FormType::NPC)) {
            // m19: NPC refs roll a themed worn socket the moment they attach.
            const RE::ObjectRefHandle handle = a_event->reference->GetHandle();
            SKSE::GetTaskInterface()->AddTask([handle]() {
                if (auto ref = handle.get()) {
                    if (auto* actor = ref->As<RE::Actor>()) {
                        // m42 (marth: reduce NPC involvement / harden the border):
                        // NEVER convert a living NPC's existing enchanted gear — that
                        // worn->place->PickUpObject on a half-attached actor is what
                        // crashed (issue #1). MEO only ADDS its own gem to UNENCHANTED
                        // gear here, and only once the actor is fully loaded so no
                        // engine call runs mid-attach. Existing enchants convert on
                        // TRUE death (DeathSink) or when the player loots them.
                        if (actor->Is3DLoaded() && actor->GetActorRuntimeData().currentProcess) {
                            MaybeStampNPCGear(actor);
                        }
                    }
                }
            });
        } else if (a_event->reference->GetBaseObject() &&
                   a_event->reference->GetBaseObject()->Is(RE::FormType::Container)) {
            // m41 (marth): convert a container's enchanted generics when its cell
            // attaches — BEFORE any loot UI reads it. A ContainerMenu-open hook is
            // bypassed by QuickLoot / iEquip (LoreRim ships QuickLoot IE), which read
            // the container into their own panel without opening the vanilla menu;
            // sweeping at cell-attach means EVERY loot UI (vanilla menu, QuickLoot
            // panel, crosshair) shows already-converted content. Static/hand-placed
            // content never fires a TESContainerChangedEvent, so this is its only
            // trigger; lazy/leveled content + pickup stay covered by ContainerSink.
            // Deferred; the hum-mute window opens only if ConvertInventory actually
            // converts (gated there), so empty barrels/urns don't over-mute.
            const RE::ObjectRefHandle handle = a_event->reference->GetHandle();
            SKSE::GetTaskInterface()->AddTask([handle]() {
                auto ref = handle.get();
                if (!ref) {
                    return;
                }
                // Don't force-init InventoryChanges on every container: a bare
                // GetInventory() on a never-opened container makes the engine roll
                // its leveled loot early (a boss chest would lock to the player's
                // level at first CELL ENTRY, not first open) and persists a changes
                // record per barrel/urn in every visited cell. Only pay that when
                // there's actually a hand-placed convertible to catch — the sole
                // content this branch exists for (leveled/lazy + pickup are
                // ContainerSink's job). If the container already has changes (opened
                // before, or a mid-save install), sweep normally — no init cost.
                if (!ref->extraList.HasType(RE::ExtraDataType::kContainerChanges)) {
                    auto* cont = ref->GetBaseObject()
                                     ? ref->GetBaseObject()->As<RE::TESObjectCONT>()
                                     : nullptr;
                    bool staticConvertible = false;
                    if (cont) {
                        cont->ForEachContainerObject([&](RE::ContainerObject& o) {
                            if (o.obj && NeedsSweep(o.obj->GetFormID())) {
                                staticConvertible = true;
                                return RE::BSContainer::ForEachResult::kStop;
                            }
                            return RE::BSContainer::ForEachResult::kContinue;
                        });
                    }
                    if (!staticConvertible) {
                        return;  // nothing static to convert — leave it uninitialized
                    }
                }
                ConvertInventory(ref.get());
            });
        }
        // M3d: the Mentor Gem waits in the Soul Cairn (mid-Dawnguard, between
        // Chasing Echoes and Beyond Death) — granted once when the player
        // arrives. Attach events for Soul Cairn refs gate the check for free.
        if (!g_mentorGranted && g_mentorGem && g_soulCairn &&
            a_event->reference->GetWorldspace() == g_soulCairn) {
            SKSE::GetTaskInterface()->AddTask([]() {
                auto* player = RE::PlayerCharacter::GetSingleton();
                if (g_mentorGranted || !player || player->GetWorldspace() != g_soulCairn) {
                    return;
                }
                g_mentorGranted = true;  // persisted in the co-save (v4)
                player->AddObjectToContainer(g_mentorGem, nullptr, 1, nullptr);
                Notify("A resonance among the souls draws to you... a Mentor Gem joins your pouch.");
                spdlog::info("[mentor] granted on Soul Cairn arrival");
            });
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};

class DeathSink : public RE::BSTEventSink<RE::TESDeathEvent> {
public:
    static DeathSink* GetSingleton() {
        static DeathSink singleton;
        return &singleton;
    }
    RE::BSEventNotifyControl ProcessEvent(const RE::TESDeathEvent* a_event,
                                          RE::BSTEventSource<RE::TESDeathEvent>*) override {
        if (!a_event || !a_event->dead || !a_event->actorDying ||
            a_event->actorDying->IsPlayerRef()) {
            return RE::BSEventNotifyControl::kContinue;
        }
        // m42 (marth: convert existing NPC gear ONLY on TRUE death): the living NPC
        // is never converted anymore — do it now, on the corpse. Deferred + a second
        // IsDead() check so a bleedout / defeat-revive (the actor gets back up) is
        // NOT touched. ConvertInventory routes a dead actor through the container
        // path (no PickUpObject / no re-equip) — the fragile engine call that crashed
        // (issue #1) only ever ran on a LIVING actor. Fires for ANY death (killer or
        // not) so every lootable corpse is pre-socketed; the player-loot ContainerSink
        // is the backstop for anything missed.
        {
            const RE::ObjectRefHandle deadVictim = a_event->actorDying->GetHandle();
            SKSE::GetTaskInterface()->AddTask([deadVictim]() {
                if (auto ref = deadVictim.get()) {
                    if (auto* v = ref->As<RE::Actor>(); v && v->IsDead()) {
                        ConvertInventory(v);
                    }
                }
            });
        }
        if (!a_event->actorKiller) {  // the XP/corpse-gem rewards below still need a killer
            return RE::BSEventNotifyControl::kContinue;
        }
        // M3d: player kills AND follower kills (followers feed their own gems).
        auto* killer = a_event->actorKiller->As<RE::Actor>();
        if (!killer || (!killer->IsPlayerRef() && !killer->IsPlayerTeammate())) {
            return RE::BSEventNotifyControl::kContinue;
        }
        // M3d: bosses (location ref type "Boss") and dragons pay fBossXPMult.
        float mult = 1.0f;
        auto* victimRef = a_event->actorDying.get();
        if (auto* xlrt = victimRef->extraList.GetByType<RE::ExtraLocationRefType>();
            g_bossRefType && xlrt && xlrt->locRefType == g_bossRefType) {
            mult = g_bossXPMult;
        } else if (auto* victimActor = victimRef->As<RE::Actor>();
                   g_dragonKeyword && victimActor && victimActor->GetRace() &&
                   victimActor->GetRace()->HasKeyword(g_dragonKeyword)) {
            mult = g_bossXPMult;
        }
        if (mult > 1.0f) {
            spdlog::info("[xp] boss/dragon kill: x{:.0f}", mult);
        }
        const bool                fromPlayer = killer->IsPlayerRef();
        const bool                isBoss = mult > 1.0f;  // m36h: boss/dragon → support-gem roll
        const RE::ObjectRefHandle victim = a_event->actorDying->GetHandle();
        const RE::ObjectRefHandle killerHandle = a_event->actorKiller->GetHandle();
        const float               xp = g_xpPerKill * mult;
        SKSE::GetTaskInterface()->AddTask([victim, killerHandle, xp, fromPlayer, isBoss]() {
            if (auto k = killerHandle.get()) {
                if (auto* killerActor = k->As<RE::Actor>()) {
                    AwardKillXP(killerActor, xp);
                }
            }
            if (fromPlayer) {  // corpse gems stay player-kill only
                AwardFollowerKillShare(xp);  // bug3: share a slice to nearby followers' gems
                if (auto ref = victim.get()) {
                    // m37g (marth: "followers accrue loose gems since forever"): a corpse
                    // gem must NEVER land on a follower. The player downing an own follower
                    // (friendly-fire/AOE) or a defeat/bleedout framework that flags
                    // dead=true then revives would otherwise drop a loot gem the follower
                    // carries back up — accruing every combat. Re-check IsDead() (skip a
                    // downed-then-revived actor, mirroring the ConvertInventory guard above)
                    // and exclude teammates outright.
                    if (auto* v = ref->As<RE::Actor>();
                        v && v->IsDead() && !v->IsPlayerTeammate()) {
                        RollCorpseGem(v);
                        if (isBoss) {  // m36h: rare support gem from boss/dragon loot
                            RollBossSupportGem(v);
                        }
                    }
                }
            }
        });
        return RE::BSEventNotifyControl::kContinue;
    }
};

// m37 (Echo aura): compute an actor's shared Echo payload — scan their WORN armor
// for a linked Echo-support + normal gem pairing and return that gem's effect scaled
// by the Echo tier fraction. Empty (mgef==nullptr) if the actor wears no linked
// Echo-armor. This is the same resolution the old player-only tick did inline (m36),
// now parameterized so ANY group member can be a share SOURCE.
EchoPayload ComputeEchoPayload(RE::Actor* a_actor) {
    EchoPayload out;
    if (!a_actor) {
        return out;
    }
    auto* changes = a_actor->GetInventoryChanges();
    if (!changes || !changes->entryList) {
        return out;
    }
    for (auto* entry : *changes->entryList) {
        if (!entry || !entry->object || !entry->object->Is(RE::FormType::Armor) || !entry->extraLists) {
            continue;
        }
        for (auto* xl : *entry->extraLists) {
            if (!xl || !IsWornXList(xl)) {
                continue;
            }
            auto* xid = xl->GetByType<RE::ExtraUniqueID>();
            if (!xid) {
                continue;
            }
            const ResolvedGem* support = nullptr;
            const ResolvedGem* normal = nullptr;
            int                stier = 1, nlvl = 1;
            for (int s = 0; s < kMaxSockets; ++s) {
                auto it = g_sockets.find(MakeKey(entry->object->GetFormID(), xid->uniqueID,
                                                 static_cast<std::uint8_t>(s)));
                if (it == g_sockets.end()) {
                    continue;
                }
                auto gi = g_gemByGid.find(it->second.gid);
                if (gi == g_gemByGid.end()) {
                    continue;
                }
                if (g_gems[gi->second].def->isSupport) {
                    support = &g_gems[gi->second];
                    stier = std::clamp<int>(it->second.level, 1, 3);
                } else {
                    normal = &g_gems[gi->second];
                    nlvl = it->second.level;
                }
            }
            if (support && support->def->supportType == meo::SupportType::kEcho && normal && normal->mgef) {
                const int   lvIdx = std::clamp<int>(nlvl, 1, 5) - 1;
                const float echoFrac = support->def->tierParam[stier - 1];
                out.mgef = normal->mgefLv[lvIdx];
                // NOTE: g_attuneRank / g_magnitudeMult / GemPerkMult are PLAYER-derived —
                // a follower source's shared magnitude is intentionally scaled by the
                // player's attunement & perks (followers carry none of their own).
                out.mag = GemBaseMag(normal->def, lvIdx) * g_magnitudeMult *
                          (1.0f + 0.05f * g_attuneRank) * GemPerkMult(normal->def) * echoFrac *
                          normal->unitFactor;  // m52c: written into the engine Effect
                out.gid = normal->def->gid;
                return out;  // first linked Echo-armor on this actor wins
            }
        }
    }
    return out;
}

// m37: Echo (armor half) — BIDIRECTIONAL follower-share aura. Any group member
// (player OR a nearby teammate) wearing a linked Echo-armor gem shares that gem's
// effect to every OTHER member — so a follower's Echo now benefits the player, not
// just the reverse. Delivered as a CONSTANT ABILITY via AddSpell (m37b): a
// constant-effect/self armor effect (FortifyCarry etc.) can NOT be applied by a
// fire-and-forget cast — only as an ability. The DLL owns the lifecycle: it
// RemoveSpells the share when the pairing breaks / the recipient stops receiving,
// and re-applies on change. The ability references the real MEO_EchoShare form, so
// saves never hold a runtime form.
//   EFFICIENCY (marth): the expensive inventory scan runs ONLY when g_echoDirty is
// set (a socket/equip change), then the per-source payloads are cached; steady-state
// ticks just re-apply on change — no per-tick scanning, no churn.
//   PHASE B (m37c): a POOL of dedicated ability spells (0x820.., one per recipient,
// N effect slots each) delivers ALL of a recipient's distinct shares at once. Distinct
// forms per recipient mean RemoveSpell reverses exactly that recipient's own effects —
// no cross-talk or wrong-AV reversal. g_echoPoolIdx assigns a stable slot per recipient;
// g_echoApplied holds a signature of the applied share-set so we re-apply only on change.
void EchoFollowerShareTick() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* lists = RE::ProcessLists::GetSingleton();
    if (!player || !lists) {  // pool delivery no longer depends on the legacy 0x809 spell
        return;
    }
    // The nearby group: player + loaded, living teammates. Both share SOURCES and
    // share RECIPIENTS are drawn from this set.
    std::vector<RE::Actor*> group;
    group.reserve(8);
    group.push_back(player);
    for (auto& handle : lists->highActorHandles) {
        auto a = handle.get();
        if (a && a.get() != player && a->IsPlayerTeammate() && !a->IsDead()) {
            group.push_back(a.get());
        }
    }
    // P1: also force a recompute when group MEMBERSHIP changes — a teammate recruited
    // already wearing a linked Echo gem fires no equip/socket event, so nothing else
    // would dirty us (and it also clears stale entries for dismissed sources). Order-
    // independent signature: count + sum + xor of member FormIDs.
    static std::size_t s_lastGroupSig = 0;
    std::uint64_t      idSum = 0, idXor = 0;
    for (auto* a : group) {
        const auto id = a->GetFormID();
        idSum += id;
        idXor ^= id;
    }
    const std::size_t groupSig = (group.size() << 1) ^ idSum ^ (idXor << 17);
    // Capture-and-clear the dirty flag BEFORE scanning so a concurrent off-thread set
    // (equip sink / RebuildInstanceEnchant) survives into the next tick instead of being
    // lost.
    bool dirty = g_echoDirty.exchange(false);
    if (groupSig != s_lastGroupSig) {
        dirty = true;
        s_lastGroupSig = groupSig;
    }
    // Recompute the per-source payload cache only when dirtied (marth: don't scan
    // every tick).
    if (dirty) {
        g_echoPayloads.clear();
        std::string holders;
        for (auto* a : group) {
            auto p = ComputeEchoPayload(a);
            if (p.mgef) {
                if (!holders.empty()) {
                    holders += ",";
                }
                holders += std::string(p.gid);
                g_echoPayloads[a->GetFormID()] = p;
            }
        }
        spdlog::info("[echo-share] cache recompute — {} holder(s) [{}] in a group of {}",
                     g_echoPayloads.size(), holders, group.size());
    }
    // Deliver ALL distinct incoming Echo shares to each recipient as constant abilities
    // (Phase B, m37c). Each recipient gets a DEDICATED pool spell (distinct form => no
    // cross-recipient cross-talk or removal ambiguity), whose up-to-N effect slots carry
    // its shares. Re-apply only when the recipient's share SET changes (signature). A
    // legacy 0x809 ability baked by v1.0.9a is stripped on sight.
    for (auto* tgt : group) {
        const RE::FormID tid = tgt->GetFormID();
        if (g_echoShareSpell && tgt->HasSpell(g_echoShareSpell)) {
            tgt->RemoveSpell(g_echoShareSpell);  // retire the pre-pool single spell
        }
        // Gather this recipient's DISTINCT incoming shares (dedup by MGEF, keep the
        // strongest of a duplicate), ordered by MGEF for a stable signature, capped.
        std::vector<EchoPayload> shares;
        for (auto* src : group) {
            if (src == tgt) {
                continue;
            }
            auto it = g_echoPayloads.find(src->GetFormID());
            if (it == g_echoPayloads.end()) {
                continue;
            }
            const EchoPayload& p = it->second;
            bool merged = false;
            for (auto& e : shares) {
                if (e.mgef == p.mgef) {  // same effect from two holders -> keep strongest
                    if (p.mag > e.mag) {
                        e = p;
                    }
                    merged = true;
                    break;
                }
            }
            if (!merged) {
                shares.push_back(p);
            }
        }
        std::sort(shares.begin(), shares.end(),
                  [](const EchoPayload& a, const EchoPayload& b) { return a.mgef < b.mgef; });
        if (static_cast<int>(shares.size()) > kEchoPoolEffects) {
            shares.resize(kEchoPoolEffects);  // cap (extremely rare: >N distinct shares to one actor)
        }
        std::uint64_t sig = shares.size();
        for (const auto& s : shares) {
            sig = sig * 1099511628211ULL ^ reinterpret_cast<std::uintptr_t>(s.mgef);
            sig = sig * 1099511628211ULL ^ static_cast<std::uint64_t>(std::lround(s.mag * 100.0f));
        }
        auto idxIt = g_echoPoolIdx.find(tid);
        if (shares.empty()) {
            // Nothing to share — release this recipient. Strip ANY pool ability it holds
            // (g_echoPoolIdx is runtime-only, so a slot baked in a prior session may not
            // be the tracked one).
            bool had = false;
            for (int j = 0; j < kEchoPoolSize; ++j) {
                if (g_echoPool[j] && tgt->HasSpell(g_echoPool[j])) {
                    tgt->RemoveSpell(g_echoPool[j]);
                    had = true;
                }
            }
            if (had) {
                spdlog::info("[echo-share] cleared -> {:08X}", tid);
            }
            if (idxIt != g_echoPoolIdx.end()) {
                g_echoPoolIdx.erase(idxIt);
            }
            g_echoApplied.erase(tid);
            continue;
        }
        // Assign a pool slot if this recipient doesn't have one.
        int idx = (idxIt != g_echoPoolIdx.end()) ? idxIt->second : -1;
        if (idx < 0) {
            std::array<bool, kEchoPoolSize> used{};
            for (auto& kv : g_echoPoolIdx) {
                if (kv.second >= 0 && kv.second < kEchoPoolSize) {
                    used[kv.second] = true;
                }
            }
            for (int i = 0; i < kEchoPoolSize; ++i) {
                if (!used[i] && g_echoPool[i]) {
                    idx = i;
                    break;
                }
            }
            if (idx < 0) {
                spdlog::warn("[echo-share] pool exhausted ({} slots) — {:08X} not served", kEchoPoolSize, tid);
                continue;
            }
            g_echoPoolIdx[tid] = idx;
        }
        auto* spell = g_echoPool[idx];
        if (!spell || spell->effects.size() == 0) {
            continue;
        }
        auto applied = g_echoApplied.find(tid);
        if (applied != g_echoApplied.end() && applied->second == sig && tgt->HasSpell(spell)) {
            continue;  // share set unchanged
        }
        // Strip any OTHER pool ability the recipient carries (a different slot baked in a
        // prior session) so it only ever holds its assigned one.
        for (int j = 0; j < kEchoPoolSize; ++j) {
            if (j != idx && g_echoPool[j] && tgt->HasSpell(g_echoPool[j])) {
                tgt->RemoveSpell(g_echoPool[j]);
            }
        }
        // (Re)apply: strip, write all N slots (shares, then inert), add. Distinct form
        // per recipient => RemoveSpell reverses exactly this recipient's own effects.
        if (tgt->HasSpell(spell)) {
            tgt->RemoveSpell(spell);
        }
        const std::size_t n = spell->effects.size();
        for (std::size_t j = 0; j < n; ++j) {
            auto* e = spell->effects[j];
            if (!e) {
                continue;
            }
            if (j < shares.size()) {
                e->baseEffect = shares[j].mgef;
                e->effectItem.magnitude = shares[j].mag;
            } else {
                if (g_markerSelfMgef) {
                    e->baseEffect = g_markerSelfMgef;  // inert filler (not a stale share)
                }
                e->effectItem.magnitude = 0.0f;
            }
            e->effectItem.area = 0;
            e->effectItem.duration = 0;  // constant ability
        }
        tgt->AddSpell(spell);
        g_echoApplied[tid] = sig;
        std::string gids;
        for (const auto& s : shares) {
            gids += (gids.empty() ? "" : "+") + std::string(s.gid);
        }
        spdlog::info("[echo-share] applied [{}] ({} eff) via pool#{} -> {:08X}",
                     gids, shares.size(), idx, tid);
    }
}

// m37: any equip/unequip on the player or a teammate can change who wears a linked
// Echo-armor — flag the cache for recompute (cheap: just a bool; the scan waits for
// the next heartbeat). Gated to the group so crowd NPC equips don't churn it.
class EchoEquipSink : public RE::BSTEventSink<RE::TESEquipEvent> {
public:
    static EchoEquipSink* GetSingleton() {
        static EchoEquipSink singleton;
        return &singleton;
    }
    RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent* a_event,
                                          RE::BSTEventSource<RE::TESEquipEvent>*) override {
        if (a_event && a_event->actor) {
            auto* a = a_event->actor->As<RE::Actor>();
            auto* pl = RE::PlayerCharacter::GetSingleton();
            if (a && pl && (a == pl || a->IsPlayerTeammate())) {
                g_echoDirty = true;
            }
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};

// Heartbeat: drives EchoFollowerShareTick on the main thread every 8s. Started
// once at data-load; harmless at the main menu (the tick no-ops with no player).
void StartEchoHeartbeat() {
    static std::atomic<bool> started{ false };
    if (started.exchange(true)) {
        return;
    }
    std::thread([]() {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(8));
            SKSE::GetTaskInterface()->AddTask([]() { EchoFollowerShareTick(); });
        }
    }).detach();
}

// m36: Echo (weapon half) — a linked elemental gem's on-hit effect bursts in an
// area. The enchant `area` field does nothing on a weapon (contact delivery), so
// the AoE is delivered here: on a player weapon hit, re-cast that weapon's own
// enchantment on nearby hostiles within a tier-scaled radius. Casting applies
// magic (no weapon swing), so it cannot re-enter this hit event.
class HitSink : public RE::BSTEventSink<RE::TESHitEvent> {
public:
    static HitSink* GetSingleton() {
        static HitSink singleton;
        return &singleton;
    }
    RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent* a_event,
                                          RE::BSTEventSource<RE::TESHitEvent>*) override {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!a_event || !player || !a_event->cause || a_event->cause.get() != player) {
            return RE::BSEventNotifyControl::kContinue;  // player weapon hits only (for now)
        }
        auto* victim = a_event->target ? a_event->target->As<RE::Actor>() : nullptr;
        if (!victim || victim->IsDead()) {
            return RE::BSEventNotifyControl::kContinue;
        }
        // Is the weapon that struck (a_event->source) Echo-linked to an elemental
        // gem? If so, capture its enchant to re-cast and the tier radius.
        RE::EnchantmentItem* ench = nullptr;
        float                radius = 0.0f;
        auto* changes = player->GetInventoryChanges();
        if (changes && changes->entryList) {
            for (auto* entry : *changes->entryList) {
                if (ench || !entry || !entry->object ||
                    entry->object->GetFormID() != a_event->source ||
                    !entry->object->Is(RE::FormType::Weapon) || !entry->extraLists) {
                    continue;
                }
                for (auto* xl : *entry->extraLists) {
                    if (!xl || !IsWornXList(xl)) {
                        continue;
                    }
                    auto* xid = xl->GetByType<RE::ExtraUniqueID>();
                    if (!xid) {
                        continue;
                    }
                    const ResolvedGem* support = nullptr;
                    const ResolvedGem* normal = nullptr;
                    int                stier = 1;
                    for (int s = 0; s < kMaxSockets; ++s) {
                        auto it = g_sockets.find(MakeKey(a_event->source, xid->uniqueID,
                                                         static_cast<std::uint8_t>(s)));
                        if (it == g_sockets.end()) {
                            continue;
                        }
                        auto gi = g_gemByGid.find(it->second.gid);
                        if (gi == g_gemByGid.end()) {
                            continue;
                        }
                        if (g_gems[gi->second].def->isSupport) {
                            support = &g_gems[gi->second];
                            stier = std::clamp<int>(it->second.level, 1, 3);
                        } else {
                            normal = &g_gems[gi->second];
                        }
                    }
                    if (support && support->def->supportType == meo::SupportType::kEcho &&
                        normal && IsElementalGem(normal)) {
                        radius = support->def->tierParam[stier - 1] * 300.0f;
                        if (auto* xe = xl->GetByType<RE::ExtraEnchantment>()) {
                            ench = xe->enchantment;
                        }
                    }
                    break;
                }
            }
        }
        if (!ench || radius <= 0.0f) {
            return RE::BSEventNotifyControl::kContinue;  // not an Echo-linked weapon hit
        }
        const RE::NiPoint3     vpos = victim->GetPosition();
        const RE::ObjectRefHandle vh = victim->GetHandle();
        // Cast on nearby hostiles on the task queue (main thread, off the event).
        SKSE::GetTaskInterface()->AddTask([ench, radius, vpos, vh]() {
            auto* pl = RE::PlayerCharacter::GetSingleton();
            auto* lists = RE::ProcessLists::GetSingleton();
            auto* caster = pl ? pl->GetMagicCaster(RE::MagicSystem::CastingSource::kInstant) : nullptr;
            if (!pl || !lists || !caster) {
                return;
            }
            auto vic = vh.get();
            int hit = 0;
            for (auto& handle : lists->highActorHandles) {
                auto a = handle.get();
                if (!a || a.get() == pl || (vic && a.get() == vic.get())) {
                    continue;
                }
                const float dist = a->GetPosition().GetDistance(vpos);
                if (dist > radius) {
                    continue;  // out of range — not logged (too noisy)
                }
                // Catch anyone hostile OR in combat — a guard fighting you reads
                // as in-combat even if the faction hostility check lags. Neutral,
                // non-fighting bystanders (IsInCombat=false) and your followers
                // are spared.
                if (a->IsPlayerTeammate() || a->IsDead() ||
                    !(a->IsHostileToActor(pl) || a->IsInCombat())) {
                    continue;
                }
                caster->CastSpellImmediate(ench, false, a.get(), 1.0f, false, 0.0f, pl);
                ++hit;
            }
            if (hit > 0) {
                spdlog::info("[echo] weapon AoE r={:.0f} → {} nearby enemy(ies)", radius, hit);
            }
        });
        return RE::BSEventNotifyControl::kContinue;
    }
};

// m19: re-key socket records across container transfers (see
// RekeyTransferredSockets). Cheap gate: only defer a task when the moved
// base form has records at all.
class ContainerSink : public RE::BSTEventSink<RE::TESContainerChangedEvent> {
public:
    static ContainerSink* GetSingleton() {
        static ContainerSink singleton;
        return &singleton;
    }
    RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent* a_event,
                                          RE::BSTEventSource<RE::TESContainerChangedEvent>*) override {
        if (!a_event || !a_event->baseObj || !a_event->newContainer) {
            return RE::BSEventNotifyControl::kContinue;
        }
        const RE::FormID base = a_event->baseObj;
        // m27: a gem landed in the player's bags (loot, purchase, unsocket
        // return) - tuck it into the pouch container.
        if (a_event->newContainer == 0x14 && g_gemByItem.contains(base)) {
            SKSE::GetTaskInterface()->AddTask([]() {
                EnsurePouchRef();
                RouteGemsToPouch();
                if (g_needSeedDiscoveries) { SeedDiscoveries(); g_needSeedDiscoveries = false; }
                CheckGemDiscoveries();  // m37: study newly-acquired gem families
                // m32h (marth: 'delayed sync between pouch and inv'): a gem
                // that just routed to the pouch got a new uid — an open menu's
                // snapshot now holds the stale one. Rebuild it so socketing
                // always sees the gem's current uid.
                if (g_menu.open.load()) {
                    BuildMenuSnapshot();
                }
            });
        }
        // m23: a convertible enchanted generic just landed somewhere (chest
        // generation, corpse loot, purchase, pickup) — convert it in place.
        // m52: OR an uncovered generic to strip when the toggle is OFF.
        if (NeedsSweep(base)) {
            const RE::FormID holder = a_event->newContainer;
            SKSE::GetTaskInterface()->AddTask([holder]() {
                if (auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(holder)) {
                    // m42 (marth: harden the NPC border): NEVER convert a LIVING NPC's
                    // items — a mod AddItem'ing an enchanted weapon onto an NPC lands
                    // exactly HERE (TESContainerChangedEvent), and converting it via the
                    // worn->PickUpObject path on a mid-attach/unloaded actor is the
                    // issue-#1 crash. Living NPCs convert on TRUE death (DeathSink) or
                    // when the PLAYER loots the item. Player, containers, and CORPSES
                    // still convert here (a corpse takes ConvertInventory's container path).
                    if (auto* act = ref->As<RE::Actor>();
                        act && !act->IsPlayerRef() && !act->IsDead()) {
                        return;
                    }
                    ConvertInventory(ref);
                }
            });
        }
        bool ours = false;
        for (const auto& [key, rec] : g_sockets) {
            if (static_cast<RE::FormID>(key >> 24) == base) {
                ours = true;
                break;
            }
        }
        if (!ours) {
            return RE::BSEventNotifyControl::kContinue;
        }
        const RE::FormID    oldC = a_event->oldContainer;
        const RE::FormID    newC = a_event->newContainer;
        const std::uint16_t evUid = a_event->uniqueID;
        SKSE::GetTaskInterface()->AddTask([base, oldC, newC, evUid]() {
            RekeyTransferredSockets(base, oldC, newC, evUid);
        });
        return RE::BSEventNotifyControl::kContinue;
    }
};

// m19e: outdoors, cell-attach fires before actors equip their gear (no worn
// candidates yet -> silent miss; marth saw 1 socketed orc in 20+ at 0.24).
// TESObjectLoadedEvent fires when the ref's 3D loads — equipment is worn by
// then. Both triggers stay live: the deterministic hash + already-blessed
// guard make MaybeStampNPCGear idempotent, so whichever fires second no-ops.
class ObjectLoadedSink : public RE::BSTEventSink<RE::TESObjectLoadedEvent> {
public:
    static ObjectLoadedSink* GetSingleton() {
        static ObjectLoadedSink singleton;
        return &singleton;
    }
    RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent* a_event,
                                          RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override {
        if (!a_event || !a_event->loaded) {
            return RE::BSEventNotifyControl::kContinue;
        }
        const RE::FormID id = a_event->formID;
        SKSE::GetTaskInterface()->AddTask([id]() {
            if (auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(id)) {
                if (auto* actor = ref->As<RE::Actor>()) {
                    // m42: living NPCs are never converted (see CellAttachSink) —
                    // MEO only adds its gem to unenchanted gear, once fully loaded.
                    if (actor->Is3DLoaded() && actor->GetActorRuntimeData().currentProcess) {
                        MaybeStampNPCGear(actor);
                    }
                }
            }
        });
        return RE::BSEventNotifyControl::kContinue;
    }
};

class SpellCastSink : public RE::BSTEventSink<RE::TESSpellCastEvent> {
public:
    static SpellCastSink* GetSingleton() {
        static SpellCastSink singleton;
        return &singleton;
    }
    RE::BSEventNotifyControl ProcessEvent(const RE::TESSpellCastEvent* a_event,
                                          RE::BSTEventSource<RE::TESSpellCastEvent>*) override {
        if (a_event && g_pouchSpell && a_event->spell == g_pouchSpell->GetFormID() &&
            a_event->object && a_event->object->IsPlayerRef()) {
            SKSE::GetTaskInterface()->AddTask([]() { OpenGemMenu(); });
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};

// ── Crosshair sink (kept from M2g: read-only ground-ref verification) ─
class CrosshairSink : public RE::BSTEventSink<SKSE::CrosshairRefEvent> {
public:
    static CrosshairSink* GetSingleton() {
        static CrosshairSink singleton;
        return &singleton;
    }
    RE::BSEventNotifyControl ProcessEvent(const SKSE::CrosshairRefEvent* a_event,
                                          RE::BSTEventSource<SKSE::CrosshairRefEvent>*) override {
        if (!a_event || !a_event->crosshairRef) {
            return RE::BSEventNotifyControl::kContinue;
        }
        auto& ref = a_event->crosshairRef;
        auto* base = ref->GetBaseObject();
        // Only log instances that carry our data — quiet during normal play.
        if (!base || !base->Is(RE::FormType::Weapon) ||
            !ref->extraList.HasType(RE::ExtraDataType::kUniqueID)) {
            return RE::BSEventNotifyControl::kContinue;
        }
        const char* dfn = ref->GetDisplayFullName();
        spdlog::info("[xhair] ref {:08X} base {:08X} name='{}'",
                     ref->GetFormID(), base->GetFormID(), dfn ? dfn : "null");
        return RE::BSEventNotifyControl::kContinue;
    }
};

// ── Player setup: grant the pouch power + one-time starter gems ───────
// m33: the grindstone/workbench gate enchanted tempering on Arcane Blacksmith
// (Skyrim.esm 0x05218E — Requiem overrides in place; no entry point, engine
// hardcodes it by FormID). Socketed items read as enchanted, so the only lever
// is the perk itself. bTemperNoPerk ON = ensure present (marking it MEO-added
// so OFF can revoke ONLY our grant, never a perk the player earned). Because
// conversion sockets all generic enchanted loot, this effectively frees only
// socketed gear (artifacts sit under a different perk).
void ApplyTemperPerk() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !g_perkArcaneBlacksmith) {
        return;
    }
    const bool has = player->HasPerk(g_perkArcaneBlacksmith);
    if (g_temperNoPerk && !has) {
        player->AddPerk(g_perkArcaneBlacksmith, 1);
        g_meoGrantedArcane = true;
        spdlog::info("[temper] granted Arcane Blacksmith — socketed gear improvable without it");
    } else if (!g_temperNoPerk && g_meoGrantedArcane && has) {
        player->RemovePerk(g_perkArcaneBlacksmith);
        g_meoGrantedArcane = false;
        spdlog::info("[temper] revoked MEO-granted Arcane Blacksmith (toggle off)");
    }
}

void EnsurePlayerSetup() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        return;
    }
    if (g_pouchSpell && !player->HasSpell(g_pouchSpell)) {
        player->AddSpell(g_pouchSpell);
        spdlog::info("granted Gem Pouch power");
        Notify("You have learned to socket gems (Gem Pouch power).");
    }
    ApplyTemperPerk();  // m33: socketed gear temperable w/o Arcane Blacksmith (MCM)
    // m36j: the normal-gem starter kit AND the support-gem test scaffold are both
    // gone for 1.0 — acquisition is found-loot-driven (level-15+ boss loot +
    // hand-placed, plus normal-gem drops/conversion). The g_starterGranted /
    // g_armorStarterGranted / g_supportScaffoldGranted co-save flags are still
    // read/written (schema stability) but grant nothing.
}

// On load, worn socketed gems' abilities are runtime state that doesn't persist
// — re-activate every worn socketed item so effects fire without a manual
// re-equip. (The g_sockets records + item ExtraEnchantment persist fine; the
// runtime magic delivery does not.)
//
// MECHANISM (m16): the m15 [load-diag] settled it — on load the enchant is
// FULLY intact (kCostOverride, costOverride, charge all survive — values are the
// m38c tier-scaled ones now, no longer the flat costOverride=0/charge=0xFFFF).
// So the regression was never the enchant data. The dead thing is the actor's
// equipped-weapon delivery cache, which the engine rebuilds from the item's
// BASE-form enchantment (none for us — ours is an instance ExtraEnchantment),
// not from ExtraEnchantment, on load. Actor::UpdateWeaponAbility does NOT
// rebuild it here: m15 called it 4x across 8s and the sword still never fired;
// only a manual unequip/re-equip did. So the fix is to drive the engine's own
// equip flow — a real unequip -> re-equip — which is exactly what the player
// did by hand. a_rebuild refreshes the created enchant (picks up MCM magnitude);
// a_reequip does the equip cycle. Targets are collected BEFORE re-equipping so
// the equip calls can't invalidate the entryList mid-iteration.
// m24b (marth's "improperly escalated skills"): before the m23c worn-teardown
// fix, unsocketing a worn item's LAST gem orphaned its constant ability — the
// ActiveEffect (with its fortify-skill / resist AV modifier) could ride along
// in the save with no owning socket. Sweep the player's active effects for
// OUR signature — engine-created FF enchantment with kCostOverride+cost 0
// (every MEO instance enchant; player-crafted enchants never set that) whose
// base effect is in the gem MGEF set — that no currently-worn socketed item
// vouches for, and dispel. Dispel runs the effect's recover path, so the AV
// modifier is returned. Runs after each post-load refresh pass; every kill
// is NAMED in the log ([avfix]) — that log answers "which skills were from
// bad gem socketing".
void DispelStaleGemEffects() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* mt = player ? player->AsMagicTarget() : nullptr;
    auto* changes = player ? player->GetInventoryChanges() : nullptr;
    if (!mt || !changes || !changes->entryList) {
        return;
    }
    // m26e (marth's "removed a non gem effect"): protect enchants attached
    // to ANY inventory item, worn or not. The old worn-only set raced
    // EquipCycleWorn — mid-cycle the item is briefly unworn, its own live
    // enchant fell out of the set, and the sweep dispelled it; if the
    // deferred re-equip then deduped against stale bookkeeping (§8 rule),
    // the effect stayed MISSING. An orphan is an enchant attached to
    // NOTHING, not one attached to something momentarily unequipped.
    // m38e: allowance per (enchant form, MGEF) = how many worn ActiveEffects that
    // pair may legitimately produce = (vouching items carrying the enchant) ×
    // (that MGEF's occurrences in the enchant's effects). Replaces the old
    // orphan-set + first-wins `seen` dedup, which silently killed the 2-of-a-kind
    // cap's legitimate 2nd copy: the engine dedupes identical created enchants to
    // ONE FF form (ENGINE_NOTES), so two worn pieces of the same family+level
    // share (form, MGEF) and the 2nd looked like a duplicate. Allowance permits
    // exactly as many copies as items+effects vouch for.
    // S4: only a WORN item vouches (a constant enchant produces an active effect
    // ONLY when worn), plus an item whose base is mid-equip-cycle (transiently
    // unworn but its effect legitimately live — closes the m26e race). An unworn
    // backpack spare of the same family no longer inflates the allowance, which
    // was letting a save-carried orphan copy survive the sweep (the m24b
    // escalated-skill bug) — the m26e-era inventory-wide count over-vouched.
    std::unordered_map<std::uint64_t, int> allowance;
    for (auto* entry : *changes->entryList) {
        if (!entry || !entry->object || !entry->extraLists) {
            continue;
        }
        const bool cycling = g_equipCyclingBases.contains(entry->object->GetFormID());
        for (auto* xl : *entry->extraLists) {
            if (!xl) {
                continue;
            }
            if (!IsWornXList(xl) && !cycling) {
                continue;  // unworn and not mid-cycle -> produces no active effect
            }
            auto* xe = xl->GetByType<RE::ExtraEnchantment>();
            if (!xe || !xe->enchantment) {
                continue;
            }
            const auto encFid = xe->enchantment->GetFormID();
            for (auto* ef : xe->enchantment->effects) {
                if (ef && ef->baseEffect) {
                    ++allowance[(static_cast<std::uint64_t>(encFid) << 32) |
                                ef->baseEffect->GetFormID()];
                }
            }
        }
    }
    std::unordered_set<const RE::EffectSetting*> gemFx;
    for (const auto& rg : g_gems) {
        if (rg.mgef) {
            gemFx.insert(rg.mgef);
        }
        for (auto* m : rg.mgefLv) {
            if (m) {
                gemFx.insert(m);
            }
        }
        for (int r = 0; r < rg.nRiders; ++r) {
            if (rg.riders[r].mgef) {
                gemFx.insert(rg.riders[r].mgef);
            }
        }
    }
    auto* list = mt->GetActiveEffectList();
    if (!list) {
        return;
    }
    std::vector<RE::ActiveEffect*> stale;
    // Walk OUR active effects (FF-form enchant + kCostOverride + gem MGEF) and
    // dispel any copy of a (enchant, MGEF) pair BEYOND its allowance. This is
    // both the orphan check (allowance 0 → attached to nothing) and the dedup
    // (m32e same-form stacking) in one, and — unlike the old first-wins rule —
    // it keeps the stacking cap's legitimate 2nd copy (m38c: signature no longer
    // needs costOverride==0; armor gems carry value there. gem-MGEF membership is
    // the real discriminator — players can't enchant with gem MGEFs).
    std::unordered_map<std::uint64_t, int> consumed;
    for (auto* ae : *list) {
        if (!ae || !ae->spell) {
            continue;
        }
        auto* en = ae->spell->As<RE::EnchantmentItem>();
        if (!en || en->GetFormID() < 0xFF000000u) {
            continue;  // not an engine-created enchantment
        }
        if (!en->data.flags.any(RE::EnchantmentItem::EnchantmentFlag::kCostOverride)) {
            continue;  // not MEO's signature
        }
        const auto* mgef = ae->GetBaseObject();
        if (!mgef || !gemFx.contains(mgef)) {
            continue;
        }
        const std::uint64_t key =
            (static_cast<std::uint64_t>(en->GetFormID()) << 32) | mgef->GetFormID();
        auto it = allowance.find(key);
        const int allow = it != allowance.end() ? it->second : 0;
        if (++consumed[key] > allow) {
            spdlog::info("[avfix] surplus gem effect '{}' ench {:08X} (copy {} > {} vouched) — dispelling",
                         mgef->GetName(), en->GetFormID(), consumed[key], allow);
            stale.push_back(ae);
        }
    }
    for (auto* ae : stale) {
        const auto* mgef = ae->GetBaseObject();
        spdlog::info("[avfix] dispelling stale gem effect '{}' ({:08X}) mag={:.1f}",
                     mgef->GetName(), mgef->GetFormID(), ae->magnitude);
        ae->Dispel(true);
    }
    if (!stale.empty()) {
        // m38d (marth): no player-facing notification/sound for dedup — it's
        // internal housekeeping that fires on load/replace and shouldn't nag.
        // The [avfix] log line (gated by bEnableLogging) is the only record.
        spdlog::info("[avfix] {} stale gem effect(s) dispelled — modifiers recovered", stale.size());
    }
}

// m36n (marth): reactivate WORN socketed gear on current followers, so a slotted
// weapon/armor handed to a companion keeps firing across a save/load. The main
// reapply was player-only, leaving follower gear dormant until a manual re-equip.
// Same idempotent equip-cycle teardown the player path uses; runs on the deferred
// load passes alongside the player's.
void ReapplyFollowerSockets() {
    auto* lists = RE::ProcessLists::GetSingleton();
    if (!lists) {
        return;
    }
    // B2: EquipCycleWorn dispatches synchronous equip events that follower AI /
    // third-party sinks can use to mutate follower inventory — collect every
    // target across ALL followers FIRST, then cycle, so no cycle fires while a
    // live entryList/extraLists is still being iterated (mirrors the player path,
    // ReapplyWornSockets). The actor is held by handle and re-resolved at cycle
    // time in case it changed.
    struct FTarget { RE::ActorHandle handle; RE::TESBoundObject* base; RE::ExtraDataList* xl; };
    std::vector<FTarget> targets;
    for (auto& h : lists->highActorHandles) {
        auto a = h.get();
        if (!a || a->IsPlayerRef() || !a->IsPlayerTeammate() || a->IsDead()) {
            continue;
        }
        auto* changes = a->GetInventoryChanges();
        if (!changes || !changes->entryList) {
            continue;
        }
        for (auto* entry : *changes->entryList) {
            if (!entry || !entry->object || !entry->extraLists ||
                !(entry->object->Is(RE::FormType::Weapon) ||
                  entry->object->Is(RE::FormType::Armor))) {
                continue;
            }
            for (auto* xl : *entry->extraLists) {
                if (!xl || !IsWornXList(xl)) {
                    continue;
                }
                auto* xid = xl->GetByType<RE::ExtraUniqueID>();
                if (!xid) {
                    continue;
                }
                bool ours = false;
                for (int s = 0; s < kMaxSockets; ++s) {
                    if (g_sockets.contains(MakeKey(entry->object->GetFormID(), xid->uniqueID,
                                                   static_cast<std::uint8_t>(s)))) {
                        ours = true;
                        break;
                    }
                }
                if (ours) {
                    targets.push_back({ h, entry->object, xl });
                }
            }
        }
    }
    // DIAGNOSTIC (m37, invisible-weapon hunt): the re-cycle above only touches items
    // whose xList IsWornXList. A weapon left EQUIPPED-but-NOT-worn (the invisible-
    // weapon corruption: process combat slot set, ExtraWorn + 3D missing) is therefore
    // SKIPPED and can never self-heal. Log each follower's ACTUALLY-equipped weapons
    // and whether the engine still sees ExtraWorn, to confirm the desync in the field
    // before we heal it. Read-only.
    for (auto& h : lists->highActorHandles) {
        auto a = h.get();
        if (!a || a->IsPlayerRef() || !a->IsPlayerTeammate() || a->IsDead()) {
            continue;
        }
        auto* changes = a->GetInventoryChanges();
        for (int hand = 0; hand < 2; ++hand) {
            auto* eq = a->GetEquippedObject(hand == 1);  // false = right, true = left
            auto* weap = eq ? eq->As<RE::TESObjectWEAP>() : nullptr;
            if (!weap) {
                continue;
            }
            bool worn = false;
            if (changes && changes->entryList) {
                for (auto* entry : *changes->entryList) {
                    if (!entry || entry->object != eq || !entry->extraLists) {
                        continue;
                    }
                    for (auto* xl : *entry->extraLists) {
                        if (xl && IsWornXList(xl)) {
                            worn = true;
                            break;
                        }
                    }
                }
            }
            spdlog::info("[wdiag] {:08X} '{}' {}-hand equipped '{}' wtype={} ExtraWorn={}",
                         a->GetFormID(), a->GetName() ? a->GetName() : "?",
                         hand == 1 ? "L" : "R",
                         weap->GetName() ? weap->GetName() : "?",
                         static_cast<int>(weap->GetWeaponType()),
                         worn ? "YES" : "NO <-- INVISIBLE-WEAPON STATE");
        }
    }

    int done = 0;
    for (auto& t : targets) {
        auto a = t.handle.get();
        if (!a) {
            continue;  // follower unloaded between collection and cycle
        }
        // m53: re-mint so the enemies-only weapon gate (GateWeaponEffectToEnemies)
        // is present post-load even if effect-entry CTDA doesn't survive in the
        // created-ENCH save record — the reported bug is a FOLLOWER weapon, and
        // this path previously only equip-cycled. MUST pass the actor as owner
        // (m38e: a nullptr owner strips a follower's enchant). Idempotent: a no-op
        // when the gate already survived the load (mirrors the player rebuild).
        RebuildInstanceEnchant(t.base, t.xl, a.get());
        EquipCycleWorn(a.get(), t.base, t.xl);
        ++done;
    }
    if (done > 0) {
        spdlog::info("[load] reactivated {} follower worn socket(s)", done);
    }
}

void ReapplyWornSockets(bool a_rebuild, bool a_reequip, bool a_diag = false) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* changes = player ? player->GetInventoryChanges() : nullptr;
    if (!changes || !changes->entryList) {
        return;
    }
    // [snd] The load-in racket is the enchant unsheathe hum stacking as MEO rebuilds
    // all worn socketed gear during the black screen. Open a generous window up front
    // so the mute is in place before the first (async) hum and blankets the whole
    // load-in + its tail. Per-build/equip calls below keep extending it.
    OpenEnchHumMuteWindow(a_rebuild ? 8000 : 4000);
    struct Target { RE::TESBoundObject* base; RE::ExtraDataList* xl; bool isArmor; bool left; };
    std::vector<Target> targets;
    for (auto* entry : *changes->entryList) {
        if (!entry || !entry->object || !entry->extraLists ||
            !(entry->object->Is(RE::FormType::Weapon) || entry->object->Is(RE::FormType::Armor))) {
            continue;
        }
        for (auto* xl : *entry->extraLists) {
            if (!xl || !IsWornXList(xl)) {
                continue;
            }
            auto* xid = xl->GetByType<RE::ExtraUniqueID>();
            if (a_diag) {
                // m19e forensics (marth's "loaded ungemmed" report): the full
                // truth for every worn piece — uid (or none), each slot's
                // record (or NONE), and whether an enchant extra is present.
                std::string slots;
                if (xid) {
                    for (int s = 0; s < kMaxSockets; ++s) {
                        auto it = g_sockets.find(MakeKey(entry->object->GetFormID(),
                                                         xid->uniqueID,
                                                         static_cast<std::uint8_t>(s)));
                        if (it != g_sockets.end()) {
                            slots += std::format(" s{}={}L{}", s, it->second.gid,
                                                 it->second.level);
                        }
                    }
                }
                // m35d: the double-source smoking gun. A socketed item's base
                // form must carry NO formEnchanting (IsSocketable* requires it),
                // so the ONLY enchant source is the MEO ExtraEnchantment. If a
                // base enchant is present here, the engine applies it AND the
                // gem — the effect shows "as base item and renamed item".
                RE::EnchantmentItem* baseEnch = nullptr;
                if (auto* w = entry->object->As<RE::TESObjectWEAP>()) {
                    baseEnch = w->formEnchanting;
                } else if (auto* ar = entry->object->As<RE::TESObjectARMO>()) {
                    baseEnch = ar->formEnchanting;
                }
                spdlog::info("[load-diag] worn {:08X} '{}' uid={}{} ench={} baseEnch={:08X}",
                             entry->object->GetFormID(), entry->object->GetName(),
                             xid ? std::to_string(xid->uniqueID) : "none",
                             slots.empty() ? " records=NONE" : slots,
                             xl->HasType(RE::ExtraDataType::kEnchantment),
                             baseEnch ? baseEnch->GetFormID() : 0u);
            }
            if (!xid) {
                continue;
            }
            bool ours = false;
            for (int s = 0; s < kMaxSockets; ++s) {
                if (g_sockets.contains(MakeKey(entry->object->GetFormID(), xid->uniqueID,
                                               static_cast<std::uint8_t>(s)))) {
                    ours = true;
                    break;
                }
            }
            if (!ours) {
                continue;
            }
            if (a_diag) {  // read the as-loaded enchant before we touch it
                auto* xEnch = xl->GetByType<RE::ExtraEnchantment>();
                auto* en = xEnch ? xEnch->enchantment : nullptr;
                // m53: does the enemies-only effect-entry CTDA survive save/load?
                // If conds=1 as-loaded, the gate persists in the created-ENCH
                // record and the follower re-mint is pure insurance; if conds=0,
                // that re-mint is load-bearing. One deck load settles it.
                const bool conds = en && en->effects.size() > 0 && en->effects[0] &&
                                   en->effects[0]->conditions.head != nullptr;
                spdlog::info("[load-diag] {:08X}/{} as-loaded: ench={:08X} kCostOverride={} "
                             "costOverride={} charge={} conds={}",
                             entry->object->GetFormID(), xid->uniqueID,
                             en ? en->GetFormID() : 0u,
                             en && en->data.flags.any(
                                       RE::EnchantmentItem::EnchantmentFlag::kCostOverride),
                             en ? en->data.costOverride : -1,
                             xEnch ? xEnch->charge : 0, conds);
            }
            if (a_rebuild) {
                RebuildInstanceEnchant(entry->object, xl);
            }
            targets.push_back({ entry->object, xl, entry->object->Is(RE::FormType::Armor),
                                xl->HasType(RE::ExtraDataType::kWornLeft) });
        }
    }
    if (a_reequip) {
        spdlog::info("[load] refresh pass: paused={} player3D={} drawn={}",
                     RE::UI::GetSingleton() && RE::UI::GetSingleton()->GameIsPaused(),
                     player->Is3DLoaded(),
                     player->AsActorState() && player->AsActorState()->IsWeaponDrawn());
        // m35d (marth's "effect stacks as base item + renamed item"): the m19f
        // blinkless strip/restamp is retired. It relied on Update*Ability to
        // REPLACE the worn ability, but that call early-outs on teardown (when
        // the enchant extra is gone it never unregisters — m23c) and the
        // restamp minted a NEW FF form every pass, so the old ability lingered
        // beside the new one. avfix could only clean the copies it recognized;
        // a cross-form pair that both still looked attached survived, and the
        // player saw the effect twice. The engine's OWN complete teardown is
        // the equip cycle (m16/m17b/m23c proven, used by every in-session
        // socket path) and it is IDEMPOTENT — unequip fully drops the old
        // ability, equip installs exactly ONE from the current ExtraEnchantment,
        // so running it any number of passes can never accumulate. Its
        // one-frame gear blink lands behind the post-load fade — a small price
        // for a reactivation that cannot duplicate. (The m19f "no blink" win
        // was elegance, not correctness; correctness wins here.)
        for (auto& t : targets) {
            EquipCycleWorn(player, t.base, t.xl);  // full teardown → one ability
        }
        DispelStaleGemEffects();  // m24b backstop: clear any save-carried orphan
        ReapplyFollowerSockets();  // m36n: companions' slotted gear too
        spdlog::info("[load] refresh pass: {} worn socket(s) re-activated (equip cycle)",
                     static_cast<int>(targets.size()));
    }
    // Mechanism probe (ENGINE_NOTES §8 epistemic status): the hit path may gate
    // on the actor's item-charge AVs. Log them as-loaded (diag pass) and after
    // the re-equip — one load with a socketed weapon settles the theory.
    if ((a_diag || a_reequip) && !targets.empty()) {
        if (auto* avo = player->AsActorValueOwner()) {
            spdlog::info("[load-diag] itemCharge AVs {} re-equip: L={:.0f} R={:.0f}",
                         a_reequip ? "AFTER" : "BEFORE",
                         avo->GetActorValue(RE::ActorValue::kLeftItemCharge),
                         avo->GetActorValue(RE::ActorValue::kRightItemCharge));
        }
    }
    spdlog::info("[load] {} worn socketed item(s) (rebuild={}, reequip={})",
                 static_cast<int>(targets.size()), a_rebuild, a_reequip);
}

// On load: refresh the enchant immediately (+ diag), then drive ONE real
// unequip/re-equip once the game is actually LIVE. m16 used a blind +4s
// timer; on a heavy-area load (Solitude, 2026-07-09) it fired while the
// loading screen was still up and the equip cycle was swallowed — worn gems
// stayed FX/delivery-dead until a manual socket action. The reliable anchor
// is the Loading Menu CLOSING (gameplay resumed): MenuSink consumes the pending
// reapply generation on that close (+1.5s of fade margin). A 15s fallback timer
// covers loads that never show a loading menu.
// S2: generation-tagged pending flag. A single bool let a first load's 15s
// fallback thread steal (or a late MenuSink miss) the reapply belonging to a
// SECOND load started inside that window — the 2nd load then reactivated no worn
// gems. Each schedule bumps g_reapplyGen and stores it as the pending token; the
// fallback consumes only if its own generation is still the pending one, and the
// MenuSink consumes whatever the current pending token is (0 = already consumed).
std::atomic<std::uint32_t> g_reapplyGen{ 0 };      // increments once per load schedule
std::atomic<std::uint32_t> g_reapplyPending{ 0 };  // generation awaiting consumption; 0 = none

void RunDeferredReapply(int a_delayMs) {
    std::thread([a_delayMs]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(a_delayMs));
        SKSE::GetTaskInterface()->AddTask([]() {
            ReapplyWornSockets(/*rebuild=*/false, /*reequip=*/true);
        });
    }).detach();
}

void ScheduleReapplyWornSockets() {
    SKSE::GetTaskInterface()->AddTask([]() {
        ReapplyWornSockets(/*rebuild=*/true, /*reequip=*/false, /*diag=*/true);
    });
    const std::uint32_t gen = ++g_reapplyGen;
    g_reapplyPending.store(gen);
    std::thread([gen]() {  // fallback: if no Loading Menu close consumes this generation
        std::this_thread::sleep_for(std::chrono::milliseconds(15000));
        std::uint32_t expected = gen;
        // Only fire if OUR generation is still the pending one — a later load
        // supersedes us (its own schedule/MenuSink owns the reapply now).
        if (g_reapplyPending.compare_exchange_strong(expected, 0)) {
            SKSE::GetTaskInterface()->AddTask([]() {
                ReapplyWornSockets(/*rebuild=*/false, /*reequip=*/true);
            });
        }
    }).detach();
}

// ── SKSE co-save (schema v12 — see save-safety rules in the header) ───
void SaveCallback(SKSE::SerializationInterface* a_intfc) {
    if (!a_intfc->OpenRecord(kRecGems, kSerVersion)) {
        spdlog::error("SaveCallback: OpenRecord('GEMS') failed");
        return;
    }
    a_intfc->WriteRecordData(g_nextUID);
    const std::uint8_t starter = g_starterGranted ? 1 : 0;
    a_intfc->WriteRecordData(starter);
    const std::uint8_t mentor = g_mentorGranted ? 1 : 0;  // v4 field
    a_intfc->WriteRecordData(mentor);
    const std::uint8_t armorStarter = g_armorStarterGranted ? 1 : 0;  // v6 field
    a_intfc->WriteRecordData(armorStarter);
    a_intfc->WriteRecordData(g_pouchRefID);  // v7 field: hidden gem container ref
    const std::uint8_t grantedArcane = g_meoGrantedArcane ? 1 : 0;  // v8 field
    a_intfc->WriteRecordData(grantedArcane);
    const std::uint8_t supportScaffold = g_supportScaffoldGranted ? 1 : 0;  // v9 field
    a_intfc->WriteRecordData(supportScaffold);
    a_intfc->WriteRecordData(g_handPlacedMask);  // v10 field: hand-placed support gems dropped
    const std::uint32_t discN = static_cast<std::uint32_t>(g_discoveredGems.size());  // v11
    a_intfc->WriteRecordData(discN);
    for (const auto& gid : g_discoveredGems) {
        const std::uint16_t len = static_cast<std::uint16_t>(gid.size());
        a_intfc->WriteRecordData(len);
        a_intfc->WriteRecordData(gid.data(), len);
    }
    const std::uint32_t count = static_cast<std::uint32_t>(g_sockets.size());
    a_intfc->WriteRecordData(count);
    for (const auto& [key, rec] : g_sockets) {
        const std::uint32_t baseID = static_cast<std::uint32_t>(key >> 24);
        const std::uint16_t uid = static_cast<std::uint16_t>((key >> 8) & 0xFFFF);
        const std::uint8_t  slot = static_cast<std::uint8_t>(key & 0xFF);
        a_intfc->WriteRecordData(baseID);
        a_intfc->WriteRecordData(uid);
        a_intfc->WriteRecordData(slot);   // v5
        a_intfc->WriteRecordData(rec.level);
        a_intfc->WriteRecordData(rec.xp);
        const std::uint16_t len = static_cast<std::uint16_t>(rec.gid.size());
        a_intfc->WriteRecordData(len);
        a_intfc->WriteRecordData(rec.gid.data(), len);
        a_intfc->WriteRecordData(rec.holderRefID);  // v12: follower holder (0 = player/pouch)
    }
    spdlog::info("[save] {} socket record(s), nextUID=0x{:X}, starter={}, mentor={}",
                 g_sockets.size(), g_nextUID, g_starterGranted, g_mentorGranted);
}

void LoadCallback(SKSE::SerializationInterface* a_intfc) {
    g_sockets.clear();
    g_pouchRefID = 0;
    g_meoGrantedArcane = false;
    g_nextUID = 0x9000;
    g_starterGranted = false;
    g_mentorGranted = false;
    g_armorStarterGranted = false;
    g_supportScaffoldGranted = false;
    g_handPlacedMask = 0;
    g_discoveredGems.clear();
    g_needSeedDiscoveries = false;
    CloseGemMenu();
    std::uint32_t type = 0, version = 0, length = 0;
    while (a_intfc->GetNextRecordInfo(type, version, length)) {
        if (type != kRecGems) {
            continue;
        }
        if (version < 3) {
            spdlog::warn("[load] 'GEMS' v{} is pre-playable test data — discarded", version);
            continue;
        }
        if (version > kSerVersion) {
            // S1: SKSE does NOT round-trip unread co-save records — the next save
            // runs SaveCallback and writes the now-empty g_sockets, DESTROYING every
            // record. The old "preserved as unread" log was actively misleading. Warn
            // in the log and once on screen; the only real protection is not to save.
            spdlog::error("[load] 'GEMS' v{} is from a NEWER MEO than this build (v{}). This build "
                          "cannot read those records, and SKSE does not preserve unread co-save "
                          "data — SAVING NOW PERMANENTLY LOSES every gem/socket record. Do not save "
                          "with this version; reinstall the newer MEO to keep them.",
                          version, kSerVersion);
            static bool warnedDowngrade = false;
            if (!warnedDowngrade) {
                warnedDowngrade = true;
                RE::DebugMessageBox(
                    "Marth's Enchanting Overhaul: this save was made with a NEWER version of the "
                    "mod.\n\nThis older version cannot read your gems. If you SAVE with this version "
                    "they will be permanently lost.\n\nReinstall the newer MEO before saving.");
            }
            continue;
        }
        a_intfc->ReadRecordData(g_nextUID);
        std::uint8_t starter = 0;
        a_intfc->ReadRecordData(starter);
        g_starterGranted = starter != 0;
        if (version >= 4) {  // v4: mentorGranted (v3 saves default to false)
            std::uint8_t mentor = 0;
            a_intfc->ReadRecordData(mentor);
            g_mentorGranted = mentor != 0;
        }
        if (version >= 6) {  // v6: armorStarterGranted (older saves default false)
            std::uint8_t armorStarter = 0;
            a_intfc->ReadRecordData(armorStarter);
            g_armorStarterGranted = armorStarter != 0;
        }
        if (version >= 7) {  // v7: pouch container ref (recreated when absent)
            // B1: the pouch ref is a dynamic FF-form REFR, but its id must still pass
            // through the co-save handle map — resolve it; an unresolved id means the
            // ref is gone, so EnsurePouchRef recreates it and RecoverStrandedGems reclaims.
            RE::FormID rawPouch = 0;
            a_intfc->ReadRecordData(rawPouch);
            if (!a_intfc->ResolveFormID(rawPouch, g_pouchRefID)) {
                g_pouchRefID = 0;
            }
        }
        if (version >= 8) {  // v8: MEO-granted Arcane Blacksmith flag
            std::uint8_t grantedArcane = 0;
            a_intfc->ReadRecordData(grantedArcane);
            g_meoGrantedArcane = grantedArcane != 0;
        }
        if (version >= 9) {  // v9: support test-scaffold handed out (older saves = false)
            std::uint8_t supportScaffold = 0;
            a_intfc->ReadRecordData(supportScaffold);
            g_supportScaffoldGranted = supportScaffold != 0;
        }
        if (version >= 10) {  // v10: hand-placed support-gem bitmask (older saves = 0)
            a_intfc->ReadRecordData(g_handPlacedMask);
        }
        if (version >= 11) {  // v11: discovered gem families
            std::uint32_t discN = 0;
            a_intfc->ReadRecordData(discN);
            for (std::uint32_t i = 0; i < discN; ++i) {
                std::uint16_t len = 0;
                a_intfc->ReadRecordData(len);
                std::string gid(len, '\0');
                a_intfc->ReadRecordData(gid.data(), len);
                g_discoveredGems.insert(std::move(gid));
            }
        } else {
            // Pre-v11 save: seed already-held/socketed gems as discovered on load
            // (silently, no XP burst) so only genuinely-new finds grant afterward.
            g_needSeedDiscoveries = true;
        }
        std::uint32_t count = 0;
        if (!a_intfc->ReadRecordData(count)) {
            // N2: a truncated/corrupt record — bail rather than fabricate keys from
            // garbage. Whatever resolved before this point stays; nothing is invented.
            spdlog::error("[load] 'GEMS' v{} truncated before socket count — stopping read",
                          version);
            continue;
        }
        int resolved = 0, dropped = 0;
        for (std::uint32_t i = 0; i < count; ++i) {
            std::uint32_t baseID = 0;
            std::uint16_t uid = 0;
            std::uint8_t  slot = 0;
            SocketRecord  rec{};
            std::uint16_t len = 0;
            a_intfc->ReadRecordData(baseID);
            a_intfc->ReadRecordData(uid);
            if (version >= 5) {  // v5: per-socket slot; v3/v4 records are all slot 0
                a_intfc->ReadRecordData(slot);
            }
            a_intfc->ReadRecordData(rec.level);
            // xp/hooks-S4: a corrupt/hand-edited level 0 (or >5) would index
            // kXPThresholds[level-1] out of bounds in GrantGemXP. Clamp at the
            // source so every g_sockets record is in [1,5] (StampInstance already
            // clamps its mint path).
            rec.level = static_cast<std::uint8_t>(std::clamp<int>(rec.level, 1, 5));
            a_intfc->ReadRecordData(rec.xp);
            a_intfc->ReadRecordData(len);
            rec.gid.resize(len);
            a_intfc->ReadRecordData(rec.gid.data(), len);
            if (version >= 12) {  // v12: loose-record holder actor (0 = player/pouch)
                RE::FormID rawHolder = 0;
                a_intfc->ReadRecordData(rawHolder);
                RE::FormID resolvedHolder = 0;
                // Resolve through the co-save handle map like the base/pouch ids. An
                // unresolved holder (actor left the load order) falls back to 0, so
                // the record is audited against player/pouch — safe, never dupes.
                rec.holderRefID =
                    (rawHolder && a_intfc->ResolveFormID(rawHolder, resolvedHolder)) ? resolvedHolder
                                                                                     : 0;
            }
            // B1: the co-save stores the raw runtime FormID (mod-index byte and all).
            // A changed load order remaps plugin indices; SKSE's co-save plugin-list
            // map turns the stored id into the current one. WITHOUT this, every key
            // points into the wrong plugin's FormID space after ANY load-order change
            // — worn gems read as record-less (dead), banked XP lost, and a stale id
            // can even collide onto an unrelated item. A record whose plugin left the
            // load order fails to resolve → drop it (its item is gone with the plugin).
            RE::FormID resolvedBase = 0;
            if (!a_intfc->ResolveFormID(baseID, resolvedBase)) {
                ++dropped;
                spdlog::warn("[load]   dropped base={:08X} uid={} slot={} gid={} — form left the "
                             "load order", baseID, uid, static_cast<int>(slot), rec.gid);
                continue;
            }
            g_sockets[MakeKey(resolvedBase, uid, slot)] = std::move(rec);
            ++resolved;
        }
        spdlog::info("[load] socket records: {} resolved, {} dropped (unresolved form)",
                     resolved, dropped);
    }
    spdlog::info("[load] {} socket record(s), nextUID=0x{:X}, starter={}, mentor={}",
                 g_sockets.size(), g_nextUID, g_starterGranted, g_mentorGranted);
    for (const auto& [key, rec] : g_sockets) {  // m19e forensics
        spdlog::info("[load]   rec base={:08X} uid={} slot={} gid={} L{} xp={:.0f}",
                     static_cast<RE::FormID>(key >> 24),
                     static_cast<std::uint16_t>((key >> 8) & 0xFFFF),
                     static_cast<int>(key & 0xFF), rec.gid, rec.level, rec.xp);
    }
}

void RevertCallback(SKSE::SerializationInterface*) {
    g_pouchRefID = 0;  // m27: pouch ref is save-scoped
    g_meoGrantedArcane = false;  // m33
    g_sockets.clear();
    g_nextUID = 0x9000;
    g_starterGranted = false;
    g_mentorGranted = false;
    g_armorStarterGranted = false;
    g_supportScaffoldGranted = false;
    g_handPlacedMask = 0;
    g_discoveredGems.clear();
    g_needSeedDiscoveries = false;
    CloseGemMenu();
    spdlog::info("[revert] socket index cleared");
}

// ── SKSE inter-plugin C++ API (MEO_API.h) ────────────────────────────────────
// Consumers (e.g. MFO) request MEO_API::IMEO via SKSE messaging (the
// kMessage_RequestInterface case in OnMessage) and call it. Design: ONE shared
// pouch — only the ITEM is the actor's; gems that don't fit return to the pouch.

// Move a_actor's socketed gems from (fromBase,fromUid) to (toBase,toUid). MAIN
// THREAD (queued from IMEO::MoveGems). Mints the destination uid IN PLACE if it
// has none (never drop/pickup — that would unequip the looted item; never a
// foreign-enchanted worn xList — INVARIANTS 7c). Domain/capacity-checked; a gem
// that doesn't fit returns to the shared pouch with its banked XP.
void ApiMoveGems(RE::FormID a_actorID, RE::FormID a_fromBase, std::uint16_t a_fromUid,
                 RE::FormID a_toBase, std::uint16_t a_toUid) {
    auto* actor = RE::TESForm::LookupByID<RE::Actor>(a_actorID);
    auto* fromForm = RE::TESForm::LookupByID<RE::TESBoundObject>(a_fromBase);
    auto* toForm = RE::TESForm::LookupByID<RE::TESBoundObject>(a_toBase);
    if (!actor || !fromForm || !toForm) {
        return;
    }
    auto* fromXL = FindInstanceXList(actor, fromForm, a_fromUid);
    if (!fromXL) {
        spdlog::warn("[api] MoveGems: source {:08X}/{} not on actor {:08X}", a_fromBase, a_fromUid,
                     a_actorID);
        return;
    }
    std::uint16_t      toUid = a_toUid;
    RE::ExtraDataList* toXL = a_toUid ? FindInstanceXList(actor, toForm, a_toUid) : nullptr;
    // Mint ONLY when the caller gave no uid (a_toUid==0). A non-zero a_toUid that
    // failed to resolve must ABORT, never mint onto some OTHER worn copy of the base
    // (Fable P2-5; the header promises minting only for a_toUid==0).
    if (!toXL && a_toUid == 0) {  // mint the destination uid in place on its worn xList
        if (auto* ch = actor->GetInventoryChanges(); ch && ch->entryList) {
            for (auto* e : *ch->entryList) {
                if (!e || e->object != toForm || !e->extraLists) {
                    continue;
                }
                for (auto* xw : *e->extraLists) {
                    if (xw && IsWornXList(xw) && !xw->GetByType<RE::ExtraUniqueID>() &&
                        !xw->HasType(RE::ExtraDataType::kEnchantment)) {
                        toUid = MintUID(a_toBase);
                        xw->Add(new RE::ExtraUniqueID(a_toBase, toUid));
                        toXL = xw;
                        break;
                    }
                }
                if (toXL) {
                    break;
                }
            }
        }
    }
    if (!toXL) {
        spdlog::warn("[api] MoveGems: dest {:08X}/{} not resolvable on actor {:08X} "
                     "(mint only when uid==0)", a_toBase, a_toUid, a_actorID);
        return;
    }
    if (fromXL == toXL) {
        return;  // source == destination — nothing to do
    }
    const bool toArmor = toForm->Is(RE::FormType::Armor);
    const int  toCap = SocketCapacity(toForm);
    int        moved = 0, toPouch = 0;
    for (int s = 0; s < kMaxSockets; ++s) {
        auto it = g_sockets.find(MakeKey(a_fromBase, a_fromUid, static_cast<std::uint8_t>(s)));
        if (it == g_sockets.end()) {
            continue;
        }
        const SocketRecord rec = it->second;
        // GUARD BEFORE ERASING (Fable P1-3/P1-4; mirrors MenuUnsocket :3527-3541):
        // an unknown gid, or a known family whose gem form doesn't resolve on THIS
        // load order, would be DESTROYED (erase then a no-op move/GiveGemInstance).
        // Leave such a record on the source instead — RebuildInstanceEnchant tolerates
        // an unknown/disabled slot, so the gem is preserved, just not moved.
        auto gi = g_gemByGid.find(rec.gid);
        if (gi == g_gemByGid.end()) {
            spdlog::warn("[api] MoveGems: unknown gem '{}' — left on source", rec.gid);
            continue;
        }
        int li = std::clamp<int>(rec.level, 1, 5) - 1;
        while (li > 0 && !g_gems[gi->second].items[li]) {
            --li;
        }
        if (!g_gems[gi->second].items[li]) {
            spdlog::warn("[api] MoveGems: gem '{}' has no form this load order — left on source",
                         rec.gid);
            continue;
        }
        const bool gemSupport = g_gems[gi->second].def->isSupport;
        const bool gemArmor = g_gems[gi->second].def->isArmor;
        const bool domainOk = gemSupport || gemArmor == toArmor;
        int        freeDest = -1;
        for (int d = 0; d < toCap && d < kMaxSockets; ++d) {
            if (!g_sockets.contains(MakeKey(a_toBase, toUid, static_cast<std::uint8_t>(d)))) {
                freeDest = d;
                break;
            }
        }
        g_sockets.erase(it);  // taken off the source either way (erase-then-insert)
        if (domainOk && freeDest >= 0) {
            g_sockets[MakeKey(a_toBase, toUid, static_cast<std::uint8_t>(freeDest))] = rec;
            ++moved;
        } else {
            GiveGemInstance(gi->second, rec.level, rec.xp);  // doesn't fit -> pouch, XP intact
            ++toPouch;
        }
    }
    RebuildInstanceEnchant(fromForm, fromXL, actor);  // owner-correct (no follower cap-strip)
    RebuildInstanceEnchant(toForm, toXL, actor);
    if (IsWornXList(fromXL)) {
        EquipCycleWorn(actor, fromForm, fromXL);
    }
    if (IsWornXList(toXL)) {
        EquipCycleWorn(actor, toForm, toXL);
    }
    spdlog::info("[api] MoveGems {:08X}: {:08X}/{} -> {:08X}/{} ({} moved, {} to pouch)", a_actorID,
                 a_fromBase, a_fromUid, a_toBase, toUid, moved, toPouch);
}

// Shared inventory scan behind the IMEO gem queries. a_wornOnly=true reports only
// WORN instances (GetActorGems, ABI v1); false reports EVERY carried weapon/armor
// instance with socketed gems, equipped or not (GetActorGemsCarried, ABI v2). The
// worn filter is the only difference. Writes up to a_max GemInfo, returns the TRUE
// count (may exceed a_max). Main thread only — reads live inventory + records.
static std::uint32_t ApiScanActorGems(RE::Actor* a_actor, MEO_API::GemInfo* a_out,
                                      std::uint32_t a_max, bool a_wornOnly) {
    auto* changes = a_actor ? a_actor->GetInventoryChanges() : nullptr;
    if (!changes || !changes->entryList) {
        return 0;
    }
    std::uint32_t n = 0;
    for (auto* entry : *changes->entryList) {
        if (!entry || !entry->object || !entry->extraLists ||
            !(entry->object->Is(RE::FormType::Weapon) ||
              entry->object->Is(RE::FormType::Armor))) {
            continue;
        }
        for (auto* xl : *entry->extraLists) {
            if (!xl || (a_wornOnly && !IsWornXList(xl))) {
                continue;
            }
            auto* xid = xl->GetByType<RE::ExtraUniqueID>();
            if (!xid) {
                continue;
            }
            for (int s = 0; s < kMaxSockets; ++s) {
                auto it = g_sockets.find(MakeKey(entry->object->GetFormID(), xid->uniqueID,
                                                 static_cast<std::uint8_t>(s)));
                if (it == g_sockets.end()) {
                    continue;
                }
                auto gi = g_gemByGid.find(it->second.gid);
                if (gi == g_gemByGid.end()) {
                    continue;
                }
                if (a_out && n < a_max) {
                    const auto&       rg = g_gems[gi->second];
                    MEO_API::GemInfo& g = a_out[n];
                    std::snprintf(g.gid, sizeof(g.gid), "%s", it->second.gid.c_str());
                    std::snprintf(g.name, sizeof(g.name), "%s", GemName(rg));
                    g.level = it->second.level;
                    g.isArmor = rg.def->isArmor;
                    g.isSupport = rg.def->isSupport;
                    g.magnitude =
                        rg.def->isSupport
                            ? 0.0f
                            : GemBaseMag(rg.def, std::clamp<int>(it->second.level, 1, 5) - 1) *
                                  g_magnitudeMult * (1.0f + 0.05f * g_attuneRank) *
                                  GemPerkMult(rg.def);
                    g.itemBase = entry->object->GetFormID();
                    g.itemUid = xid->uniqueID;
                    g.slot = static_cast<std::uint8_t>(s);
                }
                ++n;
            }
        }
    }
    return n;
}

// ── ABI v3 follower API helpers (reads on the caller's thread; mutations queued) ─

// The Focus magnitude multiplier this item instance applies to its linked
// gem, mirroring RebuildInstanceEnchant's Focus branch (1 support + 1 normal +
// Focus + a magnitude-scaling class → 1 + tierParam[tier-1]); 1.0 otherwise. The
// player-only 2-of-a-kind cap is NOT applied (this API is follower-facing).
// Conduit remaps the effect's identity, so a Conduit pair reports 1.0 here and
// the gem's baseMagnitude stands (documented in MEO_API.h).
static float ApiFocusMag(RE::FormID a_base, std::uint16_t a_uid) {
    const ResolvedGem* support = nullptr;
    const ResolvedGem* normal = nullptr;
    int supportCount = 0, normalCount = 0, supportTier = 1;
    for (int s = 0; s < kMaxSockets; ++s) {
        auto it = g_sockets.find(MakeKey(a_base, a_uid, static_cast<std::uint8_t>(s)));
        if (it == g_sockets.end()) {
            continue;
        }
        auto gi = g_gemByGid.find(it->second.gid);
        if (gi == g_gemByGid.end()) {
            continue;
        }
        const ResolvedGem* rg = &g_gems[gi->second];
        if (rg->def->isSupport) {
            ++supportCount;
            support = rg;
            supportTier = std::clamp<int>(it->second.level, 1, 3);
        } else {
            if (!rg->mgef) {
                continue;  // disabled normal (missing master) — inert, mirrors RebuildInstanceEnchant
            }
            ++normalCount;
            normal = rg;
        }
    }
    if (supportCount == 1 && normalCount == 1 && support && normal &&
        support->def->supportType == meo::SupportType::kFocus && FocusBoosts(normal)) {
        return 1.0f + support->def->tierParam[supportTier - 1];
    }
    return 1.0f;
}

// Per-gem detail for one item instance (a_itemBase/a_itemUid), or all carried
// items when a_itemBase==0 (a_itemUid==0 with a base = every instance of it).
static std::uint32_t ApiScanGemDetails(RE::Actor* a_actor, RE::FormID a_itemBase,
                                       std::uint16_t a_itemUid, MEO_API::GemDetail* a_out,
                                       std::uint32_t a_max) {
    auto* changes = a_actor ? a_actor->GetInventoryChanges() : nullptr;
    if (!changes || !changes->entryList) {
        return 0;
    }
    std::uint32_t n = 0;
    for (auto* entry : *changes->entryList) {
        if (!entry || !entry->object || !entry->extraLists ||
            !(entry->object->Is(RE::FormType::Weapon) || entry->object->Is(RE::FormType::Armor))) {
            continue;
        }
        const RE::FormID base = entry->object->GetFormID();
        if (a_itemBase && base != a_itemBase) {
            continue;
        }
        for (auto* xl : *entry->extraLists) {
            if (!xl) {
                continue;
            }
            auto* xid = xl->GetByType<RE::ExtraUniqueID>();
            if (!xid) {
                continue;
            }
            if (a_itemBase && a_itemUid && xid->uniqueID != a_itemUid) {
                continue;
            }
            const float focusMag = ApiFocusMag(base, xid->uniqueID);
            for (int s = 0; s < kMaxSockets; ++s) {
                auto it = g_sockets.find(MakeKey(base, xid->uniqueID, static_cast<std::uint8_t>(s)));
                if (it == g_sockets.end()) {
                    continue;
                }
                auto gi = g_gemByGid.find(it->second.gid);
                if (gi == g_gemByGid.end()) {
                    continue;
                }
                if (a_out && n < a_max) {
                    const auto&         rg = g_gems[gi->second];
                    MEO_API::GemDetail& g = a_out[n];
                    std::snprintf(g.gid, sizeof(g.gid), "%s", it->second.gid.c_str());
                    std::snprintf(g.name, sizeof(g.name), "%s", GemName(rg));
                    g.level = it->second.level;
                    g.isArmor = rg.def->isArmor;
                    g.isSupport = rg.def->isSupport;
                    const float baseMag =
                        rg.def->isSupport
                            ? 0.0f
                            : GemBaseMag(rg.def, std::clamp<int>(it->second.level, 1, 5) - 1) *
                                  g_magnitudeMult * (1.0f + 0.05f * g_attuneRank) * GemPerkMult(rg.def);
                    g.baseMagnitude = baseMag;
                    g.effectiveMagnitude = baseMag * focusMag;
                    g.xp = it->second.xp;
                    g.xpToNext = (rg.def->isSupport || rg.def->singleLevel || it->second.level >= 5)
                                     ? 0.0f
                                     : NextThreshold(rg.def, it->second.level);
                    g.itemBase = base;
                    g.itemUid = xid->uniqueID;
                    g.slot = static_cast<std::uint8_t>(s);
                }
                ++n;
            }
        }
    }
    return n;
}

// Loose (unsocketed) gems in the actor's OWN inventory — banked-XP instances and
// plain stacks. Mirrors the menu's collectGemRows, applied to any actor.
static std::uint32_t ApiScanLooseGems(RE::Actor* a_actor, MEO_API::LooseGemInfo* a_out,
                                      std::uint32_t a_max) {
    if (!a_actor) {
        return 0;
    }
    std::uint32_t n = 0;
    auto emit = [&](int a_gemIdx, int a_level, float a_xp, RE::FormID a_gemBase,
                    std::uint16_t a_gemUid, std::uint32_t a_count) {
        if (a_out && n < a_max) {
            const auto&            rg = g_gems[a_gemIdx];
            MEO_API::LooseGemInfo& g = a_out[n];
            std::snprintf(g.gid, sizeof(g.gid), "%s", rg.def->gid);
            std::snprintf(g.name, sizeof(g.name), "%s", GemName(rg));
            g.level = static_cast<std::uint8_t>(std::clamp(a_level, 1, 5));
            g.isArmor = rg.def->isArmor;
            g.isSupport = rg.def->isSupport;
            g.magnitude = rg.def->isSupport
                              ? 0.0f
                              : GemBaseMag(rg.def, std::clamp(a_level, 1, 5) - 1) * g_magnitudeMult *
                                    (1.0f + 0.05f * g_attuneRank) * GemPerkMult(rg.def);
            g.xp = a_xp;
            g.xpToNext = (rg.def->isSupport || rg.def->singleLevel || a_level >= 5)
                             ? 0.0f
                             : NextThreshold(rg.def, a_level);
            g.gemBase = a_gemBase;
            g.gemUid = a_gemUid;
            g.count = a_count;
        }
        ++n;
    };
    auto inv = a_actor->GetInventory([](RE::TESBoundObject& o) { return o.Is(RE::FormType::Misc); });
    for (const auto& [obj, data] : inv) {
        if (!obj || data.first <= 0) {
            continue;
        }
        auto gi = g_gemByItem.find(obj->GetFormID());
        if (gi == g_gemByItem.end()) {
            continue;
        }
        const RE::FormID gemBase = obj->GetFormID();
        std::int32_t     plain = data.first;
        if (auto* ent = data.second.get(); ent && ent->extraLists) {
            for (auto* xl : *ent->extraLists) {
                if (!xl) {
                    continue;
                }
                plain -= std::max<std::int32_t>(xl->GetCount(), 1);
                auto* xid = xl->GetByType<RE::ExtraUniqueID>();
                auto  recIt = xid ? g_sockets.find(MakeKey(gemBase, xid->uniqueID)) : g_sockets.end();
                if (recIt == g_sockets.end()) {
                    ++plain;  // no banked record → behaves as a plain gem
                    continue;
                }
                emit(gi->second.first, recIt->second.level, recIt->second.xp, gemBase,
                     xid->uniqueID, 1);
            }
        }
        if (plain > 0) {
            emit(gi->second.first, gi->second.second, 0.0f, gemBase, 0,
                 static_cast<std::uint32_t>(plain));
        }
    }
    return n;
}

// Ensure the carried item instance has a minted uid + return its xList. Mirrors
// MenuSocket's mint-in-place (worn) / drop-stamp-pickup (plain) flow, standalone
// so the menu path is untouched. Returns nullptr on failure; a_outUid = the uid.
static RE::ExtraDataList* ApiEnsureInstanceXList(RE::Actor* a_owner, RE::TESBoundObject* a_itemForm,
                                                 std::uint16_t a_itemUid, std::uint16_t& a_outUid) {
    const RE::FormID base = a_itemForm->GetFormID();
    if (a_itemUid) {
        if (auto* xl = FindInstanceXList(a_owner, a_itemForm, a_itemUid)) {
            a_outUid = a_itemUid;
            return xl;
        }
        // A nonzero uid is an item IDENTITY, not a hint. If it's gone (traded away,
        // uid rewritten), refuse — NEVER fall through and mint/socket a different
        // copy of the same base (which could be the actor's worn enchanted piece).
        // Minting is only for the uid==0 "any fresh instance of this base" case.
        spdlog::warn("[api] item {:08X}/{} not found on actor — stale uid, socket refused", base,
                     a_itemUid);
        return nullptr;
    }
    // Un-minted worn gear: mint in place on a worn xList carrying no foreign enchant.
    if (auto* changes = a_owner->GetInventoryChanges(); changes && changes->entryList) {
        for (auto* e : *changes->entryList) {
            if (!e || e->object != a_itemForm || !e->extraLists) {
                continue;
            }
            for (auto* xw : *e->extraLists) {
                if (xw && IsWornXList(xw) && !xw->GetByType<RE::ExtraUniqueID>() &&
                    !xw->HasType(RE::ExtraDataType::kEnchantment)) {
                    const std::uint16_t uid = MintUID(base);
                    xw->Add(new RE::ExtraUniqueID(base, uid));
                    a_outUid = uid;
                    spdlog::info("[api] minted worn instance {:08X}/{} in place", base, uid);
                    return xw;
                }
            }
        }
    }
    // Plain (unworn) stack: drop-stamp-pickup so the ENGINE mints the extra list.
    const auto dropped =
        a_owner->RemoveItem(a_itemForm, 1, RE::ITEM_REMOVE_REASON::kDropping, nullptr, nullptr);
    if (auto ref = dropped.get()) {
        ref->extraList.SetOwner(a_owner->GetActorBase());  // never theft (m17b)
        const std::uint16_t uid = MintUID(base);
        ref->extraList.Add(new RE::ExtraUniqueID(base, uid));
        a_owner->PickUpObject(ref.get(), 1, false, false);
        if (auto* xl = FindInstanceXList(a_owner, a_itemForm, uid)) {
            a_outUid = uid;
            spdlog::info("[api] minted instance {:08X}/{} via drop/pickup", base, uid);
            return xl;
        }
        ref->Disable();
        ref->SetDelete(true);
        a_owner->AddObjectToContainer(a_itemForm, nullptr, 1, nullptr);
        spdlog::warn("[api] PickUpObject refused for {:08X} — item returned, socket aborted", base);
    }
    return nullptr;
}

// MAIN-THREAD task (queued from IMEO::UnsocketGem). Unsockets slot a_slot and
// returns the gem to the ACTOR'S OWN inventory (never the shared pouch).
void ApiUnsocketGem(RE::FormID a_actorID, RE::FormID a_itemBase, std::uint16_t a_itemUid,
                    std::uint8_t a_slot) {
    auto* actor = RE::TESForm::LookupByID<RE::Actor>(a_actorID);
    auto* form = RE::TESForm::LookupByID<RE::TESBoundObject>(a_itemBase);
    if (!actor || !form) {
        return;
    }
    auto  it = g_sockets.find(MakeKey(a_itemBase, a_itemUid, a_slot));
    auto* xl = FindInstanceXList(actor, form, a_itemUid);
    if (it == g_sockets.end() || !xl) {
        spdlog::warn("[api] UnsocketGem: {:08X}/{}[{}] rec={} xl={}", a_itemBase, a_itemUid, a_slot,
                     it != g_sockets.end(), xl != nullptr);
        return;
    }
    const SocketRecord rec = it->second;
    auto               gemIt = g_gemByGid.find(rec.gid);
    int                li = std::clamp<int>(rec.level, 1, 5) - 1;
    if (gemIt != g_gemByGid.end()) {
        while (li > 0 && !g_gems[gemIt->second].items[li]) {
            --li;
        }
    }
    if (gemIt == g_gemByGid.end() || !g_gems[gemIt->second].items[li]) {
        spdlog::warn("[api] UnsocketGem: gem '{}' unresolved this load order — left socketed",
                     rec.gid);
        return;  // never erase: GiveGemInstance* would no-op and destroy the gem
    }
    g_sockets.erase(it);
    RebuildInstanceEnchant(form, xl, actor);  // owner-correct: no follower cap-strip
    if (IsWornXList(xl)) {
        EquipCycleWorn(actor, form, xl);  // m23c: real teardown of the removed ability
        if (actor->IsPlayerRef() && WornGidCount(rec.gid) >= 2) {
            ReapplyWornSockets(true, true, false);  // m35c: player cap redistribution
        }
    }
    GiveGemInstanceToActor(actor, gemIt->second, rec.level, rec.xp);
    spdlog::info("[api] UnsocketGem {:08X}: {:08X}/{}[{}] '{}' L{} xp={:.0f} -> own inventory",
                 a_actorID, a_itemBase, a_itemUid, a_slot, rec.gid, rec.level, rec.xp);
}

// MAIN-THREAD task (queued from IMEO::SocketGem). Sockets a gem FROM the actor's
// own inventory into slot a_slot; an evicted gem returns to the actor's OWN
// inventory. Mirrors MenuSocket's validation with actor-inventory source/sink.
void ApiSocketGem(RE::FormID a_actorID, RE::FormID a_itemBase, std::uint16_t a_itemUid,
                  std::uint8_t a_slot, RE::FormID a_gemBase, std::uint16_t a_gemUid) {
    auto* actor = RE::TESForm::LookupByID<RE::Actor>(a_actorID);
    auto* itemForm = RE::TESForm::LookupByID<RE::TESBoundObject>(a_itemBase);
    auto* gemForm = RE::TESForm::LookupByID<RE::TESObjectMISC>(a_gemBase);
    auto  gemMap = g_gemByItem.find(a_gemBase);
    if (!actor || !itemForm || !gemForm || gemMap == g_gemByItem.end()) {
        return;
    }
    const int  gemIdx = gemMap->second.first;
    const bool gemIsSupport = g_gems[gemIdx].def->isSupport;
    const bool gemIsArmor = g_gems[gemIdx].def->isArmor;
    const int  cap = SocketCapacity(itemForm);
    if (cap <= 0 || a_slot >= cap) {
        spdlog::warn("[api] SocketGem: slot {} invalid (cap {})", a_slot, cap);
        return;
    }
    if (gemIsSupport && cap < 2) {
        spdlog::warn("[api] SocketGem: support gem needs a dual-socket item");
        return;
    }
    std::uint16_t uid = 0;
    auto*         xl = ApiEnsureInstanceXList(actor, itemForm, a_itemUid, uid);
    if (!xl) {
        spdlog::warn("[api] SocketGem: item {:08X}/{} not on actor {:08X}", a_itemBase, a_itemUid,
                     a_actorID);
        return;
    }
    bool ourSockets = false;
    for (int s = 0; s < cap; ++s) {
        if (g_sockets.contains(MakeKey(a_itemBase, uid, static_cast<std::uint8_t>(s)))) {
            ourSockets = true;
        }
    }
    if (xl->HasType(RE::ExtraDataType::kEnchantment) && !ourSockets) {
        spdlog::warn("[api] SocketGem: item already carries a foreign enchant");
        return;
    }
    if (gemIsSupport) {
        for (int s = 0; s < cap; ++s) {
            if (s == a_slot) {
                continue;
            }
            auto sit = g_sockets.find(MakeKey(a_itemBase, uid, static_cast<std::uint8_t>(s)));
            if (sit == g_sockets.end()) {
                continue;
            }
            auto sgi = g_gemByGid.find(sit->second.gid);
            if (sgi != g_gemByGid.end() && g_gems[sgi->second].def->isSupport) {
                spdlog::warn("[api] SocketGem: item already holds a support gem");
                return;
            }
        }
    }
    if (!gemIsSupport && gemIsArmor != itemForm->Is(RE::FormType::Armor) &&
        !ItemHasConduit(a_itemBase, uid)) {
        spdlog::warn("[api] SocketGem: gem domain doesn't fit that gear");
        return;
    }
    // Resolve the incoming gem from the ACTOR's own inventory.
    int          level = gemMap->second.second;
    float        xp = 0.0f;
    bool         hadRec = false;
    SocketRecord saved{};
    RE::ExtraDataList* gemXL = nullptr;
    if (a_gemUid) {
        gemXL = FindInstanceXList(actor, gemForm, a_gemUid);
        if (auto git = g_sockets.find(MakeKey(a_gemBase, a_gemUid)); git != g_sockets.end()) {
            saved = git->second;
            hadRec = true;
            level = saved.level;
            xp = saved.xp;
            g_sockets.erase(git);
        }
        if (!gemXL) {
            spdlog::warn("[api] SocketGem: gem {:08X}/{} not in actor inventory", a_gemBase,
                         a_gemUid);
            if (hadRec) {
                g_sockets[MakeKey(a_gemBase, a_gemUid)] = saved;
            }
            return;
        }
    } else {
        const bool holds =
            !actor->GetInventoryCounts([&](RE::TESBoundObject& o) { return &o == gemForm; }).empty();
        if (!holds) {
            spdlog::warn("[api] SocketGem: plain gem {:08X} not in actor inventory", a_gemBase);
            return;
        }
    }
    // Evict any gem already in the target slot → the actor's OWN inventory.
    if (auto occ = g_sockets.find(MakeKey(a_itemBase, uid, a_slot)); occ != g_sockets.end()) {
        const SocketRecord oldRec = occ->second;
        auto               oldIt = g_gemByGid.find(oldRec.gid);
        int                oli = std::clamp<int>(oldRec.level, 1, 5) - 1;
        if (oldIt != g_gemByGid.end()) {
            while (oli > 0 && !g_gems[oldIt->second].items[oli]) {
                --oli;
            }
        }
        if (oldIt == g_gemByGid.end() || !g_gems[oldIt->second].items[oli]) {
            spdlog::warn("[api] SocketGem: evicted gem '{}' unresolved — abort", oldRec.gid);
            if (hadRec) {
                g_sockets[MakeKey(a_gemBase, a_gemUid)] = saved;
            }
            return;
        }
        g_sockets.erase(occ);
        GiveGemInstanceToActor(actor, oldIt->second, oldRec.level, oldRec.xp);
    }
    if (!StampInstance(itemForm, xl, gemIdx, level, a_slot, xp, actor)) {
        if (hadRec) {
            g_sockets[MakeKey(a_gemBase, a_gemUid)] = saved;
        }
        return;
    }
    if (IsWornXList(xl)) {
        if (actor->IsPlayerRef() && WornGidCount(g_gems[gemIdx].def->gid) > 2) {
            ReapplyWornSockets(true, true, false);
        } else {
            ApplyWornAbility(actor, itemForm, xl, xl->HasType(RE::ExtraDataType::kWornLeft));
        }
    }
    actor->RemoveItem(gemForm, 1, RE::ITEM_REMOVE_REASON::kRemove, gemXL, nullptr);
    spdlog::info("[api] SocketGem {:08X}: '{}' L{} -> {:08X}/{}[{}]", a_actorID,
                 g_gems[gemIdx].def->gid, level, a_itemBase, uid, a_slot);
}

// ABI v4: MEO_API's kTheme_ / kGemClass_ / kSupport_ numbers ARE the catalog
// enums. A reorder of GemCatalog.h's enums must fail here, not ship silently.
static_assert(static_cast<std::uint8_t>(meo::Theme::kFire) == MEO_API::kTheme_Fire &&
              static_cast<std::uint8_t>(meo::Theme::kFrost) == MEO_API::kTheme_Frost &&
              static_cast<std::uint8_t>(meo::Theme::kShock) == MEO_API::kTheme_Shock &&
              static_cast<std::uint8_t>(meo::Theme::kArcane) == MEO_API::kTheme_Arcane &&
              static_cast<std::uint8_t>(meo::Theme::kDrain) == MEO_API::kTheme_Drain &&
              static_cast<std::uint8_t>(meo::Theme::kMartial) == MEO_API::kTheme_Martial &&
              static_cast<std::uint8_t>(meo::Theme::kRoguish) == MEO_API::kTheme_Roguish &&
              static_cast<std::uint8_t>(meo::Theme::kHoly) == MEO_API::kTheme_Holy &&
              static_cast<std::uint8_t>(meo::Theme::kUtility) == MEO_API::kTheme_Utility &&
              static_cast<std::uint8_t>(meo::Theme::kCount) == MEO_API::kTheme_Utility + 1,
              "MEO_API kTheme_* must match meo::Theme");
static_assert(static_cast<std::uint8_t>(meo::GemClass::kSkill) == MEO_API::kGemClass_Skill &&
              static_cast<std::uint8_t>(meo::GemClass::kLinear) == MEO_API::kGemClass_Linear &&
              static_cast<std::uint8_t>(meo::GemClass::kResist) == MEO_API::kGemClass_Resist &&
              static_cast<std::uint8_t>(meo::GemClass::kBinary) == MEO_API::kGemClass_Binary &&
              static_cast<std::uint8_t>(meo::GemClass::kAbsorb) == MEO_API::kGemClass_Absorb &&
              static_cast<std::uint8_t>(meo::GemClass::kControl) == MEO_API::kGemClass_Control &&
              static_cast<std::uint8_t>(meo::GemClass::kStagger) == MEO_API::kGemClass_Stagger &&
              static_cast<std::uint8_t>(meo::GemClass::kSoulTrap) == MEO_API::kGemClass_SoulTrap &&
              static_cast<std::uint8_t>(meo::GemClass::kSupport) == MEO_API::kGemClass_Support &&
              static_cast<std::uint8_t>(meo::GemClass::kOther) == MEO_API::kGemClass_Other,
              "MEO_API kGemClass_* must match meo::GemClass");
static_assert(static_cast<std::uint8_t>(meo::SupportType::kNone) == MEO_API::kSupport_None &&
              static_cast<std::uint8_t>(meo::SupportType::kFocus) == MEO_API::kSupport_Focus &&
              static_cast<std::uint8_t>(meo::SupportType::kConduit) == MEO_API::kSupport_Conduit &&
              static_cast<std::uint8_t>(meo::SupportType::kEcho) == MEO_API::kSupport_Echo,
              "MEO_API kSupport_* must match meo::SupportType");

class MEOInterface : public MEO_API::IMEO {
public:
    std::uint32_t Version() override { return MEO_API::kABIVersion; }

    int GetSocketCapacity(RE::TESBoundObject* a_itemBase) override {
        return a_itemBase ? SocketCapacity(a_itemBase) : 0;
    }

    std::uint32_t GetActorGems(RE::Actor* a_actor, MEO_API::GemInfo* a_out,
                               std::uint32_t a_max) override {
        return ApiScanActorGems(a_actor, a_out, a_max, /*wornOnly=*/true);
    }

    std::uint32_t GetActorGemsCarried(RE::Actor* a_actor, MEO_API::GemInfo* a_out,
                                      std::uint32_t a_max) override {
        return ApiScanActorGems(a_actor, a_out, a_max, /*wornOnly=*/false);
    }

    bool MoveGems(RE::Actor* a_actor, RE::FormID a_fromBase, std::uint16_t a_fromUid,
                  RE::FormID a_toBase, std::uint16_t a_toUid) override {
        if (!a_actor) {
            return false;
        }
        const RE::FormID actorID = a_actor->GetFormID();
        SKSE::GetTaskInterface()->AddTask([actorID, a_fromBase, a_fromUid, a_toBase, a_toUid]() {
            ApiMoveGems(actorID, a_fromBase, a_fromUid, a_toBase, a_toUid);
        });
        return true;
    }

    // ── ABI v3 ──────────────────────────────────────────────────────────────
    int GetEmptySocketCount(RE::Actor* a_actor, RE::FormID a_itemBase,
                            std::uint16_t a_itemUid) override {
        auto* form = a_itemBase ? RE::TESForm::LookupByID<RE::TESBoundObject>(a_itemBase) : nullptr;
        if (!a_actor || !form) {
            return 0;
        }
        const int cap = SocketCapacity(form);
        if (cap <= 0) {
            return 0;
        }
        // A nonzero uid names a specific instance — 0 if the actor doesn't carry it.
        // (uid==0 asks "what could this base hold": capacity, nothing filled yet.)
        if (a_itemUid && !FindInstanceXList(a_actor, form, a_itemUid)) {
            return 0;
        }
        int filled = 0;
        for (int s = 0; s < cap; ++s) {
            if (g_sockets.contains(MakeKey(a_itemBase, a_itemUid, static_cast<std::uint8_t>(s)))) {
                ++filled;
            }
        }
        return cap - filled;
    }

    std::uint32_t GetGemDetails(RE::Actor* a_actor, RE::FormID a_itemBase, std::uint16_t a_itemUid,
                                MEO_API::GemDetail* a_out, std::uint32_t a_max) override {
        return ApiScanGemDetails(a_actor, a_itemBase, a_itemUid, a_out, a_max);
    }

    std::uint32_t GetLooseGems(RE::Actor* a_actor, MEO_API::LooseGemInfo* a_out,
                               std::uint32_t a_max) override {
        return ApiScanLooseGems(a_actor, a_out, a_max);
    }

    bool SocketGem(RE::Actor* a_actor, RE::FormID a_itemBase, std::uint16_t a_itemUid,
                   std::uint8_t a_slot, RE::FormID a_gemBase, std::uint16_t a_gemUid) override {
        if (!a_actor) {
            return false;
        }
        const RE::FormID actorID = a_actor->GetFormID();
        SKSE::GetTaskInterface()->AddTask([actorID, a_itemBase, a_itemUid, a_slot, a_gemBase,
                                           a_gemUid]() {
            ApiSocketGem(actorID, a_itemBase, a_itemUid, a_slot, a_gemBase, a_gemUid);
        });
        return true;
    }

    bool UnsocketGem(RE::Actor* a_actor, RE::FormID a_itemBase, std::uint16_t a_itemUid,
                     std::uint8_t a_slot) override {
        if (!a_actor) {
            return false;
        }
        const RE::FormID actorID = a_actor->GetFormID();
        SKSE::GetTaskInterface()->AddTask([actorID, a_itemBase, a_itemUid, a_slot]() {
            ApiUnsocketGem(actorID, a_itemBase, a_itemUid, a_slot);
        });
        return true;
    }

    // ── ABI v4 ──────────────────────────────────────────────────────────────
    // Reads only the catalog (immutable after kDataLoaded), never g_sockets or
    // live game state, so it is safe from any thread once g_catalogReady is set.
    bool GetGemTheme(const char* a_gid, MEO_API::GemTheme* a_out) override {
        if (!a_gid || !a_out || !g_catalogReady.load(std::memory_order_acquire)) {
            return false;
        }
        const auto gi = g_gemByGid.find(std::string_view(a_gid));
        if (gi == g_gemByGid.end()) {
            return false;
        }
        const ResolvedGem& rg = g_gems[gi->second];
        const meo::GemDef* d = rg.def;
        MEO_API::GemTheme t{};
        t.theme = static_cast<std::uint8_t>(d->theme);
        t.gemClass = static_cast<std::uint8_t>(d->gclass);
        t.supportType = static_cast<std::uint8_t>(d->supportType);
        // Same element rule as GemPerkMult (element perks) and IsElementalGem (Echo); keep all three in sync. Focus is by class, not by element.
        const bool chaos = std::strcmp(d->gid, "chaos") == 0;
        if (d->theme == meo::Theme::kFire || chaos) t.elements |= MEO_API::kElement_Fire;
        if (d->theme == meo::Theme::kFrost || chaos) t.elements |= MEO_API::kElement_Frost;
        if (d->theme == meo::Theme::kShock || chaos) t.elements |= MEO_API::kElement_Shock;
        t.isArmor = d->isArmor;
        t.isSupport = d->isSupport;
        t.minted = rg.minted;
        t.active = rg.mgef != nullptr || d->isSupport;
        // The gem a linked Conduit applies in its place when it sits in an item of
        // the OTHER domain (ApplyItem's conduitTarget). A support is never the
        // remapped partner, and an inactive normal gem is skipped before the remap.
        if (!d->isSupport && rg.mgef) {
            if (const ResolvedGem* sib = ConduitSibling(&rg, !d->isArmor)) {
                std::snprintf(t.conduitSibling, sizeof(t.conduitSibling), "%s", sib->def->gid);
            }
        }
        *a_out = t;
        return true;
    }
};
MEOInterface g_meoInterface;

// Inter-plugin API request handler — registered as a WILDCARD listener
// (RegisterListener(OnApiMessage, nullptr)). SKSE buckets listeners by SENDER and a
// directed Dispatch(receiver="MEO") is delivered only WITHIN the dispatcher's own
// bucket, so MEO's "SKSE"-bucket OnMessage never sees an inter-plugin request. A
// nullptr-sender listener sits in every plugin's bucket and receives them (the
// SKEE/RaceMenu pattern; TrueHUD/TDM-style APIs are GetProcAddress exports, not
// messaging). It ignores every type but our own magic value, so the SKSE lifecycle
// messages it also receives here are no-ops (OnMessage owns those).
void OnApiMessage(SKSE::MessagingInterface::Message* message) {
    if (!message || message->type != MEO_API::kMessage_RequestInterface) {
        return;
    }
    if (message->data && message->dataLen >= sizeof(MEO_API::InterfaceRequest)) {
        auto* req = static_cast<MEO_API::InterfaceRequest*>(message->data);
        req->out = (req->abiVersion >= 1) ? &g_meoInterface : nullptr;
        spdlog::info("[api] IMEO handed to '{}' (abi {})",
                     message->sender ? message->sender : "?", req->abiVersion);
    }
}

void OnMessage(SKSE::MessagingInterface::Message* message) {
    switch (message->type) {
    case SKSE::MessagingInterface::kDataLoaded:
        LoadCalibration();
        ResolveCatalog();
        g_catalogReady.store(true, std::memory_order_release);  // ABI v4 GetGemTheme
        ReadConfig();
        CacheEnchHumSndr();  // [snd] cache the 4 MAGEnchantedUnsheathe SNDR defs for the windowed mute
        RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESSpellCastEvent>(SpellCastSink::GetSingleton());
        RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESDeathEvent>(DeathSink::GetSingleton());
        RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESHitEvent>(HitSink::GetSingleton());  // m36 Echo AoE
        RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESEquipEvent>(EchoEquipSink::GetSingleton());  // m37 Echo aura cache-dirty
        RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESCellAttachDetachEvent>(CellAttachSink::GetSingleton());
        RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESContainerChangedEvent>(ContainerSink::GetSingleton());
        RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESObjectLoadedEvent>(ObjectLoadedSink::GetSingleton());
        SKSE::GetCrosshairRefEventSource()->AddEventSink(CrosshairSink::GetSingleton());
        RE::UI::GetSingleton()->AddEventSink<RE::MenuOpenCloseEvent>(MenuSink::GetSingleton());
        StartEchoHeartbeat();  // m36: Echo armor follower-share
        if (auto* console = RE::ConsoleLog::GetSingleton()) {
            console->Print(std::format("MEO native v{} loaded", kMEOVersion).c_str());
        }
        spdlog::info("kDataLoaded: MEO M6 live; SpellCast + Death + CellAttach + CrosshairRef sinks + render/input hooks");
        break;
    case SKSE::MessagingInterface::kPreLoadGame:
        // [snd] EARLIEST per-load signal — fires BEFORE the save deserializes, i.e.
        // before the black-screen actor-restore where the stacked enchant hum plays.
        // Arm the mute IMMEDIATELY (don't wait for MEO's rebuild, which runs later)
        // with a generous fallback deadline; kPostLoadGame shortens it once the load
        // actually completes. Lazy-cache in case kDataLoaded timing ever shifts.
        CacheEnchHumSndr();
        OpenEnchHumMuteWindow(30000);  // immediate mute + 30s fallback blanket
        spdlog::info("[snd] load-in mute armed (immediate)");
        break;
    case SKSE::MessagingInterface::kPostLoadGame:
    case SKSE::MessagingInterface::kNewGame:
        // [snd] Load completed — belt-mute (in case kPreLoadGame was missed) then set
        // the restore ~4s out so draws shortly after load-in settle hum normally. A
        // MEO rebuild running around here re-extends via OpenEnchHumMuteWindow.
        CacheEnchHumSndr();
        SetEnchHumMuteDeadline(4000);  // set deadline BEFORE applying, so a present tick
        ApplyEnchHumMute();            // between the two can't see muted+expired and restore
        // After LoadCallback/Revert — co-save flags are current here.
        SKSE::GetTaskInterface()->AddTask([]() {
            EnsurePlayerSetup();
            RefreshPerks();
            // m23: convert enchanted generics the player already owns
            // (mid-save installs; new acquisitions convert via ContainerSink).
            // xp/hooks: this is the ONE pass where stranded-record reclaim runs —
            // the legitimate stranded/TRAP-2 case lives here, and confining it here
            // keeps it out of in-session transfers (RekeyTransferredSockets owns those).
            if (auto* player = RE::PlayerCharacter::GetSingleton()) {
                // m53c: durable-uid heal MUST precede ConvertInventory — the sweep's
                // in-place uid mint (StampInstance xl->Add) would otherwise give an
                // unworn uid-less TRAP-2 item a TRANSIENT uid that dies next save, and
                // Heal (uid-less-only) would then never see it. Running first, it drops/
                // pickups a DURABLE uid so the heal sticks; the sweep then just stamps it.
                HealUidlessMeoItems(player);
                g_postLoadSweep = true;
                ConvertInventory(player);
                g_postLoadSweep = false;
            }
            EnsurePouchRef();     // m27: gems live in the hidden pouch container
            RouteGemsToPouch();
            if (g_needSeedDiscoveries) { SeedDiscoveries(); g_needSeedDiscoveries = false; }
            CheckGemDiscoveries();  // m37: study newly-acquired gem families
            TryPlaceHandPlaced();  // m36i: place persistent hand-placed gems now (Offering Box);
                                   // temporary boss-chest refs place on cell-attach
            // m32d: recovery runs EVERY load — the creation-only gate missed
            // saves holding an alive-but-looted pouch (saved between purge
            // cycles). A healthy load strands nothing and this no-ops. Remaining
            // false positives: a gem in a WORLD chest (log names it loudly), and —
            // pre-v12 — a gem in a FOLLOWER's inventory; v12 records the holder
            // (RecoverStrandedGems audits actor-held records against that follower,
            // never recovering an unverifiable/unloaded one) so ABI-v3 follower
            // gems are no longer duplicated on load.
            g_pouchCreatedThisLoad = false;
            RecoverStrandedGems();
            if (g_purgeSupportGems) {  // m36l: dev cleanup, after recovery so nothing lingers
                PurgeLooseSupportGems();
            }
            if (auto* pouch = PouchRef()) {  // status is never ambiguous again
                int inst = 0, plain = 0;
                for (const auto& [obj, data] : pouch->GetInventory(
                         [](RE::TESBoundObject& o) { return o.Is(RE::FormType::Misc); })) {
                    if (data.first <= 0 || !g_gemByItem.contains(obj->GetFormID())) {
                        continue;
                    }
                    int withUid = 0;
                    if (data.second && data.second->extraLists) {
                        for (auto* xl : *data.second->extraLists) {
                            withUid += xl && xl->GetByType<RE::ExtraUniqueID>() ? 1 : 0;
                        }
                    }
                    inst += withUid;
                    plain += data.first - withUid;
                }
                spdlog::info("[pouch] ref {:08X} alive: {} gem instance(s), {} plain",
                             g_pouchRefID, inst, plain);
            } else {
                spdlog::warn("[pouch] NO POUCH after ensure — gems would stay in inventory");
            }
        });
        ScheduleReapplyWornSockets();  // re-activate worn gem effects (deferred + retried)
        break;
    default:
        break;
    }
}

// Papyrus: MEO_MCM.GetDLLVersion() -> the loaded plugin's version string. Kept as
// a Papyrus/console-accessible accessor for the LIVE dll version (debugging a
// stale-DLL mismatch). The MCM Debug-page readout itself is build-stamped from
// kMEOVersion in config.json (MRO's style — no ModSetting round-trip to go blank).
RE::BSFixedString GetDLLVersion(RE::StaticFunctionTag*) { return kMEOVersion; }

bool RegisterPapyrus(RE::BSScript::IVirtualMachine* a_vm) {
    a_vm->RegisterFunction("GetDLLVersion", "MEO_MCM", GetDLLVersion);
    spdlog::info("[papyrus] registered MEO_MCM.GetDLLVersion() -> {}", kMEOVersion);
    return true;
}

}  // namespace

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    SetupLog();
    menuhook::Install();     // must be written before the renderer initializes
    // [snd] enchanted-unsheathe hum: windowed source-mute (globals near NowMs). The
    // window is opened by MEO's own actions; the D3D-present tick applies/restores it.
    spdlog::info("[snd] enchant-hum windowed mute active (MAGEnchantedUnsheathe 001037D6-9, staticAttenuation)");

    const auto gameVersion = REL::Module::get().version();
    spdlog::info("MEO native v{} loading; runtime {}", kMEOVersion, gameVersion.string());
    // 1.6.1179 (GOG) shares the 1.6.1170 code byte for byte (MFO-verified, incl. the
    // input hook 68617+0x7B), so it takes the same hooks and offsets.
    if (gameVersion != REL::Version(1, 6, 1170, 0) && gameVersion != REL::Version(1, 6, 1179, 0)) {
        spdlog::warn("Untested runtime {} (built against 1.6.1170 / 1.6.1179 GOG)", gameVersion.string());
    }

    SKSE::GetPapyrusInterface()->Register(RegisterPapyrus);  // MEO_MCM.GetDLLVersion()

    auto* serialization = SKSE::GetSerializationInterface();
    serialization->SetUniqueID(kSerID);
    serialization->SetSaveCallback(SaveCallback);
    serialization->SetLoadCallback(LoadCallback);
    serialization->SetRevertCallback(RevertCallback);

    SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
    // Second, WILDCARD listener for inter-plugin API requests (SKEE pattern): SKSE
    // routes a directed Dispatch only within the dispatcher's own sender-bucket, so
    // the "SKSE"-bucket OnMessage above never receives them (Fable, ENGINE_NOTES §"SKSE
    // messaging routing"). A nullptr sender sits in every bucket.
    SKSE::GetMessagingInterface()->RegisterListener(nullptr, OnApiMessage);  // (sender, callback): null = wildcard bucket
    spdlog::info("SKSEPluginLoad complete; serialization + messaging (+ inter-plugin API) registered");
    return true;
}
