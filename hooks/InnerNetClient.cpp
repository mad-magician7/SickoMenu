#include "pch-il2cpp.h"
#include "_hooks.h"
#include "utility.h"
#include "state.hpp"
#include "game.h"
#include "logger.h"
#include "utility.h"
#include "replay.hpp"
#include "profiler.h"
#include <sstream>
#include "esp.hpp"
#include "toasts.hpp"
#include "console.hpp"
#include <chrono>
#include <algorithm>
#include <vector>
#include <map>
#include <cmath>
#include <cstring>
#include "achievements.hpp"
#include "shields.h"
#include "glitchsearch.h"

using namespace std::string_view_literals;

static bool autoStartedGame = false;
static bool autoEndedGame = false;
static float autoEndGameTimer = 0.f;
extern bool editingAutoStartPlayerCount;

// ===================================================================================
//  Level farm helpers (manual "Level Farm" button + Auto Level Farm)
// ===================================================================================

// If true, an unexpected disconnect in the middle of an Auto Level Farm run switches Auto Level Farm OFF.
// If false (default) the current run is stopped cleanly and Auto Level Farm restarts in a fresh lobby.
static constexpr bool kAutoFarmStopOnDisconnect = false;

static uint32_t s_disconnectEvents = 0;        // bumped by the disconnect hooks, lets the farm notice a drop instantly
static bool     s_farmLeaveRequested = false;  // ExitGame already issued for the current "leave lobby" step
static bool     s_farmLeaveCountsAsRound = false;
static uint32_t s_createDisconnectSnapshot = 0;

// After fully leaving a session, wait this long on the main menu before touching Create Game.
// Logs: a create ~2s after leaving gets an Error disconnect from the server, ~3s after works every time.
static constexpr float kMenuSettleSeconds = 0.5f;
// After a create that FAILED (never appeared / got disconnected) the retry waits this long instead. Retrying ~1-2s after a failed
// attempt is what got the 'Error' (reason 17) disconnects in the logs; normal leave -> create keeps the short wait above.
static constexpr float kFailedCreateSettleSeconds = 3.f;
// If confirming Create Game throws and the game has not started connecting, wait this much longer before confirming again.
static constexpr float kConfirmRetryExtraWait = 1.f;
static float    s_settleTarget = kMenuSettleSeconds;   // settle for the current leave (short normally, longer after a failed create)
// The game needs ~1-2s to create a lobby. This is only the "it never came" watchdog for that, not a delay.
static constexpr float kCreateWaitSeconds = 8.f;

static bool     s_menuResetPending = false;   // a create attempt failed -> its Create Game screen is stale, reload the menu
static float    s_menuSettle = 0.f;
static uint32_t s_settleDisconnectSeen = 0;
static int      s_createInterrupts = 0;       // consecutive creates cut short by a disconnect on the same server

// ===================================================================================
//  Fast drain: quick cycles that never load the round (modelled on SkyMenu's "Fast drain 3").
//    start  -> the server's StartGame message is swallowed (no ship, no intro, no roles)
//           -> we send the EndGame message ourselves
//           -> the server's EndGame is let through, but AmongUsClient::OnGameEnd is skipped (no end screen)
//           -> JoinGame() puts us straight back into the lobby.
//  Only meant for the glitched farm servers. Set kFastDrain to false for the normal quick cycle.
//  Stages: 0 idle | 1 start sent, waiting for the server's StartGame | 2 EndGame sent, waiting for the
//  server's EndGame | 3 EndGame received, rejoining the lobby.
// ===================================================================================
static constexpr bool  kFastDrain = true;
static constexpr float kFastStepTimeout = 3.f;   // watchdog for each network step (not a delay)
static constexpr float kFastJoinGrace = 0.f;     // lobby must stay ready this long after the rejoin (was 0.08; 0 = finish the cycle the moment the rejoin is done)
static constexpr bool  kFastChainCycles = true;  // finish a cycle and start the next one in the SAME frame (was 2 idle frames, ~0.034s per cycle)
static constexpr bool  kFastPipelineEnd = true;  // send EndGame right behind StartGame instead of waiting for the StartGame echo (saves one round trip per cycle).
// Switches itself off for the session if the server doesn't answer it or kicks us for it.
static constexpr int   kFastDrainFps = 1000;     // frame cap while draining (State.GameFPS = 60 made every step of a cycle wait for the next 16.7ms frame)
static constexpr bool  kFastQuietLog = true;     // while draining, only important debug lines are written (the logger reopened the log file for each of ~40 lines per cycle)
static constexpr float kFastJoinTimeout = 8.f;   // watchdog for the whole rejoin
static constexpr int   kFastMaxFails = 3;        // this many failed fast cycles in a row -> normal quick cycle

static int   s_fastStage = 0;
static float s_fastSince = 0.f;       // realtime the current stage was entered
static float s_fastCycleStart = 0.f;  // realtime the cycle was armed
static bool  s_fastFailed = false;    // something threw inside the message hook
static bool  s_fastRejoin = false;    // OnGameEnd was skipped -> JoinGame is due
static bool  s_fastJoinSent = false;
static float s_fastJoinAt = -1.f;
static float s_fastLobbyAt = -1.f;    // realtime the lobby became ready after the rejoin
static int   s_fastFails = 0;
static bool  s_fastDisabled = false;
static int   s_fastRounds = 0;

// The server only pays a level to players it saw load the round scene. Skipping the OnlineGame reload also skips the messages
// the game sends once that scene is loaded (GameData/SceneChange "OnlineGame", then GameData/Ready), so after a skipped reload we
// send them ourselves (FastDrainSendSceneMessages). If the grants still come back null, the skip is switched off again.
static constexpr bool kFastPreferGameSend = true;    // call the game's own SendSceneChange(string) if it can be found (valid packet by construction)
static constexpr bool kFastSendSceneChange = true;   // hand-built fallback: GameData(5) / SceneChange(6): clientId, "OnlineGame"
static constexpr bool kFastSendReady = false;        // hand-built Ready(7) got us kicked (reason 10, Hacking) together with SceneChange - keep OFF
static constexpr int  kFastMaxNullGrants = 2;        // this many null XpGrantResults in a row after skipped reloads -> reload the scene again
static bool s_fastSceneSent = false;                 // scene messages already sent for the CURRENT rejoin
static constexpr bool kFastFirstRoundEnd = true;     // the kill round's own end skips the end screen too: EndGame -> swallow OnGameEnd -> JoinGame -> normal scene reload -> lobby
static bool s_fastFirstRound = false;                // the current fast end belongs to the kill round (not to a drain cycle)
static bool s_firstEndDisabled = false;              // a fast first-round end failed once: normal end screen for the rest of the session
static bool s_fastPrevSkipped = false;               // the rejoin that led into the CURRENT cycle skipped the scene reload
static int  s_fastNullGrants = 0;                    // consecutive null grants that followed a skipped reload
static bool s_fastPipelined = false;                 // the CURRENT cycle sent EndGame behind StartGame (kFastPipelineEnd)
static bool s_fastStartSwallowed = false;            // ... and its StartGame echo has been swallowed already
static bool s_fastPipelineUsed = false;              // at least one pipelined cycle ran in this session
static bool s_fastPipelineDisabled = false;          // a pipelined cycle timed out / got us kicked: back to waiting for the StartGame echo
// ===================================================================================
//  Quick-drain level tracking
// ===================================================================================
// Periodic real-round level checks are disabled for now. The farm keeps running fast
// cycles until the lobby/create flow itself fails or the initial lobby sanity check
// rejects it. Keep this compatibility function because other files may reference it.
int FarmEstimatedLevel() { return -1; }

// ===================================================================================
//  Level / XP diagnostics for the Auto Level Farm. Everything is tagged so the log can be filtered:
//    [STATS]  saved level / xp / bar, every change, plus snapshots at phases / joins / messages
//    [XP]     the server's own XpGrantResult for every EndGame (granted xp, old xp, bar, levels)
//    [FREEZE] level-ups that did / did not consume xp, bar curve, refunds, anything odd
//    [CALC]   payout, xp per second, pool -> levels, drain speed, levels per minute of every lobby
//    [TUNE]   one CSV line per finished lobby (frames, xp, levels, times, levels/min)
// ===================================================================================
// MEASURED (15 players, 40 packed RPCs per frame), whole-lobby levels per minute with a 5s end delay:
//   800 frames 45.0 | 1500 frames 44.7 (6 runs) | 1800 frames 42.5 | 2500 frames 38.1 | 300 frames + 15s 22
// An end delay of 0 pays ~nothing at any kill count, so never go below 5s. XP grows ~quadratically with the kills but every
// level costs more than the last, so 800-1500 frames is the flat top of the curve and the 99-level cap is not worth chasing.
static constexpr float kEndDelayDefault = 1.f;         // end delay before the round ends (do not remove it entirely it pays nothing)
// ANTICHEAT: the server kicked us (reason 10, Hacking) in 5 of 11 lobbies, always once a lobby had paid 51 to 69 levels (never earlier;
// 6 lobbies that paid 73 got through, so it is a chance that grows with the levels, not a hard line). A recording of this farm stopped at
// level 50 too. So a lobby now pays about 50 levels: the first round pays level 1, then kLobbyCapHard fast cycles pay one level each,
// and the kill round is shortened so its xp pool buys just a little more than that (50 levels cost 33.5k xp, 1500 frames paid 93k).
static constexpr int   kDefaultKillFrames = 925;      // kill frames of every farm round (40 packed RPCs per frame at 15 players); 1500 paid 93k xp = 73 levels
static constexpr bool  kCapFollowsPool = true;         // fast cycles per lobby = levels the xp pool buys (real cost table below)
static constexpr int   kLobbyCapFallback = 52;         // cycles per lobby until the pool is known (49 fast cycles + the first round = level 50)
static constexpr int   kLobbyLevelMax = 99;            // the grant reports max 99: nothing past this is ever paid
static constexpr int   kLobbyCapHard = 52;             // hard cap: counted fast cycles per lobby (49 + the first round's own level = 50 levels, see ANTICHEAT above)
static constexpr double kMinLobbySeconds = 60.0;       // lobbies shorter than this are scored as if they took this long; 0 = off
static constexpr bool  kStopWhenPoolEmpty = true;      // leave as soon as a cycle's grant says "not levelled up"
// ---- Game tab status line: Rounds | Cycles | Levels Gained | Time ----
int       g_farmLevelsGained = 0;      // levels the server paid since the farm was switched on (every grant that levelled up)
double    g_farmSince = -1.0;          // realtime the farm was switched on
int g_farmPlannedFrames = 0;                           // kill frames the current farm round started with (read by the host tab kill counter)
static int   FarmKillFrames() { return kDefaultKillFrames; }
static float FarmEndDelay() { return kEndDelayDefault; }

static bool ReadSavedStats(uint32_t& lvl, uint32_t& xp, uint32_t& next) {
    try {
        auto player = DataManager_get_Player(NULL);
        if (player == nullptr) return false;
        auto stats = PlayerData_get_Stats(player, NULL);
        if (stats == nullptr) return false;
        lvl = stats->fields.level;
        xp = stats->fields.xp;
        next = stats->fields.xpForNextLevel;
        return true;
    }
    catch (...) { return false; }
}

static std::string StatsLine() {
    uint32_t lvl = 0, xp = 0, next = 0;
    const bool ok = ReadSavedStats(lvl, xp, next);
    int lobbyLevel = -1, gameState = -1;
    try {
        if (*Game::pAmongUsClient != nullptr) gameState = (int)(*Game::pAmongUsClient)->fields._.GameState;
        if (*Game::pLocalPlayer != NULL) {
            auto pd = GetPlayerData(*Game::pLocalPlayer);
            if (pd != nullptr) lobbyLevel = (int)pd->fields.PlayerLevel + 1;
        }
    }
    catch (...) {}
    if (!ok)
        return std::format("saved=unreadable | lobbyLvl {} | spoof={}({}) | gs={} lobby={} game={}",
            lobbyLevel, (int)State.SpoofLevel, State.FakeLevel, gameState, (int)IsInLobby(), (int)IsInGame());
    return std::format("saved L{} (raw {}) xp {}/{} | lobbyLvl {} | spoof={}({}) | gs={} lobby={} game={} host={}",
        lvl + 1, lvl, xp, next, lobbyLevel, (int)State.SpoofLevel, State.FakeLevel,
        gameState, (int)IsInLobby(), (int)IsInGame(), (int)IsHost());
}

static void StatsSnapshot(const std::string& tag) {
    LOG_DEBUG("[STATS] " + tag + " | " + StatsLine());
}

static double CalcNow() { return (double)Time_get_realtimeSinceStartup(NULL); }

// ---- real level cost table, measured from the server's own grants (XpRequiredToLevelUp per level) --
// kBars[i] = xp that level i -> i+1 costs. Identical in 3 lobbies. It is steep: level 92 alone costs 12.7k.
static const int kBars[98] = {
    100, 134, 166, 196, 224, 250, 275, 299, 322, 343, 365, 385, 405, 424, 443, 462, 480, 499, 517, 535,
    553, 571, 589, 608, 626, 645, 665, 684, 705, 725, 746, 768, 791, 814, 839, 864, 890, 918, 946, 977,
    1008, 1041, 1076, 1113, 1151, 1192, 1235, 1280, 1328, 1379, 1433, 1491, 1552, 1616, 1685, 1758, 1835, 1918, 2006, 2099,
    2199, 2306, 2419, 2540, 2669, 2806, 2953, 3110, 3277, 3456, 3647, 3851, 4068, 4301, 4549, 4815, 5099, 5402, 5726, 6073,
    6444, 6840, 7264, 7717, 8201, 8719, 9273, 9866, 10499, 11177, 11902, 12677, 13507, 14394, 15343, 16358, 17444, 18606 };

// levels (counting the one the first round itself pays) that `totalXp` buys. totalXp = grant of the first round
static int CalcLevelsForXp(double totalXp) {
    int n = 0;
    while (n < kLobbyLevelMax - 1 && n < 98 && totalXp >= (double)kBars[n]) { totalXp -= (double)kBars[n]; n++; }
    return n;
}
// the saved xp after the payout is the grant minus the first level's bar
static int PoolLevels(double poolXp) { return CalcLevelsForXp(poolXp + (double)kBars[0]); }
static double CalcCostFromLevel(int fromLevel, int count) {
    double c = 0;
    for (int i = fromLevel; i < fromLevel + count; i++) c += (i >= 0 && i < 98) ? kBars[i] : (double)kBars[97] * 1.07;
    return c;
}


struct FarmCalcState {
    double lobbyStart = -1, farmStart = -1, farmEnd = -1, drainStart = -1, drainEnd = -1;
    double roundStart = -1, roundEnd = -1;        // server StartGame / EndGame messages of the first round
    double killCalls = 0, killFrames = 0;         // forged murder RPCs actually sent
    int cycles = 0;
    bool havePool = false;
    uint32_t poolXp = 0, poolNext = 0, lastXp = 0, xpBefore = 0, barBefore = 0;
    int plannedFrames = 0; float plannedDelay = 0.f;
    double grantedXp = 0; int grantCount = 0;      // from the server's own XpGrantResults
    int levelUps = 0, wasted = 0, topLevel = 0;    // grants that levelled up / that did not / highest level reached
    bool poolEmpty = false;                        // a drain grant said "not levelled up" or the max level was reached
    bool payoutSeen = false;                       // the saved stats changed after the kills (the xp pool showed up in the save)
    uint32_t createLvl = 0, createXp = 0, createNext = 0; bool haveCreate = false;   // saved stats when this lobby was created
    uint32_t farmLvl = 0, farmXp = 0, farmNext = 0; bool haveFarmSaved = false;      // saved stats when the first farm started
};
static FarmCalcState s_calc;
static uint32_t s_prevLobbyLeftXp = 0; static bool s_havePrevLeft = false;

static void CalcNoteMessage(uint8_t tag) {
    if (s_calc.lobbyStart < 0) return;
    if (tag == 2 && s_calc.roundStart < 0) s_calc.roundStart = CalcNow();
    else if (tag == 8 && s_calc.roundStart >= 0 && s_calc.farmStart >= 0 && s_calc.roundEnd < 0) s_calc.roundEnd = CalcNow();
}
static void CalcNoteKillBurst(int rpcs) { s_calc.killCalls += rpcs; s_calc.killFrames += 1; }

// ---- [SPOOF] every change of the level spoof, with the saved stats at that moment ----
static void LogSpoof(const char* why) {
    LOG_DEBUG(std::format("[SPOOF] SpoofLevel -> {} ({}) | {}", (int)State.SpoofLevel, why, StatsLine()));
}

static void CalcOnPhase(Settings::LevelFarmAutoPhase next) {
    using P = Settings::LevelFarmAutoPhase;
    const double t = CalcNow();
    if (next == P::CreatingLobby && s_calc.lobbyStart < 0) {
        s_calc.lobbyStart = t;
        uint32_t l = 0, x = 0, n = 0;
        if (ReadSavedStats(l, x, n)) {
            s_calc.createLvl = l; s_calc.createXp = x; s_calc.createNext = n; s_calc.haveCreate = true;
            LOG_DEBUG(std::format("[SWITCH] creating a new lobby: saved raw {} xp {}/{}; the previous lobby ended with saved xp {} -> {}",
                l, x, n, s_havePrevLeft ? (long long)s_prevLobbyLeftXp : -1LL,
                !s_havePrevLeft ? "first lobby" : (x == s_prevLobbyLeftXp ? "the xp SURVIVED the lobby switch (leaving does not reset the saved xp)" : "the xp CHANGED across the lobby switch")));
        }
    }
    else if (next == P::Farming) {
        s_calc.farmStart = t; s_calc.farmEnd = -1;
        uint32_t l = 0, x = 0, n = 0;
        if (ReadSavedStats(l, x, n)) {
            s_calc.farmLvl = l; s_calc.farmXp = x; s_calc.farmNext = n; s_calc.haveFarmSaved = true;
            LOG_DEBUG(std::format("[CARRY] first farm starts: saved raw {} xp {}/{} (spoof={})", l, x, n, (int)State.SpoofLevel));
        }
    }
    else if (next == P::EndingFarmSequence && s_calc.farmStart >= 0 && s_calc.farmEnd < 0) s_calc.farmEnd = t;
    else if (next == P::QuickStarting && s_calc.drainStart < 0) s_calc.drainStart = t;
}
static void CalcOnCycleDone(int cyclesDone) { s_calc.cycles = cyclesDone; s_calc.drainEnd = CalcNow(); }

// ---- [XP] the server's grant for every EndGame, read by reflection (no struct names needed) ----
static bool ReadU32Field(Il2CppObject* o, const char* name, uint32_t& out) {
    if (o == nullptr) return false;
    FieldInfo* f = il2cpp_class_get_field_from_name((Il2CppClass*)o->klass, name);
    if (f == nullptr) return false;
    out = 0;
    il2cpp_field_get_value(o, f, &out);
    return true;
}
// ---- [RAW] the bytes of server messages we do not understand yet (EndGame 8, 20 on every join, 22, 9, anything > 16) ----
// The reader's buffer is read by field name (no struct definitions needed). Dumped: 3 bytes before the payload (the Hazel header, if Offset
// points at the payload) and up to 96 payload bytes. Only the first 2 of each tag per lobby, plus any EndGame whose length changes.
static int s_rawCount[256];
static uint32_t s_rawLastEndLen = 0;
static void LogRawMessage(MessageReader* reader, uint8_t tag) {
    try {
        if (reader == nullptr) return;
        const bool interesting = (tag == 8 || tag == 20 || tag == 22 || tag == 9 || tag > 16);
        if (!interesting) return;
        Il2CppObject* ro = (Il2CppObject*)reader;
        uint32_t off = 0, len = 0, pos = 0;
        ReadU32Field(ro, "Offset", off); ReadU32Field(ro, "Length", len); ReadU32Field(ro, "Position", pos);
        const bool lenChanged = (tag == 8 && len != s_rawLastEndLen);
        if (tag == 8) s_rawLastEndLen = len;
        if (s_rawCount[tag] >= 2 && !lenChanged) return;
        s_rawCount[tag]++;
        FieldInfo* fb = il2cpp_class_get_field_from_name((Il2CppClass*)ro->klass, "Buffer");
        if (fb == nullptr) { LOG_DEBUG(std::format("[RAW] tag {} len {}: MessageReader has no Buffer field", (int)tag, len)); return; }
        Il2CppObject* arr = il2cpp_field_get_value_object(fb, ro);
        if (arr == nullptr) return;
        const uint8_t* base = (const uint8_t*)arr;
        const uint64_t arrLen = *(const uint64_t*)(base + 0x18);   // Il2CppArray: object header (16) + bounds (8) + max_length (8), data at +0x20
        const uint8_t* data = base + 0x20;
        const uint64_t from = off >= 3 ? off - 3 : 0;
        const uint64_t to = (std::min)((uint64_t)off + (std::min)(len, 96u), arrLen);
        if (from >= to || arrLen > (1u << 20)) { LOG_DEBUG(std::format("[RAW] tag {} len {} offset {} pos {}: buffer window out of range (array {})", (int)tag, len, off, pos, arrLen)); return; }
        std::string hex;
        for (uint64_t i = from; i < to; i++) {
            if (i == off) hex += "| ";
            hex += std::format("{:02x} ", data[i]);
        }
        LOG_DEBUG(std::format("[RAW] tag {} len {} offset {} pos {} array {}{}: {}", (int)tag, len, off, pos, arrLen, lenChanged ? " (length changed)" : "", hex));
    }
    catch (...) { LOG_DEBUG("[RAW] exception while dumping a message"); }
}

// Returns 1 = the server sent an XpGrantResult, 0 = XpGrantResult was null (nothing paid), -1 = could not tell.
static int s_lastGrantedXp = -1;   // what the server paid the host for the game that just ended (-1 = unknown), handed to Shields at OnGameEnd
static int LogXpGrant(EndGameResult* r) {
    s_lastGrantedXp = -1;
    static int seq = 0;
    static bool havePrev = false;
    static uint32_t pOld = 0, pBar = 0, pLvl = 0;
    try {
        if (r == nullptr) return -1;
        Il2CppObject* ro = (Il2CppObject*)r;
        FieldInfo* f = il2cpp_class_get_field_from_name((Il2CppClass*)ro->klass, "XpGrantResult");
        if (f == nullptr) { if (seq++ == 0) LOG_DEBUG("[XP] EndGameResult has no XpGrantResult field"); return -1; }
        Il2CppObject* g = il2cpp_field_get_value_object(f, ro);
        if (g == nullptr) { LOG_DEBUG("[XP] GRANT: null XpGrantResult"); s_lastGrantedXp = 0; return 0; }
        uint32_t granted = 0, oldXp = 0, bar = 0, barNext = 0, oldLvl = 0, newLvl = 0, maxLvl = 0, up = 0;
        ReadU32Field(g, "GrantedXp", granted); ReadU32Field(g, "OldXpAmount", oldXp);
        ReadU32Field(g, "XpRequiredToLevelUp", bar); ReadU32Field(g, "XpRequiredToLevelUpNextLevel", barNext);
        ReadU32Field(g, "OldLevel", oldLvl); ReadU32Field(g, "NewLevel", newLvl); ReadU32Field(g, "MaxLevel", maxLvl);
        s_lastGrantedXp = (int)granted;
        GlitchSearch::NoteXpGrant((int)granted, (int)oldLvl, (int)newLvl);
        FieldInfo* fu = il2cpp_class_get_field_from_name((Il2CppClass*)g->klass, "LevelledUp");
        if (fu != nullptr) { uint8_t b = 0; il2cpp_field_get_value(g, fu, &b); up = b; }
        uint32_t sl = 0, sx = 0, sn = 0;
        const bool haveSaved = ReadSavedStats(sl, sx, sn);
        seq++;
        {
            const int paidLevels = newLvl > oldLvl ? (int)(newLvl - oldLvl) : (up ? 1 : 0);
            if (paidLevels > 0) { g_farmLevelsGained += paidLevels; }
        }
        std::string diff;
        if (havePrev)
            diff = std::format(" | vs previous grant: oldXp {:+}, bar {:+}, oldLevel {:+}",
                (long long)oldXp - (long long)pOld, (long long)bar - (long long)pBar, (long long)oldLvl - (long long)pLvl);
        LOG_DEBUG(std::format("[XP] GRANT #{}: granted {} | oldXp {} | bar {} (next {}) | level {} -> {} (max {}) levelledUp={} | saved raw {} xp {}/{}{}{}",
            seq, granted, oldXp, bar, barNext, oldLvl, newLvl, maxLvl, up,
            haveSaved ? (int)sl : -1, haveSaved ? (int)sx : 0, haveSaved ? (int)sn : 0,
            (haveSaved && sx != oldXp) ? "  <-- grant's oldXp != saved xp" : "", diff));
        if (s_calc.grantCount == 0) {
            const uint32_t ref = s_calc.haveFarmSaved ? s_calc.farmXp : (s_calc.haveCreate ? s_calc.createXp : sx);
            const char* verdict =
                ref == 0 ? "saved xp was 0 - inconclusive" :
                oldXp == ref ? "baseline == saved xp: the grant READS the saved xp (a carry-over / freeze might work)" :
                oldXp == 0 ? "baseline is 0 although the saved xp was not: the grant IGNORES the saved xp (nothing to freeze)" :
                "baseline matches neither 0 nor the saved xp";
            LOG_DEBUG(std::format("[CARRY] FIRST GRANT of this lobby: baseline oldXp {} / oldLevel {} / bar {} | saved at lobby create raw {} xp {}/{} | saved at farm start raw {} xp {}/{} | previous lobby ended with xp {} => {}",
                oldXp, oldLvl, bar, s_calc.createLvl, s_calc.createXp, s_calc.createNext, s_calc.farmLvl, s_calc.farmXp, s_calc.farmNext,
                s_havePrevLeft ? (long long)s_prevLobbyLeftXp : -1LL, verdict));
        }
        if (s_calc.grantCount == 0 && !s_calc.havePool && granted > bar) {
            // The pool comes from the server's first grant (granted - the first level's bar), NOT from a change of the saved stats:
            // the pool is the same every lobby, so the saved xp often does not change at all after the payout.
            s_calc.havePool = true; s_calc.poolXp = granted - bar; s_calc.poolNext = barNext;
            const double killS = (s_calc.farmEnd >= 0 && s_calc.farmStart >= 0) ? s_calc.farmEnd - s_calc.farmStart : -1.0;
            const double roundS = (s_calc.roundStart >= 0 && s_calc.roundEnd >= s_calc.roundStart) ? s_calc.roundEnd - s_calc.roundStart : -1.0;
            LOG_DEBUG(std::format("[CALC] PAYOUT (server grant): xp pool {} (= granted {} - bar {}); kills {:.1f}s, round {:.1f}s, {:.0f} murder RPCs in {:.0f} frames; this pool buys {} levels (max {})",
                s_calc.poolXp, granted, bar, killS, roundS, s_calc.killCalls, s_calc.killFrames, PoolLevels((double)s_calc.poolXp), kLobbyLevelMax));
        }
        s_calc.grantedXp += granted; s_calc.grantCount++;
        if (up) { s_calc.levelUps++; s_calc.topLevel = (int)newLvl; if (maxLvl > 0 && newLvl >= maxLvl) s_calc.poolEmpty = true; }
        else if (s_calc.grantCount >= 2) {
            s_calc.wasted++;
            if (kStopWhenPoolEmpty && !s_calc.poolEmpty) {
                s_calc.poolEmpty = true;
                LOG_DEBUG(std::format("[XP] POOL EMPTY: this cycle paid no level-up (xp {} < bar {}) after {} level-ups - the lobby ends now instead of wasting more cycles", oldXp, bar, s_calc.levelUps));
            }
        }
        havePrev = true; pOld = oldXp; pBar = bar; pLvl = oldLvl;
        return 1;
    }
    catch (...) { LOG_DEBUG("[XP] exception while reading XpGrantResult"); }
    return -1;
}

// ---- [FREEZE] + [CALC] reaction to every change of the saved stats ---------------------------
static std::map<uint32_t, uint32_t> s_bars;   // xpForNext -> raw level where it was first seen

static void CalcOnStatsChanged(uint32_t pl, uint32_t l, uint32_t px, uint32_t x, uint32_t pn, uint32_t n) {
    s_calc.lastXp = x;
    if (n != pn && n > 0 && s_bars.find(n) == s_bars.end()) {
        s_bars[n] = l;
        std::string curve;
        int shown = 0;
        for (auto it = s_bars.begin(); it != s_bars.end() && shown < 12; ++it, ++shown)
            curve += std::format(" {}@L{}", it->first, it->second);
        LOG_DEBUG(std::format("[FREEZE] new bar {} first seen at raw level {} (was {}); bars seen so far:{}", n, l, pn, curve));
    }
    if (l < pl && !(s_calc.farmEnd >= 0 && !s_calc.havePool)) LOG_DEBUG(std::format("[FREEZE] LEVEL DROPPED raw {} -> {} (xp {} -> {}) - server resync / rollback?", pl, l, px, x));
    if ((l >= 1000 || pl >= 1000) && l != pl) {
        LOG_DEBUG(std::format("[FREEZE] saved level raw {} -> {} is the level SPOOF being written/removed (xp {} -> {}, bar {} -> {}), not a real level-up",
            pl, l, px, x, pn, n));
    }
    else if (l > pl) {
        const int levels = (int)(l - pl);
        const long long consumed = (long long)px - (long long)x;
        const double expect = CalcCostFromLevel((int)pl, levels);
        LOG_DEBUG(std::format("[FREEZE] LEVEL-UP +{} (raw {} -> {}): xp {} -> {} (consumed {}, table says {} = {:.0f}%), bar {} -> {}",
            levels, pl, l, px, x, consumed, (long long)expect, expect > 0 ? consumed * 100.0 / expect : 0.0, pn, n));
        if (levels > 0 && px > 0 && consumed * 2 < (long long)expect)
            LOG_DEBUG("[FREEZE] ***** XP NOT CONSUMED: the level rose but xp barely moved *****");
    }
    else if (l == pl && x > px && !(s_calc.farmEnd >= 0 && !s_calc.havePool))
        LOG_DEBUG(std::format("[FREEZE] xp ROSE without a level-up: {} -> {} (+{}) - payout or refund", px, x, x - px));

    if (!s_calc.payoutSeen && s_calc.farmEnd >= 0 && (n != pn || x != px)) {
        s_calc.payoutSeen = true;
        if (!s_calc.havePool) { s_calc.havePool = true; s_calc.poolXp = x; s_calc.poolNext = n; }   // normally the server grant already set it
        s_calc.xpBefore = px; s_calc.barBefore = pn;
        const double killS = s_calc.farmEnd - s_calc.farmStart;
        const double roundS = (s_calc.roundStart >= 0 && s_calc.roundEnd >= s_calc.roundStart) ? s_calc.roundEnd - s_calc.roundStart : -1.0;
        LOG_DEBUG(std::format("[CALC] PAYOUT: xp pool {} on a bar of {} (raw level {}); kills {:.1f}s, round (StartGame->EndGame) {:.1f}s, payout applied {:.1f}s after the kills; this pool buys {} levels (real cost table, max {})",
            x, n, l, killS, roundS, CalcNow() - s_calc.farmEnd, PoolLevels((double)x), kLobbyLevelMax));
        LOG_DEBUG(std::format("[FREEZE] PAYOUT delta: xp {} -> {} ({:+}), bar {} -> {}, raw level {} -> {}; previous lobby left {} xp behind ({})",
            px, x, (long long)x - (long long)px, pn, n, pl, l, s_prevLobbyLeftXp,
            s_havePrevLeft ? (px == s_prevLobbyLeftXp ? "== xp before payout: leftover carried over, payout REPLACED it" : "differs from xp before payout") : "first lobby"));
        if (s_calc.roundStart >= 0 && s_calc.roundEnd >= s_calc.roundStart)
            LOG_DEBUG(std::format("[CALC] ROUND: {:.1f}s round, {:.0f} murder RPCs in {:.0f} frames ({:.2f}s/frame), planned {} frames + {:.0f}s end delay; payout {} = {:.0f} xp per round-second, {:.4f} per RPC",
                roundS, s_calc.killCalls, s_calc.killFrames, s_calc.killFrames > 0 ? killS / s_calc.killFrames : 0.0,
                s_calc.plannedFrames, s_calc.plannedDelay, x, roundS > 0 ? x / roundS : 0.0, s_calc.killCalls > 0 ? x / s_calc.killCalls : 0.0));
    }
}

// Quick cycles to run in this lobby. The first round pays level 1 itself, every later level costs one cycle.
// Real cost table: a pool buys a known number of levels, anything past that is wasted time (and past 99 is never paid).
static int FarmLobbyCap() {
    if (kCapFollowsPool && s_calc.havePool) {
        if (s_calc.poolEmpty) return 0;     // the server said "not levelled up" - nothing left to buy
        // the cycle counter counts every EndGame grant including the first round, so the target is the number of levels the pool buys
        const int cycles = PoolLevels((double)s_calc.poolXp);
        return cycles < 1 ? 1 : (cycles > kLobbyCapHard ? kLobbyCapHard : cycles);
    }
    return kLobbyCapFallback;
}

static void CalcReport(const char* why, bool completed) {
    StatsSnapshot(std::string("[SWITCH] lobby ends (") + why + ")");
    for (int i = 0; i < 256; i++) s_rawCount[i] = 0;
    s_rawLastEndLen = 0;
    if (s_calc.lobbyStart < 0) { s_calc = FarmCalcState(); return; }
    const double total = CalcNow() - s_calc.lobbyStart;
    const double drainDur = (s_calc.drainStart >= 0 && s_calc.drainEnd >= s_calc.drainStart) ? s_calc.drainEnd - s_calc.drainStart : 0.0;
    const double farmDur = (s_calc.farmStart >= 0 && s_calc.farmEnd >= s_calc.farmStart) ? s_calc.farmEnd - s_calc.farmStart : 0.0;
    const double perCycle = (s_calc.cycles > 0 && drainDur > 0.0) ? drainDur / s_calc.cycles : 0.0;
    const double roundS = (s_calc.roundStart >= 0 && s_calc.roundEnd >= s_calc.roundStart) ? s_calc.roundEnd - s_calc.roundStart : 0.0;
    const double overhead = total - roundS - drainDur;
    LOG_DEBUG(std::format("[CALC] LOBBY ({}): total {:.1f}s = round {:.1f}s (kills {:.1f}s) + drain {:.1f}s ({} cycles, {:.2f}s each) + everything else {:.1f}s",
        why, total, roundS, farmDur, drainDur, s_calc.cycles, perCycle, overhead));
    LOG_DEBUG(std::format("[XP] LOBBY server grants: {} EndGame grants, {:.0f} xp granted, {} level-ups (top level {}), {} cycles that paid NO level-up (wasted, about {:.0f}s)",
        s_calc.grantCount, s_calc.grantedXp, s_calc.levelUps, s_calc.topLevel, s_calc.wasted, s_calc.wasted * perCycle));
    if (s_calc.havePool) {
        const double rate = roundS >= 1.0 ? s_calc.poolXp / roundS : 0.0;
        const int buys = PoolLevels((double)s_calc.poolXp);
        LOG_DEBUG(std::format("[CALC] POOL: {} xp = {:.0f} xp per round-second; the cost table says it buys {} levels, the server paid {}; xp left in the last grant {}",
            s_calc.poolXp, rate, buys, s_calc.levelUps, s_calc.lastXp));
        s_prevLobbyLeftXp = s_calc.lastXp; s_havePrevLeft = true;
        const int levels = s_calc.grantCount > 0 ? s_calc.levelUps : (std::min)(s_calc.cycles + 1, buys);
        const double lpm = total > 0 ? levels / (std::max)(total, kMinLobbySeconds) * 60.0 : 0.0;
        LOG_DEBUG(std::format("[CALC] SPEED: {} levels in {:.0f}s = {:.1f} levels/min ({} cycles run, {} wasted)", levels, total, lpm, s_calc.cycles, s_calc.wasted));
        if (completed && roundS > 0.0) {
            static int lobbyNo = 0;
            lobbyNo++;
            LOG_DEBUG(std::format("[TUNE] CSV lobby,{},frames,{},delay,{:.1f},roundS,{:.1f},killRPCs,{:.0f},xp,{},xpPerSec,{:.0f},levelsBought,{},levelUps,{},wasted,{},cycles,{},lobbyS,{:.1f},lvPerMin,{:.2f},topLevel,{}",
                lobbyNo, s_calc.plannedFrames, s_calc.plannedDelay, roundS, s_calc.killCalls, s_calc.poolXp, rate, buys,
                s_calc.levelUps, s_calc.wasted, s_calc.cycles, total, lpm, s_calc.topLevel));
        }
    }
    else
        LOG_DEBUG("[CALC] no xp payout was seen this lobby (saved stats never changed after the kills ended)");
    s_calc = FarmCalcState();
}


// Called every frame from the update hook: logs whenever the saved level / xp / xpForNext change,
// plus a heartbeat.
static void StatsWatch() {
    static auto lastCheck = std::chrono::steady_clock::now();
    static auto lastBeat = std::chrono::steady_clock::now();
    static bool have = false;
    static uint32_t pl = 0, px = 0, pn = 0;
    auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - lastCheck).count() < 100) return;
    lastCheck = now;
    uint32_t l = 0, x = 0, n = 0;
    if (!ReadSavedStats(l, x, n)) return;
    if (!have) {
        have = true; pl = l; px = x; pn = n;
        StatsSnapshot("first reading");
        return;
    }
    if (l != pl || x != px || n != pn) {
        LOG_DEBUG(std::format("[STATS] CHANGED: level {} -> {} (raw {} -> {}) | xp {} -> {} | xpForNext {} -> {} | {}",
            pl + 1, l + 1, pl, l, px, x, pn, n, StatsLine()));
        CalcOnStatsChanged(pl, l, px, x, pn, n);
        pl = l; px = x; pn = n;
        lastBeat = now;
    }
    else if (std::chrono::duration_cast<std::chrono::seconds>(now - lastBeat).count() >= 15) {
        lastBeat = now;
        StatsSnapshot("heartbeat");
    }
}


// Timing of the current cycle (realtime seconds) - only for the per-cycle breakdown in the log.
static float s_fastTStartMsg = 0.f, s_fastTEndMsg = 0.f, s_fastTJoin = 0.f, s_fastTLobby = 0.f;
static float s_fastLastDone = -1.f;         // realtime the previous cycle finished

// ---- [DRAINDIAG] why do drain cycles get slower? (the rejoin took 0.21s on cycle 1 and 0.41s on cycle 70 in the logs) ----
// Every kDrainDiagEvery cycles: managed heap size, player count and the size of every list / set / queue / array the client keeps.
// Whatever grows with the cycle number is what piles up. Every cycle: when OnGameJoined ran and how long the hook (and its State.Save) took.
// Experiment (off): kDrainGcEvery > 0 runs a full il2cpp GC at cycle 1 and then every N cycles. Tested: it did not remove the slowdown.
static constexpr int kDrainGcEvery = 0;
static constexpr int kDrainDiagEvery = 6;
static float s_diagJoinedAt = -1.f, s_diagJoinedHookMs = 0.f, s_diagSaveMs = 0.f;

static int DiagCount(Il2CppObject* o) {
    static const char* names[] = { "_size", "_count", "count", "Count", "m_Count" };
    for (const char* n : names) {
        FieldInfo* f = il2cpp_class_get_field_from_name((Il2CppClass*)o->klass, n);
        if (f == nullptr) continue;
        int32_t v = -1;
        il2cpp_field_get_value(o, f, &v);
        return v;
    }
    return -1;
}
// Reference-typed instance fields only (class / generic class / array); value types and strings are skipped, so the read is safe.
static void DiagFields(Il2CppObject* obj, std::string& out, int depth) {
    for (Il2CppClass* k = (Il2CppClass*)obj->klass; k != nullptr; k = il2cpp_class_get_parent(k)) {
        const char* kn = il2cpp_class_get_name(k);
        if (kn != nullptr && (!strcmp(kn, "MonoBehaviour") || !strcmp(kn, "Behaviour") || !strcmp(kn, "Component") || !strcmp(kn, "Object"))) break;
        void* it = nullptr;
        while (FieldInfo* f = il2cpp_class_get_fields(k, &it)) {
            if (il2cpp_field_get_flags(f) & 0x10) continue;                 // static
            const Il2CppType* t = il2cpp_field_get_type(f);
            const int te = il2cpp_type_get_type(t);
            if (te != 0x12 && te != 0x15 && te != 0x1d) continue;           // CLASS, GENERICINST, SZARRAY
            if (te == 0x15) { Il2CppClass* fc = il2cpp_class_from_type(t); if (fc == nullptr || il2cpp_class_is_valuetype(fc)) continue; }
            Il2CppObject* v = nullptr;
            il2cpp_field_get_value(obj, f, &v);
            if (v == nullptr) continue;
            const char* fname = il2cpp_field_get_name(f);
            if (fname == nullptr) continue;
            int n = (te == 0x1d) ? (int)*(const uint64_t*)((const uint8_t*)v + 0x18) : DiagCount(v);   // Il2CppArray: max_length at +0x18
            if (n > 0) out += std::format("{}={} ", fname, n);
            else if (n < 0 && depth > 0 && !strcmp(fname, "allObjects")) {
                std::string inner;
                DiagFields(v, inner, depth - 1);
                out += std::format("allObjects{{{}}} ", inner);
            }
        }
    }
}
static void DrainDiag(int cycle) {
    try {
        const bool show = cycle == 1 || cycle % kDrainDiagEvery == 0;
        const bool gc = kDrainGcEvery > 0 && (cycle == 1 || cycle % kDrainGcEvery == 0);
        if (show || gc) {
            const double mb = 1.0 / 1048576.0;
            const double used = il2cpp_gc_get_used_size ? (double)il2cpp_gc_get_used_size() * mb : -1.0;
            const double heap = il2cpp_gc_get_heap_size ? (double)il2cpp_gc_get_heap_size() * mb : -1.0;
            std::string fields;
            if (*Game::pAmongUsClient != nullptr) DiagFields((Il2CppObject*)(*Game::pAmongUsClient), fields, 1);
            LOG_DEBUG(std::format("[DRAINDIAG] cycle {}: gc used {:.1f}MB heap {:.1f}MB | players {} | client: {}",
                cycle, used, heap, (int)GetAllPlayerControl().size(), fields));
        }
        if (gc && il2cpp_gc_collect) {
            const float t0 = Time_get_realtimeSinceStartup(NULL);
            const double before = il2cpp_gc_get_used_size ? (double)il2cpp_gc_get_used_size() / 1048576.0 : -1.0;
            il2cpp_gc_collect(2);
            const double after = il2cpp_gc_get_used_size ? (double)il2cpp_gc_get_used_size() / 1048576.0 : -1.0;
            LOG_DEBUG(std::format("[DRAINDIAG] cycle {}: full GC took {:.0f}ms (used {:.1f}MB -> {:.1f}MB)",
                cycle, (Time_get_realtimeSinceStartup(NULL) - t0) * 1000.f, before, after));
        }
    }
    catch (...) { LOG_DEBUG("[DRAINDIAG] exception"); }
}

// ---- [DRAINFIX] the client's DisconnectHandlers list grows by 2 every drain cycle (4 -> 146 over 73 cycles) and never shrinks ----
// The game normally cleans it up in AmongUsClient.OnGameEnd, which the fast drain skips. The handlers are the lobby's own objects
// (GameStartManager, GameData, GameManager ...), destroyed with the scene on every rejoin, so the list keeps dead objects (and
// everything they reference) alive: the heap grows ~0.6MB per cycle and every scene load takes a little longer than the last one.
// This removes only handlers whose Unity object is already destroyed (m_CachedPtr == 0); live handlers are never touched.
static constexpr bool kPruneDisconnectHandlers = true;
static bool s_pruneBroken = false;

// -1 = not a UnityEngine.Object, 0 = alive, 1 = destroyed
static int HandlerUnityState(Il2CppObject* h) {
    for (Il2CppClass* k = (Il2CppClass*)h->klass; k != nullptr; k = il2cpp_class_get_parent(k)) {
        const char* n = il2cpp_class_get_name(k);
        const char* ns = il2cpp_class_get_namespace(k);
        if (n != nullptr && ns != nullptr && !strcmp(n, "Object") && !strcmp(ns, "UnityEngine")) {
            FieldInfo* f = il2cpp_class_get_field_from_name(k, "m_CachedPtr");
            if (f == nullptr) return -1;
            void* p = nullptr;
            il2cpp_field_get_value(h, f, &p);
            return p == nullptr ? 1 : 0;
        }
    }
    return -1;
}
static void PruneDisconnectHandlers(int cycle) {
    if (!kPruneDisconnectHandlers || s_pruneBroken) return;
    try {
        if (*Game::pAmongUsClient == nullptr) return;
        Il2CppObject* client = (Il2CppObject*)(*Game::pAmongUsClient);
        FieldInfo* lf = il2cpp_class_get_field_from_name((Il2CppClass*)client->klass, "DisconnectHandlers");
        if (lf == nullptr) { s_pruneBroken = true; LOG_DEBUG("[DRAINFIX] no DisconnectHandlers field - prune switched off"); return; }
        Il2CppObject* list = nullptr;
        il2cpp_field_get_value(client, lf, &list);
        if (list == nullptr) return;
        FieldInfo* sf = il2cpp_class_get_field_from_name((Il2CppClass*)list->klass, "_size");
        FieldInfo* itf = il2cpp_class_get_field_from_name((Il2CppClass*)list->klass, "_items");
        const MethodInfo* removeAt = il2cpp_class_get_method_from_name((Il2CppClass*)list->klass, "RemoveAt", 1);
        if (sf == nullptr || itf == nullptr || removeAt == nullptr) { s_pruneBroken = true; LOG_DEBUG("[DRAINFIX] List._size/_items/RemoveAt not found - prune switched off"); return; }
        int32_t n = 0;
        il2cpp_field_get_value(list, sf, &n);
        Il2CppObject* arr = nullptr;
        il2cpp_field_get_value(list, itf, &arr);
        if (arr == nullptr || n <= 0 || n > 100000) return;
        Il2CppObject** items = (Il2CppObject**)((uint8_t*)arr + 0x20);   // Il2CppArray: data starts at +0x20
        int removed = 0, alive = 0;
        std::string names;
        for (int32_t i = n - 1; i >= 0; --i) {                           // from the end, so the lower indices stay valid
            Il2CppObject* h = items[i];
            if (h != nullptr && HandlerUnityState(h) != 1) {
                alive++;
                const char* cn = il2cpp_class_get_name((Il2CppClass*)h->klass);
                names += std::format("{} ", cn ? cn : "?");
                continue;
            }
            int32_t idx = i;
            void* args[1] = { &idx };
            Il2CppException* exc = nullptr;
            il2cpp_runtime_invoke(removeAt, list, args, &exc);
            if (exc != nullptr) { s_pruneBroken = true; LOG_DEBUG("[DRAINFIX] RemoveAt threw - prune switched off"); return; }
            removed++;
        }
        if (cycle <= 2 || cycle % kDrainDiagEvery == 0)
            LOG_DEBUG(std::format("[DRAINFIX] cycle {}: removed {} destroyed disconnect handlers, {} alive kept: {}", cycle, removed, alive, names));
    }
    catch (...) { s_pruneBroken = true; LOG_DEBUG("[DRAINFIX] exception - prune switched off"); }
}

// ===================================================================================
//  Fast drain without the scene reload: skip the OnlineGame reload and re-link the local player
// ===================================================================================
// Every rejoin used to reload the OnlineGame scene (100-117 ms frame stall + every lobby object destroyed and rebuilt). With the
// reload skipped the scene and its objects (local PlayerControl, GameData, LobbyBehaviour, GameManager ...) stay alive and are reused.
// What the reload also did: OnGameJoined rebuilds OUR OWN ClientData blank (InScene / IsReady false, Character null), and the scene
// load + player spawn is what filled it in again. AmongUsClient::KickNotJoinedPlayers runs right before every StartGame and kicks
// every client that is "not in the scene" - with nothing to refill it, that was us (server msg tag 11 -> disconnect reason 10, Hacking).
// So after the rejoin we point our own ClientData at the player that is still alive. Everything is logged with the [RELINK] tag.
// The reload also made the game tell the SERVER that we are in the OnlineGame scene (GameData SceneChange + Ready). The server only
// pays out players it saw do that: without it every EndGame after the first skipped reload arrived with a null XpGrantResult
// (6 byte message instead of ~77). So after the rejoin we send those messages ourselves - logged with the [SCENEMSG] tag.
// Safety net: kFastMaxNullGrants null grants in a row after skipped reloads -> s_fastSkipDisabled (the scene is reloaded normally).
//   kFastSkipSceneReload = false -> old behaviour (reload on every rejoin).
//   s_fastSkipDisabled           -> runtime switch: set when a skipped reload ends in a Hacking disconnect (reload normally from then on).
static constexpr bool kFastSkipSceneReload = true;
static bool s_fastSkipDisabled = false;
static bool s_fastSkipUsed = false;       // at least one reload has been skipped in this session
static bool s_fastSkipOffByNull = false;  // s_fastSkipDisabled was set by the null-grant safety net (per lobby), not by a Hacking kick (whole session)
static bool s_fastSkipped = false;        // the reload of the CURRENT rejoin was skipped
static bool s_fastRelinked = false;       // our ClientData has been re-linked after the CURRENT rejoin finished

// Raw field access by name (offset based), so it works whatever the exact struct layout of this game build is.
template <typename T>
static bool RelinkRead(Il2CppObject* o, const char* name, T& out) {
    if (o == nullptr) return false;
    FieldInfo* f = il2cpp_class_get_field_from_name((Il2CppClass*)o->klass, name);
    if (f == nullptr) return false;
    out = *(T*)((uint8_t*)o + il2cpp_field_get_offset(f));
    return true;
}
template <typename T>
static bool RelinkWrite(Il2CppObject* o, const char* name, T value) {
    if (o == nullptr) return false;
    FieldInfo* f = il2cpp_class_get_field_from_name((Il2CppClass*)o->klass, name);
    if (f == nullptr) return false;
    *(T*)((uint8_t*)o + il2cpp_field_get_offset(f)) = value;
    return true;
}

// Our own entry in the client's allClients list, nullptr when it is not there (yet).
static Il2CppObject* RelinkFindOwnClient(int32_t myId) {
    Il2CppObject* client = (Il2CppObject*)(*Game::pAmongUsClient);
    Il2CppObject* list = nullptr;
    if (!RelinkRead(client, "allClients", list) || list == nullptr) return nullptr;
    int32_t n = 0;
    Il2CppObject* arr = nullptr;
    if (!RelinkRead(list, "_size", n) || !RelinkRead(list, "_items", arr) || arr == nullptr || n <= 0 || n > 1000) return nullptr;
    Il2CppObject** items = (Il2CppObject**)((uint8_t*)arr + 0x20);   // Il2CppArray: data starts at +0x20
    for (int32_t i = 0; i < n; ++i) {
        int32_t id = -1;
        if (items[i] != nullptr && RelinkRead(items[i], "Id", id) && id == myId) return items[i];
    }
    return nullptr;
}

// fix = false: only log the state. fix = true: also re-link. Returns true when our ClientData exists (and, with fix, is linked).
static bool FastDrainReconnectSelf(const char* where, bool fix) {
    try {
        if (*Game::pAmongUsClient == nullptr) return false;
        PlayerControl* local = *Game::pLocalPlayer;
        const bool localAlive = local != nullptr && Object_1_IsNotNull((Object_1*)local);
        const int32_t myId = (*Game::pAmongUsClient)->fields._.ClientId;
        Il2CppObject* cd = RelinkFindOwnClient(myId);
        if (cd == nullptr) {
            LOG_DEBUG(std::format("[RELINK] {}: no ClientData for our client id {} yet", where, myId));
            return false;
        }
        bool inScene = false, ready = false, creating = false;
        PlayerControl* character = nullptr;
        int32_t owner = -1;
        RelinkRead(cd, "InScene", inScene);
        RelinkRead(cd, "IsReady", ready);
        RelinkRead(cd, "IsBeingCreated", creating);
        RelinkRead(cd, "Character", character);
        if (localAlive) RelinkRead((Il2CppObject*)local, "OwnerId", owner);
        LOG_DEBUG(std::format("[RELINK] {}: own client {} | InScene={} IsReady={} IsBeingCreated={} Character={} | local player {} alive={} owner={}",
            where, myId, (int)inScene, (int)ready, (int)creating, (void*)character, (void*)local, (int)localAlive, owner));
        if (!fix) return true;
        if (!localAlive) {
            LOG_DEBUG("[RELINK] the local player object is gone - nothing to re-link");
            return false;
        }
        bool changed = false;
        if (!inScene) { RelinkWrite<bool>(cd, "InScene", true); changed = true; }
        if (!ready) { RelinkWrite<bool>(cd, "IsReady", true); changed = true; }
        if (creating) { RelinkWrite<bool>(cd, "IsBeingCreated", false); changed = true; }
        if (character != local) { RelinkWrite<PlayerControl*>(cd, "Character", local); changed = true; }
        if (owner != myId) {
            // the player objects still belong to the client id we had before the rejoin
            RelinkWrite<int32_t>((Il2CppObject*)local, "OwnerId", myId);
            Il2CppObject* phys = nullptr;
            if (RelinkRead((Il2CppObject*)local, "MyPhysics", phys)) RelinkWrite<int32_t>(phys, "OwnerId", myId);
            Il2CppObject* net = nullptr;
            if (RelinkRead((Il2CppObject*)local, "NetTransform", net)) RelinkWrite<int32_t>(net, "OwnerId", myId);
            changed = true;
        }
        if (changed) LOG_DEBUG(std::format("[RELINK] {}: own client {} re-linked to the local player {}", where, myId, (void*)local));
        return true;
    }
    catch (...) {
        LOG_DEBUG("[RELINK] exception while re-linking the local player");
        return false;
    }
}

// Finds a method by name on the object's class or any parent class (il2cpp_class_get_method_from_name only looks at one class).
static const MethodInfo* FastFindMethod(Il2CppObject* o, const char* name, int argc) {
    for (Il2CppClass* k = (Il2CppClass*)o->klass; k != nullptr; k = il2cpp_class_get_parent(k)) {
        const MethodInfo* m = il2cpp_class_get_method_from_name(k, name, argc);
        if (m != nullptr) return m;
    }
    return nullptr;
}

// One-shot, logged with [DISCOVER]: which scene / ready / spawn related methods does this game build have on AmongUsClient and
// its parents (InnerNetClient ...)? Shows the exact names + parameter counts to call instead of building packets by hand.
static void FastDrainDiscover() {
    static bool done = false;
    if (done) return;
    done = true;
    try {
        if (*Game::pAmongUsClient == nullptr) return;
        Il2CppObject* o = (Il2CppObject*)(*Game::pAmongUsClient);
        static const char* const kWords[] = { "Scene", "Ready", "CreatePlayer", "Spawn", "SendClient", "OnPlayerChanged", "JoinedGame" };
        for (Il2CppClass* k = (Il2CppClass*)o->klass; k != nullptr; k = il2cpp_class_get_parent(k)) {
            const char* kn = il2cpp_class_get_name(k);
            if (kn != nullptr && (!strcmp(kn, "MonoBehaviour") || !strcmp(kn, "Behaviour") || !strcmp(kn, "Component") || !strcmp(kn, "Object"))) break;
            void* it = nullptr;
            while (const MethodInfo* m = il2cpp_class_get_methods(k, &it)) {
                const char* mn = il2cpp_method_get_name(m);
                if (mn == nullptr) continue;
                bool hit = false;
                for (const char* w : kWords) if (strstr(mn, w) != nullptr) { hit = true; break; }
                if (!hit) continue;
                const Il2CppType* rt = il2cpp_method_get_return_type(m);
                LOG_DEBUG(std::format("[DISCOVER] {}::{} (params {}, returns type {})", kn != nullptr ? kn : "?", mn,
                    (int)il2cpp_method_get_param_count(m), rt != nullptr ? il2cpp_type_get_type(rt) : -1));
            }
        }
    }
    catch (...) { LOG_DEBUG("[DISCOVER] exception"); }
}

// Tells the server we are in the OnlineGame scene, which the skipped reload would have done (see the block above).
// 1) the game's own InnerNetClient.SendSceneChange(string), when it exists and is a plain void method (it builds a valid packet itself);
// 2) otherwise a hand-built GameData(5) { GameId, SceneChange(6) { packed clientId, "OnlineGame" } } (+ Ready(7) when kFastSendReady).
static bool FastDrainSendSceneMessages(const char* where) {
    try {
        if (*Game::pAmongUsClient == nullptr) return false;
        FastDrainDiscover();
        InnerNetClient* client = (InnerNetClient*)(*Game::pAmongUsClient);
        const int32_t gameId = (*Game::pAmongUsClient)->fields._.GameId;
        const int32_t myId = (*Game::pAmongUsClient)->fields._.ClientId;

        if (kFastPreferGameSend) {
            const MethodInfo* m = FastFindMethod((Il2CppObject*)client, "SendSceneChange", 1);
            if (m != nullptr) {
                const Il2CppType* rt = il2cpp_method_get_return_type(m);
                if (rt != nullptr && il2cpp_type_get_type(rt) == 0x01 /* void */) {
                    String* scene = convert_to_string("OnlineGame");
                    void* args[1] = { scene };
                    Il2CppException* exc = nullptr;
                    il2cpp_runtime_invoke(m, client, args, &exc);
                    if (exc == nullptr) {
                        LOG_DEBUG(std::format("[SCENEMSG] {}: the game's own SendSceneChange(\"OnlineGame\") called for client {} (game {})", where, myId, gameId));
                        return true;
                    }
                    LOG_DEBUG("[SCENEMSG] the game's own SendSceneChange threw - falling back to the hand-built message");
                }
                else LOG_DEBUG("[SCENEMSG] SendSceneChange exists but does not return void (coroutine?) - falling back to the hand-built message");
            }
            else LOG_DEBUG("[SCENEMSG] no SendSceneChange(string) on the client - using the hand-built message (see the [DISCOVER] lines for the real names)");
        }

        if (!kFastSendSceneChange && !kFastSendReady) return false;
        auto writer = MessageWriter_Get(SendOption__Enum::Reliable, NULL);
        MessageWriter_StartMessage(writer, 5, NULL);                       // GameData
        MessageWriter_WriteInt32(writer, gameId, NULL);
        if (kFastSendSceneChange) {
            MessageWriter_StartMessage(writer, 6, NULL);                   // SceneChange
            MessageWriter_WritePacked(writer, myId, NULL);
            MessageWriter_WriteString(writer, convert_to_string("OnlineGame"), NULL);
            MessageWriter_EndMessage(writer, NULL);
        }
        if (kFastSendReady) {
            MessageWriter_StartMessage(writer, 7, NULL);                   // Ready
            MessageWriter_WritePacked(writer, myId, NULL);
            MessageWriter_EndMessage(writer, NULL);
        }
        MessageWriter_EndMessage(writer, NULL);
        InnerNetClient_SendOrDisconnect(client, writer, NULL);
        MessageWriter_Recycle(writer, NULL);
        LOG_DEBUG(std::format("[SCENEMSG] {}: sent hand-built GameData{}{} for client {} (game {})", where,
            kFastSendSceneChange ? " SceneChange(\"OnlineGame\")" : "", kFastSendReady ? " Ready" : "", myId, gameId));
        return true;
    }
    catch (...) {
        LOG_DEBUG("[SCENEMSG] exception while sending the scene messages");
        return false;
    }
}

// Safety net, called with what LogXpGrant saw at every OnGameEnd. Only fast cycles whose rejoin skipped the scene reload count.
static void FastDrainNoteGrant(int grantState) {
    if (grantState < 0 || !State.AutoLevelFarmActive || s_fastStage != 3) return;
    if (grantState == 1) {
        if (s_fastNullGrants != 0) LOG_DEBUG("[SCENEMSG] the server paid again - null grant streak reset");
        s_fastNullGrants = 0;
        return;
    }
    if (!kFastSkipSceneReload || s_fastSkipDisabled || !s_fastPrevSkipped) return;
    s_fastNullGrants++;
    LOG_DEBUG(std::format("[SCENEMSG] null XpGrantResult after a skipped scene reload ({} in a row, limit {})", s_fastNullGrants, kFastMaxNullGrants));
    if (s_fastNullGrants >= kFastMaxNullGrants) {
        s_fastSkipDisabled = true;
        s_fastSkipOffByNull = true;
        LOG_DEBUG("[SCENEMSG] the server is not paying with the scene reload skipped - reloading the scene normally for the rest of THIS lobby");
    }
}

static void FastDrainEnter(int stage) {
    LOG_DEBUG(std::format("FastDrain: stage {} -> {}", s_fastStage, stage));
    s_fastStage = stage;
    s_fastSince = Time_get_realtimeSinceStartup(NULL);
}

static void FastDrainReset() {
    if (s_fastStage != 0)
        LOG_DEBUG(std::format("FastDrain: reset (was stage {})", s_fastStage));
    s_fastStage = 0;
    s_fastFirstRound = false;
    s_fastSkipped = false;
    s_fastRelinked = false;
    s_fastSceneSent = false;
    s_fastPipelined = false;
    s_fastStartSwallowed = false;
    s_fastFailed = false;
    s_fastRejoin = false;
    s_fastJoinSent = false;
    s_fastJoinAt = -1.f;
    s_fastLobbyAt = -1.f;
}

// The kill round ends with the host's EndGame RPC. Instead of showing the end screen, treat that EndGame like a drain cycle's: stage 2 waits for
// the server's EndGame echo, OnGameEnd is skipped, JoinGame brings us back. The real round's scene is still loaded, so THIS rejoin reloads the
// lobby scene normally (the scene reload skip is only for drain cycles, whose lobby never left).
static bool FastFirstRoundEndArm() {
    if (!kFastFirstRoundEnd || s_firstEndDisabled || !kFastDrain || s_fastDisabled || s_fastStage != 0) return false;
    if (!State.AutoLevelFarmActive || State.PanicMode || State.FarmEndIsQuickCycle) return false;
    if (State.AutoLevelFarmPhase != Settings::LevelFarmAutoPhase::EndingFarmSequence) return false;
    s_fastFailed = false; s_fastRejoin = false; s_fastJoinSent = false; s_fastJoinAt = -1.f; s_fastLobbyAt = -1.f;
    s_fastSkipped = false; s_fastRelinked = false; s_fastSceneSent = false; s_fastPipelined = false; s_fastStartSwallowed = false;
    s_fastFirstRound = true;
    s_fastCycleStart = Time_get_realtimeSinceStartup(NULL);
    s_fastTStartMsg = s_fastCycleStart;
    LOG_DEBUG("FastDrain: the kill round's end is being sent - its end screen will be skipped");
    FastDrainEnter(2);
    return true;
}

static void FastDrainArm() {
    s_fastSkipped = false;
    s_fastRelinked = false;
    s_fastSceneSent = false;
    s_fastPipelined = false;
    s_fastStartSwallowed = false;
    s_fastFailed = false;
    s_fastRejoin = false;
    s_fastJoinSent = false;
    s_fastJoinAt = -1.f;
    s_fastLobbyAt = -1.f;
    s_fastCycleStart = Time_get_realtimeSinceStartup(NULL);
    if (s_fastLastDone >= 0.f)
        LOG_DEBUG(std::format("FastDrain: armed ({:.3f}s after the last cycle finished) - the next StartGame message will be swallowed",
            s_fastCycleStart - s_fastLastDone));
    else
        LOG_DEBUG("FastDrain: armed - the next StartGame message will be swallowed");
    FastDrainEnter(1);
}

// Sends the host's EndGame message (reason ImpostorsByKill, no ad). Returns false when it threw.
static bool FastDrainSendEndGame(InnerNetClient* client) {
    try {
        MessageWriter* w = InnerNetClient_StartEndGame(client, NULL);
        MessageWriter_WriteByte(w, 3, NULL);        // GameOverReason::ImpostorsByKill
        MessageWriter_WriteBoolean(w, false, NULL); // showAd
        InnerNetClient_FinishEndGame(client, w, NULL);
        return true;
    }
    catch (...) {
        LOG_ERROR("FastDrain: exception while sending EndGame");
        return false;
    }
}

// kFastPipelineEnd: called right after StartGame was sent. The server handles our messages in order, so EndGame can follow at once;
// the StartGame echo that comes back is swallowed in the message hook, the EndGame echo is handled as usual (stage 2 -> 3).
static void FastDrainPipelineEnd() {
    if (!kFastPipelineEnd || s_fastPipelineDisabled || *Game::pAmongUsClient == nullptr) return;
    InnerNetClient* client = (InnerNetClient*)(*Game::pAmongUsClient);
    if (!FastDrainSendEndGame(client)) { s_fastFailed = true; return; }
    s_fastPipelined = true;
    s_fastPipelineUsed = true;
    s_fastStartSwallowed = false;
    FastDrainEnter(2);
}

// Called from the InnerNetClient::HandleMessage hook. Returns true when the message was consumed
// (it must NOT reach the game).
static bool FastDrainOnMessage(InnerNetClient* client, MessageReader* reader) {
    if (reader == nullptr) return false;
    const uint8_t tag = reader->fields.Tag;
    if (!State.AutoLevelFarmActive) {
        // Farm is off: never touch a message. A stale stage would swallow a normal StartGame / EndGame.
        if (s_fastStage != 0) FastDrainReset();
        return false;
    }
    if (State.AutoLevelFarmActive && (tag == 2 || tag == 8))
        LOG_DEBUG(std::format("HandleMessage: tag {} ({}), fast stage {}, farm phase {}",
            (int)tag, tag == 2 ? "StartGame" : "EndGame", s_fastStage, (int)State.AutoLevelFarmPhase));
    if (s_fastStage == 0) return false;

    if (tag == 2 && s_fastStage == 2 && s_fastPipelined && !s_fastStartSwallowed) {
        // Pipelined cycle: EndGame is already on its way, only the StartGame echo has to be kept away from the game.
        s_fastStartSwallowed = true;
        s_fastTStartMsg = Time_get_realtimeSinceStartup(NULL);
        LOG_DEBUG(std::format("FastDrain: StartGame swallowed ({:.3f}s after the start was sent) - EndGame was already sent behind it",
            s_fastTStartMsg - s_fastCycleStart));
        return true;
    }
    if (tag == 2 && s_fastStage == 1) {
        // The round is about to start. Don't let the game load it - end it right away instead.
        s_fastTStartMsg = Time_get_realtimeSinceStartup(NULL);
        LOG_DEBUG(std::format("FastDrain: StartGame swallowed ({:.3f}s after the start was sent) - sending EndGame instead",
            s_fastTStartMsg - s_fastCycleStart));
        if (FastDrainSendEndGame(client)) FastDrainEnter(2);
        else s_fastFailed = true;
        return true;
    }
    if (tag == 8 && s_fastStage == 2) {
        // The server confirmed the end. Let the game process it; OnGameEnd is skipped by its own hook.
        s_fastTEndMsg = Time_get_realtimeSinceStartup(NULL);
        LOG_DEBUG(std::format("FastDrain: EndGame received ({:.3f}s after sending it) - end screen will be skipped",
            s_fastTEndMsg - s_fastTStartMsg));
        s_fastRejoin = false;
        s_fastJoinSent = false;
        s_fastLobbyAt = -1.f;
        FastDrainEnter(3);
        return false;
    }
    return false;
}

// Runs every frame from the farm while a fast cycle is active.
// Returns 0 = still running, 1 = cycle finished (back in a ready lobby), -1 = failed.
static int FastDrainTick() {
    if (*Game::pAmongUsClient == nullptr) { LOG_DEBUG("FastDrain: no AmongUsClient"); return -1; }
    InnerNetClient* client = (InnerNetClient*)(*Game::pAmongUsClient);
    const float now = Time_get_realtimeSinceStartup(NULL);
    const auto gs = (*Game::pAmongUsClient)->fields._.GameState;

    if (s_fastFailed) { LOG_DEBUG("FastDrain: failing the cycle (message hook threw)"); return -1; }
    if (gs == InnerNetClient_GameStates__Enum::NotJoined) {
        LOG_DEBUG(std::format("FastDrain: connection lost in stage {}", s_fastStage));
        return -1;
    }

    switch (s_fastStage) {
    case 1:
        if (Object_1_IsNotNull((Object_1*)*Game::pShipStatus)) {
            LOG_DEBUG("FastDrain: the start message was not intercepted - a normal round loaded instead");
            return -1;
        }
        if (now - s_fastSince > kFastStepTimeout) {
            LOG_DEBUG(std::format("FastDrain: the server never confirmed the start (game state {})", (int)gs));
            return -1;
        }
        break;

    case 2:
        if (now - s_fastSince > kFastStepTimeout) {
            LOG_DEBUG(std::format("FastDrain: the server never confirmed the end (game state {})", (int)gs));
            if (s_fastPipelined && !s_fastPipelineDisabled) {
                s_fastPipelineDisabled = true;
                LOG_DEBUG("FastDrain: the pipelined EndGame was not answered - EndGame waits for the StartGame echo again from now on");
            }
            return -1;
        }
        break;

    case 3:
        if (!s_fastJoinSent) {
            if (s_fastRejoin && gs == InnerNetClient_GameStates__Enum::Ended) {
                s_fastTJoin = now;
                LOG_DEBUG(std::format("FastDrain: game state is Ended ({:.3f}s after the end message) - sending JoinGame", now - s_fastTEndMsg));
                InnerNetClient_JoinGame(client, NULL);
                s_fastJoinSent = true;
                s_fastRejoin = false;
                s_fastJoinAt = now;
            }
            else if (now - s_fastSince > kFastStepTimeout) {
                LOG_DEBUG(std::format("FastDrain: no rejoin after the end (game state {}, OnGameEnd skipped {})",
                    (int)gs, s_fastRejoin));
                return -1;
            }
        }
        else {
            bool lobbyReady = gs == InnerNetClient_GameStates__Enum::Joined && IsInLobby()
                && Object_1_IsNotNull((Object_1*)*Game::pLobbyBehaviour)
                && Object_1_IsNull((Object_1*)*Game::pShipStatus);
            if (lobbyReady && kFastSkipSceneReload) {
                // No scene reload: the old lobby objects are still there, so 'ready' says nothing. Wait until OnGameJoined has finished
                // (that is where the reload was requested), then re-link our own client to the player that is still alive.
                if (s_diagJoinedAt < s_fastTJoin) lobbyReady = false;
                else if (s_fastSkipped && !s_fastRelinked) s_fastRelinked = FastDrainReconnectSelf("rejoin finished", true);
                if (s_fastSkipped && !s_fastRelinked) lobbyReady = false;
                // The reload would have told the server we are in the scene - do it ourselves, once per rejoin, before the next StartGame.
                if (lobbyReady && s_fastSkipped && !s_fastSceneSent) {
                    s_fastSceneSent = true;
                    FastDrainSendSceneMessages("rejoin finished");
                }
            }
            if (lobbyReady) {
                if (s_fastLobbyAt < 0.f) {
                    s_fastLobbyAt = now;
                    s_fastTLobby = now;
                    LOG_DEBUG(std::format("FastDrain: back in the lobby ({:.3f}s after JoinGame)", now - s_fastTJoin));
                }
                if (now - s_fastLobbyAt >= kFastJoinGrace) {
                    s_fastRounds++;
                    s_fastFails = 0;
                    LOG_DEBUG(std::format("FastDrain: cycle complete (round {}, {:.3f}s: start->StartGame {:.3f}, ->EndGame {:.3f}, ->JoinGame {:.3f}, ->lobby {:.3f}, grace {:.3f})",
                        s_fastRounds, now - s_fastCycleStart, s_fastTStartMsg - s_fastCycleStart, s_fastTEndMsg - s_fastTStartMsg,
                        s_fastTJoin - s_fastTEndMsg, s_fastTLobby - s_fastTJoin, now - s_fastTLobby));
                    LOG_DEBUG(std::format("[DRAINDIAG] rejoin: OnGameJoined ran {:.3f}s after JoinGame, hook took {:.1f}ms (State.Save {:.1f}ms)",
                        s_diagJoinedAt - s_fastTJoin, s_diagJoinedHookMs, s_diagSaveMs));
                    s_fastLastDone = now;
                    s_fastPrevSkipped = s_fastSkipped;   // the next EndGame's grant belongs to a lobby that was (or was not) re-entered without a reload
                    FastDrainReset();
                    State.MIG_ThemeChanged = true; // the rejoin rebuilt the lobby - make the match/player info refresh for it
                    return 1;
                }
            }
            else {
                s_fastLobbyAt = -1.f;
                if (now - s_fastJoinAt > kFastJoinTimeout) {
                    LOG_DEBUG(std::format("FastDrain: the rejoin never completed (game state {})", (int)gs));
                    return -1;
                }
            }
        }
        break;
    }
    return 0;
}

// Pause support: while the farm is paused mid-cycle the server messages still arrive (the message hook keeps running) but the
// tick is frozen, so push the watchdogs forward - otherwise unpausing would find every step already "timed out".
static void FastDrainHoldTimers() {
    if (s_fastStage == 0) return;
    const float now = Time_get_realtimeSinceStartup(NULL);
    s_fastSince = now;
    if (s_fastJoinSent) s_fastJoinAt = now;
}

// True while a fast cycle is rejoining the lobby (the lobby scene is being rebuilt underneath the game).
// Cosmetic Update hooks check this and just call the original, instead of throwing every frame.
bool FastDrainRejoining() { return s_fastStage == 3; }

// Hook on SceneManager::LoadScene(string). While a fast cycle rejoins, the game's OnGameJoined asks for "OnlineGame" again: skip it
// and reuse the scene that is loaded (see the block above FastDrainEnter). Every other scene load passes straight through.
void dSceneManager_LoadScene(String* sceneName, MethodInfo* method) {
    try {
        if (State.AutoLevelFarmActive && !State.PanicMode && s_fastStage == 3) {
            const std::string name = sceneName != nullptr ? convert_from_string(sceneName) : std::string();
            const float since = s_fastJoinSent ? Time_get_realtimeSinceStartup(NULL) - s_fastTJoin : -1.f;
            if (kFastSkipSceneReload && !s_fastSkipDisabled && !s_fastFirstRound && name == "OnlineGame") {
                s_fastSkipped = true;
                s_fastSkipUsed = true;
                LOG_DEBUG(std::format("FastDrain: LoadScene(\"{}\") SKIPPED ({:.3f}s after JoinGame) - reusing the loaded scene", name, since));
                FastDrainReconnectSelf("scene reload skipped", true);   // early pass; the tick repeats it once OnGameJoined is done
                return;
            }
            LOG_DEBUG(std::format("FastDrain: LoadScene(\"{}\") during the rejoin ({:.3f}s after JoinGame) - passed through", name, since));
        }
    }
    catch (...) {}
    SceneManager_LoadScene(sceneName, method);
}

// A pasted "IP " with a trailing space makes an endpoint that never connects (create just hangs).
static std::string TrimServerText(std::string t) {
    const char* ws = " \t\r\n";
    size_t b = t.find_first_not_of(ws);
    if (b == std::string::npos) return "";
    size_t e = t.find_last_not_of(ws);
    return t.substr(b, e - b + 1);
}

// True while a Create Game screen exists (left over from a failed attempt, or opened by hand).
static bool CreateGameScreenOpen() {
    static std::string typeName = translate_type_name("CreateGameOptions, Assembly-CSharp");
    Type* t = Type_GetType(convert_to_string(typeName), NULL);
    if (t == nullptr) return false;
    Object_1__Array* arr = (Object_1__Array*)Object_1_FindObjectsOfType(t, NULL);
    return arr != nullptr && arr->max_length > 0 && arr->vector[0] != nullptr;
}

// True while the client is in ANY session state (lobby, game, end-game screen, still connecting).
// IsInLobby()/IsInGame() are false for part of that, so they can't tell "fully disconnected" apart.
static bool ClientConnected() {
    if (*Game::pAmongUsClient == nullptr) return false;
    return (*Game::pAmongUsClient)->fields._.GameState != InnerNetClient_GameStates__Enum::NotJoined;
}

// Stops the kill loop and cancels any pending role/end-game sequence.
static void StopFarmRun() {
    State.farmLoop = false;
    State.farmCount = 0;
    State.farmDelay = 0;
    State.CurrentFarmEndPhase = Settings::FarmEndPhase::None;
    State.FarmEndPhaseTimer = 0.f;
    State.FarmEndIsQuickCycle = false;
}

static bool FarmPhaseNeedsConnection(Settings::LevelFarmAutoPhase p) {
    using P = Settings::LevelFarmAutoPhase;
    return p != P::Idle && p != P::CreatingLobby && p != P::WaitingLobbyReady && p != P::LeavingForNextRound;
}

// Called from the disconnect hooks.
// A reason 10 kick this late in a lobby is the anticheat's volume limit (every kick seen so far came after 50+ paid levels, with the
// pipelined drain AND with the plain reload method), not something the fast path did wrong - so it must not switch the fast path off.
static constexpr int kKickIsVolumeLimitFrom = 30;      // fast cycles done in the lobby from which a reason 10 kick is not blamed on pipelining / the scene skip
static float s_lastKickNoted = -100.f;

static void NoteFarmDisconnect(DisconnectReasons__Enum reason) {
    s_disconnectEvents++;
    if ((int)reason == 10) {
        // The game reports one disconnect twice (DisconnectInternal + EnqueueDisconnect): the second report used to switch off the next feature too.
        const float nowT = Time_get_realtimeSinceStartup(NULL);
        const bool duplicate = (nowT - s_lastKickNoted) < 2.f;
        s_lastKickNoted = nowT;
        const int cyclesDone = State.AutoLevelFarmQuickCyclesDone;
        if (duplicate) {
            // same kick, already handled
        }
        else if (cyclesDone >= kKickIsVolumeLimitFrom) {
            LOG_DEBUG(std::format("[ANTICHEAT] kicked (reason 10, Hacking) after {} fast cycles in this lobby (cap {}) - the per-lobby volume limit, not the fast path: pipelining and the scene skip stay ON",
                cyclesDone, FarmLobbyCap()));
        }
        else if (s_fastPipelineUsed && !s_fastPipelineDisabled) {
            s_fastPipelineDisabled = true;
            LOG_DEBUG(std::format("[PIPELINE] disconnected with reason 10 (Hacking) after only {} fast cycles while pipelining EndGame behind StartGame - pipelining is OFF for the rest of this session", cyclesDone));
        }
        else if (s_fastSkipUsed && !s_fastSkipDisabled) {
            s_fastSkipDisabled = true;
            s_fastSkipOffByNull = false;
            LOG_DEBUG(std::format("[RELINK] disconnected with reason 10 (Hacking) after only {} fast cycles with the scene reload skipped - reload skipping is OFF for the rest of this session", cyclesDone));
        }
    }
    const bool wasFarming = State.farmLoop || State.CurrentFarmEndPhase != Settings::FarmEndPhase::None;
    StopFarmRun();
    FastDrainReset();
    if (wasFarming)
        LOG_DEBUG(std::format("Level farm stopped: disconnected (reason {})", (int)reason));

    // Not one of our own ExitGame calls -> we were dropped / kicked / left manually.
    if (State.AutoLevelFarmActive && !s_farmLeaveRequested && kAutoFarmStopOnDisconnect &&
        FarmPhaseNeedsConnection(State.AutoLevelFarmPhase)) {
        LOG_DEBUG("Auto Level Farm turned off: disconnected mid-farm");
        State.AutoLevelFarmActive = false;
        State.AutoLevelFarmPhase = Settings::LevelFarmAutoPhase::Idle;
        State.CreateLobby = false;
    }
}

static std::string strToLower(std::string str) {
    std::string new_str = "";
    for (auto i : str) {
        new_str += char(std::tolower(i));
    }
    return new_str;
}

static bool OpenDoor(OpenableDoor* door) {
    if ("PlainDoor"sv == door->klass->name) {
        app::PlainDoor_SetDoorway(reinterpret_cast<PlainDoor*>(door), true, {});
    }
    else if ("MushroomWallDoor"sv == door->klass->name) {
        app::MushroomWallDoor_SetDoorway(reinterpret_cast<MushroomWallDoor*>(door), true, {});
    }
    else {
        return false;
    }
    State.rpcQueue.push(new RpcUpdateSystem(SystemTypes__Enum::Doors, door->fields.Id | 64));
    return true;
}

const ptrdiff_t GetRoleCount(RoleType role, bool excludeSelf = false)
{
    if (excludeSelf) {
        std::array<RoleType, Game::MAX_PLAYERS> assignedRolesCopy = {};
        std::copy(std::begin(State.assignedRoles), std::end(State.assignedRoles), std::begin(assignedRolesCopy));
        if (*Game::pLocalPlayer != NULL) assignedRolesCopy[(*Game::pLocalPlayer)->fields.PlayerId] = RoleType::Random;
        return std::count_if(assignedRolesCopy.cbegin(), assignedRolesCopy.cend(), [role](RoleType i) {return i == role; });
    }
    return std::count_if(State.assignedRoles.cbegin(), State.assignedRoles.cend(), [role](RoleType i) {return i == role; });
}

// ===================================================================================
//  Account watchdog (Auto Level Farm only): notices when the game signs the account out, logs the game's own
//  login flags at that moment (so the log shows WHY), and re-runs the game's login flow so an unattended farm
//  can recover. It can't help when the sign-in needs a password - that has to be typed in by hand.
//  Set kAutoSignIn to false to only log.
// ===================================================================================
static constexpr bool  kAutoSignIn = true;
static constexpr float kSignOutDebounce = 5.f;     // signed out this long before acting (the game often recovers on its own)
static constexpr float kSignInRetryBase = 20.f;    // wait between login attempts, grows with every failed attempt
static constexpr float kSignInRetryMax = 120.f;

static float s_acctNextCheck = 0.f;
static float s_acctStarted = -1.f;
static float s_acctSignedOutSince = -1.f;
static float s_acctNextRetry = 0.f;
static int   s_acctRetries = 0;
static int   s_acctLastStatus = -2;
static bool  s_acctWasSignedIn = false;
static float s_acctNextBeat = 0.f;
static float s_acctNextHoldLog = 0.f;

// True while the account is signed out (confirmed by the watchdog). Creating a lobby while signed out always fails, so the farm
// waits for the sign-in instead of burning through failed creates.
static bool FarmAccountSignedOut() { return s_acctSignedOutSince >= 0.f; }

static EOSManager* FindEosManager() {
    static std::string name = translate_type_name("EOSManager, Assembly-CSharp");
    Type* type = Type_GetType(convert_to_string(name), NULL);
    if (type == nullptr) return nullptr;
    Object_1__Array* arr = (Object_1__Array*)Object_1_FindObjectsOfType(type, NULL);
    if (arr == nullptr || arr->max_length == 0) return nullptr;
    return (EOSManager*)arr->vector[0];
}

// EOSManager_AccountLoginStatus: 0 Offline (= signed out) | 1 LoggedIn | 2 WaitingForParent | 3 TempAccount | -1 unknown
static int ReadLoginStatus() {
    try {
        auto player = DataManager_get_Player(NULL);
        if (player == nullptr) return -1;
        static FieldInfo* accountField = il2cpp_class_get_field_from_name((Il2CppClass*)player->klass, "account");
        if (accountField == nullptr) return -1;
        auto account = (PlayerAccountData*)il2cpp_field_get_value_object(accountField, (Il2CppObject*)player);
        if (account == nullptr) return -1;
        static FieldInfo* statusField = il2cpp_class_get_field_from_name((Il2CppClass*)account->klass, "loginStatus");
        if (statusField == nullptr) return -1;
        int32_t status = -1;
        il2cpp_field_get_value((Il2CppObject*)account, statusField, &status);
        return status;
    }
    catch (...) { return -1; }
}

static void FarmAccountWatchdog() {
    const float now = Time_get_realtimeSinceStartup(NULL);
    if (s_acctStarted < 0.f) s_acctStarted = now;
    if (now < s_acctNextCheck) return;
    s_acctNextCheck = now + 2.f;
    try {
        const int status = ReadLoginStatus();
        if (now >= s_acctNextBeat) {
            // Every 10 minutes: proves the watchdog is running and shows how long the account stayed signed in.
            s_acctNextBeat = now + 600.f;
            EOSManager* beatEos = FindEosManager();
            if (beatEos != nullptr)
                LOG_DEBUG(std::format("Account: heartbeat - farming {:.0f} min, login status {}, authExpiredCallbackTriggered {} silentLoginFailed {} attemptAuthAgain {} tryingToLogin {}",
                    (now - s_acctStarted) / 60.f, status, beatEos->fields.authExpiredCallbackTriggered, beatEos->fields.silentLoginFailed,
                    beatEos->fields.attemptAuthAgain, beatEos->fields.tryingToLogin));
            else
                LOG_DEBUG(std::format("Account: heartbeat - farming {:.0f} min, login status {} (EOSManager not found)", (now - s_acctStarted) / 60.f, status));
        }
        if (status != s_acctLastStatus) {
            LOG_DEBUG(std::format("Account: login status {} -> {}", s_acctLastStatus, status));
            s_acctLastStatus = status;
        }
        if (status == 1 || status == 3) s_acctWasSignedIn = true;
        if (status != 0 || !s_acctWasSignedIn) {
            // Not signed out (or never was signed in during this farm run, e.g. still starting up / playing offline).
            if (s_acctSignedOutSince >= 0.f && status != 0)
                LOG_DEBUG(std::format("Account: signed in again after {:.0f}s", now - s_acctSignedOutSince));
            if (status != 0) { s_acctSignedOutSince = -1.f; s_acctRetries = 0; s_acctNextRetry = 0.f; }
            return;
        }

        EOSManager* eos = FindEosManager();
        if (s_acctSignedOutSince < 0.f) {
            s_acctSignedOutSince = now;
            if (eos != nullptr)
                LOG_ERROR(std::format("Account: SIGNED OUT after {:.0f}s of farming | authExpiredCallbackTriggered {} silentLoginFailed {} attemptAuthAgain {} tryingToLogin {} loginFlowFinished {} hasRunLoginFlow {}",
                    now - s_acctStarted, eos->fields.authExpiredCallbackTriggered, eos->fields.silentLoginFailed, eos->fields.attemptAuthAgain,
                    eos->fields.tryingToLogin, eos->fields.loginFlowFinished, eos->fields.hasRunLoginFlow));
            else
                LOG_ERROR(std::format("Account: SIGNED OUT after {:.0f}s of farming (EOSManager not found)", now - s_acctStarted));
        }
        // Not calling a login function: both EOSManager_StartInitialLoginFlow (direct) and
// EOSManager_LoginFromAccountTab (the public "Account tab > Sign in" entry point) were tried.
// Both logs show the same result - status flips to 1 for a few seconds, then the next create-lobby
// request exposes it as still not really signed in, looping every 10-15s all night for nothing.
// Whatever actually breaks needs a real relaunch, not an in-process retry (see sicko-watchdog.ps1).
        (void)eos;
        (void)kAutoSignIn; (void)kSignOutDebounce; (void)kSignInRetryBase; (void)kSignInRetryMax;
        (void)s_acctRetries; (void)s_acctNextRetry;
    }
    catch (...) {
        LOG_ERROR("Exception in FarmAccountWatchdog");
    }
}

// ===================================================================================
//  Auto-start Level Farm on launch: if enabled (checkbox in the menu), the farm turns itself on
//  kAutoStartFarmDelay seconds after the process starts - no need to click it by hand after a
//  crash/relaunch. Backed by its own flag file so it works without touching the main settings file.
// ===================================================================================
static constexpr float kAutoStartFarmDelay = 15.f;

static std::filesystem::path AutoStartFarmFlagPath() {
    return getModulePath(NULL).parent_path() / "SickoMenu" / "auto-start-farm.flag";
}

static std::string FarmCommaInt(long long v) {
    std::string d = std::to_string(v < 0 ? -v : v), o;
    for (size_t i = 0; i < d.size(); i++) { if (i && (d.size() - i) % 3 == 0) o += ','; o += d[i]; }
    return v < 0 ? "-" + o : o;
}
// "Rounds: 12 | Cycles: 37 | Levels Gained: 612 | Time: 0h 09m 12s"
std::string FarmStatusLine() {
    int s = 0;
    if (g_farmSince >= 0.0) s = (int)((std::max)(0.0, (double)Time_get_realtimeSinceStartup(NULL) - g_farmSince));
    return std::format("Rounds: {} | Cycles: {} | Levels Gained: {} | Time: {}h {:02}m {:02}s",
        State.AutoLevelFarmRoundsCompleted, State.AutoLevelFarmQuickCyclesDone, FarmCommaInt(g_farmLevelsGained),
        s / 3600, (s / 60) % 60, s % 60);
}

bool AutoStartFarmEnabled() {
    std::error_code ec;
    return std::filesystem::exists(AutoStartFarmFlagPath(), ec);
}

void SetAutoStartFarmEnabled(bool enabled) {
    std::error_code ec;
    if (enabled) {
        std::filesystem::create_directories(AutoStartFarmFlagPath().parent_path(), ec);
        std::ofstream(AutoStartFarmFlagPath()).close();
    }
    else {
        std::filesystem::remove(AutoStartFarmFlagPath(), ec);
    }
}

static void AutoStartFarmTick() {
    static bool done = false;
    if (done || State.AutoLevelFarmActive || !AutoStartFarmEnabled()) return;
    if (Time_get_realtimeSinceStartup(NULL) < kAutoStartFarmDelay) return;
    done = true;
    LOG_DEBUG(std::format("Auto-start: enabling Auto Level Farm ({:.0f}s after launch)", kAutoStartFarmDelay));
    State.AutoLevelFarmActive = true;
}

static void onGameEnd() {
    try {
        StopFarmRun(); // game over / disconnected -> a kill loop or end sequence must never outlive its game
        LOG_DEBUG("Reset All");
        Replay::Reset();
        State.liveReplayEvents.clear();
        State.modUsers.clear();
        State.activeImpersonation = false;
        State.FollowerCam = nullptr;
        State.shadowCollab = nullptr;
        //State.EnableZoom = false;
        State.FreeCam = false;
        State.MatchEnd = std::chrono::system_clock::now();
        std::fill(State.assignedRoles.begin(), State.assignedRoles.end(), RoleType::Random); //Clear Pre assigned roles to avoid bugs.
        State.engineers_amount = 0;
        State.scientists_amount = 0;
        State.shapeshifters_amount = 0;
        State.impostors_amount = 0;
        State.crewmates_amount = 0; //We need to reset these. Or if the host doesn't turn on host tab ,these value won't update.
        State.IsRevived = false;
        State.protectMonitor.clear();
        State.vanishedPlayers.clear();
        State.validDeadBodyIds.clear();
        State.ventTpSeqIds.clear();
        State.SpamVentTpEveryoneRandom = false;
        State.SpamVentTpEveryone = false;
        State.spamRandomVentTpPlayers.clear();
        State.spamZiplinePlayers.clear();
        State.spamVentTpPlayers.clear();
        State.VoteKicks = 0;
        State.OutfitCooldown = GetFps();
        State.CanChangeOutfit = false;
        State.GameLoaded = false;
        State.RealRole = RoleTypes__Enum::Crewmate;
        State.mapType = Settings::MapType::Ship;
        State.SpeedrunTimer = 0.f;
        State.GameModeDurationTimer = 0.f;
        State.GameModeDurationOver = false;
        autoStartedGame = false;
        State.ChatFocused = false;
        State.MIG_ThemeChanged = true;
        State.DisableHud = false;
        State.ControlPet = false;
        State.petPos = { NULL, NULL };
        State.playerToAttach = {};
        State.DisableControlPetHand = false;
        State.ChatSpamMode = 0;
        State.HasSpawnedIn = false;
        State.Firework = false;

        State.VoteOffPlayerId = Game::HasNotVoted;

        State.ShouldSendMapSpawn = false;
        State.spawnedMapIds.clear();

        if (State.PanicMode && State.TempPanicMode) {
            State.PanicMode = false;
            State.TempPanicMode = false;
        }

        State.voteMonitor.clear();
        State.judgedPlayerId = -1;
        State.tournamentFirstMeetingOver = false;
        State.tournamentKillCaps.clear();
        State.tournamentAssignedImpostors.clear();
        State.tournamentAliveImpostors.clear();
        State.tournamentCallers.clear();
        State.tournamentCalledOut.clear();
        State.tournamentCorrectCallers.clear();
        State.tournamentAllTasksCompleted.clear();
        State.checkedPlayerIds.clear();
        State.sickoRpcSentPlayerIds.clear();
        State.SpeedrunOver = false;
        State.JoinedLobby = false;
        State.SpamZiplineEveryone = false;
        State.KillImmunityForEveryone = false;
        State.AntiExploit_IsTeleportingSelf = false;
        State.AntiExploit_IsClimbingZipline = false;

        State.ColorCycledPlayers.clear();
        State.VoteImmunePlayers.clear();
        State.KillImmunePlayers.clear();
        State.NoclippedPlayers.clear(); // whatever was given is gone with the round; nothing to undo on the next one

        drawing_t& instance = Esp::GetDrawing();
        synchronized(instance.m_DrawingMutex) {
            instance.m_Players = {};
        }
    }
    catch (...) {
        LOG_ERROR("Exception occurred in onGameEnd (InnerNetClient)");
    }
}

void RemoveExcessDisabledTasks(std::vector<TaskTypes__Enum> taskList) {
    uint8_t numTasks = 0;
    for (auto taskType : taskList) {
        int32_t taskId = (int32_t)taskType;
        if (State.DisabledTaskTypes.count(taskId) > 0) numTasks++;
        if (numTasks == (uint8_t)taskList.size()) State.DisabledTaskTypes.erase(taskId);
    }

}

// True while the farm is only running fast drain cycles (back in the lobby after the real kill round, nothing else going on).
static bool FastDrainPhaseActive() {
    if (!kFastDrain || s_fastDisabled || !State.AutoLevelFarmActive || State.PanicMode) return false;
    if (State.AutoLevelFarmQuickCyclesDone < 1) return false;
    switch (State.AutoLevelFarmPhase) {
    case Settings::LevelFarmAutoPhase::QuickStarting:
    case Settings::LevelFarmAutoPhase::WaitingGameStart:
    case Settings::LevelFarmAutoPhase::WaitingLobbyAfterPlayAgain:
        return true;
    default:
        return false;
    }
}

// Frame cap for this frame: raised while draining so a cycle step never waits for the next 60fps frame; the normal value otherwise.
static int FarmTargetFps() {
    if (FastDrainPhaseActive()) return kFastDrainFps;
    return State.GameFPS > 10 ? State.GameFPS : 60;
}

// Mute the routine debug lines of a drain, except every 10th cycle and the first 3 of a lobby (important lines are always written, see logger.cpp).
static bool FastDrainWantsQuietLog() {
    return kFastQuietLog && FastDrainPhaseActive() && State.AutoLevelFarmQuickCyclesDone >= 3 && (State.AutoLevelFarmQuickCyclesDone % 10) != 0;
}

void dInnerNetClient_Update(InnerNetClient* __this, MethodInfo* method) {
    Log.Quiet = FastDrainWantsQuietLog();
    if (State.ShowHookLogs) Log.HookDebug("Hook dInnerNetClient_Update executed", false);
    try {
        StatsWatch();
        AutoStartFarmTick();
        Shields::Update();
        GlitchSearch::Update();
        if (State.unlockAllAchievements) {
            Achievements::UnlockAll();
            State.unlockAllAchievements = false;
        }

        if ((IsInGame() || IsInLobby()) && State.CanChangeOutfit) { //removed hotkeynoclip cuz even if noclip setting is saved and turned on it doesn't work
            if (GetPlayerData(*Game::pLocalPlayer) != nullptr && !GetPlayerData(*Game::pLocalPlayer)->fields.IsDead) {
                if (!State.PanicMode && (State.NoClip || State.IsRevived))
                    app::GameObject_set_layer(app::Component_get_gameObject((Component_1*)(*Game::pLocalPlayer), NULL), app::LayerMask_NameToLayer(convert_to_string("Ghost"), NULL), NULL);
                else
                    app::GameObject_set_layer(app::Component_get_gameObject((Component_1*)(*Game::pLocalPlayer), NULL), app::LayerMask_NameToLayer(convert_to_string("Players"), NULL), NULL);
            }
            else
                app::GameObject_set_layer(app::Component_get_gameObject((Component_1*)(*Game::pLocalPlayer), NULL), app::LayerMask_NameToLayer(convert_to_string("Ghost"), NULL), NULL);
            /*for (auto player : GetAllPlayerControl()) {
                if (player != *Game::pLocalPlayer)
                    app::GameObject_set_layer(app::Component_get_gameObject((Component_1*)(player), NULL), app::LayerMask_NameToLayer(convert_to_string("Ghost"), NULL), NULL);
            }*/ //unintentionally prevents admin from working, workaround can be found later
        }

        if (!State.PanicMode) {
            if (!State.Mod_PendingRulesMessages.empty()) {
                State.Mod_PendingRulesDelay -= Time_get_deltaTime(NULL);
                if (State.Mod_PendingRulesDelay <= 0.f) {
                    std::string nextRulesMsg = State.Mod_PendingRulesMessages.front();
                    State.Mod_PendingRulesMessages.pop();
                    PlayerControl_RpcSendChat(*Game::pLocalPlayer, convert_to_string(nextRulesMsg), NULL);
                    State.Mod_PendingRulesDelay = 2.0f;
                    State.MessageSent = true; // reset the spam cooldown from the combo's LAST message, not just its first
                }
            }
            if (IsHost()) {
                // Became host mid-chain � stop everything immediately, don't blindly finish scheduled rounds
                State.AutoVotekickActive = false;
                State.AutoVotekickPendingScan = false;
                State.AutoVotekickWaitingForRejoin = false;
                State.AutoVotekickEveryoneActive = false;
            }
            if (State.AutoVotekickActive && State.AutoVotekickPendingScan && IsInLobby() && !IsHost()) {
                if (State.AutoVotekickRoundsLeft > 0) {
                    bool found = false;
                    for (auto p : GetAllPlayerControl()) {
                        if (p == nullptr) continue;
                        auto pd = GetPlayerData(p);
                        if (pd == nullptr) continue;

                        std::string fc = pd->fields.FriendCode ? convert_from_string(pd->fields.FriendCode) : "";
                        std::string name = (GetPlayerOutfit(pd) && GetPlayerOutfit(pd)->fields.PlayerName) ? convert_from_string(GetPlayerOutfit(pd)->fields.PlayerName) : "";

                        if (!State.AutoVotekickTargetFC.empty() && (fc == State.AutoVotekickTargetFC || name == State.AutoVotekickTargetFC)) {
                            State.AutoVotekickRoundsLeft--;
                            State.AutoVotekickPendingScan = false;
                            State.AutoVotekickScanTimeout = 0.f;
                            State.lobbyRpcQueue.push(new RpcVoteKick(p));
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        State.AutoVotekickScanTimeout += Time_get_deltaTime(NULL);
                        if (State.AutoVotekickScanTimeout > 5.f) {
                            State.AutoVotekickScanTimeout = 0.f;
                            State.AutoVotekickPendingScan = false;
                            State.AutoVotekickActive = false;
                        }
                    }
                }
                else {
                    State.AutoVotekickPendingScan = false;
                    State.AutoVotekickActive = false;
                }
            }
            // Force Host 
            static bool prevAutoKickHostActiveForReset = false;
            static float forceHostSettleTimer = 0.f;
            static int32_t activeTargetHostClientId = -1;
            if (State.AutoKickHostActive && !prevAutoKickHostActiveForReset) {
                // just toggled on � clear any stale memory from a previous session
                forceHostSettleTimer = 0.f;
                activeTargetHostClientId = -1;
            }
            prevAutoKickHostActiveForReset = State.AutoKickHostActive;

            if (State.AutoKickHostActive) {
                if (IsHost()) {
                    forceHostSettleTimer = 0.f;
                    activeTargetHostClientId = -1;
                    State.AutoKickHostActive = false; // got host � stop, don't just sit there flagged "on" doing nothing
                    State.Save();
                }
                else if (IsInLobby() && !State.VotekickRejoinPending && !State.JoinLobby && !State.AutoVotekickActive) {
                    forceHostSettleTimer += Time_get_deltaTime(NULL);

                    if (State.ForceHostResetTarget) {
                        activeTargetHostClientId = -1; // force re-engagement even if host identity is unchanged
                        State.ForceHostResetTarget = false;
                    }

                    if (forceHostSettleTimer >= 0.05f) {
                        int32_t currentHostClientId = ((InnerNetClient*)(*Game::pAmongUsClient))->fields.HostId;
                        PlayerControl* hostPc = nullptr;

                        for (auto p : GetAllPlayerControl()) {
                            if (p != nullptr && p->fields._.OwnerId == currentHostClientId && p != *Game::pLocalPlayer) {
                                hostPc = p;
                                break;
                            }
                        }

                        if (hostPc != nullptr && currentHostClientId != activeTargetHostClientId) {
                            forceHostSettleTimer = 0.f;
                            activeTargetHostClientId = currentHostClientId;

                            auto pd = GetPlayerData(hostPc);
                            if (pd != nullptr) {
                                std::string hostFC = pd->fields.FriendCode ? convert_from_string(pd->fields.FriendCode) : "";
                                if (hostFC.empty() && GetPlayerOutfit(pd) && GetPlayerOutfit(pd)->fields.PlayerName) {
                                    hostFC = convert_from_string(GetPlayerOutfit(pd)->fields.PlayerName);
                                }
                                State.AutoVotekickTargetFC = hostFC;
                            }
                            State.AutoVotekickActive = true;
                            State.AutoVotekickWaitingForRejoin = false;
                            State.AutoVotekickPendingScan = false;
                            State.AutoVotekickScanTimeout = 0.f;
                            State.AutoVotekickRoundsLeft = 2;
                            State.lobbyRpcQueue.push(new RpcVoteKick(hostPc));
                        }
                    }
                }
                else {
                    forceHostSettleTimer = 0.f;
                    if (!IsInLobby()) activeTargetHostClientId = -1; // left the lobby entirely, don't carry stale id into the next one
                }
            }

            // Auto Votekick Everyone  dynamically rescans each cycle (no frozen queue, picks up new joiners),
// caps at 3 rounds against whoever's currently the ONLY other player left, stops the instant we're host.
            static float everyoneSettleTimer = 0.f;
            if (!(State.AutoVotekickEveryoneActive && !State.AutoVotekickActive && IsInLobby() && !IsHost())) {
                everyoneSettleTimer = 0.f; // reset whenever we're not actively waiting to scan
            }
            bool everyoneSettled = false;
            if (State.AutoVotekickEveryoneActive && !State.AutoVotekickActive && IsInLobby() &&
                !State.VotekickRejoinPending && !State.JoinLobby && !IsHost()) {
                everyoneSettleTimer += Time_get_deltaTime(NULL);
                // 0.4s wasn't enough specifically after a fresh REJOIN - the
                // host's PlayerControl replicates fast, but other players'
                // objects take longer to reappear, so early scans were only
                // ever seeing the host and re-targeting them in a loop.
                everyoneSettled = everyoneSettleTimer >= 1.5f;
            }
            if (State.AutoVotekickEveryoneActive && !State.AutoVotekickActive && IsInLobby() &&
                !State.VotekickRejoinPending && !State.JoinLobby && !IsHost() && everyoneSettled) {
                everyoneSettleTimer = 0.f;
                std::vector<std::pair<PlayerControl*, std::string>> others;
                for (auto p : GetAllPlayerControl()) {
                    if (p == nullptr || p == *Game::pLocalPlayer) continue;
                    auto pd = GetPlayerData(p);
                    if (pd == nullptr) continue;
                    std::string fc = pd->fields.FriendCode ? convert_from_string(pd->fields.FriendCode) : "";
                    std::string name = (GetPlayerOutfit(pd) && GetPlayerOutfit(pd)->fields.PlayerName) ? convert_from_string(GetPlayerOutfit(pd)->fields.PlayerName) : "";
                    std::string key = !fc.empty() ? fc : name;
                    if (!key.empty()) others.push_back({ p, key });
                }

                static std::map<int32_t, int> everyoneRoundsUsed;

                // drop bookkeeping for anyone no longer in the lobby
                for (auto it = everyoneRoundsUsed.begin(); it != everyoneRoundsUsed.end(); ) {
                    bool stillHere = std::any_of(others.begin(), others.end(), [&](auto& pr) { return pr.first->fields._.OwnerId == it->first; });
                    it = stillHere ? std::next(it) : everyoneRoundsUsed.erase(it);
                }

                PlayerControl* target = nullptr;
                std::string targetKey;
                for (auto& [p, key] : others) {
                    if (everyoneRoundsUsed[p->fields._.OwnerId] < 3) { target = p; targetKey = key; break; }
                }

                if (target == nullptr) {
                    // everyone left has already been tried 3 times and we're still not host � stop rather than loop forever
                    State.AutoVotekickEveryoneActive = false;
                    everyoneRoundsUsed.clear();
                }
                else {
                    everyoneRoundsUsed[target->fields._.OwnerId]++;
                    State.AutoVotekickTargetFC = targetKey;
                    State.AutoVotekickActive = true;
                    State.AutoVotekickWaitingForRejoin = false;
                    State.AutoVotekickPendingScan = false;
                    State.AutoVotekickScanTimeout = 0.f;
                    State.AutoVotekickRoundsLeft = 0; // single shot per call � we manage round counting ourselves here
                    State.lobbyRpcQueue.push(new RpcVoteKick(target));
                }
            }

            // Cancel active cycles if force host is toggled off
            static bool prevAutoKickHostActive = false;
            if (prevAutoKickHostActive && !State.AutoKickHostActive) {
                State.AutoVotekickActive = false;
                State.AutoVotekickPendingScan = false;
                State.AutoVotekickWaitingForRejoin = false;
                State.VotekickRejoinPending = false;
                State.JoinLobby = false;
                State.VotekickCycleCounter = 0;
            }
            prevAutoKickHostActive = State.AutoKickHostActive;

            static bool prevAutoVotekickEveryoneActive = false;
            if (prevAutoVotekickEveryoneActive && !State.AutoVotekickEveryoneActive) {
                State.VotekickCycleCounter = 0;
            }
            prevAutoVotekickEveryoneActive = State.AutoVotekickEveryoneActive;

            static bool onStart = true;
            if (!IsInLobby()) {
                State.LobbyTimer = 600.f;
                State.JoinedAsHost = false;
            }

            if (!IsInGame()) {
                if (State.PlayMedbayScan) {
                    State.PlayMedbayScan = false;
                }
                if (State.PlayWeaponsAnimation) {
                    State.PlayWeaponsAnimation = false;
                }
            }

            if (!IsInGame()) {
                State.InMeeting = false;
                State.DisableLights = false;
                State.DisableLightSwitches = false;
                State.DisableComms = false;
                State.DisableReactor = false;
                State.DisableOxygen = false;
                State.InfiniteMushroomMixup = false;
                State.AutoRepairSabotage = false;
                State.CloseAllDoors = false;
                State.SpamReport = false;
                State.DisableVents = false;
                State.SpamMovingPlatform = false;

                if (!IsInLobby()) {
                    State.selectedPlayers = {};
                    //State.EnableZoom = false; //intended as we don't want stuff like the taskbar and danger meter disappearing on game start
                    State.FreeCam = false; //moving after game start / on joining new game
                    State.ChatFocused = false; //failsafe
                    State.Firework = false;
                }
            }
            else {
                if (!State.rpcQueue.empty()) {
                    auto rpc = State.rpcQueue.front();
                    //Looks like there is a check on Task completion when u are dead.
                    //The maximum amount of Tasks that can be completed per Update is at 6 (but it's 1 cuz u still get kicked).
                    static auto maxProcessedTasks = 0;
                    if (!State.SafeMode) {
                        maxProcessedTasks = 765; //max tasks per task type = 255, # task types = 3, max tasks = 765 simple math
                    }
                    else {
                        maxProcessedTasks = 1; //originally 6
                    }
                    auto processedTaskCompletes = 0;
                    if (dynamic_cast<RpcCompleteTask*>(rpc))
                    {
                        if (processedTaskCompletes < maxProcessedTasks)
                        {
                            State.rpcQueue.pop();
                            rpc->Process();
                            processedTaskCompletes++;
                        }
                    }
                    else
                    {
                        State.rpcQueue.pop();
                        rpc->Process();
                    }
                    delete rpc;
                }

                if (State.CloseAllDoors) {
                    for (auto door : State.mapDoors) {
                        State.rpcQueue.push(new RpcCloseDoorsOfType(door, false));
                    }
                    State.CloseAllDoors = false;
                }

                if (State.MoveInVentAndShapeshift && (((*Game::pLocalPlayer)->fields.inVent) || (*Game::pLocalPlayer)->fields.shapeshifting)) {
                    (*Game::pLocalPlayer)->fields.moveable = true;
                }

                if (IsHost() && State.GameLoaded && State.UseGameModeDuration && !State.GameModeDurationOver) {
                    State.GameModeDurationTimer += Time_get_deltaTime(NULL);
                    if (State.GameModeDurationTimer >= (float)State.GameModeDuration) {
                        State.GameModeDurationOver = true;
                        GameManager_RpcEndGame(GameManager__TypeInfo->static_fields->_Instance_k__BackingField, GameOverReason__Enum::CrewmatesByTask, false, NULL);
                    }
                }
            }

            if ((IsInGame() || IsInLobby()) &&
                *Game::pLocalPlayer != nullptr && (*Game::pLocalPlayer)->fields.MyPhysics != nullptr) {
                auto local = *Game::pLocalPlayer;
                auto pData = GetPlayerData(local);

                if (State.AlwaysMove && !State.ChatFocused &&
                    !local->fields.petting && !local->fields.walkingToVent && State.HasSpawnedIn)
                    (*Game::pLocalPlayer)->fields.moveable = true;

                if (State.FakeAlive && pData->fields.IsDead) {
                    pData->fields.IsDead = false;
                }
            }

            if (State.SnipeColor && (IsInGame() || IsInLobby()) && !(State.Cycler && State.RandomColor)) {
                auto outfit = GetPlayerOutfit(GetPlayerData(*Game::pLocalPlayer));
                if ((!State.SafeMode || IsColorAvailable(State.SelectedColorId)) && outfit != NULL &&
                    outfit->fields.ColorId != State.SelectedColorId) {
                    std::queue<RPCInterface*>* queue = nullptr;
                    if (IsInGame())
                        queue = &State.rpcQueue;
                    else if (IsInLobby())
                        queue = &State.lobbyRpcQueue;

                    if (!IsHost() && State.SafeMode) {
                        queue->push(new RpcSetColor(State.SelectedColorId));
                        LOG_INFO("Successfully sniped your desired color!");
                    }
                    else {
                        queue->push(new RpcForceColor(*Game::pLocalPlayer, State.SelectedColorId));
                        LOG_INFO("Successfully sniped your desired color!");
                    }
                }
            }

            if (State.SpoofLevel && (IsInGame() || IsInLobby()) && !State.activeImpersonation) {
                int fakeLevel = State.SafeMode ? std::clamp(State.FakeLevel, 1, 100001) : State.FakeLevel;
                if (IsInGame() && (GetPlayerData(*Game::pLocalPlayer)->fields.PlayerLevel + 1) != fakeLevel)
                    State.rpcQueue.push(new RpcSetLevel(*Game::pLocalPlayer, fakeLevel));
                else if (IsInLobby() && (GetPlayerData(*Game::pLocalPlayer)->fields.PlayerLevel + 1) != fakeLevel)
                    State.lobbyRpcQueue.push(new RpcSetLevel(*Game::pLocalPlayer, fakeLevel));
            }

            if (IsInLobby()) {
                if (State.originalName == "-") {
                    auto outfit = GetPlayerOutfit(GetPlayerData(*Game::pLocalPlayer));
                    if (outfit != NULL) {
                        State.originalName = convert_from_string(outfit->fields.PlayerName);
                        State.originalPet = outfit->fields.PetId;
                        State.originalSkin = outfit->fields.SkinId;
                        State.originalHat = outfit->fields.HatId;
                        State.originalVisor = outfit->fields.VisorId;
                        State.originalNamePlate = outfit->fields.NamePlateId;
                    }
                }

                if (!State.lobbyRpcQueue.empty()) {
                    auto rpc = State.lobbyRpcQueue.front();
                    State.lobbyRpcQueue.pop();

                    rpc->Process();
                    delete rpc;
                }
            }

            static int rpcDelay = 0;
            if ((IsInGame() || IsInLobby()) && !State.taskRpcQueue.empty()) {
                if (rpcDelay <= 0) {
                    auto rpc = State.taskRpcQueue.front();
                    State.taskRpcQueue.pop();
                    rpc->Process();
                    delete rpc;
                    rpcDelay = State.SafeMode ? int(0.1 * GetFps()) : 0;
                }
                else rpcDelay--;
            }

            if (!IsInGame() && !State.rpcQueue.empty()) State.rpcQueue = {};
            if (!IsInLobby() && !State.lobbyRpcQueue.empty()) State.lobbyRpcQueue = {};
            if (!IsInGame() && !IsInLobby() && !State.taskRpcQueue.empty()) State.taskRpcQueue = {};

            if ((IsInGame() || IsInLobby()) && GameOptions().GetGameMode() == GameModes__Enum::Normal && GetPlayerData(*Game::pLocalPlayer) != NULL) {
                if ((IsHost() || !State.SafeMode) && State.Impostor_NoKillCooldown) {
                    if (GameLogicOptions().GetKillCooldown() > 0)
                        (*Game::pLocalPlayer)->fields.killTimer = 0.f;
                    else
                        GameLogicOptions().SetFloat(app::FloatOptionNames__Enum::KillCooldown, 0.0042069f); //force cooldown > 0 as ur unable to kill otherwise
                }
                if (IsInGame() && State.InfiniteMeetings) {
                    (*Game::pLocalPlayer)->fields.RemainingEmergencies = 69420;
                    //if (GameOptions().HasOptions())
                        //(*Game::pShipStatus)->fields.EmergencyCooldown = (float)GameOptions().GetInt(app::Int32OptionNames__Enum::EmergencyCooldown);
                }
            }
            if ((IsInGame() || IsInLobby()) && GameOptions().GetGameMode() == GameModes__Enum::HideNSeek && State.Impostor_NoKillCooldown) {
                auto localData = GetPlayerData(*Game::pLocalPlayer);
                app::RoleBehaviour* playerRole = localData->fields.Role;
                app::RoleTypes__Enum role = playerRole != nullptr ? (playerRole)->fields.Role : app::RoleTypes__Enum::Crewmate;
                if (IsHost() || !State.SafeMode) (*Game::pLocalPlayer)->fields.killTimer = 0;
            }

            static int weaponsDelay = 0;

            if (weaponsDelay <= 0 && IsInGame()) {
                if (State.PlayWeaponsAnimation == true) {
                    State.rpcQueue.push(new RpcPlayAnimation(6));
                    weaponsDelay = GetFps(); //Should be approximately 1 second
                }
            }
            else {
                weaponsDelay--;
            }

            if (State.Cycler && State.CycleName) {
                State.SetName = false;
                State.ServerSideCustomName = false;
            }

            if (State.CycleForEveryone) {
                if (State.CycleName)
                    State.ForceNameForEveryone = false;
                if (State.RandomColor)
                    State.ForceColorForEveryone = false;
            }

            /*if (!IsHost()) {
                State.DisableMeetings = false;
                State.DisableSabotages = false;
                State.NoGameEnd = false;
                State.ForceColorForEveryone = false;
            }*/

            if (!IsHost() && State.SafeMode) {
                //State.CycleForEveryone = false;
                //State.ForceNameForEveryone = false;
                State.TeleportEveryone = false;
                //State.GodMode = false;
            }

            if (State.CycleTimer < 0.25f) State.CycleTimer = 0.25f;
            if (State.HostCycleTimer < 0.1f) State.HostCycleTimer = 0.1f;

            // Resolve missing host name when joining through a code / invite using GetHostUsername which is known to work
            if (!State.LobbyHistory.empty() && State.LobbyHistory.front().HostName.empty() && IsInLobby()) {
                std::string host = GetHostUsername();
                if (!host.empty())
                    State.LobbyHistory.front().HostName = RemoveHtmlTags(host);
            }

            if (State.VotekickRejoinPending) {
                if (IsHost()) {
                    State.VotekickCycleCounter = 0;
                    // became host during the settle window - no need to leave and rejoin at all
                    State.VotekickRejoinPending = false;
                    State.AutoVotekickWaitingForRejoin = false;
                }
                else {
                    State.VotekickRejoinDelay -= Time_get_deltaTime(NULL);
                    if (State.VotekickRejoinDelay <= 0.f) {
                        if (IsHost()) {
                            State.VotekickRejoinPending = false;
                            State.AutoVotekickWaitingForRejoin = false;
                        }
                        else {
                            State.VotekickRejoinPending = false;
                            State.JoinLobbyCode = State.VotekickRejoinLobbyCode;
                            State.JoinLobby = true;
                            // Final round (RoundsLeft hit 0) didn't get us host and
// AutoVotekickActive already went false, with nothing
// left to re-trigger a new cycle against the SAME
// still-present host - Force Host's outer scan only
// re-engages when the host identity CHANGES. Flag this
// so, on rejoin, Force Host treats the still-current
// host as "new" and immediately restarts a fresh
// 2-fast+1-checked cycle instead of stalling.
                            if (State.AutoKickHostActive) State.ForceHostResetTarget = true;
                        }
                    }
                }
            }

            // static int joinDelay = 0;
            // if (joinDelay > 0) joinDelay--;
            if (State.JoinLobby/* && joinDelay <= 0*/) {
                AmongUsClient_ExitGame(*Game::pAmongUsClient, DisconnectReasons__Enum::ExitGame, NULL);
                void* routine = AmongUsClient_CoFindGameInfoFromCodeAndJoin(*Game::pAmongUsClient,
                    GameCode_GameNameToInt(convert_to_string(State.JoinLobbyCode), NULL),
                    NULL);
                if (routine != NULL)
                    MonoBehaviour_StartCoroutine((MonoBehaviour*)*Game::pAmongUsClient, routine, NULL);
                State.JoinLobby = false;
                // joinDelay = 100;
            }

            // ------------------------------------------------------------------------------
            //  Create Lobby
            //  Order is always: (1) fully leave any session  ->  (2) be on the main menu  ->
            //  (3) open Create Game ONCE (or reuse the one that's already open)  ->  (4) confirm ONCE.
            // ------------------------------------------------------------------------------
            static bool createLeaveRequested = false;  // ExitGame already sent for this request
            static bool createMenuOpened = false;      // OpenCreateGame already sent for this request
            static float createMenuOpenWait = 0.f;     // settle timer before opening, then time since opening
            static bool createMenuReloaded = false;    // main menu already reloaded to clear a stale Create Game screen
            static float createReloadWatch = 0.f;      // watchdog for that reload
            static constexpr float CREATE_MENU_CONFIRM_DELAY = 0.5f; // let the new screen fully open before confirming

            if (!State.CreateLobby) {
                createLeaveRequested = false;
                createMenuOpened = false;
                createMenuOpenWait = 0.f;
                createMenuReloaded = false;
                createReloadWatch = 0.f;
            }
            else {
                if (ClientConnected() || IsInGame() || IsInLobby()) {
                    // Still inside a lobby / game / end screen: leave first, create afterwards.
                    if (!createLeaveRequested) {
                        createLeaveRequested = true;
                        s_farmLeaveRequested = true;
                        LOG_DEBUG("Create lobby: still in a session, leaving it first");
                        AmongUsClient_ExitGame(*Game::pAmongUsClient, DisconnectReasons__Enum::ExitGame, NULL);
                    }
                    createMenuOpened = false;
                    createMenuOpenWait = 0.f;
                    createMenuReloaded = false;
                    createReloadWatch = 0.f;
                }
                else if (State.CurrentScene == "MainMenu") {
                    createLeaveRequested = false;
                    s_farmLeaveRequested = false;

                    if (!createMenuOpened) {
                        if (CreateGameScreenOpen()) {
                            // A Create Game screen is already up (left over from a failed attempt, or opened by
                            // hand). Confirming on it never works - rebuild the main menu and open a fresh one.
                            if (!createMenuReloaded) {
                                LOG_DEBUG("Create lobby: stale Create Game screen found - reloading the main menu first");
                                createMenuReloaded = true;
                                SceneManager_LoadScene(convert_to_string("MainMenu"), NULL);
                            }
                            createMenuOpenWait = 0.f; // restart the settle once the old screen is gone
                            createReloadWatch += Time_get_deltaTime(NULL);
                            if (createReloadWatch >= 5.f) { // it never went away - reload again
                                createMenuReloaded = false;
                                createReloadWatch = 0.f;
                            }
                        }
                        else if (createMenuReloaded && createMenuOpenWait < kMenuSettleSeconds) {
                            // Fresh menu just loaded - let it settle before opening Create Game on it.
                            createMenuOpenWait += Time_get_deltaTime(NULL);
                            createReloadWatch = 0.f;
                        }
                        else {
                            static std::string mainMenuManagerTypeName =
                                translate_type_name("MainMenuManager, Assembly-CSharp");
                            Type* mainMenuManagerType =
                                Type_GetType(convert_to_string(mainMenuManagerTypeName), NULL);
                            Object_1__Array* mmInstances =
                                mainMenuManagerType != nullptr
                                ? (Object_1__Array*)Object_1_FindObjectsOfType(mainMenuManagerType, NULL)
                                : nullptr;

                            if (mmInstances != nullptr && mmInstances->max_length > 0 && mmInstances->vector[0] != nullptr) {
                                try {
                                    MainMenuManager_OpenCreateGame((MainMenuManager*)mmInstances->vector[0], NULL);
                                    createMenuOpened = true;
                                    createMenuOpenWait = 0.f;
                                    createMenuReloaded = false;
                                    createReloadWatch = 0.f;
                                    LOG_DEBUG("Create lobby: opened a fresh Create Game screen");
                                }
                                catch (...) {
                                    LOG_ERROR("Create lobby: opening the Create Game screen threw");
                                }
                            }
                        }
                    }
                    else {
                        // Open the Create Game screen first, then wait 0.5s before touching/confirming it.
                        // This prevents Confirm from hitting the previous/transitioning screen.
                        createMenuOpenWait += Time_get_deltaTime(NULL);

                        if (createMenuOpenWait >= CREATE_MENU_CONFIRM_DELAY) {
                            static std::string createGameOptionsTypeName =
                                translate_type_name("CreateGameOptions, Assembly-CSharp");
                            Type* createGameOptionsType =
                                Type_GetType(convert_to_string(createGameOptionsTypeName), NULL);
                            Object_1__Array* cgoInstances =
                                createGameOptionsType != nullptr
                                ? (Object_1__Array*)Object_1_FindObjectsOfType(createGameOptionsType, NULL)
                                : nullptr;

                            if (cgoInstances != nullptr && cgoInstances->max_length > 0 &&
                                cgoInstances->vector[0] != nullptr) {
                                CreateGameOptions* menu = (CreateGameOptions*)cgoInstances->vector[0];
                                try {
                                    CreateGameOptions_SetTag(menu, State.CreateLobbyFilterTag, NULL);
                                    LOG_DEBUG(std::format("Create lobby: confirming newly opened Create Game screen (custom server: {})",
                                        State.UseCustomServer ? State.CustomServerIp + ":" + std::to_string(State.CustomServerPort) : std::string("off")));
                                    CreateGameOptions_Confirm(menu, NULL);
                                    State.CreateLobby = false; // the game now needs ~1-2s to actually create it
                                    createMenuOpened = false;
                                    createMenuOpenWait = 0.f;
                                }
                                catch (...) {
                                    // The Create Game screen exists; only the confirmation failed.
                                    // Do NOT reopen it, or we stack a second Create Game screen.
                                    if (ClientConnected()) {
                                        // The game had already started connecting when it threw - confirming a second time on top of that
                                        // is what left the lobby 'never appearing'. Treat it as confirmed.
                                        LOG_ERROR("Create lobby: confirming the Create Game screen threw, but the game is already connecting - not confirming again");
                                        State.CreateLobby = false;
                                        createMenuOpened = false;
                                        createMenuOpenWait = 0.f;
                                    }
                                    else {
                                        LOG_ERROR("Create lobby: confirming the Create Game screen threw; retrying the same screen after a longer wait");
                                        createMenuOpened = true;
                                        createMenuOpenWait = -kConfirmRetryExtraWait; // confirm again after kConfirmRetryExtraWait + the normal delay
                                    }
                                }
                            }
                            else if (createMenuOpenWait >= 5.f) {
                                LOG_DEBUG("Create lobby: Create Game screen never appeared, retrying open");
                                createMenuOpened = false;
                                createMenuOpenWait = 0.f;
                            }
                        }
                    }
                }
                // else: not connected and not on the main menu yet (scene still loading) - just wait.
            }

            // ------------------------------------------------------------------------------
            //  Auto Level Farm state machine
            // ------------------------------------------------------------------------------
            static bool prevAutoLevelFarmActive = false;
            static bool autoFarmOwnsCreateLobby = false;
            static bool farmTurnedOnCustomServer = false;   // the farm (not the user) enabled the server override
            static bool farmSavedSpoofLevel = false;        // SpoofLevel as it was when the farm was switched on
            static std::string farmSavedServerIp;
            static decltype(State.CustomServerPort) farmSavedServerPort{};
            if (prevAutoLevelFarmActive && !State.AutoLevelFarmActive) {
                // The override is saved to disk, so leaving it on would send every later lobby
                // (manual ones too) to the glitch server.
                if (farmTurnedOnCustomServer) {
                    State.UseCustomServer = false;
                    State.CustomServerIp = farmSavedServerIp;
                    State.CustomServerPort = farmSavedServerPort;
                    farmTurnedOnCustomServer = false;
                    LOG_DEBUG("AutoLevelFarm: stopped, custom server override restored");
                }
                // Switched off: don't leave a queued Create Lobby behind that would fire after the toggle.
                if (autoFarmOwnsCreateLobby) State.CreateLobby = false;
                autoFarmOwnsCreateLobby = false;
                s_farmLeaveRequested = false;
            }
            if (prevAutoLevelFarmActive && !State.AutoLevelFarmActive) {
                // Switched off (button OR keybind): drop everything the farm was doing, so the game behaves normally again.
                LOG_DEBUG("AutoLevelFarm: switched off - dropping the farm state");
                if (s_fastStage == 3 && s_fastRejoin && !s_fastJoinSent && *Game::pAmongUsClient != nullptr
                    && (*Game::pAmongUsClient)->fields._.GameState == InnerNetClient_GameStates__Enum::Ended) {
                    // The end screen was skipped and the rejoin never happened - without it the client sits on a blank screen.
                    LOG_DEBUG("AutoLevelFarm: switched off in the middle of a fast cycle - rejoining the lobby");
                    InnerNetClient_JoinGame((InnerNetClient*)(*Game::pAmongUsClient), NULL);
                }
                FastDrainReset();
                StopFarmRun();
                State.rpcQueue = {};
                State.AutoLevelFarmPhase = Settings::LevelFarmAutoPhase::Idle;
                State.AutoLevelFarmPhaseTimer = 0.f;
                s_menuResetPending = false;
                s_farmLeaveCountsAsRound = false;
                State.SpoofLevel = farmSavedSpoofLevel; // the farm turned the spoof on - give it back as it was
                LogSpoof("farm switched off, restored");
            }
            if (!prevAutoLevelFarmActive && State.AutoLevelFarmActive) {
                // Switched on (button OR keybind): always start from a clean state. Idle then does the right thing for
                // wherever you are: main menu -> create a lobby, lobby -> start it, in a game -> farm in it.
                LOG_DEBUG(std::format("AutoLevelFarm: switched on (scene {}, in lobby {}, in game {}, host {})",
                    State.CurrentScene, IsInLobby(), IsInGame(), IsHost()));
                FastDrainReset();
                s_fastPrevSkipped = false;
                s_fastNullGrants = 0;
                StopFarmRun();
                State.AutoLevelFarmPhase = Settings::LevelFarmAutoPhase::Idle;
                State.AutoLevelFarmPhaseTimer = 0.f;
                s_farmLeaveRequested = false;
                s_menuResetPending = false;
                farmSavedSpoofLevel = State.SpoofLevel;
                g_farmLevelsGained = 0;
                g_farmSince = (double)Time_get_realtimeSinceStartup(NULL);
                State.SpoofLevel = true; // the first real farm of every lobby runs with the level spoof
                LogSpoof("farm switched on");
            }
            prevAutoLevelFarmActive = State.AutoLevelFarmActive;

            if (State.AutoLevelFarmActive) {
                FarmAccountWatchdog();
                // Keep the spoofed endpoint pointed at whichever server candidate we're
                // currently on, so every CreateLobby in this session targets it.
                if (!State.GlitchFarmServerList.empty()) {
                    if (!State.UseCustomServer && !farmTurnedOnCustomServer) {
                        farmTurnedOnCustomServer = true;
                        farmSavedServerIp = State.CustomServerIp;
                        farmSavedServerPort = State.CustomServerPort;
                    }
                    State.UseCustomServer = true;
                    auto& srv = State.GlitchFarmServerList[State.GlitchFarmServerIndex % (int)State.GlitchFarmServerList.size()];
                    State.CustomServerIp = TrimServerText(srv.Ip);
                    State.CustomServerPort = srv.Port;
                }

                State.AutoLevelFarmPhaseTimer += Time_get_deltaTime(NULL);
                // Watchdog only (not a delay): if a phase makes no progress for this long, give up on it.
                const float PHASE_TIMEOUT = 15.f;
                bool timedOut = State.AutoLevelFarmPhaseTimer > PHASE_TIMEOUT;

                auto advancePhase = [&](Settings::LevelFarmAutoPhase next) {
                    LOG_DEBUG(std::format("AutoLevelFarm: phase {} -> {}", (int)State.AutoLevelFarmPhase, (int)next));
                    StatsSnapshot(std::format("phase {} -> {}", (int)State.AutoLevelFarmPhase, (int)next));
                    CalcOnPhase(next);
                    State.AutoLevelFarmPhase = next;
                    State.AutoLevelFarmPhaseTimer = 0.f;
                    };

                // Leave whatever session we're in, THEN (once fully out) go back to Idle to create the next
                // lobby. Used by "farm finished", "lobby got patched" and every failure path.
                auto beginLeave = [&](bool countsAsRound) {
                    CalcReport(countsAsRound ? "round done" : "aborted", countsAsRound);
                    // A create that fails leaves a dead Create Game screen behind and maybe a half-started
                    // connection. Cancel it now and rebuild the main menu before the retry.
                    const bool failedWhileCreating =
                        State.AutoLevelFarmPhase == Settings::LevelFarmAutoPhase::CreatingLobby
                        || State.AutoLevelFarmPhase == Settings::LevelFarmAutoPhase::WaitingLobbyReady;
                    StopFarmRun();
                    FastDrainReset();
                    s_fastLastDone = -1.f;
                    State.CreateLobby = false;
                    s_farmLeaveRequested = false;
                    s_farmLeaveCountsAsRound = countsAsRound;
                    s_menuSettle = 0.f;
                    s_settleTarget = failedWhileCreating ? kFailedCreateSettleSeconds : kMenuSettleSeconds;
                    s_settleDisconnectSeen = s_disconnectEvents;
                    s_menuResetPending = failedWhileCreating;
                    if (failedWhileCreating) {
                        s_farmLeaveRequested = true; // our own exit - not a surprise disconnect
                        AmongUsClient_ExitGame(*Game::pAmongUsClient, DisconnectReasons__Enum::ExitGame, NULL);
                    }
                    advancePhase(Settings::LevelFarmAutoPhase::LeavingForNextRound);
                    };

                auto reportAttemptFailed = [&]() {
                    // Centralized "give up on this attempt" path. Every stuck/timeout branch, lost connection
                    // and the level check itself funnel through here, so a server that gets the automation
                    // stuck (not just one that fails the level check) also eventually gets rotated away from.
                    State.GlitchFarmFailStreak++;
                    LOG_DEBUG(std::format("AutoLevelFarm: attempt failed (streak {}/1, last disconnect reason {})",
                        State.GlitchFarmFailStreak, (int)State.LastDisconnectReason));
                    if (State.GlitchFarmFailStreak >= 1 && !State.GlitchFarmServerList.empty()) {
                        State.GlitchFarmServerIndex = (State.GlitchFarmServerIndex + 1) % (int)State.GlitchFarmServerList.size();
                        State.GlitchFarmFailStreak = 0;
                        LOG_DEBUG(std::format("AutoLevelFarm: 1 failures - switching to server index {}", State.GlitchFarmServerIndex));
                    }
                    beginLeave(false);
                    };

                // A disconnect landed while the lobby was being created. That is usually a stray late event from the
                // previous session, not the server's fault - retry on the SAME server from a clean menu. Only when
                // it happens twice in a row do we blame the server and rotate.
                auto createInterrupted = [&](const char* why) {
                    s_createInterrupts++;
                    LOG_DEBUG(std::format("AutoLevelFarm: create interrupted ({}) - attempt {} on this server, last disconnect reason {}",
                        why, s_createInterrupts, (int)State.LastDisconnectReason));
                    if (s_createInterrupts >= 2) {
                        s_createInterrupts = 0;
                        reportAttemptFailed();
                    }
                    else {
                        beginLeave(false);
                    }
                    };

                // A fast cycle finished (we are back in the lobby): count it, then either end this lobby or go on to the next cycle.
                auto quickCycleDone = [&]() {
                    // Fast drains don't load the round, so the real PlayerLevel is not
                    // updated/observable here. Count completed fast cycles instead.
                    State.AutoLevelFarmQuickCyclesDone++;

                    LOG_DEBUG(std::format(
                        "AutoLevelFarm: quick cycle {} complete (target {})",
                        State.AutoLevelFarmQuickCyclesDone, FarmLobbyCap()));
                    CalcOnCycleDone(State.AutoLevelFarmQuickCyclesDone);
                    PruneDisconnectHandlers(State.AutoLevelFarmQuickCyclesDone);
                    DrainDiag(State.AutoLevelFarmQuickCyclesDone);

                    if (State.AutoLevelFarmQuickCyclesDone >= FarmLobbyCap()) {
                        // 90 fast drains completed in this lobby. Leave cleanly and
                        // let the normal state machine create a fresh lobby.
                        LOG_DEBUG(std::format(
                            "AutoLevelFarm: completed {} quick cycles - ending this lobby and restarting",
                            State.AutoLevelFarmQuickCyclesDone));
                        State.GlitchFarmFailStreak = 0;
                        beginLeave(true);
                    }
                    else {
                        State.GlitchFarmFailStreak = 0;
                        advancePhase(Settings::LevelFarmAutoPhase::QuickStarting);
                    }
                    };
                // Start the next cycle from the lobby.
                auto quickCycleStart = [&]() {
                    if (State.AutoLevelFarmQuickCyclesDone <= 1)
                        LOG_DEBUG(std::format("[FASTSTATE] drain starts: kFastDrain {} fastDisabled {} fails {} | skip reload {} (off {}, by kick {}) | pipeline {} (off {}) | host {} scene {}",
                            (int)kFastDrain, (int)s_fastDisabled, s_fastFails, (int)kFastSkipSceneReload, (int)s_fastSkipDisabled,
                            (int)(s_fastSkipDisabled && !s_fastSkipOffByNull), (int)kFastPipelineEnd, (int)s_fastPipelineDisabled, (int)IsHost(), State.CurrentScene));
                    if (kFastDrain && !s_fastDisabled && State.AutoLevelFarmQuickCyclesDone <= 3)
                        FastDrainReconnectSelf("before KickNotJoinedPlayers", false);
                    AmongUsClient_KickNotJoinedPlayers(*Game::pAmongUsClient, NULL);
                    if (kFastDrain && !s_fastDisabled) {
                        LOG_DEBUG("AutoLevelFarm: fast quick cycle - starting without loading the round");
                        FastDrainArm();
                    }
                    InnerNetClient_SendStartGame((InnerNetClient*)(*Game::pAmongUsClient), NULL);
                    if (kFastDrain && !s_fastDisabled) FastDrainPipelineEnd();
                    advancePhase(Settings::LevelFarmAutoPhase::WaitingGameStart);
                    };

                bool inQuickCyclePhase = (State.AutoLevelFarmPhase == Settings::LevelFarmAutoPhase::QuickStarting
                    || State.AutoLevelFarmPhase == Settings::LevelFarmAutoPhase::WaitingGameStart
                    || State.AutoLevelFarmPhase == Settings::LevelFarmAutoPhase::QuickEnding);

                if (State.AutoLevelFarmQuickPaused && inQuickCyclePhase) {
                    // Frozen mid-cycle: don't let the phase timer creep toward a timeout while
                    // paused, and skip the switch entirely so AutoLevelFarmQuickCyclesDone stays
                    // exactly where it is until unpaused.
                    State.AutoLevelFarmPhaseTimer = 0.f;
                    FastDrainHoldTimers(); // a fast cycle's own watchdogs must not run out while paused either
                }
                else if (FarmPhaseNeedsConnection(State.AutoLevelFarmPhase) && !ClientConnected()) {
                    // We were dropped (or left) in the middle of a farm. The kill loop / end sequence was
                    // already stopped by the disconnect hook - recover instead of waiting on a lobby that's gone.
                    LOG_DEBUG("AutoLevelFarm: lost connection mid-farm");
                    reportAttemptFailed();
                }
                else
                    switch (State.AutoLevelFarmPhase) {
                    case Settings::LevelFarmAutoPhase::Idle:
                        if (IsInGame() || IsInLobby()) {
                            if (!IsHost()) {
                                // Only the host can start a game - leave and farm in a lobby of our own.
                                LOG_DEBUG("AutoLevelFarm: not the host of this lobby - leaving it to farm in one of our own");
                                beginLeave(false);
                            }
                            else if (IsInGame()) {
                                advancePhase(Settings::LevelFarmAutoPhase::WaitingBeforeFarm); // a game is already running - farm in it
                            }
                            else {
                                advancePhase(Settings::LevelFarmAutoPhase::StartingFarmGame);  // in a lobby - just start the game
                            }
                        }
                        else if (ClientConnected()) {
                            // Half-connected leftovers (joining / ended) - get out first, never create on top of it.
                            beginLeave(false);
                        }
                        else if (State.CurrentScene == "MainMenu" && FarmAccountSignedOut()) {
                            // Signed out: every create fails until the account is back. Wait for the watchdog's sign-in
                            // instead of opening Create Game over and over.
                            State.AutoLevelFarmPhaseTimer = 0.f;
                            const float holdNow = Time_get_realtimeSinceStartup(NULL);
                            if (holdNow >= s_acctNextHoldLog) {
                                s_acctNextHoldLog = holdNow + 30.f;
                                LOG_DEBUG("AutoLevelFarm: account is signed out - not creating a lobby until it is signed in again");
                            }
                        }
                        else if (State.CurrentScene == "MainMenu") {
                            // The Create Lobby block above opens Create Game once (or reuses the open one).
                            s_createDisconnectSnapshot = s_disconnectEvents;
                            State.CreateLobby = true;
                            autoFarmOwnsCreateLobby = true;
                            advancePhase(Settings::LevelFarmAutoPhase::CreatingLobby);
                        }
                        else if (timedOut) {
                            // Not connected, but never reached the main menu (some other scene) - go there.
                            SceneManager_LoadScene(convert_to_string("MainMenu"), NULL);
                            State.AutoLevelFarmPhaseTimer = 0.f;
                        }
                        break;

                    case Settings::LevelFarmAutoPhase::CreatingLobby:
                        if (s_disconnectEvents != s_createDisconnectSnapshot) {
                            createInterrupted("disconnected before the lobby was confirmed");
                        }
                        else if (!State.CreateLobby) {
                            // Confirm was pressed. The game needs ~1-2s to create it - don't touch anything meanwhile.
                            autoFarmOwnsCreateLobby = false;
                            advancePhase(Settings::LevelFarmAutoPhase::WaitingLobbyReady);
                        }
                        else if (timedOut) reportAttemptFailed();
                        break;

                    case Settings::LevelFarmAutoPhase::WaitingLobbyReady:
                        if (IsInLobby()) {
                            s_createInterrupts = 0;
                            advancePhase(Settings::LevelFarmAutoPhase::StartingFarmGame);
                        }
                        else if (s_disconnectEvents != s_createDisconnectSnapshot) {
                            createInterrupted("disconnected while the lobby was being created");
                        }
                        else if (State.AutoLevelFarmPhaseTimer > kCreateWaitSeconds) {
                            LOG_DEBUG("AutoLevelFarm: the lobby never appeared after confirming");
                            reportAttemptFailed();
                        }
                        break;

                    case Settings::LevelFarmAutoPhase::StartingFarmGame:
                        if (IsInLobby()) {
                            AmongUsClient_KickNotJoinedPlayers(*Game::pAmongUsClient, NULL);
                            InnerNetClient_SendStartGame((InnerNetClient*)(*Game::pAmongUsClient), NULL);
                            advancePhase(Settings::LevelFarmAutoPhase::WaitingFarmGameStart);
                        }
                        else if (timedOut) reportAttemptFailed();
                        break;

                    case Settings::LevelFarmAutoPhase::WaitingFarmGameStart:
                        if (IsInGame()) advancePhase(Settings::LevelFarmAutoPhase::WaitingBeforeFarm);
                        else if (timedOut) advancePhase(Settings::LevelFarmAutoPhase::StartingFarmGame);
                        break;

                    case Settings::LevelFarmAutoPhase::WaitingBeforeFarm:
                        // Kept on purpose: gives the freshly started game time to finish loading/spawning
                        // before the kill spam begins.
                        if (State.AutoLevelFarmPhaseTimer >= State.AutoLevelFarmStartDelay)
                            advancePhase(Settings::LevelFarmAutoPhase::StartingFarm);
                        break;

                    case Settings::LevelFarmAutoPhase::StartingFarm:
                        if (IsInGame() && !State.farmLoop) {
                            State.rpcQueue.push(new RpcSetRole(*Game::pLocalPlayer, RoleTypes__Enum::ImpostorGhost));
                            State.farmCount = FarmKillFrames();
                            g_farmPlannedFrames = State.farmCount;
                            s_calc.plannedFrames = State.farmCount;
                            s_calc.plannedDelay = FarmEndDelay();
                            LOG_DEBUG(std::format("[CALC] round plan: {} kill frames + {:.0f}s end delay, cap {} cycles (fallback until the pool is known)",
                                s_calc.plannedFrames, s_calc.plannedDelay, FarmLobbyCap()));
                            State.farmLoop = true;
                            advancePhase(Settings::LevelFarmAutoPhase::Farming);
                        }
                        else if (timedOut) reportAttemptFailed();
                        break;

                    case Settings::LevelFarmAutoPhase::Farming:
                        State.AutoLevelFarmPhaseTimer = 0.f; // a real farm takes as long as it takes - no watchdog here

                        if (!State.farmLoop) {
                            // First real farm is complete. From this point onward we want the
                            // genuine session level exposed so a patched lobby can reject us.
                            State.SpoofLevel = false;
                            LogSpoof("first farm finished, real level exposed");

                            State.AutoLevelFarmQuickCyclesDone = 0; // cycle count for this lobby: the first level check below makes it 1
                            State.FarmEndIsQuickCycle = false; // real kill farm just finished - keep the slow delay so XP registers
                            State.CurrentFarmEndPhase = Settings::FarmEndPhase::SetRealRole;
                            advancePhase(Settings::LevelFarmAutoPhase::EndingFarmSequence);
                        }
                        break;

                    case Settings::LevelFarmAutoPhase::EndingFarmSequence:
                        if (State.CurrentFarmEndPhase != Settings::FarmEndPhase::None)
                            State.AutoLevelFarmPhaseTimer = 0.f; // the tuned end delay can be long - the 15s watchdog only counts after it
                        if (State.CurrentFarmEndPhase == Settings::FarmEndPhase::None)
                            advancePhase(s_fastFirstRound ? Settings::LevelFarmAutoPhase::WaitingGameStart : Settings::LevelFarmAutoPhase::WaitingEndGameScreen);
                        else if (timedOut) advancePhase(Settings::LevelFarmAutoPhase::WaitingEndGameScreen); // escape hatch
                        break;

                    case Settings::LevelFarmAutoPhase::WaitingEndGameScreen: {
                        static std::string endGameManagerTypeName = translate_type_name("EndGameManager, Assembly-CSharp");
                        Type* endGameManagerType = Type_GetType(convert_to_string(endGameManagerTypeName), NULL);
                        Object_1__Array* egmInstances = endGameManagerType != nullptr
                            ? (Object_1__Array*)Object_1_FindObjectsOfType(endGameManagerType, NULL) : nullptr;
                        if (egmInstances != nullptr && egmInstances->max_length > 0) {
                            advancePhase(Settings::LevelFarmAutoPhase::PressingPlayAgain);
                        }
                        else if (timedOut) reportAttemptFailed(); // give up this round
                        break;
                    }

                    case Settings::LevelFarmAutoPhase::PressingPlayAgain: {
                        static std::string endGameManagerTypeName2 = translate_type_name("EndGameManager, Assembly-CSharp");
                        Type* endGameManagerType2 = Type_GetType(convert_to_string(endGameManagerTypeName2), NULL);
                        Object_1__Array* egmInstances2 = endGameManagerType2 != nullptr
                            ? (Object_1__Array*)Object_1_FindObjectsOfType(endGameManagerType2, NULL) : nullptr;
                        if (egmInstances2 != nullptr && egmInstances2->max_length > 0) {
                            EndGameManager* mgr = (EndGameManager*)egmInstances2->vector[0];
                            if (mgr != nullptr && mgr->fields.Navigation != nullptr) {
                                EndGameNavigation_NextGame(mgr->fields.Navigation, NULL);
                                advancePhase(Settings::LevelFarmAutoPhase::WaitingLobbyAfterPlayAgain);
                            }
                            else if (timedOut) advancePhase(Settings::LevelFarmAutoPhase::WaitingEndGameScreen); // retry
                        }
                        else if (timedOut) advancePhase(Settings::LevelFarmAutoPhase::WaitingEndGameScreen); // retry
                        break;
                    }

                    case Settings::LevelFarmAutoPhase::WaitingLobbyAfterPlayAgain:
                        if (IsInLobby()) quickCycleDone();
                        else if (timedOut) reportAttemptFailed();
                        break;

                    case Settings::LevelFarmAutoPhase::QuickStarting:
                        if (IsInLobby()) quickCycleStart();
                        else if (timedOut) {
                            reportAttemptFailed();
                        }
                        break;

                    case Settings::LevelFarmAutoPhase::WaitingGameStart:
                        if (s_fastStage != 0) {
                            // Fast drain: the round never loads, so IsInGame() would never become true here.
                            const int fastResult = FastDrainTick();
                            if (fastResult > 0) {
                                advancePhase(Settings::LevelFarmAutoPhase::WaitingLobbyAfterPlayAgain);
                                if (kFastChainCycles && !State.AutoLevelFarmQuickPaused && IsInLobby()) {
                                    // Same frame: count the finished cycle and start the next one (used to cost two idle frames).
                                    quickCycleDone();
                                    if (State.AutoLevelFarmPhase == Settings::LevelFarmAutoPhase::QuickStarting && IsInLobby())
                                        quickCycleStart();
                                }
                            }
                            else if (fastResult < 0 && s_fastFirstRound) {
                                s_firstEndDisabled = true;
                                LOG_DEBUG("AutoLevelFarm: the fast end of the kill round failed - the normal end screen is used from now on");
                                beginLeave(false);
                            }
                            else if (fastResult < 0) {
                                s_fastFails++;
                                LOG_DEBUG(std::format("AutoLevelFarm: fast cycle failed ({}/{} in a row) - leaving this lobby", s_fastFails, kFastMaxFails));
                                if (s_fastFails >= kFastMaxFails && !s_fastDisabled) {
                                    s_fastDisabled = true;
                                    LOG_DEBUG("AutoLevelFarm: fast drain disabled - normal quick cycles from now on");
                                }
                                beginLeave(false); // resets the fast state and starts over in a fresh lobby
                            }
                        }
                        else if (IsInGame()) advancePhase(Settings::LevelFarmAutoPhase::QuickEnding);
                        else if (timedOut) advancePhase(Settings::LevelFarmAutoPhase::QuickStarting);
                        break;

                    case Settings::LevelFarmAutoPhase::QuickEnding:
                        if (!IsInGame()) {
                            advancePhase(Settings::LevelFarmAutoPhase::WaitingLobbyAfterPlayAgain);
                            break;
                        }

                        State.FarmEndIsQuickCycle = true;
                        State.CurrentFarmEndPhase = Settings::FarmEndPhase::SetRealRole;
                        State.FarmEndPhaseTimer = 0.f;
                        advancePhase(Settings::LevelFarmAutoPhase::EndingFarmSequence);
                        break;

                    case Settings::LevelFarmAutoPhase::LeavingForNextRound:
                        // 1) Leave the lobby / game / end screen - requested ONCE, then wait for the client to
                        //    actually report "not joined" (no fixed pause needed).
                        if (ClientConnected() || IsInLobby() || IsInGame()) {
                            s_menuSettle = 0.f;
                            if (!s_farmLeaveRequested) {
                                s_farmLeaveRequested = true;
                                AmongUsClient_ExitGame(*Game::pAmongUsClient, DisconnectReasons__Enum::ExitGame, NULL);
                            }
                            else if (timedOut) {
                                s_farmLeaveRequested = false; // exit never completed - ask again
                                State.AutoLevelFarmPhaseTimer = 0.f;
                            }
                            break;
                        }

                        // 2) Out of the session - wait for the main menu itself before touching Create Game.
                        if (State.CurrentScene != "MainMenu") {
                            s_menuSettle = 0.f;
                            if (timedOut) {
                                SceneManager_LoadScene(convert_to_string("MainMenu"), NULL);
                                State.AutoLevelFarmPhaseTimer = 0.f;
                            }
                            break;
                        }

                        // 3) A create that failed left a stale Create Game screen - rebuild the main menu once.
                        if (s_menuResetPending) {
                            LOG_DEBUG("AutoLevelFarm: create failed - reloading the main menu before retrying");
                            s_menuResetPending = false;
                            s_menuSettle = 0.f;
                            s_settleDisconnectSeen = s_disconnectEvents;
                            SceneManager_LoadScene(convert_to_string("MainMenu"), NULL);
                            break;
                        }

                        // 4) Let the menu settle before creating. A late disconnect from the old session restarts the
                        //    wait, so it can never land in the middle of the next create.
                        if (s_disconnectEvents != s_settleDisconnectSeen) {
                            s_settleDisconnectSeen = s_disconnectEvents;
                            s_menuSettle = 0.f;
                        }
                        s_menuSettle += Time_get_deltaTime(NULL);
                        if (s_menuSettle < s_settleTarget && !timedOut) break;

                        // 5) Ready. Idle will create the next lobby.
                        s_menuSettle = 0.f;
                        s_farmLeaveRequested = false;
                        State.SpoofLevel = true; // every new lobby's first farm runs with the level spoof
                        LogSpoof("back at the menu, ready for the next lobby");
                        if (s_farmLeaveCountsAsRound) State.AutoLevelFarmRoundsCompleted++;
                        s_farmLeaveCountsAsRound = false;
                        advancePhase(Settings::LevelFarmAutoPhase::Idle);
                        break;
                    }
            }

            // Real role, then fake/networked role, then end-game - a full second apart
            // instead of all queued together. Shared by manual Stop Level Farm and both
            // auto end paths.
            if (State.CurrentFarmEndPhase != Settings::FarmEndPhase::None && !IsInGame()) {
                // Game is gone (disconnected / already ended) - nothing left to end.
                State.CurrentFarmEndPhase = Settings::FarmEndPhase::None;
                State.FarmEndPhaseTimer = 0.f;
            }
            if (State.CurrentFarmEndPhase != Settings::FarmEndPhase::None) {
                State.FarmEndPhaseTimer += Time_get_deltaTime(NULL);
                // Real farm endings keep the full 1s + 1s delay (XP needs it to register).
                // Quick-cycle endings (the 100x start/end loop) use a much shorter delay
                // since no kills/XP are on the line there - just a level-check round.
                float roleDelay = State.FarmEndIsQuickCycle ? 0.f : 0.25f;
                float endGameDelay = State.FarmEndIsQuickCycle ? 0.f : FarmEndDelay();
                switch (State.CurrentFarmEndPhase) {
                case Settings::FarmEndPhase::SetRealRole:
                    State.rpcQueue.push(new SetRole(RoleTypes__Enum::Impostor));
                    State.CurrentFarmEndPhase = Settings::FarmEndPhase::SetFakeRole;
                    State.FarmEndPhaseTimer = 0.f;
                    break;
                case Settings::FarmEndPhase::SetFakeRole:
                    if (State.FarmEndPhaseTimer >= roleDelay) {
                        State.rpcQueue.push(new RpcSetRole(*Game::pLocalPlayer, RoleTypes__Enum::Impostor));
                        State.CurrentFarmEndPhase = Settings::FarmEndPhase::EndGame;
                        State.FarmEndPhaseTimer = 0.f;
                    }
                    break;
                case Settings::FarmEndPhase::EndGame:
                    if (State.FarmEndPhaseTimer >= endGameDelay) {
                        FastFirstRoundEndArm();
                        State.rpcQueue.push(new RpcEndGame(GameOverReason__Enum::ImpostorsByKill));
                        State.CurrentFarmEndPhase = Settings::FarmEndPhase::None;
                    }
                    break;
                default: break;
                }
            }
            static int reportDelay = 0;
            if (reportDelay <= 0 && State.SpamReport && (IsHost() || !State.SafeMode) && IsInGame()) {
                for (auto p : GetAllPlayerControl()) {
                    if (State.InMeeting)
                        State.rpcQueue.push(new RpcForceMeeting(p, PlayerSelection(p)));
                    else
                        State.rpcQueue.push(new RpcReportBody(PlayerSelection(p)));
                }
                reportDelay = 50; //Should be approximately 1 second
            }
            else {
                reportDelay--;
            }

            if (State.CrashSpamReport && IsInGame() && !State.GameLoaded) {
                State.rpcQueue.push(new RpcReportBody({}));
            }

            static int nameChangeCycleDelay = 0; //If we spam too many name changes, we're banned
            if (nameChangeCycleDelay <= 0 && State.SetName && !State.activeImpersonation && !State.ServerSideCustomName && !State.SafeMode) {
                if ((((IsInGame() || IsInLobby()) && (convert_from_string(NetworkedPlayerInfo_get_PlayerName(GetPlayerData(*Game::pLocalPlayer), nullptr)) != State.userName))
                    || ((!IsInGame() && !IsInLobby()) && GetPlayerName() != State.userName))
                    && !State.userName.empty() && (IsNameValid(State.userName) || (IsHost() || !State.SafeMode))) {
                    //SetPlayerName(State.userName);
                    //LOG_INFO("Name mismatch, setting name to \"" + State.userName + "\"");
                    if (IsInGame())
                        State.rpcQueue.push(new RpcSetName(State.userName));
                    else if (IsInLobby())
                        State.lobbyRpcQueue.push(new RpcSetName(State.userName));
                    nameChangeCycleDelay = 10; //Should be approximately 0.2 second
                }
            }
            else if (!State.SafeMode) {
                nameChangeCycleDelay--;
            }

            static int changeCycleDelay = 0; //controls the actual cosmetic cycler

            if (State.Cycler)
                State.CycleBetweenPlayers = false;
            if (State.CycleBetweenPlayers)
                State.Cycler = false;

            if ((!State.InMeeting || State.CycleInMeeting) && State.CanChangeOutfit) {
                if (changeCycleDelay <= 0) {
                    static int nameCtr = 0;

                    if (State.Cycler && !State.SafeMode && State.CycleName) {
                        // no need to check for name validity anymore, since name changing is only possible with reduced anticheats

                        // way better to look at
                        std::string randomName = "";
                        if (State.cyclerNameGeneration == 2 && !State.cyclerUserNames.empty()) {
                            if ((size_t)nameCtr >= State.cyclerUserNames.size()) nameCtr = 0;
                            randomName = State.cyclerUserNames[nameCtr];
                        }

                        if (State.CycleForEveryone) {
                            if (randomName.empty())
                                randomName = GenerateRandomString(State.cyclerNameGeneration == 1);

                            for (auto p : GetAllPlayerControl()) {
                                if (p == *Game::pLocalPlayer && State.activeImpersonation) continue;
                                PlayerControl_RpcSetName(p, convert_to_string(randomName), NULL);
                            }
                        }
                        else if (!State.activeImpersonation)
                            PlayerControl_RpcSetName(*Game::pLocalPlayer, convert_to_string(randomName), NULL);
                        nameCtr++;
                    }

                    if ((State.Cycler && State.RandomColor) || ((IsHost() || !State.SafeMode) && State.ColorCycledPlayers.size() != 0)) {
                        if ((IsHost() || !State.SafeMode) && (State.CycleForEveryone || State.ColorCycledPlayers.size() != 0)) {
                            for (auto p : GetAllPlayerControl()) {
                                if (p == *Game::pLocalPlayer && State.activeImpersonation) continue;
                                bool isColorCycling = std::find(State.ColorCycledPlayers.begin(), State.ColorCycledPlayers.end(), p->fields.PlayerId) != State.ColorCycledPlayers.end();
                                if (!State.CycleForEveryone && !isColorCycling &&
                                    !(State.Cycler && State.RandomColor && p == *Game::pLocalPlayer)) continue;

                                PlayerControl_RpcSetColor(p, GetRandomColorId(), NULL);
                            }
                        }
                        else if (!State.activeImpersonation) {
                            if (IsHost()) PlayerControl_RpcSetColor(*Game::pLocalPlayer, GetRandomColorId(), NULL);
                            else PlayerControl_CmdCheckColor(*Game::pLocalPlayer, GetRandomColorId(), NULL);
                        }
                    }

                    if (State.Cycler && (!State.activeImpersonation || (!State.SafeMode && State.CycleForEveryone))) {
                        if (State.RandomHat) {
                            std::vector availableHats = GetAllHats();
                            if (!State.SafeMode && State.CycleForEveryone) {
                                for (auto p : GetAllPlayerControl()) {
                                    if (p == *Game::pLocalPlayer && State.activeImpersonation) continue;
                                    PlayerControl_RpcSetHat(p, convert_to_string(availableHats[randi(0, (int)availableHats.size() - 1)]), NULL);
                                }
                            }
                            else if (!State.activeImpersonation)
                                PlayerControl_RpcSetHat(*Game::pLocalPlayer, convert_to_string(availableHats[randi(0, (int)availableHats.size() - 1)]), NULL);
                        }

                        if (State.RandomVisor) {
                            std::vector availableVisors = GetAllVisors();
                            if (!State.SafeMode && State.CycleForEveryone) {
                                for (auto p : GetAllPlayerControl()) {
                                    if (p == *Game::pLocalPlayer && State.activeImpersonation) continue;
                                    PlayerControl_RpcSetVisor(p, convert_to_string(availableVisors[randi(0, (int)availableVisors.size() - 1)]), NULL);
                                }
                            }
                            else if (!State.activeImpersonation)
                                PlayerControl_RpcSetVisor(*Game::pLocalPlayer, convert_to_string(availableVisors[randi(0, (int)availableVisors.size() - 1)]), NULL);
                        }

                        if (State.RandomSkin) {
                            std::vector availableSkins = GetAllSkins();
                            if (!State.SafeMode && State.CycleForEveryone) {
                                for (auto p : GetAllPlayerControl()) {
                                    if (p == *Game::pLocalPlayer && State.activeImpersonation) continue;
                                    PlayerControl_RpcSetSkin(p, convert_to_string(availableSkins[randi(0, (int)availableSkins.size() - 1)]), NULL);
                                }
                            }
                            else if (!State.activeImpersonation)
                                PlayerControl_RpcSetSkin(*Game::pLocalPlayer, convert_to_string(availableSkins[randi(0, (int)availableSkins.size() - 1)]), NULL);
                        }

                        if (State.RandomPet) {
                            std::vector availablePets = GetAllPets();
                            if (!State.SafeMode && State.CycleForEveryone) {
                                for (auto p : GetAllPlayerControl()) {
                                    if (p == *Game::pLocalPlayer && State.activeImpersonation) continue;
                                    PlayerControl_RpcSetPet(p, convert_to_string(availablePets[randi(0, (int)availablePets.size() - 1)]), NULL);
                                }
                            }
                            else if (!State.activeImpersonation)
                                PlayerControl_RpcSetPet(*Game::pLocalPlayer, convert_to_string(availablePets[randi(0, (int)availablePets.size() - 1)]), NULL);
                        }

                        if (State.RandomNamePlate) {
                            std::vector availableNamePlates = GetAllNamePlates();
                            if (!State.SafeMode && State.CycleForEveryone) {
                                for (auto p : GetAllPlayerControl()) {
                                    if (p == *Game::pLocalPlayer && State.activeImpersonation) continue;
                                    PlayerControl_RpcSetNamePlate(p, convert_to_string(availableNamePlates[randi(0, (int)availableNamePlates.size() - 1)]), NULL);
                                }
                            }
                            else if (!State.activeImpersonation)
                                PlayerControl_RpcSetNamePlate(*Game::pLocalPlayer, convert_to_string(availableNamePlates[randi(0, (int)availableNamePlates.size() - 1)]), NULL);
                        }
                    }
                    changeCycleDelay = int((IsHost() ? State.HostCycleTimer : State.CycleTimer) * GetFps());
                }
                else changeCycleDelay--;
            }

            if ((IsHost() || !State.SafeMode) && State.ForceColorForEveryone)
            {
                static int forceColorDelay = 0;
                for (auto player : GetAllPlayerControl()) {
                    if (forceColorDelay <= 0) {
                        auto outfit = GetPlayerOutfit(GetPlayerData(player));
                        auto colorId = outfit->fields.ColorId;
                        if (IsInGame() && colorId != State.HostSelectedColorId)
                            State.rpcQueue.push(new RpcForceColor(player, State.HostSelectedColorId));
                        else if (IsInLobby() && colorId != State.HostSelectedColorId)
                            State.lobbyRpcQueue.push(new RpcForceColor(player, State.HostSelectedColorId));
                        forceColorDelay = int(0.5 * GetFps());
                    }
                    else {
                        forceColorDelay--;
                    }
                }
            }

            if ((/*IsHost() || */!State.SafeMode) && State.ForceNameForEveryone) {
                static int forceNameDelay = 0;
                if (forceNameDelay <= 0) {
                    for (auto player : GetAllPlayerControl()) {
                        if (player == *Game::pLocalPlayer && State.SetName) continue;
                        if (!(State.CustomName && State.ServerSideCustomName && (player == *Game::pLocalPlayer || State.CustomNameForEveryone))) {
                            auto outfit = GetPlayerOutfit(GetPlayerData(player));
                            std::string playerName = convert_from_string(NetworkedPlayerInfo_get_PlayerName(GetPlayerData(player), nullptr));
                            std::string newName = std::format("{}<size=0><{}></size>", State.hostUserName, player->fields.PlayerId);
                            if (playerName == newName) continue;
                            if (IsHost()) {
                                PlayerControl_RpcSetName(player, convert_to_string(newName), NULL);
                                continue;
                            }
                            if (!State.SafeMode)
                                PlayerControl_CmdCheckName(player, convert_to_string(newName), NULL);
                        }
                    }
                    forceNameDelay = int(0.5 * GetFps());
                }
                else if (!State.SafeMode) {
                    forceNameDelay--;
                }
            }

            static float playerCycleDelay = 0;

            if (State.CycleBetweenPlayers && (IsInGame() || IsInLobby()) && (!State.InMeeting || State.CycleInMeeting) && State.CanChangeOutfit) {
                if (playerCycleDelay <= 0) {
                    std::vector<PlayerControl*> players = {};
                    for (auto player : GetAllPlayerControl()) {
                        if (GetPlayerData(player)->fields.Disconnected || player == *Game::pLocalPlayer)
                            continue; //we don't want to crash or expose ourselves
                        players.push_back(player);
                    }
                    if (players.empty())
                        playerCycleDelay = (IsHost() ? State.HostCycleTimer : State.CycleTimer) * GetFps();
                    else if (IsInGame() || IsInLobby()) {
                        int rand = randi(0, (int)players.size() - 1);
                        NetworkedPlayerInfo_PlayerOutfit* outfit = GetPlayerOutfit(GetPlayerData(players[rand]));
                        if (!State.SafeMode) ImpersonateName(GetPlayerData(players[rand]));
                        ImpersonateOutfit(outfit);
                        State.rpcQueue.push(new RpcSetLevel(*Game::pLocalPlayer, GetPlayerData(players[rand])->fields.PlayerLevel));
                        playerCycleDelay = (IsHost() ? State.HostCycleTimer : State.CycleTimer) * GetFps();
                        State.activeImpersonation = true;
                    }
                }
                else if (playerCycleDelay > 0)
                    playerCycleDelay--;
                else
                    playerCycleDelay = 0;
            }

            static int attachDelay = 0;
            auto playerToAttach = State.playerToAttach.validate();

            if (State.ActiveAttach && State.playerToAttach.has_value()) {
                if (attachDelay <= 0) {
                    auto pos = GetTrueAdjustedPosition(playerToAttach.get_PlayerControl());
                    if (State.AprilFoolsMode) pos.x -= (randi(0, 1) ? 0.5f : 0.2f);
                    CustomNetworkTransform_RpcSnapTo((*Game::pLocalPlayer)->fields.NetTransform, pos, NULL);
                    attachDelay = int(0.1 * GetFps());
                }
                else attachDelay--;
            }

            // Shift/Ctrl + Right-click Teleport
            static int ctrlRightClickDelay = 0;

            if ((IsInGame() || IsInLobby()) && !State.InMeeting && State.ShiftRightClickTP) {
                ImVec2 mouse = ImGui::GetMousePos();
                float xOffset = (DirectX::GetWindowSize(true).x - DirectX::GetWindowSize(false).x) / 2.f;
                float yOffset = (DirectX::GetWindowSize(true).y - DirectX::GetWindowSize(false).y) / 2.f;
                Vector2 target = { mouse.x + xOffset, (DirectX::GetWindowSize(true).y - mouse.y - yOffset) };
                bool isValid = target.x != 0.f && target.y != 0.f; // Prevent teleporting to origin
                if (isValid && ImGui::IsKeyDown(VK_SHIFT) && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                    if (State.ControlPet) {
                        State.petPos = ScreenToWorld(target);
                    }
                    else {
                        if (IsInGame()) State.rpcQueue.push(new RpcSnapTo(ScreenToWorld(target)));
                        if (IsInLobby()) State.lobbyRpcQueue.push(new RpcSnapTo(ScreenToWorld(target)));
                    }
                }
                else if (isValid && ImGui::IsKeyDown(VK_CONTROL) && ImGui::IsMouseDown(ImGuiMouseButton_Right)) {
                    if (ctrlRightClickDelay <= 0) {
                        if (State.ControlPet) {
                            State.petPos = ScreenToWorld(target);
                        }
                        else {
                            if (IsInGame()) State.rpcQueue.push(new RpcSnapTo(ScreenToWorld(target)));
                            if (IsInLobby()) State.lobbyRpcQueue.push(new RpcSnapTo(ScreenToWorld(target)));
                        }
                        ctrlRightClickDelay = int(0.1 * GetFps());
                    }
                    else ctrlRightClickDelay--;
                }
            }

            if (!State.KeepProtectedPlayers.empty()) {
                bool keepAsAngel = State.RealRole == RoleTypes__Enum::GuardianAngel;
                bool keepAsHost = (IsHost() && IsInGame()) || !State.SafeMode;
                if ((!IsInGame() && !IsInLobby()) || (!keepAsAngel && !keepAsHost)) {
                    State.KeepProtectedPlayers.clear();
                }
                else {
                    for (auto it = State.KeepProtectedPlayers.begin(); it != State.KeepProtectedPlayers.end();) {
                        PlayerControl* keepPc = GetPlayerControlById(*it);
                        auto keepPd = keepPc != nullptr ? GetPlayerData(keepPc) : nullptr;
                        if (keepPc != nullptr && (keepPd == nullptr || keepPd->fields.Disconnected || keepPd->fields.IsDead)) {
                            LOG_DEBUG("Keep Protected: stopped for player " + std::to_string((int)*it) + " (dead or disconnected)");
                            it = State.KeepProtectedPlayers.erase(it);
                        }
                        else ++it;
                    }
                    static auto lastKeepProtect = std::chrono::steady_clock::now();
                    static int keepProtectSent = 0;
                    auto keepProtectNow = std::chrono::steady_clock::now();
                    if (std::chrono::duration_cast<std::chrono::milliseconds>(keepProtectNow - lastKeepProtect).count() >= State.KeepProtectDelayMs) {
                        lastKeepProtect = keepProtectNow;
                        for (auto id : State.KeepProtectedPlayers) {
                            PlayerControl* keepTarget = GetPlayerControlById(id);
                            if (keepTarget == nullptr) continue;
                            auto keepData = GetPlayerData(keepTarget);   // null while the player is being removed (just left)
                            if (keepData == nullptr || keepData->fields.Disconnected) continue;
                            if (keepAsAngel)
                                PlayerControl_CmdCheckProtect(*Game::pLocalPlayer, keepTarget, NULL);
                            else {
                                auto keepOutfit = GetPlayerOutfit(keepData);
                                if (keepOutfit == nullptr) continue;
                                PlayerControl_RpcProtectPlayer(*Game::pLocalPlayer, keepTarget, keepOutfit->fields.ColorId, NULL);
                            }
                            keepProtectSent++;
                        }
                        if (keepProtectSent >= 100) {
                            LOG_DEBUG("Keep Protected: " + std::to_string(keepProtectSent) + " protects sent");
                            keepProtectSent = 0;
                        }
                    }
                }
            }

            if ((IsInGame() || IsInLobby()) && State.GodMode && ((IsHost() && IsInGame()) || !State.SafeMode)) {
                if (State.protectMonitor.find((*Game::pLocalPlayer)->fields.PlayerId) == State.protectMonitor.end()) {
                    PlayerControl_RpcProtectPlayer(*Game::pLocalPlayer, *Game::pLocalPlayer, GetPlayerOutfit(GetPlayerData(*Game::pLocalPlayer))->fields.ColorId, NULL);
                }
            }

            if (IsInGame() || IsInLobby()) {
                float aliveSpeed = 2.5f, ghostSpeed = 3.f;
                if ((*Game::pLocalPlayer)->fields.inMovingPlat)
                    (*Game::pLocalPlayer)->fields.MyPhysics->fields.Speed = aliveSpeed; //remove speed on moving platform to avoid slowing down
                else
                    (*Game::pLocalPlayer)->fields.MyPhysics->fields.Speed = State.MultiplySpeed ? (float)(aliveSpeed * State.PlayerSpeed) : aliveSpeed;
                (*Game::pLocalPlayer)->fields.MyPhysics->fields.GhostSpeed = State.MultiplySpeed ? (float)(ghostSpeed * State.PlayerSpeed) : ghostSpeed;
            }
            if (IsInGame() || IsInLobby()) {
                auto localData = GetPlayerData(*Game::pLocalPlayer);
                auto roleType = localData->fields.RoleType;
                bool roleAssigned = (*Game::pLocalPlayer)->fields.roleAssigned;

                if (!localData->fields.IsDead && (State.RealRole == RoleTypes__Enum::GuardianAngel || State.RealRole == RoleTypes__Enum::CrewmateGhost || State.RealRole == RoleTypes__Enum::ImpostorGhost))
                    State.IsRevived = true;
                else
                    State.IsRevived = false;

                std::queue<RPCInterface*>* queue = IsInGame() ? &State.rpcQueue : &State.lobbyRpcQueue;
                if (!IsHost() && (IsInMultiplayerGame() || IsInLobby())) {
                    if (roleType == RoleTypes__Enum::GuardianAngel && State.RealRole != RoleTypes__Enum::GuardianAngel) {
                        queue->push(new SetRole(RoleTypes__Enum::CrewmateGhost)); //prevent being unable to protect
                    }
                }
                static float slackerTimer = 0.f;
                if (!IsInGame()) slackerTimer = 0.f;
                if (!IsInGame() && !IsInLobby()) {
                    State.VoteImmunePlayers.clear();
                }

                if (IsHost() && IsInLobby() && State.AutoStartGame && !State.AutoLevelFarmActive && !State.Shields && (600 - State.LobbyTimer) >= State.AutoStartTimer && !autoStartedGame) {
                    autoStartedGame = true;
                    InnerNetClient_SendStartGame(__this, NULL);
                }

                if (!IsInGame()) { autoEndGameTimer = 0.f; autoEndedGame = false; }
                if (IsHost() && IsInGame() && State.AutoEndGame && !State.AutoLevelFarmActive && !State.Shields && !autoEndedGame) {
                    autoEndGameTimer += Time_get_deltaTime(NULL);
                    if (autoEndGameTimer >= State.AutoEndTimer) {
                        autoEndedGame = true;
                        State.rpcQueue.push(new RpcSetRole(*Game::pLocalPlayer, RoleTypes__Enum::Impostor));
                        State.rpcQueue.push(new SetRole(RoleTypes__Enum::Impostor));
                        State.rpcQueue.push(new RpcEndGame(GameOverReason__Enum::ImpostorsByKill));
                    }
                }

                if (IsHost() && IsInGame() && State.AutoKickSlackers) {
                    slackerTimer += Time_get_deltaTime(NULL);
                    if (slackerTimer >= (float)State.AutoKickSlackersGrace) {
                        for (auto pc : GetAllPlayerControl()) {
                            if (pc == nullptr || pc == *Game::pLocalPlayer) continue;
                            auto pd = GetPlayerData(pc);
                            if (pd == nullptr || pd->fields.Disconnected) continue;
                            if (PlayerIsImpostor(pd)) continue;
                            auto tasks = GetNormalPlayerTasks(pc);
                            if (tasks.empty()) continue;
                            int total = (int)tasks.size();
                            int completed = 0;
                            for (auto task : tasks) {
                                if (task != nullptr && NormalPlayerTask_get_IsComplete(task, NULL))
                                    completed++;
                            }
                            int pct = (total > 0) ? (completed * 100 / total) : 100;
                            if (pct < State.AutoKickSlackersThreshold) {
                                std::string fc = convert_from_string(pd->fields.FriendCode);
                                bool whitelisted = std::find(State.WhitelistFriendCodes.begin(), State.WhitelistFriendCodes.end(), fc) != State.WhitelistFriendCodes.end();
                                if (!whitelisted || !State.AutoKickSlackersIgnoreWhitelist) {
                                    std::string playerName = convert_from_string(NetworkedPlayerInfo_get_PlayerName(pd, NULL));
                                    LOG_DEBUG("Task Enforcer: kicking " + playerName + " (" + std::to_string(pct) + "% tasks)");
                                    std::string msg = std::format("{} was kicked by Task Enforcer ({}/{}% tasks)", playerName, pct, State.AutoKickSlackersThreshold);
                                    InnerNetClient_KickPlayer((InnerNetClient*)(*Game::pAmongUsClient), pc->fields._.OwnerId, false, NULL);

                                    Toasts::AddToast("Task Enforcer", msg, ImVec4(0.f, 1.f, 0.f, 1.f));
                                }
                            }
                        }
                        slackerTimer = 0.f;
                    }
                }

                if (IsInGame() && (*Game::pShipStatus) != NULL) {
                    const std::vector<const char*> SHIPVENTS = { "Admin", "Hallway", "Cafeteria", "Electrical", "Upper Engine", "Security", "Medbay", "Weapons", "Lower Reactor", "Lower Engine", "Shields", "Upper Reactor", "Upper Navigation", "Lower Navigation" };
                    const std::vector<const char*> HQVENTS = { "Balcony", "Cafeteria", "Reactor", "Laboratory", "Office", "Admin", "Greenhouse", "Medbay", "Decontamination", "Locker Room", "Launchpad" };
                    const std::vector<const char*> PBVENTS = { "Security", "Electrical", "O2", "Communications", "Office", "Admin", "Laboratory", "Lava Pool", "Storage", "Right Seismic", "Left Seismic", "Outside Admin" };
                    const std::vector<const char*> AIRSHIPVENTS = { "Vault", "Cockpit", "Viewing Deck", "Engine", "Kitchen", "Lower Main Hall", "Upper Main Hall", "Right Gap Room", "Left Gap Room", "Showers", "Records", "Cargo Bay" };
                    const std::vector<const char*> FUNGLEVENTS = { "Communications", "Kitchen", "Lookout", "Outside Dorm", "Laboratory", "Reactor", "Jungle (Laboratory)", "Jungle (Greenhouse)", "Splash Zone", "Cafeteria" };

                    std::vector<const char*> allVents;
                    switch (State.mapType) {
                    case Settings::MapType::Ship:
                        allVents = SHIPVENTS;
                        break;
                    case Settings::MapType::Hq:
                        allVents = HQVENTS;
                        break;
                    case Settings::MapType::Pb:
                        allVents = PBVENTS;
                        break;
                    case Settings::MapType::Airship:
                        allVents = AIRSHIPVENTS;
                        break;
                    case Settings::MapType::Fungle:
                        allVents = FUNGLEVENTS;
                        break;
                    }
                    int hqOffset = (int)(State.mapType == Settings::MapType::Hq);

                    static float ventTpDelay = 0.f;
                    if (ventTpDelay <= 0.f) {
                        if (State.SpamVentTpEveryoneRandom || State.spamRandomVentTpPlayers.size() != 0) {
                            for (auto p : GetAllPlayerControl()) {
                                if (State.IgnoreVentTpSelf && p == *Game::pLocalPlayer) continue;
                                if (!State.SpamVentTpEveryoneRandom) {
                                    auto it = std::find(State.spamRandomVentTpPlayers.begin(), State.spamRandomVentTpPlayers.end(), p->fields.PlayerId);
                                    if (it == State.spamRandomVentTpPlayers.end()) continue;
                                }

                                int ventId = randi(0 + hqOffset, (int)allVents.size() - 1 + hqOffset);

                                if (IsHost() || !State.SafeMode)
                                    PlayerPhysics_RpcBootFromVent(p->fields.MyPhysics, ventId, NULL);
                                else
                                    SendBootVentNonHost(p, ventId);

                                if (p == *Game::pLocalPlayer) State.AntiExploit_IsTeleportingSelf = true;
                            }
                        }

                        else if (State.SpamVentTpEveryone || !State.spamVentTpPlayers.empty()) {
                            for (auto p : GetAllPlayerControl()) {
                                if (p == NULL) continue;
                                if (State.IgnoreVentTpSelf && p == *Game::pLocalPlayer) continue;

                                bool isSpamVentedSeparately = State.spamVentTpPlayers.find(p->fields.PlayerId) != State.spamVentTpPlayers.end();

                                if (!State.SpamVentTpEveryone && !isSpamVentedSeparately) continue;

                                int ventId = isSpamVentedSeparately ? State.spamVentTpPlayers.at(p->fields.PlayerId) : State.SelectedVentId;

                                if (IsHost() || !State.SafeMode)
                                    PlayerPhysics_RpcBootFromVent(p->fields.MyPhysics, ventId, NULL);
                                else
                                    SendBootVentNonHost(p, ventId);

                                if (p == *Game::pLocalPlayer) State.AntiExploit_IsTeleportingSelf = true;
                            }
                        }
                        ventTpDelay = 0.75f;
                    }
                    else ventTpDelay -= Time_get_deltaTime(NULL);
                }

                if (!State.SafeMode && IsInGame() && *Game::pShipStatus != NULL && State.mapType == Settings::MapType::Fungle) {
                    static float ziplineClimbDelay = 0.f;
                    static bool ziplineTop = false;

                    if (State.SpamZiplineEveryone || !State.spamZiplinePlayers.empty()) {
                        if (ziplineClimbDelay <= 0.f) {
                            for (auto p : GetAllPlayerControl()) {
                                if (p == NULL) continue;
                                if (State.IgnoreZiplineSelf && p == *Game::pLocalPlayer) continue;

                                if (!State.SpamZiplineEveryone) {
                                    auto it = std::find(State.spamZiplinePlayers.begin(), State.spamZiplinePlayers.end(), p->fields.PlayerId);
                                    if (it == State.spamZiplinePlayers.end()) continue;
                                }

                                auto ziplineBehaviour = (ZiplineBehaviour*)((FungleShipStatus*)(*Game::pShipStatus))->fields._Zipline_k__BackingField;
                                if (ziplineBehaviour == NULL) continue;

                                PlayerControl_RpcUseZipline(p, p, ziplineBehaviour, ziplineTop, NULL);
                            }
                            ziplineTop = !ziplineTop;
                            ziplineClimbDelay = 2.5f;
                        }
                        else ziplineClimbDelay -= Time_get_deltaTime(NULL);
                    }
                    else ziplineClimbDelay = 0.f;
                }

                /*if (IsHost() && State.AutoStartGamePlayers && IsInLobby() && !editingAutoStartPlayerCount && !autoStartedGame) {  //this makes sure they dont start the game by mistake, if they are typing a 2 digit number eg 12
                    int playerCount = 0;
                    for (auto p : GetAllPlayerControl()) {
                        if (!p->fields.isNew) playerCount++;
                    }
                    if (playerCount >= State.AutoStartPlayerCount) {
                        autoStartedGame = true;
                        AmongUsClient_KickNotJoinedPlayers(*Game::pAmongUsClient, NULL);
                        InnerNetClient_SendStartGame((InnerNetClient*)(*Game::pAmongUsClient), NULL);
                    }
                }*/

                static int sabotageDelay = 0;
                static bool fixSabotage = false;
                if (sabotageDelay <= 0) {
                    if (IsInGame()) {
                        if (State.mapType != Settings::MapType::Fungle && State.DisableLightSwitches) {
                            for (int i = 0; i < 5; ++i) {
                                if (randi(0, 1)) ShipStatus_RpcUpdateSystem(*Game::pShipStatus, SystemTypes__Enum::Electrical, i, NULL);
                            }
                        }
                        if (fixSabotage) {
                            RepairSabotage(*Game::pLocalPlayer);
                            if (State.SpamDoors) {
                                for (auto door : il2cpp::Array((*Game::pShipStatus)->fields.AllDoors)) {
                                    ShipStatus_RpcUpdateSystem(*Game::pShipStatus, SystemTypes__Enum::Doors, (uint8_t)(door->fields.Id | 64), NULL);
                                    ShipStatus_UpdateSystem(*Game::pShipStatus, SystemTypes__Enum::Doors, *Game::pLocalPlayer, (uint8_t)(door->fields.Id | 64), NULL);
                                }
                            }
                        }
                        else {
                            if (State.DisableComms) {
                                ShipStatus_RpcUpdateSystem(*Game::pShipStatus, SystemTypes__Enum::Comms, 128, NULL);
                            }
                            if (State.DisableReactor) {
                                if (State.mapType == Settings::MapType::Ship || State.mapType == Settings::MapType::Hq || State.mapType == Settings::MapType::Fungle)
                                    ShipStatus_RpcUpdateSystem(*Game::pShipStatus, SystemTypes__Enum::Reactor, 128, NULL);
                                else if (State.mapType == Settings::MapType::Pb)
                                    ShipStatus_RpcUpdateSystem(*Game::pShipStatus, SystemTypes__Enum::Laboratory, 128, NULL);
                                else if (State.mapType == Settings::MapType::Airship)
                                    ShipStatus_RpcUpdateSystem(*Game::pShipStatus, SystemTypes__Enum::HeliSabotage, 128, NULL);
                            }
                            if ((State.mapType == Settings::MapType::Ship || State.mapType == Settings::MapType::Hq) && State.DisableOxygen) {
                                ShipStatus_RpcUpdateSystem(*Game::pShipStatus, SystemTypes__Enum::LifeSupp, 128, NULL);
                            }
                            if (State.mapType == Settings::MapType::Fungle && State.InfiniteMushroomMixup) {
                                ShipStatus_RpcUpdateSystem(*Game::pShipStatus, SystemTypes__Enum::MushroomMixupSabotage, 1, NULL);
                            }
                            if ((State.mapType == Settings::MapType::Pb || State.mapType == Settings::MapType::Airship || State.mapType == Settings::MapType::Fungle)
                                && State.SpamDoors) {
                                for (auto door : il2cpp::Array((*Game::pShipStatus)->fields.AllDoors)) {
                                    ShipStatus_RpcCloseDoorsOfType(*Game::pShipStatus, door->fields.Room, NULL);
                                }
                            }
                        }
                    }
                    sabotageDelay = int(0.2 * GetFps());
                }
                else sabotageDelay--;
            }

            if (!IsHost() && (IsInGame() || IsInLobby())) {
                State.DisableCallId = false;
                State.DisableKills = false;
                State.DisableMeetings = false;
                State.DisableSabotages = false;
            }
        }

        if (State.BanEveryone || State.KickEveryone) {
            auto allPlayers = GetAllPlayerControl();

            uint32_t localPlayerId = 0;
            if (Game::pLocalPlayer && *Game::pLocalPlayer)
                localPlayerId = (*Game::pLocalPlayer)->fields.PlayerId;

            auto now = std::chrono::steady_clock::now();

            for (auto playerControl : allPlayers) {
                if (!playerControl || playerControl->fields.PlayerId == localPlayerId) continue;

                auto playerData = GetPlayerDataById(playerControl->fields.PlayerId);
                if (!playerData) continue;

                if (State.Ban_IgnoreWhitelist && std::find(State.WhitelistFriendCodes.begin(), State.WhitelistFriendCodes.end(), convert_from_string(playerData->fields.FriendCode)) != State.WhitelistFriendCodes.end()) {
                    continue;
                }

                if (playerData->fields.ClientId == (*Game::pAmongUsClient)->fields._.ClientId) continue;
                // IS skill issues moment

                uint32_t playerId = playerControl->fields.PlayerId;

                if (State.playerPunishTimers.find(playerId) == State.playerPunishTimers.end()) {
                    State.playerPunishTimers[playerId] = now;
                }

                float delaySeconds = State.AutoPunishDelay;
                auto elapsed = std::chrono::duration<float>(now - State.playerPunishTimers[playerId]).count();

                if (elapsed >= delaySeconds) {
                    bool ShouldBan = State.BanEveryone;
                    app::InnerNetClient_KickPlayer((InnerNetClient*)(*Game::pAmongUsClient), playerControl->fields._.OwnerId, ShouldBan, NULL);
                    State.playerPunishTimers.erase(playerId);
                }
            }

            std::vector<uint32_t> activeIds;
            for (auto player : allPlayers) {
                if (player) activeIds.push_back(player->fields.PlayerId);
            }

            for (auto it = State.playerPunishTimers.begin(); it != State.playerPunishTimers.end();) {
                if (std::find(activeIds.begin(), activeIds.end(), it->first) == activeIds.end()) {
                    it = State.playerPunishTimers.erase(it);
                }
                else {
                    ++it;
                }
            }
        }

        if (State.KickByLockedName) {
            const auto allPlayers = GetAllPlayerControl();

            const std::unordered_set<std::string> BannedNamesSet(State.LockedNames.begin(), State.LockedNames.end());

            for (auto* pc : allPlayers) {
                if (!pc || pc == *Game::pLocalPlayer) continue;

                auto* pd = GetPlayerDataById(pc->fields.PlayerId);
                if (!pd) continue;

                const std::string name = strToLower(RemoveHtmlTags(convert_from_string(GetPlayerOutfit(GetPlayerData(pc))->fields.PlayerName)));
                const std::string puid = convert_from_string(pd->fields.Puid);
                const std::string fc = convert_from_string(pd->fields.FriendCode);

                State.CurrentNames.insert(name);

                if (!BannedNamesSet.contains(name)) continue;

                if (State.Ban_IgnoreWhitelist &&
                    std::find(State.WhitelistFriendCodes.begin(), State.WhitelistFriendCodes.end(), fc) != State.WhitelistFriendCodes.end()) {
                    continue;
                }

                if (pd->fields.ClientId == (*Game::pAmongUsClient)->fields._.ClientId) continue; // Don't kick yourself

                State.CurrentForbiddenNames.insert(name);

                if (State.ForbiddenNames.contains(name)) continue;

                State.ForbiddenNames.insert(name);

                app::InnerNetClient_KickPlayer((InnerNetClient*)(*Game::pAmongUsClient), pc->fields._.OwnerId, false, NULL);

                const std::string kickMsg = std::format("{} was detected by Name-Checker!", name);
                Toasts::AddToast("Name-Checker", kickMsg, ImVec4(0.f, 1.f, 0.f, 1.f));

                if (State.ShowPDataByNC) {
                    const std::string pdataMsg = std::format("<#ff033e><font=\"Barlow-Regular Outline\"><b>Name-Checker ~ Player Data:\n<voffset=-0.5>*</voffset> [<#FFF>{}</color>]\n\n<size=75%>Product User ID: <#FFF>{}</color>\nFriend Code: <#FFF>{}</b></font></size></color>", name, puid.empty() ? "<#F00>NONE</color>" : puid, fc.empty() ? "<#F00>NONE</color>" : fc);
                    ChatController_AddChatWarning(Game::HudManager.GetInstance()->fields.Chat, convert_to_string(pdataMsg), NULL);
                }
            }

            State.ForbiddenNames = std::move(State.CurrentForbiddenNames);
        }

        if (State.KickByWhitelist) {
            const auto allPlayers = GetAllPlayerControl();

            for (auto* pc : allPlayers) {
                if (!pc) continue;

                if (pc->fields.PlayerId == (*Game::pLocalPlayer)->fields.PlayerId) continue;

                auto* pd = GetPlayerDataById(pc->fields.PlayerId);
                if (!pd) continue;

                const std::string name = RemoveHtmlTags(convert_from_string(GetPlayerOutfit(GetPlayerData(pc))->fields.PlayerName));
                const std::string fc = convert_from_string(pd->fields.FriendCode);

                if (std::find(State.WhitelistFriendCodes.begin(), State.WhitelistFriendCodes.end(), fc) != State.WhitelistFriendCodes.end()) {
                    continue;
                }

                InnerNetClient_KickPlayer((InnerNetClient*)(*Game::pAmongUsClient), pc->fields._.OwnerId, false, NULL);

                if (State.WhitelistNotifications && State.NotifiedFriendCodes.find(fc) == State.NotifiedFriendCodes.end()) {
                    State.NotifiedFriendCodes.insert(fc);

                    std::string pdataMsg = std::format("<font=\"Barlow-Regular Outline\"><b><#FFF>({})</color> <#ff033e>tried to join to your server, but was kicked by a whitelist.</color></b></font></material>\n\n", fc);

                    if (State.ExtraCommands) {
                        pdataMsg += std::format("<font=\"Barlow-Regular Outline\"><b><#0F0>Use the command: <#fff>\"/Add {}\"</color>\nto whitelist player!</color></b></font></material>", fc);
                    }

                    ChatController_AddChatWarning(Game::HudManager.GetInstance()->fields.Chat, convert_to_string(pdataMsg), NULL);
                }
            }
        }
        if (!IsInLobby() && !IsInGame()) {
            State.NotifiedFriendCodes.clear();
        }

        if (State.BanLeavers) {
            auto allPlayers = GetAllPlayerControl();
            std::unordered_set<std::string> currentFriendCodes;

            std::string localFC;
            if (*Game::pLocalPlayer) {
                if (auto* localPD = GetPlayerDataById((*Game::pLocalPlayer)->fields.PlayerId)) {
                    localFC = convert_from_string(localPD->fields.FriendCode);
                }
            }

            for (auto* pc : allPlayers) {
                if (!pc || pc == *Game::pLocalPlayer) continue;

                auto* pd = GetPlayerDataById(pc->fields.PlayerId);
                if (!pd) continue;

                const std::string fc = convert_from_string(pd->fields.FriendCode);
                if (fc == localFC) continue;

                currentFriendCodes.insert(fc);

                if (State.Ban_IgnoreWhitelist && std::ranges::find(State.WhitelistFriendCodes, fc) != State.WhitelistFriendCodes.end()) continue;

                State.activeFriendCodes.insert(fc);

                if (State.joinLeaveCount[fc] > static_cast<int>(State.LeaveCount) - 1) {
                    app::InnerNetClient_KickPlayer((InnerNetClient*)(*Game::pAmongUsClient), pc->fields._.OwnerId, true, nullptr);

                    if (State.BL_AutoLeavers && std::ranges::find(State.BlacklistFriendCodes, fc) == State.BlacklistFriendCodes.end()) {
                        State.BlacklistFriendCodes.push_back(fc);
                    }

                    State.activeFriendCodes.erase(fc);
                }
            }

            for (const auto& fc : State.activeFriendCodes) {
                if (fc != localFC && currentFriendCodes.find(fc) == currentFriendCodes.end()) {
                    State.joinLeaveCount[fc]++;
                }
            }

            for (auto it = State.activeFriendCodes.begin(); it != State.activeFriendCodes.end(); ) {
                if (currentFriendCodes.find(*it) == currentFriendCodes.end() && *it != localFC)
                    it = State.activeFriendCodes.erase(it);
                else
                    ++it;
            }

            if (!localFC.empty()) {
                State.joinLeaveCount[localFC] = 0;
                State.activeFriendCodes.erase(localFC);
            }
        }

        if (!IsInLobby() && !IsInGame()) {
            State.joinLeaveCount.clear();
            State.activeFriendCodes.clear();
        }

        if (State.BanWarned || State.KickWarned) {
            auto allPlayers = GetAllPlayerControl();
            std::unordered_set<std::string> currentNotifiedCodes;

            for (auto playerControl : allPlayers) {
                if (!playerControl || playerControl == *Game::pLocalPlayer) continue;

                auto playerData = GetPlayerDataById(playerControl->fields.PlayerId);
                if (!playerData) continue;

                std::string friendCode = convert_from_string(playerData->fields.FriendCode);

                if (State.Ban_IgnoreWhitelist &&
                    std::find(State.WhitelistFriendCodes.begin(), State.WhitelistFriendCodes.end(), friendCode) != State.WhitelistFriendCodes.end()) {
                    continue;
                }

                int warnCount = State.WarnedFriendCodes[friendCode];

                if (warnCount >= State.MaxWarns) {
                    currentNotifiedCodes.insert(friendCode);

                    if (State.NotifiedWarnedPlayers.contains(friendCode)) continue;

                    State.NotifiedWarnedPlayers.insert(friendCode);

                    std::string action = State.BanWarned ? "banned" : "kicked";
                    std::string kickMsg = std::format("{} was {} for receiving {} warns", friendCode, action, State.MaxWarns);
                    Toasts::AddToast(State.BanWarned ? "Ban by Warns" : "Kick by Warns", kickMsg, ImVec4(1.f, 0.f, 0.f, 1.f));

                    if (State.BanWarned) {
                        app::InnerNetClient_KickPlayer((InnerNetClient*)(*Game::pAmongUsClient), playerControl->fields._.OwnerId, true, NULL);
                    }
                    else if (State.KickWarned) {
                        app::InnerNetClient_KickPlayer((InnerNetClient*)(*Game::pAmongUsClient), playerControl->fields._.OwnerId, false, NULL);
                    }
                }
            }
            State.NotifiedWarnedPlayers = std::move(currentNotifiedCodes);
        }

        static bool hasExited = false;
        static bool wasLowFps = false;

        if (State.LeaveDueLFPS &&
            !State.AutoLevelFarmActive &&
            !State.farmLoop &&
            State.CurrentFarmEndPhase == Settings::FarmEndPhase::None) {
            const auto currentTime = std::chrono::steady_clock::now();
            const std::chrono::duration<float> elapsed = currentTime - State.lastFrameTime;
            State.lastFrameTime = currentTime;

            const float fps = 1.0f / elapsed.count();

            if (IsInLobby() || IsInGame()) {
                if (fps < static_cast<float>(State.minFpsThreshold)) {
                    if (!wasLowFps) {
                        State.lowFpsStartTime = currentTime;
                        wasLowFps = true;
                    }
                    else {
                        if (!hasExited && std::chrono::duration<float>(currentTime - State.lowFpsStartTime).count() >= 0.35f) {
                            app::AmongUsClient_ExitGame((*Game::pAmongUsClient), DisconnectReasons__Enum::ExitGame, NULL);
                            hasExited = true;
                        }
                    }
                }
                else {
                    wasLowFps = false;
                }
            }
            else {
                hasExited = false;
                wasLowFps = false;
            }
        }

        if (State.TempBanEnabled) {
            static auto lastCheck = std::chrono::system_clock::now();
            auto now = std::chrono::system_clock::now();

            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - lastCheck).count() >= 100) /* <- trigger threshold (0,1 sec) */ {
                for (auto it = State.TempBannedFCs.begin(); it != State.TempBannedFCs.end();) {
                    if (now >= it->second) {
                        it = State.TempBannedFCs.erase(it);
                        State.Save();
                    }
                    else {
                        if (IsInGame() || IsInLobby()) {
                            for (auto p : GetAllPlayerControl()) {
                                if (convert_from_string(p->fields.FriendCode) == it->first) {
                                    // Re-ban temp-banned:
                                    if (IsInGame()) {
                                        State.rpcQueue.push(new PunishPlayer(p, false));
                                    }
                                    if (IsInLobby()) {
                                        State.lobbyRpcQueue.push(new PunishPlayer(p, false));
                                    }
                                }
                            }
                        }
                        ++it;
                    }
                }
                lastCheck = now;
            }
        }

        if (IsInLobby() && IsHost() && GameOptionsManager_get_HasOptions(GameOptionsManager_get_Instance(NULL), NULL) && *Game::pLocalPlayer != NULL) {
            GameOptions options;
            if (State.AutoHostRole && !State.Shields) {
                int index = (*Game::pLocalPlayer)->fields.PlayerId;
                auto assignedRole = State.assignedRoles[index];
                if (assignedRole != State.HostRoleToSet) {
                    int totalEngineers = (int)GetRoleCount(RoleType::Engineer, true) + (State.HostRoleToSet == RoleType::Engineer);
                    int totalScientists = (int)GetRoleCount(RoleType::Scientist, true) + (State.HostRoleToSet == RoleType::Scientist);
                    int totalTrackers = (int)GetRoleCount(RoleType::Tracker, true) + (State.HostRoleToSet == RoleType::Tracker);
                    int totalNoisemakers = (int)GetRoleCount(RoleType::Noisemaker, true) + (State.HostRoleToSet == RoleType::Noisemaker);
                    int totalDetectives = (int)GetRoleCount(RoleType::Detective, true) + (State.HostRoleToSet == RoleType::Detective);
                    int totalJudges = (int)GetRoleCount(RoleType::Judge, true) + (State.HostRoleToSet == RoleType::Judge);
                    int totalShapeshifters = (int)GetRoleCount(RoleType::Shapeshifter, true) + (State.HostRoleToSet == RoleType::Shapeshifter);
                    int totalPhantoms = (int)GetRoleCount(RoleType::Phantom, true) + (State.HostRoleToSet == RoleType::Phantom);
                    int totalVipers = (int)GetRoleCount(RoleType::Viper, true) + (State.HostRoleToSet == RoleType::Viper);
                    int totalImpostors = (int)GetRoleCount(RoleType::Impostor, true) + (State.HostRoleToSet == RoleType::Impostor);
                    int totalCrewmates = (int)GetRoleCount(RoleType::Crewmate, true) + (State.HostRoleToSet == RoleType::Crewmate);

                    int maxImpostors = GetMaxImpostorAmount((int)GetAllPlayerData().size());
                    int sumOfImpostorRoles = totalImpostors + totalShapeshifters + totalPhantoms + totalVipers;
                    int sumOfCrewmateRoles = totalEngineers + totalScientists + totalTrackers + totalNoisemakers + totalDetectives + totalJudges + totalCrewmates;

                    if (State.HostRoleToSet == RoleType::Impostor || State.HostRoleToSet == RoleType::Shapeshifter || State.HostRoleToSet == RoleType::Phantom || State.HostRoleToSet == RoleType::Viper) {
                        if (sumOfImpostorRoles <= maxImpostors) {
                            if (options.GetGameMode() == GameModes__Enum::HideNSeek) State.HostRoleToSet = RoleType::Impostor;
                            State.assignedRoles[index] = State.HostRoleToSet;
                        }
                    }
                    else {
                        if (sumOfCrewmateRoles <= (int)GetAllPlayerData().size() - maxImpostors) {
                            if (options.GetGameMode() == GameModes__Enum::HideNSeek) State.HostRoleToSet = RoleType::Engineer;
                            State.assignedRoles[index] = State.HostRoleToSet;
                        }
                    }
                }
            }
        }

        if (State.murderLoop) {
            auto selectedPlayer = State.selectedPlayer.validate();
            if (State.murderDelay <= 0) {
                if (State.murderCount > 0 && selectedPlayer.has_value() && !selectedPlayer.get_PlayerData()->fields.Disconnected) {
                    if (IsInGame()) {
                        State.rpcQueue.push(new RpcMurderLoop(*Game::pLocalPlayer, selectedPlayer.get_PlayerControl(), 1, false));
                    }
                    else if (IsInLobby()) {
                        State.lobbyRpcQueue.push(new RpcMurderLoop(*Game::pLocalPlayer, selectedPlayer.get_PlayerControl(), 1, false));
                    }
                    State.murderDelay = GetFps() / 12;
                    State.murderCount--;
                }
                else {
                    State.murderLoop = false;
                    State.murderCount = 0;
                }
            }
            else State.murderDelay--;
        }

        if (State.kickHostCount > 0) {
            if (State.kickHostDelay <= 0 && *Game::pLocalPlayer != NULL) {
                uint8_t gameDataTag = 5, rpcFlag = 2;

                auto writer = MessageWriter_Get(SendOption__Enum::Reliable, NULL);
                MessageWriter_StartMessage(writer, gameDataTag, NULL);
                MessageWriter_WriteInt32(writer, (*Game::pAmongUsClient)->fields._.GameId, NULL);

                for (int j = 0; j < 5; ++j) {
                    MessageWriter_StartMessage(writer, rpcFlag, NULL);
                    MessageWriter_WritePacked(writer, (*Game::pLocalPlayer)->fields._.NetId, NULL);
                    MessageWriter_WriteByte(writer, (uint8_t)RpcCalls__Enum::CheckShapeshift, NULL);
                    MessageExtensions_WriteNetObject(writer, (InnerNetObject*)(*Game::pLocalPlayer), NULL);
                    MessageWriter_WriteBoolean(writer, false, NULL);
                    MessageWriter_EndMessage(writer, NULL);
                }

                MessageWriter_EndMessage(writer, NULL);
                InnerNetClient_SendOrDisconnect((InnerNetClient*)(*Game::pAmongUsClient), writer, NULL);
                MessageWriter_Recycle(writer, NULL);

                State.kickHostDelay = 0;
                State.kickHostCount--;
            }
            else State.kickHostDelay--;
        }

        if (State.farmLoop && !IsInGame()) {
            StopFarmRun(); // left / dropped / game over - never spam murder RPCs at a lobby or menu
        }

        if (State.farmLoop) {
            if (State.farmDelay <= 0 && *Game::pLocalPlayer != NULL) {
                if (State.farmCount > 0) {
                    const int maxPackedRpcs = GetMessagePackingLimit();
                    uint8_t gameDataTag = 5, rpcFlag = 2;

                    auto writer = BeginPackedMessage();

                    for (int i = 0; i < maxPackedRpcs; ++i) {
                        BeginSubMessage(writer, (*Game::pLocalPlayer)->fields._.NetId);
                        MessageWriter_WriteByte(writer, (uint8_t)RpcCalls__Enum::MurderPlayer, NULL);
                        MessageExtensions_WriteNetObject(writer, (InnerNetObject*)(*Game::pLocalPlayer), NULL);
                        MessageWriter_WriteInt32(writer, (int32_t)MurderResultFlags__Enum::Succeeded, NULL);
                        EndSubMessage(writer);
                    }

                    EndPackedMessage(writer);

                    State.farmDelay = (std::max)(1, GetFps() / 60);
                    State.farmCount--;
                    CalcNoteKillBurst(maxPackedRpcs);
                    if (s_calc.killFrames == 1) LOG_DEBUG(std::format("[CALC] kill burst: {} packed RPCs per frame (MaxPlayers {}), {} frames planned = {} RPCs total",
                        maxPackedRpcs, GameOptions().GetInt(Int32OptionNames__Enum::MaxPlayers), State.farmCount + 1, (long long)(State.farmCount + 1) * maxPackedRpcs));
                    if (State.farmCount % 250 == 0) StatsSnapshot(std::format("farm: {} frames left, {:.0f} RPCs sent", State.farmCount, s_calc.killCalls));
                }
                else {
                    State.farmLoop = false;
                    State.farmCount = 0;
                    State.CurrentFarmEndPhase = Settings::FarmEndPhase::SetRealRole;
                }
            }
            else State.farmDelay--;
        }

        if (State.suicideLoop) {
            auto selectedPlayer = State.selectedPlayer.validate();
            if (State.suicideDelay <= 0) {
                if (State.suicideCount > 0 && selectedPlayer.has_value() && !selectedPlayer.get_PlayerData()->fields.Disconnected) {
                    if (IsInGame()) {
                        State.rpcQueue.push(new RpcMurderPlayer(selectedPlayer.get_PlayerControl(), selectedPlayer.get_PlayerControl()));
                    }
                    else if (IsInLobby()) {
                        State.lobbyRpcQueue.push(new RpcMurderPlayer(selectedPlayer.get_PlayerControl(), selectedPlayer.get_PlayerControl()));
                    }
                    State.suicideDelay = GetFps() / 12;
                    State.suicideCount--;
                }
                else {
                    State.suicideLoop = false;
                    State.suicideCount = 0;
                }
            }
            else State.suicideDelay--;
        }

        if (IsHost() && !State.DisabledTaskTypes.empty() && GameOptions().HasOptions()) {
            // we want to preserve the task counts set by the host,
            // so we get rid of one excess common task to assign that task instead

            RemoveExcessDisabledTasks(GetMapCommonTasks());
            RemoveExcessDisabledTasks(GetMapShortTasks());
            RemoveExcessDisabledTasks(GetMapLongTasks());
        }

        if (State.noDisguisesUpdateFlag) {
            State.noDisguisesUpdateFlag = false;

            if (IsInGame() || IsInLobby()) {
                for (auto pc : GetAllPlayerControl()) {
                    UpdateDisguiseOutfit(pc);
                }
            }
        }

        if (State.versionShowerTMP != nullptr &&
            (State.CurrentScene == "MainMenu" || State.CurrentScene == "MatchMaking")) {
            auto ambienceGO = GameObject_Find(
                convert_to_string(State.CurrentScene == "MainMenu" ? "Ambience" : "starfield"), NULL);
            auto ambience = GameObject_get_transform(ambienceGO, NULL);
            Transform_set_localScale(ambience,
                State.PanicMode || !State.ShowMoreStars ? Vector3(1.f, 1.f, 1.f) : Vector3(0.5f, 0.5f, 1.f),
                NULL);

            int watermarkSize = 100;
            if (!State.PanicMode && !State.HideWatermark) {
                if (State.CurrentScene == "FindAGame") watermarkSize = 60;
                else if (State.CurrentScene == "MainMenu") watermarkSize = 75;
            }
            std::string spoofVersionText = "";
            if (State.SpoofAUVersion && !State.HideWatermark) {
                switch (State.FakeAUVersion) {
                case 0: // AU v16.0.0 / v16.0.2
                    spoofVersionText = " <#fb0>[Spoofing v16.0.2]</color>";
                    break;
                case 1: // AU v16.0.5 / v16.1.0
                    spoofVersionText = " <#fb0>[Spoofing v16.1.0]</color>";
                    break;
                }
            }
            // std::string watermarkOffset = State.CurrentScene == "MMOnline" ? "<#0000>00000</color>" : "";
            /*std::string sickoText = "<#ff006c>SickoMenu</color>";
            std::string goatText = "<#ef0143>g0aty</color>";
            std::string sickoVersionText = "<#fb0>" + State.SickoVersion + "</color>";
            if (State.SickoVersion.find("pr") != std::string::npos || State.SickoVersion.find("rc") != std::string::npos) {
                sickoVersionText = "<#a700ff>" + State.SickoVersion + "</color>";
            }*/
            std::string sickoText = "";
            std::string versionText = "";
            std::string goatText = "";
            if (!State.HideWatermark) {
                static uint8_t gradientOffset = 0;
                static int gradientDelay = 0;
                sickoText = GetGradientUsername("SickoMenu", ImVec4(1.f, 0.f, 0.424f, 1.f),
                    State.CurrentScene == "MainMenu" && !State.CleanMainMenu ? ImVec4(0.751f, 0.037f, 0.34f, 1.f) :
                    ImVec4(0.502f, 0.075f, 0.256f, 1.f),
                    gradientOffset);

                if (State.SickoVersion.find("pr") != std::string::npos || State.SickoVersion.find("rc") != std::string::npos) {
                    versionText = GetGradientUsername(State.SickoVersion, ImVec4(0.656f, 0.f, 1.f, 1.f),
                        State.CurrentScene == "MainMenu" && !State.CleanMainMenu ? ImVec4(0.495f, 0.f, 0.812f, 1.f) :
                        ImVec4(0.334f, 0.f, 0.624f, 1.f),
                        gradientOffset);
                }
                else {
                    // versionText = "<#fb0>" + State.SickoVersion + "</color>";
                    versionText = GetGradientUsername(State.SickoVersion, ImVec4(1.f, 0.733f, 0.f, 1.f), ImVec4(0.733f, 0.533f, 0.f, 1.f), gradientOffset);
                }

                goatText = GetGradientUsername("g0aty", ImVec4(0.937f, 0.004f, 0.263f, 1.f),
                    State.CurrentScene == "MainMenu" && !State.CleanMainMenu ? ImVec4(0.733f, 0.006f, 0.21f, 1.f) :
                    ImVec4(0.529f, 0.008f, 0.157f, 1.f),
                    gradientOffset);

                if (gradientDelay <= 0) {
                    gradientOffset++;
                    gradientDelay = (int)(0.1 * GetFps());
                }
                else gradientDelay--;
            }
            std::string watermarkText = /*State.AprilFoolsMode ? std::format(" • {} <#fb0>{}</color> <#ca08ff>[{} Mode]</color> by {}", sickoText,
                State.SickoVersion, State.DiddyPartyMode ? "Diddy Party" : (IsChatCensored() || IsStreamerMode() ? "F***son" : "Fuckson"), goatText) :*/
                std::format(" \u2022 <b>{} {}</b> by <b>{}</b>", sickoText, versionText, goatText);
            std::string vsText = std::format("<size={}%>{}{}{}{}</color></size>",
                watermarkSize, !State.PanicMode && State.DarkMode ? "<#666>" : "<#fff>", State.versionShowerDefaultText, spoofVersionText,
                State.PanicMode || State.HideWatermark ? "" : watermarkText);
            TMP_Text_set_text(State.versionShowerTMP, convert_to_string(vsText), nullptr);
        }
    }
    catch (Exception* ex) {
        onGameEnd();
        InnerNetClient_DisconnectInternal(__this, DisconnectReasons__Enum::Error, convert_to_string("InnerNetClient_Update exception"), NULL);
        InnerNetClient_EnqueueDisconnect(__this, DisconnectReasons__Enum::Error, convert_to_string("InnerNetClient_Update exception"), NULL);
        LOG_DEBUG("InnerNetClient_Update Exception " + convert_from_string(ex->fields._message));
    }
    catch (...) {
        LOG_ERROR("Exception occurred in InnerNetClient_Update (InnerNetClient)");
    }
    Application_set_targetFrameRate(FarmTargetFps(), NULL);
    InnerNetClient_Update(__this, method);

    if (!State.PanicMode) {
        static int SpamPlatformDelay = 10;
        if (SpamPlatformDelay <= 0) {
            if (State.SpamMovingPlatform) {
                State.rpcQueue.push(new RpcUsePlatform());
                SpamPlatformDelay = 10;
            }
        }
        else {
            SpamPlatformDelay--;
        }


        static int AutoRepairSabotageDelay = 100;
        if (AutoRepairSabotageDelay <= 0) {
            if (State.AutoRepairSabotage) {
                RepairSabotage(*Game::pLocalPlayer);
                AutoRepairSabotageDelay = 100;
            }
        }
        else {
            AutoRepairSabotageDelay--;
        }
    }

    if (State.FollowerCam != nullptr && State.shadowCollab != nullptr) {
        auto hud = Game::HudManager.GetInstance();
        auto chatState = hud->fields.Chat->fields.state;
        bool chatOpen = chatState == ChatControllerState__Enum::Open || chatState == ChatControllerState__Enum::Opening || chatState == ChatControllerState__Enum::Closing;

        auto fullScreen = hud->fields.FullScreen;
        Color fullScreenCol = fullScreen != NULL ? SpriteRenderer_get_color(fullScreen, NULL) : Color(1.f, 1.f, 1.f, 0.f);
        bool isFullScreenActive = fullScreen != NULL &&
            ((fullScreenCol.r == 0.f && fullScreenCol.g == 0.f && fullScreenCol.b == 0.f) || fullScreenCol.a <= 0.05f) &&
            GameObject_GetActive(Component_get_gameObject((Component_1*)fullScreen, NULL), NULL);

        auto gameMenu = hud->fields.GameMenu;
        bool isGameMenuActive = gameMenu != NULL &&
            GameObject_GetActive(Component_get_gameObject((Component_1*)gameMenu, NULL), NULL);

        bool isKillOverlayActive = hud->fields.KillOverlay != NULL &&
            KillOverlay_get_IsOpen((KillOverlay*)hud->fields.KillOverlay, NULL);

        float oldCamHeight = Camera_get_orthographicSize(State.FollowerCam, NULL);
        // State.EnableZoom_ResolutionSetFlag = false;

        auto mig = MatchInfoGuide_get_Instance(NULL);
        bool migOpen = mig != NULL && MatchInfoGuide_get_IsActive(mig, NULL);

        bool shouldEnableZoom = (!State.InMeeting && !State.InExileUI &&
            !chatOpen && !migOpen && !isFullScreenActive && !isGameMenuActive && !isKillOverlayActive &&
            (State.GameLoaded || (IsInLobby() && State.LobbyTimer <= 600.f - (Time_get_deltaTime(NULL) * 20))) && !State.PanicMode);
        // from my testing, deltaTime * 20 doesn't cause UI bugs in the lobby
        float camHeight = shouldEnableZoom && State.EnableZoom ?
            (State.CameraHeight * 3) : 3.f;

        float del = camHeight - oldCamHeight;
        float step = std::abs(del) * Time_get_deltaTime(NULL) * 12;

        float newCamHeight = 0.f;
        float precision = 1e-6f;

        if (!State.EnableZoom_SmoothZoom || !shouldEnableZoom) newCamHeight = camHeight;
        else if (del < 0.f) newCamHeight = (std::max)(camHeight, oldCamHeight - step);
        else if (del > 0.f) newCamHeight = (std::min)(camHeight, oldCamHeight + step);

        if (std::abs(del) > precision) { // minimize floating point errors
            State.HasRefreshedUI = false;
            Camera_set_orthographicSize(State.FollowerCam, newCamHeight, NULL);
            // State.EnableZoom_PreResolutionSetCamHeight = newCamHeight;
            float aspect = Camera_get_aspect(State.FollowerCam, NULL);
            Camera_set_orthographicSize(State.shadowCollab->fields.ShadowCamera, newCamHeight, NULL);
            Camera_set_orthographicSize(hud->fields.UICamera, newCamHeight, NULL);
            auto shadowQuadTransform = Component_get_transform((Component_1*)State.shadowCollab->fields.ShadowQuad, NULL);
            Transform_set_localScale(shadowQuadTransform, { newCamHeight * aspect * 2.f, newCamHeight * 2.f, 0.f }, NULL);
            // rescale most UI elements accordingly (done in KeyboardJoystick.cpp)
        }
        else if (!State.HasRefreshedUI) {
            State.HasRefreshedUI = true;
        }

        /*if (State.EnableZoom && !State.InMeeting && !chatOpen && (State.GameLoaded || IsInLobby()) && !State.PanicMode) //chat button disappears after meeting
            Camera_set_orthographicSize(State.FollowerCam, State.CameraHeight * 3, NULL);
        else
            Camera_set_orthographicSize(State.FollowerCam, 3.0f, NULL);*/

        Transform* cameraTransform = Component_get_transform((Component_1*)State.FollowerCam, NULL);
        Vector3 cameraVector3 = Transform_get_position(cameraTransform, NULL);
        if (State.EnableZoom && !State.InMeeting && State.CameraHeight > 3.0f)
            Transform_set_position(cameraTransform, { cameraVector3.x, cameraVector3.y, 100 }, NULL);
    }

    if (!State.PanicMode && (IsInGame() || IsInLobby())) {
        if (State.FreeCam) {
            auto mainCamera = Camera_get_main(NULL);

            Transform* cameraTransform = Component_get_transform((Component_1*)mainCamera, NULL);
            Vector3 cameraVector3 = Transform_get_position(cameraTransform, NULL);

            if (State.camPos.x == NULL) {
                State.camPos = cameraVector3;
            }
            if (State.prevCamPos.x == NULL) {
                State.prevCamPos = cameraVector3;
            }

            auto kbjPlayer = (Player*)KeyboardJoystick__TypeInfo->static_fields->player;
            // BYTE arr[256];
            if (/*GetKeyboardState(arr) && */kbjPlayer != NULL && !State.ChatFocused)
            {
                // adhere to the game's keybinds, which can be changed in game

                float xOffset = 0, yOffset = 0;
                if (Player_GetButton(kbjPlayer, 44, NULL) /*(arr[0x57] & 0x80) != 0*/) {
                    yOffset = 1;
                }
                if (Player_GetButton(kbjPlayer, 39, NULL) /*(arr[0x41] & 0x80) != 0*/) {
                    xOffset = -1;
                }
                if (Player_GetButton(kbjPlayer, 42, NULL) /*(arr[0x53] & 0x80) != 0*/) {
                    yOffset = -1;
                }
                if (Player_GetButton(kbjPlayer, 40, NULL) /*(arr[0x44] & 0x80) != 0*/)
                {
                    xOffset = 1;
                }
                float magnitude = (xOffset == 0 && yOffset == 0) ? 1 : sqrt(xOffset * xOffset + yOffset * yOffset);

                float del = Time_get_deltaTime(NULL); // in seconds
                //check for zero and prevent you from moving ~1.414 times faster diagonally
                State.camPos.x += float(del * State.FreeCamSpeed * 3.f * xOffset / magnitude);
                State.camPos.y += float(del * State.FreeCamSpeed * 3.f * yOffset / magnitude);
                // 3 is multiplied because that is 1x speed as the ghost
            }

            Transform_set_position(cameraTransform, { State.camPos.x, State.camPos.y }, NULL);
        }

        auto local = *Game::pLocalPlayer;

        static float petRpcDelay = 0.f;
        if (State.ControlPet && *Game::pLocalPlayer != nullptr && (IsInGame() || IsInLobby())) {
            // reference: https://github.com/MrDiamond64/Hydra/blob/main/src/routines/PetPlayer.cs

            if (State.petPos.x == NULL) {
                State.petPos = GetTrueAdjustedPosition(*Game::pLocalPlayer);
            }

            auto kbjPlayer = (Player*)KeyboardJoystick__TypeInfo->static_fields->player;
            // BYTE arr[256];
            if (/*GetKeyboardState(arr) && */kbjPlayer != NULL && !State.ChatFocused)
            {
                float xOffset = 0, yOffset = 0;
                if (Player_GetButton(kbjPlayer, 44, NULL) /*(arr[0x57] & 0x80) != 0*/) {
                    yOffset = 1;
                }
                if (Player_GetButton(kbjPlayer, 39, NULL) /*(arr[0x41] & 0x80) != 0*/) {
                    xOffset = -1;
                }
                if (Player_GetButton(kbjPlayer, 42, NULL) /*(arr[0x53] & 0x80) != 0*/) {
                    yOffset = -1;
                }
                if (Player_GetButton(kbjPlayer, 40, NULL) /*(arr[0x44] & 0x80) != 0*/)
                {
                    xOffset = 1;
                }
                float magnitude = (xOffset == 0 && yOffset == 0) ? 1 : sqrt(xOffset * xOffset + yOffset * yOffset);

                float del = Time_get_deltaTime(NULL); // in seconds
                //check for zero and prevent you from moving ~1.414 times faster diagonally

                if (!State.FreeCam) {
                    State.petPos.x += float(del * 5.f * xOffset / magnitude);
                    State.petPos.y += float(del * 5.f * yOffset / magnitude);
                }
            }

            auto mainCamera = Camera_get_main(NULL);
            Transform* cameraTransform = Component_get_transform((Component_1*)mainCamera, NULL);
            Vector3 cameraVector3 = Transform_get_position(cameraTransform, NULL);

            if (!State.FreeCam) {
                Transform_set_position(cameraTransform, { State.petPos.x, State.petPos.y }, NULL);
            }

            if (State.prevCamPos.x == NULL) {
                State.prevCamPos = cameraVector3;
            }

            if (petRpcDelay <= 0.f && local->fields.MyPhysics != NULL) {
                auto currentPet = local->fields.cosmetics->fields.currentPet;
                PetBehaviour_SetGettingPet(currentPet, true, State.petPos, NULL);

                // auto pettingHand = CosmeticsLayer_get_PettingHand(local->fields.cosmetics, NULL);
                // PlayerPettingHand_StartPet(pettingHand, currentPet, NULL);
                // else PlayerPettingHand_StopPetting(pettingHand, NULL);

                auto inc = (InnerNetClient*)(*Game::pAmongUsClient);
                Vector2 localPos = { 10000.f * std::cos(Time_get_time(NULL)), 10000.f * std::sin(Time_get_time(NULL)) };

                auto writer = InnerNetClient_StartRpcImmediately(inc,
                    local->fields.MyPhysics->fields._.NetId, (uint8_t)RpcCalls__Enum::Pet,
                    SendOption__Enum::Reliable, -1, NULL);
                NetHelpers_WriteVector2(localPos, writer, NULL);
                NetHelpers_WriteVector2(State.petPos, writer, NULL);
                InnerNetClient_FinishRpcImmediately(inc, writer, NULL);

                petRpcDelay = (1.f / 30.f);
            }
            else petRpcDelay -= Time_get_deltaTime(NULL);
        }
        else petRpcDelay = 0.f;

        auto localData = GetPlayerData(local);
        static float fireworkRpcDelay = 0.f;

        if (IsHost() && State.Firework && local != nullptr && localData != nullptr &&
            (!local->fields.roleAssigned || localData->fields.RoleType == RoleTypes__Enum::Phantom)) {
            if (fireworkRpcDelay <= 0.f) {
                RoleTypes__Enum prevRole = localData->fields.RoleType;

                auto writer = BeginPackedMessage();

                if (!local->fields.roleAssigned && prevRole != RoleTypes__Enum::Phantom) {
                    // set our role temporarily to phantom to show the animation for everyone
                    RoleManager_SetRole(Game::RoleManager.GetInstance(), local, RoleTypes__Enum::Phantom, NULL);
                    BeginSubMessage(writer, local->fields._.NetId);
                    MessageWriter_WriteByte(writer, (uint8_t)RpcCalls__Enum::SetRole, NULL);
                    MessageWriter_WriteUShort(writer, (uint16_t)RoleTypes__Enum::Phantom, NULL);
                    MessageWriter_WriteBoolean(writer, true, NULL); // the role should be able to be overridden
                    EndSubMessage(writer);
                }

                for (size_t i = 0; i < 2; ++i) {
                    bool isAppearing = (bool)i;

                    dPlayerControl_SetRoleInvisibility(local, !isAppearing, true, true, NULL);

                    BeginSubMessage(writer, local->fields._.NetId);
                    MessageWriter_WriteByte(writer, (uint8_t)(isAppearing ? RpcCalls__Enum::StartAppear : RpcCalls__Enum::StartVanish), NULL);
                    if (isAppearing) MessageWriter_WriteBoolean(writer, true, NULL);
                    EndSubMessage(writer);
                }

                if (!local->fields.roleAssigned && prevRole != RoleTypes__Enum::Phantom) {
                    // reset our role
                    RoleManager_SetRole(Game::RoleManager.GetInstance(), local, prevRole, NULL);
                    BeginSubMessage(writer, local->fields._.NetId);
                    MessageWriter_WriteByte(writer, (uint8_t)RpcCalls__Enum::SetRole, NULL);
                    MessageWriter_WriteUShort(writer, (uint16_t)prevRole, NULL);
                    MessageWriter_WriteBoolean(writer, true, NULL); // the role should be able to be overridden
                    EndSubMessage(writer);
                }

                EndPackedMessage(writer);

                fireworkRpcDelay = 0.1f;
            }
            else fireworkRpcDelay -= Time_get_deltaTime(NULL);
        }
        else fireworkRpcDelay = 0.f;
    }

    if (State.DisableControlPetHand && (IsInGame() || IsInLobby())) {
        auto inc = (InnerNetClient*)(*Game::pAmongUsClient);
        auto local = *Game::pLocalPlayer;

        if (local != NULL) {
            auto writer = InnerNetClient_StartRpcImmediately(inc,
                local->fields.MyPhysics->fields._.NetId, (uint8_t)RpcCalls__Enum::Pet,
                SendOption__Enum::Reliable, -1, NULL);
            NetHelpers_WriteVector2(PlayerControl_GetTruePosition(local, NULL), writer, NULL);
            NetHelpers_WriteVector2(State.petPos, writer, NULL);
            InnerNetClient_FinishRpcImmediately(inc, writer, NULL);
            // move hand back to local player to not leave a lingering pet for others

            auto writer2 = InnerNetClient_StartRpcImmediately(inc,
                local->fields.MyPhysics->fields._.NetId, (uint8_t)RpcCalls__Enum::CancelPet,
                SendOption__Enum::Reliable, -1, NULL);
            InnerNetClient_FinishRpcImmediately(inc, writer2, NULL);

            PlayerPhysics_CancelPet(local->fields.MyPhysics, NULL);
        }

        State.petPos = { NULL, NULL };
        State.DisableControlPetHand = false;
    }

    if (State.OverflowTimer > 0.f) {
        State.OverflowTimer -= Time_get_deltaTime(NULL);
        if (State.OverflowTimer < 0.f) State.OverflowTimer = 0.f;
    }
}

void dAmongUsClient_OnGameJoined(AmongUsClient* __this, String* gameIdString, MethodInfo* method) {
    const float diagT0 = Time_get_realtimeSinceStartup(NULL);
    if (s_fastStage != 3) {
        // Not a fast rejoin: a new lobby, or the rejoin after the real kill round. The scene is loaded for real and the game announces it
        // itself, so the null-grant streak starts over - and so does every per-lobby fast-path switch: a failed cycle or a null-grant fallback
        // in one lobby must not leave the next lobby on the slow path (only a Hacking kick keeps the skip off for the whole session).
        s_fastPrevSkipped = false;
        s_fastNullGrants = 0;
        if (State.AutoLevelFarmActive && (s_fastDisabled || s_fastFails != 0 || (s_fastSkipDisabled && s_fastSkipOffByNull))) {
            LOG_DEBUG(std::format("[FASTSTATE] new lobby: fast drain back on (was: fastDisabled {}, fails {}, skip off by null grants {})",
                (int)s_fastDisabled, s_fastFails, (int)(s_fastSkipDisabled && s_fastSkipOffByNull)));
            s_fastDisabled = false;
            s_fastFails = 0;
            if (s_fastSkipOffByNull) { s_fastSkipDisabled = false; s_fastSkipOffByNull = false; }
        }
    }
    if (State.ShowHookLogs) Log.HookDebug("Hook dAmongUsClient_OnGameJoined executed", false);
    try {
        State.AutoJoinLobby = false;
        if (!State.PanicMode) {
            Log.Debug("Joined lobby " + convert_from_string(gameIdString));
            StatsSnapshot("OnGameJoined " + convert_from_string(gameIdString));
            State.LastLobbyJoined = convert_from_string(gameIdString);

            std::string code = convert_from_string(InnerNet_GameCode_IntToGameName(
                __this->fields._.GameId, NULL));
            if (!code.empty() && code != "LWQQQQ" && code != "QQQQQQ") {
                std::string existingHost = "";
                bool found = false;
                for (auto it = State.LobbyHistory.begin(); it != State.LobbyHistory.end(); ++it) {
                    if (it->Code == code) {
                        existingHost = it->HostName;
                        State.LobbyHistory.erase(it);
                        found = true;
                        break;
                    }
                }

                auto cacheIt = State.LobbyHostCache.find(code);
                std::string hostName = (cacheIt != State.LobbyHostCache.end())
                    ? cacheIt->second
                    : existingHost;

                decltype(State.LobbyHistory)::value_type lobby;
                lobby.Code = code;
                lobby.HostName = hostName;
                State.LobbyHistory.push_front(lobby);
                while ((int)State.LobbyHistory.size() > State.LobbyHistoryMaxStored)
                    State.LobbyHistory.pop_back();
                const float diagSave0 = Time_get_realtimeSinceStartup(NULL);
                if (!(State.AutoLevelFarmActive && s_fastStage == 3)) State.Save();   // a fast rejoin every ~0.2s: the history is saved on the next normal join
                s_diagSaveMs = (Time_get_realtimeSinceStartup(NULL) - diagSave0) * 1000.f;
            }
            State.LobbyHostCache.clear();
            State.assignedRolesPlayer.fill(nullptr);
            State.assignedRoles.fill(RoleType::Random);

            if (State.AutoVotekickActive && State.AutoVotekickWaitingForRejoin) {
                State.AutoVotekickWaitingForRejoin = false;
                State.AutoVotekickPendingScan = true;
            }

            /*if (!State.PanicMode) {
                State.PanicMode = true;
                State.TempPanicMode = true;
            }*/
        }
    }
    catch (...) {
        LOG_ERROR("Exception occurred in AmongUsClient_OnGameJoined (InnerNetClient)");
    }
    AmongUsClient_OnGameJoined(__this, gameIdString, method);
    s_diagJoinedAt = diagT0;
    s_diagJoinedHookMs = (Time_get_realtimeSinceStartup(NULL) - diagT0) * 1000.f;
}

void dAmongUsClient_OnPlayerLeft(AmongUsClient* __this, ClientData* data, DisconnectReasons__Enum reason, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dAmongUsClient_OnPlayerLeft executed", false);
    try {
        State.BlinkPlayersTab = true;
        if (data) {
            std::string fc = data->fields.FriendCode ? convert_from_string(data->fields.FriendCode) : "";
            std::string name = data->fields.PlayerName ? convert_from_string(data->fields.PlayerName) : "";
            if ((!fc.empty() && fc == State.AutoVotekickTargetFC) || (!name.empty() && name == State.AutoVotekickTargetFC)) {
                State.AutoVotekickActive = false;
                State.AutoVotekickPendingScan = false;
                State.AutoVotekickWaitingForRejoin = false;
            }
        }

        if (data->fields.Character) { // Don't use Object_1_IsNotNull().
            auto playerInfo = GetPlayerData(data->fields.Character);

            const std::string playerName = convert_from_string(data->fields.PlayerName);
            const std::string stringReason = GetDisconnectReasonString(reason);

            Log.Debug(playerName + " left by reason: " + stringReason);

            uint8_t playerId = data->fields.Character->fields.PlayerId;

            Shields::OnPlayerLeft(playerId);   // Shields: the leaver counts as gone at once, a Give Kill Immunity slot of theirs is freed

            if (State.judgedPlayerId == playerId)
                State.judgedPlayerId = -1;

            if (State.playerToAttach.get_PlayerId() == playerId)
                State.playerToAttach = {};

            if (State.modUsers.find(playerId) != State.modUsers.end())
                State.modUsers.erase(playerId);

            if (State.spamVentTpPlayers.find(playerId) != State.spamVentTpPlayers.end())
                State.spamVentTpPlayers.erase(playerId);

            if (State.sickoRpcSentPlayerIds.find(playerId) != State.sickoRpcSentPlayerIds.end())
                State.sickoRpcSentPlayerIds.erase(playerId);

            auto it = std::find(State.spamRandomVentTpPlayers.begin(), State.spamRandomVentTpPlayers.end(), playerId);
            if (it != State.spamRandomVentTpPlayers.end())
                State.spamRandomVentTpPlayers.erase(it);

            auto it2 = std::find(State.spamZiplinePlayers.begin(), State.spamZiplinePlayers.end(), playerId);
            if (it2 != State.spamZiplinePlayers.end())
                State.spamZiplinePlayers.erase(it2);

            auto colorCycleIt = std::find(State.ColorCycledPlayers.begin(), State.ColorCycledPlayers.end(), playerId);
            if (colorCycleIt != State.ColorCycledPlayers.end()) {
                State.ColorCycledPlayers.erase(colorCycleIt);
            }

            auto voteIt = std::find(State.VoteImmunePlayers.begin(), State.VoteImmunePlayers.end(), playerId);
            if (voteIt != State.VoteImmunePlayers.end()) {
                State.VoteImmunePlayers.erase(voteIt);

                if (State.VoteRedirectTargets.find(playerId) != State.VoteRedirectTargets.end())
                    State.VoteRedirectTargets.erase(playerId);
            }

            auto killIt = std::find(State.KillImmunePlayers.begin(), State.KillImmunePlayers.end(), playerId);
            if (killIt != State.KillImmunePlayers.end()) {
                State.KillImmunePlayers.erase(killIt);
            }

            auto cpiIt = std::find(State.checkedPlayerIds.begin(), State.checkedPlayerIds.end(), playerId);
            if (cpiIt != State.checkedPlayerIds.end()) {
                State.checkedPlayerIds.erase(cpiIt);
            }

            if (auto evtPlayer = GetEventPlayer(playerInfo); evtPlayer) {
                synchronized(Replay::replayEventMutex) {
                    auto source = evtPlayer.value();
                    State.liveReplayEvents.emplace_back(std::make_unique<DisconnectEvent>(source));
                    State.liveConsoleEvents.emplace_back(std::make_unique<DisconnectEvent>(source));

                    if (State.ShowConsoleEventsAsToasts &&
                        ConsoleGui::IsEventFiltered(EVENT_TYPES::EVENT_DISCONNECT) &&
                        ConsoleGui::IsPlayerFiltered(playerInfo->fields.PlayerId)) {
                        std::string toastContent = std::format("{} ({}) left the game!",
                            source.playerName, GetColorName(source.colorId));
                        Toasts::AddToast("Player Disconnected", toastContent, ImVec4(1.f, 1.f, 1.f, 1.f));
                    }
                }
            }

            if (!State.PanicMode && State.ExtendedNotifications) {
                const bool smacPunished = State.SMAC_PunishedPlayers.find(playerId) != State.SMAC_PunishedPlayers.end();

                if (smacPunished) {
                    State.SMAC_PunishedPlayers.erase(playerId);
                }

                if (!smacPunished) {
                    if (auto* notifier = (NotificationPopper*)Game::HudManager.GetInstance()->fields.Notifier) {
                        std::string notifyText = "Left: " + convert_from_string(data->fields.PlayerName) + " | Reason: " + stringReason;
                        NotificationPopper_AddDisconnectMessage(notifier, convert_to_string(notifyText), nullptr);
                        State.IgnoreOriginalInit_NotificationPopper = true;
                    }
                }
            }
        }
        else {
            //Found this happens on game ending occasionally
            //Log.Info(std::format("Client {} has left the game.", data->fields.Id));
        }
    }
    catch (...) {
        LOG_ERROR("Exception occurred in AmongUsClient_OnPlayerLeft (InnerNetClient)");
    }
    AmongUsClient_OnPlayerLeft(__this, data, reason, method);
    State.MIG_ThemeChanged = true;
}

void dAmongUsClient_OnPlayerJoined(AmongUsClient* __this, ClientData* data, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dAmongUsClient_OnPlayerJoined executed", false);
    State.BlinkPlayersTab = true;

    if (!data) {
        AmongUsClient_OnPlayerJoined(__this, data, method);
        return;
    }

    if (!State.PanicMode && State.ExtendedNotifications) {
        std::string name = data->fields.PlayerName != nullptr ? convert_from_string(data->fields.PlayerName) : "<N/A>";
        std::string friendCode = data->fields.FriendCode != nullptr ? convert_from_string(data->fields.FriendCode) : "<N/A>";

        if (friendCode.empty()) friendCode = "N/A";

        if (auto* notifier = (NotificationPopper*)Game::HudManager.GetInstance()->fields.Notifier) {
            AudioClip* soundBackup = notifier->fields.playerDisconnectSound;
            Color colorBackup = notifier->fields.disconnectColor;

            notifier->fields.disconnectColor = Color(0.278f, 1.0f, 0.278f, 1.0f);
            notifier->fields.playerDisconnectSound = nullptr;

            std::string notifyText = std::format("Joined: <noparse>{}</noparse> | <noparse>{}</noparse>", name, friendCode);
            NotificationPopper_AddDisconnectMessage(notifier, convert_to_string(notifyText), nullptr);

            notifier->fields.playerDisconnectSound = soundBackup;
            notifier->fields.disconnectColor = colorBackup;
        }
    }

    AmongUsClient_OnPlayerJoined(__this, data, method);
}

void dLobbyNotificationMessage_SetUp(LobbyNotificationMessage* __this, String* item, Sprite* icon, Color textColor, void* onDestroy, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dLobbyNotificationMessage_SetUp executed", false);
    LobbyNotificationMessage_SetUp(__this, item, icon, textColor, onDestroy, method);

    if (textColor.r == 0.278f && textColor.g == 1.0f && textColor.b == 0.278f && textColor.a == 1.0f) {
        // check for the color being green to flip the sprite when needed
        SpriteRenderer_set_flipX(__this->fields.Icon, true, NULL);
    }
}

bool bogusTransformSnap(PlayerSelection& _player, Vector2 newPosition)
{
    const auto& player = _player.validate();
    if (!player.has_value())
        Log.Debug("bogusTransformSnap received invalid player!");
    if (!player.has_value()) return false; //Error getting playercontroller
    //if (player.is_LocalPlayer()) return false;
    if (player.get_PlayerControl()->fields.inVent) return false; //Vent buttons are warps
    if (GameObject_get_layer(app::Component_get_gameObject((Component_1*)player.get_PlayerControl(), NULL), NULL) == LayerMask_NameToLayer(convert_to_string("Ghost"), NULL))
        return false; //For some reason the playercontroller is not marked dead at this point, so we check what layer the player is on
    auto currentPosition = PlayerControl_GetTruePosition(player.get_PlayerControl(), NULL);
    auto distanceToTarget = (int32_t)Vector2_Distance(currentPosition, newPosition, NULL); //rounding off as the smallest kill distance is zero
    std::vector<float> killDistances = { 1.0f, 1.8f, 2.5f }; //proper kill distance check
    auto killDistance = killDistances[std::clamp(GameOptions().GetInt(app::Int32OptionNames__Enum::KillDistance), 0, 2)];
    auto initialSpawnLocation = GetSpawnLocation(player.get_PlayerControl()->fields.PlayerId, (int)il2cpp::List((*Game::pGameData)->fields.AllPlayers).size(), true);
    auto meetingSpawnLocation = GetSpawnLocation(player.get_PlayerControl()->fields.PlayerId, (int)il2cpp::List((*Game::pGameData)->fields.AllPlayers).size(), false);
    if (Equals(initialSpawnLocation, newPosition)) return false;
    if (Equals(meetingSpawnLocation, newPosition)) return false;  //You are warped to your spawn at meetings and start of games
    //if (IsAirshipSpawnLocation(newPosition)) return false;
    if (PlayerIsImpostor(player.get_PlayerData()) && distanceToTarget <= killDistance)
        return false;
    std::ostringstream ss;

    ss << "From " << +currentPosition.x << "," << +currentPosition.y << " to " << +newPosition.x << "," << +newPosition.y << std::endl;
    ss << "Range to target " << +distanceToTarget << ", KillDistance: " << +killDistance << std::endl;
    ss << "Initial Spawn Location " << +initialSpawnLocation.x << "," << +initialSpawnLocation.y << std::endl;
    ss << "Meeting Spawn Location " << +meetingSpawnLocation.x << "," << +meetingSpawnLocation.y << std::endl;
    ss << "-------";
    Log.Debug(ss.str());
    return true; //We have ruled out all possible scenarios.  Off with his head!
}

void dCustomNetworkTransform_SnapTo(CustomNetworkTransform* __this, Vector2 position, uint16_t minSid, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dCustomNetworkTransform_SnapTo executed", false);
    /*try {//Leave this out until we fix it.
        if (!State.PanicMode) {
            if (!IsInGame()) {
                CustomNetworkTransform_SnapTo(__this, position, minSid, method);
                return;
            }

            for (auto p : GetAllPlayerControl()) {
                if (p->fields.NetTransform == __this) {
                    PlayerSelection pSel = PlayerSelection(p);
                    if (bogusTransformSnap(pSel, position))
                    {
                        synchronized(Replay::replayEventMutex) {
                            State.liveReplayEvents.emplace_back(std::make_unique<CheatDetectedEvent>(GetEventPlayer(GetPlayerData(p)).value(), CHEAT_ACTIONS::CHEAT_TELEPORT));
                        }
                    }
                    break;
                }
            }
        }
    }
    catch (...) {
        LOG_ERROR("Exception occurred in CustomNetworkTransform_SnapTo (InnerNetClient)");
    }*/
    CustomNetworkTransform_SnapTo(__this, position, minSid, method);
}

void dAmongUsClient_OnGameEnd(AmongUsClient* __this, EndGameResult* endGameResult, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dAmongUsClient_OnGameEnd executed", false);
    StatsSnapshot("OnGameEnd (before the game applies the grant)");
    FastDrainNoteGrant(LogXpGrant(endGameResult));
    Shields::OnXpGrant(s_lastGrantedXp);   // Shields: a round that paid the host nothing is not counted
    try {
        if (*Game::pLocalPlayer != NULL && GetPlayerData(*Game::pLocalPlayer)->fields.RoleType == RoleTypes__Enum::Shapeshifter)
            RoleManager_SetRole(Game::RoleManager.GetInstance(), *Game::pLocalPlayer, RoleTypes__Enum::Impostor, NULL);
        //fixes game crashing on ending with shapeshifter
        bool impostorWin = false;
        auto reason = endGameResult->fields.GameOverReason;
        switch (reason) {
        case GameOverReason__Enum::HideAndSeek_ImpostorsByKills:
        case GameOverReason__Enum::ImpostorsByKill:
        case GameOverReason__Enum::ImpostorsBySabotage:
        case GameOverReason__Enum::ImpostorsByVote:
        case GameOverReason__Enum::CrewmateDisconnect:
            impostorWin = true;
            break;
        }
        std::string winnersText = "Game Winners: ";
        int count = 0;
        for (auto p : GetAllPlayerData()) {
            if (IsHost() && !State.PanicMode && State.TournamentMode) {
                if (p == NULL) continue;
                auto friendCode = convert_from_string(p->fields.FriendCode);
                if (impostorWin) {
                    if (State.tournamentAliveImpostors == State.tournamentAssignedImpostors && PlayerIsImpostor(p)) {
                        State.tournamentPoints[friendCode] += 2; //AllImpsWin
                        LOG_DEBUG(std::format("Added 2 points to {} for all impostors win", ToString(p)).c_str());
                        State.tournamentWinPoints[friendCode] += 1;
                    }
                    else if (PlayerIsImpostor(p)) {
                        if (State.tournamentAliveImpostors.size() == 1 && !p->fields.IsDead) {
                            State.tournamentPoints[friendCode] += 2; //ImpWin
                            LOG_DEBUG(std::format("Added 2 points to {} for solo win", ToString(p)).c_str());
                            State.tournamentWinPoints[friendCode] += 2;
                        }
                        else {
                            State.tournamentPoints[friendCode] += 1; //ImpWin
                            LOG_DEBUG(std::format("Added 1 point to {} for impostor win", ToString(p)).c_str());
                            State.tournamentWinPoints[friendCode] += 1;
                        }
                    }
                }
                else {
                    if (PlayerIsImpostor(p)) {
                        State.tournamentPoints[friendCode] -= 1; //ImpLose
                        LOG_DEBUG(std::format("Deducted -1 point from {} for impostor loss", ToString(p)).c_str());
                    }
                    else {
                        State.tournamentPoints[friendCode] += 2; //CrewWin
                        LOG_DEBUG(std::format("Added 2 points to {} for crewmate win", ToString(p)).c_str());
                        State.tournamentWinPoints[friendCode] += 1;
                    }
                }
            }
            auto name = convert_from_string(GetPlayerOutfit(p)->fields.PlayerName);
            if ((impostorWin && PlayerIsImpostor(p)) || (!impostorWin && !PlayerIsImpostor(p))) {
                winnersText += name + ", ";
                count++;
            }
        }
        if (count == 0) LOG_DEBUG("No one was a winner in the game.");
        else LOG_DEBUG(winnersText.substr(0, (size_t)winnersText.size() - 2));

        onGameEnd();
    }
    catch (...) {
        LOG_ERROR("Exception occurred in AmongUsClient_OnGameEnd (InnerNetClient)");
    }
    if (s_fastStage != 0 && !State.AutoLevelFarmActive) FastDrainReset(); // farm switched off: show the normal end screen
    if (s_fastStage == 3) {
        // Fast drain: don't show the end screen. The farm tick rejoins the lobby with JoinGame().
        LOG_DEBUG("FastDrain: end screen skipped (AmongUsClient::OnGameEnd not run)");
        s_fastRejoin = true;
        return;
    }
    AmongUsClient_OnGameEnd(__this, endGameResult, method);
}

void dInnerNetClient_DisconnectInternal(InnerNetClient* __this, DisconnectReasons__Enum reason, String* stringReason, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dInnerNetClient_DisconnectInternal executed", false);
    try {
        State.LastDisconnectReason = reason;
        StatsSnapshot(std::format("disconnect hook reason={}", (int)reason));
        NoteFarmDisconnect(reason);
        Shields::OnDisconnected((int)reason);
        // IsInGame() || IsInLobby()
        if (__this->fields.GameState == InnerNetClient_GameStates__Enum::Started
            || __this->fields.GameState == InnerNetClient_GameStates__Enum::Joined
            || __this->fields.NetworkMode == NetworkModes__Enum::FreePlay) {
            onGameEnd();
            if (reason == DisconnectReasons__Enum::Banned || reason == DisconnectReasons__Enum::ConnectionLimit || reason == DisconnectReasons__Enum::GameNotFound || reason == DisconnectReasons__Enum::ServerError)
                State.AutoJoinLobby = false;
        }
    }
    catch (...) {
        LOG_ERROR("Exception occurred in InnerNetClient_DisconnectInternal (InnerNetClient)");
    }
    InnerNetClient_DisconnectInternal(__this, reason, stringReason, method);
}

void dInnerNetClient_EnqueueDisconnect(InnerNetClient* __this, DisconnectReasons__Enum reason, String* stringReason, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dInnerNetClient_EnqueueDisconnect executed", false);
    try {
        std::string reasonStr = convert_from_string(stringReason);
        if (reason == DisconnectReasons__Enum::Error &&
            (reasonStr == "Timeout while waiting for player ID assignment" || reasonStr == "Timeout while waiting for player data containers"))
            return;
        State.LastDisconnectReason = reason;
        StatsSnapshot(std::format("disconnect hook reason={}", (int)reason));
        NoteFarmDisconnect(reason);
        Shields::OnDisconnected((int)reason);
        State.FollowerCam = nullptr;
        onGameEnd(); //removed antiban cuz it glitches the game
    }
    catch (...) {
        LOG_ERROR("Exception occurred in InnerNetClient_EnqueueDisconnect (InnerNetClient)");
    }
    return InnerNetClient_EnqueueDisconnect(__this, reason, stringReason, method);
}

void dInnerNetClient_HandleMessage(InnerNetClient* __this, MessageReader* reader, SendOption__Enum sendOption, MethodInfo* method) {
    try {
        // Hazel tags: 2 Start 8 End 5 GameData 6 GameDataTo 12 WaitForHost; 5/6/12 are far too noisy to log.
        // A tag the stock game doesn't use (9, 20, >16) may be the glitched server talking.
        const uint8_t t = reader->fields.Tag;
        CalcNoteMessage(t);
        LogRawMessage(reader, t);
        if (t != 5 && t != 6 && t != 12)
            StatsSnapshot(std::format("server msg tag={} len={} opt={}{}", (int)t, (int)reader->fields.Length, (int)sendOption,
                (t == 9 || t > 16) ? "  <-- unusual tag" : ""));
    }
    catch (...) {}
    try {
        if (FastDrainOnMessage(__this, reader)) return; // consumed by the fast drain
    }
    catch (...) {
        LOG_ERROR("Exception occurred in InnerNetClient_HandleMessage (FastDrain)");
    }
    InnerNetClient_HandleMessage(__this, reader, sendOption, method);
}

// Revamped-style force end (Shift+L+Enter). Sends the EndGame message straight away: host only, no IsInGame()/IsInLobby() check,
// no GameManager, and not blocked by "Disable Game Ending". For the "lobby shown, no Start/End button" state.
void ForceEndGameRaw() {
    try {
        if (*Game::pAmongUsClient == nullptr || !IsHost()) { LOG_DEBUG("ForceEndGame: not the host - nothing sent"); return; }
        InnerNetClient* client = (InnerNetClient*)(*Game::pAmongUsClient);
        LOG_DEBUG(std::format("ForceEndGame: sending EndGame (game state {}, in lobby {}, in game {})",
            (int)(*Game::pAmongUsClient)->fields._.GameState, (int)IsInLobby(), (int)IsInGame()));
        MessageWriter* w = InnerNetClient_StartEndGame(client, NULL);
        MessageWriter_WriteByte(w, (uint8_t)GameOverReason__Enum::ImpostorDisconnect, NULL);
        MessageWriter_WriteBoolean(w, false, NULL); // showAd
        InnerNetClient_FinishEndGame(client, w, NULL);
    }
    catch (...) { LOG_ERROR("ForceEndGame: exception"); }
}

void dGameManager_RpcEndGame(GameManager* __this, GameOverReason__Enum endReason, bool showAd, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dGameManager_RpcEndGame executed", false);
    // While Shields runs it decides whether the game may end by itself: not in farm rounds or timed drain rounds (the menu's own end
    // command ends those), yes in a meeting drain round, so the vote that ejects the impostor ends the game the normal way.
    if (!State.PanicMode && IsHost() &&
        (Shields::IsActive()
            ? !Shields::AllowsGameEnd()
            : (State.GameMode != 0 || State.NoGameEnd))) {
        if (Shields::IsActive()) {
            // the game asks again every frame while its end condition holds: one line per reason every 10 seconds is enough
            static auto s_lastBlockedLog = std::chrono::steady_clock::time_point{};
            static int s_lastBlockedReason = -1;
            static int s_blockedSince = 0;
            s_blockedSince++;
            const auto nowTime = std::chrono::steady_clock::now();
            if ((int)endReason != s_lastBlockedReason || nowTime - s_lastBlockedLog >= std::chrono::seconds(10)) {
                LOG_DEBUG(std::format("Shields: the game tried to end by itself (reason {}) - blocked ({} time(s) since the last line)", (int)endReason, s_blockedSince));
                s_lastBlockedLog = nowTime;
                s_lastBlockedReason = (int)endReason;
                s_blockedSince = 0;
            }
        }
        return;
    }
    if (!State.PanicMode && IsHost() && Shields::IsActive()) LOG_DEBUG(std::format("Shields: the game ends by itself (reason {}) - allowed", (int)endReason));
    GameManager_RpcEndGame(__this, endReason, showAd, method);
}

void dKillOverlay_ShowKillAnimation_1(KillOverlay* __this, NetworkedPlayerInfo* killer, NetworkedPlayerInfo* victim, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dKillOverlay_ShowKillAnimation_1 executed", false);
    try {
        if (!State.PanicMode && State.DisableKillAnimation)
            return;
    }
    catch (...) {
        Log.Debug("Exception occurred in KillOverlay_ShowKillAnimation_1 (InnerNetClient)");
    }
    return KillOverlay_ShowKillAnimation_1(__this, killer, victim, method);
}

float dLogicOptions_GetKillDistance(LogicOptions* __this, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dLogicOptions_GetKillDistance executed", false);

    return LogicOptions_GetKillDistance(__this, method);
}

void dLadder_SetDestinationCooldown(Ladder* __this, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dLadder_SetDestinationCooldown executed", false);
    try {
        if (!State.PanicMode && State.NoLadderZiplineCooldown) {
            __this->fields._CoolDown_k__BackingField = 0.f;
            return;
        }
    }
    catch (...) {
        Log.Debug("Exception occurred in Ladder_SetDestinationCooldown (InnerNetClient)");
    }
    return Ladder_SetDestinationCooldown(__this, method);
}

void dVoteBanSystem_AddVote(VoteBanSystem* __this, int32_t srcClient, int32_t clientId, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dVoteBanSystem_AddVote executed", false);
    try {
        PlayerControl* sourcePlayer = *Game::pLocalPlayer;
        PlayerControl* affectedPlayer = *Game::pLocalPlayer;

        for (auto p : GetAllPlayerControl()) {
            if (p->fields._.OwnerId == srcClient) sourcePlayer = p;
            if (p->fields._.OwnerId == clientId) affectedPlayer = p;
        }
        if (sourcePlayer == NULL || affectedPlayer == NULL) return;

        std::string sourceplayerName = convert_from_string(NetworkedPlayerInfo_get_PlayerName(GetPlayerData(sourcePlayer), nullptr));
        std::string affectedplayerName = convert_from_string(NetworkedPlayerInfo_get_PlayerName(GetPlayerData(affectedPlayer), nullptr));

        if (clientId == (*Game::pLocalPlayer)->fields._.OwnerId) {
            State.VoteKicks++;
            if (State.ShowVoteKicks) {
                Toasts::AddToast("Votekick Alert", RemoveHtmlTags(sourceplayerName) + " attempted to votekick you!", ImVec4(1.f, 0.f, 0.f, 1.f));
            }
        }

        if (IsHost()) {
            if (affectedPlayer == *Game::pLocalPlayer && !State.PanicMode && State.AntiExploit_VotekicksAgainstSelfHost)
                return; // anti kick as host
            if (sourcePlayer == *Game::pLocalPlayer) {
                InnerNetClient_KickPlayer((InnerNetClient*)(*Game::pAmongUsClient), clientId, false, NULL);
                return;
            }
            if (State.DisableAllVotekicks) return;
        }

        if (State.AutoVotekickActive && !IsHost() && IsInLobby()
            && sourcePlayer == *Game::pLocalPlayer
            && !State.LastLobbyJoined.empty()) {
            // Always schedule the rejoin settle-check on success now, regardless
            // of RoundsLeft. RoundsLeft only controls whether a follow-up scan
            // for the SAME target happens after rejoining (Force Host); Votekick
            // Everyone uses RoundsLeft=0 to skip that follow-up scan, but it still
            // needs the rejoin/pacing gap so it doesn't spam the next target
            // before this kick has actually settled.
            State.VotekickRejoinLobbyCode = State.LastLobbyJoined;
            State.VotekickRejoinPending = true;
            // AddVote fires on vote CAST, not on the actual removal, so a
            // real host-check needs genuine wait time. But waiting on
            // EVERY kick is unnecessarily slow when there are clearly
            // more rounds to go. Pattern: kicks 1 and 2 rejoin near-
            // instantly, kick 3 gets a real ~1/3s check, then repeat.
                            // AutoVotekickRoundsLeft already tells us directly whether
                // more follow-up rounds are scheduled after this one (Force
                // Host sets it to 2 at the start, decrementing each round) -
                // no need for a separate counter. Only the FINAL round (0
                // left, i.e. this could plausibly be the kick that makes us
                // host) gets the real half-second check; earlier rounds just
                // need enough time for the vote itself to transmit.
            bool isFinalRound = (State.AutoVotekickRoundsLeft <= 0);
            State.VotekickRejoinDelay = isFinalRound ? 0.75f : 0.2f;
            State.AutoVotekickWaitingForRejoin = (State.AutoVotekickRoundsLeft > 0);
            if (State.AutoVotekickRoundsLeft <= 0) {
                State.AutoVotekickActive = false;
            }
        }
        LOG_DEBUG(sourceplayerName + " attempted to votekick " + affectedplayerName);
    }
    catch (...) {
        LOG_ERROR("Exception occurred in VoteBanSystem_AddVote (InnerNetClient)");
    }
    return VoteBanSystem_AddVote(__this, srcClient, clientId, method);
}

void dDisconnectPopup_DoShow(DisconnectPopup* __this, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dDisconnectPopup_DoShow executed", false);
    DisconnectPopup_DoShow(__this, method);
    bool shouldCopyCode = State.AutoCopyLobbyCode && State.LastLobbyJoined != "";
    if (!State.PanicMode || State.TempPanicMode) {
        switch (((InnerNetClient*)(*Game::pAmongUsClient))->fields.LastDisconnectReason) {
        case DisconnectReasons__Enum::Hacking: {
            TMP_Text_set_text((TMP_Text*)__this->fields._textArea,
                convert_to_string(std::format("You were banned for hacking.\n\n{}{}",
                    shouldCopyCode ? "Lobby Code has been copied to the clipboard." : "Please stop.",
                    State.SafeMode ? "" : "\n\nDisabling safe mode isn't recommended on official servers!")), NULL);
        }
                                             break;
                                             /*case DisconnectReasons__Enum::Kicked: {
                                                 TMP_Text_set_text((TMP_Text*)__this->fields._textArea,
                                                     convert_to_string(std::format("You were kicked from the lobby.\n\n{}",
                                                         shouldCopyCode ? "Lobby Code has been copied to the clipboard." : "You can rejoin the lobby if it hasn't started.")), NULL);
                                             }
                                             break;
                                             case DisconnectReasons__Enum::Banned: {
                                                 TMP_Text_set_text((TMP_Text*)__this->fields._textArea,
                                                     convert_to_string(std::format("You were banned from the lobby.\n\n{}",
                                                         shouldCopyCode ? "Lobby Code has been copied to the clipboard." : "You can rejoin the lobby by changing your IP address.")), NULL);
                                             }
                                             break;*/
        default: {
            std::string prevText = convert_from_string(TMP_Text_get_text((TMP_Text*)__this->fields._textArea, NULL));
            TMP_Text_set_text((TMP_Text*)__this->fields._textArea,
                convert_to_string(std::format("{}{}", prevText,
                    shouldCopyCode ? "\n\nLobby Code has been copied to the clipboard." : "")), NULL);
        }
               break;
        }
        if (shouldCopyCode) ClipboardHelper_PutClipboardString(convert_to_string(State.LastLobbyJoined), NULL);
    }
}

bool dGameManager_DidImpostorsWin(GameManager* __this, GameOverReason__Enum reason, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dGameManager_DidImpostorsWin executed", false);
    return GameManager_DidImpostorsWin(__this, reason, method);
}

void dInnerNetClient_SetEndpoint(InnerNetClient* __this, String* addr, uint16_t port, bool dtls, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dInnerNetClient_SetEndpoint executed", false);

    if (!State.PanicMode) {
        try {
            if (State.ServerOverrideActive && !State.ServerOverrideIp.empty()) {
                addr = convert_to_string(TrimServerText(State.ServerOverrideIp));   // Glitch Lobby Search / Create button: runtime only
                port = State.ServerOverridePort;
            }
            else if (State.UseCustomServer && !State.CustomServerIp.empty()) {
                addr = convert_to_string(TrimServerText(State.CustomServerIp));
                port = State.CustomServerPort;
            }

            if (State.ForceDTLS) {
                dtls = true;
            }
        }
        catch (...) {
            LOG_ERROR("Exception in dInnerNetClient_SetEndpoint");
        }
    }

    InnerNetClient_SetEndpoint(__this, addr, port, dtls, method);
}

// Ignores the original NotificationPopper initialization method
void dNotificationPopper_AddDisconnectMessage(NotificationPopper* __this, String* item, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dNotificationPopper_AddDisconnectMessage executed", false);

    if (State.IgnoreOriginalInit_NotificationPopper) {
        State.IgnoreOriginalInit_NotificationPopper = false;
        return;
    }

    NotificationPopper_AddDisconnectMessage(__this, item, method);
}

void dCustomNetworkTransform_HandleRpc(CustomNetworkTransform* __this, uint8_t callId, MessageReader* reader, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dCustomNetworkTransform_HandleRpc executed", false);

    if (!State.PanicMode && callId == (uint8_t)RpcCalls__Enum::SnapTo &&
        __this->fields.myPlayer == *Game::pLocalPlayer && State.AntiExploit_UnauthorizedTeleports) return;

    CustomNetworkTransform_HandleRpc(__this, callId, reader, method);
}

void* dAmongUsClient_CoStartGame(AmongUsClient* __this, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dAmongUsClient_CoStartGame executed", false);

    if (State.IsGivingDisconnectPenalty) {
        if (--State.DisconnectPenaltyCount <= 0) State.IsGivingDisconnectPenalty = false;
        return nullptr;
    }

    return AmongUsClient_CoStartGame(__this, method);
}

void dInnerNetClient_Spawn(InnerNetClient* __this, InnerNetObject* netObjParent, int32_t ownerId, SpawnFlags__Enum flags, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dInnerNetClient_Spawn executed", false);
    InnerNetClient_Spawn(__this, netObjParent, ownerId, flags, method);

    if ((InnerNetObject*)(*Game::pShipStatus) == netObjParent) {
        State.spawnedMapIds.insert((*Game::pShipStatus)->fields._.NetId);
    }
}

void* dInnerNetClient_HandleGameDataInner(InnerNetClient* __this, MessageReader* reader, int32_t msgNum, MethodInfo* method) {
    if (State.ShowHookLogs) Log.HookDebug("Hook dInnerNetClient_HandleGameDataInner executed", false);

    uint8_t DESPAWN_FLAG = 5;
    if (reader->fields.Tag != DESPAWN_FLAG || !IsHost() || State.PanicMode || !State.AntiExploit_UnauthorizedDespawnsHost)
        return InnerNetClient_HandleGameDataInner(__this, reader, msgNum, method);

    // other players shouldn't be despawning net objects when we're the host
    MessageReader_Recycle(reader, NULL);
    return nullptr; // don't execute the coroutine at all
}

bool dInnerNetObjectCollection_TryAddNetObject(InnerNetObjectCollection* __this, InnerNetObject* obj, MethodInfo* method) {
    bool ret = InnerNetObjectCollection_TryAddNetObject(__this, obj, method);

    if (obj != nullptr && (ShipStatus*)obj != nullptr) {
        for (auto p : GetAllPlayerControl()) {
            bool isKillImmune = (p == *Game::pLocalPlayer && State.KillImmunity) || State.KillImmunityForEveryone ||
                std::find(State.KillImmunePlayers.begin(), State.KillImmunePlayers.end(), p->fields.PlayerId) != State.KillImmunePlayers.end();

            if (!isKillImmune) continue;
            SendKillImmuneToggle(true, p);
        }
    }

    return ret;
}