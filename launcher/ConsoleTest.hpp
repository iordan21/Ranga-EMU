#pragma once

#include <string>

// The test before publishing (RangaEmu.exe --testar-consoles, and --publicar runs it first): every console with its
// core here opens the first game the library has for it in Ranga Retro, plays by itself for a few seconds and closes.
// It passes when the core drew a frame and Ranga Retro closed cleanly; it fails when it did not open, drew nothing,
// crashed or hung. Saves go to a folder of the test, never to the player's. A console with no game here is listed as
// not tested, not as failed. What it does not cover: online, rooms, controllers and anything after the first seconds.
namespace Ranga {

struct ConsoleTestResult {
    int passed = 0, failed = 0, untested = 0;
    std::wstring report;  // one line per console, for salas\teste-consoles.log
};

// seconds: how long each game runs before Ranga Retro closes it.
ConsoleTestResult TestConsoles(const std::wstring& root, int seconds = 15);

}
