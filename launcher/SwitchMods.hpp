#pragma once

#include <string>
#include <vector>

// The Switch game's mods and cheats, the way Eden reads them: bios\retroarch\eden\load\<title id>\<mod name>\ with
// exefs (code patches), romfs (replaced game files) and/or cheats (<build id>.txt). A mod switched off is moved to
// load-desligados\<title id>\, where Eden does not look; switched on, back. Nothing is ever deleted here: the player
// removes a mod by deleting its folder ("Abrir a pasta").
namespace Ranga {

struct SwitchMod {
    std::wstring name;
    bool on = true;
    bool code = false, files = false, cheats = false;  // exefs, romfs, cheats
};

std::wstring SwitchModsFolder(const std::wstring& root, const std::wstring& titleId);
std::vector<SwitchMod> ListSwitchMods(const std::wstring& root, const std::wstring& titleId);
// Empty on success, otherwise why not (in Portuguese, for the player).
std::wstring SetSwitchModOn(const std::wstring& root, const std::wstring& titleId, const std::wstring& name, bool on);
// A mod as it came (a folder, or a .zip of one): its root is found where exefs, romfs or cheats are, even inside the
// usual atmosphere\contents\<title id>\ wrapping, and copied in under its own name.
std::wstring AddSwitchMod(const std::wstring& root, const std::wstring& titleId, const std::wstring& path);
// A cheat file (<build id>.txt, as the cheat sites name them) as a mod of its own.
std::wstring AddSwitchCheat(const std::wstring& root, const std::wstring& titleId, const std::wstring& file);

}
