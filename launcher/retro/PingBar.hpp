#ifndef LAUNCHER_RETRO_PINGBAR_HPP
#define LAUNCHER_RETRO_PINGBAR_HPP

// The ping bar: a small tag in the top left corner of the game window while the game is online, with the time a
// message takes to go and come back, coloured green (good), yellow or red. Its own little window over the game, so it
// shows over every core, the ones that draw in the window by themselves too, and clicks go through it.
//
// What it measures: the friend, for the classics' online play when this PC runs the game (the table's own ping); the
// server otherwise (the Switch's room, the PS3's RPCN, the Xbox hub, the classics' table server): an ICMP echo, or,
// where the server does not answer those, the time a TCP connection to its port takes to be accepted or refused.

#include <windows.h>

#include <string>

namespace PingBar {

// target: "host:port" (port optional); empty for none. Measuring starts at once, on a thread of its own.
void Start(HWND game, const std::string& target);
// Each turn of the main loop: friend is the table's own ping in ms (-1 when there is none); the tag is redrawn and moved
// with the window twice a second.
void Tick(int friendMs);
// The room a core plays through told its own ping (RANGA_ENVIRONMENT_SET_ROOM_PING): it wins over the measured one,
// and the others' pings go beside it. Shows the tag even when Start had no address to measure (a room hosted here).
void SetRoom(HWND game, int ms, const std::string& others);
void Stop();

}

#endif
