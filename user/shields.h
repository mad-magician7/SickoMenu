#pragma once
// Shields game mode: hosts a shield-breaking XP farm round after round without any clicking.
//
//   Farm stage  - no minimum player count. The host is always a crewmate. Every impostor needs a crewmate of its own to farm
//                 XP on, so a round has at most half the lobby (host included, rounded down) as impostors, capped by Max
//                 Impostors (4 at most): a lobby of 2-3 is 1 impostor, 4-5 is 2, 6-7 is 3, 8 or more is 4 (5 players: 2 then 2, 4: 2 then 1,
//                 7: 3 then 3). Players who have not had a turn yet this cycle are picked, everybody else is crew. After the first
//                 pass, a player who comes back from draining waits for a partner (drain rounds go on until a second player has
//                 drained) so two or three farm together. In a small lobby (4 players or fewer, you included) nobody waits for a partner: a lone player waiting for a turn is farmed alone with 1 impostor.
//                 2 seconds after the round has loaded the host puts one crewmate per impostor (never
//                 more than 4; 3 was the old limit, the anticheat may disconnect the host above it) on the Players tab list "Give Kill Immunity". The list can be
//                 edited by hand during the round: a player taken off is not put back, a player added counts towards the 4. A slot
//                 only moves to another crewmate when its player leaves or dies. The host itself is only a target when there are
//                 fewer crewmates than impostors (2 or 4 players, ...).
//                 After a farm round the host waits for the same players to be back (up to the Auto Start timer), sends the
//                 "Player's with XP / without XP" list after 7s and starts the next round no earlier than the "Discussion Timer" (time for the lobby to talk).
//   Drain stage - once everybody has had a turn, everyone who holds XP is put in a quick round (1s start countdown). With Drain By
//                 Meeting (default) the host is the only impostor: 1s after the game has loaded (intro over) he calls a meeting and, when
//                 the meeting screen is up, Overrule Delay seconds later he is voted out: Eject By Vote Off (default) makes every player vote for him, so everybody sees the normal vote result; Eject By Overrule makes the host overrule the meeting like a Judge (the other players' screens can show that as a skipped meeting). Only one of the two is ever sent, and the game is ended with crewmates win by vote once every screen is over (vote / overrule screen, then the exile screen, then a short pause) instead of waiting for the game's own end, without the
//                 wait a timed end has (3+ players; with fewer the round is timed). Shields lets that meeting through (it blocks meetings otherwise, and a meeting is also dropped when
//                 the impostors are as many as the crewmates). If no meeting opens or the game does not end afterwards, the round is ended
//                 with the normal end (host impostor, impostors win - the same end farm rounds use) after 30 seconds. Drain By Timer skips the meeting: the round just lasts the Drain Length (host tab, 30 seconds at least) after the game has loaded and is ended with that normal end. A drain round never sends the hide and seek end any more: after the game had loaded the server disconnected the host with the reason Hacking for it. The host waits for everybody to rejoin and repeats.
//   Meeting drain round (Drain By Meeting): the impostor is a random player who holds XP, the host stays a crewmate. 5 seconds after the game has loaded
//                 the HOST kills a random crewmate himself (his own player, the same call as the Players tab "Kill" button: a kill sent in the name of
//                 another player is what the server disconnected the host for, reason 10 "Hacking"), a random player (never the host) reports the body, and
//                 the meeting runs on the game's own Discussion / Voting Time. Meetings Per Drain Round says how many meetings the round has: in all but the
//                 last one everybody skips and a random player calls the next one (an emergency meeting, after its cooldown); in the last one everybody votes
//                 for the impostor. The game is ended once every screen is over, never before the 30 seconds the server pays XP for. Needs 4 players alive.
//   Waiting (alone in the lobby, or for a drained player who does not come back, a hold, a rejoin wait) - when the lobby timer
//                 (Show Lobby Timer) is down to 1:30 (counting the length of the last round off it) and no round is about to start, a quick game is played and ended right away so the lobby
//                 stays open: friends can join hours later. The timer starts again at 10:00 afterwards. The quick game judges nobody and
//                 changes nothing of the cycle: the waiting simply goes on.
//   Chat: every drained / patched message is its own message and goes out 1s after its player is back in the lobby. Up to 5 messages 1s apart, then a 3.5s pause (the server kicks
//                 for too many in a row without a 3s break), then the next 5, and so on. The XP list goes out 7s after the lobby is back, and only once nothing else is queued.
//   Farm round without impostors: when every impostor of a farm round has left the game (20 seconds after it loaded at the earliest, 3 seconds
//                 after the last one went) the round is ended and the cycle goes on as usual.
//   Kills: a farm round impostor who kills (the shield failed) farms on another crewmate when there is one for every impostor; if not (nobody left to farm on) they stop counting as a farmer (nothing is sent for them, they are not ghosted). If that happened less than 120 seconds after the game loaded they
//                 got no XP: they wait for a turn again. When every impostor that is left has killed the round is ended; if all of them killed in
//                 under 120 seconds it gave nobody XP (nobody's XP is checked after it).
//   Partners: a lobby of 5-8 players never farms with a lone impostor, a lobby of 9 or more needs three players waiting for a turn: while somebody holds XP
//                 the round that would be too small is a drain round first, so a drained player comes back and they farm together (also in the first pass). The
//                 host never waits for more players to JOIN for that: the round starts with the lobby as it is, with as many impostors as fit (half the lobby,
//                 at most Max Impostors: 2 in a lobby of 4, 3 in 6, 4 in 8), and with nobody left to drain the players who are there are farmed as they are.
//   Leavers: nobody is taken out of the list while a game runs (that could hitch the farm); a player who is not in the lobby when the next round starts (they did not come back after the last one) is taken out of
//                 the list once everybody is back in the lobby. They show up as a new player if they join again.
//   Short rounds: a round (not a meeting drain round) that is ended less than 30 seconds after the game loaded (a farm round: or less than
//                 the Round Length, when that is shorter) gave nobody any XP: no level is checked after it, and the players who were impostors in a
//                 farm round wait for a turn again instead of holding XP. A meeting drain round is always checked, however short it was.
//   Patched: every player who played a round in this lobby is judged once they are back after it (about 1.5s after they
//   returned), farmed or not, and no round starts before that is known. The level somebody joins with means nothing (a 5000
//   account resets to level 1 after its first round). A level that is still above 100 after a round means the account is
//   patched: it is announced in the lobby chat with "They may rejoin in Ns" (the same Rejoin After Drain time a drained
//   player gets) and no round starts before that time is over.
//   Stages by hand: every player in the host tab list can be put in a stage by hand (waiting for a turn / holds XP / drained /
//   patched), for a player the mod lost track of or a lobby that was already farming when the host took it over.
//   XP tracking only covers players who farmed, after every round: a level that stops rising twice in a row means the
//   XP is drained (every player drains at their own pace, depending on how much XP they hold). A drained player is told
//   "They may rejoin in Ns" and the next farm round does not start before that time is over.
//   A farmed player who leaves for real (not the normal rejoin after a round) is counted as never farmed.
//
//   Freeze Farmers (toggle in the host tab, off by default): in a farm round the impostors and the crewmate each of them farms on (the players on the
//                 Give Kill Immunity list) are teleported to a vent 2 seconds after the round has loaded and cannot move any more, so nobody can run away from
//                 the shield. Every impostor and its crewmate get a vent of their own (up to 4 pairs), everybody else moves as usual. The freeze is Hydra's
//                 "Freeze Player": the game options are sent to that one client only with the player speed set to almost nothing (the host's own options are not
//                 touched). Everybody but the host is first sent into the vent and taken out of it 0.4s later (SickoMenu users' "Resist Unauthorized Teleports" ignores a boot from a vent unless they are in one). A frozen player is released when the round ends, when somebody is taken off the list, when an impostor has killed and is done,
//                 or when the automation is paused or stopped. The host is only teleported (when he is a target), never frozen.
//
//   Lobby capacity: the lobby holds Lobby Capacity players (4-15) from the moment the mode is selected (also while the automation is not
//                 running), during the games as well. The server does not keep to it by itself, so the host kicks the newest NEW player while
//                 the lobby holds more than that (players who farmed, came back after a round or were in before the value was set are never
//                 kicked: when one of them comes back to a full lobby a new player makes room for him).
//
// All of it only runs while hosting with Game Mode set to Shields (State.Shields).

#include <string>
#include <vector>

namespace Shields {

    enum class Stage : int { Farm = 0, Drain = 1 };
    enum class Phase : int { Idle = 0, WaitingForPlayers, Countdown, InRound, Ending };

    // What a player is in the cycle; also what can be chosen by hand in the host tab.
    enum class PlayerStage : int { Waiting = 0, Draining, Drained, Patched, QueueImp };   // QueueImp: gets an impostor slot in the next farm round

    struct Row {
        std::string Key;            // identifies the player for SetPlayerStage
        PlayerStage Stage = PlayerStage::Waiting;
        std::string Name;
        int Level = 0;
        int Gain = 0;
        bool Online = false;
        bool Flagged = false;       // patched / XP lost / left: out of the cycle
        std::string Status;
    };

    // Shields selected, "Start Automation" is on, we are the host, not in panic mode and the Auto Level Farm is not running.
    bool IsActive();
    // Always false. Only kept so an older PlayerControl.cpp that still calls it builds; Shields uses "Give Kill Immunity" now.
    bool WantsKillImmunity();

    // Per frame, from InnerNetClient::Update (any scene).
    void Update();
    // Per frame, from GameStartManager::Update (lobby only). Presses "start" with a 1 second countdown when it is time.
    void LobbyTick(GameStartManager* gsm);

    // Called by the PlayerControl.SetLevel hook whenever the game delivers a player's level (the level of a returning player is
    // only read after that, before it the game shows the default level 1).
    void OnLevelReport(PlayerControl* pc, uint32_t rawLevel);

    // Called by the PlayerControl.MurderPlayer hook for every kill that succeeded (host side): a farm round impostor who kills and has nobody left to farm on stops counting as a farmer.
    void OnMurder(PlayerControl* killer, PlayerControl* victim);

    // Takes a player out of the list (somebody who left).
    void RemovePlayer(const std::string& key);

    // Called by the shush animation and the team / role screen hooks: a quick round ends the moment one of them shows.
    void OnIntroScreen();

    // True while a drain round that ends with a meeting is running (Drain By Meeting). The PlayerControl meeting hooks let that round's
    // meeting through (Shields normally blocks meetings), also with only 2 or 3 players in the lobby.
    bool AllowsMeeting();
    // True while a drain round runs: the PlayerControl hooks drop the kills of every player but the host (the scripted kill is the host's own).
    bool BlocksPlayerKills();

    // Called by the AmongUsClient.OnPlayerLeft hook (host, in a game): the player counts as gone at once and their Give Kill Immunity slot goes to another crewmate.
    void OnPlayerLeft(uint8_t playerId);
    // Called by the MeetingHud.CastVote hook (host): in a meeting drain round every vote players cast on their own is rewritten: -1 = leave it,
    // otherwise the id it goes to (253 = skip in all meetings but the last, the impostor in the last one).
    int RedirectVote(uint8_t voterId, uint8_t suspectId);

    // Players tab, host only: Freeze Player / Unfreeze Player. The player's speed is set to almost nothing for that client only (Hydra's "Freeze Player").
    // IsFrozen is also true for the players the Freeze Farmers automation has frozen; letting one go by hand keeps him free for the rest of the round.
    bool IsFrozen(uint8_t playerId);
    void FreezePlayer(PlayerControl* pc);
    void UnfreezePlayer(PlayerControl* pc);

    // Called at every game end with what the server paid the host (-1 = unknown). A meeting drain round that paid 0 XP does not count: nobody is judged for it.
    void OnXpGrant(int grantedXp);
    // Called by the disconnect hooks (any thread, no lock). Logs after which step of a meeting drain round the host was disconnected.
    void OnDisconnected(int reason);

    // Called by the EndGameManager.ShowButtons hook (the end screen is up with its buttons, host only): "next game" is pressed End Screen Time
    // seconds later (the XP / level screen stays up that long), straight away when that is 0.
    void OnEndScreen(EndGameManager* mgr);

    // Whether the game may end by itself right now (read by the GameManager.RpcEndGame hook while Shields runs, instead of the Disable Game
    // Ending toggle): only in a meeting drain round (3+ players). Farm and timed drain rounds keep it alive.
    bool AllowsGameEnd();

    // Puts a player (Row::Key) in a stage by hand. The automation carries on from there.
    void SetPlayerStage(const std::string& key, PlayerStage stage);

    // "Start Automation": a fresh cycle that keeps the listed players with their stages (the list is filled and the stages can be set
    // by hand as soon as Shields is selected and we are the host, the automation does not have to run for that).
    void StartAutomation();

    // Forget the current cycle (new lobby, mode switched off, or the "Restart Cycle" button).
    void Reset();

    // For the host tab.
    Stage GetStage();
    Phase GetPhase();
    int GetRound();
    int GetCycle();
    float GetRoundSecondsLeft();
    float GetRoundSecondsTotal();   // length of the running round (for the progress bar), 0 when none    // < 0 when no round is running
    std::string GetStatusText();
    std::vector<Row> GetRows();
}