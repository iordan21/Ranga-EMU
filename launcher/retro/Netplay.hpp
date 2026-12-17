#ifndef LAUNCHER_RETRO_NETPLAY_HPP
#define LAUNCHER_RETRO_NETPLAY_HPP

// Ranga's online play for cores that have none of their own (NES to PS1 and N64): every player runs the same game, and
// only the buttons travel, through the table server (tools\ranga-sala.exe, launcher/net/RangaNet.hpp).
//
// Lockstep with a fixed delay: the buttons read at frame f are played at frame f + delay, everywhere. Frame f runs
// once every player's buttons for it are here, so a slow link makes the game wait instead of going apart. The player
// in slot 0 runs the game for the table: whoever sits down later gets its state (the core's save state) and starts
// from there. Every 300 frames slot 0 sends a checksum of its state; a player whose own differs asks for the state
// again, so a core that is not perfectly repeatable heals instead of drifting for good.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace Netplay {

// One player's controls for one frame: the RetroPad's 16 buttons and the two sticks (left x, y, right x, y).
struct Input {
    uint16_t mask = 0;
    int16_t axis[4] = {};
    // The mouse over the picture, at a table whose Hooks::pointer is on (the DS's touch screen, the Wiimote aimed with
    // the mouse): libretro's pointer position, and kPointer* bits.
    int16_t pointer[2] = {};
    uint8_t pointerBits = 0;
};
constexpr uint8_t kPointerPressed = 1, kPointerOffscreen = 2, kMouseLeft = 4, kMouseRight = 8, kMouseMiddle = 16;

struct Hooks {
    size_t (*stateSize)() = nullptr;
    bool (*saveState)(void*, size_t) = nullptr;
    bool (*loadState)(const void*, size_t) = nullptr;
    // Whether a state just taken can be loaded (none: always). When it cannot, the host takes another a frame later.
    bool (*stateLoads)(const void*, size_t) = nullptr;
    void (*log)(const char* format, ...) = nullptr;
    void (*message)(const std::wstring& text) = nullptr;
    // The seat this player got (0 runs the game for the table), before anything else from the table is handled.
    void (*seated)(int slot) = nullptr;
    // What the state checks compare, when not the whole state: the game's memory, for a core whose state also holds
    // what differs from PC to PC without changing the game (the PS2's: the picture the graphics card drew).
    const void* (*checkData)(size_t* size) = nullptr;
    // The core options every player must share for the games to run the same (what the emulation and the controls do,
    // not how the picture looks): the host's go to whoever joins, before its state, and they take them.
    std::vector<std::pair<std::string, std::string>> (*sharedOptions)() = nullptr;
    void (*takeOptions)(const std::vector<std::pair<std::string, std::string>>& options) = nullptr;
    // The mouse travels with the buttons (Input::pointer). Every player at the table must agree: the game's name says it
    // (StartOnline adds "+ponteiro"), so a Ranga from before, which sends without it, sits at another table.
    bool pointer = false;
    // Linked play ("ligado", the handhelds' link cable and wireless): every player runs their own console, from their own
    // save, and only the core's packets travel (libretro's netpacket interface); no state, no shared buttons, no checks.
    // The game's name says it ("+ligado"), so a table of the same game played the usual way is another table.
    bool link = false;
    // A core packet from the player in slot from.
    void (*packet)(int from, const void* data, size_t size) = nullptr;
    // A player sat down (here) or left the table, in linked play.
    void (*peer)(int slot, bool here) = nullptr;
    // Something of a player's own for the table (SendBlob): the second Game Boy's save, for the host to put in it.
    void (*blob)(int from, uint8_t kind, const void* data, size_t size) = nullptr;
    // Saves the game reads from disk while it runs, not from the state (the Wii's NAND, the GameCube's memory card): the
    // host's go with every state it sends, and the others put them in place of their own before loading it (and
    // put their own back when they leave).
    std::vector<uint8_t> (*sharedFiles)() = nullptr;
    void (*takeFiles)(const void* data, size_t size) = nullptr;
};

// Connects to the table server at address ("host:port"; no port is the usual 24873) and sits at the table of game.
// False (and the reason in the log and on screen) when the server cannot be reached; the game then runs alone.
// delay 0 is automatic: the player running the game measures every friend's ping and sets the table's delay from the
// farthest one. Whatever the player who runs the game uses is the table's delay, which everyone takes.
// title: the game's name, for the server's list of who plays what (a server from before it skips it).
bool Start(const std::string& address, const std::string& game, const std::string& name, int delay, const Hooks& hooks, const std::string& title = "");
bool Active();
// At a table that shares one game (the usual online): what the buttons, the saves and the states depend on. False in
// linked play, where every player's game is their own.
bool Lockstep();
bool Linked();
// This player's seat (0 hosts); -1 before the server answered.
int Slot();
// The frame the table is at (0 away from a table): the same on every PC at once.
uint32_t Frame();
// Linked play: a core packet to the player in slot to, or to everyone (to < 0). It goes out at once.
void SendPacket(int to, const void* data, size_t size);
// Something of this player's own to the others (Hooks::blob).
void SendBlob(uint8_t kind, const void* data, size_t size);
// Not at the table yet (connecting, or a friend waiting for the host's game): the game runs on its own meanwhile, which
// also gets the core going far enough to take a state (the PS2's picture starts with its first frame).
bool WaitingForState();
// Whether this player's game cannot hold without holding someone else's: a friend is at the table, or this player is
// still sitting down. Alone at the table, the game may pause.
bool Together();
// Whether this player runs the game for the table (slot 0): its saves are its own; the others' are left alone.
bool Hosting();
// Moves what the network has: sends what is queued and handles what arrived. Called on every turn of the main loop.
void Pump();
// Queues this player's controls, read now, for the frames ahead of the one about to run.
void Send(const Input& local);
// Whether the frame about to run has everyone's controls (and, for a newcomer, the state to start from).
bool Ready();
// Ready, waiting up to ms for what is missing: the controls that come a moment late then cost that moment, not the
// whole refresh the screen would hold the loop for.
bool ReadyWithin(int ms);
// The controls of the player in port for the frame running now.
const Input& InputOf(unsigned port);
// After the core ran the frame: the next one, and the state checks.
void FrameDone();
// The host's game changed by itself (reset): everyone gets its state again.
void Resync();
// What the window title shows: who is in, or what it waits for. Empty when nothing is worth saying.
std::wstring Status();
// The farthest friend's ping in ms, measured by the player who runs the game; -1 for the others or before one came.
int FriendPing();
void Stop();

}

#endif
