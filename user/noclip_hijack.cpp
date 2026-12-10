#include "pch-il2cpp.h"
#include "noclip_hijack.h"
#include "_hooks.h"
#include "utility.h"
#include "state.hpp"
#include "game.h"
#include "logger.h"
#include <format>

// GameDataTypes byte values (not reverse-engineered in appdata/il2cpp-types.h as a named enum, so written as
// the plain Hazel/Among Us protocol constants: 1 DataFlag, 2 RpcFlag, 4 SpawnFlag, 5 DespawnFlag).
namespace {
    constexpr uint8_t kSpawnFlag = 4;
    constexpr uint8_t kDespawnFlag = 5;

    // A throwaway PlayerControl that aliases `realPlayer`'s PlayerId (and therefore its NetworkedPlayerInfo
    // entry) so it can carry one SetRole RPC the real PlayerControl isn't allowed to accept anymore. Spawning
    // it is what gives it a valid NetId (and a valid NetId for its PlayerPhysics child) - nothing before
    // calling InnerNetClient_CreateSpawnMessage() on it is safe to send.
    struct HijackVehicle {
        PlayerControl* pc = nullptr;
        SpawnGameDataMessage* spawnMsg = nullptr;

        bool Create(PlayerControl* realPlayer) {
            pc = (PlayerControl*)Object_1_Instantiate((Object*)(*Game::pAmongUsClient)->fields.PlayerPrefab, NULL);
            if (pc == nullptr) { LOG_DEBUG("[Hijack] could not instantiate the player prefab"); return false; }
            pc->fields.PlayerId = realPlayer->fields.PlayerId;
            pc->fields._.DespawnOnDestroy = false;
            spawnMsg = InnerNetClient_CreateSpawnMessage((InnerNetClient*)(*Game::pAmongUsClient), (InnerNetObject*)pc,
                (*Game::pAmongUsClient)->fields._.ClientId, SpawnFlags__Enum::None, NULL);
            if (spawnMsg == nullptr) { LOG_DEBUG("[Hijack] CreateSpawnMessage returned null"); Destroy(); return false; }
            return true;
        }

        void WriteSpawn(MessageWriter* writer) {
            MessageWriter_StartMessage(writer, kSpawnFlag, NULL);
            SpawnGameDataMessage_Serialize(spawnMsg, writer, NULL);
            MessageWriter_EndMessage(writer, NULL);
        }

        void WriteSetRole(MessageWriter* writer, RoleTypes__Enum role) {
            BeginSubMessage(writer, pc->fields._.NetId); // default flagType = RpcFlag, writes WritePacked(sourceNetId) for us
            MessageWriter_WriteByte(writer, (uint8_t)RpcCalls__Enum::SetRole, NULL);
            MessageWriter_WriteUShort(writer, (uint16_t)role, NULL);
            MessageWriter_WriteBoolean(writer, true, NULL); // canOverride - the whole point of the vehicle
            EndSubMessage(writer);
        }

        void WriteDespawn(MessageWriter* writer) {
            if (pc->fields.MyPhysics == nullptr) { LOG_DEBUG("[Hijack] the vehicle has no PlayerPhysics to despawn"); return; }
            MessageWriter_StartMessage(writer, kDespawnFlag, NULL);
            MessageWriter_WritePacked(writer, pc->fields.MyPhysics->fields._.NetId, NULL);
            MessageWriter_EndMessage(writer, NULL);
        }

        // The vehicle was only ever registered locally (CreateSpawnMessage assigns it a NetId and tracks it
        // on our own client); nobody else ever spawned it, so cleanup is just destroying our own copy.
        void Destroy() {
            if (pc == nullptr) return;
            Object_1_Destroy((Object*)Component_get_gameObject((Component_1*)pc, NULL), NULL);
            pc = nullptr;
            spawnMsg = nullptr;
        }
    };
}

namespace Hijack {

    void RevivePlayer(PlayerControl* target) {
        try {
            if (!IsHost() || target == nullptr) return;
            NetworkedPlayerInfo* info = GetPlayerData(target);
            if (info == nullptr || !info->fields.IsDead) return;
            const RoleTypes__Enum reviveRole = PlayerIsImpostor(info) ? RoleTypes__Enum::Impostor : RoleTypes__Enum::Crewmate;

            // self is just as locked by the "role already overridden once" restriction as anyone else, so this
            // always goes through the hijack vehicle too - broadcast, since a real revive should be visible to everyone
            HijackVehicle veh;
            if (!veh.Create(target)) return;

            MessageWriter* writer = BeginPackedMessage(-1);
            veh.WriteSpawn(writer);
            veh.WriteSetRole(writer, reviveRole);
            veh.WriteDespawn(writer);
            EndPackedMessage(writer);
            veh.Destroy();

            // we built the message by hand instead of going through the normal local-apply path, so our own
            // belief about the target needs the same fix the message just gave everyone else
            if (target == *Game::pLocalPlayer) PlayerControl_Revive(target, NULL); // also fixes up our own visuals/collider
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

            HijackVehicle veh;
            if (!veh.Create(target)) return;

            // addressed only to the target's own client (GameDataTo) - nobody else, host included, ever
            // receives any of this, so to everyone else `target` stays visibly alive and normal
            MessageWriter* writer = BeginPackedMessage(target->fields._.OwnerId);

            // "kill" them, from our own real PlayerControl, so their own client alone starts ghost-moving
            BeginSubMessage(writer, (*Game::pLocalPlayer)->fields._.NetId);
            MessageWriter_WriteByte(writer, (uint8_t)RpcCalls__Enum::MurderPlayer, NULL);
            MessageExtensions_WriteNetObject(writer, (InnerNetObject*)target, NULL);
            MessageWriter_WriteInt32(writer, (int32_t)MurderResultFlags__Enum::Succeeded, NULL);
            EndSubMessage(writer);

            veh.WriteSpawn(writer);
            veh.WriteSetRole(writer, realRole); // restore their real role so they don't look/play like a ghost - just noclip
            veh.WriteDespawn(writer);
            EndPackedMessage(writer);

            veh.Destroy();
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

            HijackVehicle veh;
            if (!veh.Create(target)) return;

            // same private, target-only message as GiveNoclip, just without the MurderPlayer step: setting
            // their role again (still only on their own client) is what clears their own IsDead locally
            MessageWriter* writer = BeginPackedMessage(target->fields._.OwnerId);
            veh.WriteSpawn(writer);
            veh.WriteSetRole(writer, realRole);
            veh.WriteDespawn(writer);
            EndPackedMessage(writer);

            veh.Destroy();
            State.NoclippedPlayers.erase(target->fields.PlayerId);
            LOG_DEBUG(std::format("[Hijack] removed noclip from player id {}", target->fields.PlayerId));
        }
        catch (...) {
            LOG_ERROR("Exception occurred in Hijack::RemoveNoclip");
        }
    }
}