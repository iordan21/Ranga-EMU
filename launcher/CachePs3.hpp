#pragma once

#include <string>

// The PS3's shader cache shared between friends. RPCS3 compiles each of a game's shaders the first time it shows up,
// which stutters; what it keeps in bios\retroarch\rpcs3\cache\<serial>\<module>\shaders_cache is the game's own shaders
// and pipeline states, good on any PC. After a PS3 game closes, this PC's cache for it goes to the central (one pack per
// account and game, launcher/net/cloudflare /cache), and before a PS3 game opens the friends' packs for it are merged
// in: only files this PC does not have yet are written, so nothing of its own is ever replaced. The compiled game code
// (the PPU cache) is made for each PC's processor and is never sent.
namespace Ranga {

// engines.ini [Ranga] cache_ps3: on unless turned off ("0").
bool Ps3CacheShared(const std::wstring& root);
void SetPs3CacheShared(const std::wstring& root, bool on);

struct Ps3CacheReport {
    int packs = 0;  // friends' packs merged now (fetch) or 1 when this PC's went up (send)
    int files = 0;  // files written (fetch) or packed (send)
    std::string error;
};

// Merges the friends' packs for serial (BLUS31270...) that this PC has not merged yet.
Ps3CacheReport FetchPs3Cache(const std::wstring& root, const std::string& account, const std::string& session, const std::wstring& serial);
// Sends this PC's cache for serial when it changed since it last went.
Ps3CacheReport SendPs3Cache(const std::wstring& root, const std::string& account, const std::string& session, const std::wstring& serial);

// The Switch's the same way (Eden's shader\<title id>\vulkan.bin, a pack per account and game "NX<title id>"): the
// friends' pipelines this PC does not have yet are appended to its file before the game opens, nothing of it replaced.
// engines.ini [Ranga] cache_switch, on unless "0".
bool SwitchCacheShared(const std::wstring& root);
void SetSwitchCacheShared(const std::wstring& root, bool on);
Ps3CacheReport FetchSwitchCache(const std::wstring& root, const std::string& account, const std::string& session, const std::wstring& titleId);
Ps3CacheReport SendSwitchCache(const std::wstring& root, const std::string& account, const std::string& session, const std::wstring& titleId);
// Tests: merges a friend's vulkan.bin into file; the pipelines added, or -1 when one of them is not readable.
int MergeSwitchCache(const std::string& theirs, const std::wstring& file);

// Tests: the pack of a cache folder and its merge into another, without the central.
std::string PackPs3Cache(const std::wstring& folder, int* files = nullptr);
int UnpackPs3Cache(const std::string& pack, const std::wstring& folder);

}
