#pragma once
// Glitch Lobby Search (Game tab > Utils): keeps creating lobbies, starts a game in each, ends it and looks at the saved level.
//   Level reset to 1 (saved level was above 1 before the game)  -> a glitched lobby: its code, IP and port are saved (Found Glitch Lobbies list,
//                                                                  SickoMenu/glitch-lobbies.txt, the server rotation and the Glitched Servers
//                                                                  list), and the search goes on with the next lobby (or stops, see Stop When Found).
//   Level did not reset                                          -> a normal lobby: left, next one.
// The lobbies are made on the servers of the rotation list, Lobbies Per Server of them on each, then the next server, round and round:
// an official region (Asia, Europe, North America: the game's own region switch) or a game server IP:port (the Custom Server override).
// A found IP:port joins the rotation by itself; a custom server whose lobbies stop resetting the level (Patched After normal lobbies in
// a row) is skipped from then on, a server that cannot make lobbies (3 failed attempts in a row) is rotated away from early.
#include <cstdint>
#include <string>

namespace GlitchSearch {
    void Update();                                                  // every frame, from InnerNetClient::Update
    void NoteXpGrant(int granted, int oldLevel, int newLevel);      // the server's grant for the game that just ended
    void CreateOn(const std::string& ip, uint16_t port);            // a lobby on exactly this game server (runtime override, the Custom Server Settings stay as they are)
    void EnsureDefaults();                                          // an empty rotation list gets Asia, Europe and North America
    std::string StatusLine();
    std::string TotalsLine();
}