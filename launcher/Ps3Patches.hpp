#pragma once

#include <string>
#include <vector>

// The PS3's community patches (RPCS3's patch database: 60 FPS, skipped intros, fixes), per game. The database comes from
// rpcs3.net, where RPCS3's own patch window gets it, checked against the SHA-256 that comes with it, into
// bios\retroarch\rpcs3\patches\patch.yml. The PS3 core reads it with RPCS3's own patch engine: it lists a game's patches
// (rpcs3_listar_patches) and, before the game boots, switches on the ones the player chose (rpcs3_patches).
namespace Ranga {

struct Ps3Patch {
    std::string name, author, notes;
};

std::wstring Ps3PatchFile(const std::wstring& root);
// Downloads the database; empty on success, otherwise why not. It blocks: run it off the thread that draws.
std::string DownloadPs3Patches(const std::wstring& root);
// The patches for serial, listed by the PS3 core into workspace\ps3-patches.txt (kept for the game's page). Blocks.
std::vector<Ps3Patch> ListPs3Patches(const std::wstring& root, const std::wstring& serial, const std::wstring& workspace, std::string& error);
// What a previous listing left in workspace\ps3-patches.txt (no core run).
std::vector<Ps3Patch> ReadPs3Patches(const std::wstring& workspace);

// The recommended settings per game: RPCS3's official config database (api.rpcs3.net/config, the one its game list
// uses, about 2300 games), kept in bios\retroarch\rpcs3\config\config_database.json. Before a game boots it goes,
// filtered, to RPCS3's custom config of that game (custom_configs\config_<serial>.yml), which RPCS3 applies on top of
// config.yml. A custom config the player made himself (without Ranga's first line) is never touched.
std::wstring Ps3ConfigDbFile(const std::wstring& root);
// Downloads the database; empty on success, otherwise why not. Blocks.
std::string DownloadPs3ConfigDb(const std::wstring& root);
// Downloads it when it is missing or older than a week; quiet when it fails (the old one, if any, stays). Blocks.
void RefreshPs3ConfigDb(const std::wstring& root);
// The settings the database has for serial, already filtered (what Ranga would write), empty when none.
std::string Ps3RecommendedConfig(const std::wstring& root, const std::wstring& serial, bool keepAniso);
// Writes the game's recommended config (on) or takes Ranga's back out (off). keepAniso: the player left the texture
// filter on automatic, so the database's own choice for it is kept.
void ApplyPs3RecommendedConfig(const std::wstring& root, const std::wstring& serial, bool on, bool keepAniso);

}
