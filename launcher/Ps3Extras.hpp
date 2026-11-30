#pragma once

#include <string>
#include <vector>

// The PS3 game page's tools, besides its patches (Ps3Patches.hpp):
// - updates and add-ons: .pkg files installed by RPCS3's own installer (the PS3 core's rpcs3_instalar_pkg);
// - "Preparar o jogo": the game's code compiled for this PC ahead of time, in the background (rpcs3_preparar);
// - how well it runs: RPCS3's public compatibility list (rpcs3.net/compatibility), kept a week;
// - its trophies: what RPCS3 keeps in dev_hdd0\home\00000001\trophy (TROPCONF.SFM and TROPUSR.DAT);
// - its saves: dev_hdd0\home\00000001\savedata\<serial>-..., and saves brought in from elsewhere;
// - where it stopped: RPCS3's savestates (rpcs3_estado_ao_fechar, rpcs3_continuar), experimental.
// Everything that runs the core blocks: run it off the thread that draws.
namespace Ranga {

struct Game;

// Installs the packages; the result for the player, in Portuguese.
std::wstring InstallPs3Packages(const std::wstring& root, const std::vector<std::wstring>& files);

// Compiles the game's code; the result for the player. Ps3Prepared: done once already (workspace\ps3-preparado.txt).
std::wstring PreparePs3Game(const std::wstring& root, const Game& game);
bool Ps3Prepared(const Game& game);

struct Ps3Compat {
    std::string status;  // Playable, Ingame, Intro, Loadable, Nothing; empty when not known
    std::string date;    // when RPCS3's testers last tried it
};
// What the list said last time (workspace\ps3-compat.txt), no network.
Ps3Compat ReadPs3Compat(const Game& game);
// Asks rpcs3.net when the kept answer is missing or older than a week. Blocks.
Ps3Compat FetchPs3Compat(const Game& game);
// "Jogável" and the like, and how it reads for the player.
const char* Ps3CompatName(const std::string& status);
const char* Ps3CompatText(const std::string& status);

struct Ps3Trophy {
    std::string name, detail;
    char grade = 'B';  // P(latinum), G(old), S(ilver), B(ronze)
    bool unlocked = false, hidden = false;
};
// The game's trophies, by its title as RPCS3's trophy files name it; empty when the game never opened here.
std::vector<Ps3Trophy> Ps3Trophies(const std::wstring& root, const Game& game);

std::wstring Ps3SavesFolder(const std::wstring& root);
// The game's save folders (its serial's).
std::vector<std::wstring> Ps3Saves(const std::wstring& root, const std::wstring& serial);
// A save folder from elsewhere (with its PARAM.SFO): copied in; one of the same name is kept aside first, never lost.
std::wstring ImportPs3Save(const std::wstring& root, const std::wstring& folder);

// The newest place the game stopped at (a .SAVESTAT under savestates\<serial>), or empty.
std::wstring Ps3LatestState(const std::wstring& root, const std::wstring& serial);
// Keeps the newest few, so they do not pile up.
void PrunePs3States(const std::wstring& root, const std::wstring& serial, size_t keep = 3);

}
