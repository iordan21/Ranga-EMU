#pragma once

#include <string>

// The PS2's widescreen codes: PCSX2's own cheats_ws.zip (PCSX2 1.6.0, GPL; about 3700 games, one <CRC>.pnach each),
// downloaded once and checked against its SHA-256, into bios\retroarch\pcsx2\cheats_ws. The player's own codes go to
// pcsx2\cheats-proprios. Ranga Retro joins both into pcsx2\cheats\<CRC>.pnach, where the core reads them, when the
// game opens (the widescreen part only while the widescreen is on).
namespace Ranga {

// Empty when the codes are in place (now or from before), otherwise why not. Blocks while it downloads.
std::string EnsurePs2Widescreen(const std::wstring& root);

// The player's own codes: one <CRC>.pnach per game (CRC as the core logs it, 8 hex digits).
std::wstring Ps2CheatsFolder(const std::wstring& root);
std::wstring Ps2CheatPath(const std::wstring& root, const std::string& crc);
// Adds a .pnach to the game's codes (after any already there). crc may be empty when the file's name is the CRC.
// Empty when it went in, otherwise why not.
std::wstring AddPs2Cheat(const std::wstring& root, std::string crc, const std::wstring& path);

}
