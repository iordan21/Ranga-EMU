#ifndef LAUNCHER_ADDON_HPP
#define LAUNCHER_ADDON_HPP

// Add-ons: consoles that are not part of Ranga's download. Each comes as one file (.rangaaddon) that the owner hands
// over in person; Ranga never fetches one nor says where to get it. Without it the console does not show at all; with
// its core in cores\ the console works as any other, still asking for the player's own keys and firmware.
//
// The file: "RANGA-ADDON-1\n", the list's size (8 hex digits), the list's signature (64 bytes, the same key as the
// updates: salas\chave-atualizacao), the list, then every file's bytes in the list's order. The list (UTF-8):
//   ranga-addon 1
//   id switch
//   nome Nintendo Switch
//   versao 1.0
//   sistema SWITCH
//   conteudo <sha256> <bytes> cores\eden_libretro.dll
// Only a list signed with that key counts, and only files whose hash is the list's are put in place.

#include <string>
#include <vector>

namespace Ranga {

struct ConsoleAddon {
    std::string id, name, version, system;
};

// The console comes as an add-on (in or not), and it is one whose core is not here.
bool IsAddonSystem(const std::wstring& system);
bool AddonMissing(const std::wstring& root, const std::wstring& system);
// A core that only an add-on carries: left out of the updates, the releases and the friend's package.
bool IsAddonCore(const std::wstring& fileName);

// What is installed, from complementos\<id>\addon.txt.
std::vector<ConsoleAddon> InstalledAddons(const std::wstring& root);
// Checks the file whole before anything is replaced. Empty: done (addon says which); else why not.
std::wstring InstallAddon(const std::wstring& root, const std::wstring& path, ConsoleAddon& addon);
// Takes its files away; games, keys, firmware and saves stay.
std::wstring RemoveAddon(const std::wstring& root, const std::string& id);

// The owner's PC (RangaEmu.exe --montar-addon <versao> <pasta>): the Switch's add-on from this PC's core and from
// complementos\switch\ (the licence and the source that the GPL asks to go along). made gets the file's path.
std::wstring BuildSwitchAddon(const std::wstring& root, const std::string& version, const std::wstring& folder, std::wstring& made);

}

#endif
