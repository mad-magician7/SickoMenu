#include "pch-il2cpp.h"
#include "glitchsearch.h"
#include "_hooks.h"
#include "utility.h"
#include "state.hpp"
#include "game.h"
#include "logger.h"
#include "_rpc.h"
#include "toasts.hpp"
#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>

namespace GlitchSearch {
    namespace {
        enum class Ph {
            Idle,          // decides what to do from where the game is
            Switching,     // the region was switched: a moment before the lobby is created
            Creating,      // Create Lobby was asked for (the game leaves the old session, opens Create Game and confirms)
            WaitLobby,     // confirmed, waiting for the lobby to appear
            LobbyReady,    // in the lobby: reads the level, then starts the game
            WaitGame,      // start game sent, waiting for the game to load
            Playing,       // in the game, ends it after Game Time
            WaitResult,    // end sent: waiting for the grant, then the level is read
            Cooldown       // waits (Lobby Gap / back-off), then the next lobby
        };

        constexpr float kCreateGiveUp = 45.f;       // Create Lobby never confirmed (stuck leaving / menu not ready)
        constexpr float kLobbyGiveUp = 25.f;        // confirmed, the lobby never appeared
        constexpr float kGameGiveUp = 25.f;         // start sent, the game never loaded
        constexpr float kResultGiveUp = 20.f;       // end sent, no XP grant seen
        constexpr float kLobbySettle = 1.5f;        // in the lobby for this long before the game is started
        constexpr float kRegionSettle = 1.5f;       // after a region switch, before the lobby is created
        constexpr float kBackoffStart = 10.f;       // first wait after a failed attempt, doubled every time in a row, up to kBackoffMax
        constexpr float kBackoffMax = 60.f;
        constexpr float kRateLimitWait = 90.f;      // the server answered "too many requests" / "too many games"
        constexpr int kTargetFailLimit = 3;         // failed attempts in a row on one server: the rotation moves on at once

        bool s_prevOn = false;
        Ph s_ph = Ph::Idle;
        float s_phAt = 0.f;
        float s_nextCreateAt = 0.f;
        float s_backoff = 0.f;
        int s_failsInRow = 0;
        int s_tested = 0, s_normal = 0, s_found = 0;
        bool s_savedSpoof = false;
        int s_levelBefore = -1;              // raw saved level before the test game of this lobby
        bool s_grantSeen = false;
        float s_grantAt = 0.f;
        int s_grantOld = -1, s_grantNew = -1, s_grantXp = -1;
        bool s_endSent = false;
        std::string s_status;

        // rotation
        int s_target = -1;                   // index in State.GlitchSearchTargets of the server in use (-1 = none applied yet)
        int s_lobbyTarget = -1;              // the server the lobby that is being tested was made on
        int s_visit = 0;                     // lobbies tested on the current server in this visit
        int s_targetFails = 0;               // failed attempts in a row on the current server
        bool s_haveSaved = false;            // server settings before the search (restored when it stops)
        bool s_ownsOverride = false;         // the search set State.ServerOverride* (cleared when it stops)
        // Create button: a lobby on one IP:port, the override is dropped once that lobby exists
        int s_createStage = 0;               // 0 none, 1 waiting for the create to be confirmed, 2 waiting for the lobby
        float s_createAt = 0.f;
        Il2CppObject* s_savedRegion = nullptr;

        // after a lobby was found with Stop When Found: get from the end screen back into the lobby
        bool s_returnToLobby = false;
        float s_returnAt = 0.f;
        float s_returnTry = -10.f;

        float Now() { return Time_get_realtimeSinceStartup(NULL); }

        bool ReadLevel(int& raw) {
            try {
                auto player = DataManager_get_Player(NULL);
                if (player == nullptr) return false;
                auto stats = PlayerData_get_Stats(player, NULL);
                if (stats == nullptr) return false;
                raw = (int)stats->fields.level;
                return true;
            }
            catch (...) { return false; }
        }

        bool Connected() {
            return *Game::pAmongUsClient != nullptr && (*Game::pAmongUsClient)->fields._.GameState != InnerNetClient_GameStates__Enum::NotJoined;
        }

        void SetPhase(Ph p) { s_ph = p; s_phAt = Now(); }

        std::string TimeText() {
            const std::time_t t = std::time(nullptr);
            std::tm tmv{};
            localtime_s(&tmv, &t);
            char buf[32];
            std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
            return buf;
        }

        std::string Last4(const std::string& code) { return code.size() > 4 ? code.substr(code.size() - 4) : code; }

        std::string Lower(std::string s) {
            for (auto& c : s) c = (char)std::tolower((unsigned char)c);
            return s;
        }

        // ---------------------------------------------------------------- official regions (the game's own ServerManager, by reflection)
        const MethodInfo* FindMethod(Il2CppObject* o, const char* name, int argc) {
            for (Il2CppClass* k = (Il2CppClass*)o->klass; k != nullptr; k = il2cpp_class_get_parent(k)) {
                const MethodInfo* m = il2cpp_class_get_method_from_name(k, name, argc);
                if (m != nullptr) return m;
            }
            return nullptr;
        }

        Il2CppObject* Invoke0(Il2CppObject* o, const char* name) {
            const MethodInfo* m = FindMethod(o, name, 0);
            if (m == nullptr) return nullptr;
            Il2CppException* exc = nullptr;
            Il2CppObject* r = il2cpp_runtime_invoke(m, o, nullptr, &exc);
            return exc == nullptr ? r : nullptr;
        }

        Il2CppObject* ServerManagerInstance() {
            static std::string typeName = translate_type_name("ServerManager, Assembly-CSharp");
            Type* t = Type_GetType(convert_to_string(typeName), NULL);
            Object_1__Array* inst = t != nullptr ? (Object_1__Array*)Object_1_FindObjectsOfType(t, NULL) : nullptr;
            if (inst == nullptr || inst->max_length <= 0) return nullptr;
            return (Il2CppObject*)inst->vector[0];
        }

        std::string RegionName(Il2CppObject* region) {
            if (region == nullptr) return "";
            Il2CppObject* n = Invoke0(region, "get_Name");
            return n != nullptr ? convert_from_string((String*)n) : std::string();
        }

        Il2CppObject* CurrentRegion(Il2CppObject* sm) { return sm != nullptr ? Invoke0(sm, "get_CurrentRegion") : nullptr; }

        // the region whose name is (or contains) `wanted`, from ServerManager.AvailableRegions
        Il2CppObject* FindRegion(Il2CppObject* sm, const std::string& wanted, std::string* all = nullptr) {
            Il2CppObject* arr = Invoke0(sm, "get_AvailableRegions");
            if (arr == nullptr) return nullptr;
            const uint8_t* base = (const uint8_t*)arr;
            const uint64_t len = *(const uint64_t*)(base + 0x18);   // Il2CppArray: header (16) + bounds (8) + max_length (8), data at +0x20
            if (len == 0 || len > 64) return nullptr;
            Il2CppObject* const* items = (Il2CppObject* const*)(base + 0x20);
            const std::string w = Lower(wanted);
            Il2CppObject* hit = nullptr;
            for (uint64_t i = 0; i < len; i++) {
                const std::string n = RegionName(items[i]);
                if (all != nullptr) *all += (all->empty() ? "" : ", ") + n;
                if (hit == nullptr && !n.empty() && (Lower(n) == w || Lower(n).find(w) != std::string::npos)) hit = items[i];
            }
            return hit;
        }

        // 0 = could not switch, 1 = already on it / switched
        int SwitchRegion(const std::string& wanted, bool& changed) {
            changed = false;
            try {
                Il2CppObject* sm = ServerManagerInstance();
                if (sm == nullptr) { LOG_INFO("GlitchSearch: ServerManager not found - cannot switch the region"); return 0; }
                std::string all;
                Il2CppObject* region = FindRegion(sm, wanted, &all);
                if (region == nullptr) { LOG_INFO(std::format("GlitchSearch: region '{}' not found (available: {})", wanted, all)); return 0; }
                if (!s_haveSaved || s_savedRegion == nullptr) s_savedRegion = CurrentRegion(sm);
                if (CurrentRegion(sm) == region) return 1;
                const MethodInfo* m = FindMethod(sm, "SetRegion", 1);
                if (m == nullptr) { LOG_INFO("GlitchSearch: ServerManager.SetRegion not found"); return 0; }
                void* args[1] = { region };
                Il2CppException* exc = nullptr;
                il2cpp_runtime_invoke(m, sm, args, &exc);
                if (exc != nullptr) { LOG_INFO("GlitchSearch: SetRegion threw"); return 0; }
                changed = true;
                LOG_INFO(std::format("GlitchSearch: region switched to {}", RegionName(region)));
                return 1;
            }
            catch (...) { LOG_INFO("GlitchSearch: exception while switching the region"); return 0; }
        }

        void RestoreServer() {
            if (s_ownsOverride) { State.ServerOverrideActive = false; s_ownsOverride = false; }
            if (!s_haveSaved) return;
            try {
                Il2CppObject* sm = ServerManagerInstance();
                if (sm != nullptr && s_savedRegion != nullptr && CurrentRegion(sm) != s_savedRegion) {
                    const MethodInfo* m = FindMethod(sm, "SetRegion", 1);
                    if (m != nullptr) {
                        void* args[1] = { s_savedRegion };
                        Il2CppException* exc = nullptr;
                        il2cpp_runtime_invoke(m, sm, args, &exc);
                        LOG_INFO("GlitchSearch: region restored");
                    }
                }
            }
            catch (...) {}
            s_haveSaved = false;
            s_savedRegion = nullptr;
        }

        // ---------------------------------------------------------------- the rotation
        bool Usable(int i) {
            if (i < 0 || i >= (int)State.GlitchSearchTargets.size()) return false;
            const auto& t = State.GlitchSearchTargets[i];
            return t.Enabled && !t.Patched && !t.Unavailable && (!t.Region.empty() || !t.Ip.empty());
        }

        int NextUsable(int from) {
            const int n = (int)State.GlitchSearchTargets.size();
            for (int k = 1; k <= n; k++) {
                const int i = ((from < 0 ? -1 : from) + k) % n;
                if (Usable(i)) return i;
            }
            return -1;
        }

        std::string TargetName(int i) {
            if (i < 0 || i >= (int)State.GlitchSearchTargets.size()) return "(current server)";
            const auto& t = State.GlitchSearchTargets[i];
            if (!t.Label.empty()) return t.Label;
            return t.Region.empty() ? std::format("{}:{}", t.Ip, t.Port) : t.Region;
        }

        // 0 = this server cannot be used, 1 = ready, 2 = ready after a region switch (give it a moment)
        int ApplyTarget(int i) {
            auto& t = State.GlitchSearchTargets[i];
            if (!s_haveSaved) {
                s_savedRegion = nullptr;
                s_haveSaved = true;
            }
            if (!t.Region.empty()) {
                State.ServerOverrideActive = false;   // the matchmaker picks the game server of the region
                s_ownsOverride = false;
                bool changed = false;
                if (SwitchRegion(t.Region, changed) == 0) return 0;
                return changed ? 2 : 1;
            }
            State.ServerOverrideActive = true;   // runtime only: the Custom Server Settings are not touched
            State.ServerOverrideIp = t.Ip;
            State.ServerOverridePort = t.Port;
            s_ownsOverride = true;
            return 1;
        }

        // Picks the server of the next lobby (the current one until Lobbies Per Server are made, a failing one is left early) and applies it.
        // false = nothing left to use (the search is stopped).
        bool PrepareNextLobby() {
            EnsureDefaults();
            const int n = (int)State.GlitchSearchTargets.size();
            if (s_target >= n) s_target = -1;
            int want = s_target;
            const int perServer = (std::max)(1, State.GlitchSearchLobbiesPerServer);
            if (State.GlitchSearchSwitchTo >= 0 && State.GlitchSearchSwitchTo < n) {
                want = State.GlitchSearchSwitchTo;
                State.GlitchSearchTargets[want].Unavailable = false;
                State.GlitchSearchTargets[want].Patched = false;
                s_visit = 0;
            }
            else if (want < 0 || s_visit >= perServer || s_targetFails >= kTargetFailLimit || !Usable(want)) {
                want = NextUsable(s_target);
            }
            State.GlitchSearchSwitchTo = -1;

            for (int tries = 0; tries <= n && want >= 0; tries++) {
                if (want == s_target && s_visit < perServer) { s_lobbyTarget = want; return true; }   // staying on the same server
                const int r = ApplyTarget(want);
                if (r != 0) {
                    LOG_INFO(std::format("GlitchSearch: lobbies now go to {} ({} per server)", TargetName(want), perServer));
                    s_target = want; s_visit = 0; s_targetFails = 0; s_lobbyTarget = want;
                    if (r == 2) { s_status = std::format("Switched to {}", TargetName(want)); SetPhase(Ph::Switching); }
                    return true;
                }
                State.GlitchSearchTargets[want].Unavailable = true;
                LOG_INFO(std::format("GlitchSearch: {} cannot be used - skipped", TargetName(want)));
                want = NextUsable(want);
            }
            return false;
        }

        void StopSearch(const char* why) {
            LOG_INFO(std::format("GlitchSearch: stopped ({}) after {} lobbies tested, {} glitched", why, s_tested, s_found));
            State.GlitchLobbySearch = false;
            if (s_ph == Ph::Creating) State.CreateLobby = false;
            s_ph = Ph::Idle;
            s_status = std::format("Stopped: {}", why);
            State.SpoofLevel = s_savedSpoof;
            RestoreServer();
            s_prevOn = false;
            State.Save();
        }

        // an attempt that went wrong (create stuck, lobby never appeared, game never loaded, no grant): wait a while (longer every time
        // in a row, the server refuses lobbies that are created too fast) and try the next lobby
        void Fail(const char* why, float minWait = 0.f) {
            s_failsInRow++;
            s_targetFails++;
            s_backoff = (std::min)(kBackoffMax, kBackoffStart * (float)(1 << (std::min)(s_failsInRow - 1, 3)));
            s_backoff = (std::max)(s_backoff, minWait);
            LOG_INFO(std::format("GlitchSearch: attempt failed ({}) on {} - {} in a row, next lobby in {:.0f}s", why, TargetName(s_lobbyTarget), s_failsInRow, s_backoff));
            if (s_targetFails >= kTargetFailLimit) LOG_INFO("GlitchSearch: this server keeps failing - the next lobby goes to the next server");
            State.CreateLobby = false;
            s_nextCreateAt = Now() + s_backoff;
            s_status = std::format("Attempt failed ({}) - next lobby in {:.0f}s", why, s_backoff);
            SetPhase(Ph::Cooldown);
        }

        // a lobby was tested: counts for the server it was made on
        void NoteResult(bool glitched) {
            s_tested++;
            s_visit++;
            s_failsInRow = 0;
            s_targetFails = 0;
            if (glitched) s_found++; else s_normal++;
            if (s_lobbyTarget < 0 || s_lobbyTarget >= (int)State.GlitchSearchTargets.size()) return;
            auto& t = State.GlitchSearchTargets[s_lobbyTarget];
            t.Tested++;
            if (glitched) { t.Found++; t.NormalInRow = 0; return; }
            t.NormalInRow++;
            // a game server (not a region) whose lobbies stopped resetting the level was patched: it is left out from now on
            if (t.Region.empty() && State.GlitchSearchPatchedAfter > 0 && t.NormalInRow >= State.GlitchSearchPatchedAfter) {
                t.Patched = true;
                LOG_INFO(std::format("GlitchSearch: {} ({}:{}) gave {} normal lobbies in a row - marked as patched, skipped from now on", TargetName(s_lobbyTarget), t.Ip, t.Port, t.NormalInRow));
            }
        }

        void AppendFile(const Settings::GlitchLobbyFind& f) {
            try {
                const auto dir = getModulePath(NULL).parent_path() / "SickoMenu";
                std::filesystem::create_directories(dir);
                std::ofstream out(dir / "glitch-lobbies.txt", std::ios::app);
                out << std::format("{} | code {} | ip {} | port {} | level {} -> {}\n", f.Time, f.Code, f.Ip, f.Port, f.LevelBefore + 1, f.LevelAfter + 1);
            }
            catch (...) { LOG_ERROR("GlitchSearch: could not write glitch-lobbies.txt"); }
        }

        void Found(int before, int after, const char* how) {
            Settings::GlitchLobbyFind f;
            try {
                f.Code = convert_from_string(InnerNet_GameCode_IntToGameName((*Game::pAmongUsClient)->fields._.GameId, NULL));
                f.Ip = convert_from_string((*Game::pAmongUsClient)->fields._.networkAddress);
                f.Port = (uint16_t)(*Game::pAmongUsClient)->fields._.networkPort;
            }
            catch (...) { LOG_ERROR("GlitchSearch: could not read the lobby code / server address"); }
            if (f.Code.size() > 4) f.Code = f.Code.substr(f.Code.size() - 4);   // the last 4 letters are what matters: they are made from the server's IP and port
            f.Time = TimeText();
            f.LevelBefore = before;
            f.LevelAfter = after;
            LOG_INFO(std::format("GlitchSearch: *** GLITCHED LOBBY *** code {} | {}:{} | level {} -> {} ({}) | made on {} | lobby #{}", f.Code, f.Ip, f.Port, before + 1, after + 1, how, TargetName(s_lobbyTarget), s_tested + 1));

            // Only the last 4 letters of a code say whether it is glitched (they are made from the server's IP and port, the first 2 mean
            // nothing): a server that is already in the Glitched Servers list is not a new find, it is only counted.
            bool known = false;
            for (const auto& sv : State.GlitchFarmServerList)
                if ((!f.Ip.empty() && sv.Ip == f.Ip && sv.Port == f.Port) || Last4(sv.Label) == f.Code) known = true;
            if (known) {
                LOG_INFO(std::format("GlitchSearch: {} ({}:{}) is a known glitched server again (lobby #{})", f.Code, f.Ip, f.Port, s_tested + 1));
                NoteResult(true);
                s_status = std::format("Glitched again: {} - next lobby", f.Code);
                s_nextCreateAt = Now() + (std::clamp)(State.GlitchSearchLobbyGap, 1.f, 120.f);
                SetPhase(Ph::Cooldown);
                return;
            }
            if (!f.Ip.empty()) {
                Settings::GlitchedServer sv;
                sv.Label = f.Code;   // the last 4 letters
                sv.Ip = f.Ip;
                sv.Port = f.Port;
                State.GlitchFarmServerList.push_back(sv);
            }
            AppendFile(f);
            NoteResult(true);
            State.Save();
            try {
                Toasts::AddToast("Glitch Lobby Search", std::format("Glitched lobby found: {} ({}:{})", f.Code, f.Ip, f.Port), ImVec4(0.3f, 1.f, 0.3f, 1.f));
            }
            catch (...) {}

            if (State.GlitchSearchStopOnFind) {
                s_status = std::format("FOUND: {} ({}:{})", f.Code, f.Ip, f.Port);
                State.GlitchLobbySearch = false;   // stays in this lobby
                s_prevOn = false;
                s_ph = Ph::Idle;
                State.SpoofLevel = s_savedSpoof;
                RestoreServer();
                // on the end screen: back into the lobby so the lobby can be played in
                if (!IsInLobby()) { s_returnToLobby = true; s_returnAt = Now(); s_returnTry = -10.f; }
            }
            else {
                s_status = std::format("Found {} ({}:{}) - next lobby", f.Code, f.Ip, f.Port);
                s_nextCreateAt = Now() + (std::clamp)(State.GlitchSearchLobbyGap, 1.f, 120.f);
                SetPhase(Ph::Cooldown);
            }
        }

        void ReturnToLobbyTick() {
            if (!s_returnToLobby) return;
            const float now = Now();
            if (IsInLobby() || !Connected() || now - s_returnAt > 30.f) { s_returnToLobby = false; return; }
            if (now - s_returnTry < 1.f) return;
            s_returnTry = now;
            try {
                static std::string typeName = translate_type_name("EndGameManager, Assembly-CSharp");
                Type* t = Type_GetType(convert_to_string(typeName), NULL);
                Object_1__Array* inst = t != nullptr ? (Object_1__Array*)Object_1_FindObjectsOfType(t, NULL) : nullptr;
                if (inst != nullptr && inst->max_length > 0) {
                    EndGameManager* mgr = (EndGameManager*)inst->vector[0];
                    if (mgr != nullptr && mgr->fields.Navigation != nullptr) {
                        EndGameNavigation_NextGame(mgr->fields.Navigation, NULL);
                        LOG_DEBUG("GlitchSearch: back to the lobby of the glitched lobby");
                    }
                }
            }
            catch (...) {}
        }

        void BeginCreate() {
            if (!PrepareNextLobby()) { StopSearch("no usable server left in the list"); return; }
            if (s_ph == Ph::Switching) return;   // a region was switched: the lobby is created a moment later
            State.CreateLobby = true;   // leaves the current session (if any), opens Create Game and confirms
            s_status = std::format("Creating lobby #{} on {} ({}/{})", s_tested + 1, TargetName(s_lobbyTarget), s_visit + 1, State.GlitchSearchLobbiesPerServer);
            SetPhase(Ph::Creating);
        }
    }

    void CreateOn(const std::string& ip, uint16_t port) {
        if (State.GlitchLobbySearch || ip.empty()) return;
        State.ServerOverrideActive = true;
        State.ServerOverrideIp = ip;
        State.ServerOverridePort = port;
        s_ownsOverride = false;
        State.CreateLobby = true;
        s_createStage = 1;
        s_createAt = Now();
    }

    void NoteXpGrant(int granted, int oldLevel, int newLevel) {
        s_grantSeen = true;
        s_grantAt = Now();
        s_grantXp = granted; s_grantOld = oldLevel; s_grantNew = newLevel;
    }

    void EnsureDefaults() {
        if (!State.GlitchSearchTargets.empty()) return;
        for (const char* r : { "Asia", "Europe", "North America" }) {
            Settings::GlitchSearchTarget t;
            t.Label = r;
            t.Region = r;
            State.GlitchSearchTargets.push_back(t);
        }
    }

    std::string StatusLine() { return s_status; }

    std::string TotalsLine() {
        if (s_tested == 0 && s_target < 0) return "";
        return std::format("{} lobbies tested, {} glitched, {} normal | now: {} ({}/{})", s_tested, s_found, s_normal, TargetName(s_target), s_visit, State.GlitchSearchLobbiesPerServer);
    }

    void Update() {
        ReturnToLobbyTick();

        // Create button: the IP:port override is dropped once the lobby exists (or the create gave up)
        if (s_createStage != 0) {
            const float t = Now() - s_createAt;
            if (s_createStage == 1 && !State.CreateLobby) { s_createStage = 2; s_createAt = Now(); }
            else if (s_createStage == 2 && ((IsInLobby() && t > 1.f) || t > 30.f)) { State.ServerOverrideActive = false; s_createStage = 0; }
            else if (s_createStage == 1 && t > 60.f) { State.ServerOverrideActive = false; s_createStage = 0; State.CreateLobby = false; }
            if (State.GlitchLobbySearch) s_createStage = 0;
        }

        // ---- switched on / off
        if (State.GlitchLobbySearch && !s_prevOn) {
            std::string why;
            if (State.PanicMode) why = "panic mode is on";
            else if (State.AutoLevelFarmActive) why = "Auto Level Farm is running";
            else if (State.Shields && State.ShieldsRunning) why = "Shields is running";
            int lvl = -1;
            if (why.empty() && !ReadLevel(lvl)) why = "the saved level cannot be read yet";
            else if (why.empty() && lvl > 0) State.GlitchSearchRealLevel = lvl;   // the real level, remembered
            // level 1 right now is fine when it is only what the last glitched lobby left behind (the real level is remembered)
            else if (why.empty() && State.GlitchSearchRealLevel <= 0) why = "your level is 1 and no real level is known - a reset cannot be seen";
            if (!why.empty()) {
                LOG_INFO(std::format("GlitchSearch: not started ({})", why));
                State.GlitchLobbySearch = false;
                s_status = std::format("Not started: {}", why);
                try { Toasts::AddToast("Glitch Lobby Search", "Not started: " + why, ImVec4(1.f, 0.4f, 0.4f, 1.f)); }
                catch (...) {}
                return;
            }
            s_prevOn = true;
            s_savedSpoof = State.SpoofLevel;
            State.SpoofLevel = false;   // the saved level has to be the real one
            // the rotation is the regions only (found game servers live in the Glitched Servers list): leftovers of earlier versions are dropped
            State.GlitchSearchTargets.erase(std::remove_if(State.GlitchSearchTargets.begin(), State.GlitchSearchTargets.end(),
                [](const Settings::GlitchSearchTarget& t) { return t.Region.empty(); }), State.GlitchSearchTargets.end());
            EnsureDefaults();
            for (auto& t : State.GlitchSearchTargets) { t.Unavailable = false; t.NormalInRow = 0; }
            s_tested = 0; s_normal = 0; s_found = 0; s_failsInRow = 0; s_backoff = 0.f;
            s_target = -1; s_lobbyTarget = -1; s_visit = 0; s_targetFails = 0;
            s_nextCreateAt = 0.f;
            s_returnToLobby = false;
            s_grantSeen = false; s_endSent = false;
            SetPhase(Ph::Idle);
            LOG_INFO(std::format("GlitchSearch: started - saved level {} (real level {}), {} server(s) in the rotation, {} lobbies on each", lvl + 1, State.GlitchSearchRealLevel + 1, State.GlitchSearchTargets.size(), State.GlitchSearchLobbiesPerServer));
        }
        else if (!State.GlitchLobbySearch && s_prevOn) {
            StopSearch("switched off");
            return;
        }
        if (!State.GlitchLobbySearch) return;

        if (State.PanicMode) { StopSearch("panic mode"); return; }
        if (State.AutoLevelFarmActive) { StopSearch("Auto Level Farm was switched on"); return; }
        if (State.Shields && State.ShieldsRunning) { StopSearch("Shields was started"); return; }

        const float now = Now();
        const float inPhase = now - s_phAt;
        const float gameSeconds = (std::clamp)(State.GlitchSearchGameSeconds, 1.f, 60.f);
        const float checkDelay = (std::clamp)(State.GlitchSearchCheckDelay, 0.5f, 30.f);
        const float gap = (std::clamp)(State.GlitchSearchLobbyGap, 1.f, 120.f);

        // The server refuses new lobbies / games when they are made too fast: wait it out
        if (State.LastDisconnectReason == DisconnectReasons__Enum::TooManyRequests || State.LastDisconnectReason == DisconnectReasons__Enum::TooManyGames) {
            State.LastDisconnectReason = DisconnectReasons__Enum::ExitGame;
            LOG_INFO("GlitchSearch: the server says too many requests / games - waiting");
            Fail("too many requests", kRateLimitWait);
            return;
        }

        switch (s_ph) {
        case Ph::Idle:
            if (IsInLobby() && IsHost()) { s_lobbyTarget = -1; SetPhase(Ph::LobbyReady); }   // a lobby that is already open is tested first
            else if (IsInGame() && IsHost()) {
                int lv = -1;
                if (ReadLevel(lv)) s_levelBefore = lv;
                s_lobbyTarget = -1;
                s_endSent = false; s_grantSeen = false;
                SetPhase(Ph::Playing);
            }
            else if (now >= s_nextCreateAt) BeginCreate();
            else s_status = std::format("Next lobby in {:.0f}s", s_nextCreateAt - now);
            break;

        case Ph::Switching:
            if (inPhase >= kRegionSettle) {
                State.CreateLobby = true;
                s_status = std::format("Creating lobby #{} on {} ({}/{})", s_tested + 1, TargetName(s_lobbyTarget), s_visit + 1, State.GlitchSearchLobbiesPerServer);
                SetPhase(Ph::Creating);
            }
            break;

        case Ph::Creating:
            if (!State.CreateLobby) SetPhase(Ph::WaitLobby);   // confirmed
            else if (inPhase > kCreateGiveUp) Fail("create never confirmed");
            break;

        case Ph::WaitLobby:
            if (IsInLobby() && IsHost()) SetPhase(Ph::LobbyReady);
            else if (inPhase > kLobbyGiveUp) Fail("the lobby never appeared");
            break;

        case Ph::LobbyReady: {
            if (!IsInLobby()) { if (inPhase > kLobbyGiveUp) Fail("lost the lobby"); break; }
            if (!IsHost()) { s_nextCreateAt = now; SetPhase(Ph::Cooldown); break; }
            if (inPhase < kLobbySettle) { s_status = "In the lobby - starting soon"; break; }
            int lv = -1;
            if (!ReadLevel(lv)) { if (inPhase > kLobbyGiveUp) Fail("the saved level cannot be read"); break; }
            s_levelBefore = lv;
            s_grantSeen = false; s_endSent = false;
            AmongUsClient_KickNotJoinedPlayers(*Game::pAmongUsClient, NULL);
            InnerNetClient_SendStartGame((InnerNetClient*)(*Game::pAmongUsClient), NULL);
            s_status = std::format("Lobby #{} on {}: game started (level {})", s_tested + 1, TargetName(s_lobbyTarget), lv + 1);
            SetPhase(Ph::WaitGame);
            break;
        }

        case Ph::WaitGame:
            if (IsInGame()) SetPhase(Ph::Playing);
            else if (!Connected()) Fail("lost the connection while starting");
            else if (inPhase > kGameGiveUp) Fail("the game never loaded");
            break;

        case Ph::Playing:
            if (!Connected() || !IsInGame()) {
                if (inPhase > 3.f) Fail("the game closed by itself");
                break;
            }
            if (!s_endSent) {
                const float left = gameSeconds - inPhase;
                s_status = std::format("Lobby #{} on {}: ending the game in {:.0f}s", s_tested + 1, TargetName(s_lobbyTarget), (std::max)(0.f, left));
                if (left <= 0.f) {
                    s_endSent = true;
                    s_grantSeen = false;
                    State.rpcQueue.push(new RpcSetRole(*Game::pLocalPlayer, RoleTypes__Enum::Impostor));
                    State.rpcQueue.push(new SetRole(RoleTypes__Enum::Impostor));
                    State.rpcQueue.push(new RpcEndGame(GameOverReason__Enum::ImpostorsByKill));
                    LOG_DEBUG("GlitchSearch: end game sent");
                    SetPhase(Ph::WaitResult);
                }
            }
            break;

        case Ph::WaitResult: {
            s_status = std::format("Lobby #{} on {}: waiting for the XP result", s_tested + 1, TargetName(s_lobbyTarget));
            if (s_grantSeen && now - s_grantAt >= checkDelay) {
                // The verdict is the level AFTER the game: a glitched lobby leaves it at 1 (it stays at 1 until a game is ended in the next
                // lobby), a normal lobby gives the real level back.
                int lv = -1;
                if (!ReadLevel(lv)) { Fail("the saved level cannot be read"); break; }
                const int shownBefore = s_levelBefore > 0 ? s_levelBefore : State.GlitchSearchRealLevel;
                if (lv == 0) { Found(shownBefore, lv, "the level is 1 after the game"); break; }
                if (lv != State.GlitchSearchRealLevel) { State.GlitchSearchRealLevel = lv; State.Save(); }
                NoteResult(false);
                LOG_INFO(std::format("GlitchSearch: lobby #{} on {} is a normal lobby (level {} -> {}, grant {} xp, grant level {} -> {}) - next one", s_tested, TargetName(s_lobbyTarget), s_levelBefore + 1, lv + 1, s_grantXp, s_grantOld + 1, s_grantNew + 1));
                s_nextCreateAt = now + gap;
                SetPhase(Ph::Cooldown);
            }
            else if (!s_grantSeen && inPhase > kResultGiveUp) Fail("no XP result after the game ended");
            break;
        }

        case Ph::Cooldown:
            if (now >= s_nextCreateAt) BeginCreate();
            else s_status = std::format("{} tested, next lobby in {:.0f}s", s_tested, s_nextCreateAt - now);
            break;
        }
    }
}