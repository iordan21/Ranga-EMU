#include "Netplay.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

#include "../net/RangaNet.hpp"
#include "miniz.h"

namespace Netplay {

namespace {

enum Message : uint8_t {
    kInput = RangaNet::kRelay, // u32 frame, input
    kState,                    // u32 frame, u8 present, 4 x u32 start, u16 n, n x (u32 frame, u8 slot, input), u32 size, packed state
    kCheck,                    // u32 frame, u32 crc
    kAgain,                    // (a player's state differs: slot 0 sends it again)
    kInputs,                   // u16 n, n x (u32 frame, input): a player's own controls again, for a newcomer
    kDelay,                    // u8 frames: the table's delay, from slot 0 (before its state, to a newcomer)
    kPing,                     // u32 stamp, from slot 0
    kPong,                     // u32 stamp: the ping answered
    kOptions,                  // u16 n, n x (str key, str value): the host's shared core options, before its state
    kPacket,                   // u8 to (0xFF everyone), the core's packet: linked play (Hooks::link)
    kBlob,                     // u8 kind, bytes: a player's own thing for the table (Hooks::blob)
    kFiles,                    // u32 size, packed bytes: the host's saves the game reads from disk, before its state (Hooks::sharedFiles)
};

// The automatic delay: ping once a second, the last few kept per player, and a new delay only after it held a while.
constexpr ULONGLONG kPingEvery = 1000, kDelaySettles = 3000;
constexpr size_t kPingSamples = 5;
constexpr int kMinDelay = 2, kMaxDelay = 10;

constexpr int kPlayers = RangaNet::kMaxPlayers;
constexpr uint32_t kCheckEvery = 300;
// Controls kept behind the frame running: a newcomer is handed these, and a state sent again can go back this far.
constexpr uint32_t kKeep = 600;

struct Frame {
    std::array<Input, kPlayers> input{};
    uint8_t have = 0;
};

struct Session {
    SOCKET socket = INVALID_SOCKET;
    Hooks hooks;
    std::string game, name;
    int slot = -1, delay = 4;
    std::vector<uint8_t> in, out;
    size_t outAt = 0;
    // The frame about to run, counted from when the table's game started.
    uint32_t frame = 0;
    // Whether this player has the table's state (slot 0 always has).
    bool synced = false;
    bool present[kPlayers] = {};
    // The first frame each player's controls are waited for, set once, when they sit: the frame they came in at plus the
    // delay of that moment, which is where they start sending. Worked out again with the delay of now, a delay that
    // went down right after someone sat had everyone waiting for a frame that person never sent, for good.
    uint32_t first[kPlayers] = {};
    std::string names[kPlayers];
    std::map<uint32_t, Frame> frames;
    // The next frame this player's own controls go out for.
    uint32_t nextSend = 0;
    std::map<uint32_t, uint32_t> hostChecks, ownChecks;
    ULONGLONG lastAgain = 0, waitingSince = 0, lastSync = 0;
    // The host's: friends who sat down and wait for a state (one bit each), and a state to be taken on the next frame
    // because this one's could not be loaded, after how many tries.
    uint8_t joining = 0;
    bool sendLater = false;
    int sendTries = 0;
    // A state that came and did not load (the core was still starting): asked again from this moment on.
    ULONGLONG askAgainAt = 0;
    Input current;
    // The automatic delay (slot 0 only): each friend's last pings, the delay they point to and since when.
    bool autoDelay = false;
    ULONGLONG lastPing = 0, candidateSince = 0;
    int candidate = 0, worstPing = -1;
    std::array<std::vector<int>, kPlayers> pings;
    // The line failed while its messages were being read (Flush): dropped once they are.
    bool broken = false;
};

Session* s = nullptr;
// A core in linked play reads the network from inside its own frame (netpacket's poll) and may send from what it
// reads: a Pump inside a Pump only sends, and leaves the messages to the one already reading them.
bool pumping = false;
const Input kNone{};

// Milliseconds that count one by one: GetTickCount64 moves 15 or 16 at a time, about a whole frame, which made a ping of
// 5 ms read as 0 or 16 and the table's delay go back and forth.
ULONGLONG Millis() {
    return static_cast<ULONGLONG>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

void Log(const char* text) {
    if (s != nullptr && s->hooks.log != nullptr) s->hooks.log("[online] %s\n", text);
}

void Say(const std::wstring& text) {
    if (s != nullptr && s->hooks.message != nullptr) s->hooks.message(text);
}

std::wstring Wide(const std::string& text) {
    if (text.empty()) return L"";
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

// The usual CRC-32, eight bytes at a time (slicing-by-8): the same numbers as one byte at a time, several times faster.
// The checks hash the whole state every 300 frames, about 20 MB for a DS and 40 MB for the two DS core, which byte by
// byte cost the game a few frames each time.
uint32_t Crc32(const uint8_t* data, size_t size) {
    static const auto table = [] {
        std::array<std::array<uint32_t, 256>, 8> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[0][i] = c;
        }
        for (uint32_t i = 0; i < 256; ++i)
            for (int s = 1; s < 8; ++s) t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 0xFF];
        return t;
    }();
    uint32_t crc = 0xFFFFFFFFu;
    size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        uint32_t low, high;
        std::memcpy(&low, data + i, 4);
        std::memcpy(&high, data + i + 4, 4);
        low ^= crc;
        crc = table[7][low & 0xFF] ^ table[6][(low >> 8) & 0xFF] ^ table[5][(low >> 16) & 0xFF] ^ table[4][low >> 24] ^
              table[3][high & 0xFF] ^ table[2][(high >> 8) & 0xFF] ^ table[1][(high >> 16) & 0xFF] ^ table[0][high >> 24];
    }
    for (; i < size; ++i) crc = table[0][(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

// A save state is mostly zeros (a console's memory early in a game): runs of them go as a count.
// Pieces: u32 zeros, u32 literal length, the literal bytes. What Ranga sent before 1.9.2, still read.
std::vector<uint8_t> PackZeros(const std::vector<uint8_t>& raw) {
    std::vector<uint8_t> out;
    out.reserve(raw.size() / 2);
    size_t at = 0;
    const auto put = [&](uint32_t v) { out.insert(out.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 4); };
    while (at < raw.size()) {
        size_t zeros = 0;
        while (at + zeros < raw.size() && raw[at + zeros] == 0) ++zeros;
        at += zeros;
        // The literal ends where 16 zeros in a row start.
        size_t literal = 0, run = 0;
        while (at + literal < raw.size()) {
            run = raw[at + literal] == 0 ? run + 1 : 0;
            ++literal;
            if (run == 16) { literal -= 16; break; }
        }
        put(static_cast<uint32_t>(zeros));
        put(static_cast<uint32_t>(literal));
        out.insert(out.end(), raw.begin() + static_cast<std::ptrdiff_t>(at), raw.begin() + static_cast<std::ptrdiff_t>(at + literal));
        at += literal;
    }
    return out;
}

// The state as zlib data (miniz, its fastest level) after kPacked: a PS2 state (68 MB with its memory cards, whose empty
// space is 0xFF, not zeros) went as 50 MB in runs of zeros and goes as about a quarter of it, for well under a second
// of the host's time. A run-of-zeros packing never starts with these bytes: its first count would be 826 million.
constexpr uint8_t kPacked[4] = {'R', 'Z', 'D', '1'};

std::vector<uint8_t> Pack(const std::vector<uint8_t>& raw) {
    mz_ulong bound = mz_compressBound(static_cast<mz_ulong>(raw.size()));
    std::vector<uint8_t> out(sizeof(kPacked) + bound);
    std::memcpy(out.data(), kPacked, sizeof(kPacked));
    if (mz_compress2(out.data() + sizeof(kPacked), &bound, raw.data(), static_cast<mz_ulong>(raw.size()), MZ_BEST_SPEED) != MZ_OK)
        return PackZeros(raw);
    out.resize(sizeof(kPacked) + bound);
    return out;
}

bool Unpack(const uint8_t* data, size_t size, size_t rawSize, std::vector<uint8_t>& raw) {
    if (size >= sizeof(kPacked) && std::memcmp(data, kPacked, sizeof(kPacked)) == 0) {
        raw.assign(rawSize, 0);
        mz_ulong got = static_cast<mz_ulong>(rawSize);
        return mz_uncompress(raw.data(), &got, data + sizeof(kPacked), static_cast<mz_ulong>(size - sizeof(kPacked))) == MZ_OK && got == rawSize;
    }
    raw.assign(rawSize, 0);
    size_t at = 0, to = 0;
    while (at + 8 <= size) {
        uint32_t zeros = 0, literal = 0;
        std::memcpy(&zeros, data + at, 4);
        std::memcpy(&literal, data + at + 4, 4);
        at += 8;
        if (to + zeros + literal > rawSize || at + literal > size) return false;
        to += zeros;
        std::memcpy(raw.data() + to, data + at, literal);
        to += literal;
        at += literal;
    }
    return at == size;
}

// RANGA_ONLINE_LAG_MS=<ms> (tests only): every message waits that long before it goes, as the internet would make it
// wait, to see a game at a table with a far friend from two copies on one PC.
std::vector<std::pair<ULONGLONG, std::vector<uint8_t>>> lagged;
const ULONGLONG kLag = [] {
    const char* text = std::getenv("RANGA_ONLINE_LAG_MS");
    return text != nullptr ? static_cast<ULONGLONG>(std::strtoul(text, nullptr, 10)) : 0ull;
}();

void Queue(const std::vector<uint8_t>& bytes) {
    if (kLag != 0) {
        lagged.emplace_back(GetTickCount64() + kLag, bytes);
        return;
    }
    s->out.insert(s->out.end(), bytes.begin(), bytes.end());
}

void ReleaseLagged() {
    const ULONGLONG now = GetTickCount64();
    size_t ripe = 0;
    while (ripe < lagged.size() && lagged[ripe].first <= now) {
        s->out.insert(s->out.end(), lagged[ripe].second.begin(), lagged[ripe].second.end());
        ++ripe;
    }
    lagged.erase(lagged.begin(), lagged.begin() + static_cast<std::ptrdiff_t>(ripe));
}

void PutInput(RangaNet::Writer& w, const Input& input) {
    w.U16(input.mask);
    for (const int16_t axis : input.axis) w.I16(axis);
    if (!s->hooks.pointer) return;
    for (const int16_t at : input.pointer) w.I16(at);
    w.U8(input.pointerBits);
}

Input GetInput(RangaNet::Reader& r) {
    Input input;
    input.mask = r.U16();
    for (int16_t& axis : input.axis) axis = r.I16();
    if (!s->hooks.pointer) return input;
    for (int16_t& at : input.pointer) at = r.I16();
    input.pointerBits = r.U8();
    return input;
}

void Store(uint32_t frame, int slot, const Input& input) {
    if (slot < 0 || slot >= kPlayers) return;
    Frame& f = s->frames[frame];
    f.input[static_cast<size_t>(slot)] = input;
    f.have |= static_cast<uint8_t>(1u << slot);
}

bool Needs(uint32_t frame, int slot) { return s->present[slot] && frame >= s->first[slot]; }

// This player's own controls from a little behind the frame running, for someone who just sat down.
void SendOwnAgain() {
    RangaNet::Writer w(kInputs);
    std::vector<std::pair<uint32_t, Input>> own;
    const uint32_t from = s->frame > kKeep ? s->frame - kKeep : 0;
    for (auto it = s->frames.lower_bound(from); it != s->frames.end(); ++it) {
        if (it->second.have & (1u << s->slot)) own.push_back({it->first, it->second.input[static_cast<size_t>(s->slot)]});
    }
    w.U16(static_cast<uint16_t>(std::min<size_t>(own.size(), 65535)));
    for (size_t i = 0; i < own.size() && i < 65535; ++i) {
        w.U32(own[i].first);
        PutInput(w, own[i].second);
    }
    Queue(w.Done());
}

// Slot 0's state as it is before the frame about to run, with every control it holds from there on.
void SendState() {
    const size_t size = s->hooks.stateSize();
    std::vector<uint8_t> raw(size);
    if (size == 0 || !s->hooks.saveState(raw.data(), size)) {
        Log("este core não salva estado: o online não tem como começar igual para todos");
        return;
    }
    // Nobody sits until there is a state to give them: the table goes on without them, a few frames, and does not stop.
    s->sendLater = s->hooks.stateLoads != nullptr && s->sendTries < 300 && !s->hooks.stateLoads(raw.data(), size);
    if (s->sendLater) {
        if (s->sendTries++ == 0) Log("o estado deste quadro não carregaria: esperando o próximo que carregue");
        return;
    }
    s->sendTries = 0;
    if (s->joining != 0) {
        for (int i = 1; i < kPlayers; ++i) {
            if (!(s->joining & (1u << i))) continue;
            s->present[i] = true;
            s->first[i] = s->frame + static_cast<uint32_t>(s->delay);
            s->pings[static_cast<size_t>(i)].clear();
        }
        s->joining = 0;
        Queue(RangaNet::Writer(kDelay).U8(static_cast<uint8_t>(s->delay)).Done());
    }
    // The host loads the state it sends, so every PC goes on from a loaded state. A core with a recompiler (the PS2's)
    // drops its compiled code on a load and compiles it again from where the state stands; code compiled while running
    // splits into other blocks and counts cycles a little differently, enough for a PC that did not load to part from
    // the ones that did within a frame.
    if (!s->hooks.loadState(raw.data(), size)) Log("o anfitrião não conseguiu carregar o próprio estado");
    if (s->hooks.sharedOptions != nullptr) {
        const auto options = s->hooks.sharedOptions();
        RangaNet::Writer w(kOptions);
        w.U16(static_cast<uint16_t>(std::min<size_t>(options.size(), 65535)));
        for (size_t i = 0; i < options.size() && i < 65535; ++i) w.Str(options[i].first).Str(options[i].second);
        Queue(w.Done());
    }
    if (s->hooks.sharedFiles != nullptr) {
        const auto files = s->hooks.sharedFiles();
        const auto packedFiles = Pack(files);
        RangaNet::Writer w(kFiles);
        w.U32(static_cast<uint32_t>(files.size()));
        w.Raw(packedFiles.data(), packedFiles.size());
        Queue(w.Done());
    }
    const auto packed = Pack(raw);
    RangaNet::Writer w(kState);
    w.U32(s->frame);
    uint8_t present = 0;
    for (int i = 0; i < kPlayers; ++i) present |= static_cast<uint8_t>(s->present[i] << i);
    w.U8(present);
    // On the wire it goes without the delay, which the others add back: the host's delay of now, that they already have.
    for (const uint32_t first : s->first) w.U32(first - std::min(first, static_cast<uint32_t>(s->delay)));
    std::vector<std::tuple<uint32_t, int, Input>> held;
    for (auto it = s->frames.lower_bound(s->frame); it != s->frames.end(); ++it) {
        for (int i = 0; i < kPlayers; ++i) if (it->second.have & (1u << i)) held.emplace_back(it->first, i, it->second.input[static_cast<size_t>(i)]);
    }
    w.U16(static_cast<uint16_t>(std::min<size_t>(held.size(), 65535)));
    for (size_t i = 0; i < held.size() && i < 65535; ++i) {
        w.U32(std::get<0>(held[i]));
        w.U8(static_cast<uint8_t>(std::get<1>(held[i])));
        PutInput(w, std::get<2>(held[i]));
    }
    w.U32(static_cast<uint32_t>(raw.size()));
    w.Raw(packed.data(), packed.size());
    Queue(w.Done());
    s->lastSync = GetTickCount64();
    char text[160];
    std::snprintf(text, sizeof(text), "estado do quadro %u enviado: %zu bytes (%zu compactados)", s->frame, raw.size(), packed.size());
    Log(text);
}

void TakeState(RangaNet::Reader& r) {
    const uint32_t frame = r.U32();
    const uint8_t present = r.U8();
    uint32_t start[kPlayers];
    for (uint32_t& value : start) value = r.U32();
    const uint16_t held = r.U16();
    for (uint16_t i = 0; i < held && r.Ok(); ++i) {
        const uint32_t at = r.U32();
        const int slot = r.U8();
        const Input input = GetInput(r);
        if (slot != s->slot) Store(at, slot, input);
    }
    const uint32_t rawSize = r.U32();
    if (!r.Ok()) return;
    std::vector<uint8_t> raw;
    if (!Unpack(r.Here(), r.Left(), rawSize, raw) || !s->hooks.loadState(raw.data(), raw.size())) {
        Log("o estado que chegou não carregou: pedindo de novo daqui a pouco");
        s->askAgainAt = GetTickCount64() + 3500;
        return;
    }
    s->frame = frame;
    for (int i = 0; i < kPlayers; ++i) {
        s->present[i] = (present >> i) & 1;
        s->first[i] = start[i] + static_cast<uint32_t>(s->delay);
    }
    // This player's controls start where the table says: before that, none.
    s->nextSend = std::max(s->nextSend, s->first[s->slot]);
    if (!s->synced) Say(L"Online: entrou no jogo de " + Wide(s->names[0]));
    s->synced = true;
    s->ownChecks.clear();
    s->hostChecks.clear();
    char text[96];
    std::snprintf(text, sizeof(text), "estado do quadro %u carregado (%u bytes)", frame, rawSize);
    Log(text);
}

void Compare(uint32_t frame) {
    const auto host = s->hostChecks.find(frame), own = s->ownChecks.find(frame);
    if (host == s->hostChecks.end() || own == s->ownChecks.end()) return;
    if (host->second != own->second && GetTickCount64() - s->lastAgain > 3000) {
        char text[96];
        std::snprintf(text, sizeof(text), "o jogo saiu diferente do anfitrião no quadro %u: pedindo o estado de novo", frame);
        Log(text);
        s->lastAgain = GetTickCount64();
        Queue(RangaNet::Writer(kAgain).Done());
    }
    s->hostChecks.erase(host);
    s->ownChecks.erase(own);
}

void Handle(uint8_t type, const uint8_t* body, size_t size) {
    RangaNet::Reader r(body, size);
    if (type == RangaNet::kWelcome) {
        s->slot = r.U8();
        const uint8_t count = r.U8();
        for (uint8_t i = 0; i < count && r.Ok(); ++i) {
            const int other = r.U8();
            const std::string name = r.Str();
            if (other < kPlayers) s->names[other] = name;
        }
        s->names[s->slot] = s->name;
        if (s->hooks.link) {
            // Linked play: this player's console is their own from the start; the others are seated already.
            s->synced = true;
            for (int i = 0; i < kPlayers; ++i) s->present[i] = !s->names[i].empty();
            s->present[s->slot] = true;
            Say(s->slot == 0 ? L"Ligado: esperando o amigo ligar o aparelho dele" : L"Ligado: aparelho ligado ao de " + Wide(s->names[0]));
            char text[96];
            std::snprintf(text, sizeof(text), "ligado no lugar %d (aparelho %d)", s->slot, s->slot + 1);
            Log(text);
            if (s->hooks.seated != nullptr) s->hooks.seated(s->slot);
            return;
        }
        if (s->slot == 0) {
            // The table's game is this one: it starts here, at this frame.
            s->synced = true;
            s->present[0] = true;
            s->first[0] = s->nextSend = s->frame + static_cast<uint32_t>(s->delay);
            Say(L"Online: você é o anfitrião; esperando os amigos");
        } else {
            Say(L"Online: entrando no jogo de " + Wide(s->names[0]) + L"...");
            s->lastAgain = GetTickCount64(); // the clock for asking again if the game never comes (Pump)
        }
        char text[96];
        std::snprintf(text, sizeof(text), "sentou no lugar %d (jogador %d)", s->slot, s->slot + 1);
        Log(text);
        if (s->hooks.seated != nullptr) s->hooks.seated(s->slot);
        return;
    }
    if (type == RangaNet::kJoin) {
        const int slot = r.U8();
        const std::string name = r.Str();
        if (slot >= kPlayers) return;
        s->names[slot] = name;
        if (s->hooks.link) {
            s->present[slot] = true;
            s->pings[static_cast<size_t>(slot)].clear();
            Say(L"Ligado: " + Wide(name) + L" ligou o aparelho (jogador " + std::to_wstring(slot + 1) + L")");
            if (s->hooks.peer != nullptr) s->hooks.peer(slot, true);
            return;
        }
        // RANGA_ONLINE_TESTE_SEM_JOIN=1: the host misses the first friend's arrival, as happened once in a PS2 test,
        // to see the friend asking for the game again (kAgain) bring the table together anyway.
        static bool missed = false;
        if (s->slot == 0 && !missed && std::getenv("RANGA_ONLINE_TESTE_SEM_JOIN") != nullptr) {
            missed = true;
            Log("teste: o aviso de entrada foi ignorado");
            return;
        }
        Say(L"Online: " + Wide(name) + L" entrou (jogador " + std::to_wstring(slot + 1) + L")");
        if (s->synced) SendOwnAgain();
        if (s->slot == 0) {
            s->joining |= static_cast<uint8_t>(1u << slot);
            SendState();
            // RANGA_ONLINE_TESTE_ATRASO=1: the delay goes down right after someone sits, as the automatic one may do.
            if (std::getenv("RANGA_ONLINE_TESTE_ATRASO") != nullptr && s->delay > 2) {
                Queue(RangaNet::Writer(kDelay).U8(static_cast<uint8_t>(--s->delay)).Done());
                Log("teste: atraso menor logo depois da entrada");
            }
        }
        return;
    }
    if (type == RangaNet::kLeave) {
        const int slot = r.U8();
        if (slot >= kPlayers) return;
        s->present[slot] = false;
        s->joining &= static_cast<uint8_t>(~(1u << slot));
        Say((s->hooks.link ? L"Ligado: " : L"Online: ") + Wide(s->names[slot]) + L" saiu");
        s->names[slot].clear();
        if (s->hooks.link && s->hooks.peer != nullptr) s->hooks.peer(slot, false);
        return;
    }
    if (type == RangaNet::kFull) {
        Say(L"Online: a mesa deste jogo já tem 4 jogadores");
        return;
    }
    if (type == RangaNet::kDenied) {
        Say(L"Online: a sala pediu o código do grupo e este Ranga não tem o mesmo (Amigos > Grupo)");
        return;
    }
    if (type < RangaNet::kRelay) return;
    const int from = r.U8();
    if (from >= kPlayers) return;
    switch (type) {
        case kPacket: {
            const int to = r.U8();
            if (!r.Ok() || !s->hooks.link || s->hooks.packet == nullptr) break;
            // The server passes every message to the whole table; one for someone else is theirs.
            if (to != 0xFF && to != s->slot) break;
            s->hooks.packet(from, r.Here(), r.Left());
            break;
        }
        case kBlob: {
            const uint8_t kind = r.U8();
            if (r.Ok() && s->hooks.blob != nullptr) s->hooks.blob(from, kind, r.Here(), r.Left());
            break;
        }
        case kInput: {
            const uint32_t frame = r.U32();
            const Input input = GetInput(r);
            if (r.Ok()) Store(frame, from, input);
            break;
        }
        case kInputs: {
            const uint16_t n = r.U16();
            for (uint16_t i = 0; i < n && r.Ok(); ++i) {
                const uint32_t frame = r.U32();
                const Input input = GetInput(r);
                if (r.Ok()) Store(frame, from, input);
            }
            break;
        }
        case kState:
            if (from == 0 && s->slot != 0) TakeState(r);
            break;
        case kOptions:
            if (from == 0 && s->slot != 0 && s->hooks.takeOptions != nullptr) {
                std::vector<std::pair<std::string, std::string>> options;
                const uint16_t n = r.U16();
                for (uint16_t i = 0; i < n && r.Ok(); ++i) {
                    std::string key = r.Str();
                    std::string value = r.Str();
                    if (r.Ok()) options.emplace_back(std::move(key), std::move(value));
                }
                s->hooks.takeOptions(options);
            }
            break;
        case kFiles:
            if (from == 0 && s->slot != 0 && s->hooks.takeFiles != nullptr) {
                const uint32_t rawSize = r.U32();
                std::vector<uint8_t> files;
                if (r.Ok() && Unpack(r.Here(), r.Left(), rawSize, files)) s->hooks.takeFiles(files.data(), files.size());
                else Log("os saves do anfitrião chegaram quebrados");
            }
            break;
        case kCheck: {
            const uint32_t frame = r.U32(), crc = r.U32();
            if (from == 0 && s->slot != 0 && r.Ok()) {
                s->hostChecks[frame] = crc;
                Compare(frame);
            }
            break;
        }
        case kAgain:
            if (s->slot == 0 && from > 0 && from < kPlayers && !s->present[from] && !(s->joining & (1u << from))) {
                // A friend this PC never saw sit (the arrival got lost) asks for the game: they join here.
                s->joining |= static_cast<uint8_t>(1u << from);
                char text[96];
                std::snprintf(text, sizeof(text), "o jogador %d pediu o jogo sem ter avisado que entrou: entrando agora", from + 1);
                Log(text);
                SendState();
            } else if (s->slot == 0 && GetTickCount64() - s->lastSync > 3000) {
                SendState();
            }
            break;
        case kDelay: {
            const int delay = r.U8();
            if (from == 0 && s->slot != 0 && r.Ok() && delay != s->delay) {
                s->delay = std::clamp(delay, 1, 15);
                char text[64];
                std::snprintf(text, sizeof(text), "atraso da mesa: %d quadros", s->delay);
                Log(text);
            }
            break;
        }
        case kPing: {
            const uint32_t stamp = r.U32();
            if (from == 0 && s->slot != 0 && r.Ok()) Queue(RangaNet::Writer(kPong).U32(stamp).Done());
            break;
        }
        case kPong: {
            const uint32_t stamp = r.U32();
            if (s->slot == 0 && r.Ok() && from != 0) {
                auto& samples = s->pings[static_cast<size_t>(from)];
                samples.push_back(static_cast<int>(static_cast<uint32_t>(Millis()) - stamp));
                if (samples.size() > kPingSamples) samples.erase(samples.begin());
            }
            break;
        }
    }
}

// Slot 0: a ping to everyone once a second, and the table's delay from the farthest friend. A frame's controls have to
// cross from one player to the other, about half a round trip through the room, plus a little margin; the delay only
// changes once the new value held for a few seconds, and is sent to the table. Raising or lowering it while the game
// runs leaves no hole: the controls already sent stay, and the frames ahead are sent up to the new delay.
void Tune() {
    const ULONGLONG now = GetTickCount64();
    bool others = false;
    for (int i = 1; i < kPlayers; ++i) others = others || s->present[i];
    if (!others) return;
    if (now - s->lastPing >= kPingEvery) {
        s->lastPing = now;
        Queue(RangaNet::Writer(kPing).U32(static_cast<uint32_t>(Millis())).Done());
    }
    int worst = -1;
    for (int i = 1; i < kPlayers; ++i) {
        if (!s->present[i] || s->pings[static_cast<size_t>(i)].empty()) continue;
        std::vector<int> sorted = s->pings[static_cast<size_t>(i)];
        std::sort(sorted.begin(), sorted.end());
        worst = std::max(worst, sorted[sorted.size() / 2]);
    }
    s->worstPing = worst;
    // RANGA_ONLINE_DEBUG=1: the ping and the delay it points to, every ten seconds.
    static const bool debug = std::getenv("RANGA_ONLINE_DEBUG") != nullptr;
    static ULONGLONG lastReport = 0;
    if (debug && worst >= 0 && now - lastReport >= 10000) {
        lastReport = now;
        s->hooks.log("[online] ping do amigo mais longe: %d ms; atraso %d quadros\n", worst, s->delay);
    }
    if (!s->autoDelay || worst < 0) return;
    const auto frames = [](double ping) { return std::clamp(static_cast<int>(std::ceil((ping / 2.0 + 8.0) / 16.67)) + 1, kMinDelay, kMaxDelay); };
    int target = frames(worst);
    // Down only with room to spare: a ping right at the edge of two values had the table changing its delay for good.
    if (target < s->delay) target = std::min(s->delay, frames(worst + 8.0));
    if (target == s->delay) {
        s->candidate = 0;
        return;
    }
    if (target != s->candidate) {
        s->candidate = target;
        s->candidateSince = now;
        return;
    }
    if (now - s->candidateSince < kDelaySettles) return;
    s->delay = target;
    s->candidate = 0;
    Queue(RangaNet::Writer(kDelay).U8(static_cast<uint8_t>(s->delay)).Done());
    char text[96];
    std::snprintf(text, sizeof(text), "atraso automático: %d quadros (ping de %d ms)", s->delay, worst);
    Log(text);
}

void Drop(const std::wstring& why) {
    if (s == nullptr) return;
    Say(why);
    std::string text(why.begin(), why.end());
    Log("a conexão acabou; o jogo segue sozinho");
    closesocket(s->socket);
    delete s;
    s = nullptr;
}

}

bool Start(const std::string& address, const std::string& game, const std::string& name, int delay, const Hooks& hooks, const std::string& title) {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
    std::string host = address, port = std::to_string(RangaNet::kDefaultPort);
    const size_t colon = address.rfind(':');
    if (colon != std::string::npos && address.find(':') == colon) {
        host = address.substr(0, colon);
        if (colon + 1 < address.size()) port = address.substr(colon + 1);
    }
    s = new Session;
    s->hooks = hooks;
    s->game = game;
    s->name = name.empty() ? "Jogador" : name;
    s->autoDelay = delay <= 0;
    s->delay = s->autoDelay ? 4 : std::clamp(delay, 1, 15);
    addrinfo hints{}, *found = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &found) != 0 || found == nullptr) {
        Say(L"Online: o endereço " + Wide(address) + L" não foi encontrado; jogando sozinho");
        Log("endereço não encontrado");
        delete s;
        s = nullptr;
        return false;
    }
    SOCKET sock = INVALID_SOCKET;
    for (addrinfo* a = found; a != nullptr && sock == INVALID_SOCKET; a = a->ai_next) {
        sock = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (sock == INVALID_SOCKET) continue;
        // Five seconds to connect, then the game runs alone.
        u_long nonblocking = 1;
        ioctlsocket(sock, FIONBIO, &nonblocking);
        connect(sock, a->ai_addr, static_cast<int>(a->ai_addrlen));
        fd_set writes, errors;
        FD_ZERO(&writes);
        FD_ZERO(&errors);
        FD_SET(sock, &writes);
        FD_SET(sock, &errors);
        timeval wait{5, 0};
        if (select(0, nullptr, &writes, &errors, &wait) != 1 || !FD_ISSET(sock, &writes)) {
            closesocket(sock);
            sock = INVALID_SOCKET;
        }
    }
    freeaddrinfo(found);
    if (sock == INVALID_SOCKET) {
        Say(L"Online: a sala em " + Wide(address) + L" não respondeu; jogando sozinho");
        Log("a sala não respondeu");
        delete s;
        s = nullptr;
        return false;
    }
    BOOL noDelay = TRUE;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
    s->socket = sock;
    // The group's code, from the Ranga that started this game (Runner.cpp RANGA_GRUPO): the room seats only friends.
    const char* group = std::getenv("RANGA_GRUPO");
    // And the private table's code (Client.cpp TableCode, RANGA_MESA): only who brings the same code sits at this
    // table; empty for the game's open table. A server from before reads no further and seats everyone together.
    const char* table = std::getenv("RANGA_MESA");
    Queue(RangaNet::Writer(RangaNet::kHello).U8(RangaNet::kVersion).Str(game).Str(s->name).Str(title).Str(group != nullptr ? group : "")
              .Str(table != nullptr ? table : "").Done());
    s->hooks.log("[online] conectado a %s, jogo %s, atraso de %d quadros%s\n", address.c_str(), game.c_str(), s->delay, s->autoDelay ? " (automático)" : "");
    return true;
}

bool Active() { return s != nullptr; }
bool Hosting() { return s != nullptr && s->slot == 0; }
bool WaitingForState() { return s != nullptr && s->slot != 0 && !s->synced; }
bool Together() {
    if (s == nullptr) return false;
    if (s->slot != 0) return true;
    int players = 0;
    for (const bool here : s->present) players += here;
    return players > 1;
}

namespace {

// Sends what is queued, as far as the line takes it now.
void Flush() {
    if (s == nullptr) return;
    if (kLag != 0) ReleaseLagged();
    while (s->outAt < s->out.size()) {
        const int sent = send(s->socket, reinterpret_cast<const char*>(s->out.data() + s->outAt), static_cast<int>(std::min<size_t>(s->out.size() - s->outAt, 1u << 20)), 0);
        if (sent <= 0) {
            if (WSAGetLastError() != WSAEWOULDBLOCK) {
                // While the messages are being read (a core sending from a packet it got), the session cannot go away
                // under them: the Pump reading them drops it once done.
                if (pumping) s->broken = true;
                else Drop(L"Online: a sala caiu; o jogo segue sozinho");
                return;
            }
            break;
        }
        s->outAt += static_cast<size_t>(sent);
    }
    if (s->outAt == s->out.size()) {
        s->out.clear();
        s->outAt = 0;
    }
}

}

void Pump() {
    if (s == nullptr) return;
    if (pumping) {
        Flush();
        return;
    }
    pumping = true;
    struct Done { ~Done() { pumping = false; } } done;
    if (s->askAgainAt != 0 && GetTickCount64() >= s->askAgainAt) {
        s->askAgainAt = 0;
        s->lastAgain = GetTickCount64();
        Queue(RangaNet::Writer(kAgain).Done());
    }
    for (;;) {
        uint8_t buffer[64 * 1024];
        const int got = recv(s->socket, reinterpret_cast<char*>(buffer), sizeof(buffer), 0);
        if (got == 0 || (got < 0 && WSAGetLastError() != WSAEWOULDBLOCK)) {
            Drop(s->slot > 0 ? L"Online: o anfitrião saiu; o jogo segue sozinho" : L"Online: a sala caiu; o jogo segue sozinho");
            return;
        }
        if (got < 0) break;
        s->in.insert(s->in.end(), buffer, buffer + got);
    }
    if (!RangaNet::TakeMessages(s->in, [](uint8_t type, const uint8_t* body, size_t size) { if (s != nullptr) Handle(type, body, size); })) {
        Drop(L"Online: a sala mandou algo que não é do Ranga");
        return;
    }
    if (s == nullptr) return;
    if (s->broken) {
        Drop(L"Online: a sala caiu; o jogo segue sozinho");
        return;
    }
    // A friend still without the game 10 s after sitting, with no big message (the state) on its way, asks for it
    // again: the host may never have heard them arrive.
    if (s->slot > 0 && !s->synced && !s->hooks.link && s->in.size() < 64 * 1024 && GetTickCount64() - s->lastAgain > 10000) {
        s->lastAgain = GetTickCount64();
        Log("o anfitrião não mandou o jogo: pedindo de novo");
        Queue(RangaNet::Writer(kAgain).Done());
    }
    pumping = false;
    Flush();
    if (s != nullptr && s->slot == 0) Tune();
}

bool Lockstep() { return s != nullptr && !s->hooks.link; }
bool Linked() { return s != nullptr && s->hooks.link; }
int Slot() { return s != nullptr ? s->slot : -1; }
uint32_t Frame() { return s != nullptr ? s->frame : 0; }

void SendPacket(int to, const void* data, size_t size) {
    if (s == nullptr || s->slot < 0 || size > 65536) return;
    RangaNet::Writer w(kPacket);
    w.U8(to < 0 || to >= kPlayers ? 0xFF : static_cast<uint8_t>(to));
    w.Raw(data, size);
    Queue(w.Done());
    Flush();
}

void SendBlob(uint8_t kind, const void* data, size_t size) {
    if (s == nullptr || s->slot < 0) return;
    RangaNet::Writer w(kBlob);
    w.U8(kind);
    w.Raw(data, size);
    Queue(w.Done());
    Flush();
}

void Send(const Input& local) {
    if (s == nullptr || s->slot < 0 || !s->synced || s->hooks.link) return;
    s->current = local;
    // Every frame up to the one delay ahead has this player's controls on their way.
    while (s->nextSend <= s->frame + static_cast<uint32_t>(s->delay)) {
        Store(s->nextSend, s->slot, local);
        RangaNet::Writer w(kInput);
        w.U32(s->nextSend);
        PutInput(w, local);
        Queue(w.Done());
        ++s->nextSend;
    }
}

bool Ready() {
    if (s == nullptr || s->hooks.link) return true;
    bool ready = s->synced;
    if (ready) {
        const auto found = s->frames.find(s->frame);
        for (int i = 0; i < kPlayers && ready; ++i) {
            if (Needs(s->frame, i)) ready = found != s->frames.end() && (found->second.have & (1u << i));
        }
    }
    if (ready) s->waitingSince = 0;
    else if (s->waitingSince == 0) s->waitingSince = GetTickCount64();
    return ready;
}

bool ReadyWithin(int ms) {
    const ULONGLONG until = Millis() + static_cast<ULONGLONG>(ms);
    while (!Ready()) {
        const ULONGLONG now = Millis();
        if (now >= until) return false;
        fd_set reads;
        FD_ZERO(&reads);
        FD_SET(s->socket, &reads);
        // Two milliseconds at most at a time, so what RANGA_ONLINE_LAG_MS holds back still goes out on time.
        timeval wait{0, static_cast<long>(std::min<ULONGLONG>(until - now, 2)) * 1000};
        select(0, &reads, nullptr, nullptr, &wait);
        Pump();
        // The table may end while its messages are read: the game then runs alone.
        if (s == nullptr) return true;
    }
    return true;
}

const Input& InputOf(unsigned port) {
    if (s == nullptr || port >= kPlayers) return kNone;
    const auto found = s->frames.find(s->frame);
    if (found == s->frames.end() || !(found->second.have & (1u << port))) return kNone;
    return found->second.input[port];
}

void FrameDone() {
    if (s == nullptr || s->hooks.link) return;
    // RANGA_ONLINE_DEBUG: how many frames each player had a button down, shown with the checks.
    static int pressed[kPlayers] = {};
    if (const auto ran = s->frames.find(s->frame); ran != s->frames.end()) {
        for (int i = 0; i < kPlayers; ++i) pressed[i] += (ran->second.have & (1u << i)) && ran->second.input[static_cast<size_t>(i)].mask != 0;
    }
    ++s->frame;
    if (s->frame > kKeep) s->frames.erase(s->frames.begin(), s->frames.lower_bound(s->frame - kKeep));
    if (s->sendLater) SendState();
    // Before the next frame runs, its state is the one checked, everywhere the same frame.
    bool others = false;
    for (int i = 0; i < kPlayers; ++i) others = others || (i != s->slot && s->present[i]);
    // RANGA_ONLINE_CHECK_EVERY=<frames>: checks more often, to find the first frame two PCs part.
    static const uint32_t every = [] {
        const char* text = std::getenv("RANGA_ONLINE_CHECK_EVERY");
        const long value = text != nullptr ? std::strtol(text, nullptr, 10) : 0;
        return value > 0 ? static_cast<uint32_t>(value) : kCheckEvery;
    }();
    // RANGA_ONLINE_TESTE_REENVIO=<frames>: the host sends the state over and over, to find what parts after a load.
    static const uint32_t resend = [] {
        const char* text = std::getenv("RANGA_ONLINE_TESTE_REENVIO");
        return text != nullptr ? static_cast<uint32_t>(std::strtoul(text, nullptr, 10)) : 0u;
    }();
    if (resend != 0 && others && s->slot == 0 && s->frame % resend == 1) SendState();
    if (!others || s->frame % every != 0) return;
    std::vector<uint8_t> raw;
    if (s->hooks.checkData != nullptr) {
        size_t size = 0;
        const auto* data = static_cast<const uint8_t*>(s->hooks.checkData(&size));
        if (data == nullptr || size == 0) return;
        raw.assign(data, data + size);
    } else {
        const size_t size = s->hooks.stateSize();
        raw.resize(size);
        if (size == 0 || !s->hooks.saveState(raw.data(), size)) return;
    }
    const uint32_t crc = Crc32(raw.data(), raw.size());
    // RANGA_ONLINE_DEBUG=1: every check in the log, on every PC, for comparing them side by side.
    static const bool debug = std::getenv("RANGA_ONLINE_DEBUG") != nullptr;
    if (debug) s->hooks.log("[online] verificação do quadro %u: %08x (quadros com botão: j1 %d, j2 %d)\n", s->frame, crc, pressed[0], pressed[1]);
    // RANGA_ONLINE_DUMP=<folder>: each checked state as <slot>-<frame>.bin, to find which bytes differ between PCs.
    // RANGA_ONLINE_DUMP_DE=<frame>: only the thirty from this one on.
    static const uint32_t dumpFrom = [] {
        const char* text = std::getenv("RANGA_ONLINE_DUMP_DE");
        return text != nullptr ? static_cast<uint32_t>(std::strtoul(text, nullptr, 10)) : 0u;
    }();
    if (const char* dump = std::getenv("RANGA_ONLINE_DUMP"); dump != nullptr && (dumpFrom == 0 || (s->frame >= dumpFrom && s->frame < dumpFrom + 30))) {
        char path[512];
        std::snprintf(path, sizeof(path), "%s\\%d-%u.bin", dump, s->slot, s->frame);
        if (FILE* file = std::fopen(path, "wb")) {
            std::fwrite(raw.data(), 1, raw.size(), file);
            std::fclose(file);
        }
    }
    if (s->slot == 0) {
        Queue(RangaNet::Writer(kCheck).U32(s->frame).U32(crc).Done());
    } else {
        s->ownChecks[s->frame] = crc;
        Compare(s->frame);
        while (s->ownChecks.size() > 8) s->ownChecks.erase(s->ownChecks.begin());
        while (s->hostChecks.size() > 8) s->hostChecks.erase(s->hostChecks.begin());
    }
}

void Resync() {
    if (s != nullptr && s->slot == 0 && !s->hooks.link) SendState();
}

int FriendPing() { return s != nullptr && s->slot == 0 ? s->worstPing : -1; }

std::wstring Status() {
    if (s == nullptr) return L"";
    if (s->slot < 0) return L"online: conectando";
    if (!s->synced) return L"online: recebendo o jogo do anfitrião";
    int players = 0;
    for (const bool here : s->present) players += here;
    if (s->hooks.link) {
        if (players <= 1) return L"ligado: esperando o amigo";
        std::wstring text = L"ligado: " + std::to_wstring(players) + L" aparelhos";
        if (s->slot == 0 && s->worstPing >= 0) text += L" (ping " + std::to_wstring(s->worstPing) + L" ms)";
        return text;
    }
    if (s->waitingSince != 0 && GetTickCount64() - s->waitingSince > 400) return L"online: esperando o outro jogador";
    if (players <= 1) return L"online: esperando amigos";
    std::wstring text = L"online: " + std::to_wstring(players) + L" jogadores, atraso " + std::to_wstring(s->delay);
    if (s->slot == 0 && s->worstPing >= 0) text += L" (ping " + std::to_wstring(s->worstPing) + L" ms)";
    return text;
}

void Stop() {
    if (s == nullptr) return;
    // What was queued still goes (a last input, a goodbye) before the line closes.
    if (s->outAt < s->out.size()) send(s->socket, reinterpret_cast<const char*>(s->out.data() + s->outAt), static_cast<int>(s->out.size() - s->outAt), 0);
    shutdown(s->socket, SD_BOTH);
    closesocket(s->socket);
    delete s;
    s = nullptr;
}

}
