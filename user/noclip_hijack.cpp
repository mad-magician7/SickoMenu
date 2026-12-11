#include "pch-il2cpp.h"
#include "noclip_hijack.h"
#include "_hooks.h"
#include "utility.h"
#include "state.hpp"
#include "game.h"
#include "logger.h"
#include <format>
#include <cstring> // strncpy_s
#include <Windows.h> // for __try/__except + EXCEPTION_EXECUTE_HANDLER; already used the same way in includes/detours/*.cpp

// Host-only tools for reviving another player or giving them noclip - see noclip_hijack.h for why the
// "hijack vehicle" exists at all.
//
// History, for whoever next touches this:
// 1st attempt crashed: built one combined Spawn+SetRole+Despawn message via InnerNetClient_CreateSpawnMessage
//    + its Serialize call, invoked directly from a UI button click.
// 2nd attempt: suspected the two bindings above were wrong, replaced them with 3 SEPARATE calls
//    (InnerNetClient_Spawn, PlayerControl_RpcSetRole, InnerNetClient_Despawn), still from the UI thread.
//    Still crashed, on Instantiate itself - the class-name check showed the pointer was a perfectly valid
//    PlayerControl, so it wasn't a bad binding or a bad pointer: Object.Instantiate is main-thread-only in
//    Unity, and this was being called from the render thread, not Unity's main thread.
// 3rd attempt: fixed the real bug - noclip_hijack.h's RpcHijackRevive/GiveNoclip/RemoveNoclip push onto
//    State.rpcQueue like every other feature in this codebase, so Process() runs from InnerNetClient::Update
//    (a real Unity MonoBehaviour.Update(), always main-thread). No more crash - but reviving only took
//    effect locally: the target stayed dead for other clients, and an orphaned vehicle clone was left behind.
//    That's because this version still sent Spawn, SetRole and Despawn as 3 SEPARATE network messages -
//    nothing guarantees a receiving client processes them in that order, so a client that saw SetRole before
//    Spawn had nothing to apply it to (silently dropped), while the Spawn/Despawn pair never lined up either.
// 4th: back to ONE combined message carrying Spawn+SetRole+Despawn in order - matching what Hydra's
//    BatchedMessage does. Still only local: remote clients ignored it, and the clone stayed on the host.
// This version (5th) - three differences from Hydra's BatchedMessage that the 4th attempt still had:
//    (a) SPAWN WAS FRAMED TWICE. Hydra's QueueSpawn is just `spawn.Serialize(writer)` with NO StartMessage/
//        EndMessage around it (every other Queue* method brackets itself by hand, this one doesn't) -
//        BaseGameDataMessage.Serialize already writes its own [length][tag 4] frame. Wrapping it again made
//        the receivers read a Spawn whose body began with another frame header, so the message was garbage
//        to them and nothing (Spawn, SetRole, Despawn) took effect on any remote client.
//    (b) THE CLONE WAS NEVER DESTROYED LOCALLY. Your own broadcasts are not echoed back to you, so the
//        Despawn sub-message only cleans up OTHER clients. Hydra's QueueDespawn explicitly does
//        Object.Destroy(netObject.gameObject) on our side too (GiveNoclip does it right after FinishBatch).
//        Without that, the Instantiate()d PlayerControl stays in the scene - the duplicate "Chinarrant" you see,
//        also listed as a second player. It now gets destroyed on every exit path (success or failure).
//    (c) SPAWN OWNER. Hydra spawns the vehicle with owner = our own ClientId ("to be able to send RPCs on its
//        behalf"); this used -2. Now matches Hydra.
//    Every native call is still wrapped in a Windows SEH guard, so a bad call fails with a logged message
//    instead of crashing.
//
// A C++ catch(...) does NOT catch an access violation unless the whole project builds with /EHa, which this
// one doesn't - that's why a bad call used to take down the whole game rather than just failing this one
// feature. __try/__except catches it at the OS level regardless; this project already uses it successfully
// (includes/detours/*.cpp). The guard can't share a function with a C++ object that has a destructor
// (std::string, std::format's temporaries, etc. - MSVC rejects the mix, error C2712), so each guarded call
// lives in its own small function with nothing else in scope; LOG_DEBUG/std::format stay in the callers.
//
// Watch the log for "[Hijack]" lines; "native call threw" names the exact step and the raw exception code
// (0xC0000005 = access violation / bad pointer; anything else is a thrown exception, meaning the pointer was
// fine but this call wasn't allowed to happen).

namespace {
    constexpr uint8_t kDespawnFlag = 5; // GameDataTypes.DespawnFlag (Spawn has no constant here on purpose: Serialize writes its own frame)

    // ---- SEH-guarded native calls: no C++ objects with destructors in any of these ----------------------

    // Every managed object's first 8 bytes are a pointer to its Il2CppClass, and every Il2CppClass's 3rd
    // field is its name (const char*) - true for ANY type, regardless of which simplified "XClass" struct
    // this dump's headers declare for it elsewhere (see appdata/il2cpp-types.h's canonical Il2CppClass
    // struct). outName is a fixed buffer, not a std::string, so this can share scope with __try.
    bool SafeReadClassName(void* obj, char* outName, size_t outNameSize) {
        outName[0] = '\0';
        __try {
            if (obj == nullptr) return false;
            Il2CppClass* klass = *(Il2CppClass**)obj;
            if (klass == nullptr || klass->name == nullptr) return false;
            strncpy_s(outName, outNameSize, klass->name, _TRUNCATE);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Instantiates PlayerPrefab and does the vehicle's initial setup (PlayerId, DespawnOnDestroy) in one
    // guarded step. outExceptionCode is the raw Windows exception code on failure (0 means it didn't fail).
    bool SafeCreateVehicle(PlayerControl*& outVeh, uint8_t playerId, uint64_t& outPrefabAddr, DWORD& outExceptionCode) {
        outVeh = nullptr;
        outPrefabAddr = 0;
        outExceptionCode = 0;
        __try {
            Object* prefab = (Object*)(*Game::pAmongUsClient)->fields.PlayerPrefab;
            outPrefabAddr = (uint64_t)prefab;
            PlayerControl* veh = (PlayerControl*)Object_1_Instantiate(prefab, NULL);
            if (veh == nullptr) return false;
            veh->fields.PlayerId = playerId;
            veh->fields._.DespawnOnDestroy = false;
            outVeh = veh;
            return true;
        }
        __except (outExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // The PlayerPhysics child's NetId, read through its real type instead of the old PlayerControl* cast.
    bool SafeReadPhysicsNetId(PlayerControl* veh, uint32_t& outNetId) {
        outNetId = 0;
        __try {
            if (veh == nullptr || veh->fields.MyPhysics == nullptr) return false;
            outNetId = veh->fields.MyPhysics->fields._.NetId;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool SafeReadNetId(PlayerControl* pc, uint32_t& outNetId) {
        outNetId = 0;
        __try {
            outNetId = pc->fields._.NetId;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Writes the Spawn sub-message for `veh` into `writer`, using the real CreateSpawnMessage + Serialize -
    // the same pair InnerNetClient.Spawn uses internally - so the bytes are identical to a normal spawn, just
    // embedded as one part of our combined message instead of sent as its own packet. This is also what
    // assigns `veh` (and its PlayerPhysics child) a real NetId, needed by the two sub-messages after it.
    // NO StartMessage/EndMessage around Serialize: it frames itself (see the 5th-attempt note at the top).
    bool SafeWriteSpawn(MessageWriter* writer, PlayerControl* veh, int32_t ownerId, DWORD& outExceptionCode) {
        outExceptionCode = 0;
        __try {
            SpawnGameDataMessage* spawnMsg = InnerNetClient_CreateSpawnMessage(
                (InnerNetClient*)(*Game::pAmongUsClient), (InnerNetObject*)veh, ownerId, SpawnFlags__Enum::None, NULL);
            if (spawnMsg == nullptr) return false;
            SpawnGameDataMessage_Serialize(spawnMsg, writer, NULL);
            return true;
        }
        __except (outExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // A SetRole RPC addressed to `vehNetId`, with override=true. Since the vehicle has never had a role set
    // before, the override is accepted - unlike a second SetRole on the real player's own (already-
    // overridden-once) NetId, which the game just silently ignores. This is the one sub-message that actually
    // does the work; Spawn/Despawn only exist to give it a legal NetId to address and to clean up afterward.
    bool SafeWriteSetRole(MessageWriter* writer, uint32_t vehNetId, RoleTypes__Enum role) {
        __try {
            BeginSubMessage(writer, vehNetId); // default flagType = RpcFlag, writes WritePacked(sourceNetId) for us
            MessageWriter_WriteByte(writer, (uint8_t)RpcCalls__Enum::SetRole, NULL);
            MessageWriter_WriteUShort(writer, (uint16_t)role, NULL);
            MessageWriter_WriteBoolean(writer, true, NULL); // canOverride
            EndSubMessage(writer);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool SafeWriteMurder(MessageWriter* writer, uint32_t sourceNetId, InnerNetObject* target) {
        __try {
            BeginSubMessage(writer, sourceNetId);
            MessageWriter_WriteByte(writer, (uint8_t)RpcCalls__Enum::MurderPlayer, NULL);
            MessageExtensions_WriteNetObject(writer, target, NULL);
            MessageWriter_WriteInt32(writer, (int32_t)MurderResultFlags__Enum::Succeeded, NULL);
            EndSubMessage(writer);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Despawn sub-message for `netId` (the vehicle's PlayerPhysics child, matching Hydra's
    // QueueDespawn(hijackPlayer.MyPhysics) - not the vehicle's own PlayerControl NetId; clients clean that
    // part up on their own once nothing references it, same as Hydra relies on).
    bool SafeWriteDespawn(MessageWriter* writer, uint32_t netId) {
        __try {
            MessageWriter_StartMessage(writer, kDespawnFlag, NULL);
            MessageWriter_WritePacked(writer, netId, NULL);
            MessageWriter_EndMessage(writer, NULL);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool SafeBeginMessage(int32_t targetClientId, MessageWriter*& outWriter) {
        outWriter = nullptr;
        __try {
            outWriter = BeginPackedMessage(targetClientId);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool SafeEndMessage(MessageWriter* writer) {
        __try {
            EndPackedMessage(writer);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Abandons a half-built message without sending it (the failure paths in RunHijack used to leak it).
    void SafeAbortMessage(MessageWriter* writer) {
        __try {
            if (writer != nullptr) {
                EndPackedMessage(writer, false); // shouldSend = false: closes + recycles, sends nothing
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    // Destroys the vehicle on OUR side. Other clients get rid of theirs via the Despawn sub-message, but a
    // host never receives its own broadcast, so without this the Instantiate()d clone stays in the scene
    // (and in AllPlayerControls) forever. DespawnOnDestroy was already set to false in SafeCreateVehicle,
    // so destroying it does not touch the real player's NetworkedPlayerInfo.
    bool SafeDestroyVehicle(PlayerControl* veh) {
        __try {
            if (veh == nullptr) return false;
            GameObject* go = Component_get_gameObject((Component_1*)veh, NULL);
            if (go == nullptr) return false;
            Object_1_Destroy((Object*)go, NULL);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Destroys the vehicle when RunHijack returns by ANY path, including every early "return false".
    struct VehicleGuard {
        PlayerControl* veh;
        explicit VehicleGuard(PlayerControl* v) : veh(v) {}
        ~VehicleGuard() {
            if (veh != nullptr && !SafeDestroyVehicle(veh))
                LOG_ERROR("[Hijack] could not destroy the hijack vehicle - a duplicate player may be left in the scene");
        }
    };

    // ---- shared sequence: Instantiate -> open message -> [Murder] -> Spawn -> SetRole -> Despawn -> send ---

    // targetClientId: -1 broadcasts to everyone (Revive); a real client id makes it private (GiveNoclip/
    // RemoveNoclip). muderTarget: non-null writes a MurderPlayer sub-message first (GiveNoclip only).
    // Returns false (and logs exactly which step failed) without sending anything on any failure.
    bool RunHijack(PlayerControl* realPlayer, RoleTypes__Enum role, int32_t targetClientId, InnerNetObject* murderTarget, const char* logTag) {
        char className[128];
        Object* prefabPtr = (Object*)(*Game::pAmongUsClient)->fields.PlayerPrefab;
        if (SafeReadClassName(prefabPtr, className, sizeof(className)))
            LOG_DEBUG(std::format("[Hijack] [{}] PlayerPrefab (0x{:x}) is a '{}'", logTag, (uint64_t)prefabPtr, className));
        else
            LOG_ERROR(std::format("[Hijack] [{}] PlayerPrefab (0x{:x}) could not even be read as an object", logTag, (uint64_t)prefabPtr));

        PlayerControl* veh = nullptr;
        uint64_t prefabAddr = 0;
        DWORD exCode = 0;
        if (!SafeCreateVehicle(veh, realPlayer->fields.PlayerId, prefabAddr, exCode)) {
            LOG_ERROR(std::format("[Hijack] [{}] native call threw: Instantiate/setup (PlayerPrefab 0x{:x}, exception 0x{:x}{})",
                logTag, prefabAddr, exCode, exCode == 0xC0000005 ? " = ACCESS_VIOLATION" : " - thrown, not a bad pointer"));
            return false;
        }
        VehicleGuard vehicleGuard(veh); // destroys the clone locally when this function returns, however it returns
        LOG_DEBUG(std::format("[Hijack] [{}] vehicle instantiated for PlayerId {}", logTag, realPlayer->fields.PlayerId));

        MessageWriter* writer = nullptr;
        if (!SafeBeginMessage(targetClientId, writer) || writer == nullptr) {
            LOG_ERROR(std::format("[Hijack] [{}] native call threw: BeginPackedMessage", logTag));
            return false;
        }

        if (murderTarget != nullptr) {
            uint32_t localNetId = 0;
            SafeReadNetId(*Game::pLocalPlayer, localNetId);
            if (!SafeWriteMurder(writer, localNetId, murderTarget)) {
                LOG_ERROR(std::format("[Hijack] [{}] native call threw: writing MurderPlayer", logTag));
                SafeAbortMessage(writer);
                return false;
            }
        }

        // owner = our own client id, exactly like Hydra's QueueSpawn(hijackPlayer, AmongUsClient.Instance.ClientId)
        const int32_t myClientId = (*Game::pAmongUsClient)->fields._.ClientId;
        if (!SafeWriteSpawn(writer, veh, myClientId, exCode)) {
            LOG_ERROR(std::format("[Hijack] [{}] native call threw: writing Spawn (exception 0x{:x}{})",
                logTag, exCode, exCode == 0xC0000005 ? " = ACCESS_VIOLATION" : " - thrown"));
            SafeAbortMessage(writer);
            return false;
        }

        uint32_t vehNetId = 0;
        SafeReadNetId(veh, vehNetId);
        LOG_DEBUG(std::format("[Hijack] [{}] spawn sub-message written, vehicle NetId is {}", logTag, vehNetId));

        if (!SafeWriteSetRole(writer, vehNetId, role)) {
            LOG_ERROR(std::format("[Hijack] [{}] native call threw: writing SetRole", logTag));
            SafeAbortMessage(writer);
            return false;
        }

        if (veh->fields.MyPhysics != nullptr) {
            uint32_t physicsNetId = 0;
            if (!SafeReadPhysicsNetId(veh, physicsNetId) || physicsNetId == 0 || physicsNetId == 0xFFFFFFFFu) {
                // Never send a Despawn for a NetId we couldn't read - 0 / uint.MaxValue could name something else
                LOG_ERROR(std::format("[Hijack] [{}] could not read the vehicle's PlayerPhysics NetId ({}), aborting before anything is sent", logTag, physicsNetId));
                SafeAbortMessage(writer);
                return false;
            }
            if (!SafeWriteDespawn(writer, physicsNetId))
                LOG_ERROR(std::format("[Hijack] [{}] native call threw: writing Despawn (continuing anyway, the message is otherwise complete)", logTag));
        }
        else {
            LOG_DEBUG(std::format("[Hijack] [{}] vehicle had no PlayerPhysics yet to despawn", logTag));
        }

        if (!SafeEndMessage(writer)) {
            LOG_ERROR(std::format("[Hijack] [{}] native call threw: EndPackedMessage (sending the combined message)", logTag));
            return false;
        }
        LOG_DEBUG(std::format("[Hijack] [{}] combined message sent (to client {}, spawn owner {}); local vehicle destroyed on return", logTag, targetClientId, myClientId));
        return true;
    }
}

namespace Hijack {

    void RevivePlayer(PlayerControl* target) {
        try {
            if (!IsHost() || target == nullptr) return;
            NetworkedPlayerInfo* info = GetPlayerData(target);
            if (info == nullptr || !info->fields.IsDead) return;
            const RoleTypes__Enum reviveRole = PlayerIsImpostor(info) ? RoleTypes__Enum::Impostor : RoleTypes__Enum::Crewmate;

            LOG_DEBUG(std::format("[Hijack] RevivePlayer: player id {} as role {}", target->fields.PlayerId, (int)reviveRole));
            if (!RunHijack(target, reviveRole, -1, nullptr, "Revive")) return; // -1 = broadcast: a real revive should be visible to everyone

            // we built the message by hand instead of going through the normal local-apply path, so our own
            // belief about the target needs the same fix the message just gave everyone else
            if (target == *Game::pLocalPlayer) {
                // Reviving OURSELVES: Revive() alone is not enough. The SetRole above went out through the hijack
                // vehicle and is never delivered back to us, so our own client never processed it: our role stayed a
                // ghost role and State.RealRole (set by dPlayerControl_CoSetRole) stayed ImpostorGhost/CrewmateGhost.
                // InnerNetClient::Update turns "alive + ghost RealRole" into State.IsRevived, which forces the Ghost
                // layer on us every frame (= walking through walls) and hides the shadow quad. So our role has to
                // be fixed up locally - but ONLY locally. Do NOT use PlayerControl_RpcSetRole here (the previous
                // version did, and it got the host banned): Hydra's NPIShim exists precisely because, once the
                // hijack vehicle has been spawned, any real SetRole/Shapeshift RPC from us trips the anticheat.
                // RoleManager_SetRole is the local-only setter (same call InnerNetClient.cpp uses when it
                // resets our role); nothing is sent. The CoSetRole hook is bypassed, so RealRole is set by hand.
                PlayerControl_Revive(target, NULL); // also fixes up our own visuals/collider
                RoleManager_SetRole(Game::RoleManager.GetInstance(), target, reviveRole, NULL);
                info->fields.RoleType = reviveRole;
                State.RealRole = reviveRole;
                State.IsRevived = false; // don't wait a frame for Update() to recompute it
            }
            else { info->fields.RoleType = reviveRole; info->fields.IsDead = false; }

            LOG_DEBUG(std::format("[Hijack] revived player id {}", target->fields.PlayerId));
        }
        catch (...) {
            LOG_ERROR("Exception occurred in Hijack::RevivePlayer");
        }
    }

    void GiveNoclip(PlayerControl* target) {
        try {
            if (target == nullptr) return;
            if (target == *Game::pLocalPlayer) { State.NoClip = true; return; }
            if (!IsHost() || !IsInGame()) return;
            NetworkedPlayerInfo* info = GetPlayerData(target);
            if (info == nullptr || info->fields.IsDead) return;
            const RoleTypes__Enum realRole = info->fields.RoleType;

            LOG_DEBUG(std::format("[Hijack] GiveNoclip: player id {}, real role {}", target->fields.PlayerId, (int)realRole));
            // private (target's own client id only): everything here, murder included, is invisible to
            // everyone else, including us - target stays visibly alive and normal to the rest of the lobby
            if (!RunHijack(target, realRole, target->fields._.OwnerId, (InnerNetObject*)target, "GiveNoclip")) return;

            State.NoclippedPlayers.insert(target->fields.PlayerId);
            LOG_DEBUG(std::format("[Hijack] gave noclip to player id {}", target->fields.PlayerId));
        }
        catch (...) {
            LOG_ERROR("Exception occurred in Hijack::GiveNoclip");
        }
    }

    void RemoveNoclip(PlayerControl* target) {
        try {
            if (target == nullptr) return;
            if (target == *Game::pLocalPlayer) { State.NoClip = false; return; }
            if (!IsHost() || !IsInGame()) return;
            NetworkedPlayerInfo* info = GetPlayerData(target);
            const RoleTypes__Enum realRole = info != nullptr ? info->fields.RoleType : RoleTypes__Enum::Crewmate;

            LOG_DEBUG(std::format("[Hijack] RemoveNoclip: player id {}, real role {}", target->fields.PlayerId, (int)realRole));
            // same private, target-only message as GiveNoclip, just without the MurderPlayer step: setting
            // their role again (still only on their own client) is what clears their own IsDead locally
            if (!RunHijack(target, realRole, target->fields._.OwnerId, nullptr, "RemoveNoclip")) return;

            State.NoclippedPlayers.erase(target->fields.PlayerId);
            LOG_DEBUG(std::format("[Hijack] removed noclip from player id {}", target->fields.PlayerId));
        }
        catch (...) {
            LOG_ERROR("Exception occurred in Hijack::RemoveNoclip");
        }
    }
}