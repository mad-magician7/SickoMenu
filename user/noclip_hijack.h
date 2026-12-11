#pragma once
// Host-only tools for reviving another player or giving them noclip, ported from Hydra's Utilities.cs
// (RevivePlayer / GiveNoclip, https://github.com/MrDiamond64/Hydra), since the game only lets a role be
// overridden with a non-ghost role once (the intro's own SetRole). A plain RpcSetRole back to a living role
// is silently ignored for anyone whose role was already set that way before - that's why SickoMenu's own
// RpcRevive (rpc/RpcMurderPlayer.cpp) only reliably works on yourself.
//
// The workaround ("NPI hijack"): spawn a throwaway PlayerControl that shares the target's PlayerId (so it
// reads/writes the same NetworkedPlayerInfo entry) but has never had a role set, send the SetRole through
// THAT object instead, then despawn it. It never appears on anyone's screen as a player - it exists only
// long enough to carry that one RPC.
//
// Give/Remove NoClip additionally sends everything in a message addressed to the target player only (a
// Hazel "GameDataTo", not "GameData"), so nobody else - including the host - ever sees them die or come
// back: only the target's own client believes it happened, which is what lets them walk through walls
// without anyone else noticing. Revive is sent to everyone instead, since a real revive should be visible
// to the whole lobby.
//
// Untested: this hasn't been run against a live game. Watch the log for "[Hijack]" lines if something
// doesn't take effect.

// No forward declaration of PlayerControl here: this project's precompiled header (framework/pch-il2cpp.h)
// does `using namespace app;`, so plain `PlayerControl` already means `app::PlayerControl` everywhere this
// header is included. A second, unrelated forward declaration here would make the name ambiguous - which is
// exactly the "'PlayerControl': ambiguous symbol" / "cannot convert from 'app::PlayerControl *' to
// 'PlayerControl *'" errors this file caused the first time around. Every .cpp that includes this header
// already includes pch-il2cpp.h first (the project's own convention), so the real type is already complete
// by the time this header is read.
#include <cstdint>
#include "_rpc.h" // for RPCInterface, used by the three Rpc* wrapper classes below

namespace Hijack {
    // Host-only. Brings a dead player back for the whole lobby (their own screen included). No-op if they
    // are not actually dead, or if we're not the host.
    void RevivePlayer(PlayerControl* target);

    // Host-only, in-game only. Makes `target` privately unable to collide with walls on their own screen,
    // without anyone else (the host included) seeing them die. Calling it on yourself just flips the
    // existing self NoClip setting instead, since you don't need any of this trickery on your own client.
    void GiveNoclip(PlayerControl* target);

    // The opposite of GiveNoclip: privately restores the target's own collision, again without anyone else
    // seeing anything happen. Only meaningful for a player GiveNoclip was actually used on.
    void RemoveNoclip(PlayerControl* target);
}

// RPCInterface wrappers so the three functions above run from State.rpcQueue's drain point in
// InnerNetClient::Update - a real Unity MonoBehaviour.Update(), guaranteed to run on the main thread - instead
// of inline from whatever thread a UI button click runs on (the DirectX/ImGui render hook here, not Unity's
// main thread). UnityEngine.Object.Instantiate specifically requires the main thread; calling it from the
// render thread is what was producing a deterministic 0xC0000005 on an otherwise perfectly valid pointer.
// Every other feature in this codebase already goes through this same queue for exactly this reason - these
// three classes are the only thing noclip_hijack.cpp was missing to follow that convention. Push these from
// the UI (State.rpcQueue.push(new RpcHijackRevive(target));), never call the Hijack:: functions directly.
class RpcHijackRevive : public RPCInterface {
    PlayerControl* target;
public:
    explicit RpcHijackRevive(PlayerControl* target) : target(target) {}
    void Process() override { Hijack::RevivePlayer(target); }
};
class RpcHijackGiveNoclip : public RPCInterface {
    PlayerControl* target;
public:
    explicit RpcHijackGiveNoclip(PlayerControl* target) : target(target) {}
    void Process() override { Hijack::GiveNoclip(target); }
};
class RpcHijackRemoveNoclip : public RPCInterface {
    PlayerControl* target;
public:
    explicit RpcHijackRemoveNoclip(PlayerControl* target) : target(target) {}
    void Process() override { Hijack::RemoveNoclip(target); }
};