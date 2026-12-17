// Ranga Retro: runs a libretro core inside a window of Ranga's own, so a console a core covers plays in Ranga itself
// rather than in another emulator. Direct3D 11 draws the core's frames, SDL2 plays its sound and reads the gamepads
// (DualSense, Xbox and generic ones alike, as a RetroPad), and its saves and states go to the game's workspace.
//
// ranga_retro.exe --core <core.dll> --rom <game> --title <name> --system <bios folder> --saves <folder>
//                 [--options <core options file>] [--fullscreen]
//
// Keys: F11 fullscreen, F5 save state, F7 load state. Ranga's client starts it; it can also be run by hand.
#define SDL_MAIN_HANDLED
#include <SDL.h>

#include "libretro.h"
#include "RangaRetroExt.h"
#include "VulkanVideo.hpp"
#include "Netplay.hpp"
#include "PingBar.hpp"
#include "Achievements.hpp"
#include "Social.hpp"
#include "Queda.hpp"
#include "Ps2Rede.hpp"
#include "../ControleDb.hpp"
#include "../PadsHid.hpp"
// The captures' PNG (F12), kept to this file.
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#ifndef UNICODE
#define UNICODE
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dwmapi.h>

#include <algorithm>
#include <atomic>
#include <ctime>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace {

std::string Utf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}

std::wstring Wide(const std::string& text) {
    if (text.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

std::vector<unsigned char> ReadFile(const std::wstring& path) {
    std::vector<unsigned char> data;
    FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"rb") != 0 || file == nullptr) return data;
    _fseeki64(file, 0, SEEK_END);
    data.resize(static_cast<size_t>(_ftelli64(file)));
    _fseeki64(file, 0, SEEK_SET);
    data.resize(fread(data.data(), 1, data.size(), file));
    fclose(file);
    return data;
}

bool WriteFile(const std::wstring& path, const void* data, size_t size) {
    // Written beside and then moved over, so a crash in the middle never leaves half a save.
    const std::wstring temporary = path + L".tmp";
    FILE* file = nullptr;
    if (_wfopen_s(&file, temporary.c_str(), L"wb") != 0 || file == nullptr) return false;
    const bool written = fwrite(data, 1, size, file) == size;
    fclose(file);
    return written && MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

void Log(const char* format, ...) {
    va_list args;
    va_start(args, format);
    std::vfprintf(stderr, format, args);
    va_end(args);
    std::fflush(stderr);
}

// ---------------------------------------------------------------------------------------------------------------- core

struct Core {
    HMODULE library = nullptr;
    void (*init)() = nullptr;
    void (*deinit)() = nullptr;
    void (*getSystemInfo)(retro_system_info*) = nullptr;
    void (*getAvInfo)(retro_system_av_info*) = nullptr;
    void (*setEnvironment)(retro_environment_t) = nullptr;
    void (*setVideo)(retro_video_refresh_t) = nullptr;
    void (*setAudio)(retro_audio_sample_t) = nullptr;
    void (*setAudioBatch)(retro_audio_sample_batch_t) = nullptr;
    void (*setInputPoll)(retro_input_poll_t) = nullptr;
    void (*setInputState)(retro_input_state_t) = nullptr;
    void (*setControllerPort)(unsigned, unsigned) = nullptr;
    void (*run)() = nullptr;
    bool (*loadGame)(const retro_game_info*) = nullptr;
    void (*unloadGame)() = nullptr;
    size_t (*serializeSize)() = nullptr;
    bool (*serialize)(void*, size_t) = nullptr;
    bool (*unserialize)(const void*, size_t) = nullptr;
    void (*reset)() = nullptr;
    void* (*memoryData)(unsigned) = nullptr;
    size_t (*memorySize)(unsigned) = nullptr;

    template <typename T> bool Bind(T& function, const char* name) {
        function = reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(library, name)));
        if (function == nullptr) Log("[retro] o core não tem %s\n", name);
        return function != nullptr;
    }

    bool Load(const std::wstring& path) {
        library = LoadLibraryW(path.c_str());
        if (library == nullptr) return false;
        return Bind(init, "retro_init") & Bind(deinit, "retro_deinit") & Bind(getSystemInfo, "retro_get_system_info") &
               Bind(getAvInfo, "retro_get_system_av_info") & Bind(setEnvironment, "retro_set_environment") &
               Bind(setVideo, "retro_set_video_refresh") & Bind(setAudio, "retro_set_audio_sample") &
               Bind(setAudioBatch, "retro_set_audio_sample_batch") & Bind(setInputPoll, "retro_set_input_poll") &
               Bind(setInputState, "retro_set_input_state") & Bind(setControllerPort, "retro_set_controller_port_device") &
               Bind(run, "retro_run") & Bind(loadGame, "retro_load_game") & Bind(unloadGame, "retro_unload_game") &
               Bind(serializeSize, "retro_serialize_size") & Bind(serialize, "retro_serialize") &
               Bind(unserialize, "retro_unserialize") & Bind(reset, "retro_reset") & Bind(memoryData, "retro_get_memory_data") & Bind(memorySize, "retro_get_memory_size");
    }
};

// Everything the callbacks reach; the libretro API has no user pointer, so it is one global.
struct State {
    Core core;
    std::string systemDir, saveDir;
    retro_pixel_format pixelFormat = RETRO_PIXEL_FORMAT_0RGB1555;
    retro_system_av_info av{};
    // Core options: the core's defaults, then what the options file sets.
    std::map<std::string, std::string> options, overrides;
    // What the in-game menu shows of each option: its description and its values with their labels, in the core's order.
    struct OptionInfo {
        std::string description;
        std::vector<std::pair<std::string, std::string>> values;
    };
    std::map<std::string, OptionInfo> optionInfo;
    std::vector<std::string> optionOrder;
    std::wstring optionsPath;
    bool optionsChanged = false;
    // The core said it can start without a game (SET_SUPPORT_NO_GAME); --no-game is refused otherwise.
    bool supportsNoGame = false;
    retro_frame_time_callback frameTime{};
    // The latest frame, as BGRA.
    std::vector<uint32_t> frame;
    unsigned frameWidth = 0, frameHeight = 0;
    bool frameNew = false;
    std::vector<int16_t> audio;
    std::wstring message;
    ULONGLONG messageUntil = 0;
} g;

uintptr_t RETRO_CALLCONV HwCurrentFramebuffer();
retro_proc_address_t RETRO_CALLCONV HwProcAddress(const char* name);
extern retro_hw_render_callback g_hw;
extern bool g_hwActive;
// Vulkan is offered first (--gpu opengl offers OpenGL instead); a core that draws with Vulkan gets RetroVulkan.
bool g_preferVulkan = true, g_hwVulkan = false;
// The PS2 game draws with Vulkan because Ranga chose it, not the player.
bool g_ps2VulkanByRanga = false;
// The Qualidade chosen for this PC (--quality): 0 ruim, 1 fraco, 2 bom, 3 ótimo.
int g_quality = 2;
const retro_hw_render_context_negotiation_interface_vulkan* g_negotiation = nullptr;
unsigned g_hwFrameWidth = 0, g_hwFrameHeight = 0;
// The kind of controller every port gets (--device): the plain pad, or a core's own kind, such as Dolphin's Wiimote +
// Nunchuk (769) the launcher asks for on the Wii, which the Wii's ranga_wiimote option can change.
unsigned g_portDevice = RETRO_DEVICE_JOYPAD;
// A core that draws in the game window itself (RANGA_ENVIRONMENT_GET_WINDOW), and the frame rate it reports.
bool g_coreDraws = false;
float g_coreFps = -1;
// Defined with the start time further down: the first frame is logged once, whichever way it comes.
extern bool g_firstFrameSeen;
double SinceStart();

// ------------------------------------------------------------------------------------------------------------- input

// Four players on this PC, one gamepad each, in the order SDL found them: what the N64, GameCube, Wii and the PS2 with
// its multitap (pcsx2_multitap) take. A core that reads only two ports leaves the others alone.
constexpr int kPorts = 4;
// The core is xemu, whose players come on other ports (InputState).
bool g_xemuPorts = false;
SDL_GameController* g_pads[kPorts] = {};
HWND g_window = nullptr;

void OpenPads() {
    for (int i = 0; i < SDL_NumJoysticks(); ++i) {
        if (!SDL_IsGameController(i)) continue;
        SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(i);
        bool open = false;
        for (auto* pad : g_pads) open |= pad != nullptr && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad)) == id;
        if (open) continue;
        for (auto*& pad : g_pads) {
            if (pad != nullptr) continue;
            pad = SDL_GameControllerOpen(i);
            if (pad != nullptr) Log("[retro] controle: %s\n", SDL_GameControllerName(pad));
            break;
        }
    }
}

void ClosePad(SDL_JoystickID id) {
    for (auto*& pad : g_pads) {
        if (pad == nullptr || SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad)) != id) continue;
        SDL_GameControllerClose(pad);
        pad = nullptr;
    }
}

bool Key(int virtualKey) { return (GetAsyncKeyState(virtualKey) & 0x8000) != 0; }

// RANGA_RETRO_PAD_SCRIPT="4000:A,6500:DOWN": player 1's buttons pressed by the clock (milliseconds since the program
// started, 200 ms each), so a test drives a game or a console's menu without the real keyboard or a window in front.
// Names: A B X Y UP DOWN LEFT RIGHT START SELECT L R L2 R2 L3 R3, and the sticks pushed all the way: LUP LDOWN LLEFT
// LRIGHT (left), RUP RDOWN RLEFT RRIGHT (right). "4000:P3:A" presses it for player 3 (P1 to P4); "4000+3000:LUP"
// holds it for 3000 ms instead of 200 (walking in a 3D game).
const ULONGLONG g_started = GetTickCount64();
// With a script, it alone plays: a real pad or keyboard in use meanwhile would change what the test sees.
bool g_scripted = false;
struct ScriptStep {
    ULONGLONG at;
    unsigned button;  // a RetroPad button, or 100 + stick axis (0 left X, 1 left Y, 2 right X, 3 right Y)
    int port;
    ULONGLONG length;
    int16_t push;  // for a stick: where it is pushed to
};
const std::vector<ScriptStep>& Script() {
    static const std::vector<ScriptStep> script = [] {
        std::vector<ScriptStep> steps;
        const char* text = std::getenv("RANGA_RETRO_PAD_SCRIPT");
        if (text == nullptr) return steps;
        static const std::pair<const char*, unsigned> names[] = {
            {"A", RETRO_DEVICE_ID_JOYPAD_A}, {"B", RETRO_DEVICE_ID_JOYPAD_B}, {"X", RETRO_DEVICE_ID_JOYPAD_X},
            {"Y", RETRO_DEVICE_ID_JOYPAD_Y}, {"UP", RETRO_DEVICE_ID_JOYPAD_UP}, {"DOWN", RETRO_DEVICE_ID_JOYPAD_DOWN},
            {"LEFT", RETRO_DEVICE_ID_JOYPAD_LEFT}, {"RIGHT", RETRO_DEVICE_ID_JOYPAD_RIGHT}, {"START", RETRO_DEVICE_ID_JOYPAD_START},
            {"SELECT", RETRO_DEVICE_ID_JOYPAD_SELECT}, {"L", RETRO_DEVICE_ID_JOYPAD_L}, {"R", RETRO_DEVICE_ID_JOYPAD_R},
            {"L2", RETRO_DEVICE_ID_JOYPAD_L2}, {"R2", RETRO_DEVICE_ID_JOYPAD_R2}, {"L3", RETRO_DEVICE_ID_JOYPAD_L3},
            {"R3", RETRO_DEVICE_ID_JOYPAD_R3},
        };
        static const struct { const char* name; unsigned axis; int16_t push; } sticks[] = {
            {"LLEFT", 0, -0x7fff}, {"LRIGHT", 0, 0x7fff}, {"LUP", 1, -0x7fff}, {"LDOWN", 1, 0x7fff},
            {"RLEFT", 2, -0x7fff}, {"RRIGHT", 2, 0x7fff}, {"RUP", 3, -0x7fff}, {"RDOWN", 3, 0x7fff},
        };
        std::string all = text;
        for (size_t at = 0; at < all.size();) {
            size_t end = all.find(',', at);
            if (end == std::string::npos) end = all.size();
            const std::string step = all.substr(at, end - at);
            at = end + 1;
            const size_t colon = step.find(':');
            if (colon == std::string::npos) continue;
            std::string rest = step.substr(colon + 1);
            int player = 0;
            if (rest.size() > 3 && (rest[0] == 'P' || rest[0] == 'p') && rest[1] >= '1' && rest[1] <= '4' && rest[2] == ':') {
                player = rest[1] - '1';
                rest = rest.substr(3);
            }
            char* after = nullptr;
            const ULONGLONG when = std::strtoull(step.c_str(), &after, 10);
            const ULONGLONG length = after != nullptr && *after == '+' ? std::strtoull(after + 1, nullptr, 10) : 200;
            for (const auto& [name, button] : names) {
                if (rest == name) steps.push_back({when, button, player, length, 0});
            }
            for (const auto& stick : sticks) {
                if (rest == stick.name) steps.push_back({when, 100 + stick.axis, player, length, stick.push});
            }
        }
        return steps;
    }();
    return script;
}
// RANGA_RETRO_PAD_SCRIPT_QUADROS=1: at a table, the script's milliseconds count the table's frames (60 a second) since
// the last state every PC loaded (the host's restarts when a friend sits), so a test with several players presses
// together however long each took to start.
bool g_scriptLoaded = false;
ULONGLONG ScriptNow() {
    static const bool frames = std::getenv("RANGA_RETRO_PAD_SCRIPT_QUADROS") != nullptr;
    static uint32_t base = 0;
    if (!frames || !Netplay::Active()) return GetTickCount64() - g_started;
    if (g_scriptLoaded) {
        g_scriptLoaded = false;
        base = Netplay::Frame();
    }
    return static_cast<ULONGLONG>(Netplay::Frame() - base) * 1000 / 60;
}
bool ScriptedButton(int port, unsigned id) {
    const ULONGLONG now = ScriptNow();
    g_scripted = !Script().empty();
    for (const ScriptStep& step : Script()) {
        if (step.port == port && step.button == id && now >= step.at && now < step.at + step.length) return true;
    }
    return false;
}
// Where the script has a stick (axis 0 left X, 1 left Y, 2 right X, 3 right Y) right now; centered when it says nothing.
int16_t ScriptedStick(int port, unsigned axis) {
    const ULONGLONG now = ScriptNow();
    for (const ScriptStep& step : Script()) {
        if (step.port == port && step.button == 100 + axis && now >= step.at && now < step.at + step.length) return step.push;
    }
    return 0;
}

// Which button of the pad plays each RetroPad button, by SDL's own names ("a", "lefttrigger", "dpup"...); empty is
// none. The RetroPad follows the Super Nintendo (B below, A right, Y left, X above), which is where SDL's south, east,
// west and north buttons are on every pad it knows. The console's controls file (--controls, written by Ranga's
// Controle tab) changes any of them.
const char* const kRetroNames[] = {"B", "Y", "SELECT", "START", "UP", "DOWN", "LEFT", "RIGHT", "A", "X", "L", "R", "L2", "R2", "L3", "R3"};
std::string g_padMap[16] = {"a", "x", "back", "start", "dpup", "dpdown", "dpleft", "dpright", "b", "y",
                            "leftshoulder", "rightshoulder", "lefttrigger", "righttrigger", "leftstick", "rightstick"};

void ReadControls(const std::wstring& path) {
    const auto data = ReadFile(path);
    std::string text(data.begin(), data.end());
    for (size_t start = 0; start < text.size();) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(start, end - start);
        start = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        const size_t equals = line.find('=');
        if (line.empty() || line[0] == '#' || equals == std::string::npos) continue;
        std::string key = line.substr(0, equals), value = line.substr(equals + 1);
        while (!key.empty() && key.back() == ' ') key.pop_back();
        while (!value.empty() && value.front() == ' ') value.erase(0, 1);
        for (int b = 0; b < 16; ++b) {
            if (key == kRetroNames[b]) g_padMap[b] = value;
        }
    }
    std::string summary;
    for (int b = 0; b < 16; ++b) summary += std::string(b ? " " : "") + kRetroNames[b] + "=" + (g_padMap[b].empty() ? "-" : g_padMap[b]);
    Log("[retro] botões do controle: %s\n", summary.c_str());
}

// How far the pad's source for a RetroPad button is pressed, 0 to 0x7fff: a trigger by its travel, a button all or
// nothing.
int PadSource(SDL_GameController* pad, unsigned id) {
    if (pad == nullptr || id >= 16 || g_padMap[id].empty()) return 0;
    const SDL_GameControllerAxis axis = SDL_GameControllerGetAxisFromString(g_padMap[id].c_str());
    if (axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT || axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) return std::max<int>(0, SDL_GameControllerGetAxis(pad, axis));
    const SDL_GameControllerButton button = SDL_GameControllerGetButtonFromString(g_padMap[id].c_str());
    return button != SDL_CONTROLLER_BUTTON_INVALID && SDL_GameControllerGetButton(pad, button) ? 0x7fff : 0;
}

int16_t PadButton(int port, unsigned id) {
    if (ScriptedButton(port, id)) return 1;
    if (g_scripted) return 0;
    // The game reads input only while its window is the one in front.
    if (GetForegroundWindow() != g_window) return 0;
    bool down = PadSource(g_pads[port], id) > 12000;
    // Player 1 also plays on the keyboard: arrows, Z X A S for B A Y X, Q W for L R, Enter Start, Backspace Select.
    if (!down && port == 0) {
        switch (id) {
            case RETRO_DEVICE_ID_JOYPAD_B: down = Key('Z'); break;
            case RETRO_DEVICE_ID_JOYPAD_A: down = Key('X'); break;
            case RETRO_DEVICE_ID_JOYPAD_Y: down = Key('A'); break;
            case RETRO_DEVICE_ID_JOYPAD_X: down = Key('S'); break;
            case RETRO_DEVICE_ID_JOYPAD_SELECT: down = Key(VK_BACK); break;
            case RETRO_DEVICE_ID_JOYPAD_START: down = Key(VK_RETURN); break;
            case RETRO_DEVICE_ID_JOYPAD_UP: down = Key(VK_UP); break;
            case RETRO_DEVICE_ID_JOYPAD_DOWN: down = Key(VK_DOWN); break;
            case RETRO_DEVICE_ID_JOYPAD_LEFT: down = Key(VK_LEFT); break;
            case RETRO_DEVICE_ID_JOYPAD_RIGHT: down = Key(VK_RIGHT); break;
            case RETRO_DEVICE_ID_JOYPAD_L: down = Key('Q'); break;
            case RETRO_DEVICE_ID_JOYPAD_R: down = Key('W'); break;
        }
    }
    // RANGA_RETRO_TECLADO_JOGADORES=1 (testing four players without four gamepads): players 2 to 4 on the keyboard,
    // enough to join a split-screen game. Number 2, 3 or 4 is the bottom button (Cross, A); T, Y or U is Start;
    // G, H or J is the right button (Circle, B).
    static const bool extraKeys = std::getenv("RANGA_RETRO_TECLADO_JOGADORES") != nullptr;
    if (!down && extraKeys && port >= 1 && port <= 3) {
        static const char cross[] = {'2', '3', '4'}, start[] = {'T', 'Y', 'U'}, circle[] = {'G', 'H', 'J'};
        if (id == RETRO_DEVICE_ID_JOYPAD_B) down = Key(cross[port - 1]);
        else if (id == RETRO_DEVICE_ID_JOYPAD_START) down = Key(start[port - 1]);
        else if (id == RETRO_DEVICE_ID_JOYPAD_A) down = Key(circle[port - 1]);
    }
    return down ? 1 : 0;
}

int16_t PadAnalog(int port, unsigned index, unsigned id) {
    if (!Script().empty()) {
        if (index == RETRO_DEVICE_INDEX_ANALOG_BUTTON) return PadButton(port, id) ? 0x7fff : 0;
        if (index > RETRO_DEVICE_INDEX_ANALOG_RIGHT || id > RETRO_DEVICE_ID_ANALOG_Y) return 0;
        return ScriptedStick(port, index * 2 + id);
    }
    SDL_GameController* pad = g_pads[port];
    if (pad == nullptr || GetForegroundWindow() != g_window || g_scripted) return 0;
    if (index == RETRO_DEVICE_INDEX_ANALOG_BUTTON) {
        // A trigger keeps its travel wherever it was placed; a button is all or nothing.
        if (id == RETRO_DEVICE_ID_JOYPAD_L2 || id == RETRO_DEVICE_ID_JOYPAD_R2) return static_cast<int16_t>(PadSource(pad, id));
        return PadButton(port, id) ? 0x7fff : 0;
    }
    const bool left = index == RETRO_DEVICE_INDEX_ANALOG_LEFT;
    const SDL_GameControllerAxis axis = id == RETRO_DEVICE_ID_ANALOG_X ? (left ? SDL_CONTROLLER_AXIS_LEFTX : SDL_CONTROLLER_AXIS_RIGHTX)
                                                                     : (left ? SDL_CONTROLLER_AXIS_LEFTY : SDL_CONTROLLER_AXIS_RIGHTY);
    return SDL_GameControllerGetAxis(pad, axis);
}

void RETRO_CALLCONV InputPoll() {}

int16_t PointerState(unsigned id);
int16_t MouseState(unsigned id);
// The online table carries the mouse (StartOnline, Netplay::Hooks::pointer): only then is it read for the buttons sent,
// so a game that never asked for it keeps the cursor hidden and the right click on Ranga's menu.
bool g_netPointer = false;
// Dolphin's game ("RMCE01"), from the core's "Active title: ... (RMCE01)": whose saves a table shares.
std::string g_dolphinGameId;

// Linked play (Netplay::Hooks::link): the core's packet interface (libretro's netpacket, the GBA's gpSP and the DS's
// melonDS DS), started once the table seats this player and stopped when the line ends.
retro_netpacket_callback g_netpacket{};
bool g_netpacketOn = false;
// The Game Boy link cable at a shared table (TGB Dual: both Game Boys in one core): player 2's save is their own, sent
// to the host to go in the second Game Boy, and written back here only once a state came with it in (g_gbLinkSaveIn).
bool g_gbLink = false;
bool g_gbLinkSaveIn = false;
// The DS's wireless the same way (Ranga DS Dois, melondsdois_libretro: two DS in one core, their wireless inside it):
// g_gbLink is on too, the second DS's save going the second Game Boy's way (the core uses the same memory id).
bool g_dsDual = false;
std::wstring g_sramPath;
constexpr uint8_t kBlobGameBoy2Save = 1;
// TGB Dual's id for the second Game Boy's save (its own subsystem memory id, not in libretro.h).
constexpr unsigned RETRO_MEMORY_GAMEBOY_2_SRAM = (3u << 8) | RETRO_MEMORY_SAVE_RAM;
// The save of the console of the player in this seat: the second Game Boy's for seat 1; on the DS (Ranga DS Dois, up to
// 4 DS) the second, third or fourth DS's for seats 1 to 3, numbered the same way.
unsigned LinkSaveId(int slot) { return (static_cast<unsigned>(slot + 2) << 8) | RETRO_MEMORY_SAVE_RAM; }
bool LinkSeat(int slot) { return slot == 1 || (g_dsDual && slot >= 1 && slot <= 3); }

Netplay::Input LocalInput() {
    Netplay::Input input;
    for (unsigned button = 0; button <= RETRO_DEVICE_ID_JOYPAD_R3; ++button) input.mask |= static_cast<uint16_t>(PadButton(0, button) ? 1u << button : 0u);
    input.axis[0] = PadAnalog(0, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X);
    input.axis[1] = PadAnalog(0, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y);
    input.axis[2] = PadAnalog(0, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X);
    input.axis[3] = PadAnalog(0, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y);
    // The mouse over the picture (sent only at a table that carries it, Netplay::Hooks::pointer).
    if (!g_netPointer) return input;
    input.pointer[0] = PointerState(RETRO_DEVICE_ID_POINTER_X);
    input.pointer[1] = PointerState(RETRO_DEVICE_ID_POINTER_Y);
    if (PointerState(RETRO_DEVICE_ID_POINTER_PRESSED)) input.pointerBits |= Netplay::kPointerPressed;
    if (PointerState(RETRO_DEVICE_ID_POINTER_IS_OFFSCREEN)) input.pointerBits |= Netplay::kPointerOffscreen;
    if (MouseState(RETRO_DEVICE_ID_MOUSE_LEFT)) input.pointerBits |= Netplay::kMouseLeft;
    if (MouseState(RETRO_DEVICE_ID_MOUSE_RIGHT)) input.pointerBits |= Netplay::kMouseRight;
    if (MouseState(RETRO_DEVICE_ID_MOUSE_MIDDLE)) input.pointerBits |= Netplay::kMouseMiddle;
    return input;
}

// Where the game's picture sits in the window (client pixels), noted by whichever path drew the last frame: the mouse
// over it is the touch screen's finger (3DS, DS) and the core's mouse.
std::atomic<int> g_shownX{0}, g_shownY{0}, g_shownW{0}, g_shownH{0};
// A core asked for the pointer or the mouse: the cursor then stays visible in full screen while it moves (SyncCursor).
std::atomic<bool> g_wantsPointer{false};
// A core reads the mouse's right button (Dolphin's Wiimote B with the mouse aiming): the right click is the game's then,
// and no longer opens Ranga's menu, which stays on Esc and the pad.
std::atomic<bool> g_coreRightButton{false};

void NoteShownFrame(float x, float y, float w, float h) {
    g_shownX = static_cast<int>(x);
    g_shownY = static_cast<int>(y);
    g_shownW = static_cast<int>(w);
    g_shownH = static_cast<int>(h);
}

// The picture fitted to the window with its aspect, centred: the GL and Vulkan paths draw it so.
void NoteCentredFrame(unsigned frameWidth, unsigned frameHeight, float aspect) {
    RECT client{};
    if (g_window == nullptr || !GetClientRect(g_window, &client) || frameWidth == 0 || frameHeight == 0) return;
    if (aspect <= 0) aspect = static_cast<float>(frameWidth) / static_cast<float>(frameHeight);
    float w = static_cast<float>(client.right), h = w / aspect;
    if (h > static_cast<float>(client.bottom)) {
        h = static_cast<float>(client.bottom);
        w = h * aspect;
    }
    NoteShownFrame((static_cast<float>(client.right) - w) / 2, (static_cast<float>(client.bottom) - h) / 2, w, h);
}

// The libretro pointer: the cursor over the picture, -0x7fff to 0x7fff on each side, pressed with the left button.
int16_t PointerState(unsigned id) {
    g_wantsPointer = true;
    POINT cursor{};
    const int w = g_shownW, h = g_shownH;
    if (g_scripted || g_window == nullptr || w <= 0 || h <= 0 || !GetCursorPos(&cursor) || !ScreenToClient(g_window, &cursor)) {
        return id == RETRO_DEVICE_ID_POINTER_IS_OFFSCREEN ? 1 : 0;
    }
    const int x = cursor.x - g_shownX, y = cursor.y - g_shownY;
    const bool inside = x >= 0 && y >= 0 && x < w && y < h;
    switch (id) {
        case RETRO_DEVICE_ID_POINTER_X:
            return static_cast<int16_t>(std::clamp(x * 0xfffe / std::max(1, w - 1) - 0x7fff, -0x7fff, 0x7fff));
        case RETRO_DEVICE_ID_POINTER_Y:
            return static_cast<int16_t>(std::clamp(y * 0xfffe / std::max(1, h - 1) - 0x7fff, -0x7fff, 0x7fff));
        case RETRO_DEVICE_ID_POINTER_PRESSED: {
            const bool pressed = inside && GetForegroundWindow() == g_window && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
            // RANGA_RETRO_DEBUG=1: each touch where it lands on the picture, from 0 to 1 on each side.
            static bool was = false;
            static const bool debug = std::getenv("RANGA_RETRO_DEBUG") != nullptr;
            if (debug && pressed && !was) Log("[retro] toque em %.3f, %.3f da imagem\n", x / double(w), y / double(h));
            was = pressed;
            return pressed;
        }
        case RETRO_DEVICE_ID_POINTER_IS_OFFSCREEN:
            return !inside;
        case RETRO_DEVICE_ID_POINTER_COUNT:
            return inside ? 1 : 0;
    }
    return 0;
}

// The libretro mouse: buttons while the window is in front, and how far it moved since the core last asked.
int16_t MouseState(unsigned id) {
    g_wantsPointer = true;
    if (g_scripted || GetForegroundWindow() != g_window) return 0;
    static POINT last{};
    static bool known = false;
    POINT now{};
    GetCursorPos(&now);
    switch (id) {
        case RETRO_DEVICE_ID_MOUSE_X:
        case RETRO_DEVICE_ID_MOUSE_Y: {
            if (!known) {
                last = now;
                known = true;
            }
            const int moved = id == RETRO_DEVICE_ID_MOUSE_X ? now.x - last.x : now.y - last.y;
            if (id == RETRO_DEVICE_ID_MOUSE_X) last.x = now.x;
            else last.y = now.y;
            return static_cast<int16_t>(std::clamp(moved, -0x7fff, 0x7fff));
        }
        case RETRO_DEVICE_ID_MOUSE_LEFT: return (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        case RETRO_DEVICE_ID_MOUSE_RIGHT:
            g_coreRightButton = true;
            return (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
        case RETRO_DEVICE_ID_MOUSE_MIDDLE: return (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0;
    }
    return 0;
}

int16_t RETRO_CALLCONV InputState(unsigned port, unsigned device, unsigned index, unsigned id) {
    // RANGA_RETRO_DEBUG=1: each kind of question the core asks about the controls, once.
    static const bool debug = std::getenv("RANGA_RETRO_DEBUG") != nullptr;
    if (debug) {
        static std::set<unsigned> asked;
        if (asked.insert((port << 24) | (device << 16) | (index << 12) | id).second)
            Log("[retro] o core perguntou: porta %u, aparelho %u, índice %u, botão %u\n", port, device, index, id);
    }
    // The xemu core asks for player 1 as port 2 and player 2 as port 3 (the Xbox's USB port less one, xemu's
    // port_map { 3, 4, 1, 2 }), so its dashboard and games saw no controller on ports 0 and 1.
    if (g_xemuPorts) port = (port + 2) % 4;
    if (Netplay::Lockstep()) {
        const Netplay::Input& input = Netplay::InputOf(port);
        switch (device & RETRO_DEVICE_MASK) {
            case RETRO_DEVICE_JOYPAD:
                if (id == RETRO_DEVICE_ID_JOYPAD_MASK) return static_cast<int16_t>(input.mask);
                return id < 16 ? (input.mask >> id) & 1 : 0;
            case RETRO_DEVICE_ANALOG:
                if (index == RETRO_DEVICE_INDEX_ANALOG_BUTTON) return id < 16 && ((input.mask >> id) & 1) ? 0x7fff : 0;
                if (index > RETRO_DEVICE_INDEX_ANALOG_RIGHT || id > RETRO_DEVICE_ID_ANALOG_Y) return 0;
                return input.axis[index * 2 + id];
            // Each player's mouse, as it came with their buttons (all zero at a table that does not carry it).
            case RETRO_DEVICE_POINTER:
                switch (id) {
                    case RETRO_DEVICE_ID_POINTER_X: return input.pointer[0];
                    case RETRO_DEVICE_ID_POINTER_Y: return input.pointer[1];
                    case RETRO_DEVICE_ID_POINTER_PRESSED: return (input.pointerBits & Netplay::kPointerPressed) != 0;
                    case RETRO_DEVICE_ID_POINTER_IS_OFFSCREEN: return (input.pointerBits & Netplay::kPointerOffscreen) != 0;
                    case RETRO_DEVICE_ID_POINTER_COUNT: return (input.pointerBits & Netplay::kPointerOffscreen) == 0;
                }
                return 0;
            case RETRO_DEVICE_MOUSE:
                switch (id) {
                    case RETRO_DEVICE_ID_MOUSE_LEFT: return (input.pointerBits & Netplay::kMouseLeft) != 0;
                    case RETRO_DEVICE_ID_MOUSE_RIGHT:
                        g_coreRightButton = true;
                        return (input.pointerBits & Netplay::kMouseRight) != 0;
                    case RETRO_DEVICE_ID_MOUSE_MIDDLE: return (input.pointerBits & Netplay::kMouseMiddle) != 0;
                }
                return 0;
        }
        return 0;
    }
    if (port >= kPorts) return 0;
    switch (device & RETRO_DEVICE_MASK) {
        case RETRO_DEVICE_JOYPAD:
            if (id == RETRO_DEVICE_ID_JOYPAD_MASK) {
                int16_t mask = 0;
                for (unsigned button = 0; button <= RETRO_DEVICE_ID_JOYPAD_R3; ++button) mask |= static_cast<int16_t>(PadButton(static_cast<int>(port), button) << button);
                return mask;
            }
            return PadButton(static_cast<int>(port), id);
        case RETRO_DEVICE_ANALOG:
            return PadAnalog(static_cast<int>(port), index, id);
        // The PC has one mouse: player 1's.
        case RETRO_DEVICE_POINTER:
            return port == 0 ? PointerState(id) : 0;
        case RETRO_DEVICE_MOUSE:
            return port == 0 ? MouseState(id) : 0;
    }
    return 0;
}

// The rumble a core asks for is only noted here and sent to the pads by the main loop (ApplyRumble): the Switch core asks
// from its emulation thread, and SDL's pads touched from two threads at once corrupted the heap (0xC0000374 in SDL_Quit's
// free, 30/11/2026).
std::atomic<uint16_t> g_rumbleStrong[kPorts], g_rumbleWeak[kPorts];
std::atomic<bool> g_rumbleChanged{false};

bool RETRO_CALLCONV SetRumble(unsigned port, retro_rumble_effect effect, uint16_t strength) {
    if (port >= kPorts) return false;
    (effect == RETRO_RUMBLE_STRONG ? g_rumbleStrong : g_rumbleWeak)[port] = strength;
    g_rumbleChanged = true;
    return true;
}

void ApplyRumble() {
    if (!g_rumbleChanged.exchange(false)) return;
    for (int port = 0; port < kPorts; ++port) {
        if (g_pads[port] == nullptr) continue;
        const uint16_t strong = g_rumbleStrong[port], weak = g_rumbleWeak[port];
        SDL_GameControllerRumble(g_pads[port], strong, weak, strong || weak ? 5000 : 0);
    }
}

// The pads' motion sensors (a DualSense's, a DualShock 4's, a Switch Pro's), for the cores that ask (the Switch's):
// SDL's axes as they are, the accelerometer in g and the gyro in radians per second. A pad without them reads 0.
bool RETRO_CALLCONV SetSensorState(unsigned port, retro_sensor_action action, unsigned) {
    if (port >= kPorts || g_pads[port] == nullptr) return false;
    const bool on = action == RETRO_SENSOR_ACCELEROMETER_ENABLE || action == RETRO_SENSOR_GYROSCOPE_ENABLE;
    const SDL_SensorType type = action == RETRO_SENSOR_ACCELEROMETER_ENABLE || action == RETRO_SENSOR_ACCELEROMETER_DISABLE ? SDL_SENSOR_ACCEL : SDL_SENSOR_GYRO;
    if (action != RETRO_SENSOR_ACCELEROMETER_ENABLE && action != RETRO_SENSOR_ACCELEROMETER_DISABLE && action != RETRO_SENSOR_GYROSCOPE_ENABLE &&
        action != RETRO_SENSOR_GYROSCOPE_DISABLE)
        return false;
    if (!SDL_GameControllerHasSensor(g_pads[port], type)) return false;
    return SDL_GameControllerSetSensorEnabled(g_pads[port], type, on ? SDL_TRUE : SDL_FALSE) == 0;
}

float RETRO_CALLCONV SensorInput(unsigned port, unsigned id) {
    if (port >= kPorts || g_pads[port] == nullptr || id > RETRO_SENSOR_GYROSCOPE_Z) return 0.0f;
    const bool gyro = id >= RETRO_SENSOR_GYROSCOPE_X;
    const SDL_SensorType type = gyro ? SDL_SENSOR_GYRO : SDL_SENSOR_ACCEL;
    if (!SDL_GameControllerIsSensorEnabled(g_pads[port], type)) {
        // A pad plugged in after the core asked: its sensors are switched on the first time they are read.
        if (!SDL_GameControllerHasSensor(g_pads[port], type) || SDL_GameControllerSetSensorEnabled(g_pads[port], type, SDL_TRUE) != 0) return 0.0f;
    }
    float values[3] = {};
    if (SDL_GameControllerGetSensorData(g_pads[port], type, values, 3) != 0) return 0.0f;
    const float value = values[id % 3];
    return gyro ? value : value / SDL_STANDARD_GRAVITY;
}

// ------------------------------------------------------------------------------------------------------- environment

// The PS2's cheats. The core reads one file per game, pcsx2\cheats\<CRC>.pnach, right after it logs the game's CRC
// ("Game CRC = 0x644CFD03") and on the same thread, so Ranga Retro writes that file at that moment: the widescreen
// code (PCSX2's cheats_ws, which Ranga keeps in pcsx2\cheats_ws) when the widescreen is on, then the player's own codes
// (pcsx2\cheats-proprios, from the game's page). With none, the file goes away. With the widescreen code in, the
// picture goes to 16:9.
bool g_ps2 = false, g_ps2Widescreen = false;
// The cheats file this game opened with (FNV-1a of what ComposePs2Cheats wrote; 0 for none): the online table compares
// it, as codes that write the PS2's memory have to be the same on every PC.
uint32_t g_ps2Cheats = 0;
float g_forcedAspect = 0;
void PersistOption(const std::string& key, const std::string& value);

// The PS2 options that stay each player's at an online table: the picture, the sound and this PC's own files. The rest
// is the host's (Netplay's sharedOptions); the BIOS goes apart (a file each PC has under its own name).
bool Ps2OwnOption(const std::string& key) {
    static const char* const keys[] = {"pcsx2_renderer", "pcsx2_upscale_multiplier", "pcsx2_native_scaling",
        "pcsx2_deinterlace_mode", "pcsx2_texture_filtering", "pcsx2_trilinear_filtering", "pcsx2_anisotropic_filtering",
        "pcsx2_dithering", "pcsx2_blending_accuracy", "pcsx2_pcrtc_antiblur", "pcsx2_pcrtc_screen_offsets",
        "pcsx2_vr_mode", "pcsx2_vr_depth", "pcsx2_sw_renderer_threads", "pcsx2_disable_shader_cache",
        "pcsx2_enable_rumble1", "pcsx2_enable_rumble2", "pcsx2_netplay_memcards", "pcsx2_shared_memory_cards",
        "pcsx2_usb_camera", "pcsx2_bios"};
    if (key.rfind("pcsx2_", 0) != 0 || key.rfind("pcsx2_pgs_", 0) == 0 || key.rfind("pcsx2_dev9_", 0) == 0) return true;
    return std::find(std::begin(keys), std::end(keys), key) != std::end(keys);
}

// The GameCube's and the Wii's (Dolphin's) options that stay each player's at an online table: how the picture is drawn
// and shown, the logs, and this PC's own devices (rumble, microphones, a real Wiimote, DSU). The rest is the host's:
// the CPU and DSP, the console's language and screen settings the game reads, the EFB and XFB copies (a game can read
// them back into its memory), the Wiimote's aim and buttons.
bool DolphinOwnOption(const std::string& key) {
    static const char* const keys[] = {"dolphin_renderer", "dolphin_widescreen_hack", "dolphin_aspect_ratio", "dolphin_crop_overscan",
        "dolphin_efb_scale", "dolphin_shader_compilation_mode", "dolphin_wait_for_shaders", "dolphin_anti_aliasing",
        "dolphin_pixel_lighting", "dolphin_disable_fog", "dolphin_mods_enabled", "dolphin_force_texture_filtering_mode",
        "dolphin_max_anisotropy", "dolphin_load_custom_textures", "dolphin_cache_custom_textures", "dolphin_enhance_output_resampling",
        "dolphin_force_true_color", "dolphin_disable_copy_filter", "dolphin_enhance_hdr_output", "dolphin_efb_scaled_copy",
        "dolphin_vertex_rounding", "dolphin_fast_texture_sampling", "dolphin_gpu_texture_decoding", "dolphin_osd_enabled",
        "dolphin_enable_rumble", "dolphin_bluetooth_passthrough", "dolphin_enable_gamecube_mic", "dolphin_hotkey_activate_microphone",
        "dolphin_wiispeak_enable", "dolphin_wiispeak_muted", "dolphin_wii_logi_microphone_enable", "dolphin_libretro_vfs_enabled",
        "dolphin_save_load_settings", "dolphin_call_back_audio_method", "dolphin_rush_presentation", "dolphin_early_presentation",
        "dolphin_precision_frame_timing", "dolphin_emulation_speed", "dolphin_skip_dupe_frames", "dolphin_debug_mode_enabled",
        "dolphin_wiimote_continuous_scanning", "dolphin_cheats_import"};
    if (key.rfind("dolphin_", 0) != 0 || key.rfind("dolphin_log_", 0) == 0 || key.rfind("dolphin_dsu_", 0) == 0) return true;
    return std::find(std::begin(keys), std::end(keys), key) != std::end(keys);
}

// A guest at an online table takes the host's shared options (Netplay's takeOptions): each one the core can change
// running goes in; one that needs the game reopened (its description says "(Restart)") is said on screen instead, since
// the games may part over it. own: the options that stay each player's.
// Dolphin's options that change nothing until the game is opened again, though their descriptions do not say so: the
// console's own settings (SYSCONF), which the emulated Wii reads at its start, and the emulator's CPU and DSP. Taken in
// the middle of a game, the PC goes on with its old value while the host has the new one (the sensor bar, 03/12/2026:
// the Wiimote's pointer worked out apart on each PC and the game parted every five seconds).
bool DolphinRestartOption(const std::string& key) {
    static const char* const keys[] = {"dolphin_sensor_bar_position", "dolphin_language", "dolphin_widescreen", "dolphin_progressive_scan",
        "dolphin_pal60", "dolphin_cpu_core", "dolphin_main_cpu_thread", "dolphin_main_mmu", "dolphin_fastmem", "dolphin_fastmem_arena",
        "dolphin_dsp_hle", "dolphin_dsp_jit", "dolphin_skip_gc_bios", "dolphin_alt_gc_ports_on_wii", "dolphin_cheats_enabled",
        "dolphin_main_load_game_into_memory", "dolphin_disc_based_games_boot_to_wii_menu"};
    return std::find(std::begin(keys), std::end(keys), key) != std::end(keys);
}

// The multitap, for three and four players (ranga_multitap on the game's page; the PS2 has the core's own option):
// "porta 1" and "porta 2" on the PS1 and the Saturn, whose cores take it as an option; "ligado" on the SNES (always the
// second port, as the games ask) and "team" (Sega) or "4way" (EA, both ports) on the Mega Drive, a kind of controller.
// The cores then give ports 0 to 3 to the players in order (measured on Crash Team Racing). The NES and the PC Engine
// need nothing: their cores plug it in by themselves.
enum class Multitap { None, Ps1, Saturn, Snes, MegaDrive };
Multitap g_multitapKind = Multitap::None;
// The NES's core, until this PC's first state from the table (its loadState).
bool g_firstLoadRuns = false;
std::string g_multitap;

Multitap MultitapOf(const std::wstring& coreFile) {
    if (coreFile.rfind(L"swanstation", 0) == 0) return Multitap::Ps1;
    if (coreFile.rfind(L"mednafen_saturn", 0) == 0) return Multitap::Saturn;
    if (coreFile.rfind(L"snes9x", 0) == 0) return Multitap::Snes;
    if (coreFile.rfind(L"genesis_plus_gx", 0) == 0) return Multitap::MegaDrive;
    return Multitap::None;
}

// What the choice is for a core that takes it as an option.
std::vector<std::pair<std::string, std::string>> MultitapOptions() {
    const bool first = g_multitap == "porta 1", second = g_multitap == "porta 2";
    if (g_multitapKind == Multitap::Ps1) return {{"swanstation_ControllerPorts_MultitapMode", first ? "Port1Only" : second ? "Port2Only" : "Disabled"}};
    if (g_multitapKind == Multitap::Saturn)
        return {{"beetle_saturn_multitap_port1", first ? "enabled" : "disabled"}, {"beetle_saturn_multitap_port2", second ? "enabled" : "disabled"}};
    return {};
}

// The PS1's core now and then ends a frame with whole frames of the processor's time still to run. It saves that state
// and then refuses to load it, starting the game from zero (Crash Team Racing while it loads, one state in eighty).
// Those cycles are the first thing in the processor's part; in a state that loads they are none.
bool StateLoads(const void* data, size_t size) {
    if (g_multitapKind != Multitap::Ps1) return true;
    static const char mark[] = "\x03\0\0\0CPU";
    const auto* bytes = static_cast<const char*>(data);
    const auto* end = bytes + std::min<size_t>(size, 0x4000);
    const auto* found = std::search(bytes, end, mark, mark + 7);
    if (end - found < 11) return true;
    int32_t pending = 0;
    std::memcpy(&pending, found + 7, sizeof(pending));
    return pending < 100000;
}

// And the kind of controller on each port.
void PlugControllers() {
    for (unsigned port = 0; port < kPorts; ++port) {
        unsigned device = g_portDevice;
        if (g_multitapKind == Multitap::Snes && g_multitap == "ligado" && port == 1) device = 257;
        if (g_multitapKind == Multitap::MegaDrive && g_multitap == "team" && port == 0) device = 1793;
        if (g_multitapKind == Multitap::MegaDrive && g_multitap == "4way" && port < 2) device = 1281;
        g.core.setControllerPort(port, device);
    }
}

void TakeHostOptions(const std::vector<std::pair<std::string, std::string>>& options, bool (*own)(const std::string&),
                     std::vector<std::wstring>& restart, bool (*needsRestart)(const std::string&) = nullptr) {
    int taken = 0;
    for (const auto& [key, value] : options) {
        if (key.rfind("ranga:", 0) == 0 || own(key)) continue;
        const auto mine = g.options.find(key);
        if (mine != g.options.end() && mine->second == value) continue;
        const auto info = g.optionInfo.find(key);
        if ((needsRestart != nullptr && needsRestart(key)) ||
            (info != g.optionInfo.end() && info->second.description.find("(Restart)") != std::string::npos)) {
            Log("[online] opção %s: %s aqui, %s no anfitrião (só muda reabrindo o jogo)\n", key.c_str(),
                mine != g.options.end() ? mine->second.c_str() : "-", value.c_str());
            std::string label = info != g.optionInfo.end() && !info->second.description.empty() ? info->second.description : key;
            if (const size_t cut = label.rfind(" > "); cut != std::string::npos) label = label.substr(cut + 3);
            if (const size_t cut = label.find(" (Restart)"); cut != std::string::npos) label.resize(cut);
            restart.push_back(Wide(label));
            continue;
        }
        Log("[online] opção do anfitrião: %s = %s\n", key.c_str(), value.c_str());
        g.options[key] = value;
        ++taken;
    }
    if (taken > 0) g.optionsChanged = true;
}

void ShowMessage(const std::wstring& text, unsigned frames);

void SayRestartOptions(const std::vector<std::wstring>& restart) {
    if (restart.empty()) return;
    std::wstring text = L"Online: diferente do anfitrião, o jogo pode se separar: ";
    for (size_t i = 0; i < restart.size(); ++i) text += (i ? L", " : L"") + restart[i];
    text += L". Deixem igual na página do jogo.";
    ShowMessage(text, 900);
}

void ComposePs2Cheats(const std::string& crc) {
    const std::wstring pcsx2 = Wide(g.systemDir) + L"\\pcsx2", name = Wide(crc) + L".pnach";
    const std::wstring target = pcsx2 + L"\\cheats\\" + name, wsPath = pcsx2 + L"\\cheats_ws\\" + name;
    const std::wstring ownFolder = pcsx2 + L"\\cheats-proprios", ownPath = ownFolder + L"\\" + name;
    const auto ws = ReadFile(wsPath);
    auto own = ReadFile(ownPath);
    // A file the player put in pcsx2\cheats by hand before (not the widescreen copy Ranga used to leave there, nor one
    // this function wrote, which starts with kMark) is theirs: it moves to their own codes instead of being overwritten.
    static const std::string kMark = "// Ranga: montado ao abrir o jogo (tela larga + pcsx2\\cheats-proprios); mude os cheats na página do jogo\n";
    if (own.empty()) {
        const auto old = ReadFile(target);
        const bool ours = old.size() >= kMark.size() && std::memcmp(old.data(), kMark.data(), kMark.size()) == 0;
        if (!old.empty() && old != ws && !ours) {
            CreateDirectoryW(ownFolder.c_str(), nullptr);
            WriteFile(ownPath, old.data(), old.size());
            own = old;
            Log("[retro] cheats: %s.pnach que estava em pcsx2\\cheats foi guardado como cheats seus\n", crc.c_str());
        }
    }
    std::vector<unsigned char> body;
    if (g_ps2Widescreen && !ws.empty()) {
        body = ws;
        body.push_back('\n');
        g_forcedAspect = 16.0f / 9.0f;
        Log("[retro] tela larga: código %s.pnach, imagem em 16:9\n", crc.c_str());
    }
    if (!own.empty()) {
        body.insert(body.end(), own.begin(), own.end());
        body.push_back('\n');
        Log("[retro] cheats seus: %s.pnach\n", crc.c_str());
    }
    CreateDirectoryW((pcsx2 + L"\\cheats").c_str(), nullptr);
    g_ps2Cheats = 0;
    if (!body.empty()) {
        g_ps2Cheats = 2166136261u;
        for (const unsigned char c : body) g_ps2Cheats = (g_ps2Cheats ^ c) * 16777619u;
    }
    if (body.empty()) DeleteFileW(target.c_str());
    else {
        body.insert(body.begin(), kMark.begin(), kMark.end());
        WriteFile(target, body.data(), body.size());
    }
}

void RETRO_CALLCONV CoreLog(retro_log_level level, const char* format, ...) {
    static const char* names[] = {"debug", "info", "aviso", "erro"};
    static const bool debug = std::getenv("RANGA_RETRO_DEBUG") != nullptr;
    char text[2048];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (g_ps2) {
        // "ELF (cdrom0:\SCUS_973.30;1) Game CRC = 0x644CFD03": the cheats go in before the core looks for them, and the
        // game's page learns the CRC (where the player's own codes go).
        if (const char* found = std::strstr(text, "Game CRC = 0x"); found != nullptr) {
            std::string crc(found + 13, 0);
            for (const char* c = found + 13; crc.size() < 8 && std::isxdigit(static_cast<unsigned char>(*c)); ++c)
                crc += static_cast<char>(std::toupper(static_cast<unsigned char>(*c)));
            if (crc.size() == 8) {
                ComposePs2Cheats(crc);
                const auto known = g.overrides.find("ranga_ps2_crc");
                if (known == g.overrides.end() || known->second != crc) {
                    g.overrides["ranga_ps2_crc"] = crc;
                    PersistOption("ranga_ps2_crc", crc);
                }
            }
        }
        // The disc's number, SLUS-21065 for SLUS_210.65, for what is chosen by game at the next opening.
        if (const char* found = std::strstr(text, "ELF (cdrom0:\\"); found != nullptr && std::strstr(text, "Game CRC") != nullptr) {
            std::string serial;
            for (const char* c = found + 13; *c != '\0' && *c != ';' && *c != ')' && serial.size() < 16; ++c) {
                if (*c == '_') serial += '-';
                else if (*c != '.') serial += static_cast<char>(std::toupper(static_cast<unsigned char>(*c)));
            }
            const auto known = g.overrides.find("ranga_ps2_jogo");
            if (!serial.empty() && (known == g.overrides.end() || known->second != serial)) {
                g.overrides["ranga_ps2_jogo"] = serial;
                PersistOption("ranga_ps2_jogo", serial);
            }
        }
        // "60fps patch applied (needs 180% EE cyclerate)": that 60 FPS code only runs with the PS2's processor sped up.
        // Unless the player picked a speed, it goes up now (if the core takes it while running) and from the next
        // opening on (ranga_ps2_ee, which Ranga Retro applies while the 60 FPS is on).
        if (const char* found = std::strstr(text, "patch applied (needs "); found != nullptr && std::strstr(found, "EE cyclerate") != nullptr) {
            const int percent = std::atoi(found + 21);
            const char* value = percent >= 300 ? "300% (Overclock)" : percent >= 180 ? "180% (Overclock)" : percent >= 130 ? "130% (Overclock)" : nullptr;
            const auto own = g.overrides.find("pcsx2_ee_cycle_rate");
            const bool chosen = own != g.overrides.end() && own->second != "auto";
            if (value != nullptr && !chosen) {
                Log("[retro] 60 FPS: o código pede o processador do PS2 a %d%%; usando %s\n", percent, value);
                g.options["pcsx2_ee_cycle_rate"] = value;
                g.optionsChanged = true;
                const auto known = g.overrides.find("ranga_ps2_ee");
                if (known == g.overrides.end() || known->second != value) {
                    g.overrides["ranga_ps2_ee"] = value;
                    PersistOption("ranga_ps2_ee", value);
                }
            }
        }
    }
    // Dolphin: "Active title: Mario Kart Wii (RMCE01)", the game whose saves a table shares.
    if (const char* found = std::strstr(text, "Active title: "); found != nullptr) {
        const char* open = std::strrchr(found, '(');
        if (open != nullptr && std::strlen(open) >= 8 && open[7] == ')') g_dolphinGameId.assign(open + 1, 6);
    }
    if (level == RETRO_LOG_DEBUG && !debug) return;
    std::fprintf(stderr, "[core %s] %s", names[std::min<int>(level, 3)], text);
    std::fflush(stderr);
}

template <typename Value> void DescribeOption(const char* key, const char* description, const Value* values) {
    if (key == nullptr) return;
    auto& info = g.optionInfo[key];
    if (info.description.empty() && info.values.empty()) g.optionOrder.push_back(key);
    info.description = description != nullptr ? description : "";
    info.values.clear();
    for (const Value* value = values; value->value != nullptr; ++value) info.values.push_back({value->value, value->label != nullptr ? value->label : ""});
}

void SetOption(const char* key, const char* defaultValue) {
    if (key == nullptr) return;
    const auto found = g.overrides.find(key);
    g.options[key] = found != g.overrides.end() ? found->second : defaultValue != nullptr ? defaultValue : "";
}

// The box a core's keyboard request opens (RANGA_ENVIRONMENT_GET_TEXT); defined with the menu, below.
bool AskText(ranga_text_request& request);

void ShowMessage(const std::wstring& text, unsigned frames) {
    g.message = text;
    g.messageUntil = GetTickCount64() + std::max(1500u, frames * 17u);
}

// F12: the window's picture (whatever draws it: Ranga's video, OpenGL, Vulkan or the core's own renderer) as a PNG in
// the game's captures folder, which Ranga's game page (Capturas) lists. Ranga says where (RANGA_CAPTURAS); started
// otherwise, capturas\ beside the program.
void SaveCapture() {
    RECT client{};
    if (g_window == nullptr || !GetClientRect(g_window, &client) || client.right <= 0 || client.bottom <= 0) return;
    const int width = client.right, height = client.bottom;
    HDC screen = GetDC(g_window);
    HDC memory = CreateCompatibleDC(screen);
    HBITMAP bitmap = CreateCompatibleBitmap(screen, width, height);
    HGDIOBJ old = SelectObject(memory, bitmap);
    // PW_CLIENTONLY | PW_RENDERFULLCONTENT: the composed picture, GPU swapchains included.
    const bool printed = PrintWindow(g_window, memory, 0x1 | 0x2) != FALSE;
    std::vector<unsigned char> pixels(static_cast<size_t>(width) * height * 4);
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), width, -height, 1, 32, BI_RGB};
    const bool read = printed && GetDIBits(memory, bitmap, 0, static_cast<UINT>(height), pixels.data(), &info, DIB_RGB_COLORS) == height;
    // The Switch's, PS3's and Xbox 360's cores draw in a window of their own with Vulkan, which PrintWindow often
    // gives back black: then the game's rectangle as the monitor shows it now (the game is in front: F12 was pressed
    // on it), and only that rectangle.
    const auto black = [&] {
        for (int k = 0; k < 64; ++k) {
            const size_t x = static_cast<size_t>(width) * (k % 8 * 2 + 1) / 16, y = static_cast<size_t>(height) * (k / 8 * 2 + 1) / 16;
            const unsigned char* p = &pixels[(y * width + x) * 4];
            if (p[0] > 10 || p[1] > 10 || p[2] > 10) return false;
        }
        return true;
    };
    bool fromScreen = false;
    if ((!read || black()) && IsWindowVisible(g_window) && !IsIconic(g_window)) {
        POINT origin{0, 0};
        ClientToScreen(g_window, &origin);
        HDC desktop = GetDC(nullptr);
        if (BitBlt(memory, 0, 0, width, height, desktop, origin.x, origin.y, SRCCOPY | CAPTUREBLT) &&
            GetDIBits(memory, bitmap, 0, static_cast<UINT>(height), pixels.data(), &info, DIB_RGB_COLORS) == height) {
            fromScreen = true;
        }
        ReleaseDC(nullptr, desktop);
    }
    SelectObject(memory, old);
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(g_window, screen);
    if (!read && !fromScreen) {
        ShowMessage(L"Não deu para tirar a captura", 120);
        return;
    }
    if (fromScreen) Log("[retro] captura pela tela (a janela do core não se deixou copiar)\n");
    for (size_t i = 0; i < pixels.size(); i += 4) {
        std::swap(pixels[i], pixels[i + 2]);
        pixels[i + 3] = 255;
    }
    std::string png;
    stbi_write_png_to_func([](void* context, void* data, int size) { static_cast<std::string*>(context)->append(static_cast<const char*>(data), static_cast<size_t>(size)); },
                           &png, width, height, 4, pixels.data(), width * 4);
    std::wstring folder;
    if (const wchar_t* asked = _wgetenv(L"RANGA_CAPTURAS"); asked != nullptr && asked[0] != L'\0') {
        folder = asked;
    } else {
        wchar_t program[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, program, MAX_PATH);
        folder = program;
        folder = folder.substr(0, folder.find_last_of(L"\\/")) + L"\\capturas";
    }
    for (size_t at = folder.find(L'\\', 3); at != std::wstring::npos; at = folder.find(L'\\', at + 1)) CreateDirectoryW(folder.substr(0, at).c_str(), nullptr);
    CreateDirectoryW(folder.c_str(), nullptr);
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t name[64];
    swprintf(name, 64, L"\\%04u-%02u-%02u %02u-%02u-%02u.png", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    const bool saved = !png.empty() && WriteFile(folder + name, png.data(), png.size());
    Log("[retro] captura %ls: %s\n", (folder + name).c_str(), saved ? "salva" : "falhou");
    ShowMessage(saved ? L"Captura salva (veja em Capturas, na página do jogo)" : L"Não deu para salvar a captura", 150);
}

bool RETRO_CALLCONV Environment(unsigned command, void* data) {
    switch (command) {
        case RETRO_ENVIRONMENT_GET_CAN_DUPE:
            *static_cast<bool*>(data) = true;
            return true;
        case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: {
            const auto format = *static_cast<const retro_pixel_format*>(data);
            if (format > RETRO_PIXEL_FORMAT_RGB565) return false;
            g.pixelFormat = format;
            return true;
        }
        case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
        case RETRO_ENVIRONMENT_GET_CORE_ASSETS_DIRECTORY:
            *static_cast<const char**>(data) = g.systemDir.c_str();
            return true;
        case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
            *static_cast<const char**>(data) = g.saveDir.c_str();
            return true;
        case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
            static_cast<retro_log_callback*>(data)->log = CoreLog;
            return true;
        case RETRO_ENVIRONMENT_GET_LANGUAGE: {
            // Ranga's language (RANGA_IDIOMA from the client: pt, en, ru, es); Brazilian Portuguese without it.
            const char* code = std::getenv("RANGA_IDIOMA");
            const std::string lang = code != nullptr ? code : "pt";
            *static_cast<unsigned*>(data) = lang == "en" ? RETRO_LANGUAGE_ENGLISH : lang == "ru" ? RETRO_LANGUAGE_RUSSIAN : lang == "es" ? RETRO_LANGUAGE_SPANISH : RETRO_LANGUAGE_PORTUGUESE_BRAZIL;
            return true;
        }
        case RETRO_ENVIRONMENT_GET_USERNAME:
            *static_cast<const char**>(data) = "Ranga";
            return true;
        case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS:
            return true;
        case RETRO_ENVIRONMENT_GET_INPUT_MAX_USERS:
            *static_cast<unsigned*>(data) = kPorts;
            return true;
        case RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE:
            if (data != nullptr) *static_cast<int*>(data) = 3;
            return true;
        case RETRO_ENVIRONMENT_GET_FASTFORWARDING:
            if (data != nullptr) *static_cast<bool*>(data) = false;
            return true;
        case RETRO_ENVIRONMENT_GET_MESSAGE_INTERFACE_VERSION:
            *static_cast<unsigned*>(data) = 0;
            return true;
        case RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE:
            static_cast<retro_rumble_interface*>(data)->set_rumble_state = SetRumble;
            return true;
        case RANGA_ENVIRONMENT_SET_ROOM_PING: {
            const auto* room = static_cast<const ranga_room_ping*>(data);
            if (room == nullptr) return false;
            PingBar::SetRoom(g_window, room->ms, room->others != nullptr ? room->others : "");
            return true;
        }
        case RETRO_ENVIRONMENT_GET_SENSOR_INTERFACE: {
            auto* sensors = static_cast<retro_sensor_interface*>(data);
            sensors->set_sensor_state = SetSensorState;
            sensors->get_sensor_input = SensorInput;
            return true;
        }
        case RETRO_ENVIRONMENT_SET_MESSAGE: {
            const auto* message = static_cast<const retro_message*>(data);
            Log("[core] %s\n", message->msg);
            ShowMessage(Wide(message->msg), message->frames);
            return true;
        }
        case RETRO_ENVIRONMENT_SET_GEOMETRY:
            g.av.geometry = *static_cast<const retro_game_geometry*>(data);
            return true;
        case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
            g.av = *static_cast<const retro_system_av_info*>(data);
            Log("[retro] o core mudou para %ux%u, %.3f fps, som %.0f Hz\n", g.av.geometry.base_width, g.av.geometry.base_height, g.av.timing.fps, g.av.timing.sample_rate);
            return true;
        case RETRO_ENVIRONMENT_SET_FRAME_TIME_CALLBACK:
            g.frameTime = *static_cast<const retro_frame_time_callback*>(data);
            return true;

        // Core options. The client answers with the newest format it reads, and every format comes down to a key and its
        // default value, which the options file can override.
        case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
            *static_cast<unsigned*>(data) = 2;
            return true;
        case RETRO_ENVIRONMENT_SET_VARIABLES:
            for (const auto* variable = static_cast<const retro_variable*>(data); variable->key != nullptr; ++variable) {
                // "Description; first|second|third": the first value is the default.
                std::string values = variable->value != nullptr ? variable->value : "";
                const size_t semicolon = values.find("; ");
                const std::string description = semicolon == std::string::npos ? "" : values.substr(0, semicolon);
                values = semicolon == std::string::npos ? values : values.substr(semicolon + 2);
                SetOption(variable->key, values.substr(0, values.find('|')).c_str());
                auto& info = g.optionInfo[variable->key];
                if (info.values.empty()) g.optionOrder.push_back(variable->key);
                info.description = description;
                for (size_t start = 0; start <= values.size();) {
                    size_t end = values.find('|', start);
                    if (end == std::string::npos) end = values.size();
                    info.values.push_back({values.substr(start, end - start), ""});
                    start = end + 1;
                }
            }
            return true;
        case RETRO_ENVIRONMENT_SET_CORE_OPTIONS:
            for (const auto* option = static_cast<const retro_core_option_definition*>(data); option->key != nullptr; ++option) {
                SetOption(option->key, option->default_value);
                DescribeOption(option->key, option->desc, option->values);
            }
            return true;
        case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_INTL:
            for (const auto* option = static_cast<const retro_core_options_intl*>(data)->us; option->key != nullptr; ++option) {
                SetOption(option->key, option->default_value);
                DescribeOption(option->key, option->desc, option->values);
            }
            return true;
        case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2:
            for (const auto* option = static_cast<const retro_core_options_v2*>(data)->definitions; option->key != nullptr; ++option) {
                SetOption(option->key, option->default_value);
                DescribeOption(option->key, option->desc, option->values);
            }
            return true;
        case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2_INTL:
            for (const auto* option = static_cast<const retro_core_options_v2_intl*>(data)->us->definitions; option->key != nullptr; ++option) {
                SetOption(option->key, option->default_value);
                DescribeOption(option->key, option->desc, option->values);
            }
            return true;
        case RETRO_ENVIRONMENT_GET_VARIABLE: {
            auto* variable = static_cast<retro_variable*>(data);
            const std::string key = variable->key != nullptr ? variable->key : "";
            const std::string* value = nullptr;
            if (const auto found = g.options.find(key); found != g.options.end()) value = &found->second;
            // A key the core never listed but the game's options file has (Ranga's own, for the core's online rooms).
            else if (const auto extra = g.overrides.find(key); extra != g.overrides.end()) value = &extra->second;
            variable->value = value != nullptr ? value->c_str() : nullptr;
            // RANGA_RETRO_DEBUG=1: each option the core asks for, once, with the answer.
            if (static std::set<std::string> asked; std::getenv("RANGA_RETRO_DEBUG") != nullptr && asked.insert(key).second)
                Log("[retro] o core perguntou %s: %s\n", key.c_str(), value != nullptr ? value->c_str() : "(nada)");
            return value != nullptr;
        }
        case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
            *static_cast<bool*>(data) = g.optionsChanged;
            g.optionsChanged = false;
            return true;

        case RETRO_ENVIRONMENT_SET_NETPACKET_INTERFACE:
            // Kept for linked play (StartOnline); a core that offers it plays the usual way everywhere else.
            if (data != nullptr) g_netpacket = *static_cast<const retro_netpacket_callback*>(data);
            else g_netpacket = {};
            return true;

        // Information the client takes note of without needing it.
        case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY:
        case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_UPDATE_DISPLAY_CALLBACK:
            return true;
        case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
            // RANGA_RETRO_DEBUG=1: the kinds of controller the core offers on each port, with their numbers.
            if (std::getenv("RANGA_RETRO_DEBUG") != nullptr && data != nullptr) {
                const auto* ports = static_cast<const retro_controller_info*>(data);
                for (unsigned port = 0; ports[port].types != nullptr; ++port)
                    for (unsigned i = 0; i < ports[port].num_types; ++i)
                        Log("[retro] controle que o core aceita: porta %u, %u = %s\n", port, ports[port].types[i].id,
                            ports[port].types[i].desc != nullptr ? ports[port].types[i].desc : "?");
            }
            return true;
        case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
        case RETRO_ENVIRONMENT_SET_SUBSYSTEM_INFO:
        case RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL:
            return true;
        // Where the game's memory is, for RetroAchievements (Achievements.hpp).
        case RETRO_ENVIRONMENT_SET_MEMORY_MAPS:
            Achievements::SetMemoryMap(static_cast<const retro_memory_map*>(data));
            return true;
        case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME:
            g.supportsNoGame = data != nullptr && *static_cast<const bool*>(data);
            return true;
        case RETRO_ENVIRONMENT_SET_SUPPORT_ACHIEVEMENTS:
        case RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS:
            return true;

        // The GPU: OpenGL, compatibility or core profile. Vulkan and Direct3D contexts are refused, and a core then
        // falls back to another renderer or says it cannot run.
        case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER:
            *static_cast<unsigned*>(data) = g_preferVulkan ? RETRO_HW_CONTEXT_VULKAN : RETRO_HW_CONTEXT_OPENGL_CORE;
            return true;
        case RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE: {
            const auto* face = g_hwVulkan ? RetroVulkan::Interface() : nullptr;
            *static_cast<const retro_hw_render_interface**>(data) = reinterpret_cast<const retro_hw_render_interface*>(face);
            return face != nullptr;
        }
        case RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE: {
            const auto* face = static_cast<const retro_hw_render_context_negotiation_interface*>(data);
            if (face->interface_type != RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN) return false;
            g_negotiation = reinterpret_cast<const retro_hw_render_context_negotiation_interface_vulkan*>(data);
            return true;
        }
        case RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT: {
            auto* face = static_cast<retro_hw_render_context_negotiation_interface*>(data);
            face->interface_version = face->interface_type == RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN ? 2 : 0;
            return true;
        }
        case RETRO_ENVIRONMENT_SET_HW_RENDER: {
            auto* request = static_cast<retro_hw_render_callback*>(data);
            g_hwVulkan = request->context_type == RETRO_HW_CONTEXT_VULKAN;
            if (g_hwVulkan) {
                g_hw = *request;
                g_hwActive = true;
                Log("[retro] o core desenha com Vulkan\n");
                return true;
            }
            if (request->context_type != RETRO_HW_CONTEXT_OPENGL && request->context_type != RETRO_HW_CONTEXT_OPENGL_CORE) {
                Log("[retro] o core pediu um contexto de GPU que o Ranga Retro não tem (tipo %u)\n", static_cast<unsigned>(request->context_type));
                return false;
            }
            request->get_current_framebuffer = HwCurrentFramebuffer;
            request->get_proc_address = HwProcAddress;
            g_hw = *request;
            g_hwActive = true;
            Log("[retro] o core desenha com OpenGL %s %u.%u\n", request->context_type == RETRO_HW_CONTEXT_OPENGL_CORE ? "core" : "", request->version_major, request->version_minor);
            return true;
        }

        // Ranga's own commands (RangaRetroExt.h).
        case RANGA_ENVIRONMENT_GET_WINDOW:
            if (g_window == nullptr) return false;
            *static_cast<HWND*>(data) = g_window;
            if (!g_coreDraws) Log("[retro] o core desenha sozinho na janela do jogo\n");
            g_coreDraws = true;
            return true;
        case RANGA_ENVIRONMENT_SET_FPS:
            g_coreFps = *static_cast<const float*>(data);
            // A core that draws in the window by itself (PS3, Switch) never hands a frame over: its first frames per
            // second count as its first frame (the test before publishing looks for this line).
            if (g_coreFps > 0 && !g_firstFrameSeen) {
                g_firstFrameSeen = true;
                Log("[retro] tempo: primeiro quadro aos %.0f ms (o core desenha na janela)\n", SinceStart());
            }
            return true;
        case RANGA_ENVIRONMENT_GET_TEXT:
            return data != nullptr && AskText(*static_cast<ranga_text_request*>(data));
    }
    // RANGA_RETRO_DEBUG=1 also names each request Ranga does not answer, once, and keeps the core's debug messages.
    static const bool debug = std::getenv("RANGA_RETRO_DEBUG") != nullptr;
    static std::set<unsigned> told;
    if (debug && told.insert(command).second) Log("[retro] pedido sem resposta: %u (0x%X)\n", command & 0xffff, command);
    return false;
}

// ----------------------------------------------------------------------------------------------------- video, audio

uint32_t Expand5(uint32_t value) { return (value << 3) | (value >> 2); }
uint32_t Expand6(uint32_t value) { return (value << 2) | (value >> 4); }

// RANGA_RETRO_STATS: frames the core handed over and frames it repeated, since the last stats line.
int g_statsFrames = 0, g_statsDupes = 0;

// How long opening the game took, step by step, in game.log: the program started at g_startedAt; the first frame the
// core hands over (picture or not) closes the count.
LARGE_INTEGER g_startedAt{}, g_counterRate{};
double SinceStart() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return g_counterRate.QuadPart == 0 ? 0 : static_cast<double>(now.QuadPart - g_startedAt.QuadPart) * 1000.0 / static_cast<double>(g_counterRate.QuadPart);
}
bool g_firstFrameSeen = false;

void RETRO_CALLCONV VideoRefresh(const void* data, unsigned width, unsigned height, size_t pitch) {
    if (!g_firstFrameSeen) {
        g_firstFrameSeen = true;
        Log("[retro] tempo: primeiro quadro aos %.0f ms\n", SinceStart());
    }
    // A null frame repeats the previous one (GET_CAN_DUPE).
    if (data == nullptr || width == 0 || height == 0) {
        ++g_statsDupes;
        return;
    }
    ++g_statsFrames;
    // A GPU frame is already in the framebuffer; only its size is news.
    if (data == RETRO_HW_FRAME_BUFFER_VALID) {
        // RANGA_RETRO_DEBUG=1: each new size of the core's GPU frame.
        if ((width != g_hwFrameWidth || height != g_hwFrameHeight) && std::getenv("RANGA_RETRO_DEBUG") != nullptr)
            Log("[retro] quadro da GPU: %ux%u\n", width, height);
        g_hwFrameWidth = width;
        g_hwFrameHeight = height;
        g.frameNew = true;
        return;
    }
    g.frame.resize(static_cast<size_t>(width) * height);
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (unsigned y = 0; y < height; ++y) {
        uint32_t* out = g.frame.data() + static_cast<size_t>(y) * width;
        const uint8_t* row = bytes + y * pitch;
        if (g.pixelFormat == RETRO_PIXEL_FORMAT_XRGB8888) {
            const auto* in = reinterpret_cast<const uint32_t*>(row);
            for (unsigned x = 0; x < width; ++x) out[x] = in[x] | 0xff000000u;
        } else if (g.pixelFormat == RETRO_PIXEL_FORMAT_RGB565) {
            const auto* in = reinterpret_cast<const uint16_t*>(row);
            for (unsigned x = 0; x < width; ++x) out[x] = 0xff000000u | Expand5(in[x] >> 11) << 16 | Expand6((in[x] >> 5) & 63) << 8 | Expand5(in[x] & 31);
        } else {
            const auto* in = reinterpret_cast<const uint16_t*>(row);
            for (unsigned x = 0; x < width; ++x) out[x] = 0xff000000u | Expand5((in[x] >> 10) & 31) << 16 | Expand5((in[x] >> 5) & 31) << 8 | Expand5(in[x] & 31);
        }
    }
    g.frameWidth = width;
    g.frameHeight = height;
    g.frameNew = true;
}

void RETRO_CALLCONV AudioSample(int16_t left, int16_t right) {
    g.audio.push_back(left);
    g.audio.push_back(right);
}

size_t RETRO_CALLCONV AudioBatch(const int16_t* data, size_t frames) {
    g.audio.insert(g.audio.end(), data, data + frames * 2);
    return frames;
}

// The core's sound reaches the device resampled, with its rate nudged by up to half a percent so the queue stays near
// its target: the display's refresh, not the sound card, sets the pace, and neither drifts away from the other.
class Audio {
public:
    bool Open() {
        SDL_AudioSpec want{}, have{};
        want.freq = 48000;
        want.format = AUDIO_S16SYS;
        want.channels = 2;
        want.samples = 512;
        device = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
        if (device == 0) {
            Log("[retro] sem som: %s\n", SDL_GetError());
            return false;
        }
        SDL_PauseAudioDevice(device, 0);
        return true;
    }
    ~Audio() { if (device != 0) SDL_CloseAudioDevice(device); }
    unsigned Queued() const { return device != 0 ? SDL_GetQueuedAudioSize(device) : 0; }
    void Clear() { if (device != 0) SDL_ClearQueuedAudio(device); }

    void Push(const std::vector<int16_t>& in, double inputRate) {
        if (device == 0 || in.size() < 4 || inputRate <= 0) return;
        const double target = 0.064 * 48000 * 4, queued = SDL_GetQueuedAudioSize(device);
        // Far behind (the game was paused or the window dragged): start over instead of playing late. Nearly empty (the
        // start, or a stall): fill up to the target with silence at once, which the nudge alone would take minutes to do.
        if (queued > target * 4) SDL_ClearQueuedAudio(device);
        if (queued < target / 4) {
            const std::vector<int16_t> silence(static_cast<size_t>(target - queued) / sizeof(int16_t) & ~size_t{1});
            SDL_QueueAudio(device, silence.data(), static_cast<Uint32>(silence.size() * sizeof(int16_t)));
        }
        const double nudge = std::clamp((target - queued) / target, -1.0, 1.0) * 0.005;
        const double step = inputRate / 48000.0 / (1.0 + nudge);
        const size_t frames = in.size() / 2;
        out.clear();
        for (; position < static_cast<double>(frames - 1); position += step) {
            const size_t at = static_cast<size_t>(position);
            const double t = position - static_cast<double>(at);
            out.push_back(static_cast<int16_t>(in[at * 2] + (in[at * 2 + 2] - in[at * 2]) * t));
            out.push_back(static_cast<int16_t>(in[at * 2 + 1] + (in[at * 2 + 3] - in[at * 2 + 1]) * t));
        }
        position -= static_cast<double>(frames - 1);
        SDL_QueueAudio(device, out.data(), static_cast<Uint32>(out.size() * sizeof(int16_t)));
    }

private:
    SDL_AudioDeviceID device = 0;
    double position = 0;
    std::vector<int16_t> out;
};

// The picture's filter and size on the screen, from the game's options (ranga_filtro, ranga_escala), for the cores whose
// frames Ranga draws itself: filter 0 sharp pixels, 1 smooth, 2 old TV, 3 plain pixels; size 0 fill, 1 whole
// multiples, 2 stretch.
int g_screenFilter = 0, g_screenScale = 0;

// Draws the frame scaled to the window with the core's aspect ratio, through "sharp bilinear": pixels stay square and
// crisp at any size, and only the seams between them are blended.
const char kShader[] = R"(
cbuffer Frame : register(b0) { float2 texSize; float2 frameSize; float2 scale; float2 pad; };
Texture2D image : register(t0);
SamplerState smooth : register(s0);
struct V { float4 position : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    V v;
    v.uv = float2((id << 1) & 2, id & 2);
    v.position = float4(v.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    v.uv *= frameSize;
    return v;
}
float4 ps(V v) : SV_Target {
    float2 texel = v.uv;
    float2 floored = floor(texel);
    if (pad.x > 2.5) return image.Sample(smooth, (floored + 0.5) / texSize);
    if (pad.x > 0.5 && pad.x < 1.5) return image.Sample(smooth, texel / texSize);
    float2 range = 0.5 - 0.5 / scale;
    float2 center = frac(texel) - 0.5;
    float2 f = (center - clamp(center, -range, range)) * scale + 0.5;
    float4 color = image.Sample(smooth, (floored + f) / texSize);
    if (pad.x > 1.5) {
        // An old TV: dark gaps between the lines (only where a line is at least two screen rows tall) and a faint
        // aperture grille, with the brightness given back so the picture is not dimmer overall.
        float rows = scale.y >= 2.0 ? 0.62 + 0.38 * sin(3.14159 * frac(texel.y)) : 1.0;
        float grille = 0.92 + 0.08 * sin(v.position.x * 2.0944);
        color.rgb = saturate(color.rgb * rows * grille * 1.22);
    }
    return color;
}
)";

class Video {
public:
    bool Create(HWND window) {
        DXGI_SWAP_CHAIN_DESC description{};
        description.BufferCount = 2;
        description.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        description.OutputWindow = window;
        description.SampleDesc.Count = 1;
        description.Windowed = TRUE;
        description.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
        if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &description, &swapChain, &device, nullptr, &context)))
            return false;
        ID3DBlob* vertexCode = nullptr;
        ID3DBlob* pixelCode = nullptr;
        ID3DBlob* errors = nullptr;
        if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "ranga", nullptr, nullptr, "vs", "vs_4_0", 0, 0, &vertexCode, &errors)) ||
            FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "ranga", nullptr, nullptr, "ps", "ps_4_0", 0, 0, &pixelCode, &errors))) {
            Log("[retro] shader: %s\n", errors != nullptr ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
            return false;
        }
        device->CreateVertexShader(vertexCode->GetBufferPointer(), vertexCode->GetBufferSize(), nullptr, &vertexShader);
        device->CreatePixelShader(pixelCode->GetBufferPointer(), pixelCode->GetBufferSize(), nullptr, &pixelShader);
        vertexCode->Release();
        pixelCode->Release();
        D3D11_SAMPLER_DESC sampler{};
        sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.MaxLOD = D3D11_FLOAT32_MAX;
        device->CreateSamplerState(&sampler, &samplerState);
        D3D11_BUFFER_DESC buffer{};
        buffer.ByteWidth = 32;
        buffer.Usage = D3D11_USAGE_DEFAULT;
        buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        device->CreateBuffer(&buffer, nullptr, &constants);
        return true;
    }

    void Resize() {
        if (target != nullptr) { target->Release(); target = nullptr; }
        swapChain->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, 0);
        ID3D11Texture2D* back = nullptr;
        swapChain->GetBuffer(0, IID_PPV_ARGS(&back));
        if (back != nullptr) {
            device->CreateRenderTargetView(back, nullptr, &target);
            back->Release();
        }
    }

    void Upload(const std::vector<uint32_t>& pixels, unsigned width, unsigned height) {
        if (width > textureWidth || height > textureHeight) {
            if (view != nullptr) { view->Release(); view = nullptr; }
            if (texture != nullptr) { texture->Release(); texture = nullptr; }
            textureWidth = std::max(width, textureWidth);
            textureHeight = std::max(height, textureHeight);
            D3D11_TEXTURE2D_DESC description{};
            description.Width = textureWidth;
            description.Height = textureHeight;
            description.MipLevels = description.ArraySize = 1;
            description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            description.SampleDesc.Count = 1;
            description.Usage = D3D11_USAGE_DEFAULT;
            description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            device->CreateTexture2D(&description, nullptr, &texture);
            device->CreateShaderResourceView(texture, nullptr, &view);
        }
        const D3D11_BOX box{0, 0, 0, width, height, 1};
        context->UpdateSubresource(texture, 0, &box, pixels.data(), width * 4, 0);
        frameWidth = width;
        frameHeight = height;
    }

    void Draw(float aspect, bool vsync) {
        if (target == nullptr) Resize();
        RECT client{};
        GetClientRect(g_window, &client);
        const float windowWidth = static_cast<float>(client.right), windowHeight = static_cast<float>(client.bottom);
        const float black[4] = {0, 0, 0, 1};
        context->ClearRenderTargetView(target, black);
        if (view != nullptr && frameWidth != 0 && windowWidth > 0 && windowHeight > 0) {
            if (aspect <= 0) aspect = static_cast<float>(frameWidth) / static_cast<float>(frameHeight);
            float width = windowWidth, height = windowWidth / aspect;
            if (height > windowHeight) {
                height = windowHeight;
                width = windowHeight * aspect;
            }
            if (g_screenScale == 1) {
                // Whole multiples of the game's lines, so every pixel is the same size (pixel perfect).
                float times = std::floor(height / static_cast<float>(frameHeight));
                while (times > 1 && times * frameHeight * aspect > windowWidth) times -= 1;
                if (times >= 1) {
                    height = times * static_cast<float>(frameHeight);
                    width = height * aspect;
                }
            } else if (g_screenScale == 2) {
                width = windowWidth;
                height = windowHeight;
            }
            const D3D11_VIEWPORT viewport{(windowWidth - width) / 2, (windowHeight - height) / 2, width, height, 0, 1};
            NoteShownFrame(viewport.TopLeftX, viewport.TopLeftY, width, height);
            const float values[8] = {static_cast<float>(textureWidth), static_cast<float>(textureHeight), static_cast<float>(frameWidth), static_cast<float>(frameHeight),
                                     width / static_cast<float>(frameWidth), height / static_cast<float>(frameHeight), static_cast<float>(g_screenFilter), 0};
            context->UpdateSubresource(constants, 0, nullptr, values, 0, 0);
            context->OMSetRenderTargets(1, &target, nullptr);
            context->RSSetViewports(1, &viewport);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context->VSSetShader(vertexShader, nullptr, 0);
            context->PSSetShader(pixelShader, nullptr, 0);
            context->PSSetConstantBuffers(0, 1, &constants);
            context->PSSetShaderResources(0, 1, &view);
            context->PSSetSamplers(0, 1, &samplerState);
            context->Draw(3, 0);
        }
        swapChain->Present(vsync ? 1 : 0, 0);
    }

private:
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IDXGISwapChain* swapChain = nullptr;
    ID3D11RenderTargetView* target = nullptr;
    ID3D11VertexShader* vertexShader = nullptr;
    ID3D11PixelShader* pixelShader = nullptr;
    ID3D11SamplerState* samplerState = nullptr;
    ID3D11Buffer* constants = nullptr;
    ID3D11Texture2D* texture = nullptr;
    ID3D11ShaderResourceView* view = nullptr;
    unsigned textureWidth = 0, textureHeight = 0, frameWidth = 0, frameHeight = 0;
};


// Stage 2: a core that draws with the GPU (SET_HW_RENDER) gets an OpenGL context on the game window and draws into a
// framebuffer object of Ranga's; each frame is then blitted to the window with the core's aspect ratio. Only the OpenGL
// entry points this needs are loaded, through wglGetProcAddress.
namespace gl {
using GLenum = unsigned;
using GLuint = unsigned;
using GLint = int;
using GLsizei = int;
using GLbitfield = unsigned;
constexpr GLenum kFramebuffer = 0x8D40, kReadFramebuffer = 0x8CA8, kDrawFramebuffer = 0x8CA9, kColorAttachment0 = 0x8CE0;
constexpr GLenum kRenderbuffer = 0x8D41, kDepth24Stencil8 = 0x88F0, kDepthStencilAttachment = 0x821A, kComplete = 0x8CD5;
constexpr GLenum kTexture2D = 0x0DE1, kRgba8 = 0x8058, kRgba = 0x1908, kUnsignedByte = 0x1401, kLinear = 0x2601;
constexpr GLenum kTextureMinFilter = 0x2801, kTextureMagFilter = 0x2800, kScissorTest = 0x0C11;
constexpr GLbitfield kColorBufferBit = 0x4000;
constexpr int kContextMajor = 0x2091, kContextMinor = 0x2092, kContextProfile = 0x9126, kCoreProfile = 1, kCompatibilityProfile = 2;

void(WINAPI* GenFramebuffers)(GLsizei, GLuint*);
void(WINAPI* BindFramebuffer)(GLenum, GLuint);
void(WINAPI* FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
void(WINAPI* GenRenderbuffers)(GLsizei, GLuint*);
void(WINAPI* BindRenderbuffer)(GLenum, GLuint);
void(WINAPI* RenderbufferStorage)(GLenum, GLenum, GLsizei, GLsizei);
void(WINAPI* FramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint);
GLenum(WINAPI* CheckFramebufferStatus)(GLenum);
void(WINAPI* BlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
BOOL(WINAPI* SwapInterval)(int);
}

// OpenGL 1.1 and wgl, from opengl32.dll loaded only when a core asks for OpenGL (LoadOpenGl). Imported, the DLL was in
// every game's process, and its per-thread cleanup crashed (0xC0000374, heap corruption) as the Switch core's threads
// ended when a game closed: 2 closes in 5 on 29/11/2026. The Vulkan cores (Switch, PS3, Wii U) never need it.
void(WINAPI* glViewport)(int, int, int, int) = nullptr;
void(WINAPI* glClearColor)(float, float, float, float) = nullptr;
void(WINAPI* glClear)(unsigned) = nullptr;
void(WINAPI* glDisable)(unsigned) = nullptr;
void(WINAPI* glColorMask)(unsigned char, unsigned char, unsigned char, unsigned char) = nullptr;
void(WINAPI* glGenTextures)(int, unsigned*) = nullptr;
void(WINAPI* glBindTexture)(unsigned, unsigned) = nullptr;
void(WINAPI* glTexImage2D)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*) = nullptr;
void(WINAPI* glTexParameteri)(unsigned, unsigned, int) = nullptr;
void(WINAPI* glReadPixels)(int, int, int, int, unsigned, unsigned, void*) = nullptr;
HGLRC(WINAPI* pwglCreateContext)(HDC) = nullptr;
BOOL(WINAPI* pwglMakeCurrent)(HDC, HGLRC) = nullptr;
BOOL(WINAPI* pwglDeleteContext)(HGLRC) = nullptr;
PROC(WINAPI* pwglGetProcAddress)(LPCSTR) = nullptr;

retro_hw_render_callback g_hw{};
bool g_hwActive = false;
unsigned g_hwFramebuffer = 0;
HMODULE g_openGl = nullptr;

// opengl32.dll and its entry points, the first time a core asks for OpenGL.
bool LoadOpenGl() {
    if (g_openGl != nullptr) return pwglCreateContext != nullptr;
    g_openGl = LoadLibraryW(L"opengl32.dll");
    if (g_openGl == nullptr) return false;
    const auto load = [](auto& function, const char* name) {
        function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(reinterpret_cast<void*>(GetProcAddress(g_openGl, name)));
        return function != nullptr;
    };
    return load(glViewport, "glViewport") & load(glClearColor, "glClearColor") & load(glClear, "glClear") & load(glDisable, "glDisable") &
           load(glColorMask, "glColorMask") & load(glGenTextures, "glGenTextures") & load(glBindTexture, "glBindTexture") &
           load(glTexImage2D, "glTexImage2D") & load(glTexParameteri, "glTexParameteri") & load(glReadPixels, "glReadPixels") &
           load(pwglCreateContext, "wglCreateContext") & load(pwglMakeCurrent, "wglMakeCurrent") & load(pwglDeleteContext, "wglDeleteContext") &
           load(pwglGetProcAddress, "wglGetProcAddress");
}

uintptr_t RETRO_CALLCONV HwCurrentFramebuffer() { return g_hwFramebuffer; }

retro_proc_address_t RETRO_CALLCONV HwProcAddress(const char* name) {
    void* function = reinterpret_cast<void*>(pwglGetProcAddress(name));
    // wglGetProcAddress answers 0, 1, 2, 3 or -1 for what opengl32.dll exports itself (OpenGL 1.1).
    const auto value = reinterpret_cast<intptr_t>(function);
    if (value >= -1 && value <= 3) function = reinterpret_cast<void*>(GetProcAddress(g_openGl, name));
    return reinterpret_cast<retro_proc_address_t>(function);
}

template <typename T> bool LoadGl(T& function, const char* name) {
    function = reinterpret_cast<T>(reinterpret_cast<void*>(HwProcAddress(name)));
    if (function == nullptr) Log("[retro] OpenGL sem %s\n", name);
    return function != nullptr;
}

class GlVideo {
public:
    bool Create(HWND window, unsigned width, unsigned height) {
        dc = GetDC(window);
        PIXELFORMATDESCRIPTOR format{sizeof(format), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32};
        format.cDepthBits = 24;
        format.cStencilBits = 8;
        if (!SetPixelFormat(dc, ChoosePixelFormat(dc, &format), &format)) return false;
        if (!LoadOpenGl()) return false;
        HGLRC legacy = pwglCreateContext(dc);
        if (legacy == nullptr || !pwglMakeCurrent(dc, legacy)) return false;
        context = legacy;
        // A core profile context of the version the core asked for; a core asking for plain OpenGL keeps the
        // compatibility context the driver gives, which on NVIDIA is the newest version.
        using CreateAttribs = HGLRC(WINAPI*)(HDC, HGLRC, const int*);
        const auto createAttribs = reinterpret_cast<CreateAttribs>(reinterpret_cast<void*>(pwglGetProcAddress("wglCreateContextAttribsARB")));
        if (g_hw.context_type == RETRO_HW_CONTEXT_OPENGL_CORE && createAttribs != nullptr) {
            const int major = std::max<int>(3, static_cast<int>(g_hw.version_major));
            const int minor = g_hw.version_major >= 3 ? static_cast<int>(g_hw.version_minor) : 3;
            const int attributes[] = {gl::kContextMajor, major, gl::kContextMinor, minor, gl::kContextProfile, gl::kCoreProfile, 0};
            HGLRC core = createAttribs(dc, nullptr, attributes);
            if (core == nullptr) {
                Log("[retro] OpenGL %d.%d core não disponível\n", major, minor);
                return false;
            }
            pwglMakeCurrent(dc, core);
            pwglDeleteContext(legacy);
            context = core;
        }
        if (!(LoadGl(gl::GenFramebuffers, "glGenFramebuffers") & LoadGl(gl::BindFramebuffer, "glBindFramebuffer") &
              LoadGl(gl::FramebufferTexture2D, "glFramebufferTexture2D") & LoadGl(gl::GenRenderbuffers, "glGenRenderbuffers") &
              LoadGl(gl::BindRenderbuffer, "glBindRenderbuffer") & LoadGl(gl::RenderbufferStorage, "glRenderbufferStorage") &
              LoadGl(gl::FramebufferRenderbuffer, "glFramebufferRenderbuffer") & LoadGl(gl::CheckFramebufferStatus, "glCheckFramebufferStatus") &
              LoadGl(gl::BlitFramebuffer, "glBlitFramebuffer")))
            return false;
        LoadGl(gl::SwapInterval, "wglSwapIntervalEXT");
        if (gl::SwapInterval != nullptr) gl::SwapInterval(1);
        gl::GenFramebuffers(1, &g_hwFramebuffer);
        return Size(width, height);
    }

    // The core draws up to its largest frame; the framebuffer grows when a new geometry asks for more.
    bool Size(unsigned width, unsigned height) {
        if (width <= this->width && height <= this->height) return true;
        this->width = std::max(width, this->width);
        this->height = std::max(height, this->height);
        if (texture == 0) glGenTextures(1, &texture);
        glBindTexture(gl::kTexture2D, texture);
        glTexImage2D(gl::kTexture2D, 0, static_cast<int>(gl::kRgba8), static_cast<int>(this->width), static_cast<int>(this->height), 0, gl::kRgba, gl::kUnsignedByte, nullptr);
        glTexParameteri(gl::kTexture2D, gl::kTextureMinFilter, static_cast<int>(gl::kLinear));
        glTexParameteri(gl::kTexture2D, gl::kTextureMagFilter, static_cast<int>(gl::kLinear));
        glBindTexture(gl::kTexture2D, 0);
        gl::BindFramebuffer(gl::kFramebuffer, g_hwFramebuffer);
        gl::FramebufferTexture2D(gl::kFramebuffer, gl::kColorAttachment0, gl::kTexture2D, texture, 0);
        if (g_hw.depth || g_hw.stencil) {
            if (depth == 0) gl::GenRenderbuffers(1, &depth);
            gl::BindRenderbuffer(gl::kRenderbuffer, depth);
            gl::RenderbufferStorage(gl::kRenderbuffer, gl::kDepth24Stencil8, static_cast<int>(this->width), static_cast<int>(this->height));
            gl::FramebufferRenderbuffer(gl::kFramebuffer, gl::kDepthStencilAttachment, gl::kRenderbuffer, depth);
        }
        const bool complete = gl::CheckFramebufferStatus(gl::kFramebuffer) == gl::kComplete;
        gl::BindFramebuffer(gl::kFramebuffer, 0);
        Log("[retro] OpenGL: quadro de %ux%u %s\n", this->width, this->height, complete ? "pronto" : "INCOMPLETO");
        return complete;
    }

    void Present(unsigned frameWidth, unsigned frameHeight, float aspect) {
        RECT client{};
        GetClientRect(g_window, &client);
        gl::BindFramebuffer(gl::kDrawFramebuffer, 0);
        glDisable(gl::kScissorTest);
        glColorMask(1, 1, 1, 1);
        glViewport(0, 0, client.right, client.bottom);
        glClearColor(0, 0, 0, 1);
        glClear(gl::kColorBufferBit);
        if (frameWidth != 0 && frameHeight != 0 && client.right > 0 && client.bottom > 0) {
            if (aspect <= 0) aspect = static_cast<float>(frameWidth) / static_cast<float>(frameHeight);
            float w = static_cast<float>(client.right), h = w / aspect;
            if (h > static_cast<float>(client.bottom)) {
                h = static_cast<float>(client.bottom);
                w = h * aspect;
            }
            const int x0 = static_cast<int>((static_cast<float>(client.right) - w) / 2), y0 = static_cast<int>((static_cast<float>(client.bottom) - h) / 2);
            gl::BindFramebuffer(gl::kReadFramebuffer, g_hwFramebuffer);
            // OpenGL's origin is the bottom left; a core that draws top-down is flipped on the way.
            const int top = g_hw.bottom_left_origin ? static_cast<int>(frameHeight) : 0, bottom = g_hw.bottom_left_origin ? 0 : static_cast<int>(frameHeight);
            gl::BlitFramebuffer(0, bottom, static_cast<int>(frameWidth), top, x0, y0, x0 + static_cast<int>(w), y0 + static_cast<int>(h), gl::kColorBufferBit, gl::kLinear);
            gl::BindFramebuffer(gl::kReadFramebuffer, 0);
        }
        // RANGA_RETRO_PROBE=1 logs a few pixels of the core's frame and of the window every two seconds.
        static const bool probe = std::getenv("RANGA_RETRO_PROBE") != nullptr;
        static ULONGLONG probeAt = 0;
        if (probe && GetTickCount64() - probeAt > 2000 && frameWidth != 0) {
            probeAt = GetTickCount64();
            unsigned char core[4] = {}, shown[4] = {};
            unsigned bright = 0;
            gl::BindFramebuffer(gl::kReadFramebuffer, g_hwFramebuffer);
            for (unsigned i = 1; i < 8; ++i) {
                unsigned char pixel[4] = {};
                glReadPixels(static_cast<int>(frameWidth * i / 8), static_cast<int>(frameHeight * i / 8), 1, 1, gl::kRgba, gl::kUnsignedByte, pixel);
                bright = std::max<unsigned>(bright, pixel[0] + pixel[1] + pixel[2]);
                if (i == 4) std::memcpy(core, pixel, 4);
            }
            gl::BindFramebuffer(gl::kReadFramebuffer, 0);
            glReadPixels(client.right / 2, client.bottom / 2, 1, 1, gl::kRgba, gl::kUnsignedByte, shown);
            Log("[retro] sonda: quadro %ux%u, centro do core %u,%u,%u, mais claro %u, centro da janela %u,%u,%u\n", frameWidth, frameHeight,
                core[0], core[1], core[2], bright, shown[0], shown[1], shown[2]);
            // RANGA_RETRO_SHOT=<file.bmp>: the whole window too, as the Vulkan path does.
            if (const char* shot = std::getenv("RANGA_RETRO_SHOT"); shot != nullptr && client.right > 0 && client.bottom > 0) {
                const uint32_t w = static_cast<uint32_t>(client.right), h = static_cast<uint32_t>(client.bottom), bytes = w * h * 4;
                std::vector<unsigned char> pixels(bytes);
                glReadPixels(0, 0, static_cast<int>(w), static_cast<int>(h), gl::kRgba, gl::kUnsignedByte, pixels.data());
                for (size_t i = 0; i < pixels.size(); i += 4) std::swap(pixels[i], pixels[i + 2]);
                // OpenGL's rows go bottom up, which is a BMP's own order with a positive height.
                BITMAPFILEHEADER file{0x4D42, static_cast<DWORD>(sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) + bytes), 0, 0,
                                      sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER)};
                BITMAPINFOHEADER info{sizeof(BITMAPINFOHEADER), static_cast<LONG>(w), static_cast<LONG>(h), 1, 32, BI_RGB, bytes};
                const std::string temp = std::string(shot) + ".tmp";
                if (FILE* out = std::fopen(temp.c_str(), "wb")) {
                    std::fwrite(&file, sizeof(file), 1, out);
                    std::fwrite(&info, sizeof(info), 1, out);
                    std::fwrite(pixels.data(), 1, bytes, out);
                    std::fclose(out);
                    MoveFileExA(temp.c_str(), shot, MOVEFILE_REPLACE_EXISTING);
                }
            }
        }
        SwapBuffers(dc);
    }

    ~GlVideo() {
        if (context != nullptr) {
            pwglMakeCurrent(nullptr, nullptr);
            pwglDeleteContext(context);
        }
    }

private:
    HDC dc = nullptr;
    HGLRC context = nullptr;
    unsigned texture = 0, depth = 0, width = 0, height = 0;
};

// ------------------------------------------------------------------------------------------------------------ window

bool g_running = true, g_resized = false, g_fullscreen = false;
WINDOWPLACEMENT g_placement{sizeof(g_placement)};

void ToggleFullscreen() {
    const LONG_PTR style = GetWindowLongPtrW(g_window, GWL_STYLE);
    if (!g_fullscreen) {
        MONITORINFO monitor{sizeof(monitor)};
        GetWindowPlacement(g_window, &g_placement);
        GetMonitorInfoW(MonitorFromWindow(g_window, MONITOR_DEFAULTTOPRIMARY), &monitor);
        SetWindowLongPtrW(g_window, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
        const RECT& r = monitor.rcMonitor;
        SetWindowPos(g_window, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    } else {
        SetWindowLongPtrW(g_window, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(g_window, &g_placement);
        SetWindowPos(g_window, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    g_fullscreen = !g_fullscreen;
}

// A turn of the game run from the menu (OnlineTurn): the cursor is the menu's, full screen too.
bool g_turnFromMenu = false;

// The cursor shows in a window, and hides in full screen; with a core that reads the mouse (the 3DS's and the DS's
// touch screen), it comes back in full screen while it moves or presses, and hides again after 3 s still. Called each
// frame from the main loop, the window's thread (ShowCursor counts per thread).
void SyncCursor() {
    static bool shown = true;
    static POINT last{};
    static ULONGLONG movedAt = 0;
    POINT now{};
    GetCursorPos(&now);
    if (now.x != last.x || now.y != last.y || (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
        last = now;
        movedAt = GetTickCount64();
    }
    const bool want = !g_fullscreen || g_turnFromMenu || (g_wantsPointer && GetTickCount64() - movedAt < 3000);
    if (want != shown) {
        ShowCursor(want ? TRUE : FALSE);
        shown = want;
    }
}

int g_hotkey = 0;

// One turn of the main loop (RetroMain), for the places that keep the program busy in a loop of their own: the menu,
// and Windows' while the window is dragged or resized. Played alone, the game waits for them; with friends it goes on,
// since their games wait for this one's controls.
std::function<void()> g_turn;
bool g_turning = false;
bool OnlineNow();

// False when the game may wait (or is itself what is running, as when a core asks for text in the middle of a frame).
bool OnlineTurn() {
    if (!g_turn || g_turning || !g_running || !OnlineNow()) return false;
    g_turnFromMenu = true;
    g_turn();
    g_turnFromMenu = false;
    return true;
}

// Windows runs its own loop from the click on the title bar or an edge until the button is let go: a timer brings the
// turns in it. The main loop, once back, drops it.
constexpr UINT_PTR kTurnTimer = 1;
bool g_turnTimer = false;
void StartTurnTimer(HWND window) {
    if (!g_turnTimer && OnlineNow()) g_turnTimer = SetTimer(window, kTurnTimer, USER_TIMER_MINIMUM, nullptr) != 0;
}
void StopTurnTimer() {
    if (g_turnTimer) KillTimer(g_window, kTurnTimer);
    g_turnTimer = false;
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_SIZE:
            g_resized = true;
            return 0;
        case WM_NCLBUTTONDOWN:
        case WM_ENTERSIZEMOVE:
        case WM_ENTERMENULOOP:
            StartTurnTimer(window);
            break;
        case WM_TIMER:
            if (wParam != kTurnTimer) break;
            if (g_turnTimer) OnlineTurn();
            return 0;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            if ((lParam & (1 << 30)) != 0) break;
            if (wParam == VK_F11 || (wParam == VK_RETURN && (GetKeyState(VK_MENU) & 0x8000))) { ToggleFullscreen(); return 0; }
            if (wParam == VK_F5 || wParam == VK_F7 || wParam == VK_F12 || wParam == VK_ESCAPE) { g_hotkey = static_cast<int>(wParam); return 0; }
            if (message == WM_SYSKEYDOWN) break;
            return 0;
        case WM_RBUTTONUP:
            if (!g_coreRightButton) g_hotkey = VK_ESCAPE;
            return 0;
        case WM_SYSCOMMAND:
            if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
            break;
        case WM_CLOSE:
            g_running = false;
            return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

HWND CreateGameWindow(const std::wstring& title) {
    WNDCLASSEXW windowClass{sizeof(windowClass)};
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    if (windowClass.hIcon == nullptr) windowClass.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    windowClass.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    windowClass.lpszClassName = L"RangaEmuRetro";
    RegisterClassExW(&windowClass);
    MONITORINFO monitor{sizeof(monitor)};
    GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &monitor);
    const RECT work = monitor.rcWork;
    RECT frame{0, 0, std::min<LONG>(1280, work.right - work.left), std::min<LONG>(960, work.bottom - work.top - 60)};
    AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, FALSE);
    const LONG width = frame.right - frame.left, height = frame.bottom - frame.top;
    HWND window = CreateWindowExW(0, windowClass.lpszClassName, (L"Ranga Emu - " + title).c_str(), WS_OVERLAPPEDWINDOW,
                                  work.left + (work.right - work.left - width) / 2, work.top + (work.bottom - work.top - height) / 2, width, height,
                                  nullptr, nullptr, windowClass.hInstance, nullptr);
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(window, 20, &dark, sizeof(dark));
    return window;
}

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

// Whether the game was opened for an online of the core's own (the Switch's, 3DS's, PSP's, Xbox's and PS3's rooms, the
// PS2's network adaptor): the same choices as the launcher's OnlineChosen. Other people's games wait for this one or go
// on without it, so it does not pause by itself.
bool CoreOnline() {
    static const bool online = [] {
        const auto is = [](const char* key, const char* value) {
            if (const auto found = g.overrides.find(key); found != g.overrides.end()) return found->second == value;
            const auto found = g.options.find(key);
            return found != g.options.end() && found->second == value;
        };
        const auto room = g.overrides.find("eden_sala");
        // The PS2's from the options in use: at a Ranga table the adaptor was turned off there.
        const auto ps2 = g.options.find("pcsx2_dev9_eth");
        return (room != g.overrides.end() && !room->second.empty() && room->second != "desligada") || is("citra_sala", "entrar") ||
               is("rpcs3_online", "ligado") || is("xemu_network_backend", "udp") || is("ppsspp_enable_wlan", "enabled") ||
               (ps2 != g.options.end() && ps2->second == "enabled");
    }();
    return online;
}

// Waits until 1/rate after the last call's deadline: a high-resolution timer for most of it (Sleep can oversleep by
// 15 ms, which chopped the sound), a short spin for the last millisecond. Far behind (a load, a stall), it starts over
// from now instead of rushing to catch up.
void PaceTo(double rate) {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point due = Clock::now();
    static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    due += std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / rate));
    const Clock::time_point now = Clock::now();
    if (due < now - std::chrono::milliseconds(20)) {
        due = now;
        return;
    }
    const auto left = due - now;
    if (timer != nullptr && left > std::chrono::milliseconds(2)) {
        LARGE_INTEGER when;
        when.QuadPart = -static_cast<LONGLONG>(std::chrono::duration_cast<std::chrono::nanoseconds>(left - std::chrono::milliseconds(1)).count() / 100);
        if (SetWaitableTimer(timer, &when, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, INFINITE);
    }
    while (Clock::now() < due) YieldProcessor();
}

double DisplayRefresh() {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1) return mode.dmDisplayFrequency == 59 ? 59.94 : mode.dmDisplayFrequency;
    return 60.0;
}

// ---------------------------------------------------------------------------------------------------------- saves

struct Saves {
    std::wstring sram, state;
    std::vector<unsigned char> written;
    // Position 1 keeps the old name (<game>.state); positions 2 to 5 add their number.
    int slot = 0;
    std::wstring StatePath() const { return slot == 0 ? state : state + std::to_wstring(slot + 1); }

    void LoadSram() {
        const size_t size = g.core.memorySize(RETRO_MEMORY_SAVE_RAM);
        void* memory = g.core.memoryData(RETRO_MEMORY_SAVE_RAM);
        if (size == 0 || memory == nullptr) return;
        const auto data = ReadFile(sram);
        if (!data.empty()) {
            std::memcpy(memory, data.data(), std::min(size, data.size()));
            Log("[retro] save carregado: %zu bytes\n", data.size());
        }
        written.assign(static_cast<unsigned char*>(memory), static_cast<unsigned char*>(memory) + size);
    }

    // Writes the game's own save memory when it changed since the last write.
    // At a shared table only the host's save is its own; player 2 at a Game Boy link table writes the second Game Boy's.
    // In linked play every player's console, and save, is their own.
    // A player who sat at someone else's table plays the host's game, save included, to the end of this run: after the
    // host leaves the game goes on alone, and until 03/12/2026 the host's save was then written over the player's own.
    bool guest = false;
    void FlushSram() {
        unsigned id = RETRO_MEMORY_SAVE_RAM;
        if (Netplay::Lockstep() && Netplay::Slot() < 0) return;
        if (Netplay::Lockstep() && Netplay::Slot() > 0) guest = true;
        if (guest) {
            if (!g_gbLink || !g_gbLinkSaveIn || !LinkSeat(Netplay::Slot())) return;
            id = LinkSaveId(Netplay::Slot());
        }
        const size_t size = g.core.memorySize(id);
        const auto* memory = static_cast<const unsigned char*>(g.core.memoryData(id));
        if (size == 0 || memory == nullptr) return;
        if (written.size() == size && std::memcmp(written.data(), memory, size) == 0) return;
        if (WriteFile(sram, memory, size)) written.assign(memory, memory + size);
    }

    void SaveState() {
        const size_t size = g.core.serializeSize();
        std::vector<unsigned char> data(size);
        bool taken = size != 0 && g.core.serialize(data.data(), size);
        for (int i = 0; i < 300 && taken && !Netplay::Active() && !StateLoads(data.data(), size); ++i) {
            g.core.run();
            taken = g.core.serialize(data.data(), size);
        }
        const bool saved = taken && WriteFile(StatePath(), data.data(), size);
        ShowMessage(saved ? L"Estado salvo na posição " + std::to_wstring(slot + 1) : L"Este core não salva estado", 0);
    }

    void LoadState() {
        const auto data = ReadFile(StatePath());
        const bool loaded = !data.empty() && g.core.unserialize(data.data(), data.size());
        if (loaded) Achievements::Reset();
        ShowMessage(loaded ? L"Estado carregado da posição " + std::to_wstring(slot + 1) : L"Nenhum estado na posição " + std::to_wstring(slot + 1), 0);
    }
};

// ------------------------------------------------------------------------------------------------------------ menu

// The in-game menu: Esc, a right click or the gamepad's PS/Guide button opens it, and the game waits while it is open.
// It is a Windows popup menu; a timer turns the gamepad's D-pad, A/Cross and B/Circle into the arrow, Enter and Esc
// keys it understands.
enum MenuCommand { kContinue = 1, kSave, kLoad, kReset, kFullscreen, kQuit, kSlot = 10, kOption = 1000 };

// Remembers a core option the user picked in the game's options file, so the game starts with it next time.
void PersistOption(const std::string& key, const std::string& value) {
    if (g.optionsPath.empty()) return;
    const auto data = ReadFile(g.optionsPath);
    std::string text(data.begin(), data.end()), out;
    bool replaced = false;
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(start, end - start);
        start = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t equals = line.find('=');
        std::string name = equals == std::string::npos ? "" : line.substr(0, equals);
        while (!name.empty() && name.back() == ' ') name.pop_back();
        if (name == key) {
            line = key + " = \"" + value + "\"";
            replaced = true;
        }
        out += line + "\r\n";
    }
    if (!replaced) out += key + " = \"" + value + "\"\r\n";
    WriteFile(g.optionsPath, out.data(), out.size());
}

// The menu over the game (Esc, or the gamepad's PS/Guide button), drawn by Ranga in its own colors instead of a
// Windows menu: up and down choose, left and right change a value (the save slot, full screen, a core option), A or
// Enter picks, B or Esc goes back and closes. The game waits while it is open; the page behind it is dimmed.
namespace menu {

// The client's own palette (Client.cpp): flat and nearly black, the accent only on what is chosen.
const COLORREF kPanel = RGB(0x10, 0x11, 0x14), kRow = RGB(0x20, 0x21, 0x26), kText = RGB(0xe8, 0xe8, 0xea),
               kDim = RGB(0x8b, 0x8d, 0x93), kAccent = RGB(0xe5, 0x48, 0x4d), kLine = RGB(0x20, 0x21, 0x26);
constexpr int kShown = 10;

struct Row {
    std::wstring label, value;
    // Left and right change it; the value is drawn between ‹ › while the row has the focus.
    bool changes = false;
    // A line to read (a chat message, a note), drawn dimmer; picking it does nothing.
    bool note = false;
};

// The quick answers of the chat page, for the gamepad (the PC's keyboard can also write one).
// The invite to this game Ranga left for the menu (RANGA_CONVITE, "[[convite|...]]"); empty when started otherwise.
const std::string& GameInvite() {
    static const std::string invite = [] {
        const wchar_t* value = _wgetenv(L"RANGA_CONVITE");
        return value != nullptr ? Utf8(value) : std::string();
    }();
    return invite;
}

const wchar_t* const kReplies[] = {L"gg", L"kkkkk", L"bora!", L"pera aí", L"já volto", L"partiu outra?"};

struct MenuState {
    HWND window = nullptr, dim = nullptr;
    // 0 the menu, 1 the core options, 2 the friends, 3 the chat with one, 4 the game's achievements.
    int page = 0, focus = 0, top = 0;
    // Page 2: the friend of each row. Page 3: who, and the row where the answers start.
    std::vector<std::string> friendRows;
    std::string chatWith;
    std::wstring chatName;
    int answersAt = 0;
    // Where the cursor was at the last real mouse move (see WM_MOUSEMOVE).
    POINT cursor{};
    int slot = 0;
    bool fullscreen = false, optionChanged = false;
    // The command picked; 0 while the menu is open.
    int result = 0;
    // The core options with a choice, as indices into g.optionOrder.
    std::vector<size_t> options;
    float scale = 1;
};
MenuState s;

std::vector<Row> Rows() {
    std::vector<Row> rows;
    if (s.page == 0) {
        const std::wstring slot = L"posição " + std::to_wstring(s.slot + 1);
        std::wstring friends = L"entre na conta", trophies = L"sem conta";
        if (Social::Active()) {
            int online = 0, unread = 0;
            for (const auto& f : Social::Friends()) {
                online += f.Online() ? 1 : 0;
                unread += Social::Unread(f.id);
            }
            friends = unread > 0 ? std::to_wstring(unread) + (unread == 1 ? L" mensagem nova" : L" mensagens novas") : std::to_wstring(online) + L" online";
        }
        if (Achievements::Active()) {
            std::wstring game;
            const auto items = Achievements::List(game);
            const auto got = std::count_if(items.begin(), items.end(), [](const Achievements::Item& i) { return i.unlocked; });
            trophies = items.empty() ? L"nenhuma" : std::to_wstring(got) + L" de " + std::to_wstring(items.size());
        }
        rows = {{L"Continuar", L""},
                {L"Salvar estado", slot},
                {L"Carregar estado", slot},
                {L"Posição do estado", std::to_wstring(s.slot + 1) + L" de 5", true},
                {L"Opções do core", s.options.empty() ? L"nenhuma" : std::to_wstring(s.options.size()) + L"  ›"},
                {L"Tela cheia", s.fullscreen ? L"sim" : L"não", true},
                {L"Amigos e chat", friends + L"  ›"},
                {L"Conquistas", trophies + L"  ›"},
                {L"Reiniciar o jogo", L""},
                {L"Sair do jogo", L""}};
        return rows;
    }
    if (s.page == 2) {
        s.friendRows.clear();
        if (!Social::Active()) return {{L"Entre na sua conta no Ranga (Perfil) para ver os amigos aqui.", L"", false, true}};
        if (!Social::Ready()) return {{L"Buscando os amigos...", L"", false, true}};
        for (const auto& f : Social::Friends()) {
            const int unread = Social::Unread(f.id);
            std::wstring state;
            if (!f.Online()) {
                const long long ago = std::max<long long>(0, static_cast<long long>(std::time(nullptr)) - f.seen) / 60;
                state = f.seen == 0 ? L"offline" : ago < 60 ? L"visto há " + std::to_wstring(ago) + L" min" : ago < 1440 ? L"visto há " + std::to_wstring(ago / 60) + L" h" : L"offline";
            } else {
                state = f.playing.empty() ? L"online" : L"jogando " + Wide(f.playing);
            }
            std::wstring name = Wide(f.name.substr(0, f.name.rfind('#')));
            if (unread > 0) name += L"  (" + std::to_wstring(unread) + L" nova" + (unread == 1 ? L")" : L"s)");
            rows.push_back({name, state});
            s.friendRows.push_back(f.id);
        }
        if (rows.empty()) rows.push_back({L"Nenhum amigo ainda: adicione pelo Perfil do Ranga.", L"", false, true});
        return rows;
    }
    if (s.page == 3) {
        const std::string me = Social::Me();
        const auto messages = Social::Conversation(s.chatWith, 6);
        if (messages.empty()) rows.push_back({L"Nenhuma mensagem ainda.", L"", false, true});
        for (const auto& m : messages) rows.push_back({(m.from == me ? std::wstring(L"Você") : s.chatName) + L":  " + Social::Shown(m.text), L"", false, true});
        s.answersAt = static_cast<int>(rows.size());
        rows.push_back({L"Escrever mensagem...", L""});
        for (const wchar_t* reply : kReplies) rows.push_back({L"Mandar \"" + std::wstring(reply) + L"\"", L""});
        // The invite to this very game (and its room, when online), made by Ranga when it opened the game.
        if (!GameInvite().empty()) rows.push_back({L"Convidar para este jogo", L""});
        return rows;
    }
    if (s.page == 4) {
        if (!Achievements::Active()) return {{L"Conecte o RetroAchievements em Editar perfil, no Ranga, para ter conquistas.", L"", false, true}};
        std::wstring game;
        for (const auto& item : Achievements::List(game)) rows.push_back({item.title, (item.unlocked ? L"✓  " : L"") + std::to_wstring(item.points) + L" pts", false, !item.unlocked});
        if (rows.empty()) rows.push_back({L"Este jogo não tem conquistas (ou ainda está carregando).", L"", false, true});
        return rows;
    }
    for (const size_t index : s.options) {
        const std::string& key = g.optionOrder[index];
        const auto& info = g.optionInfo[key];
        const std::string& current = g.options[key];
        std::wstring value = Wide(current);
        for (const auto& [name, label] : info.values) {
            if (name == current) value = Wide(label.empty() ? name : label);
        }
        rows.push_back({Wide(info.description.empty() ? key : info.description), value, true});
    }
    return rows;
}

int Visible(size_t rows) { return static_cast<int>(std::min<size_t>(rows, kShown)); }

// The panel's size for the page, centered on the game's window, with round corners.
void Place() {
    const int rows = Visible(Rows().size());
    const int width = static_cast<int>((s.page >= 2 ? 720 : 560) * s.scale), height = static_cast<int>((74 + 46 * rows + 50) * s.scale);
    RECT game{};
    GetWindowRect(g_window, &game);
    const int x = (game.left + game.right - width) / 2, y = (game.top + game.bottom - height) / 2;
    SetWindowPos(s.window, HWND_TOPMOST, x, y, width, height, SWP_NOACTIVATE);
    const int round = static_cast<int>(16 * s.scale);
    SetWindowRgn(s.window, CreateRoundRectRgn(0, 0, width + 1, height + 1, round, round), TRUE);
    if (s.dim != nullptr) SetWindowPos(s.dim, s.window, game.left, game.top, game.right - game.left, game.bottom - game.top, SWP_NOACTIVATE);
    InvalidateRect(s.window, nullptr, FALSE);
}

void Move(int step) {
    const int count = static_cast<int>(Rows().size());
    if (count == 0) return;
    s.focus = (s.focus + step + count) % count;
    if (s.focus < s.top) s.top = s.focus;
    if (s.focus >= s.top + kShown) s.top = s.focus - kShown + 1;
    InvalidateRect(s.window, nullptr, FALSE);
}

void Change(int step) {
    if (s.page == 0) {
        if (s.focus == 3) s.slot = (s.slot + 5 + step) % 5;
        else if (s.focus == 5) s.fullscreen = !s.fullscreen;
    } else if (s.focus < static_cast<int>(s.options.size())) {
        const std::string& key = g.optionOrder[s.options[static_cast<size_t>(s.focus)]];
        const auto& values = g.optionInfo[key].values;
        size_t at = 0;
        for (size_t v = 0; v < values.size(); ++v) {
            if (values[v].first == g.options[key]) at = v;
        }
        at = step > 0 ? (at + 1) % values.size() : (at + values.size() - 1) % values.size();
        g.options[key] = values[at].first;
        g.optionsChanged = true;
        s.optionChanged = true;
        PersistOption(key, values[at].first);
    }
    InvalidateRect(s.window, nullptr, FALSE);
}

// Sends a line to the friend of the chat page: one of the quick answers, or one written on the keyboard box.
void Answer(int which) {
    std::string text;
    if (which < 0) {
        char typed[512] = {};
        ranga_text_request request{};
        const std::string title = "Mensagem para " + Utf8(s.chatName);
        request.title = title.c_str();
        request.guide = "Enter ou Start: mandar    Esc: cancelar";
        request.initial = "";
        request.max_length = 300;
        request.result = typed;
        request.result_size = sizeof(typed);
        if (!AskText(request) || !request.accepted) return;
        text = typed;
    } else if (which >= static_cast<int>(std::size(kReplies))) {
        text = GameInvite();
        if (text.empty()) return;
        ShowMessage(L"Convite mandado para " + s.chatName, 180);
    } else {
        text = Utf8(kReplies[which]);
    }
    if (text.find_first_not_of(' ') == std::string::npos) return;
    Log("[retro] chat: mensagem mandada (%d letras)\n", static_cast<int>(text.size()));
    Social::Send(s.chatWith, text);
    Social::MarkSeen(s.chatWith);
    // The new line pushes the answers down one: the focus stays on the answer just used.
    Rows();
    s.focus = s.answersAt + which + 1;
    s.top = std::max(0, s.focus - kShown + 1);
    Place();
}

void Pick() {
    if (s.page == 1) {
        Change(1);
        return;
    }
    if (s.page == 2) {
        if (s.focus < static_cast<int>(s.friendRows.size())) {
            s.chatWith = s.friendRows[static_cast<size_t>(s.focus)];
            for (const auto& f : Social::Friends()) {
                if (f.id == s.chatWith) s.chatName = Wide(f.name.substr(0, f.name.rfind('#')));
            }
            Social::MarkSeen(s.chatWith);
            s.page = 3;
            Rows();
            s.focus = s.answersAt;
            s.top = std::max(0, s.focus - 5);
            Place();
        }
        return;
    }
    if (s.page == 3) {
        if (s.focus >= s.answersAt) Answer(s.focus - s.answersAt - 1);
        return;
    }
    if (s.page == 4) return;
    switch (s.focus) {
        case 0: s.result = kContinue; break;
        case 1: s.result = kSave; break;
        case 2: s.result = kLoad; break;
        case 4:
            if (!s.options.empty()) {
                s.page = 1;
                s.focus = s.top = 0;
                Place();
            }
            break;
        case 6:
        case 7:
            s.page = s.focus == 6 ? 2 : 4;
            s.focus = s.top = 0;
            Place();
            break;
        case 8: s.result = kReset; break;
        case 9: s.result = kQuit; break;
        default: Change(1); break;
    }
}

void Back() {
    if (s.page == 3) {
        s.page = 2;
        Rows();
        const auto at = std::find(s.friendRows.begin(), s.friendRows.end(), s.chatWith);
        s.focus = at == s.friendRows.end() ? 0 : static_cast<int>(at - s.friendRows.begin());
        s.top = std::max(0, s.focus - kShown + 1);
        Place();
    } else if (s.page != 0) {
        s.focus = s.page == 1 ? 4 : s.page == 2 ? 6 : 7;
        s.page = 0;
        s.top = 0;
        Place();
    } else {
        s.result = kContinue;
    }
}

void Paint(HWND window) {
    PAINTSTRUCT paint;
    HDC target = BeginPaint(window, &paint);
    RECT client{};
    GetClientRect(window, &client);
    HDC dc = CreateCompatibleDC(target);
    HBITMAP bitmap = CreateCompatibleBitmap(target, client.right, client.bottom);
    HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
    const auto fill = [&](RECT rect, COLORREF color) {
        HBRUSH brush = CreateSolidBrush(color);
        FillRect(dc, &rect, brush);
        DeleteObject(brush);
    };
    const auto px = [](float value) { return static_cast<int>(value * s.scale); };
    fill(client, kPanel);
    SetBkMode(dc, TRANSPARENT);
    HFONT title = CreateFontW(-px(22), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HFONT text = CreateFontW(-px(17), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HFONT small = CreateFontW(-px(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HGDIOBJ oldFont = SelectObject(dc, title);
    SetTextColor(dc, kText);
    RECT head{px(28), px(22), client.right - px(28), px(56)};
    std::wstring heading = s.page == 0 ? L"Menu do jogo" : s.page == 1 ? L"Opções do core" : s.page == 2 ? L"Amigos" : s.page == 3 ? s.chatName : L"Conquistas";
    if (s.page == 4) {
        std::wstring game;
        Achievements::List(game);
        if (!game.empty()) heading += L"  ·  " + game;
    }
    DrawTextW(dc, heading.c_str(), -1, &head, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    SelectObject(dc, small);
    SetTextColor(dc, kDim);
    DrawTextW(dc, L"Ranga Emu", -1, &head, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    fill(RECT{px(28), px(64), client.right - px(28), px(65)}, kLine);

    const auto rows = Rows();
    const int shown = Visible(rows.size());
    SelectObject(dc, text);
    for (int i = 0; i < shown; ++i) {
        const int index = s.top + i;
        if (index >= static_cast<int>(rows.size())) break;
        const Row& row = rows[static_cast<size_t>(index)];
        const bool focused = index == s.focus;
        RECT line{px(16), px(74) + i * px(46), client.right - px(16), px(74) + (i + 1) * px(46) - px(4)};
        if (focused) {
            fill(line, kRow);
            fill(RECT{line.left, line.top + px(8), line.left + px(4), line.bottom - px(8)}, kAccent);
        }
        RECT label{line.left + px(18), line.top, line.right - px(16), line.bottom};
        if (!row.value.empty()) {
            // The value takes at most 60% of the row, and the name what is left; both end in "…" when cut.
            const std::wstring value = focused && row.changes ? L"‹  " + row.value + L"  ›" : row.value;
            RECT measure{0, 0, 0, 0};
            DrawTextW(dc, value.c_str(), -1, &measure, DT_CALCRECT | DT_SINGLELINE);
            const int width = std::min<int>(measure.right, (label.right - label.left) * 6 / 10);
            RECT place{label.right - width, label.top, label.right, label.bottom};
            SetTextColor(dc, focused ? kText : kDim);
            DrawTextW(dc, value.c_str(), -1, &place, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            label.right = place.left - px(16);
        }
        SetTextColor(dc, row.note ? kDim : focused ? kText : RGB(0xb4, 0xb6, 0xbc));
        DrawTextW(dc, row.label.c_str(), -1, &label, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    }
    if (rows.size() > static_cast<size_t>(kShown)) {
        // Where the list is, as a thin bar on the right.
        const int span = shown * px(46), bar = std::max(px(24), span * shown / static_cast<int>(rows.size()));
        const int at = px(74) + (span - bar) * s.top / std::max(1, static_cast<int>(rows.size()) - shown);
        fill(RECT{client.right - px(8), at, client.right - px(5), at + bar}, kLine);
    }
    SelectObject(dc, small);
    SetTextColor(dc, kDim);
    RECT footRect{px(28), client.bottom - px(40), client.right - px(28), client.bottom - px(12)};
    const wchar_t* foot = s.page == 0   ? L"↑↓ escolher    ←→ mudar    A / Enter: ok    B / Esc: voltar ao jogo"
                          : s.page == 1 ? L"↑↓ escolher    ←→ mudar    B / Esc: voltar"
                          : s.page == 2 ? L"↑↓ escolher    A / Enter: conversar    B / Esc: voltar"
                          : s.page == 3 ? (OnlineNow() ? L"A / Enter: mandar    B / Esc: voltar" : L"A / Enter: mandar    B / Esc: voltar    (o jogo espera enquanto o menu está aberto)")
                                        : L"↑↓ ver    B / Esc: voltar";
    DrawTextW(dc, foot, -1, &footRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    BitBlt(target, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldFont);
    SelectObject(dc, oldBitmap);
    DeleteObject(title);
    DeleteObject(text);
    DeleteObject(small);
    DeleteObject(bitmap);
    DeleteDC(dc);
    EndPaint(window, &paint);
}

LRESULT CALLBACK Proc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_PAINT:
            Paint(window);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_KEYDOWN:
            if (std::getenv("RANGA_RETRO_DEBUG") != nullptr) Log("[retro] menu: tecla %u, página %d, foco %d\n", static_cast<unsigned>(wParam), s.page, s.focus);
            if (wParam == VK_UP) Move(-1);
            else if (wParam == VK_DOWN) Move(1);
            else if (wParam == VK_LEFT) Change(-1);
            else if (wParam == VK_RIGHT) Change(1);
            else if (wParam == VK_RETURN || wParam == VK_SPACE) Pick();
            else if (wParam == VK_ESCAPE || wParam == VK_BACK) Back();
            return 0;
        case WM_MOUSEMOVE:
        case WM_LBUTTONUP: {
            // Windows also says the mouse moved when the panel moves or resizes under a still cursor (a message coming
            // in): only a real move takes the focus, or the gamepad's choice would jump to wherever the cursor rests.
            POINT cursor{};
            GetCursorPos(&cursor);
            if (message == WM_MOUSEMOVE) {
                if (cursor.x == s.cursor.x && cursor.y == s.cursor.y) return 0;
                s.cursor = cursor;
            }
            const int y = static_cast<short>(HIWORD(lParam)), row = (y - static_cast<int>(74 * s.scale)) / static_cast<int>(46 * s.scale);
            if (y >= static_cast<int>(74 * s.scale) && row < Visible(Rows().size()) && s.top + row != s.focus) {
                s.focus = s.top + row;
                InvalidateRect(window, nullptr, FALSE);
            }
            if (message == WM_LBUTTONUP && y >= static_cast<int>(74 * s.scale) && row < Visible(Rows().size())) Pick();
            return 0;
        }
        case WM_MOUSEWHEEL:
            Move(GET_WHEEL_DELTA_WPARAM(wParam) > 0 ? -1 : 1);
            return 0;
        case WM_RBUTTONUP:
            Back();
            return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

// The gamepads: the d-pad or left stick moves and changes (repeating while held), A picks, B goes back, PS/Guide or
// Start closes. A button already down when the menu opened (the one that opened it) waits to be let go.
void PollPads() {
    enum { Up, Down, Left, Right, A, B, Close, Count };
    static bool held[Count];
    static ULONGLONG next[Count];
    static bool first = true;
    SDL_GameControllerUpdate();
    bool now[Count]{};
    for (auto* pad : g_pads) {
        if (pad == nullptr) continue;
        const auto button = [&](SDL_GameControllerButton b) { return SDL_GameControllerGetButton(pad, b) != 0; };
        const int x = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX), y = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
        now[Up] |= button(SDL_CONTROLLER_BUTTON_DPAD_UP) || y < -20000;
        now[Down] |= button(SDL_CONTROLLER_BUTTON_DPAD_DOWN) || y > 20000;
        now[Left] |= button(SDL_CONTROLLER_BUTTON_DPAD_LEFT) || x < -20000;
        now[Right] |= button(SDL_CONTROLLER_BUTTON_DPAD_RIGHT) || x > 20000;
        now[A] |= button(SDL_CONTROLLER_BUTTON_A);
        now[B] |= button(SDL_CONTROLLER_BUTTON_B);
        now[Close] |= button(SDL_CONTROLLER_BUTTON_GUIDE) || button(SDL_CONTROLLER_BUTTON_START);
    }
    // RANGA_RETRO_PAD_SCRIPT drives it too, in RetroPad names: B (the bottom button) picks, A goes back.
    now[Up] |= ScriptedButton(0, RETRO_DEVICE_ID_JOYPAD_UP);
    now[Down] |= ScriptedButton(0, RETRO_DEVICE_ID_JOYPAD_DOWN);
    now[Left] |= ScriptedButton(0, RETRO_DEVICE_ID_JOYPAD_LEFT);
    now[Right] |= ScriptedButton(0, RETRO_DEVICE_ID_JOYPAD_RIGHT);
    now[A] |= ScriptedButton(0, RETRO_DEVICE_ID_JOYPAD_B);
    now[B] |= ScriptedButton(0, RETRO_DEVICE_ID_JOYPAD_A);
    now[Close] |= ScriptedButton(0, RETRO_DEVICE_ID_JOYPAD_START);
    const ULONGLONG tick = GetTickCount64();
    for (int b = 0; b < Count; ++b) {
        if (first || !now[b]) {
            held[b] = now[b];
            next[b] = tick + 350;
            continue;
        }
        const bool press = !held[b] || (b <= Right && tick >= next[b]);
        if (!held[b]) next[b] = tick + 350;
        else if (press) next[b] = tick + 90;
        held[b] = true;
        if (!press) continue;
        if (b == Up) Move(-1);
        else if (b == Down) Move(1);
        else if (b == Left) Change(-1);
        else if (b == Right) Change(1);
        else if (b == A) Pick();
        else if (b == B) Back();
        else s.result = kContinue;
    }
    first = false;
}

} // namespace menu

// Shows the menu and returns what was picked; slot and fullscreen come back as the menu left them, and the core
// options are applied here.
int ShowMenu(int& slot, bool& fullscreen) {
    using namespace menu;
    s = MenuState{};
    s.slot = slot;
    s.fullscreen = g_fullscreen;
    GetCursorPos(&s.cursor);
    for (size_t i = 0; i < g.optionOrder.size(); ++i) {
        if (g.optionInfo[g.optionOrder[i]].values.size() >= 2) s.options.push_back(i);
    }
    HDC screen = GetDC(nullptr);
    s.scale = std::max(1.0f, GetDeviceCaps(screen, LOGPIXELSY) / 96.0f);
    ReleaseDC(nullptr, screen);
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW panel{sizeof(panel)};
        panel.lpfnWndProc = Proc;
        panel.hInstance = GetModuleHandleW(nullptr);
        panel.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        panel.lpszClassName = L"RangaRetroMenu";
        RegisterClassExW(&panel);
        WNDCLASSEXW shade{sizeof(shade)};
        shade.lpfnWndProc = DefWindowProcW;
        shade.hInstance = GetModuleHandleW(nullptr);
        shade.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        shade.lpszClassName = L"RangaRetroMenuShade";
        RegisterClassExW(&shade);
        registered = true;
    }
    s.dim = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST, L"RangaRetroMenuShade", L"", WS_POPUP, 0, 0, 1, 1,
                            g_window, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (s.dim != nullptr) SetLayeredWindowAttributes(s.dim, 0, 150, LWA_ALPHA);
    s.window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, L"RangaRetroMenu", L"Ranga Emu - menu", WS_POPUP, 0, 0, 1, 1, g_window, nullptr,
                               GetModuleHandleW(nullptr), nullptr);
    if (s.window == nullptr) {
        // Without its window the menu would hold the game with nothing on screen.
        Log("[retro] o menu não abriu (erro %lu)\n", GetLastError());
        if (s.dim != nullptr) DestroyWindow(s.dim);
        return kContinue;
    }
    Place();
    if (s.dim != nullptr) ShowWindow(s.dim, SW_SHOWNOACTIVATE);
    ShowWindow(s.window, SW_SHOW);
    SetForegroundWindow(s.window);
    SetFocus(s.window);
    while (s.result == 0) {
        if (!OnlineTurn()) MsgWaitForMultipleObjects(0, nullptr, FALSE, 16, QS_ALLINPUT);
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) {
                PostQuitMessage(static_cast<int>(message.wParam));
                s.result = kQuit;
                break;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        PollPads();
        if (Social::Changed() && s.page != 1) {
            // A message coming in while the chat is open pushes the answers down: the focus moves with them.
            if (s.page == 3) {
                const int offset = s.focus - s.answersAt;
                Rows();
                if (offset >= 0) {
                    s.focus = s.answersAt + offset;
                    s.top = std::max(s.top, s.focus - kShown + 1);
                }
                Social::MarkSeen(s.chatWith);
            }
            Place();
        }
        if (!g_running || !IsWindow(g_window)) s.result = kQuit;
    }
    Log("[retro] menu: escolha %d\n", s.result);
    DestroyWindow(s.window);
    if (s.dim != nullptr) DestroyWindow(s.dim);
    SetForegroundWindow(g_window);
    slot = s.slot;
    fullscreen = s.fullscreen;
    if (s.optionChanged) ShowMessage(L"Opção alterada; alguns cores só aplicam ao reiniciar o jogo", 0);
    return s.result;
}

// The box for a game's keyboard (a name, a message), in the menu's colors: the text on top and an on-screen keyboard
// the gamepad walks (d-pad, A types the key, B erases, Y switches case, X is a space, Start confirms, Guide cancels).
// The mouse clicks keys and the PC's keyboard types straight in (Enter confirms, Esc cancels). The game waits while
// it is open, as with the menu.
namespace textbox {

using menu::kPanel;
using menu::kRow;
using menu::kText;
using menu::kDim;
using menu::kAccent;
using menu::kLine;

// The key rows; letters follow the case switch. The last row is the wide keys.
const wchar_t* const kKeys[] = {L"1234567890", L"qwertyuiop", L"asdfghjkl-", L"zxcvbnm._@"};
constexpr int kColumns = 10, kLetterRows = 4;
enum WideKey { kShift, kSpace, kErase, kOk };
// Where each wide key starts and how many columns it takes.
const int kWideStart[] = {0, 2, 6, 8}, kWideSpan[] = {2, 4, 2, 2};
const wchar_t* const kWideLabel[] = {L"Maiúsc", L"Espaço", L"Apagar", L"OK"};

struct Box {
    HWND window = nullptr, dim = nullptr;
    std::wstring title, guide, text;
    unsigned max = 0;
    bool password = false, upper = false;
    int row = 1, column = 0;
    // 0 open, 1 confirmed, 2 cancelled.
    int done = 0;
    float scale = 1;
};
Box s;

int Px(float value) { return static_cast<int>(value * s.scale); }

// The key's rectangle in the panel: rows of 10 keys under the text, the wide keys last.
RECT KeyRect(int row, int column, int span = 1) {
    const int left = Px(24), top = Px(176), width = Px(56), height = Px(46), gap = Px(6);
    return RECT{left + column * (width + gap), top + row * (height + gap), left + (column + span) * (width + gap) - gap, top + row * (height + gap) + height};
}

// The wide key under a column of the last row.
int WideAt(int column) {
    for (int k = 3; k >= 0; --k) {
        if (column >= kWideStart[k]) return k;
    }
    return 0;
}

wchar_t KeyChar(int row, int column) {
    const wchar_t c = kKeys[row][column];
    return s.upper ? static_cast<wchar_t>(towupper(c)) : c;
}

void Type(wchar_t c) {
    if (s.max > 0 && s.text.size() >= s.max) return;
    s.text += c;
    InvalidateRect(s.window, nullptr, FALSE);
}

void Erase() {
    if (!s.text.empty()) s.text.pop_back();
    InvalidateRect(s.window, nullptr, FALSE);
}

void Press() {
    if (s.row < kLetterRows) {
        Type(KeyChar(s.row, s.column));
        return;
    }
    switch (WideAt(s.column)) {
        case kShift: s.upper = !s.upper; break;
        case kSpace: Type(L' '); return;
        case kErase: Erase(); return;
        case kOk: s.done = 1; return;
    }
    InvalidateRect(s.window, nullptr, FALSE);
}

void Move(int rows, int columns) {
    if (s.row == kLetterRows && columns != 0) {
        // Along the wide keys, a step is a whole key.
        const int key = std::clamp(WideAt(s.column) + columns, 0, 3);
        s.column = kWideStart[key];
    } else {
        s.column = (s.column + columns + kColumns) % kColumns;
    }
    s.row = (s.row + rows + kLetterRows + 1) % (kLetterRows + 1);
    if (s.row == kLetterRows) s.column = kWideStart[WideAt(s.column)];
    InvalidateRect(s.window, nullptr, FALSE);
}

void Paint(HWND window) {
    PAINTSTRUCT paint;
    HDC target = BeginPaint(window, &paint);
    RECT client{};
    GetClientRect(window, &client);
    HDC dc = CreateCompatibleDC(target);
    HBITMAP bitmap = CreateCompatibleBitmap(target, client.right, client.bottom);
    HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
    const auto fill = [&](RECT rect, COLORREF color) {
        HBRUSH brush = CreateSolidBrush(color);
        FillRect(dc, &rect, brush);
        DeleteObject(brush);
    };
    fill(client, kPanel);
    SetBkMode(dc, TRANSPARENT);
    HFONT title = CreateFontW(-Px(22), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HFONT big = CreateFontW(-Px(22), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HFONT text = CreateFontW(-Px(17), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HFONT small = CreateFontW(-Px(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HGDIOBJ oldFont = SelectObject(dc, title);
    SetTextColor(dc, kText);
    RECT head{Px(28), Px(22), client.right - Px(28), Px(56)};
    DrawTextW(dc, s.title.empty() ? L"Digite o texto" : s.title.c_str(), -1, &head, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    SelectObject(dc, small);
    SetTextColor(dc, kDim);
    DrawTextW(dc, L"Ranga Emu", -1, &head, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    fill(RECT{Px(28), Px(64), client.right - Px(28), Px(65)}, kLine);

    // The text, with a bar where the next letter goes, and how much room is left.
    RECT box{Px(24), Px(80), client.right - Px(24), Px(132)};
    fill(box, kRow);
    fill(RECT{box.left, box.bottom - Px(3), box.right, box.bottom}, kAccent);
    SelectObject(dc, big);
    SetTextColor(dc, kText);
    const std::wstring shown = (s.password ? std::wstring(s.text.size(), L'•') : s.text) + L"|";
    RECT inside{box.left + Px(14), box.top, box.right - Px(14), box.bottom};
    DrawTextW(dc, shown.c_str(), -1, &inside, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_PATH_ELLIPSIS);
    SelectObject(dc, small);
    SetTextColor(dc, kDim);
    RECT under{Px(28), Px(138), client.right - Px(28), Px(164)};
    if (!s.guide.empty()) DrawTextW(dc, s.guide.c_str(), -1, &under, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (s.max > 0) {
        const std::wstring count = std::to_wstring(s.text.size()) + L" / " + std::to_wstring(s.max);
        DrawTextW(dc, count.c_str(), -1, &under, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    }

    SelectObject(dc, text);
    const auto key = [&](RECT rect, const std::wstring& label, bool focused, bool lit) {
        fill(rect, focused ? kAccent : lit ? RGB(0x2a, 0x2b, 0x31) : kRow);
        SetTextColor(dc, focused ? RGB(0xff, 0xff, 0xff) : kText);
        DrawTextW(dc, label.c_str(), -1, &rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    };
    for (int r = 0; r < kLetterRows; ++r) {
        for (int c = 0; c < kColumns; ++c) key(KeyRect(r, c), std::wstring(1, KeyChar(r, c)), s.row == r && s.column == c, false);
    }
    for (int k = 0; k < 4; ++k) {
        key(KeyRect(kLetterRows, kWideStart[k], kWideSpan[k]), kWideLabel[k], s.row == kLetterRows && WideAt(s.column) == k, k == kShift && s.upper);
    }

    SelectObject(dc, small);
    SetTextColor(dc, kDim);
    RECT foot{Px(28), client.bottom - Px(40), client.right - Px(28), client.bottom - Px(12)};
    DrawTextW(dc, L"A tecla   B apaga   X espaço   Y maiúsc   Start OK   Guide/Esc cancela   ou digite no teclado do PC", -1,
              &foot, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    BitBlt(target, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldFont);
    SelectObject(dc, oldBitmap);
    DeleteObject(title);
    DeleteObject(big);
    DeleteObject(text);
    DeleteObject(small);
    DeleteObject(bitmap);
    DeleteDC(dc);
    EndPaint(window, &paint);
}

// The key under a point of the panel; false when there is none.
bool KeyAt(int x, int y, int& row, int& column) {
    for (int r = 0; r < kLetterRows; ++r) {
        for (int c = 0; c < kColumns; ++c) {
            const RECT rect = KeyRect(r, c);
            if (x >= rect.left && x < rect.right && y >= rect.top && y < rect.bottom) {
                row = r;
                column = c;
                return true;
            }
        }
    }
    for (int k = 0; k < 4; ++k) {
        const RECT rect = KeyRect(kLetterRows, kWideStart[k], kWideSpan[k]);
        if (x >= rect.left && x < rect.right && y >= rect.top && y < rect.bottom) {
            row = kLetterRows;
            column = kWideStart[k];
            return true;
        }
    }
    return false;
}

LRESULT CALLBACK Proc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_PAINT:
            Paint(window);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_KEYDOWN:
            if (wParam == VK_RETURN) s.done = 1;
            else if (wParam == VK_ESCAPE) s.done = 2;
            else if (wParam == VK_BACK) Erase();
            else if (wParam == VK_UP) Move(-1, 0);
            else if (wParam == VK_DOWN) Move(1, 0);
            else if (wParam == VK_LEFT) Move(0, -1);
            else if (wParam == VK_RIGHT) Move(0, 1);
            return 0;
        case WM_CHAR:
            // What the PC's keyboard types, accents included; control characters were handled above.
            if (wParam >= 0x20 && wParam != 0x7f) Type(static_cast<wchar_t>(wParam));
            return 0;
        case WM_MOUSEMOVE:
        case WM_LBUTTONUP: {
            int row = 0, column = 0;
            if (KeyAt(static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)), row, column)) {
                if (row != s.row || column != s.column) {
                    s.row = row;
                    s.column = column;
                    InvalidateRect(window, nullptr, FALSE);
                }
                if (message == WM_LBUTTONUP) Press();
            }
            return 0;
        }
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

// The gamepads, as the menu reads them: the d-pad and left stick repeat while held; a button already down when the
// box opened waits to be let go.
void PollPads() {
    enum { Up, Down, Left, Right, A, B, X, Y, Start, Guide, Count };
    static bool held[Count];
    static ULONGLONG next[Count];
    static bool first = true;
    if (s.done == 0 && first) {
        for (auto& h : held) h = false;
    }
    SDL_GameControllerUpdate();
    bool now[Count]{};
    for (auto* pad : g_pads) {
        if (pad == nullptr) continue;
        const auto button = [&](SDL_GameControllerButton b) { return SDL_GameControllerGetButton(pad, b) != 0; };
        const int x = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX), y = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
        now[Up] |= button(SDL_CONTROLLER_BUTTON_DPAD_UP) || y < -20000;
        now[Down] |= button(SDL_CONTROLLER_BUTTON_DPAD_DOWN) || y > 20000;
        now[Left] |= button(SDL_CONTROLLER_BUTTON_DPAD_LEFT) || x < -20000;
        now[Right] |= button(SDL_CONTROLLER_BUTTON_DPAD_RIGHT) || x > 20000;
        now[A] |= button(SDL_CONTROLLER_BUTTON_A);
        now[B] |= button(SDL_CONTROLLER_BUTTON_B);
        now[X] |= button(SDL_CONTROLLER_BUTTON_X);
        now[Y] |= button(SDL_CONTROLLER_BUTTON_Y);
        now[Start] |= button(SDL_CONTROLLER_BUTTON_START);
        now[Guide] |= button(SDL_CONTROLLER_BUTTON_GUIDE);
    }
    // RANGA_RETRO_PAD_SCRIPT, in RetroPad names: B (the bottom button) types, A erases.
    now[Up] |= ScriptedButton(0, RETRO_DEVICE_ID_JOYPAD_UP);
    now[Down] |= ScriptedButton(0, RETRO_DEVICE_ID_JOYPAD_DOWN);
    now[Left] |= ScriptedButton(0, RETRO_DEVICE_ID_JOYPAD_LEFT);
    now[Right] |= ScriptedButton(0, RETRO_DEVICE_ID_JOYPAD_RIGHT);
    now[A] |= ScriptedButton(0, RETRO_DEVICE_ID_JOYPAD_B);
    now[B] |= ScriptedButton(0, RETRO_DEVICE_ID_JOYPAD_A);
    now[Start] |= ScriptedButton(0, RETRO_DEVICE_ID_JOYPAD_START);
    const ULONGLONG tick = GetTickCount64();
    for (int b = 0; b < Count; ++b) {
        if (first || !now[b]) {
            held[b] = now[b];
            next[b] = tick + 350;
            continue;
        }
        const bool repeats = b <= Right || b == B;
        const bool press = !held[b] || (repeats && tick >= next[b]);
        if (!held[b]) next[b] = tick + 350;
        else if (press) next[b] = tick + 90;
        held[b] = true;
        if (!press) continue;
        switch (b) {
            case Up: Move(-1, 0); break;
            case Down: Move(1, 0); break;
            case Left: Move(0, -1); break;
            case Right: Move(0, 1); break;
            case A: Press(); break;
            case B: Erase(); break;
            case X: Type(L' '); break;
            case Y: s.upper = !s.upper; InvalidateRect(s.window, nullptr, FALSE); break;
            case Start: s.done = 1; break;
            case Guide: s.done = 2; break;
        }
    }
    first = false;
}

} // namespace textbox

bool AskText(ranga_text_request& request) {
    using namespace textbox;
    s = Box{};
    s.title = Wide(request.title != nullptr ? request.title : "");
    s.guide = Wide(request.guide != nullptr ? request.guide : "");
    s.text = Wide(request.initial != nullptr ? request.initial : "");
    s.max = request.max_length;
    s.password = request.password != 0;
    if (s.max > 0 && s.text.size() > s.max) s.text.resize(s.max);
    HDC screen = GetDC(nullptr);
    s.scale = std::max(1.0f, GetDeviceCaps(screen, LOGPIXELSY) / 96.0f);
    ReleaseDC(nullptr, screen);
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW panel{sizeof(panel)};
        panel.lpfnWndProc = textbox::Proc;
        panel.hInstance = GetModuleHandleW(nullptr);
        panel.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        panel.lpszClassName = L"RangaRetroText";
        RegisterClassExW(&panel);
        WNDCLASSEXW shade{sizeof(shade)};
        shade.lpfnWndProc = DefWindowProcW;
        shade.hInstance = GetModuleHandleW(nullptr);
        shade.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        shade.lpszClassName = L"RangaRetroTextShade";
        RegisterClassExW(&shade);
        registered = true;
    }
    s.dim = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST, L"RangaRetroTextShade", L"", WS_POPUP, 0, 0, 1, 1,
                            g_window, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (s.dim != nullptr) SetLayeredWindowAttributes(s.dim, 0, 150, LWA_ALPHA);
    s.window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, L"RangaRetroText", L"Ranga Emu - texto", WS_POPUP, 0, 0, 1, 1, g_window, nullptr,
                               GetModuleHandleW(nullptr), nullptr);
    if (s.window == nullptr) {
        Log("[retro] a caixa de texto não abriu (erro %lu)\n", GetLastError());
        if (s.dim != nullptr) DestroyWindow(s.dim);
        return false;
    }
    // Centered on the game's window: ten keys of 56 and their gaps, the text above, the help line below.
    const int width = Px(24 * 2 + 10 * 56 + 9 * 6), height = Px(176 + 5 * 52 + 50);
    RECT game{};
    GetWindowRect(g_window, &game);
    SetWindowPos(s.window, HWND_TOPMOST, (game.left + game.right - width) / 2, (game.top + game.bottom - height) / 2, width, height, SWP_NOACTIVATE);
    SetWindowRgn(s.window, CreateRoundRectRgn(0, 0, width + 1, height + 1, Px(16), Px(16)), TRUE);
    if (s.dim != nullptr) {
        SetWindowPos(s.dim, s.window, game.left, game.top, game.right - game.left, game.bottom - game.top, SWP_NOACTIVATE);
        ShowWindow(s.dim, SW_SHOWNOACTIVATE);
    }
    ShowWindow(s.window, SW_SHOW);
    SetForegroundWindow(s.window);
    SetFocus(s.window);
    Log("[retro] caixa de texto aberta: %s\n", request.title != nullptr ? request.title : "");
    while (s.done == 0) {
        if (!OnlineTurn()) MsgWaitForMultipleObjects(0, nullptr, FALSE, 16, QS_ALLINPUT);
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) {
                PostQuitMessage(static_cast<int>(message.wParam));
                s.done = 2;
                break;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        textbox::PollPads();
        if (!g_running || !IsWindow(g_window)) s.done = 2;
    }
    DestroyWindow(s.window);
    if (s.dim != nullptr) DestroyWindow(s.dim);
    SetForegroundWindow(g_window);
    const std::string typed = Utf8(s.text);
    if (request.result != nullptr && request.result_size > 0) {
        const size_t length = std::min<size_t>(typed.size(), request.result_size - 1);
        std::memcpy(request.result, typed.data(), length);
        request.result[length] = '\0';
    }
    request.accepted = s.done == 1 ? 1 : 0;
    Log("[retro] caixa de texto: %s\n", s.done == 1 ? "confirmada" : "cancelada");
    return true;
}

// Puts a file that comes inside this exe (retro.rc) in a folder, when it is not there yet or is another one.
void PutOwnFile(const wchar_t* resource, const std::wstring& file) {
    HRSRC found = FindResourceW(nullptr, resource, reinterpret_cast<LPCWSTR>(RT_RCDATA));
    const HGLOBAL loaded = found != nullptr ? LoadResource(nullptr, found) : nullptr;
    const auto* bytes = loaded != nullptr ? static_cast<const unsigned char*>(LockResource(loaded)) : nullptr;
    const DWORD size = found != nullptr ? SizeofResource(nullptr, found) : 0;
    if (bytes == nullptr || size == 0) return;
    const auto have = ReadFile(file);
    if (have.size() == size && std::memcmp(have.data(), bytes, size) == 0) return;
    const bool written = WriteFile(file, bytes, size);
    Log("[retro] arquivo do Ranga %s em %s\n", written ? "posto" : "NÃO pôde ser posto", Utf8(file).c_str());
}

// Ranga's own defaults for a core, applied before the game's options file, which can still change any of them: the
// OpenGL renderer at about 1080p, and for SwanStation the PS1 BIOS inside the PS3 firmware Sony publishes (ps1_rom.bin,
// taken from RPCS3's dev_flash), which serves every region.
void ApplyCoreDefaults(const std::wstring& corePath, const std::wstring& systemDir) {
    std::wstring name = corePath.substr(corePath.find_last_of(L"\\/") + 1);
    for (auto& character : name) character = static_cast<wchar_t>(towlower(character));
    struct Default { const wchar_t* core; const char* key; const char* value; };
    static const Default defaults[] = {
        {L"melondsds", "melonds_render_mode", "opengl"},
        {L"xemu", "xemu_skip_boot_anim", "enabled"},
    };
    for (const auto& entry : defaults) {
        if (name.rfind(entry.core, 0) == 0) g.overrides[entry.key] = entry.value;
    }
    // The picture's size by the Qualidade chosen for this PC (--quality): ruim, fraco, bom, ótimo. bom is what Ranga
    // always used (about 1080p); the values are the ones each core lists (RANGA_RETRO_LIST_OPTIONS, 14/11/2026).
    struct Quality { const wchar_t* core; const char* key; const char* values[4]; };
    static const Quality qualities[] = {
        {L"swanstation", "swanstation_GPU_ResolutionScale", {"1", "2", "5", "8"}},
        {L"melondsds", "melonds_opengl_resolution", {"1", "2", "4", "6"}},
        {L"mupen64plus_next", "mupen64plus-43screensize", {"640x480", "960x720", "1440x1080", "1920x1440"}},
        {L"mupen64plus_next", "mupen64plus-parallel-rdp-upscaling", {"1x", "2x", "4x", "8x"}},
        {L"ppsspp", "ppsspp_internal_resolution", {"480x272", "960x544", "1920x1088", "2880x1632"}},
        {L"flycast", "reicast_internal_resolution", {"640x480", "960x720", "1920x1440", "2880x2160"}},
        {L"pcsx2", "pcsx2_upscale_multiplier", {"1x (Native)", "1x (Native)", "2x", "4x"}},
        {L"azahar", "citra_resolution_factor", {"1", "2", "3", "4"}},
        {L"cemu", "cemu_internal_resolution", {"0.75x", "native", "1.5x", "2x"}},
        {L"xemu", "xemu_surface_scale", {"1", "1", "2", "3"}},
        {L"dolphin", "dolphin_efb_scale", {"1", "2", "3", "4"}},
        {L"eden", "eden_qualidade", {"ruim", "fraco", "bom", "otimo"}},
        {L"ppsspp", "ppsspp_texture_anisotropic_filtering", {"disabled", "4x", "16x", "16x"}},
        {L"flycast", "reicast_anisotropic_filtering", {"off", "2", "4", "16"}},
        {L"pcsx2", "pcsx2_blending_accuracy", {"Minimum", "Basic", "Basic", "Medium"}},
        {L"pcsx2", "pcsx2_anisotropic_filtering", {"disabled", "disabled", "16x", "16x"}},
        {L"dolphin", "dolphin_max_anisotropy", {"0", "0", "0", "3"}},
        // Shaders built in the background, the frame drawn without them meanwhile: no stutter the first time an effect
        // shows, which is what a weak PC feels most.
        {L"dolphin", "dolphin_shader_compilation_mode", {"3", "3", "2", "2"}},
        {L"swanstation", "swanstation_GPU_ShaderPrecompile", {"Enabled", "Enabled", "Lazy", "Lazy"}},
    };
    for (const auto& entry : qualities) {
        if (name.rfind(entry.core, 0) == 0) g.overrides[entry.key] = entry.values[g_quality];
    }
    static const char* const levels[] = {"ruim", "fraco", "bom", "ótimo"};
    Log("[retro] qualidade: %s\n", levels[g_quality]);
    // Without Sony's, Ranga's own PS1 BIOS (OpenBIOS, MIT, built with Ranga's colors in C:\projetos\sos-ps5\ranga-bios-ps1),
    // which comes inside this exe as the PS2's does: before 15/12/2026 a friend's Ranga had none and the core used the
    // older OpenBIOS inside it.
    if (name.rfind(L"swanstation", 0) == 0) {
        const bool sony = GetFileAttributesW((systemDir + L"\\ps1_rom.bin").c_str()) != INVALID_FILE_ATTRIBUTES;
        const char* bios = sony ? "ps1_rom.bin" : "ranga-bios-ps1.bin";
        PutOwnFile(L"RANGA_BIOS_PS1", systemDir + L"\\ranga-bios-ps1.bin");
        PutOwnFile(L"RANGA_BIOS_PS1_LICENCA", systemDir + L"\\ranga-bios-ps1.LICENSE.txt");
        Log("[retro] BIOS do PS1: %s\n", bios);
        for (const char* key : {"swanstation_BIOS_PathNTSCU", "swanstation_BIOS_PathNTSCJ", "swanstation_BIOS_PathPAL"}) g.overrides[key] = bios;
    }
    // With Vulkan, SwanStation draws with it and the N64 goes to paraLLEl-RDP, the accurate renderer that only runs on
    // Vulkan; with OpenGL, GLideN64.
    if (name.rfind(L"swanstation", 0) == 0) g.overrides["swanstation_GPU_Renderer"] = g_preferVulkan ? "Vulkan" : "OpenGL";
    if (name.rfind(L"mupen64plus_next", 0) == 0) g.overrides["mupen64plus-rdp-plugin"] = g_preferVulkan ? "parallel" : "gliden64";
    // Cemu starts in OpenGL; with Vulkan it shares Ranga's device. xemu hands over a finished picture either way.
    if (name.rfind(L"cemu", 0) == 0) g.overrides["cemu_gpu_api"] = g_preferVulkan ? "Vulkan" : "OpenGL";
    // The PS2's community patches (PCSX2's own list in the core): widescreen where a game has one, so the picture fills
    // a 16:9 screen; and the language unlock, so a game sold with more languages than its region offers (a European
    // disc with Portuguese) lets them be chosen. The game's options (or its page) can turn either off.
    if (name.rfind(L"pcsx2", 0) == 0) {
        g.overrides["pcsx2_widescreen_hint"] = "enabled (16:9)";
        g.overrides["pcsx2_hint_language_unlock"] = "enabled";
    }
}

void ReadOptionsFile(const std::wstring& path) {
    const auto data = ReadFile(path);
    std::string text(data.begin(), data.end());
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(start, end - start);
        start = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        const size_t equals = line.find('=');
        if (line.empty() || line[0] == '#' || line[0] == ';' || equals == std::string::npos) continue;
        std::string key = line.substr(0, equals), value = line.substr(equals + 1);
        while (!key.empty() && key.back() == ' ') key.pop_back();
        while (!value.empty() && value.front() == ' ') value.erase(0, 1);
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') value = value.substr(1, value.size() - 2);
        if (value == "auto" && key.rfind("eden_", 0) != 0) continue;
        g.overrides[key] = value;
    }
}

}

// Online play (Netplay.hpp), when the game's options ask for it: ranga_online = ligado, ranga_online_endereco (the
// table server, "host:port"), ranga_online_atraso (frames, 2 to 8) and ranga_online_nome. The game is told apart by
// the core and the file (its size and the first 8 MB), so only the same game of the same core sits at one table.
// The ping bar (PingBar.hpp), when the game plays online: the classics' table server, the Switch room it joins, the
// PS3's RPCN server or the Xbox hub. Not for a game that only hosts its room here (nothing to measure).
void StartPing(bool noGame) {
    if (noGame) return;
    const auto option = [](const char* key) {
        if (const auto found = g.options.find(key); found != g.options.end()) return found->second;
        const auto extra = g.overrides.find(key);
        return extra == g.overrides.end() ? std::string() : extra->second;
    };
    std::string target;
    if (option("ranga_online") == "ligado") {
        target = option("ranga_online_endereco");
        if (!target.empty() && target.find(':') == std::string::npos) target += ":24873";
    } else if (option("eden_sala") == "entrar") {
        target = option("eden_sala_endereco");
        if (!target.empty() && target.find(':') == std::string::npos && !option("eden_sala_porta").empty()) target += ":" + option("eden_sala_porta");
    } else if (option("rpcs3_online") == "ligado") {
        // The RPCN server the PS3 core logs in to: its rpcn.yml (Host: "address:port").
        FILE* file = _wfopen((Wide(g.systemDir) + L"\\rpcs3\\config\\rpcn.yml").c_str(), L"rb");
        if (file != nullptr) {
            char line[512];
            while (std::fgets(line, sizeof(line), file) != nullptr) {
                std::string text = line;
                if (text.rfind("Host:", 0) != 0) continue;
                const size_t open = text.find('"'), close = text.rfind('"');
                if (open != std::string::npos && close > open) target = text.substr(open + 1, close - open - 1);
            }
            std::fclose(file);
        }
    } else if (option("xemu_network_backend") == "udp") {
        target = option("xemu_network_udp_remote");
    }
    if (target.empty() || target.rfind("127.0.0.1", 0) == 0 || target.rfind("localhost", 0) == 0) return;
    Log("[retro] ping: medindo até %s\n", target.c_str());
    PingBar::Start(g_window, target);
}

// Online that waits for the core: Dolphin tells its state's size (0 until then) only once its emulation runs, a moment
// after the game opened, so the table is joined from the main loop as soon as it does (until checked: 60 s at most).
// Until 03/12/2026 the GameCube and the Wii never went online: the size was asked right after opening and was 0.
struct PendingOnline {
    bool on = false;
    std::wstring corePath, romPath, title;
    ULONGLONG until = 0, nextTry = 0;
} g_pendingOnline;

// Whether a friend's game depends on this one going on, now.
namespace {
bool OnlineNow() { return Netplay::Together() || g_pendingOnline.on || CoreOnline(); }
}

// The core's packets in linked play (libretro's netpacket): sent at once, whatever the flags (the table is TCP, so
// reliable and in order, which is what the cores ask for or better).
void RETRO_CALLCONV NetpacketSend(int, const void* data, size_t size, uint16_t to) {
    if (data == nullptr || size == 0) return;
    Netplay::SendPacket(to == RETRO_NETPACKET_BROADCAST ? -1 : static_cast<int>(to), data, size);
}

// A core waiting for a packet inside its frame (the DS's wireless) reads the network itself.
void RETRO_CALLCONV NetpacketPoll() { Netplay::Pump(); }

// Player 2 at a Game Boy link table: their save is written back to their own file only once a state from the host
// brings it in the second Game Boy, as sent. Before that the second Game Boy holds an empty save, which would have
// overwritten theirs. A player with no save yet has nothing to lose.
void GameBoy2SaveCheck() {
    if (g_gbLinkSaveIn || !LinkSeat(Netplay::Slot())) return;
    const auto save = ReadFile(g_sramPath);
    const size_t size = g.core.memorySize(LinkSaveId(Netplay::Slot()));
    const auto* memory = static_cast<const unsigned char*>(g.core.memoryData(LinkSaveId(Netplay::Slot())));
    if (size == 0 || memory == nullptr) return;
    if (std::getenv("RANGA_RETRO_DEBUG") != nullptr)
        Log("[online] %s: conferindo o save (arquivo %zu bytes %02x %02x, aparelho %d %zu bytes %02x %02x)\n",
            g_dsDual ? "sem fio do DS" : "cabo do Game Boy", save.size(), save.size() > 1 ? save[0] : 0,
            save.size() > 1 ? save[1] : 0, Netplay::Slot() + 1, size, memory[0], memory[1]);
    if (save.empty() || (save.size() >= size && std::memcmp(save.data(), memory, size) == 0)) {
        g_gbLinkSaveIn = true;
        Log("[online] %s: o seu save está no %s %d; ele grava no seu arquivo\n", g_dsDual ? "sem fio do DS" : "cabo do Game Boy",
            g_dsDual ? "DS" : "Game Boy", Netplay::Slot() + 1);
    }
}

// ------------------------------------------------------------------- the Wii's and GameCube's saves at a table
// Dolphin keeps the saves on disk (the Wii's NAND, the GameCube's memory card) and the game reads them while it runs, so
// a friend whose save differs from the host's goes apart the moment the game reads it (Mario Kart Wii reads rksys.dat
// over and over). The host's go with every state it sends; a friend puts them in place of their own, which wait in
// ranga-mesa-guardado beside the saves and come back when they leave (or, after a crash, on the next opening).
std::wstring DolphinUserDir() { return Wide(g.saveDir) + L"\\User"; }
std::wstring DolphinKeptDir() { return Wide(g.saveDir) + L"\\ranga-mesa-guardado"; }

// The save files of the game running now, relative to User ('/' between folders).
std::vector<std::string> DolphinGameSaves() {
    namespace fs = std::filesystem;
    std::vector<std::string> found;
    if (g_dolphinGameId.size() < 4) return found;
    const fs::path user = DolphinUserDir();
    std::error_code error;
    const auto add = [&](const fs::path& file) {
        std::string relative = Utf8(fs::relative(file, user, error).wstring());
        std::replace(relative.begin(), relative.end(), '\\', '/');
        if (!error && !relative.empty()) found.push_back(relative);
    };
    // The Wii's: title/<kind>/<the game's id in hex>/data (a disc game is 00010000, one with a channel 00010004).
    char hex[9];
    std::snprintf(hex, sizeof hex, "%02x%02x%02x%02x", static_cast<unsigned char>(g_dolphinGameId[0]), static_cast<unsigned char>(g_dolphinGameId[1]),
                  static_cast<unsigned char>(g_dolphinGameId[2]), static_cast<unsigned char>(g_dolphinGameId[3]));
    for (const char* kind : {"00010000", "00010004"}) {
        const fs::path data = user / "Wii" / "title" / kind / hex / "data";
        if (!fs::is_directory(data, error)) continue;
        for (fs::recursive_directory_iterator it(data, error), end; !error && it != end; it.increment(error))
            if (it->is_regular_file(error)) add(it->path());
    }
    // The Miis, which the Wii's games read (Mario Kart Wii's racers).
    if (const fs::path miis = user / "Wii" / "shared2" / "menu" / "FaceLib" / "RFL_DB.dat"; fs::is_regular_file(miis, error)) add(miis);
    // The GameCube's: the game's files in the memory card folders ("01-GALE-..."), or a whole card kept as one file.
    const std::string code = "-" + g_dolphinGameId.substr(0, 4) + "-";
    if (fs::is_directory(user / "GC", error)) {
        for (fs::recursive_directory_iterator it(user / "GC", error), end; !error && it != end; it.increment(error)) {
            if (!it->is_regular_file(error)) continue;
            const std::string name = Utf8(it->path().filename().wstring());
            if (name.find(code) != std::string::npos || (name.rfind("MemoryCard", 0) == 0 && name.size() > 4 && name.substr(name.size() - 4) == ".raw"))
                add(it->path());
        }
    }
    return found;
}

// The host's: u32 count, then for each u16 path length, path, u32 size, bytes.
std::vector<uint8_t> DolphinSharedSaves() {
    std::vector<uint8_t> out;
    const auto put32 = [&](uint32_t value) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(value >> (8 * i))); };
    const auto files = DolphinGameSaves();
    put32(static_cast<uint32_t>(files.size()));
    for (const auto& relative : files) {
        const auto bytes = ReadFile(DolphinUserDir() + L"\\" + Wide(relative));
        out.push_back(static_cast<uint8_t>(relative.size()));
        out.push_back(static_cast<uint8_t>(relative.size() >> 8));
        out.insert(out.end(), relative.begin(), relative.end());
        put32(static_cast<uint32_t>(bytes.size()));
        out.insert(out.end(), bytes.begin(), bytes.end());
    }
    return out;
}

// A friend's own saves back where they were, and the host's taken away (escritos.txt lists what the host's put there).
void DolphinRestoreOwnSaves() {
    namespace fs = std::filesystem;
    if (g.saveDir.empty()) return;
    const fs::path kept = DolphinKeptDir(), user = DolphinUserDir();
    std::error_code error;
    if (!fs::is_directory(kept, error)) return;
    const auto written = ReadFile((kept / L"escritos.txt").wstring());
    std::string line;
    for (const unsigned char c : written) {
        if (c != '\n') { line += static_cast<char>(c); continue; }
        if (!line.empty()) fs::remove(user / fs::path(Wide(line)), error);
        line.clear();
    }
    const fs::path files = kept / L"arquivos";
    for (fs::recursive_directory_iterator it(files, error), end; !error && it != end; it.increment(error)) {
        if (!it->is_regular_file(error)) continue;
        const fs::path target = user / fs::relative(it->path(), files, error);
        fs::create_directories(target.parent_path(), error);
        fs::rename(it->path(), target, error);
        if (error) Log("[online] não deu para devolver %s: %s\n", Utf8(target.wstring()).c_str(), error.message().c_str());
    }
    fs::remove_all(kept, error);
    Log("[online] seus saves do Wii/GameCube voltaram para o lugar\n");
}

void DolphinTakeHostSaves(const void* data, size_t size) {
    namespace fs = std::filesystem;
    const auto* in = static_cast<const uint8_t*>(data);
    size_t at = 0;
    const auto get32 = [&](uint32_t& value) {
        if (at + 4 > size) return false;
        value = in[at] | in[at + 1] << 8 | in[at + 2] << 16 | static_cast<uint32_t>(in[at + 3]) << 24;
        at += 4;
        return true;
    };
    uint32_t count = 0;
    if (!get32(count)) return;
    std::vector<std::pair<std::string, std::vector<uint8_t>>> files;
    for (uint32_t i = 0; i < count; ++i) {
        if (at + 2 > size) return;
        const size_t length = in[at] | in[at + 1] << 8;
        at += 2;
        if (at + length > size) return;
        std::string relative(reinterpret_cast<const char*>(in + at), length);
        at += length;
        uint32_t bytes = 0;
        if (!get32(bytes) || at + bytes > size) return;
        // Only a save's place: never out of User.
        if (relative.find("..") != std::string::npos || relative.find(':') != std::string::npos || relative.empty() || relative[0] == '/') return;
        files.emplace_back(std::move(relative), std::vector<uint8_t>(in + at, in + at + bytes));
        at += bytes;
    }
    const fs::path kept = DolphinKeptDir(), user = DolphinUserDir();
    std::error_code error;
    // The first time: this player's own saves of the game go aside.
    if (!fs::is_directory(kept, error)) {
        for (const auto& relative : DolphinGameSaves()) {
            const fs::path target = kept / L"arquivos" / fs::path(Wide(relative));
            fs::create_directories(target.parent_path(), error);
            fs::rename(user / fs::path(Wide(relative)), target, error);
            if (error) Log("[online] não deu para guardar %s: %s\n", relative.c_str(), error.message().c_str());
        }
        fs::create_directories(kept, error);
    } else {
        // Again (a newer state): what the host's put there before goes, so a file the host no longer has goes too.
        for (const auto& relative : DolphinGameSaves()) fs::remove(user / fs::path(Wide(relative)), error);
    }
    std::string list;
    size_t total = 0;
    for (const auto& [relative, bytes] : files) {
        const fs::path target = user / fs::path(Wide(relative));
        fs::create_directories(target.parent_path(), error);
        if (!WriteFile(target.wstring(), bytes.data(), bytes.size())) Log("[online] não deu para escrever %s\n", relative.c_str());
        list += relative + "\n";
        total += bytes.size();
    }
    WriteFile((kept / L"escritos.txt").wstring(), list.data(), list.size());
    Log("[online] saves do anfitrião no lugar dos seus (%zu arquivos, %zu bytes); os seus voltam quando sair\n", files.size(), total);
}

void StartOnline(const std::wstring& corePath, const std::wstring& romPath, bool noGame, const std::wstring& title) {
    const auto option = [](const char* key) {
        const auto found = g.overrides.find(key);
        return found == g.overrides.end() ? std::string() : found->second;
    };
    if (option("ranga_online") != "ligado" || noGame) return;
    std::string address = option("ranga_online_endereco");
    if (address.empty()) {
        ShowMessage(L"Online: falta o endereço da sala; jogando sozinho", 0);
        return;
    }
    // Linked play needs no state: every player's console is their own.
    const bool linked = option("ranga_ligado") == "sim" && g_netpacket.start != nullptr;
    if (!linked && g.core.serializeSize() == 0) {
        if (!g_pendingOnline.on) {
            g_pendingOnline = {true, corePath, romPath, title, GetTickCount64() + 60000, 0};
            Log("[online] o core ainda não diz o tamanho do estado: a mesa espera o jogo começar\n");
            return;
        }
        if (GetTickCount64() < g_pendingOnline.until) return;
        g_pendingOnline.on = false;
        ShowMessage(L"Online: este core não salva estado, então não joga online", 0);
        Log("[online] o core não salva estado\n");
        return;
    }
    if (g_pendingOnline.on) Log("[online] o core já diz o tamanho do estado: indo para a mesa\n");
    g_pendingOnline.on = false;
    std::string game = Utf8(corePath.substr(corePath.find_last_of(L"\\/") + 1));
    for (char& c : game) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    {
        HANDLE file = CreateFileW(romPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        LARGE_INTEGER size{};
        std::vector<unsigned char> head(8u << 20);
        DWORD read = 0;
        if (file != INVALID_HANDLE_VALUE) {
            GetFileSizeEx(file, &size);
            ::ReadFile(file, head.data(), static_cast<DWORD>(head.size()), &read, nullptr);
            CloseHandle(file);
        }
        uint32_t hash = 2166136261u;
        for (DWORD i = 0; i < read; ++i) hash = (hash ^ head[i]) * 16777619u;
        char text[64];
        std::snprintf(text, sizeof(text), ":%llx:%08x", static_cast<unsigned long long>(size.QuadPart), hash);
        game += text;
    }
    // "auto" (or nothing) is the automatic delay (0); a number is that many frames.
    const std::string delayOption = option("ranga_online_atraso");
    const int delay = delayOption.empty() || delayOption == "auto" ? 0 : std::clamp(std::atoi(delayOption.c_str()), 0, 15);
    Netplay::Hooks hooks;
    hooks.log = Log;
    hooks.message = [](const std::wstring& text) { ShowMessage(text, 240); };
    if (linked) {
        // Linked play: the table only carries the core's packets. The seat is the core's client id (0 hosts), as
        // RetroArch numbers them; whoever comes later is told to the host's core (connected / disconnected).
        hooks.link = true;
        hooks.seated = [](int slot) {
            g_netpacket.start(static_cast<uint16_t>(slot), NetpacketSend, NetpacketPoll);
            g_netpacketOn = true;
        };
        hooks.peer = [](int slot, bool here) {
            if (!g_netpacketOn || !Netplay::Hosting()) return;
            if (here && g_netpacket.connected != nullptr && !g_netpacket.connected(static_cast<uint16_t>(slot)))
                Log("[online] o core não aceitou mais um aparelho (lugar %d)\n", slot);
            if (!here && g_netpacket.disconnected != nullptr) g_netpacket.disconnected(static_cast<uint16_t>(slot));
        };
        hooks.packet = [](int from, const void* data, size_t size) {
            if (g_netpacketOn && g_netpacket.receive != nullptr) g_netpacket.receive(data, size, static_cast<uint16_t>(from));
        };
        game += "+ligado";
        Log("[online] jogar ligado: cada um com o seu aparelho e o seu save; só os pacotes do core viajam\n");
        Netplay::Start(address, game, option("ranga_online_nome"), 0, hooks, Utf8(title));
        return;
    }
    hooks.stateSize = [] { return g.core.serializeSize(); };
    hooks.saveState = [](void* data, size_t size) { return g.core.serialize(data, size); };
    hooks.stateLoads = StateLoads;
    hooks.loadState = [](const void* data, size_t size) {
        bool loaded = g.core.unserialize(data, size);
        // The PS1's core sets the sound right before it reads its schedule, and that first runs what was left to run of
        // the schedule it had before: one sample of the CD's sound gone or not, depending on where each PC was, and the
        // console's clock a few cycles away from the host's (Crash Team Racing, same frame every time). Loaded twice,
        // what the second load finds is the same on every PC.
        static const bool once = std::getenv("RANGA_ONLINE_TESTE_UMA_CARGA") != nullptr;
        if (loaded && g_multitapKind == Multitap::Ps1 && !once) loaded = g.core.unserialize(data, size);
        // A counter of the NES's core is one behind on a PC that just sat down until a frame runs after a load: nothing in
        // the game, but the check saw it and asked for the state again. This frame is thrown away by the second load.
        if (loaded && g_firstLoadRuns) {
            g_firstLoadRuns = false;
            g.core.run();
            loaded = g.core.unserialize(data, size);
        }
        if (loaded) Achievements::Reset();
        if (loaded) g_scriptLoaded = true;
        if (loaded && g_gbLink) GameBoy2SaveCheck();
        return loaded;
    };
    if (g_gbLink) {
        // The Game Boy link cable: the table shares one core with both Game Boys. Player 2 sees and hears the second,
        // and sends their own save for the host to put in it; the host puts it in and both Game Boys start again, as
        // when the cable goes in before switching them on. A third or fourth player watches both.
        // The DS's wireless goes the same way (g_dsDual), up to 4 players: each has their own DS, and the host turns
        // on one more DS when a player sits (only the DS of who is playing run: 4 DS fill a PC's frame).
        hooks.seated = [](int slot) {
            if (slot == 0) return;
            if (g_dsDual) {
                g.options["rangads2_tela"] = slot <= 3 ? std::to_string(slot + 1) : "ambos";
            } else {
                g.options["tgbdual_single_screen_mp"] = slot == 1 ? "player 2 only" : "both players";
                g.options["tgbdual_audio_output"] = slot == 1 ? "Game Boy #2" : "Both (mixed)";
            }
            g.optionsChanged = true;
            if (!LinkSeat(slot)) return;
            const auto save = ReadFile(g_sramPath);
            Netplay::SendBlob(kBlobGameBoy2Save, save.data(), save.size());
            Log("[online] %s: save do jogador %d enviado ao anfitrião (%zu bytes)\n", g_dsDual ? "sem fio do DS" : "cabo do Game Boy",
                slot + 1, save.size());
        };
        hooks.blob = [](int from, uint8_t kind, const void* data, size_t size) {
            if (kind != kBlobGameBoy2Save || !LinkSeat(from) || !Netplay::Hosting()) return;
            if (g_dsDual) {
                // One more DS for this player (the core reads it on the reset below); never fewer.
                const auto current = g.options.find("rangads2_aparelhos");
                const int count = current != g.options.end() ? std::atoi(current->second.c_str()) : 2;
                g.options["rangads2_aparelhos"] = std::to_string(std::max(count, from + 1));
            }
            const size_t room = g.core.memorySize(LinkSaveId(from));
            void* memory = g.core.memoryData(LinkSaveId(from));
            if (room != 0 && memory != nullptr && size != 0) std::memcpy(memory, data, std::min(room, size));
            // A DS game with no save (or a homebrew) still restarts: the new DS has to start with the others.
            if ((room == 0 || memory == nullptr) && !g_dsDual) {
                Log("[online] cabo do Game Boy: o core não tem o save do aparelho 2\n");
                return;
            }
            g.core.reset();
            Netplay::Resync();
            Log("[online] %s: save do jogador %d no aparelho %d (%zu bytes); todos reiniciaram\n", g_dsDual ? "sem fio do DS" : "cabo do Game Boy",
                from + 1, from + 1, size);
            ShowMessage(g_dsDual ? L"Sem fio ligado: o DS " + std::to_wstring(from + 1) + L" entrou com o save do jogador " +
                                       std::to_wstring(from + 1) + L" e todos reiniciaram"
                                 : L"Cabo ligado: o save do jogador 2 entrou no Game Boy 2 e os dois reiniciaram", 240);
        };
        game += g_dsDual ? "+dois" : "+cabo";
    }
    if (g_ps2) {
        // The PS2's state holds the picture the graphics card drew, a few pixels apart from PC to PC while the games
        // run the same: the checks compare the PS2's memory (the core's RAM, 32 MB plus the scratchpad).
        hooks.checkData = [](size_t* size) -> const void* {
            *size = g.core.memorySize != nullptr ? g.core.memorySize(RETRO_MEMORY_SYSTEM_RAM) : 0;
            return *size != 0 && g.core.memoryData != nullptr ? g.core.memoryData(RETRO_MEMORY_SYSTEM_RAM) : nullptr;
        };
        // The memory cards go in the states (the core's pcsx2_netplay_memcards): whoever joins plays with the host's
        // cards, in memory only, so a game that reads or writes its save does the same on every PC, and nobody's own
        // cards change. Every player starts as a host; the seat decides.
        g.options["pcsx2_netplay_memcards"] = "host";
        g.optionsChanged = true;
        // What only changes the picture, the sound's device or this PC's own files stays each player's; the rest (the
        // processor's speed, the VU and FPU accuracy, the cheats switch, the controls' dead zones and sensitivity, which
        // the core applies to the buttons that come over the network) is the host's. The BIOS and the cheats file
        // cannot change with the game running: a difference is said on screen.
        hooks.sharedOptions = [] {
            std::vector<std::pair<std::string, std::string>> options;
            for (const auto& [key, value] : g.options) if (!Ps2OwnOption(key)) options.emplace_back(key, value);
            if (const auto bios = g.options.find("pcsx2_bios"); bios != g.options.end()) options.emplace_back("ranga:bios", bios->second);
            options.emplace_back("ranga:cheats", std::to_string(g_ps2Cheats));
            return options;
        };
        hooks.takeOptions = [](const std::vector<std::pair<std::string, std::string>>& options) {
            std::vector<std::wstring> restart;
            for (const auto& [key, value] : options) {
                if (key == "ranga:bios") {
                    const auto bios = g.options.find("pcsx2_bios");
                    if (bios != g.options.end() && bios->second != value) {
                        Log("[online] BIOS diferente da do anfitrião: %s aqui, %s lá\n", bios->second.c_str(), value.c_str());
                        restart.push_back(L"BIOS (o anfitrião usa " + Wide(value) + L")");
                    }
                } else if (key == "ranga:cheats" && value != std::to_string(g_ps2Cheats)) {
                    Log("[online] cheats ou tela larga diferentes dos do anfitrião\n");
                    restart.push_back(L"tela larga e cheats");
                }
            }
            TakeHostOptions(options, Ps2OwnOption, restart);
            SayRestartOptions(restart);
        };
        hooks.seated = [](int slot) {
            if (slot == 0) return;
            g.options["pcsx2_netplay_memcards"] = "guest";
            g.optionsChanged = true;
            Log("[online] cartão de memória: o do anfitrião, só na memória (o seu fica como está)\n");
        };
    }
    std::wstring coreFile = corePath.substr(corePath.find_last_of(L"\\/") + 1);
    for (auto& character : coreFile) character = static_cast<wchar_t>(towlower(character));
    // Gambatte's state carries what it found in its own memory where the game writes nothing (the palette of an old Game
    // Boy, the banks of cartridge chips the game does not have): a few bytes, different on every PC, which had a table
    // whose games were the same send the state again every few seconds, a hiccup each time. The checks compare the
    // Game Boy's memory.
    if (coreFile.rfind(L"gambatte", 0) == 0) {
        hooks.checkData = [](size_t* size) -> const void* {
            static std::vector<uint8_t> memory;
            memory.clear();
            for (const unsigned kind : {RETRO_MEMORY_SYSTEM_RAM, RETRO_MEMORY_VIDEO_RAM}) {
                const auto* data = static_cast<const uint8_t*>(g.core.memoryData != nullptr ? g.core.memoryData(kind) : nullptr);
                if (data != nullptr) memory.insert(memory.end(), data, data + g.core.memorySize(kind));
            }
            *size = memory.size();
            return memory.data();
        };
    }
    if (coreFile.rfind(L"dolphin", 0) == 0) {
        // Dolphin's state also holds what the graphics card drew and the GPU's queues, which differ from PC to PC while
        // the games run the same: the checks compare the console's main memory (MEM1, 24 MB).
        hooks.checkData = [](size_t* size) -> const void* {
            *size = g.core.memorySize != nullptr ? g.core.memorySize(RETRO_MEMORY_SYSTEM_RAM) : 0;
            return *size != 0 && g.core.memoryData != nullptr ? g.core.memoryData(RETRO_MEMORY_SYSTEM_RAM) : nullptr;
        };
        // Everything that changes how the game runs is the host's, the kind of controller in the ports too (a Wiimote
        // with its Nunchuk on one PC and lying down on the other is another game): Wii and GameCube alike.
        hooks.sharedOptions = [] {
            std::vector<std::pair<std::string, std::string>> options;
            for (const auto& [key, value] : g.options) if (!DolphinOwnOption(key)) options.emplace_back(key, value);
            options.emplace_back("ranga:aparelho", std::to_string(g_portDevice));
            return options;
        };
        hooks.takeOptions = [](const std::vector<std::pair<std::string, std::string>>& options) {
            std::vector<std::wstring> restart;
            for (const auto& [key, value] : options) {
                if (key != "ranga:aparelho") continue;
                const unsigned device = static_cast<unsigned>(std::strtoul(value.c_str(), nullptr, 10));
                if (device == g_portDevice) continue;
                Log("[online] controle do anfitrião: %u (aqui era %u)\n", device, g_portDevice);
                g_portDevice = device;
                PlugControllers();
            }
            TakeHostOptions(options, DolphinOwnOption, restart, DolphinRestartOption);
            SayRestartOptions(restart);
        };
        hooks.sharedFiles = DolphinSharedSaves;
        hooks.takeFiles = DolphinTakeHostSaves;
    }
    // The DS's touch screen and the Wiimote aimed with the mouse: each player's mouse travels with their buttons, at a
    // table of its own (an older Ranga, which sends no mouse, would read these as broken messages).
    if (coreFile.rfind(L"dolphin", 0) == 0 || coreFile.rfind(L"melonds", 0) == 0) {
        hooks.pointer = true;
        g_netPointer = true;
        game += "+ponteiro";
    }
    // The multitap is part of the console: the whole table plays with the host's.
    if (g_multitapKind != Multitap::None) {
        hooks.sharedOptions = [] { return std::vector<std::pair<std::string, std::string>>{{"ranga:multitap", g_multitap}}; };
        hooks.takeOptions = [](const std::vector<std::pair<std::string, std::string>>& options) {
            for (const auto& [key, value] : options) {
                if (key != "ranga:multitap" || value == g_multitap) continue;
                Log("[online] multitap do anfitrião: %s (aqui era %s)\n", value.empty() ? "desligado" : value.c_str(), g_multitap.empty() ? "desligado" : g_multitap.c_str());
                g_multitap = value;
                for (const auto& [option, setting] : MultitapOptions()) g.options[option] = setting;
                g.optionsChanged = true;
                PlugControllers();
                // The core takes an option on its next frame, and plugging the multitap in restarts the talk with the
                // controllers: done after the host's state (which comes right behind), the game parted there and asked
                // for the state again (3 tables in 3). This frame is thrown away: the state replaces it.
                g.core.run();
            }
        };
    }
    // Players 3 and 4 need their ports too.
    PlugControllers();
    Netplay::Start(address, game, option("ranga_online_nome"), delay, hooks, Utf8(title));
}

int RetroMain(int argc, wchar_t** argv) {
    QueryPerformanceFrequency(&g_counterRate);
    QueryPerformanceCounter(&g_startedAt);
    std::wstring corePath, romPath, title = L"jogo", optionsPath, systemDir, saveDir;
    // --option key=value: a core option for this run only, over the options file and never written to it (Ranga
    // passes its own room's local address this way when the room runs on this PC).
    std::vector<std::pair<std::string, std::string>> runOptions;
    bool fullscreen = false;
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        const bool hasValue = i + 1 < argc;
        if (arg == L"--core" && hasValue) corePath = argv[++i];
        else if (arg == L"--rom" && hasValue) romPath = argv[++i];
        else if (arg == L"--title" && hasValue) title = argv[++i];
        else if (arg == L"--system" && hasValue) systemDir = argv[++i];
        else if (arg == L"--saves" && hasValue) saveDir = argv[++i];
        else if (arg == L"--options" && hasValue) optionsPath = argv[++i];
        else if (arg == L"--controls" && hasValue) ReadControls(argv[++i]);
        else if (arg == L"--device" && hasValue) g_portDevice = static_cast<unsigned>(_wtoi(argv[++i]));
        else if (arg == L"--quality" && hasValue) {
            const std::wstring level = argv[++i];
            g_quality = level == L"ruim" ? 0 : level == L"fraco" ? 1 : level == L"otimo" ? 3 : 2;
        }
        else if (arg == L"--fullscreen") fullscreen = true;
        else if (arg == L"--no-game") romPath = L"<sem jogo>";
        else if (arg == L"--gpu" && hasValue) g_preferVulkan = std::wstring(argv[++i]) != L"opengl";
        else if (arg == L"--option" && hasValue) {
            const std::string pair = Utf8(argv[++i]);
            if (const size_t equals = pair.find('='); equals != std::string::npos && equals > 0)
                runOptions.emplace_back(pair.substr(0, equals), pair.substr(equals + 1));
        }
    }
    const bool noGame = romPath == L"<sem jogo>";
    if (corePath.empty() || romPath.empty()) {
        Log("uso: ranga_retro --core <core.dll> --rom <jogo> [--title t] [--system pasta] [--saves pasta] [--options arquivo] [--fullscreen]\n");
        return 2;
    }
    if (saveDir.empty()) saveDir = noGame ? L"." : romPath.substr(0, romPath.find_last_of(L"\\/"));
    if (systemDir.empty()) systemDir = saveDir;
    CreateDirectoryW(saveDir.c_str(), nullptr);
    {
        // Where a crash is written down (Queda.hpp): the game's logs folder beside its saves, as Ranga lays them out.
        std::wstring logs = saveDir.substr(0, saveDir.find_last_of(L"\\/")) + L"\\logs";
        if (GetFileAttributesW(logs.c_str()) == INVALID_FILE_ATTRIBUTES) logs = saveDir;
        Ranga::Retro::InstallCrashCapture(logs);
    }
    // The game runs ahead of whatever else is open (browser, chat, updaters): above normal, not high, which would get
    // in the way of the sound and input drivers. Windows 11 also slows down and coarsens the timer of a program it
    // judges to be in the background; a game is told apart from that here, so a covered or unfocused window keeps pace.
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    {
        PROCESS_POWER_THROTTLING_STATE power{};
        power.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        power.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
        power.StateMask = 0;
        // Looked up by name: the headers only declare it for Windows 8 and later. 4 is ProcessPowerThrottling.
        using Setter = BOOL(WINAPI*)(HANDLE, int, void*, DWORD);
        const auto set = reinterpret_cast<Setter>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation")));
        if (set != nullptr && !set(GetCurrentProcess(), 4, &power, sizeof(power))) {
            // Windows 10 knows only the first of the two.
            power.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
            set(GetCurrentProcess(), 4, &power, sizeof(power));
        }
    }
    g.systemDir = Utf8(systemDir);
    g.saveDir = Utf8(saveDir);
    // A table that ended in a crash left the host's saves in place of this player's: theirs come back first.
    DolphinRestoreOwnSaves();
    ApplyCoreDefaults(corePath, systemDir);
    {
        std::wstring coreName = corePath.substr(corePath.find_last_of(L"\\/") + 1);
        for (auto& character : coreName) character = static_cast<wchar_t>(towlower(character));
        g_xemuPorts = coreName.rfind(L"xemu", 0) == 0;
        // The PS2's own menu (no game) is drawn at 2x whatever the Qualidade: at 4x the BIOS's intro came out with a shrunk
        // copy of the picture in a corner and a blown-out glow, at 1x its menu froze on a grey panel; 2x shows both right
        // (OpenGL, 02/12/2026). Native Scaling did not help, and the software renderer ran the intro at 18-24 fps. The
        // games keep the Qualidade's size.
        if (noGame && coreName.rfind(L"pcsx2", 0) == 0) g.overrides["pcsx2_upscale_multiplier"] = "2x";
    }
    if (!optionsPath.empty()) ReadOptionsFile(optionsPath);
    g.optionsPath = optionsPath;
    for (const auto& [key, value] : runOptions) {
        g.overrides[key] = value;
        Log("[retro] só nesta partida: %s = %s\n", key.c_str(), value.c_str());
    }
    // The PS2: the core's cheats carry the widescreen code (Ranga's default, the game's page can turn it off) and the
    // player's own codes, both put in place by ComposePs2Cheats; with neither for a game, there is no file to load.
    {
        std::wstring coreName = corePath.substr(corePath.find_last_of(L"\\/") + 1);
        for (auto& character : coreName) character = static_cast<wchar_t>(towlower(character));
        if (coreName.rfind(L"pcsx2", 0) == 0) {
            g_ps2 = true;
            // PCSX2 draws with OpenGL: with its Vulkan renderer Medal of Honor: Vanguard froze for good in the plane
            // before the first jump (picture still, sound going) at any resolution, MTVU on or off; OpenGL and the
            // software renderer play through it (unattended test, 20/11/2026). Need for Speed: Underground 2 is the
            // exception: its garage kept the driver's OpenGL busy past the frame's time (33 to 38 fps, 54 with Vulkan,
            // 15/12/2026). Only games slow with OpenGL and played through with Vulkan go in the list; the disc's number
            // is known from the game's second opening on (CoreLog). The player's own choice goes before all.
            if (g.overrides.find("pcsx2_renderer") == g.overrides.end()) {
                static const char* const vulkan[] = {"SLUS-21065"};
                const auto game = g.overrides.find("ranga_ps2_jogo");
                const bool better = !noGame && g_preferVulkan && game != g.overrides.end() &&
                                    std::find(std::begin(vulkan), std::end(vulkan), game->second) != std::end(vulkan) &&
                                    g.overrides.find("ranga_ps2_sem_vulkan") == g.overrides.end() && RetroVulkan::Available();
                g_ps2VulkanByRanga = better;
                g.overrides["pcsx2_renderer"] = better ? "Vulkan" : "OpenGL";
                Log("[retro] PS2 desenhado com %s\n", better ? "Vulkan (este jogo é lento no OpenGL)" : "OpenGL");
            }
            // Ranga's own BIOS (retro.rc), in the PS2's BIOS folder before the core lists that folder, and the one a
            // game uses unless the player picked another that is there: no player needs their console's BIOS.
            const std::wstring folder = Wide(g.systemDir) + L"\\pcsx2\\bios";
            CreateDirectoryW((Wide(g.systemDir) + L"\\pcsx2").c_str(), nullptr);
            CreateDirectoryW(folder.c_str(), nullptr);
            PutOwnFile(L"RANGA_BIOS_PS2", folder + L"\\ranga-bios-ps2.bin");
            {
                const auto chosen = g.overrides.find("pcsx2_bios");
                const bool keep = chosen != g.overrides.end() && !chosen->second.empty() &&
                                  GetFileAttributesW((folder + L"\\" + Wide(chosen->second)).c_str()) != INVALID_FILE_ATTRIBUTES;
                if (!keep) g.overrides["pcsx2_bios"] = "ranga-bios-ps2.bin";
                Log("[retro] BIOS do PS2: %s\n", g.overrides["pcsx2_bios"].c_str());
            }
            const auto wide = g.overrides.find("pcsx2_widescreen_hint");
            g_ps2Widescreen = wide != g.overrides.end() && wide->second.rfind("enabled", 0) == 0;
            g.overrides["pcsx2_enable_cheats"] = "enabled";
            // The processor speed a 60 FPS code asked for last time (see CoreLog), while the 60 FPS is on and the
            // player has not picked a speed.
            const auto fps = g.overrides.find("pcsx2_uncapped_framerate_hint");
            const auto ee = g.overrides.find("pcsx2_ee_cycle_rate"), asked = g.overrides.find("ranga_ps2_ee");
            const bool chosen = ee != g.overrides.end() && ee->second != "auto";
            if (fps != g.overrides.end() && fps->second != "disabled" && fps->second != "auto" && asked != g.overrides.end() && !chosen) {
                g.overrides["pcsx2_ee_cycle_rate"] = asked->second;
                Log("[retro] 60 FPS: processador do PS2 a %s, como o código pediu\n", asked->second.c_str());
            }
        }
    }
    {
        const auto pick = [](const char* key, std::initializer_list<const char*> names) {
            const auto found = g.overrides.find(key);
            int index = 0;
            for (const char* name : names) {
                if (found != g.overrides.end() && found->second == name) return index;
                ++index;
            }
            return 0;
        };
        g_screenFilter = pick("ranga_filtro", {"nitido", "suave", "crt", "pixel"});
        g_screenScale = pick("ranga_escala", {"preencher", "inteira", "esticar"});
        {
            std::wstring file = corePath.substr(corePath.find_last_of(L"\\/") + 1);
            for (auto& character : file) character = static_cast<wchar_t>(towlower(character));
            g_multitapKind = MultitapOf(file);
            g_firstLoadRuns = file.rfind(L"mesen", 0) == 0;
            if (const auto chosen = g.overrides.find("ranga_multitap"); chosen != g.overrides.end() && chosen->second != "auto") g_multitap = chosen->second;
            // Off, the core's own option stays as the player may have set it in the game's menu.
            if (g_multitapKind != Multitap::None && !g_multitap.empty()) {
                for (const auto& [option, setting] : MultitapOptions()) g.overrides[option] = setting;
                Log("[retro] multitap: %s\n", g_multitap.c_str());
            }
        }
        // The Wii's controller (only when the launcher asked for a Wiimote): with the Nunchuk unless the player picked
        // another, since Galaxy, RE4, Metroid and most others ask for it and the sideways games take it too.
        if (g_portDevice != RETRO_DEVICE_JOYPAD) {
            static const unsigned kWiimotes[] = {769, 513, 1025, 1};
            if (const int kind = pick("ranga_wiimote", {"nunchuk", "deitado", "classico", "empe"}); kind > 0 || g.overrides.count("ranga_wiimote") != 0)
                g_portDevice = kWiimotes[kind];
            // Aiming with the mouse: the Wiimote's pointer right under the cursor. Measured on Mario Galaxy's file
            // screen (03/12/2026): with Dolphin's own values it landed 1.3 times farther from the centre and a quarter
            // of the screen too low; these put the fingertip on the cursor. The sensor bar stays where it is (below):
            // the console's setting, read when the game starts, so a table whose PCs differ in it goes apart (tested).
            // A value the player picked stays.
            if (const auto mode = g.overrides.find("dolphin_ir_mode"); mode != g.overrides.end() && mode->second == "2") {
                for (const auto& [key, value] : {std::pair<const char*, const char*>{"dolphin_ir_yaw", "19"}, {"dolphin_ir_pitch", "19"},
                                                 {"dolphin_ir_offset", "18"}}) {
                    const auto found = g.overrides.find(key);
                    if (found == g.overrides.end() || found->second == "auto") g.overrides[key] = value;
                }
            }
        }
    }
    // Online play needs a game that runs the same on every PC from the same buttons: the cores' threads that run beside
    // the emulated CPU (Dolphin's dual core, PCSX2's VU1 thread) make it depend on each PC's timing, so they go off.
    if (const auto online = g.overrides.find("ranga_online"); online != g.overrides.end() && online->second == "ligado") {
        std::wstring coreName = corePath.substr(corePath.find_last_of(L"\\/") + 1);
        for (auto& character : coreName) character = static_cast<wchar_t>(towlower(character));
        if (coreName.rfind(L"dolphin", 0) == 0) g.overrides["dolphin_main_cpu_thread"] = "disabled";
        if (coreName.rfind(L"pcsx2", 0) == 0) g.overrides["pcsx2_mtvu"] = "disabled";
    }
    // "Jogar ligado" (ranga_ligado = sim, with the online on): two handhelds linked as by their cable or wireless. The
    // Game Boy's goes to TGB Dual, both Game Boys in one core at a shared table (player 1 the first, player 2 the
    // second); the GBA's to gpSP, whose wireless adapter and cable travel as packets between each player's own GBA. The
    // DS's core has its wireless built in. Each core sits beside the usual one in cores.
    if (const auto linked = g.overrides.find("ranga_ligado"); linked != g.overrides.end() && linked->second == "sim") {
        const auto online = g.overrides.find("ranga_online");
        std::wstring coreName = corePath.substr(corePath.find_last_of(L"\\/") + 1);
        for (auto& character : coreName) character = static_cast<wchar_t>(towlower(character));
        const std::wstring folder = corePath.substr(0, corePath.find_last_of(L"\\/") + 1);
        std::wstring linkCore;
        if (coreName.rfind(L"gambatte", 0) == 0) linkCore = L"tgbdual_libretro.dll";
        else if (coreName.rfind(L"mgba", 0) == 0) linkCore = L"gpsp_libretro.dll";
        // The DS: two DS in one core at a shared table, so the wireless holds over the internet. Without that core, the
        // DS's own wireless between each player's DS (melonDS DS's packets), which only holds on the same network.
        else if (coreName.rfind(L"melondsds", 0) == 0 && GetFileAttributesW((folder + L"melondsdois_libretro.dll").c_str()) != INVALID_FILE_ATTRIBUTES)
            linkCore = L"melondsdois_libretro.dll";
        if (online == g.overrides.end() || online->second != "ligado") {
            Log("[retro] jogar ligado pede o online ligado; jogando sozinho\n");
        } else if (!linkCore.empty() && GetFileAttributesW((folder + linkCore).c_str()) == INVALID_FILE_ATTRIBUTES) {
            Log("[retro] jogar ligado: falta o core %s; jogando sozinho\n", Utf8(linkCore).c_str());
        } else if (!linkCore.empty()) {
            corePath = folder + linkCore;
            Log("[retro] jogar ligado: core %s\n", Utf8(linkCore).c_str());
            if (linkCore[0] == L't') {
                g_gbLink = true;
                g.overrides["tgbdual_gblink_enable"] = "enabled";
                // Each player sees and hears their own Game Boy, as on the real ones (StartOnline: player 2's seat).
                g.overrides["tgbdual_single_screen_mp"] = "player 1 only";
                g.overrides["tgbdual_audio_output"] = "Game Boy #1";
            } else if (linkCore[0] == L'm') {
                g_gbLink = true;
                g_dsDual = true;
                // Each player sees and hears their own DS (StartOnline: the other seats). Two DS to start; one more
                // for each player who sits, up to 4.
                g.overrides["rangads2_tela"] = "1";
                g.overrides["rangads2_aparelhos"] = "2";
            }
        }
    }
    // The DS's MAC address (melonDS DS), for the online of the games (Nintendo WFC through Kaeru/Wiimmfi). With no
    // firmware of a real DS, every PC would come out with the same one (00:09:BF:11:22:33), and the server tells the
    // players apart by it; so each PC gets its own, drawn once (in the system folder, beside the WFC settings). Some
    // games (Pokémon) refuse a save made with another MAC, so each game keeps the one its save was made with: a save
    // from before this (made with the firmware's) stays with the firmware's. At a table every PC runs the same DS, so
    // there the firmware's is kept.
    {
        std::wstring coreName = corePath.substr(corePath.find_last_of(L"\\/") + 1);
        for (auto& character : coreName) character = static_cast<wchar_t>(towlower(character));
        const auto online = g.overrides.find("ranga_online");
        const bool table = online != g.overrides.end() && online->second == "ligado";
        if (coreName.rfind(L"melondsds", 0) == 0 && !noGame && !table) {
            const auto readText = [](const std::wstring& path) {
                const auto bytes = ReadFile(path);
                std::string text(bytes.begin(), bytes.end());
                while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) text.pop_back();
                return text;
            };
            const auto validMac = [](const std::string& text) {
                if (text.size() != 17) return false;
                for (size_t i = 0; i < text.size(); ++i)
                    if (i % 3 == 2 ? text[i] != ':' : std::strchr("0123456789ABCDEFabcdef", text[i]) == nullptr) return false;
                return true;
            };
            const std::wstring pcFile = systemDir + L"\\melonDS DS\\ranga-mac.txt";
            std::string pcMac = readText(pcFile);
            if (!validMac(pcMac)) {
                // Nintendo's start (00:09:BF), as a real DS has; never the shared 11:22:33.
                std::random_device random;
                unsigned char tail[3];
                do {
                    for (auto& byte : tail) byte = static_cast<unsigned char>(random() & 0xFF);
                } while (tail[0] == 0x11 && tail[1] == 0x22 && tail[2] == 0x33);
                char text[18];
                std::snprintf(text, sizeof text, "00:09:BF:%02X:%02X:%02X", tail[0], tail[1], tail[2]);
                pcMac = text;
                CreateDirectoryW((systemDir + L"\\melonDS DS").c_str(), nullptr);
                WriteFile(pcFile, pcMac.data(), pcMac.size());
                Log("[retro] DS: MAC deste PC sorteado: %s\n", pcMac.c_str());
            }
            std::wstring romName = romPath.substr(romPath.find_last_of(L"\\/") + 1);
            romName = romName.substr(0, romName.find_last_of(L'.'));
            const std::wstring gameFile = saveDir + L"\\" + romName + L".mac";
            std::string gameMac = readText(gameFile);
            if (gameMac != "firmware" && !validMac(gameMac)) {
                // A save already there was made with the firmware's MAC.
                const bool oldSave = !ReadFile(saveDir + L"\\" + romName + L".srm").empty();
                gameMac = oldSave ? "firmware" : pcMac;
                WriteFile(gameFile, gameMac.data(), gameMac.size());
            }
            if (gameMac != "firmware") g.overrides["melonds_mac_address_mode"] = gameMac;
            Log("[retro] DS: MAC deste jogo: %s\n", gameMac == "firmware" ? "o do firmware (save de antes)" : gameMac.c_str());
        }
    }

    // Per-monitor DPI awareness, so the picture is not blurred by Windows' scaling (Windows 10 1703 and later).
    using SetAwareness = BOOL(WINAPI*)(HANDLE);
    if (auto set = reinterpret_cast<SetAwareness>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext"))))
        set(reinterpret_cast<HANDLE>(static_cast<intptr_t>(-4)));
    SDL_SetMainReady();
    // The window is Win32, not SDL's, so SDL is told to read pads regardless of focus; the game checks focus itself.
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    const double beforeSdl = SinceStart();
    if (SDL_Init(SDL_INIT_AUDIO) != 0) Log("[retro] SDL: %s\n", SDL_GetError());
    // Looking for pads through DirectInput takes about 300 ms on every start, and only old generic pads need it: the
    // DualSense and the Xbox pads come through HIDAPI, XInput and Raw Input. So the first look leaves DirectInput out,
    // and only when it finds no pad at all does a second look bring it in (unless SDL_DIRECTINPUT_ENABLED was set).
    const bool directInputChosen = std::getenv("SDL_DIRECTINPUT_ENABLED") != nullptr;
    if (!directInputChosen) SDL_SetHint("SDL_DIRECTINPUT_ENABLED", "0");
    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) Log("[retro] SDL: %s\n", SDL_GetError());
    // Or when Windows has more pads plugged in than were found: a generic one that only DirectInput reads is there
    // with an Xbox or PlayStation pad (PadsHid.hpp).
    if (!directInputChosen && SDL_NumJoysticks() < std::max(1, Ranga::HidGamepadCount())) {
        SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
        SDL_SetHint("SDL_DIRECTINPUT_ENABLED", "1");
        if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) Log("[retro] SDL: %s\n", SDL_GetError());
    }
    // The community list of generic pads, so a cheap USB pad works as a gamepad too (ControleDb.cpp).
    Log("[retro] controles conhecidos: %d da lista da comunidade\n", Ranga::AddKnownPads());
    OpenPads();

    const double beforeCore = SinceStart();
    if (!g.core.Load(corePath)) {
        Log("[retro] não deu para carregar o core %s\n", Utf8(corePath).c_str());
        return 3;
    }
    const double coreLoaded = SinceStart();
    Log("[retro] tempo: preparação até %.0f ms, controles e som (SDL) até %.0f ms, core carregado aos %.0f ms\n", beforeSdl, beforeCore, coreLoaded);
    // The order RetroArch uses: some cores (Mesen) make what keeps the other callbacks only in retro_init.
    g.core.setEnvironment(Environment);
    g.core.init();
    g.core.setVideo(VideoRefresh);
    g.core.setAudio(AudioSample);
    g.core.setAudioBatch(AudioBatch);
    g.core.setInputPoll(InputPoll);
    g.core.setInputState(InputState);
    retro_system_info info{};
    g.core.getSystemInfo(&info);
    Log("[retro] core %s %s\n", info.library_name, info.library_version);
    // RANGA_RETRO_LIST_OPTIONS=1 logs every option the core declared, its value now and the values it accepts, so the
    // defaults Ranga sets for a core come from the core and not from a guess.
    if (std::getenv("RANGA_RETRO_LIST_OPTIONS") != nullptr) {
        for (const auto& key : g.optionOrder) {
            std::string accepted;
            for (const auto& [value, label] : g.optionInfo[key].values) accepted += (accepted.empty() ? "" : "|") + value;
            Log("[option] %s = %s  [%s]\n", key.c_str(), g.options[key].c_str(), accepted.c_str());
        }
    }

    // The PS2's network adaptor (pcsx2_dev9_eth, the "Rede do jogo" box on the game's page) is for the game's own online.
    // At a Ranga table it stays off: the PCs play one console in lockstep, and each reaching the internet on its own
    // would tell the game different things and split them apart.
    const auto ps2Option = [](const char* key) {
        const auto found = g.options.find(key);
        return found != g.options.end() ? found->second : std::string();
    };
    if (g_ps2 && !noGame && ps2Option("pcsx2_dev9_eth") == "enabled") {
        const auto table = g.overrides.find("ranga_online");
        if (table != g.overrides.end() && table->second == "ligado") {
            g.options["pcsx2_dev9_eth"] = "disabled";
            Log("[retro] PS2 na mesa online: adaptador de rede desligado nesta partida\n");
        }
    }
    // With the adaptor on, the PS2's network configuration (BWNETCNF, the adaptor with automatic IP) on the slot 1 card,
    // before the core opens it: an online game then finds one without the player going through another game's network
    // wizard. Only when the card has none; a card in use gets a copy first (Ps2Rede.cpp). ranga_ps2_rede_cartao =
    // disabled turns it off.
    if (g_ps2 && !noGame && ps2Option("pcsx2_dev9_eth") == "enabled") {
        const auto off = g.overrides.find("ranga_ps2_rede_cartao");
        if (off == g.overrides.end() || off->second != "disabled") {
            const auto option = ps2Option;
            const std::wstring pcsx2 = Wide(g.systemDir) + L"\\pcsx2";
            std::wstring card;
            if (option("pcsx2_shared_memory_cards") == "disabled") {
                // The core's per-game card: the content's name in the saves folder (main.c, VMManager.c).
                std::wstring name = romPath.substr(romPath.find_last_of(L"\\/") + 1);
                if (const size_t dot = name.find_last_of(L'.'); dot != std::wstring::npos) name.resize(dot);
                card = Wide(g.saveDir) + L"\\" + name + L".ps2";
            } else {
                CreateDirectoryW(pcsx2.c_str(), nullptr);
                CreateDirectoryW((pcsx2 + L"\\memcards").c_str(), nullptr);
                card = pcsx2 + L"\\memcards\\Mcd001.ps2";
            }
            const std::string bios = option("pcsx2_bios");
            Log("[retro] PS2, rede no cartão: %s\n", ps2rede::Preparar(card, bios.empty() ? L"" : pcsx2 + L"\\bios\\" + Wide(bios)).c_str());
        }
    }

    // A core that reads the file itself gets the path; otherwise it gets the bytes.
    const std::string romUtf8 = Utf8(romPath);
    std::vector<unsigned char> romData;
    retro_game_info game{romUtf8.c_str(), nullptr, 0, nullptr};
    const double beforeRead = SinceStart();
    if (!info.need_fullpath && !noGame) {
        romData = ReadFile(romPath);
        game.data = romData.data();
        game.size = romData.size();
    }
    const double romRead = SinceStart();
    // The window exists before the game loads, so a GPU context can be made on it right after.
    g_window = CreateGameWindow(title);
    // A core that never ran a game is not unloaded either: some crash in retro_deinit (Mupen64Plus) and some hang while
    // the DLL unloads at exit (Azahar), which left a process that could not be killed. The process ends right here.
    const auto endNow = [] {
        std::fflush(nullptr);
        TerminateProcess(GetCurrentProcess(), 4);
    };
    if (noGame && !g.supportsNoGame) {
        Log("[retro] este core não inicia sem jogo\n");
        endNow();
    }
    if (!g.core.loadGame(noGame ? nullptr : &game)) {
        Log("[retro] o core recusou o jogo %s\n", romUtf8.c_str());
        endNow();
    }
    // The core may have put its own last-chance handler in place of Ranga's while loading.
    Ranga::Retro::ReinstallCrashCapture();
    PlugControllers();
    g.core.getAvInfo(&g.av);
    Log("[retro] tempo: core carregado aos %.0f ms, jogo lido em %.0f ms (%s, %.1f MB), core abriu o jogo aos %.0f ms\n", coreLoaded,
        romRead - beforeRead, info.need_fullpath ? "o core lê sozinho" : "lido pelo Ranga", romData.size() / 1048576.0, SinceStart());
    Log("[retro] %ux%u, %.3f fps, som %.0f Hz\n", g.av.geometry.base_width, g.av.geometry.base_height, g.av.timing.fps, g.av.timing.sample_rate);

    std::wstring romName = noGame ? L"sem-jogo" : romPath.substr(romPath.find_last_of(L"\\/") + 1);
    romName = romName.substr(0, romName.find_last_of(L'.'));
    Saves saves{saveDir + L"\\" + romName + L".srm", saveDir + L"\\" + romName + L".state"};
    g_sramPath = saves.sram;
    saves.LoadSram();
    StartOnline(corePath, romPath, noGame, title);
    StartPing(noGame);
    if (!noGame) {
        // RetroAchievements, when the player signed in on Ranga's profile and the console has them.
        Achievements::Setup achievements;
        wchar_t program[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, program, MAX_PATH);
        achievements.programFolder = program;
        achievements.programFolder = achievements.programFolder.substr(0, achievements.programFolder.find_last_of(L"\\/"));
        if (const wchar_t* system = _wgetenv(L"RANGA_SISTEMA")) achievements.system = system;
        achievements.rom = romPath;
        achievements.data = romData.empty() ? nullptr : romData.data();
        achievements.size = romData.size();
        if (!saveDir.empty()) achievements.workspace = saveDir.substr(0, saveDir.find_last_of(L"\\/"));
        achievements.window = g_window;
        achievements.memoryData = [](unsigned id) { return g.core.memoryData(id); };
        achievements.memorySize = [](unsigned id) { return g.core.memorySize(id); };
        achievements.log = [](const char* text) { Log("%s", text); };
        Achievements::Start(achievements);
    }
    {
        // Friends and chat for the menu, with the session of Ranga's profile beside the program.
        wchar_t program[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, program, MAX_PATH);
        std::wstring folder = program;
        Social::Start(folder.substr(0, folder.find_last_of(L"\\/")), g_window);
    }

    Video video;
    GlVideo glVideo;
    if (g_coreDraws) {
        // The core's renderer owns the window's surface; a swapchain of Ranga's on it would fight it.
    } else if (g_hwActive && g_hwVulkan) {
        // Dolphin draws its picture to the size of the surface it is given, not to the frame it hands over: it gets a
        // hidden surface of its frame's size (02/12/2026, Mario Galaxy at 3x filled only two thirds of the screen).
        std::wstring coreFile = corePath.substr(corePath.find_last_of(L"\\/") + 1);
        for (auto& character : coreFile) character = static_cast<wchar_t>(towlower(character));
        const bool frameSizedSurface = coreFile.rfind(L"dolphin", 0) == 0;
        if (!RetroVulkan::Create(g_window, g_negotiation, Log, frameSizedSurface ? g.av.geometry.base_width : 0u,
                                 frameSizedSurface ? g.av.geometry.base_height : 0u)) {
            Log("[retro] Vulkan não iniciou; tente --gpu opengl\n");
            // Ranga's own choice: it does not choose it again for this game, which opens with OpenGL next time.
            if (g_ps2VulkanByRanga) PersistOption("ranga_ps2_sem_vulkan", "sim");
            return 5;
        }
        if (g_hw.context_reset != nullptr) g_hw.context_reset();
    } else if (g_hwActive) {
        if (!glVideo.Create(g_window, std::max(1u, g.av.geometry.max_width), std::max(1u, g.av.geometry.max_height))) {
            Log("[retro] OpenGL não iniciou\n");
            return 5;
        }
        if (g_hw.context_reset != nullptr) g_hw.context_reset();
    } else if (!video.Create(g_window)) {
        Log("[retro] Direct3D 11 não iniciou\n");
        return 5;
    }
    // What the game draws with, for the client: DLSS 5 (a Vulkan layer) is only offered for games that draw with Vulkan.
    if (!saveDir.empty()) {
        const std::wstring workspace = saveDir.substr(0, saveDir.find_last_of(L"\\/"));
        const char* api = g_coreDraws ? "proprio" : g_hwVulkan ? "vulkan" : g_hwActive ? "opengl" : "d3d11";
        if (FILE* file = _wfopen((workspace + L"\\video.txt").c_str(), L"wb")) {
            std::fputs(api, file);
            std::fclose(file);
        }
    }
    // RANGA_RETRO_ESCONDIDO=1: the window is never shown (the PS3's "Preparar o jogo", which only compiles the game's
    // code in the background while the player does something else).
    if (std::getenv("RANGA_RETRO_ESCONDIDO") == nullptr) {
        ShowWindow(g_window, SW_SHOWNORMAL);
        SetForegroundWindow(g_window);
        if (fullscreen) ToggleFullscreen();
    }
    // RANGA_RETRO_TEXT_TEST=1 opens the keyboard box once, before the game, and logs what was typed: the box tested
    // without a game that asks for text.
    if (std::getenv("RANGA_RETRO_TEXT_TEST") != nullptr) {
        char typed[256] = {};
        ranga_text_request request{"Apelido do Mii", "Teste da caixa de texto", "Eden", 10, 0, typed, sizeof(typed), 0};
        AskText(request);
        Log("[retro] teste do texto: aceito=%d texto=%s\n", request.accepted, typed);
    }
    Audio audio;
    audio.Open();

    // One core frame per refresh when the game's rate is the screen's (within 1%), so motion never judders; otherwise the
    // core runs on its own clock and the screen shows the latest frame.
    const double refresh = DisplayRefresh();
    double accumulator = 0;
    auto last = std::chrono::steady_clock::now();
    ULONGLONG lastSave = GetTickCount64(), fpsStart = lastSave;
    int fpsFrames = 0;
    std::wstring shownTitle;
    // RANGA_RETRO_QUIT_AFTER_MS ends the game by itself, as closing the window would, for automated tests.
    const char* quitAfter = std::getenv("RANGA_RETRO_QUIT_AFTER_MS");
    const ULONGLONG quitAt = quitAfter != nullptr ? GetTickCount64() + std::strtoull(quitAfter, nullptr, 10) : 0;
    // The game's turn: a frame played, shown and paced. Its own function so the menu and a window being dragged can keep
    // the game going at a table (g_turn).
    const auto turn = [&] {
        g_turning = true;
        struct Done { ~Done() { g_turning = false; } } done;
        if (g_resized) {
            if (!g_hwActive && !g_coreDraws) video.Resize();
            if (g_hwVulkan) RetroVulkan::Resize();
            g_resized = false;
        }
        // Minimized, a game played alone pauses. With friends it goes on (their games wait for this one's controls),
        // only with nothing drawn; alone at a table it pauses but still hears the table, so a friend who sits down
        // gets the game.
        const bool minimized = IsIconic(g_window) != 0;
        if (minimized && !OnlineNow()) {
            Netplay::Pump();
            Sleep(30);
            last = std::chrono::steady_clock::now();
            return;
        }

        const double fps = g.av.timing.fps > 0 ? g.av.timing.fps : 60.0;
        const bool locked = std::fabs(fps - refresh) / refresh < 0.01;
        const auto now = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double>(now - last).count();
        last = now;
        int frames = 1;
        if (!locked) {
            accumulator = std::min(accumulator + elapsed, 0.25);
            frames = static_cast<int>(accumulator * fps);
            accumulator -= frames / fps;
        }
        const auto runFrom = std::chrono::steady_clock::now();
        // Every present takes the next frame's fence, semaphore and command buffer, a repeated frame too (a 50 Hz game
        // on a 60 Hz screen repeats one in six): presenting again on the one still in flight stalled the core's next
        // frame, and PAL games and the PS2's PAL menu ran at about 30 FPS.
        if (g_hwVulkan && (frames > 0 || !g_coreDraws)) RetroVulkan::BeginFrame();
        Netplay::Pump();
        // Linked play: the core hears the line ended (it may say so on screen) and plays alone from there.
        if (g_netpacketOn && !Netplay::Active()) {
            g_netpacketOn = false;
            if (g_netpacket.stop != nullptr) g_netpacket.stop();
        }
        PingBar::Tick(Netplay::FriendPing());
        ApplyRumble();
        for (int i = 0; i < frames; ++i) {
            if (g_netpacketOn && g_netpacket.poll != nullptr) g_netpacket.poll();
            const bool table = Netplay::Lockstep() && !Netplay::WaitingForState();
            if (table) {
                Netplay::Send(LocalInput());
                Netplay::Pump();
                // Up to most of a refresh for them; a friend far behind is waited for with the loop going on (window,
                // sound), only the game holds.
                if (!Netplay::ReadyWithin(static_cast<int>(700.0 / refresh))) break;
            }
            if (g.frameTime.callback != nullptr) g.frameTime.callback(static_cast<retro_usec_t>(1000000.0 / fps));
            g.core.run();
            if (table) {
                Netplay::FrameDone();
                // What came while the frame ran, the pings above all: answered now, not a refresh later.
                Netplay::Pump();
            }
            Achievements::Frame();
            ++fpsFrames;
        }
        // The table, once the core can tell its state's size (StartOnline, PendingOnline); asked twice a second, since
        // a core may measure its whole state to answer.
        if (g_pendingOnline.on && GetTickCount64() >= g_pendingOnline.nextTry) {
            g_pendingOnline.nextTry = GetTickCount64() + 500;
            const PendingOnline pending = g_pendingOnline;
            StartOnline(pending.corePath, pending.romPath, false, pending.title);
        }
        // RANGA_RETRO_STATS=1 puts the sound's loudest sample, the device queue and where a loop's time goes (the
        // core's frames, presenting them) in the log every five seconds.
        static const bool stats = std::getenv("RANGA_RETRO_STATS") != nullptr;
        static int peak = 0, loops = 0, runs = 0;
        static double runSeconds = 0, presentSeconds = 0;
        static ULONGLONG statsAt = GetTickCount64();
        const auto presentFrom = std::chrono::steady_clock::now();
        if (stats) {
            runSeconds += std::chrono::duration<double>(presentFrom - runFrom).count();
            runs += frames;
            ++loops;
            for (const int16_t sample : g.audio) peak = std::max(peak, std::abs(static_cast<int>(sample)));
            if (GetTickCount64() - statsAt > 5000) {
                Log("[retro] som: pico %d, fila %u bytes; %d voltas, %d quadros do core: %.1f ms no core e %.1f ms na tela por volta\n",
                    peak, audio.Queued(), loops, runs, loops > 0 ? runSeconds * 1000 / loops : 0.0, loops > 0 ? presentSeconds * 1000 / loops : 0.0);
                int sets = 0, changes = 0;
                RetroVulkan::TakeStats(sets, changes);
                Log("[retro] imagem: %d quadros novos e %d repetidos do core, %d imagens entregues (%d trocas de imagem), %ux%u\n",
                    g_statsFrames, g_statsDupes, sets, changes, g_hwFrameWidth, g_hwFrameHeight);
                g_statsFrames = g_statsDupes = 0;
                peak = loops = runs = 0;
                runSeconds = presentSeconds = 0;
                statsAt = GetTickCount64();
            }
        }
        SyncCursor();
        audio.Push(g.audio, g.av.timing.sample_rate);
        g.audio.clear();
        const float aspect = g_forcedAspect > 0 ? g_forcedAspect : g.av.geometry.aspect_ratio > 0 ? g.av.geometry.aspect_ratio : 0;
        if (g_coreDraws) {
            // Nothing to present and no swapchain to wait on: the loop keeps the core's rate by the clock instead.
            static auto next = std::chrono::steady_clock::now();
            next += std::chrono::microseconds(static_cast<long long>(1000000.0 / fps));
            const auto behind = std::chrono::steady_clock::now();
            if (next < behind) next = behind;
            else Sleep(static_cast<DWORD>(std::chrono::duration_cast<std::chrono::milliseconds>(next - behind).count()));
        } else if (minimized) {
            if (g_hwVulkan) RetroVulkan::Skip();
        } else if (g_hwVulkan) {
            g.frameNew = false;
            RetroVulkan::Present(g_window, g_hwFrameWidth, g_hwFrameHeight, aspect);
            NoteCentredFrame(g_hwFrameWidth, g_hwFrameHeight, aspect);
        } else if (g_hwActive) {
            glVideo.Size(g.av.geometry.max_width, g.av.geometry.max_height);
            g.frameNew = false;
            glVideo.Present(g_hwFrameWidth, g_hwFrameHeight, aspect);
            NoteCentredFrame(g_hwFrameWidth, g_hwFrameHeight, aspect);
        } else {
            if (g.frameNew) {
                video.Upload(g.frame, g.frameWidth, g.frameHeight);
                g.frameNew = false;
                // RANGA_RETRO_SHOT=<file.bmp>: the core's frame written there every two seconds (the Vulkan path does
                // the same with the probe), so an unattended test sees the game.
                static const char* shot = std::getenv("RANGA_RETRO_SHOT");
                static ULONGLONG shotAt = 0;
                if (shot != nullptr && GetTickCount64() - shotAt > 2000) {
                    shotAt = GetTickCount64();
                    const uint32_t w = g.frameWidth, h = g.frameHeight, bytes = w * h * 4;
                    BITMAPFILEHEADER file{0x4D42, static_cast<DWORD>(sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) + bytes), 0, 0,
                                          sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER)};
                    BITMAPINFOHEADER info{sizeof(BITMAPINFOHEADER), static_cast<LONG>(w), -static_cast<LONG>(h), 1, 32, BI_RGB, bytes};
                    const std::string temp = std::string(shot) + ".tmp";
                    if (FILE* out = std::fopen(temp.c_str(), "wb")) {
                        std::fwrite(&file, sizeof(file), 1, out);
                        std::fwrite(&info, sizeof(info), 1, out);
                        std::fwrite(g.frame.data(), 1, bytes, out);
                        std::fclose(out);
                        MoveFileExA(temp.c_str(), shot, MOVEFILE_REPLACE_EXISTING);
                    }
                }
            }
            video.Draw(aspect, true);
        }
        if (stats) presentSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - presentFrom).count();
        // Locked to the screen, the swapchain's V-Sync is meant to hold one core frame per refresh. On a PC where it does
        // not wait (V-Sync forced off by the driver), a core that waits on the GPU kept the pace by itself, until a PS2
        // game's mission drew at 30 FPS: the frames with nothing new came back at once and the game ran at twice its
        // speed, the sound piling up. The clock holds the loop to the screen's rate; with V-Sync working it is already met.
        // Minimized, no screen holds the loop either.
        if (!g_coreDraws && (minimized || (locked && frames > 0))) PaceTo(refresh);

        const ULONGLONG tick = GetTickCount64();
        if (tick - lastSave > 10000) {
            saves.FlushSram();
            lastSave = tick;
        }
        if (tick - fpsStart >= 1000) {
            // A core drawing by itself shows frames at its own pace; its count is the one that means anything, and a
            // core that reports none (Xenia counts no frames) gets no number rather than Ranga's loop rate.
            const double measured = g_coreDraws ? g_coreFps : fpsFrames * 1000.0 / static_cast<double>(tick - fpsStart);
            fpsFrames = 0;
            fpsStart = tick;
            wchar_t text[64] = L"";
            if (measured >= 0) std::swprintf(text, 64, L" | %.0f FPS", measured);
            // RANGA_RETRO_FPS_LOG=1: the same number in the log every second, for a test that measures a game.
            static const bool fpsLog = std::getenv("RANGA_RETRO_FPS_LOG") != nullptr;
            if (fpsLog && measured >= 0) Log("[retro] fps %.1f aos %llu s\n", measured, static_cast<unsigned long long>((tick - g_started) / 1000));
            std::wstring next = L"Ranga Emu - " + title + text;
            if (const std::wstring online = Netplay::Status(); !online.empty()) next += L" | " + online;
            if (tick < g.messageUntil) next += L" | " + g.message;
            if (next != shownTitle) SetWindowTextW(g_window, (shownTitle = next).c_str());
        }
    };
    g_turn = turn;
    while (g_running) {
        if (quitAt != 0 && GetTickCount64() >= quitAt) g_running = false;
        StopTurnTimer();
        // At most one WM_PAINT a turn: a core's own window that repaints itself on every paint (Xenia's) would otherwise
        // keep this loop in the message queue for good, since Windows hands out WM_PAINT whenever the queue is empty.
        MSG message;
        Achievements::Idle();
        Social::Idle();
        for (int pending = 0; pending < 256 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++pending) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
            if (message.message == WM_PAINT) break;
        }
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_CONTROLLERDEVICEADDED) OpenPads();
            else if (event.type == SDL_CONTROLLERDEVICEREMOVED) ClosePad(event.cdevice.which);
        }
        // The gamepad's PS/Guide button opens the menu too.
        static bool guideHeld = false;
        bool guide = false;
        for (auto* pad : g_pads) guide |= pad != nullptr && SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_GUIDE) != 0;
        if (guide && !guideHeld && GetForegroundWindow() == g_window) g_hotkey = VK_ESCAPE;
        guideHeld = guide;
        if (g_hotkey == VK_ESCAPE) {
            g_hotkey = 0;
            const int slot = saves.slot;
            bool fullscreen = g_fullscreen;
            const int picked = ShowMenu(saves.slot, fullscreen);
            if (saves.slot != slot) ShowMessage(L"Posição do estado: " + std::to_wstring(saves.slot + 1), 0);
            if (fullscreen != g_fullscreen) ToggleFullscreen();
            const bool online = Netplay::Active();
            if ((picked == kSave || picked == kLoad) && online) ShowMessage(L"Online: estados ficam desligados enquanto joga com amigos", 0);
            else if (picked == kSave) saves.SaveState();
            else if (picked == kLoad) saves.LoadState();
            else if (picked == kReset && Netplay::Lockstep() && !Netplay::Hosting()) ShowMessage(L"Online: só o anfitrião reinicia o jogo", 0);
            else if (picked == kReset) {
                g.core.reset();
                Achievements::Reset();
                if (Netplay::Lockstep()) Netplay::Resync();
            }
            else if (picked == kQuit) g_running = false;
            // The pause leaves no catching up and no stale sound behind.
            if (!OnlineNow()) {
                audio.Clear();
                last = std::chrono::steady_clock::now();
                accumulator = 0;
            }
        }
        // F12: from this window's own messages, or asked of the keyboard itself while a core's window of its own (inside
        // this one) has the focus and takes the key's messages.
        {
            static bool f12Held = false;
            const bool f12 = (GetAsyncKeyState(VK_F12) & 0x8000) != 0;
            const HWND front = GetForegroundWindow();
            if (g_hotkey == VK_F12) SaveCapture();
            else if (f12 && !f12Held && front != g_window && IsChild(g_window, front)) SaveCapture();
            f12Held = f12;
        }
        if ((g_hotkey == VK_F5 || g_hotkey == VK_F7) && Netplay::Active()) ShowMessage(L"Online: estados ficam desligados enquanto joga com amigos", 0);
        else if (g_hotkey == VK_F5) saves.SaveState();
        else if (g_hotkey == VK_F7) saves.LoadState();
        g_hotkey = 0;
        turn();
    }
    g_turn = nullptr;
    saves.FlushSram();
    PingBar::Stop();
    if (g_netpacketOn && g_netpacket.stop != nullptr) g_netpacket.stop();
    g_netpacketOn = false;
    Netplay::Stop();
    Achievements::Stop();
    Social::Stop();
    // The context goes first, while the game is still loaded: SwanStation, told its context is lost, switches to its
    // software renderer, which needs the game's system still there.
    if (g_hwActive && g_hw.context_destroy != nullptr) g_hw.context_destroy();
    g.core.unloadGame();
    g.core.deinit();
    // A friend's own Wii/GameCube saves back in place, now that Dolphin has written its last.
    DolphinRestoreOwnSaves();
    // With DLSS 5 (ReShade's Vulkan layer and NVIDIA's DLSS) the device's teardown crashed in nvngx_dlssd.dll on
    // 14/11/2026, after everything was saved: the process ends here instead, as Windows frees all of it anyway.
    if (const char* layers = std::getenv("VK_INSTANCE_LAYERS"); g_hwVulkan && layers != nullptr && *layers != '\0') {
        Log("[retro] fim (DLSS 5: sem desmontar o Vulkan)\n");
        std::fflush(nullptr);
        TerminateProcess(GetCurrentProcess(), 0);
    }
    // A core that drew in the window by itself (the Switch's) leaves the heap it shares with this program broken now and
    // then as its network goes down (a room joined, 30/11/2026): SDL_Quit then crashed freeing the sound and the pads.
    // Its game is saved and the core gone: the process ends here, and Windows releases the pads and the sound.
    if (g_coreDraws) {
        for (int port = 0; port < kPorts; ++port)
            if (g_pads[port] != nullptr) SDL_GameControllerRumble(g_pads[port], 0, 0, 0);
        Log("[retro] fim\n");
        std::fflush(nullptr);
        TerminateProcess(GetCurrentProcess(), 0);
    }
    if (g_hwVulkan) RetroVulkan::Destroy(g_negotiation);
    for (auto* pad : g_pads) if (pad != nullptr) SDL_GameControllerClose(pad);
    SDL_Quit();
    Log("[retro] fim\n");
    // Eden's global destructors crashed (0xC0000005 freeing a null pointer) after this line on 2 runs in 3 on
    // 27/11/2026, old core too, and Ranga then showed "O jogo parou de repente" for a game closed by hand. The game
    // is saved and the core gone by now: the process ends here, and Windows frees the rest, as with DLSS 5 above.
    std::fflush(nullptr);
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}

// A window program: no console opens when it is run by hand, and the client hands it its log handles.
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) { return RetroMain(__argc, __wargv); }
