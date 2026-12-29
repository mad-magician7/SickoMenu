#include "pch-il2cpp.h"
#include "shields.h"
#include "_hooks.h"
#include "utility.h"
#include "state.hpp"
#include "game.h"
#include "logger.h"
#include "_rpc.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <format>
#include <limits>
#include <mutex>
#include <random>
#include <string>
#include <vector>

extern void ForceEndGameRaw();   // InnerNetClient.cpp: the same end the Shift+L+Enter shortcut sends

// NOTE: this project does not define NOMINMAX, so std::min / std::max are always written as (std::min)(...) / (std::max)(...).

namespace Shields {
    namespace {

        // ---------------------------------------------------------------- tuning -----------------------------------
        constexpr float kLevelSettle = 1.5f;        // a player has to be back in the lobby this long before their level is read (the level RPC arrives after the spawn)
        constexpr int   kStaleRounds = 1;           // a level that shows the same as at the previous reading (so: twice the same) means the XP is drained
        constexpr int   kPatchLevel = 100;          // a farmed account that shows a level above this one is patched
        // Chat: up to kChatBurstMax messages kChatFastGap seconds apart, then kChatBurstPause seconds of silence, then the next burst
        // (the server kicks a player who sends too many messages in a row without a 3 second break: 5 at most, and the pause has to be longer than 3s). A pause of kChatBurstReset seconds also
        // starts a new burst.
        constexpr float kChatFastGap = 1.0f;
        constexpr int   kChatBurstMax = 5;
        constexpr float kChatBurstPause = 3.5f;   // more than the 3 seconds the server wants, so the next burst really starts after a break
        constexpr float kChatBurstReset = 3.5f;
        constexpr float kChatStuckGiveUp = 20.f;    // chat never became available for this long -> the queued messages are dropped
        constexpr float kCountdownGiveUp = 12.f;    // the 1s countdown never turned into a game
        constexpr float kSessionResetMin = 120.f;   // neither in a lobby nor in a game for this long -> forget the cycle
        // The end is sent ONCE per round. Only when the game is still running this long afterwards (the queue was dropped) it is sent a
        // second time, and never more often: a repeated end RPC on a game that is already ending looks like cheating to the server. When the
        // end comes while the intro is still playing the game takes a few seconds to actually end, so this has to be generous.
        constexpr float kEndRetryAfter = 10.f;
        constexpr int   kMaxProtects = 4;           // most players shielded at once = most impostors (3 was the old limit: the anticheat was thought to disconnect the host above it)
        constexpr float kGoneAfter = 1.f;           // settled in the lobby and gone from it for this long = went to the menu (the XP is gone when they come back)
        constexpr float kLeaveGrace = 6.f;          // a player has to be gone this long from the lobby before it counts as a real leave
        constexpr float kGameLeaveAfter = 10.f;      // leavers are only noted this long after the game has loaded (before that the players are still loading in)
        constexpr float kGameLeaveGone = 3.f;        // ...and only once they have been gone this long (a flicker is not a leaver)
        constexpr float kProtectStartDelay = 2.f;   // the shields start this long after the round has loaded (players need that time to load in)
        constexpr float kRosterDelay = 7.f;         // the "with XP / without XP" list goes out this long after the lobby is back
        constexpr float kRosterMaxWait = 20.f;      // ... or at the latest this long after, even when a level check is still open
        constexpr float kReadFallback = 4.f;        // a player who never left the lobby (no new player object) has their level read this long after the round
        constexpr float kMeetingRetryAfter = 4.f;   // the meeting did not open: call it once more after this
        constexpr int kMaxMeetingCalls = 2;
        constexpr int kMeetingMinPlayers = 4;       // lobby size (host included) from which a drain round ends with meetings and the game ends by itself (the impostor, one crewmate who is killed and at least two more, so the kill does not end the game)
        constexpr float kMinDrainSeconds = 30.f;      // a timed drain round lasts the Drain Length (host tab) after the game has loaded, never less than this (30s is the least the server pays XP for)
        constexpr float kStageQueueLead = 5.f;       // a round that is ready to start waits this long so the "Stage Queued" chat message is seen first
        constexpr float kMeetingDelay = 1.f;          // (not used any more, the kill delay below replaces it)
        constexpr float kKillDelay = 5.f;             // a meeting drain round: the host's random kill goes out this long after the game has loaded (the intro is over, everybody is walking around)
        constexpr float kKillCheckWait = 3.f;         // after the kill the victim has this long to show up dead; if not, no body is reported (a report for a living player is not valid)
        constexpr float kEmergencyMargin = 1.5f;      // the emergency button cooldown (game setting) is waited out plus this before the next meeting is called
        constexpr float kReportAfterKill = 1.5f;      // ... and the body is reported this long after the kill
        constexpr float kBetweenMeetings = 3.f;       // after a meeting has closed (and its exile screen is over) the next one is called this long later
        constexpr float kMinFarmSeconds = 30.f;       // a farm round that ends sooner gave nobody any XP: its impostors wait for a turn again
        constexpr float kKillVoidSeconds = 120.f;     // an impostor who kills sooner than this after the game loaded did not farm any XP
        constexpr int kBigLobby = 9;                  // lobbies this big wait for two partners (three impostors) instead of one
        constexpr int kSmallLobby = 4;                // lobbies this small (host included) farm a lone waiting player right away instead of waiting for a partner
        constexpr float kEndAfterExile = 0.5f;      // the exile screen is over (gameplay is back) this long before the game is ended (lower = faster, higher = more breathing room)
        constexpr float kExileFallback = 1.5f;      // the meeting closed but the exile screen never reported itself: it counts as over this long after the close
        constexpr float kClosedMaxWait = 15.f;      // the meeting closed and the exile screen is still not over after this long: end the game anyway
        constexpr float kMeetingCloseWait = 45.f;   // the overrule was sent and the meeting still has not closed after this long (something went wrong): end the game anyway
        constexpr float kNoShieldGiveUp = 15.f;     // a farm round whose impostors have nobody shielded this long after the shields should have started is stuck: it is ended
        constexpr float kVoteLead = 1.0f;           // the votes go out this long before the game's own voting time is over
        constexpr float kStartGiveUp = 30.f;       // the start countdown has not turned into a game this long after it began (stuck loading, neither lobby nor game): the game is force ended
        constexpr float kLoadGiveUp = 30.f;        // a round whose game has not loaded this long after it started is a black screen (a normal load takes 10-20s): it is ended
        constexpr float kSpawnFallback = 6.f;       // the round counts as loaded this long after it started at the latest (the host never reported "spawned in")
        constexpr float kReadDelay = 0.3f;          // a level the game has just delivered is read this long after the player is back
        constexpr float kReportWait = 6.f;          // a returning player's level is read when the game has delivered it, at the latest this long after they came back
        constexpr float kPatchFallback = 15.f;      // a player who never came back through the lobby after a round is judged this long after the round
        constexpr int   kMaxUnreadRounds = 4;       // rounds in a row without a level reading -> the player counts as drained (the drain must never run forever)
        constexpr float kMsgAfterJoin = 1.0f;       // a drained / patched message goes out this long after the player is in the lobby (so they see it)
        constexpr float kMsgPlayerWait = 15.f;      // ... and is dropped when the player has not come back to the lobby within this long
        constexpr float kKeepAliveAt = 90.f;        // a quick game is played when the lobby timer is down to this (it resets to 10:00 afterwards): 30s more than the 1:00 alert so a failed start can be tried again
        constexpr float kKeepAliveUrgent = 45.f;    // below this the quick game does not wait for the lobby to stop changing
        constexpr float kImpsGoneMinRound = 20.f;   // a farm round whose impostors have all left is ended (not before this long after the game loaded, the players spawn in slowly) ...
        constexpr float kImpsGoneAfter = 3.f;       // ... once none of them has been there for this long
        constexpr float kMinReturnWait = 20.f;      // a player who is gone for less than this long after a round is never written off

        // The messages sent through the host. Change the wording here.
        // The drained and the patched message get "\nThey may rejoin in Ns." (a line of its own) appended when they are actually sent (see PumpChat).
        const std::string kMsgDrained = " has drained their XP.";
        const std::string kMsgPatched = " has gotten patched.";

        // ---------------------------------------------------------------- data -----------------------------------
        struct Tracked {
            std::string Key;
            std::vector<std::string> Aliases;   // other keys the same connection showed (the friend code can arrive after the spawn)
            std::string Name;

            // live presence (updated every frame in a lobby or a game)
            PlayerControl* Pc = nullptr;
            int32_t ClientId = -1;
            bool Present = false;
            bool SeenNow = false;
            bool WentAway = false;      // vanished from the lobby they were settled in: whenever they show up again they went through the menu
            bool LeftInGame = false;    // gone from a running game (noted while it runs, nothing is removed then: the round is judged afterwards)
            bool SeenInLobby = false;   // was settled in THIS lobby (cleared when a round starts): only then does vanishing count as a real leave
            float PresentFor = 0.f;
            float AbsentFor = 0.f;
            float FirstSeenAt = 0.f;    // when this player was first seen in this lobby (a player who is new only counts against the lobby capacity)
            int PlayerId = -1;          // their player id while they are in a running game (-1 in the lobby): ties them to the game's "player left" report

            // level tracking
            int Level = 0;              // displayed level (PlayerLevel + 1) at the last check, 0 = no baseline yet
            int Shown = 0;              // the level the player shows right now (updated every frame once it has arrived)
            int Best = 0;               // the highest level seen since their impostor turn: only a level above it counts as "leveled up"
            PlayerControl* ReportPc = nullptr;   // the player object the last level report (SetLevel) belongs to
            float ReportAt = -1.f;      // when that report arrived
            float ReappearAt = 0.f;     // when the player (re)appeared in the lobby (new player object / connection)
            int Gain = 0;               // level change seen at the last check
            int Stale = 0;              // checks in a row without a level up
            int UnreadRounds = 0;       // rounds since the last level reading

            // cycle state
            bool HadImpostor = false;   // took their impostor turn in this farm cycle -> holds XP
            bool ImpThisRound = false;  // impostor in the round that just ended (its check only sets the baseline)
            bool Armed = false;         // at least one round has passed since their impostor turn
            bool Participated = false;  // was in the round that just ended
            bool NeedsCheck = false;    // the round ended and their level has not been read yet
            bool Returned = false;      // they left and came back (new connection / new player object) since the round ended
            bool XpLost = false;        // drained: stays flagged until they really leave and rejoin
            bool Patched = false;       // shows a level above kPatchLevel right now (checked for everybody, farmed or not)
            int32_t PatchedFor = -1;    // the connection the patched message was already sent for
            bool QueueImp = false;      // set by hand ("Queue impostor"): gets an impostor slot in the next farm round (cleared when that round starts)
            bool ManualPatched = false; // set to "patched" by hand in the host tab: the level does not clear it, choosing another stage does
            bool PatchCheck = false;    // played a round in this lobby and has not been judged since (the level they joined with means nothing: it resets after a round)
            bool PatchReturned = false; // ... and came back (new player object) after that round
        };

        struct Live {
            PlayerControl* pc = nullptr;
            NetworkedPlayerInfo* pd = nullptr;
            std::string key;
            std::string name;
            int32_t clientId = -1;
            bool isHost = false;
        };

        struct ChatItem {
            std::string Text;
            int RejoinIn = -1;      // >= 0: a drained message, "\nThey may rejoin in Ns." is added and the rejoin hold starts when it is sent
            int HoldFor = -1;       // >= 0: a patched message, no round (farm or drain) starts for this many seconds after it is sent
            std::string Key;        // the player the message is about (the hold ends early when they are back)
            float QueuedAt = 0.f;
            bool Stage = false;     // a "Stage Queued" message or the partner-wait notice that follows it: never holds the start countdown up, dropped if it missed its round
        };

        // A player a hold is waiting for: the hold is over as soon as they have left and come back.
        struct RejoinWait {
            std::string Key;
            bool Drained = true;    // a drained player: also over when the XP flag has been reset (left and rejoined)
            bool SawAbsent = false;
        };
        std::vector<RejoinWait> s_waits;

        struct Report { PlayerControl* pc; float at; };
        std::mutex s_reportMtx;                  // only guards s_reports: the hook must never wait for the main lock
        std::vector<Report> s_reports;           // level reports (SetLevel) that arrived since the last frame

        struct KillNote { PlayerControl* killer; PlayerControl* victim; };
        std::mutex s_killMtx;                    // only guards s_kills (the murder hook never waits for the main lock either)
        std::vector<KillNote> s_kills;           // kills that happened since the last frame
        std::vector<std::string> s_killedImps;   // impostors of the running farm round who killed somebody and had nobody left to farm on: made ghosts
        int s_killVoided = 0;                    // ... of which killed before kKillVoidSeconds: they got no XP
        bool s_roundVoid = false;                // the round ended because every impostor killed early: it gave nobody XP

        // The two actions of the meeting drain round. Own classes (not RpcForceMeeting / RpcOverrulePlayer) because those obey the Disable
        // Meetings setting, and this round has to get its meeting whatever is switched on.
        // First try: the report the game itself runs when the host calls a meeting (what Report Body uses, it also sets the meeting room up
        // on the host - only sending the start meeting RPC did not open a meeting in a real game). Second try: the start meeting RPC.
        void NoteScriptMeeting();   // defined below, next to Now()
        struct ShieldsCallMeeting : RPCInterface {
            int attempt;
            PlayerControl* reporter;   // the player who calls it (nullptr: the host)
            PlayerControl* body;       // nullptr: an emergency meeting, else the report of this player's body
            ShieldsCallMeeting(int a, PlayerControl* who, PlayerControl* victim) : attempt(a), reporter(who), body(victim) {}
            void Process() override {
                if (*Game::pLocalPlayer == nullptr || Object_1_IsNull((Object_1*)*Game::pShipStatus)) {
                    LOG_DEBUG("Shields: cannot call the meeting - the ship is not there yet");
                    return;
                }
                NoteScriptMeeting();   // the meeting call of the mod itself passes the hooks that block the reports of players
                PlayerControl* who = (reporter != nullptr && PlayerSelection(reporter).has_value()) ? reporter : *Game::pLocalPlayer;
                NetworkedPlayerInfo* target = (body != nullptr && PlayerSelection(body).has_value()) ? GetPlayerData(body) : nullptr;
                if (attempt <= 1) PlayerControl_CmdReportDeadBody(who, target, nullptr);   // the report the game runs itself (an emergency meeting when there is no body)
                else PlayerControl_RpcStartMeeting(who, target, nullptr);
            }
        };
        struct ShieldsEjectHost : RPCInterface {
            PlayerControl* imp;
            explicit ShieldsEjectHost(PlayerControl* i) : imp(i) {}
            void Process() override {
                auto hud = MeetingHud__TypeInfo->static_fields->Instance;
                if (hud == nullptr || *Game::pLocalPlayer == nullptr) return;
                MeetingHud_RpcVotingComplete(hud, {}, GetPlayerData(imp != nullptr && PlayerSelection(imp).has_value() ? imp : *Game::pLocalPlayer), false, true, 67, NULL);   // the impostor goes out
            }
        };

        std::mutex s_mtx;
        std::vector<Tracked> s_players;
        std::deque<ChatItem> s_chat;
        std::vector<std::string> s_nextImps;     // impostors for the next round (keys), recomputed every lobby frame (frozen during the start countdown)
        std::vector<std::string> s_roundImps;    // impostors of the round that is running
        float s_nextGameAt = -1.f;               // when "next game" is pressed on the end screen (<0: nothing pending)
        std::vector<uint8_t> s_leftIds;          // player ids the game reported as left during this game (their player object can linger a while: they count as gone at once)
        std::vector<std::string> s_roster;       // everybody who was in the round that just ended: the next round waits until all of them are back

        Stage s_stage = Stage::Farm;
        bool s_keepAlive = false;      // the round that is starting / running only keeps the lobby open (host alone): a quick round, the stage is put back afterwards
        Stage s_keepAliveStage = Stage::Farm;
        bool s_drainStarted = false;   // everybody had a turn in this cycle: from here on a player who is waiting for a turn waits for a partner
        Phase s_phase = Phase::Idle;
        int s_round = 0;
        bool s_stageMsgSent = false;             // "Stage Queued" already went out for the next round
        int s_cycle = 1;

        bool s_inRound = false;
        bool s_wantStart = false;
        bool s_endSent = false;
        int s_endSends = 0;              // how often the end was sent in this round
        bool s_lastRoundFarm = false;            // the round that just ended was a farm round (30s break + XP list follow)
        bool s_rosterPending = false;            // the XP list still has to be sent for the round that just ended
        float s_roundStartedAt = 0.f;
        float s_capCheckedAt = -10.f;            // last time the lobby capacity was compared with what it should be
        int s_idleCapApplied = -1;               // the lobby capacity that was set while the mode is selected and the automation is not running
        int s_capWant = -1;
        bool s_capRaised = false;                // the capacity was raised to 15 for a game and is not back at the lobby value yet
        float s_stageQueueAt = -1.f;              // >=0: a round is ready and the "Stage Queued" message went out, counting down to the actual start
        float s_stageNotReadySince = -1.f;        // >=0: s_wantStart has been false this long - a hold is only cancelled once this is a real wait, not a one-tick stage flip
        Stage s_stageAnnounced = Stage::Farm;     // the stage the running hold's message described (meaningful only while s_stageQueueAt >= 0)
        constexpr int kPartnerMsgEvery = 2;       // the partner-wait notice goes out at most every this many rounds (every round felt like spam)
        int   s_partnerLastRound = -100;          // s_round when the notice was last queued
        int   s_partnerNeed = 0;                  // >0: a waiting player has no partner yet (set by EvaluateStartInner every pass): how many more are needed
        std::vector<std::string> s_partnerNames;  // ... and who is waiting
        float s_rosterDeadline = 0.f;             // end of Wait For Players while players of the last round are still missing in its final kStageQueueLead seconds
        bool s_partnerWaitAnnounced = false;      // the "needs a partner" chat message was already sent for the wait that is running now
        float s_loadedAt = -1.f;
        float s_lastForceEndAt = -100.f;         // the last time the game was force ended
        float s_roundEndedAt = 0.f;
        float s_timedHoldEnd = 0.f;              // when the last of the timed waits (discussion, rejoin, patched) is over
        float s_endSentAt = 0.f;
        float s_lastRoundSpan = 0.f;             // how long the last round took (the lobby timer may have restarted when it started, not when it ended)
        int s_roundImpTotal = 0;                 // impostors the running farm round started with
        float s_impsGoneSince = -1.f;            // since when none of them is in the game
        float s_lastGameTick = 0.f;              // the last time the game was running (the end of a round that nobody ended with Shields)
        bool s_nextMeeting = false;              // the roles for the next round were handed out for a meeting drain round (decided in the lobby)
        bool s_meetingRound = false;             // this drain round ends with a meeting: the host is the impostor, he calls it and votes himself out
        std::atomic<bool> s_allowEnd{ false };       // read by the RpcEndGame hook (no lock): the game may end by itself (meeting round, minimum length reached)
        std::atomic<bool> s_allowMeeting{ false };   // read by the PlayerControl hooks (no lock): meetings are allowed during that round
        std::atomic<bool> s_drainLock{ false };      // read by the PlayerControl hooks (no lock): a drain round runs, no player but the host may kill
        std::atomic<float> s_scriptMeetingUntil{ -1.f };   // read by the PlayerControl hooks (no lock): until then the meeting call of the mod itself goes through
        std::atomic<int> s_voteMode{ 0 };            // read by the MeetingHud.CastVote hook (no lock): 0 = votes are left alone, 1 = every vote becomes a skip, 2 = every vote goes to s_voteTarget
        std::atomic<int> s_voteTarget{ -1 };         // the player id of the impostor (the target of every vote in the last meeting of a meeting drain round)
        int s_meetingCalls = 0;
        std::string s_meetingImpKey;             // the impostor of the next meeting drain round (a random player who holds XP), kept until the round is over
        std::vector<std::string> s_meetingPool;  // the players that impostor was drawn from
        std::string s_roundMeetingImp;           // ... of the one that is running
        int s_meetingsDone = 0;                  // meetings of this round that have closed
        int s_meetingsPlanned = 2;               // meetings in this round (Meetings Per Drain Round): all but the last are skipped, the last one votes the impostor out
        bool s_votesSent = false;                // the votes of the meeting that is up went out
        float s_betweenAt = -1.f;                // when the last (skipped) meeting closed
        int s_killStage = 0;                     // 0 = waiting to kill, 1 = the kill went out, 2 = done (the body is reported)
        float s_killAt = -1.f;
        std::string s_victimKey;
        std::string s_reporterKey;               // who calls the meeting that is being opened (kept for the retry, so one player does not burn two emergency meetings)
        std::vector<uint8_t> s_reportersUsed;    // player ids who already called a meeting in this round

        // The last thing the host sent in a meeting drain round (atomics: the disconnect hook reads them without the lock). When the server
        // disconnects the host the log says after which step it happened.
        enum DrainStep : int { kStepNone = 0, kStepStart, kStepKill, kStepBodyReport, kStepEmergency, kStepMeetingUp, kStepVotes, kStepEnding };
        std::atomic<int> s_stepId{ 0 };
        std::atomic<float> s_stepAt{ 0.f };
        // Set when the server disconnected the host (reason 10, Hacking) right after the scripted kill / body report: from then on a meeting
        // drain round does not kill, its first meeting is an emergency meeting. Not cleared by a new lobby or a new cycle.
        std::atomic<bool> s_skipScriptedKill{ false };
        const char* StepName(int id) {
            switch (id) {
            case kStepStart: return "the round started, waiting for the game to load / the kill";
            case kStepKill: return "the scripted kill was sent";
            case kStepBodyReport: return "the body report was sent";
            case kStepEmergency: return "an emergency meeting was called";
            case kStepMeetingUp: return "a meeting was up (waiting for the votes)";
            case kStepVotes: return "the votes were sent";
            case kStepEnding: return "the end of the round was sent";
            default: return "none";
            }
        }
        std::mt19937& Rng() { static std::mt19937 rng{ std::random_device{}() }; return rng; }
        float s_meetingCalledAt = 0.f;
        float s_meetingSeenAt = -1.f;            // when the meeting screen showed up
        bool s_ejectSent = false;
        float s_ejectAt = 0.f;
        std::atomic<int> s_lastGrant{ -1 };      // what the server paid the host for the round that just ended (-1 = not reported), set by the game end hook
        std::vector<float> s_rateGames;          // when each game of this lobby started (for the [RATE] log line: what the server's request limit may count)
        std::vector<float> s_rateConns;          // when a player (re)connected to the lobby (every player joins the lobby again after every game)
        bool s_meetingNoXp = false;              // a meeting drain round paid nothing (too short): the next drain rounds are timed ones
        std::atomic<float> s_quietUntil{ 0.f };  // somebody left the game: no new teleports / immunity packets until then
        float s_meetingClosedAt = -1.f;          // when the meeting screen closed after the overrule (the exile screen starts there)
        float s_exileOverAt = -1.f;              // when the exile screen was over (gameplay back)
        bool s_exileSeen = false;                // the exile screen showed up after the meeting closed
        bool s_fellBack = false;                 // the meeting never worked out: the round was ended with the normal end instead
        std::atomic<int> s_introCount{ 0 };      // counted by the intro / shush animation hooks (they run on the game thread, Update on the same one, but never take the lock)
        int s_introBase = 0;                     // s_introCount when the round started: a higher value means the intro of THIS round is showing
        float s_countdownBeganAt = 0.f;
        float s_lastChat = -100.f;
        int s_chatBurst = 0;                     // messages sent in the current burst
        float s_chatWaitSince = -1.f;
        float s_lastChangeAt = 0.f;
        float s_outSince = -1.f;
        float s_rejoinHoldUntil = 0.f;           // no farm round starts before this (drained players were told when they may rejoin)
        float s_patchHoldUntil = 0.f;            // no round starts before this (a patched player was announced)
        float s_notHostSince = -1.f;             // we have not been the host for this long (in a lobby / game)

        // Give Kill Immunity (State.KeepProtectedPlayers): the entries Shields put there, and the ones somebody removed by hand
        std::vector<uint8_t> s_targets;
        std::vector<uint8_t> s_userRemoved;
        bool s_protectStarted = false;

        std::string s_status = "Idle";

        // ---------------------------------------------------------------- helpers -----------------------------------
        float Now() { return Time_get_realtimeSinceStartup(NULL); }
        void NoteScriptMeeting() { s_scriptMeetingUntil.store(Now() + 1.5f); }

        // How long the host waits for the same players to be back in the lobby: the Auto Start timer of the host tab.
        float WaitSeconds() { return std::clamp(State.AutoStartTimer, 5.f, 600.f); }

        // The level a player shows (PlayerLevel is 0 based). Spoofed levels can be huge (the game even clamps them to 2147483647), so
        // this must not be computed as (int)PlayerLevel + 1: that overflows to a negative number and the player would look level 1.
        int LevelOf(NetworkedPlayerInfo* pd) {
            const long long lvl = (long long)pd->fields.PlayerLevel + 1;
            return (int)(std::min)(lvl, (long long)(std::numeric_limits<int>::max)());
        }

        std::string NameOf(NetworkedPlayerInfo* pd) {
            auto outfit = GetPlayerOutfit(pd);
            if (outfit == nullptr || outfit->fields.PlayerName == nullptr) return "Player";
            std::string n = RemoveHtmlTags(convert_from_string(outfit->fields.PlayerName));
            return n.empty() ? std::string("Player") : n;
        }

        std::string KeyOf(NetworkedPlayerInfo* pd, const std::string& name) {
            if (pd->fields.FriendCode != nullptr) {
                std::string fc = convert_from_string(pd->fields.FriendCode);
                if (!fc.empty()) return "fc:" + fc;
            }
            if (pd->fields.Puid != nullptr) {
                std::string puid = convert_from_string(pd->fields.Puid);
                if (!puid.empty()) return "puid:" + puid;
            }
            return "name:" + name;
        }

        // The same connection always maps to the same tracked player, even when the key it shows changes (friend code arriving late).
        std::string CanonKey(const std::string& key, int32_t clientId) {
            for (auto& t : s_players) {
                if (t.Key == key) return t.Key;
                if (std::find(t.Aliases.begin(), t.Aliases.end(), key) != t.Aliases.end()) return t.Key;
            }
            if (clientId >= 0) {
                for (auto& t : s_players) {
                    if (t.Present && t.ClientId == clientId) {
                        t.Aliases.push_back(key);
                        return t.Key;
                    }
                }
            }
            return key;
        }

        // ---- crash log: a hard crash (access violation in native code) leaves nothing in the log, so the last thing Shields was doing is
        // kept in s_crumb and written to the log, with the address that crashed, when the process dies. Nothing here changes how Shields works.
        const char* volatile s_crumb = "idle";
        volatile long s_crumbFrame = 0;
        LPTOP_LEVEL_EXCEPTION_FILTER s_prevCrashFilter = nullptr;
        volatile long s_crashLogged = 0;

        void WhereIs(const void* a, char* out, size_t n) {
            HMODULE m = nullptr;
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) && m != nullptr) {
                char path[MAX_PATH] = {};
                GetModuleFileNameA(m, path, MAX_PATH);
                const char* base = strrchr(path, '\\');
                snprintf(out, n, "%s+0x%llX", base != nullptr ? base + 1 : path, (unsigned long long)((uintptr_t)a - (uintptr_t)m));
            }
            else snprintf(out, n, "0x%p", a);
        }

        // return addresses found on the crashed thread's stack (a plain scan: every value that points into a module's code), nothing fancy
        void ScanStack(uintptr_t sp, char* out, size_t n) {
            out[0] = 0;
            size_t used = 0;
            int found = 0;
            __try {
                const uintptr_t* q = (const uintptr_t*)sp;
                for (int i = 0; i < 400 && found < 14; i++) {
                    const uintptr_t v = q[i];
                    if (v < 0x10000) continue;
                    MEMORY_BASIC_INFORMATION mbi = {};
                    if (VirtualQuery((LPCVOID)v, &mbi, sizeof(mbi)) == 0) continue;
                    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) == 0) continue;
                    char w[160];
                    WhereIs((const void*)v, w, sizeof(w));
                    if (strncmp(w, "0x", 2) == 0) continue;   // not inside a loaded module (JIT / il2cpp heap): skip
                    const int len = snprintf(out + used, n - used, "%s%s", found == 0 ? "" : " <- ", w);
                    if (len < 0 || (size_t)len >= n - used) break;
                    used += (size_t)len;
                    found++;
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        LONG WINAPI ShieldsCrashFilter(EXCEPTION_POINTERS* ep) {
            if (InterlockedExchange(&s_crashLogged, 1) == 0 && ep != nullptr && ep->ExceptionRecord != nullptr && ep->ContextRecord != nullptr) {
                char at[200] = {}, stack[2400] = {}, line[3200] = {};
                WhereIs(ep->ExceptionRecord->ExceptionAddress, at, sizeof(at));
                ScanStack((uintptr_t)ep->ContextRecord->Rsp, stack, sizeof(stack));
                const ULONG_PTR kind = ep->ExceptionRecord->NumberParameters > 0 ? ep->ExceptionRecord->ExceptionInformation[0] : 0;
                const ULONG_PTR addr = ep->ExceptionRecord->NumberParameters > 1 ? ep->ExceptionRecord->ExceptionInformation[1] : 0;
                snprintf(line, sizeof(line),
                    "Shields: [CRASH] code 0x%08lX at %s (%s 0x%llX) | Shields was in '%s' (frame %ld, phase %d, round %d, quiet left %.2fs, left ids %d) | stack: %s",
                    (unsigned long)ep->ExceptionRecord->ExceptionCode, at, kind == 0 ? "reading" : (kind == 1 ? "writing" : "executing"),
                    (unsigned long long)addr, s_crumb != nullptr ? s_crumb : "?", s_crumbFrame, (int)s_phase, s_round,
                    (double)(s_quietUntil.load() - Now()), (int)s_leftIds.size(), stack);
                Log.Error("SICKO - Shields", line);
            }
            return s_prevCrashFilter != nullptr ? s_prevCrashFilter(ep) : EXCEPTION_CONTINUE_SEARCH;
        }

        void InstallCrashLogger() {
            static bool done = false;
            if (done) return;
            done = true;
            s_prevCrashFilter = SetUnhandledExceptionFilter(ShieldsCrashFilter);
            LOG_DEBUG("Shields: crash logger installed");
        }

        std::vector<Live> Snapshot() {
            std::vector<Live> out;
            PlayerControl* local = *Game::pLocalPlayer;
            for (auto pc : GetAllPlayerControl()) {
                if (pc == nullptr) continue;
                if (!s_leftIds.empty() && std::find(s_leftIds.begin(), s_leftIds.end(), pc->fields.PlayerId) != s_leftIds.end()) continue;
                auto pd = GetPlayerData(pc);
                if (pd == nullptr || pd->fields.Disconnected) continue;
                Live l;
                l.pc = pc;
                l.pd = pd;
                l.name = NameOf(pd);
                l.clientId = pd->fields.ClientId;
                l.key = CanonKey(KeyOf(pd, l.name), l.clientId);
                l.isHost = (pc == local);
                out.push_back(std::move(l));
            }
            return out;
        }

        Tracked* Find(const std::string& key) {
            for (auto& t : s_players) {
                if (t.Key == key) return &t;
                if (std::find(t.Aliases.begin(), t.Aliases.end(), key) != t.Aliases.end()) return &t;
            }
            return nullptr;
        }

        bool KeyIn(const std::vector<std::string>& keys, const std::string& key) {
            return std::find(keys.begin(), keys.end(), key) != keys.end();
        }

        bool IdIn(const std::vector<uint8_t>& ids, uint8_t id) {
            return std::find(ids.begin(), ids.end(), id) != ids.end();
        }

        bool InDrainSet(const Tracked& t) { return t.HadImpostor && !t.Patched && !t.XpLost; }
        bool CanFarm(const Tracked& t) { return !t.HadImpostor && !t.Patched && !t.XpLost; }

        // A level check is still open: a farmed player's XP check, or the patched verdict of somebody who has just come back (so a round
        // never starts before it is known whether the player in the lobby is patched).
        bool ChecksPending(float now) {
            for (const auto& t : s_players) {
                if (!t.Present) continue;
                if (t.NeedsCheck) return true;
                if (t.PatchCheck && (t.PatchReturned || (now - s_roundEndedAt) < kReadFallback)) return true;
            }
            return false;
        }

        void Announce(const std::string& msg) {
            LOG_INFO(msg);
            if (State.ShieldsAnnounce) s_chat.push_back({ msg, -1 });
        }

        // Same toggle (Send XP Updates In Chat), but flagged as a stage message: it does not hold the start countdown up.
        void AnnounceStage(const std::string& msg) {
            LOG_INFO(msg);
            if (State.ShieldsAnnounce) { ChatItem c; c.Text = msg; c.Stage = true; s_chat.push_back(std::move(c)); }
        }

        // A player's XP is gone: tell the lobby when they may rejoin. The next farm round waits for that time.
        void AddWait(const std::string& key, bool drained) {
            if (key.empty()) return;
            RejoinWait w;
            w.Key = key;
            w.Drained = drained;
            const Tracked* t = Find(key);
            w.SawAbsent = (t == nullptr || !t->Present);   // already gone when the message goes out
            s_waits.push_back(w);
        }

        void AnnounceDrained(const std::string& name, const std::string& key) {
            const int delay = (int)WaitSeconds();   // Wait For Players: also how long a drained player must wait before rejoining
            LOG_INFO(name + kMsgDrained + std::format(" (may rejoin in {}s)", delay));
            if (State.ShieldsAnnounce) s_chat.push_back({ name + kMsgDrained, delay, -1, key, Now() });   // the hold starts when the message goes out
            else { s_rejoinHoldUntil = (std::max)(s_rejoinHoldUntil, Now() + (float)delay); AddWait(key, true); }
        }

        bool DrainedMessagePending() {
            for (const auto& c : s_chat)
                if (c.RejoinIn >= 0) return true;
            return false;
        }

        // A patched player gets the same timer as a drained one ("They may rejoin in Ns", Rejoin After Drain): the message goes to the
        // front of the queue (it should come 1-2s after they are back) and no round starts before that time is over, counted from the
        // moment the message is sent.
        void AnnouncePatched(const std::string& name, const std::string& key) {
            const int delay = (int)WaitSeconds();   // Wait For Players
            LOG_INFO(name + kMsgPatched + std::format(" (may rejoin in {}s)", delay));
            if (State.ShieldsAnnounce) s_chat.push_front({ name + kMsgPatched, delay, delay, key, Now() });
            else { s_patchHoldUntil = (std::max)(s_patchHoldUntil, Now() + (float)delay); AddWait(key, false); }
        }

        bool PatchedMessagePending() {
            for (const auto& c : s_chat)
                if (c.HoldFor >= 0) return true;
            return false;
        }

        // Hands the level reports the hook collected to the players they belong to.
        void ApplyReports() {
            std::vector<Report> got;
            {
                std::lock_guard<std::mutex> lock(s_reportMtx);
                got.swap(s_reports);
            }
            const float now = Now();
            std::vector<Report> unmatched;
            for (const auto& r : got) {
                bool matched = false;
                for (auto& t : s_players) {
                    if (t.Pc != r.pc || !t.Present) continue;
                    t.ReportPc = r.pc;
                    t.ReportAt = r.at;
                    auto pd = GetPlayerData(r.pc);
                    if (pd != nullptr) LOG_DEBUG(std::format("Shields: {} reported level {}", t.Name, LevelOf(pd)));
                    matched = true;
                    break;
                }
                if (!matched && now - r.at < 3.f) unmatched.push_back(r);   // the player object is not in the list yet
            }
            if (!unmatched.empty()) {
                std::lock_guard<std::mutex> lock(s_reportMtx);
                s_reports.insert(s_reports.begin(), unmatched.begin(), unmatched.end());
            }
        }

        // A returning player's level is only read once the game has delivered it for the player object they have now. Reading it
        // earlier shows the default (level 1) and made a player who is stuck on a level look like he is leveling up again.
        // When no report comes (the player object did not change, or the report never arrives) the level is read kReportWait after
        // they came back anyway.
        bool LevelReady(const Tracked& t, float now) {
            if (!t.Present || t.Pc == nullptr) return false;
            if (t.ReportPc == t.Pc) return t.PresentFor >= kReadDelay;   // delivered: read it right away
            return t.PresentFor >= kLevelSettle && (now - t.ReappearAt) >= kReportWait;
        }

        // The level a player shows right now, for the host tab. It says nothing about patched by itself.
        void UpdateShown(Tracked& t) {
            if (!t.Present || t.Pc == nullptr || t.PresentFor < kLevelSettle) return;
            auto pd = GetPlayerData(t.Pc);
            if (pd != nullptr) t.Shown = LevelOf(pd);
        }

        // The level the player object shows right now (0 when it cannot be read). Unlike Shown it is never a leftover from before
        // the round: Shown is only refreshed kLevelSettle after a player is back, a delivered level report is read earlier.
        int FreshLevel(const Tracked& t) {
            if (!t.Present || t.Pc == nullptr) return 0;
            auto pd = GetPlayerData(t.Pc);
            return (pd != nullptr) ? LevelOf(pd) : 0;
        }

        // The patched verdict. It is only given for a player who has played a round in this lobby and is back after it (a player can
        // join with any level, a 5000 account resets to level 1 after its first round); a level that is still above kPatchLevel then
        // means the account is patched. It follows the level both ways: the flag goes away when the player is judged again with a
        // normal level. The message is sent once per connection, about kLevelSettle after the player is back.
        void CheckPatched(Tracked& t) {
            if (!t.Present || t.Pc == nullptr) return;
            auto pd = GetPlayerData(t.Pc);
            if (pd == nullptr) return;
            t.Shown = LevelOf(pd);
            t.PatchCheck = false;
            t.PatchReturned = false;
            if (t.Shown > kPatchLevel) {
                t.Patched = true;
                if (t.PatchedFor != t.ClientId) {
                    t.PatchedFor = t.ClientId;
                    LOG_DEBUG(std::format("Shields: {} is level {}: patched", t.Name, t.Shown));
                    AnnouncePatched(t.Name, t.Key);
                }
            }
            else if (t.Patched && !t.ManualPatched) {
                t.Patched = false;
                t.PatchedFor = -1;
                LOG_DEBUG(std::format("Shields: {} is level {} again: no longer patched", t.Name, t.Shown));
            }
        }

        std::string CutChat(const std::string& s) {
            if (s.size() <= 120) return s;
            size_t n = 117;
            while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;
            return s.substr(0, n) + "...";
        }

        // "Player's with XP: A, B" / empty line / "Player's without XP: C, D"
        void AnnounceRoster() {
            std::string with, without;
            for (const auto& t : s_players) {
                if (!t.Present) continue;
                if (InDrainSet(t)) { if (!with.empty()) with += ", "; with += t.Name; }
                else { if (!without.empty()) without += ", "; without += t.Name; }
            }
            if (with.empty()) with = "none";
            if (without.empty()) without = "none";
            const std::string a = "Player's with XP: " + with;
            const std::string b = "Player's without XP: " + without;
            if (a.size() + b.size() + 2 <= 120) Announce(a + "\n\n" + b);
            else { Announce(CutChat(a)); Announce(CutChat(b)); }   // too long for one chat message: two messages
        }

        // ---------------------------------------------------------------- Give Kill Immunity -----------------------------------
        // Shields uses the same list as the Players tab button "Give Kill Immunity" (State.KeepProtectedPlayers). Entries can be
        // removed or added by hand at any time: an entry somebody removed is never put back, and entries added by hand count
        // towards the limit of 3.
        // ---------------------------------------------------------------- Freeze Farmers -----------------------------------
        // Freeze Farmers (State.ShieldsFreezeFarmers): in a farm round the impostors and the crewmate each of them farms on (the players on
        // the Give Kill Immunity list) are teleported to a vent and cannot move, so nobody can run away from the shield. Every impostor and
        // its crewmate share a slot, and every slot has a vent of its own (so an impostor only reaches its own crewmate). Everybody else
        // moves as usual.
        // The freeze is the one Hydra calls "Freeze Player": the game options are sent to that one client only (a GameDataTo message for the
        // LogicOptions component) with the player speed set to almost nothing. The host's own options are never changed (the speed is
        // put back right after the options were serialized) and nobody else gets the packet. Unfreezing sends the normal options again.
        // The host itself is only teleported (when he is a target), never frozen.
        constexpr float kFreezeSpeed = 0.1e-10f;    // PlayerSpeedMod a frozen player gets (the same value Hydra uses)
        constexpr float kFreezeLead = 0.35f;        // the freeze goes out this long before the teleport (a player who is running fights the snap)
        constexpr float kFreezeRefresh = 6.f;       // the freeze is sent again this often (the game itself can hand the options out again)

        struct FrozenPlayer {
            uint8_t Id = 0;
            int32_t ClientId = -1;
            int Slot = 0;
            bool IsHost = false;
            bool Sent = false;      // the freeze packet went out
            float SentAt = 0.f;
            bool TpPending = true;  // the teleport has not been sent yet (the player is stopped first, the snap then lands on somebody standing still)
            bool Arrived = false;   // seen at (near) its vent after the teleport
            int TpTries = 1;        // teleports sent so far (the first one counts)
            float TpAt = 0.f;       // when the last teleport went out
        };
        struct ProtSlot { uint8_t Id; int Slot; };
        std::vector<FrozenPlayer> s_frozen;
        std::vector<std::pair<uint8_t, float>> s_tpPending;   // players waiting to be teleported / frozen: id, when they were first wanted
        constexpr float kTpHold = 0.45f;     // a new player (a replacement for one who died / left) is protected first, teleported this much later
        std::vector<ProtSlot> s_protSlots;      // the slot a protected player belongs to (stays when other entries come and go)
        bool s_freezeFailLogged = false;
        // Freeze Player / Unfreeze Player (Players tab): players frozen by hand, and the players the host let go by hand while the automation had
        // them frozen (it leaves them alone for the rest of the round).
        struct ManualFreeze { uint8_t Id = 0; int32_t ClientId = -1; float SentAt = 0.f; bool Sent = false; };
        struct FreezeRequest { uint8_t Id; int32_t ClientId; bool Freeze; };
        std::vector<ManualFreeze> s_manual;
        std::vector<FreezeRequest> s_freezeReqs;     // asked for by the Players tab (another thread): done in Update
        std::vector<uint8_t> s_freezeIgnore;

        // The vent of a slot. All four are close together so the whole farm can be watched on one screen (free cam / zoom), and far enough
        // from each other that an impostor only reaches the crewmate in its own vent. Skeld: Upper Reactor, Lower Reactor, Lower Engine,
        // Security. On the other maps the four vents are picked from the real vent positions of the ship: the most compact group of four
        // that are at least kVentGap apart (the fixed lists below are only used when the positions cannot be read).
        // The ids are the ones of the Spam Vent TP lists (Headquarters starts at 1).
        struct VentPt { int id; float x; float y; };
        constexpr int kSlotCount = 4;
        std::vector<int> s_cluster;                 // the vents picked for the ship that is loaded (empty: none picked)
        ShipStatus* s_clusterShip = nullptr;

        bool ListVents(std::vector<VentPt>& out) {
            out.clear();
            if (Game::pShipStatus == nullptr || *Game::pShipStatus == nullptr) return false;
            il2cpp::Array<Vent__Array> allVents = (*Game::pShipStatus)->fields._AllVents_k__BackingField;
            for (auto vent : allVents) {
                if (vent == nullptr) continue;
                auto tr = Component_get_transform((Component_1*)vent, NULL);
                if (tr == nullptr) continue;
                Vector3 v = Transform_get_position(tr, NULL);
                out.push_back({ (int)vent->fields.Id, v.x, v.y });
            }
            return !out.empty();
        }

        void PickCluster() {
            s_cluster.clear();
            std::vector<VentPt> v;
            if (!ListVents(v) || (int)v.size() < kSlotCount) return;
            std::sort(v.begin(), v.end(), [](const VentPt& a, const VentPt& b) { return a.id < b.id; });
            auto dist = [&](int a, int b) { const float dx = v[a].x - v[b].x, dy = v[a].y - v[b].y; return std::sqrt(dx * dx + dy * dy); };
            const int n = (int)v.size();
            const float gaps[] = { 5.f, 3.5f, 2.f, 0.f };
            for (float gap : gaps) {
                float best = (std::numeric_limits<float>::max)();
                int pick[4] = { -1, -1, -1, -1 };
                for (int a = 0; a < n; a++) for (int b = a + 1; b < n; b++) for (int c = b + 1; c < n; c++) for (int d = c + 1; d < n; d++) {
                    const int ix[4] = { a, b, c, d };
                    float mn = (std::numeric_limits<float>::max)(), mx = 0.f, sum = 0.f;
                    for (int i = 0; i < 4; i++) for (int j = i + 1; j < 4; j++) {
                        const float dd = dist(ix[i], ix[j]);
                        mn = (std::min)(mn, dd); mx = (std::max)(mx, dd); sum += dd;
                    }
                    if (mn < gap) continue;
                    const float score = mx + 0.01f * sum;     // the smallest spread wins
                    if (score < best) { best = score; for (int i = 0; i < 4; i++) pick[i] = ix[i]; }
                }
                if (pick[0] >= 0) {
                    for (int i = 0; i < 4; i++) s_cluster.push_back(v[pick[i]].id);
                    LOG_DEBUG(std::format("Shields: vents {}, {}, {}, {} picked for the farm (spread {:.1f}, at least {:.1f} apart)", s_cluster[0], s_cluster[1], s_cluster[2], s_cluster[3], best, gap));
                    return;
                }
            }
        }

        int SlotVent(int slot) {
            slot = std::clamp(slot, 0, kSlotCount - 1);
            if (State.mapType == Settings::MapType::Ship) {
                static const int kSkeld[4] = { 11, 8, 9, 5 };     // Upper Reactor, Lower Reactor, Lower Engine, Security
                return kSkeld[slot];
            }
            ShipStatus* ship = (Game::pShipStatus != nullptr) ? *Game::pShipStatus : nullptr;
            if (ship != s_clusterShip) { s_clusterShip = ship; PickCluster(); }
            if ((int)s_cluster.size() == kSlotCount) return s_cluster[slot];

            static const int kHq[4] = { 9, 10, 11, 7 };        // Decontamination, Locker Room, Launchpad, Greenhouse
            static const int kPolus[4] = { 8, 7, 9, 10 };      // Storage, Lava Pool, Right Seismic, Left Seismic
            static const int kAirship[4] = { 7, 8, 9, 0 };     // Right Gap Room, Left Gap Room, Showers, Vault
            static const int kFungle[4] = { 4, 2, 5, 8 };      // Laboratory, Lookout, Reactor, Splash Zone
            const int* v = kHq;
            switch (State.mapType) {
            case Settings::MapType::Pb: v = kPolus; break;
            case Settings::MapType::Airship: v = kAirship; break;
            case Settings::MapType::Fungle: v = kFungle; break;
            default: break;
            }
            return v[slot];
        }

        // Layout of an il2cpp List<T> / T[] (64 bit): the generated types do not define the list of the game's logic components.
        struct RawList { void* klass; void* monitor; void* items; int32_t size; int32_t version; };
        struct RawArray { void* klass; void* monitor; void* bounds; uintptr_t max_length; void* vector[1]; };

        // Puts the player speed back when it goes out of scope, whatever happens in between.
        struct SpeedGuard {
            GameOptions opts;
            float original;
            bool active;
            SpeedGuard(IGameOptions* cur, bool freeze) : opts(cur), original(1.f), active(freeze) {
                if (!active) return;
                original = opts.GetFloat(FloatOptionNames__Enum::PlayerSpeedMod, 1.f);
                opts.SetFloat(FloatOptionNames__Enum::PlayerSpeedMod, kFreezeSpeed);
            }
            void Restore() {
                if (!active) return;
                opts.SetFloat(FloatOptionNames__Enum::PlayerSpeedMod, original);
                active = false;
            }
            ~SpeedGuard() { Restore(); }
        };

        // Sends the game options to ONE client: frozen = with (almost) no player speed, otherwise the normal options.
        bool SendOptionsTo(int32_t clientId, bool frozen) {
            if (*Game::pAmongUsClient == nullptr || clientId < 0) return false;
            if (!GameManager_get_Instance || !GameManager_get_LogicOptions || !GameOptionsManager_get_Instance ||
                !GameOptionsManager_get_CurrentGameOptions || !GameOptionsFactory_ToBytes || !MessageWriter_Get ||
                !MessageWriter_StartMessage || !MessageWriter_WriteInt32 || !MessageWriter_WritePacked ||
                !MessageWriter_WriteByteArray || !MessageWriter_EndMessage || !InnerNetClient_SendOrDisconnect || !MessageWriter_Recycle)
                return false;

            GameManager* gm = GameManager_get_Instance(NULL);
            if (gm == nullptr) return false;
            LogicOptions* lo = GameManager_get_LogicOptions(gm, NULL);
            auto mgr = GameOptionsManager_get_Instance(NULL);
            if (lo == nullptr || lo->fields.gameOptionsFactory == nullptr || mgr == nullptr) return false;
            IGameOptions* cur = GameOptionsManager_get_CurrentGameOptions(mgr, NULL);
            if (cur == nullptr) return false;

            // the packet names the logic component by its place in the game manager's list
            int idx = -1;
            const RawList* list = reinterpret_cast<const RawList*>(gm->fields.LogicComponents);
            if (list != nullptr && list->items != nullptr) {
                const RawArray* arr = reinterpret_cast<const RawArray*>(list->items);
                for (int i = 0; i < list->size && i < (int)arr->max_length; i++)
                    if (arr->vector[i] == (void*)lo) { idx = i; break; }
            }
            if (idx < 0 || idx > 255) {
                if (!s_freezeFailLogged) { s_freezeFailLogged = true; LOG_ERROR("Shields: Freeze Farmers could not find the options component of the game manager"); }
                return false;
            }

            Byte__Array* bytes = nullptr;
            {
                SpeedGuard guard(cur, frozen);   // the host's own speed is only changed while the options are serialized
                bytes = GameOptionsFactory_ToBytes(lo->fields.gameOptionsFactory, cur, false, NULL);
                guard.Restore();
            }
            if (bytes == nullptr) return false;

            auto w = MessageWriter_Get(SendOption__Enum::Reliable, NULL);
            MessageWriter_StartMessage(w, 6, NULL);                                             // GameDataTo
            MessageWriter_WriteInt32(w, (*Game::pAmongUsClient)->fields._.GameId, NULL);
            MessageWriter_WritePacked(w, clientId, NULL);
            MessageWriter_StartMessage(w, 1, NULL);                                             // data of a net object: the game manager
            MessageWriter_WritePacked(w, (int32_t)gm->fields._.NetId, NULL);
            MessageWriter_StartMessage(w, (uint8_t)idx, NULL);                                  // its LogicOptions component
            MessageWriter_WritePacked(w, (int32_t)bytes->max_length, NULL);                     // the options as bytes and size
            MessageWriter_WriteByteArray(w, bytes, NULL);
            MessageWriter_EndMessage(w, NULL);
            MessageWriter_EndMessage(w, NULL);
            MessageWriter_EndMessage(w, NULL);
            InnerNetClient_SendOrDisconnect((InnerNetClient*)(*Game::pAmongUsClient), w, NULL);
            MessageWriter_Recycle(w, NULL);
            return true;
        }

        // SickoMenu users have "Resist Unauthorized Teleports" (Self > Anti-Exploits, on by default): their client ignores a boot from a vent
        // unless they are in a vent at that moment. So everybody but the host is first sent INTO the vent (a normal enter-vent), and the boot
        // follows shortly after (FreezeTick): to that client it is then a boot of a player who is in a vent, which it lets through. Other
        // players are not affected by the extra step (they are teleported the same way).
        void TeleportToSlot(const Live& p, int slot) {
            if (p.pc == nullptr || p.pc->fields.MyPhysics == nullptr) return;
            PlayerPhysics_RpcBootFromVent(p.pc->fields.MyPhysics, SlotVent(slot), NULL);
            if (p.isHost) State.AntiExploit_IsTeleportingSelf = true;
        }

        // Where a vent of the map is (the player's teleport target); false when the ship or the vent is not there.
        bool VentPosition(int ventId, float& x, float& y) {
            std::vector<VentPt> v;
            if (!ListVents(v)) return false;
            for (const auto& e : v) if (e.id == ventId) { x = e.x; y = e.y; return true; }
            return false;
        }

        // A boot from a vent is only a message: it is lost now and then (a player who was walking when it arrived, a busy connection), and
        // the player is then frozen where he stood. The position the host sees is compared with the vent a second after every teleport and
        // the teleport is sent again (a few times at most) when the player is not there.
        constexpr float kTpCheckAfter = 1.2f;     // seconds after a teleport before the position is checked
        constexpr float kTpNearDistance = 3.f;    // closer than this to the vent counts as arrived
        constexpr int kTpMaxTries = 5;

        // Everybody who is frozen is let go (the round ends, the automation stops, the toggle goes off, a protected player was taken off).
        void SendUnfreeze(const FrozenPlayer& f) {
            if (f.IsHost || !f.Sent || !IsInGame()) return;
            if (IdIn(s_leftIds, f.Id)) return;   // the game already reported them as left: nothing to send to a connection that is gone
            for (auto pc : GetAllPlayerControl()) {   // only when that connection is still in the game
                if (pc == nullptr) continue;
                auto pd = GetPlayerData(pc);
                if (pd == nullptr || pd->fields.Disconnected) continue;
                if (pd->fields.ClientId == f.ClientId && pc->fields.PlayerId == f.Id) { SendOptionsTo(f.ClientId, false); return; }
            }
        }

        void ReleaseFreeze() {
            for (const auto& f : s_frozen) SendUnfreeze(f);
            if (!s_frozen.empty()) LOG_DEBUG(std::format("Shields: {} frozen player(s) released", s_frozen.size()));
            s_frozen.clear();
            s_protSlots.clear();
            s_tpPending.clear();
            s_freezeIgnore.clear();
        }

        // Venting is off while Shields runs a game: an impostor who vents leaves the farm (State.DisableVents boots impostors out of vents).
        bool s_ventsForced = false;
        bool s_ventsBefore = false;
        void VentBlock(bool on) {
            if (on && !s_ventsForced) { s_ventsBefore = State.DisableVents; State.DisableVents = true; s_ventsForced = true; }
            else if (!on && s_ventsForced) { State.DisableVents = s_ventsBefore; s_ventsForced = false; }
        }

        // The "Kill Immunity" of the Players tab (the vent trick, not the angel shields): every player of the game (the impostors too, so a modded
        // impostor cannot kill another one) who is not one of the players being farmed on holds it, so no impostor can kill anybody but the player in its own vent. A player who becomes a
        // target (he gets the angel shield and is teleported to an impostor) loses it first: the impostor has to farm on the shield.
        std::vector<uint8_t> s_immune;
        float s_immuneAt = 0.f;
        bool s_immuneStale = false;                // drain round: a meeting was up, everybody gets the immunity sent again afterwards
        constexpr float kLeaveQuiet = 1.5f;        // seconds after a player left in which no teleport / freeze / immunity packet goes out
        constexpr float kImmuneGap = 0.1f;          // seconds between two grants (every one is a message)

        void ReleaseImmunity() {
            for (auto id : s_immune) {
                auto& v = State.KillImmunePlayers;
                v.erase(std::remove(v.begin(), v.end(), id), v.end());
            }
            s_immune.clear();
            s_immuneStale = false;
        }

        // exceptKey / skipHost: players who do not get it (the victim of the scripted kill, the host until that kill is done)
        void ImmunityTick(const std::vector<Live>& snap, float now, bool targetsKnown, const std::string& exceptKey = std::string(), bool skipHost = false) {
            if (!IsInGame()) return;
            auto wanted = [&](const Live& p) {
                if (p.pd->fields.IsDead || p.pd->fields.Disconnected) return false;
                if ((skipHost && p.isHost) || (!exceptKey.empty() && p.key == exceptKey)) return false;
                if (targetsKnown && IdIn(State.KeepProtectedPlayers, p.pc->fields.PlayerId)) return false;   // impostors hold it too: no modded impostor can kill another one
                return true;
                };
            // taken away: a target now, dead, or gone
            for (auto it = s_immune.begin(); it != s_immune.end();) {
                const Live* lp = nullptr;
                for (const auto& p : snap) if (p.pc->fields.PlayerId == *it) { lp = &p; break; }
                if (lp != nullptr && wanted(*lp)) { ++it; continue; }
                auto& v = State.KillImmunePlayers;
                v.erase(std::remove(v.begin(), v.end(), *it), v.end());
                if (lp != nullptr && !lp->pd->fields.IsDead && !lp->pd->fields.Disconnected) SendKillImmuneToggle(false, lp->pc);
                it = s_immune.erase(it);
            }
            // given: one every kImmuneGap
            if (now - s_immuneAt < kImmuneGap) return;
            for (const auto& p : snap) {
                const uint8_t id = p.pc->fields.PlayerId;
                if (IdIn(s_immune, id) || !wanted(p)) continue;
                if (!p.isHost && !IdIn(State.KillImmunePlayers, id)) State.KillImmunePlayers.push_back(id);   // the list keeps it up after vent / meeting events
                SendKillImmuneToggle(true, p.pc);
                s_immune.push_back(id);
                s_immuneAt = now;
                return;
            }
        }

        void RemoveFromList(uint8_t id) {
            auto& v = State.KeepProtectedPlayers;
            v.erase(std::remove(v.begin(), v.end(), id), v.end());
        }

        void ReleaseTargets() {
            ReleaseFreeze();   // whoever was frozen can move again
            ReleaseImmunity();
            VentBlock(false);
            for (auto id : s_targets) RemoveFromList(id);
            s_targets.clear();
            s_userRemoved.clear();
            s_protectStarted = false;
        }

        // Does the impostor of this slot (its place in the round's impostor list) still farm: in the game, alive, not done?
        bool ImpSlotActive(size_t slot, const std::vector<Live>& snap) {
            if (slot >= s_roundImps.size() || slot >= (size_t)kMaxProtects) return false;
            for (const auto& p : snap) {
                if (p.isHost || p.key != s_roundImps[slot]) continue;
                return !p.pd->fields.IsDead && !KeyIn(s_killedImps, p.key);
            }
            return false;   // left the game (the snapshot leaves out players the game reported as left)
        }

        // Keeps one crewmate in the Give Kill Immunity list per impostor and never more than kMaxProtects. A slot only moves to
        // another player when its player left or died.
        void ProtectTick(const std::vector<Live>& snap) {
            if (!s_protectStarted) {
                s_protectStarted = true;
                State.KeepProtectDelayMs = std::clamp(State.ShieldsProtectDelayMs, 10, 1000);
                LOG_DEBUG(std::format("Shields: Give Kill Immunity starts ({}ms)", State.KeepProtectDelayMs));
            }

            std::vector<const Live*> candidates;
            const Live* host = nullptr;
            int impsAlive = 0;
            auto alive = [](const Live& p) { return !p.pd->fields.IsDead; };
            for (const auto& p : snap) {
                if (p.isHost) { host = &p; continue; }
                if (!alive(p)) continue;
                if (KeyIn(s_roundImps, p.key) || PlayerIsImpostor(p.pd)) { impsAlive++; continue; }
                candidates.push_back(&p);
            }
            // one crewmate per impostor who still farms (an impostor who left, died or is done has no crewmate any more)
            int farming = 0;
            for (size_t i = 0; i < s_roundImps.size() && i < (size_t)kMaxProtects; i++)
                if (ImpSlotActive(i, snap)) farming++;
            const int wanted = (std::min)(kMaxProtects, s_roundImps.empty() ? impsAlive : farming);
            // the host is only a target when the other crewmates cannot cover every impostor (2 or 4 players, ...)
            if (host != nullptr && alive(*host) && (int)candidates.size() < wanted) candidates.push_back(host);
            std::sort(candidates.begin(), candidates.end(), [](const Live* a, const Live* b) { return a->pc->fields.PlayerId < b->pc->fields.PlayerId; });

            // 0. entries of players who are gone (left the game, or died): the game's own cleanup only removes an entry while the player
            //    object still exists, so the entry of somebody who left stayed in the list, kept the slot taken and nobody got protected
            //    in their place. The slot is freed here and goes to the next crewmate below.
            for (auto it = State.KeepProtectedPlayers.begin(); it != State.KeepProtectedPlayers.end();) {
                bool here = false;
                for (const auto& p : snap)
                    if (p.pc->fields.PlayerId == *it && alive(p)) { here = true; break; }
                if (here) ++it;
                else {
                    LOG_DEBUG(std::format("Shields: player {} left / died - taken off Give Kill Immunity", (int)*it));
                    it = State.KeepProtectedPlayers.erase(it);
                }
            }

            // 1. entries of ours that disappeared from the list: the player left / died -> replace, otherwise somebody removed it by hand
            for (auto it = s_targets.begin(); it != s_targets.end();) {
                const uint8_t id = *it;
                if (IdIn(State.KeepProtectedPlayers, id)) { ++it; continue; }
                bool stillHere = false;
                for (const auto& p : snap)
                    if (p.pc->fields.PlayerId == id && alive(p)) { stillHere = true; break; }
                if (stillHere) {
                    s_userRemoved.push_back(id);
                    LOG_DEBUG(std::format("Shields: player {} was taken off Give Kill Immunity by hand - not put back", (int)id));
                }
                it = s_targets.erase(it);
            }

            // 2. too many (an impostor left, or somebody was added by hand): the ones whose impostor is gone go first (their vent has
            //    nobody to farm on them any more), then our newest ones
            while (!s_targets.empty() && ((int)State.KeepProtectedPlayers.size() > kMaxProtects || (int)s_targets.size() > wanted)) {
                size_t drop = s_targets.size() - 1;
                for (size_t k = 0; k < s_targets.size(); k++) {
                    int slot = -1;
                    for (const auto& e : s_protSlots) if (e.Id == s_targets[k]) slot = e.Slot;
                    if (slot >= 0 && !ImpSlotActive((size_t)slot, snap)) { drop = k; break; }
                }
                LOG_DEBUG(std::format("Shields: too many players protected - player {} taken off", (int)s_targets[drop]));
                RemoveFromList(s_targets[drop]);
                s_targets.erase(s_targets.begin() + (std::ptrdiff_t)drop);
            }

            // 3. free slots go to the next crewmate in line (entries added by hand count as taken slots)
            for (const Live* p : candidates) {
                if ((int)State.KeepProtectedPlayers.size() >= wanted) break;
                const uint8_t id = p->pc->fields.PlayerId;
                if (IdIn(State.KeepProtectedPlayers, id) || IdIn(s_userRemoved, id)) continue;
                State.KeepProtectedPlayers.push_back(id);
                s_targets.push_back(id);
            }
        }

        // Teleports and freezes the impostors that still farm and the players on the Give Kill Immunity list (called right after ProtectTick).
        void FreezeTick(const std::vector<Live>& snap, float now) {
            if (!State.ShieldsFreezeFarmers) {
                if (!s_frozen.empty()) ReleaseFreeze();
                return;
            }

            struct Want { const Live* p; int slot; };
            std::vector<Want> want;
            bool slotActive[kMaxProtects] = {};

            // impostors that still farm: the slot is their place in the round's impostor list (stays when others leave)
            for (size_t i = 0; i < s_roundImps.size() && i < (size_t)kMaxProtects; i++) {
                for (const auto& p : snap) {
                    if (p.isHost || p.key != s_roundImps[i]) continue;
                    if (p.pd->fields.IsDead || KeyIn(s_killedImps, p.key)) break;
                    slotActive[i] = true;
                    if (IdIn(s_freezeIgnore, p.pc->fields.PlayerId)) break;   // let go by hand: he keeps his slot but is not teleported / frozen
                    want.push_back({ &p, (int)i });
                    break;
                }
            }

            // protected players: each one joins the first impostor slot that has nobody protected yet
            s_protSlots.erase(std::remove_if(s_protSlots.begin(), s_protSlots.end(), [](const ProtSlot& e) { return !IdIn(State.KeepProtectedPlayers, e.Id); }), s_protSlots.end());
            for (uint8_t id : State.KeepProtectedPlayers) {
                const Live* lp = nullptr;
                for (const auto& p : snap)
                    if (p.pc->fields.PlayerId == id && !p.pd->fields.IsDead) { lp = &p; break; }
                if (lp == nullptr || IdIn(s_freezeIgnore, id)) continue;   // (a player let go by hand stays free)
                int slot = -1;
                for (const auto& e : s_protSlots) if (e.Id == id) slot = e.Slot;
                if (slot >= 0 && !slotActive[slot]) {
                    // his impostor left / died / is done: he joins an impostor who has nobody (his vent has nobody to farm on him)
                    s_protSlots.erase(std::remove_if(s_protSlots.begin(), s_protSlots.end(), [&](const ProtSlot& e) { return e.Id == id; }), s_protSlots.end());
                    LOG_DEBUG(std::format("Shields: the impostor of slot {} is gone - player {} moves to another impostor", slot, (int)id));
                    slot = -1;
                }
                if (slot < 0) {
                    for (int s = 0; s < kMaxProtects && slot < 0; s++) {
                        if (!slotActive[s]) continue;
                        bool used = false;
                        for (const auto& e : s_protSlots) if (e.Slot == s) used = true;
                        if (!used) slot = s;
                    }
                    for (int s = 0; s < kMaxProtects && slot < 0; s++) if (slotActive[s]) slot = s;
                    if (slot < 0) continue;   // no impostor farms any more: nobody to be teleported to
                    s_protSlots.push_back({ id, slot });
                }
                want.push_back({ lp, slot });
            }

            // players that are not wanted any more (killed, left, taken off the list by hand) can move again
            for (auto it = s_frozen.begin(); it != s_frozen.end();) {
                bool wanted = false;
                for (const auto& w : want) if (w.p->pc->fields.PlayerId == it->Id) { wanted = true; break; }
                if (wanted) { ++it; continue; }
                SendUnfreeze(*it);
                it = s_frozen.erase(it);
            }

            // new players (or a player whose slot changed) are teleported and frozen, the others get the freeze again now and then
            // (pending entries of players that are not wanted any more are dropped)
            s_tpPending.erase(std::remove_if(s_tpPending.begin(), s_tpPending.end(), [&](const std::pair<uint8_t, float>& e) {
                for (const auto& w : want) if (w.p->pc->fields.PlayerId == e.first) return false;
                return true; }), s_tpPending.end());
            for (const auto& w : want) {
                const uint8_t id = w.p->pc->fields.PlayerId;
                FrozenPlayer* f = nullptr;
                for (auto& e : s_frozen) if (e.Id == id) { f = &e; break; }
                const int32_t cid = w.p->clientId;
                if (f == nullptr || f->ClientId != cid || f->Slot != w.slot) {
                    // The Give Kill Immunity of a new player starts the moment he is on the list. The teleport waits a moment so the shield is
                    // already on him when he lands next to an impostor (a replacement used to be killed right on arrival, one after the other).
                    float since = now;
                    bool known = false;
                    for (const auto& e : s_tpPending) if (e.first == id) { since = e.second; known = true; break; }
                    if (!known) s_tpPending.emplace_back(id, now);
                    if (now - since < kTpHold) continue;
                    s_tpPending.erase(std::remove_if(s_tpPending.begin(), s_tpPending.end(), [&](const std::pair<uint8_t, float>& e) { return e.first == id; }), s_tpPending.end());
                    if (f == nullptr) { s_frozen.emplace_back(); f = &s_frozen.back(); }
                    f->Id = id;
                    f->ClientId = cid;
                    f->Slot = w.slot;
                    f->IsHost = w.p->isHost;
                    f->Arrived = false;
                    f->TpPending = true;
                    f->TpTries = 0;
                    f->TpAt = f->IsHost ? now : now + kFreezeLead;
                    f->Sent = !f->IsHost && SendOptionsTo(cid, true);
                    f->SentAt = f->Sent ? now : now - kFreezeRefresh + 1.f;   // a packet that could not go out is tried again in a second
                    LOG_DEBUG(std::format("Shields: {} is {} at vent {} (slot {})", w.p->name, f->IsHost ? "teleported" : "teleported and frozen", SlotVent(w.slot), w.slot));
                }
                else if (f->TpPending) {
                    if (now >= f->TpAt) {
                        f->TpPending = false;
                        f->TpTries = 1;
                        f->TpAt = now;
                        TeleportToSlot(*w.p, w.slot);
                    }
                }
                else if (!f->Arrived && f->TpTries <= kTpMaxTries && now - f->TpAt >= kTpCheckAfter && !w.p->pd->fields.Disconnected && !IdIn(s_leftIds, id)) {
                    float vx = 0.f, vy = 0.f;
                    if (VentPosition(SlotVent(w.slot), vx, vy) && w.p->pc != nullptr) {
                        Vector2 pos = PlayerControl_GetTruePosition(w.p->pc, NULL);
                        const float dx = pos.x - vx, dy = pos.y - vy;
                        if (dx * dx + dy * dy <= kTpNearDistance * kTpNearDistance) {
                            f->Arrived = true;
                        }
                        else if (f->TpTries < kTpMaxTries) {
                            f->TpTries++;
                            f->TpAt = now;
                            TeleportToSlot(*w.p, w.slot);
                            LOG_DEBUG(std::format("Shields: {} is not at vent {} yet - teleported again ({}/{})", w.p->name, SlotVent(w.slot), f->TpTries, kTpMaxTries));
                        }
                        else {
                            f->TpTries++;   // gave up (a client that ignores boots from a vent): the freeze alone stays
                            LOG_DEBUG(std::format("Shields: {} did not arrive at vent {} after {} teleports", w.p->name, SlotVent(w.slot), kTpMaxTries));
                        }
                    }
                    else f->TpAt = now;
                }
                if (!f->IsHost && now - f->SentAt >= kFreezeRefresh) {
                    f->Sent = SendOptionsTo(cid, true) || f->Sent;
                    f->SentAt = now;
                }
            }
        }

        // From the moment the round starts until the shields do (kProtectStartDelay after the game has loaded), everybody but the host is frozen where
        // he stands: players with a fast PC load first and would otherwise run off before the teleports. FreezeTick takes the entries over
        // when it starts (the players it wants are teleported, everybody else is let go again). Players who are still loading may miss the
        // first packet, so it goes out again every kEarlyRefresh seconds until then; one packet per kEarlyGap.
        constexpr float kEarlyGap = 0.12f;
        constexpr float kEarlyRefresh = 2.5f;
        constexpr float kEarlyRetry = 0.5f;         // a packet that could not go out (the game's options are not there yet)
        float s_earlyAt = 0.f;

        void EarlyFreezeTick(const std::vector<Live>& snap, float now) {
            if (!State.ShieldsFreezeFarmers || now - s_earlyAt < kEarlyGap) return;
            for (const auto& p : snap) {
                if (p.isHost || p.clientId < 0 || p.pd->fields.IsDead || p.pd->fields.Disconnected) continue;
                const uint8_t id = p.pc->fields.PlayerId;
                if (IdIn(s_freezeIgnore, id)) continue;   // let go by hand
                FrozenPlayer* f = nullptr;
                for (auto& e : s_frozen) if (e.Id == id) { f = &e; break; }
                if (f == nullptr) {
                    s_frozen.emplace_back();
                    f = &s_frozen.back();
                    f->Id = id;
                    f->ClientId = p.clientId;
                    f->Slot = -1;               // no vent yet: FreezeTick gives the players it wants one
                    f->IsHost = false;
                    f->Sent = false;
                    f->SentAt = now - kEarlyRetry;
                }
                else if (f->ClientId != p.clientId) { f->ClientId = p.clientId; f->Sent = false; f->SentAt = now - kEarlyRetry; }
                if (now - f->SentAt < (f->Sent ? kEarlyRefresh : kEarlyRetry)) continue;
                f->Sent = SendOptionsTo(p.clientId, true) || f->Sent;
                f->SentAt = now;
                s_earlyAt = now;
                return;   // one packet per call
            }
        }

        // ---------------------------------------------------------------- Freeze Player / Unfreeze Player (Players tab)
        // The requests come from the GUI thread (FreezePlayer / UnfreezePlayer below) and are done here, on the game's thread, every frame
        // (whether Shields is selected or not). A manual freeze is sent again now and then like the automation's and ends when the player is
        // let go, leaves, or the game is over (every player gets a new connection after a round).
        PlayerControl* FindLivePlayer(uint8_t id, int32_t clientId) {
            for (auto pc : GetAllPlayerControl()) {
                if (pc == nullptr || pc->fields.PlayerId != id) continue;
                auto pd = GetPlayerData(pc);
                if (pd == nullptr || pd->fields.Disconnected || pd->fields.ClientId != clientId) continue;
                return pc;
            }
            return nullptr;
        }

        void ManualFreezeTick(float now) {
            if (s_manual.empty() && s_freezeReqs.empty()) return;
            if (!IsHost() || (!IsInGame() && !IsInLobby()) || *Game::pLocalPlayer == nullptr) {
                s_manual.clear();
                s_freezeReqs.clear();
                return;
            }
            std::vector<FreezeRequest> reqs;
            reqs.swap(s_freezeReqs);
            for (const auto& r : reqs) {
                PlayerControl* pc = FindLivePlayer(r.Id, r.ClientId);
                if (pc == nullptr || pc == *Game::pLocalPlayer) continue;   // the host is never frozen
                s_manual.erase(std::remove_if(s_manual.begin(), s_manual.end(), [&](const ManualFreeze& m) { return m.Id == r.Id; }), s_manual.end());
                if (r.Freeze) {
                    s_freezeIgnore.erase(std::remove(s_freezeIgnore.begin(), s_freezeIgnore.end(), r.Id), s_freezeIgnore.end());
                    ManualFreeze m;
                    m.Id = r.Id;
                    m.ClientId = r.ClientId;
                    m.Sent = SendOptionsTo(r.ClientId, true);
                    m.SentAt = m.Sent ? now : now - kFreezeRefresh + 1.f;   // a packet that could not go out is tried again in a second
                    s_manual.push_back(m);
                    LOG_DEBUG(std::format("Shields: player {} frozen by hand", (int)r.Id));
                }
                else {
                    // let go: whoever froze him (by hand or the automation), the normal options go out and the automation leaves him alone
                    SendOptionsTo(r.ClientId, false);
                    bool byAutomation = false;
                    for (auto it = s_frozen.begin(); it != s_frozen.end();) {
                        if (it->Id == r.Id) { byAutomation = true; it = s_frozen.erase(it); }
                        else ++it;
                    }
                    s_tpPending.erase(std::remove_if(s_tpPending.begin(), s_tpPending.end(), [&](const std::pair<uint8_t, float>& e) { return e.first == r.Id; }), s_tpPending.end());
                    if (byAutomation && !IdIn(s_freezeIgnore, r.Id)) s_freezeIgnore.push_back(r.Id);
                    LOG_DEBUG(std::format("Shields: player {} let go by hand", (int)r.Id));
                }
            }
            for (auto it = s_manual.begin(); it != s_manual.end();) {
                if (FindLivePlayer(it->Id, it->ClientId) == nullptr) { it = s_manual.erase(it); continue; }   // left / new connection
                if (now - it->SentAt >= kFreezeRefresh) {
                    it->Sent = SendOptionsTo(it->ClientId, true) || it->Sent;
                    it->SentAt = now;
                }
                ++it;
            }
        }

        void NewCycle() {
            s_cycle++;
            s_stage = Stage::Farm;
            s_drainStarted = false;
            for (auto& t : s_players) {
                if (t.XpLost) continue;   // a drained player stays flagged until they really leave and rejoin
                t.HadImpostor = false;
                t.ImpThisRound = false;
                t.Armed = false;
                t.Stale = 0;
                t.Best = 0;
                // t.Patched stays: a patched account is not farmed again in this lobby
            }
            LOG_DEBUG(std::format("Shields: cycle {} starts (farm)", s_cycle));
        }

        void ResetLocked() {
            ReleaseTargets();
            s_players.clear();
            s_chat.clear();
            s_nextImps.clear();
            s_roundImps.clear();
            s_roster.clear();
            s_stage = Stage::Farm;
            s_keepAlive = false;
            s_drainStarted = false;
            s_phase = Phase::Idle;
            s_round = 0;
            s_partnerLastRound = -100;
            s_stageMsgSent = false;
            s_cycle = 1;
            s_inRound = false;
            s_wantStart = false;
            s_endSent = false;
            s_meetingRound = false;
            s_stageQueueAt = -1.f;
            s_partnerWaitAnnounced = false;
            s_allowMeeting.store(false); s_drainLock.store(false);
            s_voteMode.store(0);
            s_allowEnd.store(false);
            s_lastRoundFarm = false;
            s_rosterPending = false;
            s_loadedAt = -1.f;
            s_lastRoundSpan = 0.f;
            s_roundImpTotal = 0;
            s_impsGoneSince = -1.f;
            s_killedImps.clear();
            s_killVoided = 0;
            s_roundVoid = false;
            s_meetingNoXp = false;
            s_meetingImpKey.clear();
            s_rateGames.clear();
            s_rateConns.clear();
            s_outSince = -1.f;
            s_chatWaitSince = -1.f;
            s_rejoinHoldUntil = 0.f;
            s_patchHoldUntil = 0.f;
            s_waits.clear();
            s_status = "Idle";
        }

        // A farmed player who leaves for real loses the stored XP, so they count as if they never farmed.
        void ResetXp(Tracked& t, const char* why) {
            LOG_DEBUG(std::format("Shields: {} {} - counted as never farmed", t.Name, why));
            t.HadImpostor = false;
            t.ImpThisRound = false;
            t.Armed = false;
            t.Participated = false;
            t.NeedsCheck = false;
            t.Returned = false;
            t.XpLost = false;
            t.Patched = false;   // a fresh account is not patched (the level is judged again after the next round)
            t.ManualPatched = false;
            t.PatchedFor = -1;
            t.PatchCheck = false;
            t.PatchReturned = false;
            t.SeenInLobby = false;
            t.WentAway = false;
            t.Stale = 0;
            t.UnreadRounds = 0;
            t.Gain = 0;
            t.Best = 0;
            t.Level = 0;   // new baseline when they are back
        }

        // Takes a player out of the list and out of everything that refers to them.
        void EraseTracked(size_t index) {
            const std::string k = s_players[index].Key;
            s_players.erase(s_players.begin() + (std::ptrdiff_t)index);
            auto drop = [&](std::vector<std::string>& v) { v.erase(std::remove(v.begin(), v.end(), k), v.end()); };
            drop(s_roster);
            drop(s_nextImps);
            drop(s_roundImps);
            s_waits.erase(std::remove_if(s_waits.begin(), s_waits.end(), [&](const RejoinWait& w) { return w.Key == k; }), s_waits.end());
            s_chat.erase(std::remove_if(s_chat.begin(), s_chat.end(), [&](const ChatItem& c) { return c.Key == k; }), s_chat.end());
        }

        // Somebody who is not in the lobby when the next round starts did not come back after the last one: out of the list (they show up as a
        // new player if they join again). The quick game that only keeps the lobby open does not count, the waiting goes on after it.
        void PruneAbsent() {
            if (s_keepAlive) return;
            for (size_t i = 0; i < s_players.size();) {
                if (!s_players[i].Present) {
                    LOG_DEBUG(std::format("Shields: {} is not in the lobby for the next round - taken out of the list", s_players[i].Name));
                    EraseTracked(i);
                }
                else i++;
            }
        }

        // Somebody who leaves a running game is only NOTED here (a flag, no list changes, no logs beyond one line: nothing that could hitch the
        // farm). FinishRound judges it: an impostor who left did not get their XP and waits for a turn again. In the list they show as offline.
        void FlagGameLeavers(float now) {
            if (s_loadedAt < 0.f || s_endSent || now - s_loadedAt < kGameLeaveAfter) return;
            bool anyPresent = false;
            for (const auto& t : s_players) if (t.Present) { anyPresent = true; break; }
            if (!anyPresent) return;
            for (auto& t : s_players) {
                if (t.Present || t.LeftInGame || t.AbsentFor < kGameLeaveGone) continue;
                t.LeftInGame = true;
                LOG_DEBUG(std::format("Shields: {} left the game", t.Name));
            }
        }

        // Somebody the game reported as left (AmongUsClient.OnPlayerLeft) is taken out of the list kGameLeaveRemove seconds after they went (they show up
        // as a new player if they join again). Only players who were in THIS game (PlayerId is set), so somebody who is just slow to load is never touched.
        // s_roundImps is kept as it is: the Give Kill Immunity slots are positions in that list.
        constexpr float kGameLeaveRemove = 1.5f;
        void RemoveGameLeavers() {
            if (s_leftIds.empty()) return;
            for (size_t i = 0; i < s_players.size();) {
                const Tracked& t = s_players[i];
                if (!t.Present && t.PlayerId >= 0 && t.AbsentFor >= kGameLeaveRemove && IdIn(s_leftIds, (uint8_t)t.PlayerId)) {
                    LOG_DEBUG(std::format("Shields: {} left the game - taken out of the list", t.Name));
                    const auto imps = s_roundImps;
                    EraseTracked(i);
                    s_roundImps = imps;
                }
                else i++;
            }
        }

        // Keeps the tracked list in step with who is connected right now. Returns true when somebody joined, left or reconnected.
        // A farmed player only counts as "left" when they were settled in this lobby and then vanished from it. Never during a
        // round (players load in slowly, the map spawns them one by one) and never while coming back after a round.
        bool SyncTracked(const std::vector<Live>& snap, float dt, bool inLobby) {
            bool changed = false;
            for (auto& t : s_players) { t.SeenNow = false; if (inLobby) t.PlayerId = -1; }

            for (const auto& p : snap) {
                if (p.isHost) continue;
                Tracked* t = Find(p.key);
                if (t == nullptr) {
                    s_players.emplace_back();
                    t = &s_players.back();
                    t->Key = p.key;
                    t->FirstSeenAt = Now();
                    changed = true;
                }
                t->Name = p.name;
                const bool reappeared = !t->Present || t->Pc != p.pc || t->ClientId != p.clientId;
                if (reappeared) {
                    // Every player gets a new connection after every round (the game rejoins the lobby for them), so a new client id
                    // says nothing. Somebody who was settled in this lobby, was gone from it for a moment and is back went to the menu
                    // and rejoined: that is the leave and rejoin that brings the XP back (also for a drained player).
                    // a patched player who left and came back has a fresh account (the level starts again at 1): waiting for a turn
                    if (t->WentAway && t->Patched) ResetXp(*t, "left and rejoined after being patched");
                    else if (t->WentAway && (t->HadImpostor || t->ImpThisRound) && !t->NeedsCheck)
                        ResetXp(*t, "left and rejoined");
                    t->WentAway = false;
                    t->PresentFor = 0.f;
                    t->ReappearAt = Now();
                    s_rateConns.push_back(Now());
                    t->ReportPc = nullptr;   // a report belongs to one player object: the new one has to deliver its own
                    changed = true;
                    if (t->NeedsCheck) t->Returned = true;   // a new connection after the round = they went through the rejoin
                    if (t->PatchCheck) t->PatchReturned = true;
                }
                t->Present = true;
                t->Pc = p.pc;
                t->ClientId = p.clientId;
                t->PresentFor += dt;
                t->AbsentFor = 0.f;
                t->SeenNow = true;
                t->PlayerId = inLobby ? -1 : (int)p.pc->fields.PlayerId;
                if (inLobby && t->PresentFor >= kLevelSettle) t->SeenInLobby = true;
            }

            for (auto& t : s_players) {
                if (t.SeenNow) continue;
                if (t.Present) {
                    t.Present = false;
                    t.Pc = nullptr;
                    t.PresentFor = 0.f;
                    changed = true;
                }
                t.AbsentFor += dt;
                // gone from the lobby they were settled in (not during the start countdown: the objects go away with the scene)
                if (inLobby && t.SeenInLobby && s_phase != Phase::Countdown && t.AbsentFor >= kGoneAfter) t.WentAway = true;
                if (inLobby && t.SeenInLobby && t.AbsentFor > kLeaveGrace && (t.HadImpostor || t.ImpThisRound) && !t.NeedsCheck)
                    ResetXp(t, "left");
            }
            // a temporary key (friend code not there yet) can leave a duplicate behind once the real key shows up
            for (size_t i = 0; i < s_players.size();) {
                const Tracked& g = s_players[i];
                bool dup = false;
                if (!g.Present && g.ClientId >= 0 && !g.HadImpostor && !g.ImpThisRound && !g.NeedsCheck) {
                    for (const auto& o : s_players)
                        if (&o != &g && o.Present && o.ClientId == g.ClientId) { dup = true; break; }
                }
                if (dup) s_players.erase(s_players.begin() + (std::ptrdiff_t)i);
                else i++;
            }
            if (!inLobby) RemoveGameLeavers();
            return changed;
        }

        // Reads the level of a player who is back after a round and decides what it means.
        void ReadLevel(Tracked& t) {
            t.NeedsCheck = false;
            t.Returned = false;
            t.UnreadRounds = 0;
            auto pd = (t.Pc != nullptr) ? GetPlayerData(t.Pc) : nullptr;
            if (pd == nullptr) return;

            const int lvl = LevelOf(pd);
            const int prev = t.Level;
            t.Gain = (prev > 0) ? lvl - prev : 0;
            t.Level = lvl;
            t.Shown = lvl;

            CheckPatched(t);   // the verdict for a farmed player after the round
            if (t.Patched) {
                // patched accounts are out of the cycle: no XP checks
            }
            else if (t.HadImpostor && t.Armed && !t.ImpThisRound && prev > 0) {
                if (lvl > t.Best) { t.Best = lvl; t.Stale = 0; }
                else t.Stale++;
                LOG_DEBUG(std::format("Shields: {} level {} -> {} (best {}, stale {}/{})", t.Name, prev, lvl, t.Best, t.Stale, kStaleRounds));
                if (t.Stale >= kStaleRounds) {
                    t.XpLost = true;
                    AnnounceDrained(t.Name, t.Key);
                }
            }
            else if (t.HadImpostor && t.Armed && t.Best == 0 && !t.Patched) {
                t.Best = lvl;   // put on "holds XP" by hand while his level was not known: this reading is the baseline
            }

            if (t.ImpThisRound) {
                // their own impostor round: only the baseline moves, the XP checks start with the next round
                t.ImpThisRound = false;
                t.Armed = true;
                t.Stale = 0;
                t.Best = lvl;
            }
        }

        void ProcessChecks(float now) {
            const float giveUp = (std::max)(WaitSeconds(), kMinReturnWait);
            const bool readNow = (now - s_roundEndedAt) >= kReadFallback;   // players that stayed in the lobby never show up as "returned"
            for (auto& t : s_players) {
                UpdateShown(t);
                if (t.Present && t.ReportPc == t.Pc && t.PresentFor >= kReadDelay) {
                    const int fresh = FreshLevel(t);
                    if (fresh > 0) t.Shown = fresh;   // the delivered level, not the one from before the round
                }
                // A level that is back at 1 after it was higher means the account was reset by a rejoin, whether or not the rejoin was
                // noticed. (Only once the game has delivered the level: before that every returning player shows the default level 1.)
                // Not after the player's OWN farm round: a player who rejoined (level back to 1) and then farmed shows level 1 afterwards
                // even though the round gave them XP, so that reading is the new baseline and he counts as farmed (ReadLevel).
                if (t.Present && t.Level > 1 && t.Shown == 1 && !t.ImpThisRound && LevelReady(t, now) &&
                    (t.HadImpostor || t.XpLost || t.NeedsCheck))
                    ResetXp(t, "is back at level 1 (rejoined)");
                if (t.PatchCheck) {
                    // judged once they are back after the round (their level resets then); a player who stays without a new player object
                    // is judged kPatchFallback after the round
                    if (LevelReady(t, now) && (t.PatchReturned || (now - s_roundEndedAt) >= kPatchFallback))
                        CheckPatched(t);
                    else if (!t.Present && t.AbsentFor > giveUp) {
                        t.PatchCheck = false;     // gone for good: a fresh start when they come back
                        t.PatchReturned = false;
                        if (!t.ManualPatched) {
                            t.Patched = false;
                            t.PatchedFor = -1;
                        }
                    }
                }
                if (t.NeedsCheck) {
                    if (LevelReady(t, now) && (t.Returned || readNow))
                        ReadLevel(t);
                    else if (!t.Present && t.AbsentFor > giveUp)
                        ResetXp(t, "did not come back");
                }
                else if (t.Present && t.Level == 0 && t.PresentFor >= kLevelSettle && t.Pc != nullptr) {
                    auto pd = GetPlayerData(t.Pc);
                    if (pd != nullptr) t.Level = LevelOf(pd);   // baseline for the first round
                    if (t.HadImpostor && t.Armed && t.Best == 0) t.Best = t.Level;
                }
            }
        }

        // The turn of a farmer is undone: they did not get any XP and wait for a turn again.
        void VoidFarmTurn(Tracked& t) {
            t.HadImpostor = false;
            t.ImpThisRound = false;
            t.Armed = false;
            t.Stale = 0;
            t.Best = 0;
            t.UnreadRounds = 0;
            t.NeedsCheck = false;
            t.Returned = false;
        }

        // An impostor of a farm round who killed somebody broke the shield. The victim is dead and its protection slot goes to the next
        // crewmate in line (ProtectTick): when there still is a crewmate for every impostor that is left, the killer simply farms on them.
        // Only when there is not (a lobby of 6, three farmers, one kill: two crewmates for three impostors) the killer has nobody to farm
        // on: they are made a ghost (they cannot kill any more) and, when it happened before kKillVoidSeconds, did not farm any XP and wait
        // for a turn again. When every impostor that is left has been made a ghost the round is over.
        void ProcessKills(float now, const std::vector<Live>& snap) {
            std::vector<KillNote> got;
            {
                std::lock_guard<std::mutex> lock(s_killMtx);
                got.swap(s_kills);
            }
            for (const auto& n : got) {
                const Live* killer = nullptr;
                const Live* victim = nullptr;
                for (const auto& p : snap) {
                    if (p.pc == n.killer) killer = &p;
                    if (p.pc == n.victim) victim = &p;
                }
                if (killer == nullptr || killer->isHost || !KeyIn(s_roundImps, killer->key)) continue;   // only impostors of this round
                if (victim != nullptr && KeyIn(s_roundImps, victim->key)) continue;                      // an impostor dying
                if (KeyIn(s_killedImps, killer->key)) continue;                                          // already counted as done

                // who is left: impostors that can still farm, crewmates that can still be farmed on (the victim counts as dead already)
                int impsLeft = 0, crewLeft = 0;
                bool hostAlive = false;
                for (const auto& p : snap) {
                    if (p.pd->fields.IsDead || p.pc == n.victim) continue;
                    if (p.isHost) { hostAlive = true; continue; }
                    if (KeyIn(s_roundImps, p.key) || PlayerIsImpostor(p.pd)) { if (!KeyIn(s_killedImps, p.key)) impsLeft++; }
                    else crewLeft++;
                }
                const int targets = crewLeft + (hostAlive ? 1 : 0);   // the host is a target when the others cannot cover every impostor
                const float played = (std::max)(0.f, now - s_loadedAt);
                const std::string victimName = victim != nullptr ? victim->name : std::string("somebody");
                if (targets >= impsLeft) {
                    LOG_DEBUG(std::format("Shields: {} killed {} {:.0f}s into the round - {} crewmate(s) left for {} impostor(s): the farming goes on", killer->name, victimName, played, targets, impsLeft));
                    continue;
                }
                s_killedImps.push_back(killer->key);
                const bool voided = played < kKillVoidSeconds;
                if (voided) {
                    s_killVoided++;
                    if (Tracked* t = Find(killer->key)) VoidFarmTurn(*t);
                }
                LOG_DEBUG(std::format("Shields: {} killed {} {:.0f}s into the round and has nobody left to farm on ({} crewmate(s) for {} impostor(s)) - counts as done{}",
                    killer->name, victimName, played, targets, impsLeft, voided ? ", waits for a turn again (no XP)" : ", keeps the XP"));
                // nothing is sent for them (no ghost): they only stop counting as a farmer, the round ends when nobody else is left

            }
        }

        void FinishRound(float now) {
            const bool endWasSent = s_endSent;   // the round was ended by Shields (its timer) and not by hand
            const bool meetingRoundWas = s_meetingRound;
            const bool ejectWasSent = s_ejectSent;   // the vote / overrule of a meeting drain round went out
            s_lastRoundSpan = (std::min)(300.f, (std::max)(0.f, now - s_roundStartedAt));
            s_inRound = false;
            s_endSent = false;
            s_meetingRound = false;
            s_stageQueueAt = -1.f;
            s_partnerWaitAnnounced = false;
            s_stepId.store((int)kStepNone);
            s_meetingImpKey.clear();   // the next meeting drain round gets a new random impostor
            s_allowMeeting.store(false); s_drainLock.store(false);
            s_voteMode.store(0);
            s_allowEnd.store(false);
            s_lastChangeAt = now;
            s_wantStart = false;
            s_phase = Phase::WaitingForPlayers;
            ReleaseTargets();
            if (s_keepAlive) {
                // A quick game that only kept the lobby open (its timer was nearly out): nothing of the cycle changes - nobody is judged, the
                // roster, the discussion time and the rejoin waits go on as before, only the lobby timer has been reset.
                for (auto& t : s_players) t.Participated = false;
                s_keepAlive = false;
                s_stage = s_keepAliveStage;
                LOG_DEBUG("Shields: the keep-alive game is over - waiting goes on");
                return;
            }
            s_roundEndedAt = now;
            s_lastRoundFarm = (s_stage == Stage::Farm);
            // A round that was ended sooner than kMinFarmSeconds after the game had loaded (a farm round: or its Round Length, when that is
            // shorter) gave nobody any XP: nobody's level is checked after it (the level cannot have changed), and the players who were
            // impostors in a farm round did not farm and wait for a turn again. A meeting drain round is the exception: the drain is
            // detected after it however short it was.
            bool shortRound = false;
            if (meetingRoundWas && (!ejectWasSent || s_loadedAt < 0.f)) {
                // A meeting drain round in which the impostor was never voted out (the game never loaded - a black screen, the meeting did not
                // open, or it was ended by hand first): nothing was drained, nobody is judged, the drain is simply tried again.
                shortRound = true;
                LOG_INFO(std::format("Shields: the drain round ended without a meeting vote ({}) - nobody is judged, the drain is tried again", s_loadedAt < 0.f ? "the game never loaded" : "the meeting never happened"));
            }
            if (meetingRoundWas && ejectWasSent && s_loadedAt >= 0.f) {
                // A meeting drain round only counts when the server paid XP for it. The game pays nothing for a game that was too short
                // (the XP screen does not even show), and nobody's XP was drained then: nobody is judged for the round.
                const int paid = s_lastGrant.load();
                const float fromStart = (std::max)(0.f, s_lastGameTick - s_roundStartedAt);
                const bool noXp = paid >= 0 ? (paid == 0) : (fromStart + 0.5f < kMinFarmSeconds);
                if (noXp) {
                    shortRound = true;
                    s_meetingNoXp = true;
                    LOG_INFO(std::format("Shields: the meeting drain round paid no XP ({}, {:.0f}s long) - nobody is judged for it; the next drain rounds are timed ones",
                        paid >= 0 ? "the server granted 0" : "too short", fromStart));
                }
            }
            if (!meetingRoundWas) {
                const float endAt = endWasSent ? s_endSentAt : s_lastGameTick;
                const float played = s_loadedAt >= 0.f ? (std::max)(0.f, endAt - s_loadedAt) : 0.f;
                const float needed = s_lastRoundFarm ? (std::min)(kMinFarmSeconds, (std::max)(State.AutoEndTimer, 1.f)) : kMinFarmSeconds;
                shortRound = s_roundVoid || played + 0.5f < needed;
                if (shortRound && !s_roundVoid)
                    LOG_DEBUG(std::format("Shields: the {} round lasted {:.1f}s (less than {:.0f}s) - nobody got XP, no levels are checked{}", s_lastRoundFarm ? "farm" : "drain", played, needed,
                        s_lastRoundFarm ? ", the impostors wait for a turn again" : ""));
            }
            s_rosterPending = s_lastRoundFarm && State.ShieldsAnnounce;
            s_roster.clear();
            for (auto& t : s_players)
                if (t.Participated) s_roster.push_back(t.Key);   // the same players have to be back before the next round
            for (auto& t : s_players) {
                if (!t.Participated) continue;
                t.Participated = false;
                t.PatchCheck = true;            // everybody who played is judged for the patch once they are back
                t.PatchReturned = false;
                const bool leftMid = t.LeftInGame;
                t.LeftInGame = false;
                if (leftMid && s_lastRoundFarm && t.ImpThisRound)
                    LOG_DEBUG(std::format("Shields: {} left the game as an impostor - no XP for this turn, waits for a turn again", t.Name));
                if (shortRound || (leftMid && s_lastRoundFarm && t.ImpThisRound)) {
                    if (t.ImpThisRound) {
                        // no XP for this turn: a player who had not farmed before is waiting for a turn again
                        t.HadImpostor = false;
                        t.ImpThisRound = false;
                        t.Armed = false;
                        t.Stale = 0;
                        t.Best = 0;
                        t.UnreadRounds = 0;
                        t.NeedsCheck = false;
                        t.Returned = false;
                    }
                    continue;                   // nobody's XP is checked after a round that gave none
                }
                if (!t.HadImpostor) continue;   // only players who farmed are tracked
                if (t.XpLost || t.Patched) continue;   // drained / patched players are out of the cycle: the host does not wait for them
                t.NeedsCheck = true;
                t.Returned = false;
                if (++t.UnreadRounds >= kMaxUnreadRounds) {
                    // the level could not be read for several rounds in a row: do not drain forever
                    t.NeedsCheck = false;
                    t.XpLost = true;
                    LOG_DEBUG(std::format("Shields: {} could not be read for {} rounds - counted as drained", t.Name, t.UnreadRounds));
                    AnnounceDrained(t.Name, t.Key);
                }
            }
            LOG_DEBUG(std::format("Shields: round {} finished ({}), waiting for everybody to rejoin", s_round, s_lastRoundFarm ? "farm" : "drain"));
        }

        // A drain round that ends with a meeting: somebody has to be the impostor, the host is the simplest choice (he is the one who calls
        // the meeting and votes himself out, nobody else is touched). Only with 3 or more players in the lobby (the host as the impostor and at least 2 crewmates, so the game does not end on its
        // own before the vote): then the game ends by itself after the vote (Disable Game Ending is let off for that round). With fewer the round stays a timed one: the game is kept
        // alive (nothing ends it) and the timer ends it, as before. The round that only keeps an empty lobby alive is a timed one too.
        bool WantsMeetingDrain(size_t lobbySize) {
            return s_stage == Stage::Drain && !s_keepAlive && !s_meetingNoXp && State.ShieldsDrainMode == 0 && (int)lobbySize >= kMeetingMinPlayers;
        }

        // The impostor of a meeting drain round: a random player who holds XP (somebody else who is there when nobody does, the host when
        // nobody else is). Kept once chosen, as long as that player is still in the lobby.
        std::string PickMeetingImp(const std::vector<Live>& snap) {
            std::string hostKey;
            std::vector<std::string> holders, others;
            for (const auto& p : snap) {
                if (p.isHost) { hostKey = p.key; continue; }
                const Tracked* t = Find(p.key);
                if (t == nullptr) continue;
                (InDrainSet(*t) ? holders : others).push_back(p.key);
            }
            auto& pool = !holders.empty() ? holders : others;
            if (pool.empty()) return hostKey;
            std::sort(pool.begin(), pool.end());
            // The pick is only kept while the players to pick from stay the same. Players come back one by one after a round: a pick kept from
            // the first frame was always one of the fastest to rejoin, so everybody who holds XP has to be in the draw.
            if (!s_meetingImpKey.empty() && pool == s_meetingPool) return s_meetingImpKey;
            s_meetingPool = pool;
            const std::string pick = pool[std::uniform_int_distribution<size_t>(0, pool.size() - 1)(Rng())];
            const Tracked* t = Find(pick);
            LOG_DEBUG(std::format("Shields: drain impostor drawn at random: {} (1 of {})", t != nullptr ? t->Name : pick, pool.size()));
            return pick;
        }

        void ApplyRoles(const std::vector<Live>& snap) {
            State.assignedRolesPlayer.fill(nullptr);
            State.assignedRoles.fill(RoleType::Random);
            const bool meetingDrain = WantsMeetingDrain(snap.size());
            s_nextMeeting = meetingDrain;
            if (meetingDrain) s_meetingImpKey = PickMeetingImp(snap); else s_meetingImpKey.clear();
            for (const auto& p : snap) {
                const size_t id = p.pc->fields.PlayerId;
                if (id >= State.assignedRoles.size()) continue;
                const bool imp = meetingDrain ? (p.key == s_meetingImpKey) : (!p.isHost && KeyIn(s_nextImps, p.key));
                State.assignedRolesPlayer[id] = p.pc;
                State.assignedRoles[id] = imp ? RoleType::Impostor : RoleType::Crewmate;
            }
        }

        // How many impostors a full round has. Every impostor needs a crewmate of its own to farm XP on (two impostors cannot farm on one
        // player), so there are never more impostors than crewmates: half the lobby, host included, rounded down, at most 4 (the setting,
        // never above the protect limit). Lobby of 2 or 3: 1, of 4 or 5: 2, of 6 or 7: 3, of 8 or more: 4.
        int FullRoundImps(int total) {
            return (std::min)(std::clamp(State.ShieldsMaxImpostors, 1, kMaxProtects), (std::max)(1, total / 2));
        }

        // Only players who have not had their turn yet in this cycle are picked; everybody else is a crewmate.
        void PickImps(int total) {
            s_nextImps.clear();
            std::vector<Tracked*> pending;
            for (auto& t : s_players)
                if (t.Present && CanFarm(t) && t.QueueImp) pending.push_back(&t);   // queued by hand: they take their slots first
            for (auto& t : s_players)
                if (t.Present && CanFarm(t) && !t.QueueImp) pending.push_back(&t);
            const int k = (std::min)((int)pending.size(), FullRoundImps(total));
            for (int i = 0; i < k; i++) s_nextImps.push_back(pending[i]->Key);
        }

        // Why the round cannot start yet ("" = nothing is in the way).
        std::string HoldReason(float now, bool stable) {
            // The timed waits run side by side: with each other, with Wait For Players (all counted from the end of the round) and with the
            // Stage Queued lead, so one of them only holds the round here while it has more than kStageQueueLead seconds left.
            const float gap = (float)std::clamp(State.ShieldsRoundGap, 5, 300);
            const float talkUntil = s_lastRoundFarm ? s_roundEndedAt + gap : 0.f;
            s_timedHoldEnd = (std::max)({ talkUntil, s_rejoinHoldUntil, s_patchHoldUntil, s_rosterDeadline });
            if (PatchedMessagePending()) return "Telling the lobby about a patched player";
            if (s_patchHoldUntil - now > kStageQueueLead) return std::format("Waiting {}s because a player is patched", (int)std::ceil(s_patchHoldUntil - now));
            if (s_lastRoundFarm) {
                if (s_rosterPending) return "Sending the XP list soon";
                if (talkUntil - now > kStageQueueLead) return std::format("Discussion time: next round in {}s", (int)std::ceil(talkUntil - now));
            }
            // somebody drained: the message goes out, then the lobby waits the Rejoin After Drain time (also between drain rounds)
            if (DrainedMessagePending()) return "Telling drained players when they may rejoin";
            if (s_rejoinHoldUntil - now > kStageQueueLead) return std::format("Waiting {}s for drained players to rejoin", (int)std::ceil(s_rejoinHoldUntil - now));
            // a message that is still queued goes out before the next round (the Stage Queued one does not hold its own countdown up)
            for (const auto& c : s_chat)
                if (!c.Stage) return "Sending chat messages";
            // Once the Stage Queued countdown runs, a join / leave must not start it over (the message is already out): the level check of
            // somebody who just joined no longer holds the round, they are simply not picked (CanFarm / NeedsCheck are handled at the next round).
            if (s_stageQueueAt < 0.f && ChecksPending(now)) return "Checking levels after the last round";
            if (!stable) return "Lobby is still changing";
            return "";
        }

        // Seconds the lobby has left. The menu's timer starts again when the lobby is back after a game, the server may have restarted its own when
        // the game started: the length of the last round is taken off so the quick game is played early rather than late.
        float LobbyLeft() {
            return State.LobbyTimer - s_lastRoundSpan;
        }

        // Decides what the lobby is waiting for and, when everything is in place, asks LobbyTick to press start.
        float RoundLimit() {
            if (s_stage == Stage::Farm) return (std::max)(State.AutoEndTimer, 1.f);
            if (s_keepAlive) return 0.f;
            return (std::clamp)(State.ShieldsDrainTimer, kMinDrainSeconds, 600.f);
        }

        // Named chat heads-up for the "draining first" wait below: the player(s) already waiting to farm are told why, and
        // how many more are needed to pair up with, instead of just sitting there with no idea what is going on. Sent once
        // per wait (EvaluateStartInner resets the flag once the wait is no longer the reason the round is held).
        void AnnouncePartnerWait(const std::vector<std::string>& names, int need) {
            if (names.empty() || need <= 0) return;
            std::string who;
            for (const auto& n : names) { if (!who.empty()) who += ", "; who += n; }
            const bool plural = names.size() > 1;
            AnnounceStage(CutChat(std::format("{} {} {} to wait for {} more Player{} to farm XP to avoid high amount of Farm Rounds.",
                plural ? "Players" : "Player", who, plural ? "need" : "needs", need, need > 1 ? "s" : "")));
        }

        // ~10s before a round starts (see EvaluateStart, which holds the start open that long), a short chat heads-up on what is
        // queued: players kept asking what a mid-drain meeting was and why one player sat out of a farm round.
        void AnnounceStageQueued(const std::vector<Live>& snap) {
            if (s_stageMsgSent) return;
            s_stageMsgSent = true;
            if (s_stage == Stage::Farm) {
                std::string who;
                for (const auto& key : s_nextImps) {
                    const Tracked* t = Find(key);
                    if (!who.empty()) who += ", ";
                    who += (t != nullptr ? t->Name : key);
                }
                AnnounceStage(CutChat(std::format("Stage Queued: Farm.\n\nQueued Impostors : {}", who)));
            }
            else if (WantsMeetingDrain(snap.size())) {
                AnnounceStage(std::format("Stage Queued: Drain.\nMeetings: {}", (std::clamp)(State.ShieldsDrainMeetings, 1, 6)));
            }
            else {
                // a timed drain (no scripted meeting): the Drain Length setting is how long it runs, same value RoundLimit() uses
                AnnounceStage(std::format("Stage Queued: Drain.\nDrain Timer: {}s", (int)(std::clamp)(State.ShieldsDrainTimer, kMinDrainSeconds, 600.f)));
            }
            // A waiting player who has no partner yet: told right behind the stage message (the chat's fast gap is 1s), and only every
            // kPartnerMsgEvery rounds so it does not turn into spam. s_partnerNeed is refreshed by EvaluateStartInner on this very pass.
            if (s_stage == Stage::Drain && s_partnerNeed > 0 && (s_round - s_partnerLastRound) >= kPartnerMsgEvery) {
                s_partnerLastRound = s_round;
                AnnouncePartnerWait(s_partnerNames, s_partnerNeed);
            }
        }

        void EvaluateStartInner(float now, const std::vector<Live>& snap) {
            s_wantStart = false;
            if (s_keepAlive) { s_keepAlive = false; s_stage = s_keepAliveStage; }   // decided again below (a player may have joined)

            int presentNonHost = 0;
            for (const auto& p : snap)
                if (!p.isHost) presentNonHost++;
            const int total = presentNonHost + 1;
            // Once the Stage Queued countdown runs, a join / leave does not make the lobby "unsettled" again: the message is out, the
            // countdown is not started over and nothing is sent twice.
            const bool stable = s_stageQueueAt >= 0.f || (now - s_lastChangeAt) >= State.ShieldsLobbySettle;

            // Everybody who played the last round has to be back (up to the Auto Start timer), so a lobby of 6 starts again with the
            // same 6. Drained players are expected to leave, they are not waited for.
            int required = 0, back = 0;
            for (const auto& key : s_roster) {
                const Tracked* rt = Find(key);
                if (rt == nullptr || rt->XpLost || rt->Patched) continue;
                required++;
                if (rt->Present) back++;
            }
            // Wait For Players counts from the moment the host is back in the lobby (FinishRound runs when inLobby). Its last
            // kStageQueueLead seconds run side by side with the Stage Queued lead, like the discussion timer: the message goes out when 5s
            // are left and the round starts when the timer is over (s_rosterDeadline joins s_timedHoldEnd in HoldReason).
            const float rosterLeft = WaitSeconds() - (now - s_roundEndedAt);
            const bool rosterMissing = back < required && rosterLeft > 0.f;
            const bool rosterWait = rosterMissing && rosterLeft > kStageQueueLead && s_stageQueueAt < 0.f;
            s_rosterDeadline = (rosterMissing && rosterLeft <= kStageQueueLead) ? s_roundEndedAt + WaitSeconds() : 0.f;

            if (presentNonHost == 0) {
                s_nextImps.clear();
                // Alone in the lobby: the lobby closes after 10 minutes without a game. When the timer is nearly down a quick round is
                // played (it ends the moment the game has loaded) and the lobby timer starts again, so the lobby stays open for friends
                // who join later.
                if (LobbyLeft() <= kKeepAliveAt && (stable || LobbyLeft() <= kKeepAliveUrgent)) {
                    s_keepAliveStage = s_stage;
                    s_keepAlive = true;
                    s_stage = Stage::Drain;
                    s_status = "Alone in the lobby: playing a quick game to keep it open";
                    s_wantStart = true;
                    return;
                }
                const int left = (std::max)(0, (int)LobbyLeft() - (int)kKeepAliveAt);
                s_status = std::format("Waiting for a player to join (keeps the lobby open in {}:{:02})", left / 60, left % 60);
                return;
            }

            // Decided before anything else: while part of the last round's lobby is still missing, the players who are back must
            // not be mistaken for "everybody" (that would end the farm stage / start a round too early).
            if (rosterWait) {
                if (s_stage == Stage::Farm) PickImps(total); else s_nextImps.clear();
                s_status = std::format("Waiting for the same players to rejoin ({}/{}): {}s left", back, required, (std::max)(0, (int)std::ceil(WaitSeconds() - (now - s_roundEndedAt))));
                return;
            }

            // The lobby size for the decisions below counts players who are only gone for a moment (a drained player who left and is
            // about to rejoin), so a lobby of 5 does not shrink to 4 for as long as somebody is rejoining.
            const float giveUp = (std::max)(WaitSeconds(), kMinReturnWait);
            int lobbySize = total;
            for (const auto& t : s_players)
                if (!t.Present && !t.Patched && t.AbsentFor < giveUp && (t.HadImpostor || t.XpLost || t.NeedsCheck)) lobbySize++;
            const int ideal = FullRoundImps(lobbySize);
            // Once the drain has started, players who come back after draining (or join late) are not farmed alone: the round waits
            // until there are two of them (while somebody still holds XP who can drain) so they farm together.
            // In a small lobby (4 players or fewer, you included) there is no waiting for a partner: a single player waiting for a turn
            // is farmed alone (1 impostor) instead of draining the players who hold XP first.
            const int groupMin = lobbySize <= kSmallLobby ? 1 : (std::min)(ideal, lobbySize >= kBigLobby ? 3 : 2);
            int drainCount = 0, presentDrained = 0, pendingCount = 0, awaiting = 0, queuedCount = 0;
            std::vector<std::string> pendingNames;   // present, no XP yet: who AnnouncePartnerWait names below if they have to wait for a partner
            for (const auto& t : s_players) {
                if (InDrainSet(t)) drainCount++;
                if (t.Present && t.XpLost) presentDrained++;
                if (t.Present && CanFarm(t)) { pendingCount++; pendingNames.push_back(t.Name); }
                if (t.Present && CanFarm(t) && t.QueueImp) queuedCount++;
                if (!t.Present && CanFarm(t) && t.AbsentFor < giveUp) awaiting++;   // has not farmed yet and is only just gone (rejoining)
            }

            // Force Drain: the players who hold XP are drained first, whoever is waiting for a turn (queued impostors included) has to wait
            const bool forceDrain = State.ShieldsForceDrain;

            // Somebody waits for a turn but has no partner yet and the drain goes first: remembered here, announced by AnnounceStageQueued
            // (one second after the stage message, every kPartnerMsgEvery rounds). Not with Force Drain: there nobody waits for a partner.
            s_partnerNeed = 0;
            s_partnerNames.clear();
            if (!forceDrain && pendingCount > 0 && pendingCount < groupMin && drainCount > 0 && queuedCount == 0) {
                s_partnerNeed = groupMin - pendingCount;
                s_partnerNames = pendingNames;
            }

            if (s_stage == Stage::Farm) {
                if (forceDrain && drainCount > 0) {
                    s_nextImps.clear();
                    s_stage = Stage::Drain;
                    s_drainStarted = true;
                    LOG_DEBUG(std::format("Shields: Force Drain - draining {} player(s) first, {} waiting for a turn", drainCount, pendingCount));
                    s_status = "Force Drain: draining the players who hold XP first";
                    return;
                }
                if (pendingCount == 0) {
                    s_nextImps.clear();
                    if (awaiting > 0) {
                        // a player who has not had a turn yet and is only rejoining is waited for
                        s_status = std::format("Waiting for {} player{} to rejoin before the drain", awaiting, awaiting == 1 ? "" : "s");
                        return;
                    }
                    if (drainCount > 0) {
                        s_stage = Stage::Drain;
                        s_drainStarted = true;
                        std::string who;
                        for (const auto& t : s_players) {
                            if (!who.empty()) who += ", ";
                            who += t.Name + (t.Present ? "" : " (offline)") + (t.Patched ? " [patched]" : t.XpLost ? " [drained]" : t.HadImpostor ? " [farmed]" : " [no turn]");
                        }
                        LOG_DEBUG(std::format("Shields: everybody had their turn - draining {} player(s) | {}", drainCount, who));
                        s_status = "Everybody farmed - starting the drain";
                    }
                    else if (presentDrained > 0) s_status = "Waiting for drained players to leave and rejoin";
                    else s_status = "No players left to farm";
                    return;
                }

                // Never a lone impostor in a lobby of 5 or more (it would take too long: a lobby of 5-8 needs two players waiting for a
                // turn, 9 or more three), whether that is the first pass or later: while somebody holds XP the round that would be too small
                // is a drain round first, so a drained player comes back and they farm together. The host does not wait for more players
                // to JOIN: the round starts with the lobby as it is, the impostors being as many as fit (half the lobby, at most Max
                // Impostors: 2 in a lobby of 4, 3 in 6, 4 in 8). With nobody to drain the players who are there are farmed as they are.
                if (pendingCount < groupMin && drainCount > 0 && queuedCount == 0) {
                    s_nextImps.clear();
                    s_stage = Stage::Drain;
                    s_drainStarted = true;
                    LOG_DEBUG(std::format("Shields: {} player(s) waiting for a turn, {} needed - draining first", pendingCount, groupMin));
                    s_status = std::format("Draining first: waiting for {} more player(s) to drain", groupMin - pendingCount);
                    return;
                }
                s_partnerWaitAnnounced = false;

                PickImps(total);
                const std::string hold = HoldReason(now, stable);
                if (!hold.empty()) { s_status = hold; return; }
                s_status = std::format("Starting farm round ({} impostor{})", s_nextImps.size(), s_nextImps.size() == 1 ? "" : "s");
                s_wantStart = true;
                return;
            }

            // ---- drain stage (nobody is impostor)
            s_nextImps.clear();
            if ((!forceDrain || drainCount == 0) && (pendingCount >= groupMin || queuedCount > 0 || (pendingCount > 0 && drainCount == 0))) {
                // enough players are waiting for a turn (drained players came back), or nobody holds XP any more: farm again, with as
                // many impostors as fit
                s_stage = Stage::Farm;
                LOG_DEBUG(std::format("Shields: {} player(s) are waiting for a turn ({} impostor slot(s)) - back to the farm stage", pendingCount, ideal));
                s_status = "Enough players are waiting for a turn - back to the farm stage";
                return;
            }
            std::vector<Tracked*> holders;
            for (auto& t : s_players)
                if (InDrainSet(t)) holders.push_back(&t);
            if (holders.empty()) {
                LOG_DEBUG("Shields: nobody is left to drain - next cycle");
                NewCycle();
                s_status = "Drain finished - new cycle";
                return;
            }

            int backHolders = 0;
            for (auto* t : holders)
                if (t->Present && t->PresentFor >= kLevelSettle && !t->NeedsCheck) backHolders++;
            if (backHolders < (int)holders.size()) {
                s_status = std::format("Waiting for XP holders to rejoin ({}/{})", backHolders, holders.size());
                return;
            }
            const std::string hold = HoldReason(now, stable);
            if (!hold.empty()) { s_status = hold; return; }
            s_status = std::format("Starting quick round ({} player{})", holders.size(), holders.size() == 1 ? "" : "s");
            s_wantStart = true;
        }

        // Whatever the lobby is waiting for (a drained player who does not come back, a hold, a rejoin wait): when the lobby timer is
        // nearly out and no round is about to start, a quick game is played, which resets the timer, and the waiting goes on afterwards.
        void EvaluateStart(float now, const std::vector<Live>& snap) {
            EvaluateStartInner(now, snap);
            // A normal round start (not the lobby-saver quick game, which must not be delayed) waits kStageQueueLead seconds so
            // "Stage Queued" is actually seen before players are dropped into the round, instead of right as it begins.
            if (s_wantStart && !s_keepAlive) {
                s_stageNotReadySince = -1.f;
                if (s_stageQueueAt < 0.f) {
                    s_stageQueueAt = now;
                    s_stageAnnounced = s_stage;
                    AnnounceStageQueued(snap);
                }
                else if (s_stage != s_stageAnnounced) {
                    // the queued stage changed mid-hold (e.g. a drain round that was about to start turns into a farm round once
                    // enough players show up): the message is corrected in place, the countdown is not restarted - a stage flip
                    // must not cost a second full wait stacked on top of the one already running.
                    s_stageAnnounced = s_stage;
                    AnnounceStageQueued(snap);
                }
                const float left = (std::max)(kStageQueueLead - (now - s_stageQueueAt), s_timedHoldEnd - now);
                if (left > 0.f) {
                    s_wantStart = false;
                    s_status = std::format("Starting in {}s", (int)std::ceil(left));
                    return;
                }
                s_stageQueueAt = -1.f;   // the hold is over - this round's s_wantStart passes through below
            }
            else {
                // A single tick where EvaluateStartInner flips the stage and has not yet re-evaluated the new stage as ready
                // looks identical to "not ready" here; cancelling the hold on that one tick is what caused the stacked waits
                // above, so a hold is only cancelled once this has been a real, standing wait, not a one-tick blip.
                if (s_stageNotReadySince < 0.f) s_stageNotReadySince = now;
                else if (now - s_stageNotReadySince > 0.5f) { s_stageQueueAt = -1.f; s_stageNotReadySince = -1.f; }
            }
            if (s_wantStart || s_keepAlive) return;
            const float left = LobbyLeft();
            if (left > kKeepAliveAt) {
                const int l = (std::max)(0, (int)left - (int)kKeepAliveAt);
                s_status += std::format("  [lobby saver in {}:{:02}]", l / 60, l % 60);
                return;
            }
            if (left > kKeepAliveUrgent && (now - s_lastChangeAt) < State.ShieldsLobbySettle) return;
            s_keepAliveStage = s_stage;
            s_keepAlive = true;
            s_stage = Stage::Drain;
            s_nextImps.clear();
            s_wantStart = true;
            LOG_DEBUG(std::format("Shields: the lobby timer is at {}s ({}s counting the last round) while waiting - playing a quick game to keep the lobby open", (int)State.LobbyTimer, (int)LobbyLeft()));
            s_status = "The lobby timer is nearly out: playing a quick game to keep it open";
        }

        // The rejoin / patched hold lasts the full time unless the players it waits for are back sooner: as soon as every one of them
        // has left and is back in the lobby (a drained player whose XP flag was reset by the rejoin counts as well) the hold is over.
        void UpdateWaits(float now) {
            if (s_waits.empty()) return;
            if (now >= (std::max)(s_rejoinHoldUntil, s_patchHoldUntil) && !DrainedMessagePending() && !PatchedMessagePending()) {
                s_waits.clear();
                return;
            }
            bool freed = false;
            for (size_t i = 0; i < s_waits.size();) {
                RejoinWait& w = s_waits[i];
                const Tracked* t = Find(w.Key);
                const bool here = t != nullptr && t->Present;
                if (!here) w.SawAbsent = true;
                const bool settled = here && t->PresentFor >= kLevelSettle;
                if (settled && (w.SawAbsent || (w.Drained && !t->XpLost))) {
                    LOG_DEBUG(std::format("Shields: {} is back - not waiting for them any more", t->Name));
                    s_waits.erase(s_waits.begin() + (std::ptrdiff_t)i);
                    freed = true;
                }
                else i++;
            }
            if (freed && s_waits.empty()) {
                s_rejoinHoldUntil = (std::min)(s_rejoinHoldUntil, now);
                s_patchHoldUntil = (std::min)(s_patchHoldUntil, now);
            }
        }

        void FlushHoldsWithoutChat(float now) {
            for (const auto& c : s_chat) {
                if (c.RejoinIn >= 0) s_rejoinHoldUntil = (std::max)(s_rejoinHoldUntil, now + (float)c.RejoinIn);
                if (c.HoldFor >= 0) s_patchHoldUntil = (std::max)(s_patchHoldUntil, now + (float)c.HoldFor);
                if (c.RejoinIn >= 0 || c.HoldFor >= 0) AddWait(c.Key, c.HoldFor < 0);
            }
            s_chat.clear();
        }

        // Sends one queued message at a time. A message is never thrown away just because the game's own chat cooldown is still
        // running (it is right after coming back to the lobby): it waits for it. Only a chat that stays unavailable for
        // kChatStuckGiveUp seconds is given up on, so the automation cannot hang on it.
        // A drained / patched message is about one player: it goes out kMsgAfterJoin after that player is in the lobby, so they actually
        // see it (right after a round the host is back long before the others). It is dropped when the player is gone for good, or when
        // the XP flag of a drained player is already reset (they left and rejoined: nothing to tell them).
        void PumpChat(float now) {
            if (s_chat.empty()) { s_chatWaitSince = -1.f; return; }
            if (!State.ShieldsAnnounce) { FlushHoldsWithoutChat(now); return; }
            if (!IsInLobby() || *Game::pLocalPlayer == nullptr) return;

            int pick = -1;
            for (size_t i = 0; i < s_chat.size();) {
                const ChatItem& c = s_chat[i];
                if (!c.Key.empty() && (c.RejoinIn >= 0 || c.HoldFor >= 0)) {
                    const Tracked* t = Find(c.Key);
                    if (t == nullptr || (c.HoldFor < 0 && !t->XpLost)) {
                        s_chat.erase(s_chat.begin() + (std::ptrdiff_t)i);   // gone, or already back with a reset account
                        continue;
                    }
                    if (!t->Present && now - c.QueuedAt > kMsgPlayerWait) {
                        LOG_DEBUG(std::format("Shields: {} did not come back - message dropped", t->Name));
                        s_chat.erase(s_chat.begin() + (std::ptrdiff_t)i);
                        continue;
                    }
                    if (!t->Present || t->PresentFor < kMsgAfterJoin) { i++; continue; }   // not in the lobby yet
                }
                pick = (int)i;
                break;
            }
            if (pick < 0) { s_chatWaitSince = -1.f; return; }   // everything queued is waiting for its player

            if (s_chatWaitSince < 0.f) s_chatWaitSince = now;
            if (now - s_chatWaitSince > kChatStuckGiveUp) {
                LOG_INFO("Shields: the chat was not available, queued messages dropped");
                FlushHoldsWithoutChat(now);
                s_chatWaitSince = -1.f;
                return;
            }
            // RpcSendChat silently drops the message while the game's own cooldown runs
            if (State.ChatCooldown < 3.f) return;
            if (now - s_lastChat < (s_chatBurst >= kChatBurstMax ? kChatBurstPause : kChatFastGap)) return;

            ChatItem item = std::move(s_chat[(size_t)pick]);
            s_chat.erase(s_chat.begin() + pick);
            if (item.RejoinIn >= 0) {
                item.Text += item.RejoinIn > 0 ? std::format("\nThey may rejoin in {}s.", item.RejoinIn) : std::string("\nThey may rejoin now.");
                s_rejoinHoldUntil = (std::max)(s_rejoinHoldUntil, now + (float)item.RejoinIn);
            }
            if (item.HoldFor >= 0) s_patchHoldUntil = (std::max)(s_patchHoldUntil, now + (float)item.HoldFor);
            if (item.RejoinIn >= 0 || item.HoldFor >= 0) AddWait(item.Key, item.HoldFor < 0);
            if (s_chatBurst >= kChatBurstMax || now - s_lastChat >= kChatBurstReset) s_chatBurst = 0;
            s_chatBurst++;
            State.lobbyRpcQueue.push(new RpcSendChat(*Game::pLocalPlayer, item.Text));
            s_lastChat = now;
            s_chatWaitSince = now;
        }

        void MarkParticipants(const std::vector<Live>& snap) {
            for (const auto& p : snap) {
                if (p.isHost) continue;
                Tracked* t = Find(p.key);
                if (t == nullptr) continue;
                t->Participated = true;
                if (s_stage == Stage::Farm && KeyIn(s_roundImps, p.key)) {
                    t->HadImpostor = true;
                    t->ImpThisRound = true;
                    t->QueueImp = false;
                }
            }
        }

        void StartRound(float now, const std::vector<Live>& snap) {
            s_inRound = true;
            s_roundStartedAt = now;
            s_endSends = 0;
            s_introBase = s_introCount.load();
            s_loadedAt = -1.f;
            s_endSent = false;
            s_meetingRound = s_nextMeeting;   // what the roles were handed out for (the players are still loading in now, a count taken here could be too low)
            s_allowMeeting.store(s_meetingRound);
            s_drainLock.store(s_stage == Stage::Drain);   // drain rounds: only the mod kills, reports and calls meetings
            {
                // Everything the server may count towards "too many lobby requests", per time window, so the round that got somebody the error can be
                // compared with the ones before it (the log line is the only way to see it: the limit is checked on the server).
                s_rateGames.push_back(now);
                auto count = [&](const std::vector<float>& v, float win) { int n = 0; for (float x : v) if (now - x <= win) n++; return n; };
                LOG_INFO(std::format("Shields: [RATE] round {} ({}) | games started in the last 1/2/5/10 min: {}/{}/{}/{} | players (re)connected: {}/{}/{}/{}",
                    s_round + 1, s_nextMeeting ? "meeting drain" : (s_stage == Stage::Farm ? "farm" : "timed drain"),
                    count(s_rateGames, 60.f), count(s_rateGames, 120.f), count(s_rateGames, 300.f), count(s_rateGames, 600.f),
                    count(s_rateConns, 60.f), count(s_rateConns, 120.f), count(s_rateConns, 300.f), count(s_rateConns, 600.f)));
                while (!s_rateGames.empty() && now - s_rateGames.front() > 900.f) s_rateGames.erase(s_rateGames.begin());
                while (!s_rateConns.empty() && now - s_rateConns.front() > 900.f) s_rateConns.erase(s_rateConns.begin());
            }
            s_allowEnd.store(false);
            s_meetingCalls = 0;
            s_meetingSeenAt = -1.f;
            s_roundMeetingImp = s_meetingRound ? s_meetingImpKey : std::string();
            s_meetingsDone = 0;
            s_meetingsPlanned = std::clamp(State.ShieldsDrainMeetings, 1, 6);
            s_votesSent = false;
            s_betweenAt = -1.f;
            s_killStage = 0;
            s_killAt = -1.f;
            s_victimKey.clear();
            s_reporterKey.clear();
            s_reportersUsed.clear();
            s_stepId.store(s_meetingRound ? (int)kStepStart : (int)kStepNone);
            s_stepAt.store(now);
            s_ejectSent = false;
            s_lastGrant.store(-1);
            s_quietUntil.store(0.f);
            s_meetingClosedAt = -1.f;
            s_exileOverAt = -1.f;
            s_exileSeen = false;
            s_fellBack = false;
            s_wantStart = false;
            s_round++;
            if (!s_keepAlive) s_stageMsgSent = false;
            // a stage message that never got out must not show up after the round
            s_chat.erase(std::remove_if(s_chat.begin(), s_chat.end(), [](const ChatItem& c) { return c.Stage; }), s_chat.end());
            s_phase = Phase::InRound;
            ReleaseTargets();
            s_roundImps = s_nextImps;   // fixed at the countdown, the roles were handed out from the same list
            s_roundImpTotal = (s_stage == Stage::Farm && !s_nextMeeting) ? (int)s_roundImps.size() : 0;
            s_impsGoneSince = -1.f;
            s_killedImps.clear();
            s_killVoided = 0;
            s_roundVoid = false;
            { std::lock_guard<std::mutex> lock(s_killMtx); s_kills.clear(); }
            // Nobody counts as "settled in the lobby" any more: while the map loads they are away from it, and that is not a leave.
            for (auto& t : s_players) { t.SeenInLobby = false; t.LeftInGame = false; }
            // The turn counts from the moment the round starts, not only once the map has loaded: whoever got impostor has
            // had their turn even if they stay in the lobby afterwards.
            MarkParticipants(snap);
            LOG_DEBUG(std::format("Shields: round {} started ({}{}, {} impostor(s))", s_round, s_stage == Stage::Farm ? "farm" : "drain", s_meetingRound ? std::format(", {} meeting(s), impostor {}", s_meetingsPlanned, s_roundMeetingImp) : std::string(), s_meetingRound ? 1 : (int)s_roundImps.size()));
        }

        void OnLoaded(float now, const std::vector<Live>& snap) {
            s_loadedAt = now;
            MarkParticipants(snap);
        }

        // Every round (farm and drain) ends with the same sequence the Auto End Game option uses: the host is an impostor and the impostors win.
        // The hide and seek timer end that drain rounds used before is not valid in a normal game: sent after the game had loaded, the server
        // disconnected the host with the reason "Hacking" (disconnect reason 10 in the log) - that was the "ban".
        // The normal end does not work on a stuck screen (black screen, a meeting that never opens): the same end the Shift+L+Enter shortcut sends.
        void ForceEnd(float now, const char* why) {
            if (now - s_lastForceEndAt < 5.f) return;
            s_lastForceEndAt = now;
            LOG_INFO(std::format("Shields: {} - force ending the game", why));
            ReleaseFreeze();
            ForceEndGameRaw();
            s_endSent = true;
            s_endSends++;
            s_endSentAt = now;
            s_phase = Phase::Ending;
        }

        void SendEnd(float now) {
            ReleaseTargets();   // the game is about to end: the shields stop
            if (s_meetingRound && !s_fellBack) {
                // the impostor (the host) was voted out: the crewmates win by vote, the end the game would send itself after the exile screen
                State.rpcQueue.push(new RpcEndGame(GameOverReason__Enum::CrewmatesByVote));
            }
            else {
                if (!s_meetingRound) {   // in a meeting round the host already is the impostor
                    State.rpcQueue.push(new RpcSetRole(*Game::pLocalPlayer, RoleTypes__Enum::Impostor));
                    State.rpcQueue.push(new SetRole(RoleTypes__Enum::Impostor));
                }
                State.rpcQueue.push(new RpcEndGame(GameOverReason__Enum::ImpostorsByKill));
            }
            s_endSent = true;
            s_endSends++;
            s_endSentAt = now;
            s_phase = Phase::Ending;
            if (s_meetingRound) { s_stepId.store((int)kStepEnding); s_stepAt.store(now); }
            LOG_DEBUG(std::format("Shields: ending round {} ({:.1f}s after it loaded, end sent {} time(s))", s_round, s_loadedAt >= 0.f ? now - s_loadedAt : 0.f, s_endSends));
        }

        // A crewmate the scripted kill of a meeting drain round can hit: alive, not the host, not the impostor.
        bool IsKillCandidate(const Live& p) {
            return !p.isHost && p.pd != nullptr && !p.pd->fields.IsDead && p.key != s_roundMeetingImp && !PlayerIsImpostor(p.pd);
        }

        std::string PickVictim(const std::vector<Live>& snap) {
            std::vector<std::string> pool;
            for (const auto& p : snap) if (IsKillCandidate(p)) pool.push_back(p.key);
            return pool.empty() ? std::string() : pool[std::uniform_int_distribution<size_t>(0, pool.size() - 1)(Rng())];
        }

        // Meeting drain round: everybody is kill immune (the same vent trick as in farm rounds) except the player the host is going to kill.
        // The server checks it, so it also holds where the host never sees the kill request (BlocksPlayerKills cannot stop those).
        void DrainImmunityTick(const std::vector<Live>& snap, float now) {
            if (s_endSent || s_ejectSent) return;
            if (State.InMeeting || State.InExileUI) { s_immuneStale = true; return; }
            if (s_immuneStale) ReleaseImmunity();   // after a meeting: granted and sent again to everybody, the host included
            if (now < s_quietUntil.load()) return;
            const bool killPending = s_meetingsDone == 0 && s_killStage < 2 && !s_skipScriptedKill.load();
            if (killPending && s_killStage == 0) {
                bool valid = false;
                for (const auto& p : snap) if (p.key == s_victimKey && IsKillCandidate(p)) valid = true;
                if (!valid) s_victimKey = PickVictim(snap);
            }
            // the host is the killer: he gets it only after his kill, so the server never sees a kill from a player "in a vent"
            ImmunityTick(snap, now, false, s_victimKey, killPending);
        }

        // The meeting drain round (the impostor is a random player who holds XP, see PickMeetingImp). Once the game has loaded the HOST kills
        // a random crewmate himself (his own player, like the Kill button of the Players tab: the first versions made the impostor do the kill with
        // a murder RPC sent in his name, which the server answered with a Hacking disconnect every time) and a random player reports the body. Every meeting runs on the game's own Discussion Time and Voting Time; all
        // meetings but the last end with everybody skipping their vote and are followed by an emergency meeting called by a random player.
        // The last one (Meetings Per Drain Round) votes the impostor out: the crewmates win by vote and the game ends the normal way, never
        // before the 30 seconds the server pays XP for. When a meeting does not open or the game does not end afterwards, the round ends
        // with the normal end.
        void MeetingTick(float now, const std::vector<Live>& snap) {
            auto findLive = [&](const std::string& key) -> const Live* {
                if (key.empty()) return nullptr;
                for (const auto& p : snap) if (p.key == key) return &p;
                return nullptr;
                };
            auto isAlive = [](const Live& p) { return p.pd != nullptr && !p.pd->fields.IsDead; };
            const Live* imp = findLive(s_roundMeetingImp);
            const bool minOk = (now - s_loadedAt) >= kMinDrainSeconds;
            if (!State.InMeeting) s_voteMode.store(0);   // the votes of players are only rewritten while a meeting is open
            if (s_endSent) {
                // the fallback end went out: the same single resend as a timed round
                if (now - s_endSentAt > kEndRetryAfter) ForceEnd(now, "the game is still running after the end was sent");
                return;
            }
            if (s_ejectSent) {
                // The game is only ended once every screen is over: first the vote result / overrule screen (the meeting closing, State.InMeeting
                // goes false), then the exile screen (State.InExileUI, cleared by ExileController.ReEnableGameplay), then a short pause. That is
                // still faster than the game's own end, which takes several seconds more after the exile screen. Never before the minimum length.
                if (State.InMeeting) {
                    if (now - s_ejectAt > kMeetingCloseWait) {
                        LOG_DEBUG("Shields: the meeting did not close after the overrule / the votes - ending the game");
                        s_fellBack = true;
                        SendEnd(now);
                    }
                    return;
                }
                if (s_meetingClosedAt < 0.f) {
                    s_meetingClosedAt = now;
                    LOG_DEBUG(std::format("Shields: the meeting closed {:.1f}s after the overrule - waiting for the exile screen", now - s_ejectAt));
                }
                if (State.InExileUI) s_exileSeen = true;
                const bool exileOver = s_exileSeen ? !State.InExileUI : (now - s_meetingClosedAt) >= kExileFallback;
                if (exileOver) {
                    if (s_exileOverAt < 0.f) {
                        s_exileOverAt = now;
                        LOG_DEBUG(std::format("Shields: the exile screen is over {:.1f}s after the meeting closed", now - s_meetingClosedAt));
                    }
                    if (now - s_exileOverAt >= kEndAfterExile) {
                        if (!minOk) { s_status = std::format("Drain round: ending in {:.0f}s (30s minimum)", kMinDrainSeconds - (now - s_loadedAt)); return; }
                        LOG_DEBUG(std::format("Shields: every screen is over - ending the game (crewmates win by vote), {:.1f}s after the game loaded", now - s_loadedAt));
                        SendEnd(now);
                    }
                }
                else if (now - s_meetingClosedAt > kClosedMaxWait) {
                    if (!minOk) return;
                    LOG_DEBUG("Shields: the exile screen never finished - ending the game anyway");
                    SendEnd(now);
                }
                return;
            }
            const bool lastMeeting = s_meetingsDone + 1 >= s_meetingsPlanned;
            if (State.InMeeting) {
                {
                    // Players vote on their own (randomly: the impostor, other players, a skip). Every vote is rewritten the moment the host gets it
                    // (RedirectVote, called by the MeetingHud.CastVote hook): a skip in every meeting but the last, the impostor in the last one. The
                    // votes sent below at the end of the voting time are only for those who have not voted by then.
                    const Live* voteImp = imp;
                    if (voteImp == nullptr) for (const auto& p : snap) if (p.isHost) voteImp = &p;
                    s_voteTarget.store(voteImp != nullptr ? (int)voteImp->pc->fields.PlayerId : -1);
                    s_voteMode.store(lastMeeting && voteImp != nullptr ? 2 : 1);
                }
                if (s_meetingSeenAt < 0.f) {
                    s_meetingSeenAt = now;
                    s_votesSent = false;
                    s_stepId.store((int)kStepMeetingUp); s_stepAt.store(now);
                    LOG_DEBUG(std::format("Shields: meeting {}/{} is up {:.1f}s after the game loaded", s_meetingsDone + 1, s_meetingsPlanned, now - s_loadedAt));
                }
                // The meeting runs on the game's own Discussion Time and Voting Time (game settings) first. When the voting time is nearly over
                // (kVoteLead before it) everybody votes (the game's own votes, like real players): a skip in all meetings but the last, the
                // impostor in the last one. Voting Time 0 means unlimited voting: the votes go out as soon as the discussion is over.
                // The overrule (RpcVotingComplete) is not used: it needs the list of votes, which cannot be handed over from here.
                const int discussion = (std::max)(0, GameOptions().GetInt(app::Int32OptionNames__Enum::DiscussionTime, 15));
                const int voting = (std::max)(0, GameOptions().GetInt(app::Int32OptionNames__Enum::VotingTime, 120));
                const float voteAtTimer = voting > 0 ? (float)(discussion + voting) - kVoteLead : (float)discussion + kVoteLead;
                float meetingTimer = -1.f;
                try {
                    auto hud = MeetingHud__TypeInfo->static_fields->Instance;
                    if (hud != nullptr) meetingTimer = hud->fields.discussionTimer;   // the game's own meeting clock, counted from when the screen opens
                }
                catch (...) {}
                // no readable meeting clock: counted from when the meeting was first seen, plus the opening animation
                const bool timeUp = meetingTimer >= 0.f ? meetingTimer >= voteAtTimer : (now - s_meetingSeenAt) >= voteAtTimer + 2.5f;
                const bool voteNow = timeUp && (!lastMeeting || minOk);   // the last vote waits for the minimum game length
                if (s_votesSent) return;
                if (voteNow) {
                    if (lastMeeting) {
                        PlayerControl* impPc = imp != nullptr ? imp->pc : nullptr;
                        if (impPc == nullptr) for (const auto& p : snap) if (p.isHost) impPc = p.pc;
                        if (impPc != nullptr) {
                            int votes = 0;
                            for (const auto& p : snap) if (isAlive(p)) { State.rpcQueue.push(new RpcVotePlayer(p.pc, impPc)); votes++; }
                            LOG_DEBUG(std::format("Shields: meeting {}/{} - everybody votes for the impostor ({} votes), {:.1f}s after it came up (discussion {}s + voting {}s)", s_meetingsDone + 1, s_meetingsPlanned, votes, now - s_meetingSeenAt, discussion, voting));
                        }
                        else State.rpcQueue.push(new ShieldsEjectHost(imp != nullptr ? imp->pc : nullptr));
                        s_ejectSent = true;
                        s_ejectAt = now;
                        s_phase = Phase::Ending;
                    }
                    else {
                        int votes = 0;
                        for (const auto& p : snap) if (isAlive(p)) { State.rpcQueue.push(new RpcVotePlayer(p.pc, p.pc, true)); votes++; }
                        LOG_DEBUG(std::format("Shields: meeting {}/{} - everybody skips ({} votes), {:.1f}s after it came up", s_meetingsDone + 1, s_meetingsPlanned, votes, now - s_meetingSeenAt));
                    }
                    s_votesSent = true;
                    s_stepId.store((int)kStepVotes); s_stepAt.store(now);
                }
                else {
                    const float left = voteAtTimer - (meetingTimer >= 0.f ? meetingTimer : (now - s_meetingSeenAt));
                    s_status = std::format("Meeting {}/{}: {} in {:.0f}s (discussion {}s + voting {}s)", s_meetingsDone + 1, s_meetingsPlanned,
                        lastMeeting ? "the impostor is voted out" : "everybody skips", (std::max)(0.f, (std::max)(left, lastMeeting && !minOk ? kMinDrainSeconds - (now - s_loadedAt) : 0.f)), discussion, voting);
                }
                return;
            }
            if (s_meetingSeenAt >= 0.f) {
                // a meeting closed
                if (lastMeeting) {
                    // the last meeting ran out its own timer before the votes went out: the game has counted the result itself, the rest is the same
                    LOG_DEBUG("Shields: the meeting closed by itself before the votes - waiting for the exile screen");
                    s_ejectSent = true;
                    s_ejectAt = now;
                    s_phase = Phase::Ending;
                    return;
                }
                s_meetingsDone++;
                s_meetingSeenAt = -1.f;
                s_votesSent = false;
                s_betweenAt = now;
                s_meetingCalls = 0;
                s_reporterKey.clear();
                LOG_DEBUG(std::format("Shields: meeting {}/{} is over ({:.1f}s after the game loaded)", s_meetingsDone, s_meetingsPlanned, now - s_loadedAt));
                return;
            }
            // ---- no meeting is up: the kill and the body report first, later meetings are emergency meetings
            if (s_betweenAt >= 0.f) {
                // The emergency button has a cooldown (game setting) that starts when gameplay is back after the exile screen. A meeting called
                // sooner than that is one no real player could have called.
                const float emCd = (float)(std::max)(0, GameOptions().GetInt(app::Int32OptionNames__Enum::EmergencyCooldown, 15));
                const float wait = (std::max)(kBetweenMeetings, emCd + kEmergencyMargin);
                if (State.InExileUI) s_betweenAt = now;   // counted from the moment the exile screen is over
                if (State.InExileUI || now - s_betweenAt < wait) {
                    s_status = std::format("Meeting {}/{} is over: the next one is called in {:.0f}s", s_meetingsDone, s_meetingsPlanned, (std::max)(0.f, wait - (now - s_betweenAt)));
                    return;
                }
                s_betweenAt = -1.f;
            }
            if (s_meetingsDone == 0 && s_killStage == 0) {
                if (s_skipScriptedKill.load()) {
                    LOG_INFO("Shields: the scripted kill is switched off (the server disconnected the host right after it before) - the first meeting is an emergency meeting");
                    s_killStage = 2;
                }
                else {
                    if (now - s_loadedAt < kKillDelay) {
                        s_status = std::format("Drain round: the host kills in {:.0f}s", kKillDelay - (now - s_loadedAt));
                        return;
                    }
                    // The victim is a random crewmate who is alive; neither the host (he is the killer) nor the impostor (he is voted out later) is it.
                    // The kill is the HOST's own: the murder RPC goes out on the host's player, as the Players tab "Kill" button does (it works for a
                    // host who is a crewmate as well). A kill sent in the name of another player is what the server disconnected the host for.
                    const Live* host = nullptr;
                    int alive = 0;
                    for (const auto& p : snap) { if (p.isHost) host = &p; if (isAlive(p)) alive++; }
                    const Live* victim = findLive(s_victimKey);
                    if (victim == nullptr || !IsKillCandidate(*victim)) { s_victimKey = PickVictim(snap); victim = findLive(s_victimKey); }
                    if (victim != nullptr && IdIn(s_immune, victim->pc->fields.PlayerId)) return;   // his immunity is taken off first
                    // alive >= kMeetingMinPlayers: after the kill there are still two crewmates (the host included) for the one impostor, so the game does not want to end by itself
                    if (host != nullptr && isAlive(*host) && victim != nullptr && alive >= kMeetingMinPlayers) {
                        State.rpcQueue.push(new RpcMurderPlayer(host->pc, victim->pc));
                        s_killStage = 1;
                        s_killAt = now;
                        s_stepId.store((int)kStepKill); s_stepAt.store(now);
                        LOG_DEBUG(std::format("Shields: the host kills {} ({:.1f}s after the game loaded)", victim->name, now - s_loadedAt));
                        return;
                    }
                    LOG_DEBUG("Shields: nobody to kill (too few players alive) - the first meeting is an emergency meeting");
                    s_victimKey.clear();
                    s_killStage = 2;
                }
            }
            if (s_killStage == 1) {
                const Live* v = findLive(s_victimKey);
                const bool dead = v != nullptr && v->pd != nullptr && v->pd->fields.IsDead;
                if (!dead) {
                    if (now - s_killAt < kKillCheckWait) return;   // the kill can take a moment to show up
                    // A body report for a player who is alive is not valid (the game ignores it, and the second attempt would force it): no report, an emergency meeting instead.
                    LOG_DEBUG(std::format("Shields: {} is NOT dead {:.1f}s after the kill - no body report, the first meeting is an emergency meeting", v != nullptr ? v->name : s_victimKey, now - s_killAt));
                    s_victimKey.clear();
                    s_killStage = 2;
                }
                else {
                    if (now - s_killAt < kReportAfterKill) return;
                    LOG_DEBUG(std::format("Shields: {} is dead {:.1f}s after the kill - reporting the body", v->name, now - s_killAt));
                    s_killStage = 2;
                }
            }
            // The meeting is called by a random living player: the body of the victim for the first one (never reported by the impostor who killed
            // him), else an emergency meeting by a player who still has an emergency meeting left and has not called one in this round yet.
            if (s_meetingCalls == 0 || (now - s_meetingCalledAt > kMeetingRetryAfter && s_meetingCalls < kMaxMeetingCalls)) {
                const Live* v = (s_meetingsDone == 0 && !s_victimKey.empty()) ? findLive(s_victimKey) : nullptr;
                const bool bodyReport = v != nullptr && v->pd != nullptr && v->pd->fields.IsDead;
                const Live* reporter = findLive(s_reporterKey);   // the retry keeps the same caller
                if (reporter != nullptr && !isAlive(*reporter)) reporter = nullptr;
                if (reporter == nullptr) {
                    std::vector<const Live*> fresh, any;
                    for (const auto& p : snap) {
                        if (!isAlive(p)) continue;
                        if (bodyReport && p.isHost) continue;   // the host killed him: somebody else finds the body
                        any.push_back(&p);
                        const uint8_t id = p.pc->fields.PlayerId;
                        const bool used = std::find(s_reportersUsed.begin(), s_reportersUsed.end(), id) != s_reportersUsed.end();
                        if (bodyReport || (!used && p.pc->fields.RemainingEmergencies > 0)) fresh.push_back(&p);
                    }
                    auto& from = !fresh.empty() ? fresh : any;
                    if (!from.empty()) reporter = from[std::uniform_int_distribution<size_t>(0, from.size() - 1)(Rng())];
                }
                if (reporter == nullptr) {
                    LOG_DEBUG("Shields: nobody alive who could call the meeting");
                    return;
                }
                if (s_meetingCalls == 0) s_reportersUsed.push_back(reporter->pc->fields.PlayerId);
                s_reporterKey = reporter->key;
                State.rpcQueue.push(new ShieldsCallMeeting(s_meetingCalls + 1, reporter->pc, bodyReport ? v->pc : nullptr));
                s_meetingCalls++;
                s_meetingCalledAt = now;
                s_stepId.store(bodyReport ? (int)kStepBodyReport : (int)kStepEmergency); s_stepAt.store(now);
                LOG_DEBUG(std::format("Shields: {} calls meeting {}/{} ({}, attempt {}, {:.1f}s after the game loaded)", reporter->name, s_meetingsDone + 1, s_meetingsPlanned, bodyReport ? "body report" : "emergency", s_meetingCalls, now - s_loadedAt));
                return;
            }
            if (now - s_meetingCalledAt > kMeetingRetryAfter) {
                LOG_DEBUG("Shields: no meeting opened");
                s_fellBack = true;
                ForceEnd(now, "the meeting never opened");
            }
        }

        void Deactivate() {
            ReleaseTargets();
            if (s_phase != Phase::Idle || s_inRound) LOG_DEBUG("Shields: automation stopped");
            s_phase = Phase::Idle;
            s_inRound = false;
            s_wantStart = false;
            s_endSent = false;
            s_meetingRound = false;
            s_stageQueueAt = -1.f;
            s_partnerWaitAnnounced = false;
            s_allowMeeting.store(false); s_drainLock.store(false);
            s_voteMode.store(0);
            s_allowEnd.store(false);
            s_loadedAt = -1.f;
            s_status = "Idle";
        }

        // While the automation is not running (or is paused) the lobby is still followed, so the host tab lists the players and their
        // stages can be set by hand before the automation is started. Nothing is decided or sent from here.
        // The server does not keep the lobby at Lobby Capacity by itself (players kept joining a full lobby, also while the automation was
        // paused), so the host does it: while the lobby holds more players than the capacity, the newest NEW player (never seen in this lobby
        // before the capacity was set, not in the last round, not part of the cycle) is kicked at once. So when the lobby is full of new
        // players and somebody who farmed comes back, the newest new player makes room for him. Players who were in already, the ones who
        // come back after a round and everybody who farmed are never touched.
        constexpr float kKickGap = 0.6f;     // a player who farmed gets his seat at once; the kicks are only this far apart
        float s_kickAt = -10.f;
        int s_enfCap = -1;
        float s_enfSince = 0.f;

        void EnforceCapacity(const std::vector<Live>& snap, float now) {
            if (!IsInLobby() || s_phase == Phase::Countdown || *Game::pAmongUsClient == nullptr) return;
            const int cap = (std::clamp)(State.ShieldsLobbyCapacity, 4, 15);
            if (cap != s_enfCap) { s_enfCap = cap; s_enfSince = now; }   // players who were in when it was set stay
            // One seat is held for every player who farmed (holds XP) and has not come back yet.
            const float giveUp = (std::max)(WaitSeconds(), kMinReturnWait);
            int reserved = 0;
            for (const auto& t : s_players)
                if (!t.Present && t.HadImpostor && !t.XpLost && !t.Patched && t.AbsentFor < giveUp) reserved++;
            if ((int)snap.size() + reserved <= cap || now - s_kickAt < kKickGap) return;
            const Live* victim = nullptr;
            float newest = -1.f;
            for (const auto& p : snap) {
                if (p.isHost || p.clientId < 0) continue;
                const Tracked* t = Find(p.key);
                if (t == nullptr) continue;
                if (KeyIn(s_roster, p.key) || t->HadImpostor || t->ImpThisRound || t->XpLost || t->Patched || t->NeedsCheck || t->QueueImp) continue;
                if (t->FirstSeenAt < s_enfSince) continue;
                if (t->FirstSeenAt > newest) { newest = t->FirstSeenAt; victim = &p; }
            }
            if (victim == nullptr) return;
            LOG_INFO(std::format("Shields: the lobby is full ({}/{}, {} seat(s) held for farmed players) - {} was kicked", (int)snap.size(), cap, reserved, victim->name));
            InnerNetClient_KickPlayer((InnerNetClient*)(*Game::pAmongUsClient), victim->clientId, false, NULL);
            s_kickAt = now;
        }

        void Observe(float dt) {
            if (!State.Shields || State.PanicMode || State.AutoLevelFarmActive || !IsHost()) return;
            const bool inLobby = IsInLobby();
            if (!inLobby && !IsInGame()) {
                const float now = Now();
                if (s_outSince < 0.f) s_outSince = now;
                else if (now - s_outSince > (std::max)(kSessionResetMin, WaitSeconds() + 60.f)) ResetLocked();   // another lobby: new list
                return;
            }
            s_outSince = -1.f;
            const auto snap = Snapshot();
            SyncTracked(snap, dt, inLobby);
            ApplyReports();
            for (auto& t : s_players) UpdateShown(t);
            if (inLobby) EnforceCapacity(snap, Now());
        }

        // The lobby holds Lobby Capacity players while it waits, and 15 (more rate limit for the game) from the moment the game is started
        // until the lobby is back after it. Only touched while the automation runs, and only when the value is not what it should be.
        void SetMaxPlayers(int n) {
            GameOptions().SetInt(app::Int32OptionNames__Enum::MaxPlayers, n);
            if (IsInGame()) State.rpcQueue.push(new RpcSyncSettings());
            if (IsInLobby()) State.lobbyRpcQueue.push(new RpcSyncSettings());
        }

        void CapacityTick(float now, bool inLobby, bool inGame) {
            if (!GameOptions().HasOptions()) return;
            const int lobbyCap = (std::clamp)(State.ShieldsLobbyCapacity, 4, 15);
            // The capacity stays at the lobby value, also when a game starts (it used to go up to 15 for the game's rate limit).
            const int want = lobbyCap;
            if (want == s_capWant && now - s_capCheckedAt < 1.f) return;   // a change of what it should be is applied at once, otherwise it is checked every second
            s_capWant = want;
            s_capCheckedAt = now;
            const int have = GameOptions().GetMaxPlayers();
            if (have == want) return;
            LOG_DEBUG(std::format("Shields: lobby capacity {} -> {}", have, want));
            SetMaxPlayers(want);
            s_capRaised = (want != lobbyCap);
        }

        // A new lobby (the host left and created another one) starts a new cycle at once: its game id is a different one. The same lobby keeps
        // its id through every round, the end screen and the rejoin, so nothing else restarts the cycle.
        int s_lobbyGameId = 0;
        void CheckNewLobby() {
            if (*Game::pAmongUsClient == nullptr || (!IsInLobby() && !IsInGame())) return;
            const int id = (int)(*Game::pAmongUsClient)->fields._.GameId;
            if (id == 0) return;
            if (s_lobbyGameId != 0 && id != s_lobbyGameId) {
                LOG_INFO(std::format("Shields: a new lobby (game id {} -> {}) - cycle restarted", s_lobbyGameId, id));
                s_frozen.clear();   // the old lobby's connections are gone: nothing to unfreeze there (the client ids are handed out again)
                ResetLocked();
            }
            s_lobbyGameId = id;
        }

        void UpdateLocked() {
            CheckNewLobby();
            // What the user switched on. Whether we are the host is a different matter: the client is not the host for a moment while
            // the end screen loads and it joins the lobby again (the log shows host=0 there). That must not stop the automation, it
            // would forget that a round just ended and the levels would never be checked.
            const bool wanted = State.Shields && State.ShieldsRunning && !State.PanicMode && !State.AutoLevelFarmActive;
            if (!wanted) {
                s_notHostSince = -1.f;
                if (s_capRaised && IsHost() && IsInLobby() && GameOptions().HasOptions()) {   // the automation was switched off after a game: the lobby value is back
                    s_capRaised = false;
                    SetMaxPlayers((std::clamp)(State.ShieldsLobbyCapacity, 4, 15));
                }
                // The mode is selected but the automation is not running: the lobby holds Lobby Capacity players all the same (set when the mode
                // is selected, and again whenever the setting is changed or the lobby is back; a value somebody sets by hand in between stays).
                if (State.Shields && !State.PanicMode && !State.AutoLevelFarmActive && IsHost() && IsInLobby() && GameOptions().HasOptions()) {
                    const int lobbyCap = (std::clamp)(State.ShieldsLobbyCapacity, 4, 15);
                    if (s_idleCapApplied != lobbyCap) {
                        s_idleCapApplied = lobbyCap;
                        const int have = GameOptions().GetMaxPlayers();
                        if (have != lobbyCap) {
                            LOG_DEBUG(std::format("Shields: lobby capacity {} -> {}", have, lobbyCap));
                            SetMaxPlayers(lobbyCap);
                        }
                    }
                }
                else if (!IsInLobby() || !State.Shields) s_idleCapApplied = -1;
                if (s_phase != Phase::Idle || s_inRound || !s_targets.empty()) Deactivate();
                Observe(std::clamp(Time_get_deltaTime(NULL), 0.f, 0.25f));
                return;
            }
            s_idleCapApplied = -1;   // the automation takes over the capacity

            const float now = Now();
            const float dt = std::clamp(Time_get_deltaTime(NULL), 0.f, 0.25f);
            const bool inLobby = IsInLobby();
            const bool inGame = IsInGame();
            if (!inLobby) s_chatWaitSince = -1.f;   // the chat can only be used in the lobby: waiting in a game must not count towards giving up

            if (!inLobby && !inGame) {
                // end screen / loading / menu. Only a long absence ends the cycle (the end screen alone takes a few seconds).
                if (s_outSince < 0.f) s_outSince = now;
                // The start countdown that never turned into a game (somebody left while it loaded, a stuck load screen): the game is neither
                // "in the lobby" nor "in a game" here, so none of the checks below ever run. End it the way Shift+L+Enter does, again every
                // few seconds, until the lobby is back (LobbyTick then sees the countdown is over).
                if (s_phase == Phase::Countdown && IsHost() && now - s_countdownBeganAt > kStartGiveUp && now - s_lastForceEndAt >= 5.f) {
                    s_lastForceEndAt = now;
                    LOG_INFO(std::format("Shields: the game has not started {:.0f}s after the countdown (stuck loading?) - force ending it", now - s_countdownBeganAt));
                    ForceEndGameRaw();
                }
                if (now - s_outSince > (std::max)(kSessionResetMin, WaitSeconds() + 60.f)) {
                    LOG_DEBUG("Shields: left the lobby - cycle forgotten");
                    ResetLocked();
                }
                return;
            }
            s_outSince = -1.f;

            if (!IsHost()) {
                // in a lobby or a game that is not ours: stop, but only after a few seconds (the host flag can flicker while joining)
                if (s_notHostSince < 0.f) s_notHostSince = now;
                if (now - s_notHostSince > 3.f && (s_phase != Phase::Idle || s_inRound || !s_targets.empty())) Deactivate();
                return;
            }
            s_notHostSince = -1.f;
            CapacityTick(now, inLobby, inGame);

            if (State.ShieldsPaused) {
                s_status = "Paused";
                s_wantStart = false;
                // A pause cancels a start countdown that was running: the Stage Queued message is stale by the time the pause is lifted
                // (and a stale s_stageQueueAt would start the round with no lead at all). Once the pause is over the round is announced
                // again - one time - at its own 5s lead. Nothing that was still waiting in the chat queue is sent on top of that.
                s_stageQueueAt = -1.f;
                s_stageNotReadySince = -1.f;
                s_stageMsgSent = false;
                s_chat.erase(std::remove_if(s_chat.begin(), s_chat.end(), [](const ChatItem& c) { return c.Stage; }), s_chat.end());
                if (!s_frozen.empty()) ReleaseFreeze();   // a paused automation does not keep anybody frozen
                VentBlock(false);
                if (!inGame) s_phase = Phase::Idle;
                Observe(dt);
                return;
            }

            if (inLobby) {
                s_leftIds.clear();   // ids are handed out again in the lobby
                s_clusterShip = nullptr;   // the next game has a ship of its own
                VentBlock(false);
                if (s_inRound) FinishRound(now);   // before the sync, so a player who is already back counts as having rejoined
                if (s_phase == Phase::Idle || s_phase == Phase::InRound || s_phase == Phase::Ending) s_phase = Phase::WaitingForPlayers;

                const auto snap = Snapshot();
                if (SyncTracked(snap, dt, true)) s_lastChangeAt = now;
                EnforceCapacity(snap, now);
                ApplyReports();
                ProcessChecks(now);
                UpdateWaits(now);
                // the impostors are fixed once the start countdown runs (the game hands the roles out from the list ApplyRoles built)
                if (s_phase != Phase::Countdown) EvaluateStart(now, snap);

                // the XP list goes out last: never on top of the drained / patched messages that are still queued (that pile-up got the host kicked)
                if (s_rosterPending && s_lastRoundFarm && (now - s_roundEndedAt) >= kRosterDelay && s_chat.empty() &&
                    (!ChecksPending(now) || (now - s_roundEndedAt) >= kRosterMaxWait)) {
                    s_rosterPending = false;
                    AnnounceRoster();
                }

                ApplyRoles(snap);                  // also covers a start pressed by hand
                PumpChat(now);
                return;
            }

            // ---------------------------------------------------------------- in a game
            s_crumb = "game: Snapshot";
            const auto snap = Snapshot();
            s_crumb = "game: SyncTracked";
            SyncTracked(snap, dt, false);
            s_crumb = "game: ApplyReports";
            ApplyReports();
            if (!s_inRound) StartRound(now, snap);
            s_lastGameTick = now;
            s_crumb = "game: FlagGameLeavers";
            FlagGameLeavers(now);
            if (s_loadedAt < 0.f && !s_meetingRound && s_stage == Stage::Farm && !s_endSent) EarlyFreezeTick(snap, now);   // frozen from the round start on
            if (s_loadedAt < 0.f) {
                // Drain rounds count as loaded the moment the game has loaded (the "waiting for players" screen is over, the role screen is
                // about to show): the quick round ends right there, nothing waits for the intro. Farm rounds count from the moment the host
                // has spawned in (the intro is over, or kSpawnFallback after the round started if that never gets reported); the round
                // length, the end and the shield timers start from there: nothing waits for the other players to load.
                // The shush animation / team / role screen hooks count as loaded too, whichever shows up first.
                // A meeting drain round needs the game to be playable (the intro over, the host spawned in): a meeting cannot be called
                // while the intro runs.
                const bool quick = (s_stage == Stage::Drain);
                const bool introShowing = s_introCount.load() != s_introBase;
                if (quick && !s_meetingRound && introShowing) OnLoaded(now, snap);
                else if (State.GameLoaded && ((quick && !s_meetingRound) || State.HasSpawnedIn || (now - s_roundStartedAt) > kSpawnFallback)) OnLoaded(now, snap);
                else {
                    // The game started but never gets playable (a black screen: somebody left while it loaded, a stuck load): end it the
                    // way Shift+L+Enter does so the lobby is not lost. Nobody is judged for a round that never ran (FinishRound).
                    if (!s_endSent ? now - s_roundStartedAt > kLoadGiveUp : now - s_endSentAt > kEndRetryAfter)
                        ForceEnd(now, std::format("the game has not loaded {:.0f}s after the round started (black screen?)", now - s_roundStartedAt).c_str());
                    return;
                }
            }

            if (s_meetingRound) {
                s_allowEnd.store((now - s_loadedAt) >= kMinDrainSeconds);   // the game may end by itself once the impostor is out, never before the 30s the server pays XP for
                s_crumb = "DrainImmunityTick";
                DrainImmunityTick(snap, now);   // nobody but the chosen victim can be killed
                s_crumb = "MeetingTick";
                MeetingTick(now, snap);
                return;
            }

            const bool farm = (s_stage == Stage::Farm);
            VentBlock(true);   // nobody vents out of the farm
            if (farm && !s_endSent && (now - s_loadedAt) >= kProtectStartDelay) {
                s_crumb = "ProtectTick";
                ProtectTick(snap);   // the list itself is kept right at once (the shields go on)
                if (now >= s_quietUntil.load()) {   // ... the packets about players wait until the game has finished removing the one who left
                    s_crumb = "ImmunityTick";
                    // skipHost: the trick is a fake vent-enter sent to the host's own game, so immunizing the host this way
                    // (e.g. when the host itself rolls impostor) hides the host's own Kill/Vent buttons instead of anyone else's
                    ImmunityTick(snap, now, true, std::string(), true);   // everybody who is not farmed on is kill immune
                    s_crumb = "FreezeTick";
                    FreezeTick(snap, now);   // the impostors and the players they farm on are teleported to a vent and frozen (Freeze Farmers)
                }
            }
            else if (farm && !s_endSent) {
                s_crumb = "early ImmunityTick/EarlyFreezeTick";
                ImmunityTick(snap, now, false, std::string(), true);   // before the shields start nobody can be killed either (skipHost: see above)
                EarlyFreezeTick(snap, now);       // ... and nobody moves
            }
            if (farm && !s_endSent && (now - s_loadedAt) >= kProtectStartDelay + kNoShieldGiveUp && State.KeepProtectedPlayers.empty()) {
                // the game did not start well: impostors and somebody to farm on are there, but nobody is protected (nothing the shields can fix)
                bool impsIn = false, targetIn = false;
                for (const auto& p : snap) {
                    if (p.pd->fields.IsDead) continue;
                    if (KeyIn(s_roundImps, p.key)) { if (!KeyIn(s_killedImps, p.key)) impsIn = true; }
                    else targetIn = true;
                }
                if (impsIn && targetIn) ForceEnd(now, "nobody is protected although impostors and crewmates are in the game");
            }

            s_crumb = "ProcessKills";
            if (farm && !s_endSent && s_roundImpTotal > 0) ProcessKills(now, snap);
            s_crumb = "after ticks";

            // Every impostor of a farm round has left (or killed and was made a ghost): nobody can farm any more, the round is ended and the
            // cycle goes on as usual.
            if (farm && !s_endSent && s_roundImpTotal > 0) {
                int impsHere = 0;
                for (const auto& k : s_roundImps) {
                    const Tracked* t = Find(k);
                    if (t != nullptr && t->Present && !KeyIn(s_killedImps, k)) impsHere++;
                }
                if (impsHere > 0) s_impsGoneSince = -1.f;
                else if (!s_killedImps.empty()) {
                    // nobody is left who could still farm: the ones who killed early got no XP, so the round gave none
                    s_roundVoid = s_killVoided >= (int)s_killedImps.size();
                    LOG_DEBUG("Shields: every impostor of this farm round has killed or left - ending the round");
                    SendEnd(now);
                }
                else if (s_impsGoneSince < 0.f) s_impsGoneSince = now;
                else if (now - s_impsGoneSince >= kImpsGoneAfter && (now - s_loadedAt) >= kImpsGoneMinRound) {
                    LOG_DEBUG("Shields: every impostor of this farm round has left - ending the round");
                    SendEnd(now);
                }
            }

            // Farm rounds last as long as the Round Length, a quick (drain) round as long as the Drain Timer after the game has loaded.
            // The round that only keeps an empty lobby alive ends right away.
            const float limit = RoundLimit();
            if (!s_endSent) {
                if (now - s_loadedAt >= limit) SendEnd(now);
            }
            else if (now - s_endSentAt > kEndRetryAfter) ForceEnd(now, "the game is still running after the end was sent");
        }

    } // namespace

    // ---------------------------------------------------------------- public -----------------------------------
    bool IsActive() {
        return State.Shields && State.ShieldsRunning && !State.PanicMode && !State.AutoLevelFarmActive && IsHost();
    }

    // The vote of a player in a meeting drain round (called by the MeetingHud.CastVote hook, host only, no lock): the id the vote goes to, or -1 to
    // leave it as it is. Players vote on their own; every vote becomes a skip, or in the last meeting a vote for the impostor.
    int RedirectVote(uint8_t voterId, uint8_t suspectId) {
        (void)voterId;
        const int mode = s_voteMode.load();
        if (mode == 1) return 253;   // PlayerVoteArea.SkippedVote
        if (mode == 2) { const int t = s_voteTarget.load(); return t >= 0 ? t : -1; }
        (void)suspectId;
        return -1;
    }

    // Players tab: Freeze Player / Unfreeze Player (host). IsFrozen is also true for the players the automation froze while farming.
    bool IsFrozen(uint8_t playerId) {
        std::lock_guard<std::mutex> lock(s_mtx);
        for (const auto& m : s_manual) if (m.Id == playerId) return true;
        for (const auto& f : s_frozen) if (f.Id == playerId && !f.IsHost && f.Sent) return true;
        return false;
    }

    static void QueueFreeze(PlayerControl* pc, bool freeze) {
        if (pc == nullptr || !IsHost()) return;
        auto pd = GetPlayerData(pc);
        if (pd == nullptr || pd->fields.Disconnected) return;
        std::lock_guard<std::mutex> lock(s_mtx);
        s_freezeReqs.push_back({ pc->fields.PlayerId, pd->fields.ClientId, freeze });
    }
    void FreezePlayer(PlayerControl* pc) { QueueFreeze(pc, true); }
    void UnfreezePlayer(PlayerControl* pc) { QueueFreeze(pc, false); }

    // True while a drain round that ends with a meeting is running: the PlayerControl hooks let that meeting through.
    // Only the meeting the mod calls itself (ShieldsCallMeeting) passes: a report or an emergency meeting of a player is not allowed.
    bool AllowsMeeting() {
        return s_allowMeeting.load() && Now() <= s_scriptMeetingUntil.load();
    }

    // True while a drain round runs: nobody but the host (the scripted kill) may kill, a CheckMurder of any other player is dropped.
    bool BlocksPlayerKills() {
        return s_drainLock.load();
    }

    // Whether the game may end by itself right now. While Shields runs it decides that instead of the Disable Game Ending toggle: farm
    // rounds and timed drain rounds keep the game alive (only the menu's own end command ends them), a meeting drain round lets the game
    // end the normal way once the impostor is voted out.
    bool AllowsGameEnd() {
        return s_allowEnd.load();
    }

    // Kept only so an older PlayerControl.cpp that still calls it keeps building. Shields no longer touches Self > Kill Immunity,
    // it uses the Players tab list "Give Kill Immunity" instead.
    bool WantsKillImmunity() {
        return false;
    }

    void OnEndScreen(EndGameManager* mgr) {
        try {
            std::lock_guard<std::mutex> lock(s_mtx);
            if (mgr == nullptr || mgr->fields.Navigation == nullptr) return;
            const float wait = (std::clamp)(State.ShieldsEndScreenTime, 0.f, 30.f);
            if (wait <= 0.f) { EndGameNavigation_NextGame(mgr->fields.Navigation, NULL); return; }
            s_nextGameAt = Now() + wait;
            LOG_DEBUG(std::format("Shields: end screen up - next game in {:.1f}s", wait));
        }
        catch (...) {
            LOG_ERROR("Exception occurred in Shields::OnEndScreen");
        }
    }

    void Update() {
        InstallCrashLogger();
        struct CrumbEnd { ~CrumbEnd() { s_crumb = "outside Shields (the game or another hook)"; } } crumbEnd;
        try {
            std::lock_guard<std::mutex> lock(s_mtx);
            s_crumbFrame++;
            s_crumb = "Update";
            ManualFreezeTick(Now());
            if (s_nextGameAt >= 0.f && Now() >= s_nextGameAt) {
                s_nextGameAt = -1.f;
                // the screen is looked up again (it may be gone: the host left the end screen another way)
                static std::string egmName = translate_type_name("EndGameManager, Assembly-CSharp");
                Type* egmType = Type_GetType(convert_to_string(egmName), NULL);
                Object_1__Array* egm = egmType != nullptr ? (Object_1__Array*)Object_1_FindObjectsOfType(egmType, NULL) : nullptr;
                if (egm != nullptr && egm->max_length > 0) {
                    EndGameManager* mgr = (EndGameManager*)egm->vector[0];
                    if (mgr != nullptr && mgr->fields.Navigation != nullptr) EndGameNavigation_NextGame(mgr->fields.Navigation, NULL);
                }
            }
            UpdateLocked();
        }
        catch (...) {
            LOG_ERROR("Exception occurred in Shields::Update");
        }
    }

    void LobbyTick(GameStartManager* gsm) {
        try {
            std::lock_guard<std::mutex> lock(s_mtx);
            if (gsm == nullptr || !IsActive() || State.ShieldsPaused || !IsInLobby()) return;

            const float now = Now();
            const auto startState = gsm->fields.startState;

            if (s_phase == Phase::Countdown) {
                // the countdown was cancelled, or it never turned into a game
                if ((startState == GameStartManager_StartingStates__Enum::NotStarting && now - s_countdownBeganAt > 1.5f) ||
                    now - s_countdownBeganAt > kCountdownGiveUp) {
                    LOG_DEBUG("Shields: the start countdown did not lead to a game - waiting again");
                    s_phase = Phase::WaitingForPlayers;
                    s_lastChangeAt = now;
                }
                return;
            }

            if (s_phase == Phase::WaitingForPlayers && s_wantStart && startState == GameStartManager_StartingStates__Enum::NotStarting) {
                PruneAbsent();
                const auto snap = Snapshot();
                ApplyRoles(snap);
                dGameStartManager_ReallyBegin(gsm, false, NULL);     // normal start button path, 1 second countdown (see the hook)
                gsm->fields.countDownTimer = 1.0001f;
                s_phase = Phase::Countdown;
                s_countdownBeganAt = now;
                s_wantStart = false;
                LOG_DEBUG(std::format("Shields: Start Automation started {} round {} with a 1s countdown", s_stage == Stage::Farm ? "farm" : "drain", s_round + 1));
            }
        }
        catch (...) {
            LOG_ERROR("Exception occurred in Shields::LobbyTick");
        }
    }

    void Reset() {
        std::lock_guard<std::mutex> lock(s_mtx);
        ResetLocked();
    }

    // Called by the disconnect hooks (no lock: atomics only). When the server drops the host in the middle of a meeting drain round the log
    // says after which step it happened, and a "Hacking" (10) right after the scripted kill / body report switches the kill off.
    void OnDisconnected(int reason) {
        const int step = s_stepId.load();
        if (step == (int)kStepNone) return;
        s_stepId.store((int)kStepNone);   // the second disconnect hook of the same drop says nothing
        const float since = Now() - s_stepAt.load();
        LOG_INFO(std::format("Shields: disconnected (reason {}) during a meeting drain round, {:.1f}s after the last step: {}", reason, since, StepName(step)));
        if (reason == 10 && (step == (int)kStepKill || step == (int)kStepBodyReport)) {
            s_skipScriptedKill.store(true);
            LOG_INFO("Shields: the server called that action hacking even though the kill / report came from the host himself - meeting drain rounds do not kill / report a body any more (the first meeting is an emergency meeting)");
        }
    }

    // Called by the shush animation and the team / role screen hooks (every frame they run). Only counts, it never takes the lock.
    void OnIntroScreen() {
        if (State.Shields && State.ShieldsRunning) s_introCount.fetch_add(1);
    }

    // Called by the AmongUsClient.OnPlayerLeft hook the moment the game reports that somebody left. In a running game the player counts as gone
    // right away (the game keeps their player object a little while and does not always flag it as disconnected at once), and a slot of
    // Give Kill Immunity that was theirs is freed, so ProtectTick gives it to another crewmate on its next run.
    void OnXpGrant(int grantedXp) {
        s_lastGrant.store(grantedXp);
    }

    void OnPlayerLeft(uint8_t playerId) {
        if (!State.Shields || !State.ShieldsRunning || !IsHost() || !IsInGame()) return;
        s_crumb = "OnPlayerLeft";
        if (!IdIn(s_leftIds, playerId)) s_leftIds.push_back(playerId);
        s_quietUntil.store(Now() + kLeaveQuiet);   // the game is tearing the player's objects down: no new packets about players for a moment
        auto& v = State.KeepProtectedPlayers;
        const auto before = v.size();
        v.erase(std::remove(v.begin(), v.end(), playerId), v.end());
        LOG_DEBUG(std::format("Shields: player {} left the game{}", (int)playerId, v.size() != before ? " - its Give Kill Immunity slot is free" : ""));
        s_crumb = "after OnPlayerLeft (the game's own leave handling follows)";
    }

    // Takes a player out of the list (host tab "Remove", for somebody who left). A player who is still in the lobby shows up again as new.
    void RemovePlayer(const std::string& key) {
        std::lock_guard<std::mutex> lock(s_mtx);
        Tracked* t = Find(key);
        if (t == nullptr) return;
        LOG_INFO(std::format("Shields: {} removed from the list by hand", t->Name));
        EraseTracked((size_t)(t - s_players.data()));
    }

    // "Start Automation": a fresh cycle that keeps the players already listed with the stages they have (set by hand or seen so far).
    void StartAutomation() {
        std::lock_guard<std::mutex> lock(s_mtx);
        std::vector<Tracked> keep = s_players;
        ResetLocked();
        for (auto& t : keep) {
            t.NeedsCheck = false;
            t.Returned = false;
            t.ImpThisRound = false;
            t.Participated = false;
            t.PatchCheck = false;
            t.PatchReturned = false;
            t.UnreadRounds = 0;
            t.Stale = 0;
            t.Gain = 0;
        }
        s_players = std::move(keep);
    }

    // Called by the PlayerControl.SetLevel hook every time the game delivers a player's level. Only notes it down: it must never
    // wait for the main lock, the hook can run while Update is busy.
    void OnLevelReport(PlayerControl* pc, uint32_t rawLevel) {
        (void)rawLevel;
        try {
            if (pc == nullptr) return;
            std::lock_guard<std::mutex> lock(s_reportMtx);
            if (s_reports.size() >= 64) s_reports.erase(s_reports.begin());
            s_reports.push_back({ pc, Now() });
        }
        catch (...) {}
    }

    // Called by the PlayerControl.MurderPlayer hook for every kill that succeeded (the host side). Only notes it down.
    void OnMurder(PlayerControl* killer, PlayerControl* victim) {
        try {
            if (killer == nullptr || victim == nullptr || !State.Shields || !State.ShieldsRunning) return;
            std::lock_guard<std::mutex> lock(s_killMtx);
            if (s_kills.size() >= 32) s_kills.erase(s_kills.begin());
            s_kills.push_back({ killer, victim });
        }
        catch (...) {}
    }

    // Puts a player in a stage by hand (host tab). For a player the automation lost track of (left right after draining, or a lobby that
    // was already in the middle of a farm when the host took it over): from here on the mod detects them as usual.
    void SetPlayerStage(const std::string& key, PlayerStage stage) {
        std::lock_guard<std::mutex> lock(s_mtx);
        Tracked* t = Find(key);
        if (t == nullptr) return;

        t->NeedsCheck = false;
        t->Returned = false;
        t->UnreadRounds = 0;
        t->Stale = 0;
        t->Gain = 0;
        t->ImpThisRound = false;
        t->PatchCheck = false;
        t->PatchReturned = false;
        t->ManualPatched = false;
        t->XpLost = false;
        t->Patched = false;
        t->PatchedFor = -1;
        t->WentAway = false;
        t->QueueImp = false;

        switch (stage) {
        case PlayerStage::Waiting:      // has not had a turn: gets one
            t->HadImpostor = false;
            t->Armed = false;
            t->Best = 0;
            break;
        case PlayerStage::Draining:     // farmed and holds XP: the level checks start from the level they show now
            t->HadImpostor = true;
            t->Armed = true;
            t->Level = (t->Present && t->Shown > 0) ? t->Shown : t->Level;
            t->Best = (t->Present && t->Shown > 0) ? t->Shown : 0;
            break;
        case PlayerStage::Drained:      // out of the cycle until they leave and rejoin (an absent player counts as having left already)
            t->HadImpostor = true;
            t->Armed = false;
            t->XpLost = true;
            t->WentAway = !t->Present;
            t->SeenInLobby = t->Present;
            break;
        case PlayerStage::Patched:      // out of the cycle; the level does not clear it, choosing another stage does
            t->Patched = true;
            t->ManualPatched = true;
            t->PatchedFor = t->ClientId;   // no message for this one
            break;
        case PlayerStage::QueueImp:     // waiting for a turn, and first in line: one of the impostor slots of the next farm round is theirs
            t->HadImpostor = false;
            t->Armed = false;
            t->Best = 0;
            t->QueueImp = true;
            break;
        }
        static const char* kNames[] = { "waiting for a turn", "holds XP (draining)", "drained", "patched", "queued as impostor" };
        LOG_INFO(std::format("Shields: {} set to \"{}\" by hand", t->Name, kNames[(int)stage]));
    }

    Stage GetStage() { return s_stage; }
    Phase GetPhase() { return s_phase; }
    int GetRound() { return s_round; }
    int GetCycle() { return s_cycle; }

    float GetRoundSecondsLeft() {
        std::lock_guard<std::mutex> lock(s_mtx);
        if (!s_inRound || s_loadedAt < 0.f || s_meetingRound) return -1.f;   // a meeting round has no fixed length
        return (std::max)(0.f, RoundLimit() - (Now() - s_loadedAt));
    }

    // The length of the running round (0 when no round is running): for the progress bar.
    float GetRoundSecondsTotal() {
        std::lock_guard<std::mutex> lock(s_mtx);
        if (!s_inRound || s_loadedAt < 0.f || s_meetingRound) return 0.f;
        return RoundLimit();
    }

    std::string GetStatusText() {
        std::lock_guard<std::mutex> lock(s_mtx);
        switch (s_phase) {
        case Phase::Countdown: return "Starting the round (1s countdown)";
        case Phase::InRound: if (s_loadedAt < 0.f) return "Waiting for everybody to load in"; if (s_meetingRound) return "Drain round: calling the meeting"; return s_stage == Stage::Farm ? "Farm round running" : "Quick round running";
        case Phase::Ending: if (s_meetingRound && !s_fellBack) return "Drain round: voting the impostor out"; return "Ending the round";
        default: return s_status;
        }
    }

    std::vector<Row> GetRows() {
        std::lock_guard<std::mutex> lock(s_mtx);
        std::vector<Row> rows;
        for (const auto& t : s_players) {
            Row r;
            r.Key = t.Key;
            r.Stage = t.Patched ? PlayerStage::Patched : t.XpLost ? PlayerStage::Drained : t.QueueImp ? PlayerStage::QueueImp : t.HadImpostor ? PlayerStage::Draining : PlayerStage::Waiting;
            r.Name = t.Name;
            r.Level = (t.Present && t.Shown > 0) ? t.Shown : t.Level;
            r.Gain = t.Gain;
            r.Online = t.Present;
            if (t.Patched) { r.Status = t.ManualPatched ? "patched (set by hand)" : "patched"; r.Flagged = true; }
            else if (t.XpLost) { r.Status = "drained (leave and rejoin)"; r.Flagged = true; }
            else if (t.ImpThisRound || (s_inRound && KeyIn(s_roundImps, t.Key))) r.Status = "impostor this round";
            else if (t.HadImpostor) r.Status = t.Stale > 0 ? std::format("holds XP (no level up {}/{})", t.Stale, kStaleRounds) : std::string("holds XP");
            else if (t.QueueImp) r.Status = "queued as impostor";
            else r.Status = "waiting for a turn";
            if (!t.Present) r.Status += " (offline)";
            rows.push_back(std::move(r));
        }
        return rows;
    }

} // namespace Shields