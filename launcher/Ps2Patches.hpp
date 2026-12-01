#pragma once

#include <string>

// The PS2's widescreen codes: PCSX2's own cheats_ws.zip (PCSX2 1.6.0, GPL; about 3700 games, one <CRC>.pnach each),
// downloaded once and checked against its SHA-256. Each code goes to bios\retroarch\pcsx2\cheats_ws (Ranga's copy,
// which says to Ranga Retro which codes are widescreen ones) and, when the player has no cheats of their own for that
// game, to pcsx2\cheats, where the PS2 core reads codes from (Ranga Retro turns them on with the widescreen).
namespace Ranga {

// Empty when the codes are in place (now or from before), otherwise why not. Blocks while it downloads.
std::string EnsurePs2Widescreen(const std::wstring& root);

}
