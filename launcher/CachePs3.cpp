#include "CachePs3.hpp"
#include "Common.hpp"
#include "Library.hpp"
#include "Media.hpp"
#include "PlayerProfile.hpp"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <map>
#include <set>
#include <vector>

namespace Ranga {

namespace {

namespace fs = std::filesystem;

constexpr size_t kPiece = 700 * 1024;            // the central's NUVEM_PARTE
constexpr size_t kMaxPack = 24 * 1024 * 1024;     // the central's CACHE_PACOTE, packed
constexpr size_t kMaxRaw = 256 * 1024 * 1024;     // what a pack may unpack to
constexpr char kMagic[] = "RSC1";

std::wstring Ini(const std::wstring& root) { return root + L"\\engines.ini"; }
std::wstring CacheFolder(const std::wstring& root, const std::wstring& serial) { return root + L"\\bios\\retroarch\\rpcs3\\cache\\" + serial; }
std::wstring StateFile(const std::wstring& root, const std::string& account) { return root + L"\\perfil\\cache-ps3-" + Wide(account) + L".txt"; }

bool SerialOk(const std::wstring& serial) {
    if (serial.size() != 9) return false;
    for (size_t i = 0; i < 9; ++i)
        if (i < 4 ? !(serial[i] >= L'A' && serial[i] <= L'Z') : !(serial[i] >= L'0' && serial[i] <= L'9')) return false;
    return true;
}

// A path inside a pack: "<module>/shaders_cache/<...>", each part plain (letters, digits, + . _ -), no "..".
bool PathOk(const std::string& path) {
    if (path.empty() || path.size() > 400) return false;
    size_t start = 0, part = 0;
    bool second = false;
    while (start <= path.size()) {
        size_t end = path.find('/', start);
        if (end == std::string::npos) end = path.size();
        const std::string piece = path.substr(start, end - start);
        if (piece.empty() || piece == "." || piece == "..") return false;
        for (const char c : piece)
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '+' || c == '.' || c == '_' || c == '-')) return false;
        if (part == 1) second = piece == "shaders_cache";
        ++part;
        start = end + 1;
        if (end == path.size()) break;
    }
    return part >= 3 && second;
}

std::vector<std::string> Split(const std::string& text, char by) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find(by, start);
        if (end == std::string::npos) end = text.size();
        std::string piece = text.substr(start, end - start);
        if (!piece.empty() && piece.back() == '\r') piece.pop_back();
        out.push_back(piece);
        start = end + 1;
    }
    return out;
}

// perfil\cache-ps3-<account>.txt: "enviado<TAB>serial<TAB>hash" (this PC's last pack sent) and
// "juntado<TAB>serial<TAB>conta<TAB>hash" (a friend's pack merged here).
std::map<std::string, std::string> ReadState(const std::wstring& root, const std::string& account) {
    std::map<std::string, std::string> state;
    for (const auto& line : Split(ReadBytes(StateFile(root, account)), '\n')) {
        const size_t tab = line.rfind('\t');
        if (tab != std::string::npos) state[line.substr(0, tab)] = line.substr(tab + 1);
    }
    return state;
}

void WriteState(const std::wstring& root, const std::string& account, const std::map<std::string, std::string>& state) {
    std::string text;
    for (const auto& [key, value] : state) text += key + "\t" + value + "\n";
    MakeFolders(root + L"\\perfil");
    if (FILE* file = _wfopen(StateFile(root, account).c_str(), L"wb")) {
        std::fwrite(text.data(), 1, text.size(), file);
        std::fclose(file);
    }
}

void PutU32(std::string& out, uint32_t value) {
    for (int i = 0; i < 4; ++i) out += static_cast<char>((value >> (8 * i)) & 0xff);
}

std::string Problem(const HttpResult& got) {
    if (got.status == 0) return "O servidor do Ranga não respondeu.";
    if (got.status == 401) return "A sessão acabou: entre na sua conta de novo.";
    if (got.status == 404) return "O servidor do Ranga ainda não tem o cache do PS3.";
    return "O servidor do Ranga respondeu com erro " + std::to_string(got.status) + ".";
}

}

bool Ps3CacheShared(const std::wstring& root) { return ReadIni(Ini(root), L"Ranga", L"cache_ps3", L"1") != L"0"; }

void SetPs3CacheShared(const std::wstring& root, bool on) {
    EnsureUnicodeIni(Ini(root));
    WritePrivateProfileStringW(L"Ranga", L"cache_ps3", on ? L"1" : L"0", Ini(root).c_str());
}

std::string PackPs3Cache(const std::wstring& folder, int* files) {
    // Every file under <module>\shaders_cache, in a fixed order: the same cache always makes the same pack (and hash).
    std::vector<std::pair<std::string, fs::path>> entries;
    std::error_code error;
    // Read with the long-path prefix too (see UnpackPs3Cache): the shaders' names are long.
    std::wstring base = fs::absolute(fs::path(folder)).wstring();
    if (base.rfind(L"\\\\?\\", 0) != 0) base = L"\\\\?\\" + base;
    const fs::path root(base);
    for (fs::directory_iterator module(root, error), end; !error && module != end; module.increment(error)) {
        if (!module->is_directory(error)) continue;
        const fs::path shaders = module->path() / L"shaders_cache";
        if (!fs::is_directory(shaders, error)) continue;
        for (fs::recursive_directory_iterator it(shaders, fs::directory_options::skip_permission_denied, error), stop; !error && it != stop; it.increment(error)) {
            if (!it->is_regular_file(error)) continue;
            // What follows the cache folder in the file's path (fs::relative does not take the \\?\ prefix well).
            const std::wstring whole = it->path().wstring();
            if (whole.size() <= base.size() + 1 || whole.compare(0, base.size(), base) != 0) continue;
            std::string rel = Utf8(whole.substr(base.size() + 1));
            std::replace(rel.begin(), rel.end(), '\\', '/');
            if (PathOk(rel)) entries.push_back({rel, it->path()});
        }
    }
    std::sort(entries.begin(), entries.end());
    std::string raw = kMagic;
    int count = 0;
    for (const auto& [rel, path] : entries) {
        const std::string bytes = ReadBytes(path.wstring());
        if (raw.size() + bytes.size() > kMaxRaw) break;
        PutU32(raw, static_cast<uint32_t>(rel.size()));
        raw += rel;
        PutU32(raw, static_cast<uint32_t>(bytes.size()));
        raw += bytes;
        ++count;
    }
    if (files != nullptr) *files = count;
    return count == 0 ? std::string() : raw;
}

int UnpackPs3Cache(const std::string& raw, const std::wstring& folder) {
    if (raw.compare(0, 4, kMagic) != 0) return -1;
    size_t at = 4;
    int written = 0;
    const auto u32 = [&](uint32_t& value) {
        if (at + 4 > raw.size()) return false;
        value = 0;
        for (int i = 0; i < 4; ++i) value |= static_cast<uint32_t>(static_cast<unsigned char>(raw[at + i])) << (8 * i);
        at += 4;
        return true;
    };
    while (at < raw.size()) {
        uint32_t length = 0, size = 0;
        if (!u32(length) || length > 400 || at + length > raw.size()) return -1;
        const std::string rel = raw.substr(at, length);
        at += length;
        if (!u32(size) || at + size > raw.size()) return -1;
        if (!PathOk(rel)) return -1;
        // The shaders' names are long: under a deep Ranga folder the path passes Windows' 260 characters, so it is
        // written with the long-path prefix (\\?\, which wants a full path with backslashes).
        std::wstring full = fs::absolute(fs::path(folder)).wstring() + L"\\" + Wide(rel);
        std::replace(full.begin(), full.end(), L'/', L'\\');
        if (full.rfind(L"\\\\?\\", 0) != 0) full = L"\\\\?\\" + full;
        // Windows' own calls, which take the prefix as documented (std::filesystem's create_directories walked such a
        // path into a heap corruption in a test, 29/11/2026). Only what is missing here: this PC's cache is never
        // replaced (CREATE_NEW fails on a file that is there).
        for (size_t slash = full.find(L'\\', 7); slash != std::wstring::npos; slash = full.find(L'\\', slash + 1))
            CreateDirectoryW(full.substr(0, slash).c_str(), nullptr);
        const HANDLE file = CreateFileW(full.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            DWORD put = 0;
            const bool ok = WriteFile(file, raw.data() + at, size, &put, nullptr) && put == size;
            CloseHandle(file);
            if (ok) ++written;
            else DeleteFileW(full.c_str());
        }
        at += size;
    }
    return written;
}

namespace {

// One account's pack for one game at the central: sent when it changed since it last went.
Ps3CacheReport SendPack(const std::wstring& root, const std::string& account, const std::string& session, const std::string& game, const std::string& raw, int files) {
    Ps3CacheReport report;
    report.files = files;
    if (raw.empty()) return report;
    const std::string hash = LocalHash(raw);
    auto state = ReadState(root, account);
    const std::string key = "enviado\t" + game;
    if (state[key] == hash) return report;
    const std::string packed = Deflate(raw);
    if (packed.empty() || packed.size() > kMaxPack) {
        report.error = "O cache desse jogo ficou grande demais para mandar.";
        return report;
    }
    const std::string text = Base64(packed);
    const size_t pieces = std::max<size_t>(1, (text.size() + kPiece - 1) / kPiece);
    for (size_t i = 0; i < pieces; ++i) {
        const HttpResult got = CentralCall(root, "POST", "/cache/parte", "hash\t" + hash + "\nindice\t" + std::to_string(i) + "\ndados\t" + text.substr(i * kPiece, kPiece) + "\n", session, 60000);
        if (got.status != 200) {
            report.error = Problem(got);
            return report;
        }
    }
    const HttpResult closed = CentralCall(root, "POST", "/cache/fechar",
                                          "jogo\t" + game + "\nhash\t" + hash + "\ntamanho\t" + std::to_string(packed.size()) + "\nbruto\t" + std::to_string(raw.size()) +
                                              "\npartes\t" + std::to_string(pieces) + "\n",
                                          session, 30000);
    if (closed.status != 200) {
        report.error = Problem(closed);
        return report;
    }
    state[key] = hash;
    WriteState(root, account, state);
    report.packs = 1;
    return report;
}

// The friends' packs for game not merged here yet, each handed to merge (what it wrote, or -1 when it was not usable).
template <typename Merge>
Ps3CacheReport FetchPacks(const std::wstring& root, const std::string& account, const std::string& session, const std::string& game, Merge merge) {
    Ps3CacheReport report;
    const HttpResult list = CentralCall(root, "GET", "/cache?jogo=" + game, "", session, 15000);
    if (list.status != 200) {
        report.error = Problem(list);
        return report;
    }
    auto state = ReadState(root, account);
    bool changed = false;
    for (const auto& line : Split(list.body, '\n')) {
        const auto p = Split(line, '\t');
        if (p.size() != 7 || p[0] != "p" || p[1] == account) continue;
        const std::string key = "juntado\t" + game + "\t" + p[1];
        if (state[key] == p[2]) continue;
        const long long raw = std::atoll(p[4].c_str()), parts = std::atoll(p[5].c_str());
        if (raw <= 0 || static_cast<size_t>(raw) > kMaxRaw || parts < 1 || parts > 64) continue;
        std::string text;
        bool ok = true;
        for (long long i = 0; i < parts && ok; ++i) {
            const HttpResult piece = CentralCall(root, "GET", "/cache/parte?conta=" + p[1] + "&hash=" + p[2] + "&indice=" + std::to_string(i), "", session, 60000);
            if (piece.status != 200) ok = false, report.error = Problem(piece);
            else text += piece.body;
        }
        std::string bytes;
        if (!ok || !Inflate(Unbase64(text), static_cast<size_t>(raw), bytes) || LocalHash(bytes) != p[2]) continue;
        const int written = merge(bytes);
        if (written < 0) continue;
        report.files += written;
        ++report.packs;
        state[key] = p[2];
        changed = true;
    }
    if (changed) WriteState(root, account, state);
    return report;
}

// The Switch's shader cache (Eden's shader\<title id>\vulkan.bin): "yuzucach", the format's version, then one entry
// per pipeline, appended as the game meets it: u32 count of shaders, each shader (its code and what it reads), then
// the pipeline's key. The other file there, vulkan_pipelines.bin, is the video driver's own and stays on each PC.
// Sizes as Eden's source has them (video_core/shader_environment.cpp, vk_pipeline_cache.h); a file that does not
// read exactly to its end with them is not touched.
constexpr size_t kGraphicsKey = 1048;  // sizeof(Vulkan::GraphicsPipelineCacheKey)
constexpr size_t kComputeKey = 24;     // sizeof(Vulkan::ComputePipelineCacheKey)

bool SwitchEntries(const std::string& data, std::vector<std::pair<size_t, size_t>>& entries) {
    entries.clear();
    if (data.size() < 12 || data.compare(0, 8, "yuzucach") != 0) return false;
    const auto u32 = [&](size_t at) {
        uint32_t value = 0;
        for (int i = 0; i < 4; ++i) value |= static_cast<uint32_t>(static_cast<unsigned char>(data[at + i])) << (8 * i);
        return value;
    };
    const auto u64 = [&](size_t at) { return static_cast<uint64_t>(u32(at)) | static_cast<uint64_t>(u32(at + 4)) << 32; };
    size_t at = 12;
    while (at < data.size()) {
        const size_t start = at;
        if (at + 4 > data.size()) return false;
        const uint32_t shaders = u32(at);
        at += 4;
        if (shaders < 1 || shaders > 6) return false;
        uint32_t first = 0;
        for (uint32_t i = 0; i < shaders; ++i) {
            if (at + 68 > data.size()) return false;
            const uint64_t code = u64(at), textures = u64(at + 8), formats = u64(at + 16), values = u64(at + 24), replaced = u64(at + 32);
            const uint32_t stage = u32(at + 64);
            if (stage > 6 || code > (1u << 24) || textures > 4096 || formats > 4096 || values > 65536 || replaced > 65536) return false;
            if (i == 0) first = stage;
            at += 68 + code + textures * 8 + formats * 8 + values * 12 + replaced * 12;
            at += stage == 5 ? 16 : 0x50 + (stage == 3 ? 32 : 0);
            if (at > data.size()) return false;
        }
        at += first == 5 ? kComputeKey : kGraphicsKey;
        if (at > data.size()) return false;
        entries.push_back({start, at - start});
    }
    return true;
}

std::wstring SwitchCacheFile(const std::wstring& root, const std::wstring& titleId) {
    return root + L"\\bios\\retroarch\\eden\\shader\\" + Lower(titleId) + L"\\vulkan.bin";
}

bool TitleIdOk(const std::wstring& id) {
    if (id.size() != 16) return false;
    for (const wchar_t c : id)
        if (!iswxdigit(c)) return false;
    return true;
}

std::string SwitchGame(const std::wstring& titleId) {
    std::string id = Utf8(titleId);
    for (auto& c : id) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    return "NX" + id;
}

}

Ps3CacheReport SendPs3Cache(const std::wstring& root, const std::string& account, const std::string& session, const std::wstring& serial) {
    if (!SerialOk(serial) || account.empty() || session.empty()) return {};
    int files = 0;
    const std::string raw = PackPs3Cache(CacheFolder(root, serial), &files);
    return SendPack(root, account, session, Utf8(serial), raw, files);
}

Ps3CacheReport FetchPs3Cache(const std::wstring& root, const std::string& account, const std::string& session, const std::wstring& serial) {
    if (!SerialOk(serial) || account.empty() || session.empty()) return {};
    return FetchPacks(root, account, session, Utf8(serial), [&](const std::string& bytes) { return UnpackPs3Cache(bytes, CacheFolder(root, serial)); });
}

bool SwitchCacheShared(const std::wstring& root) { return ReadIni(Ini(root), L"Ranga", L"cache_switch", L"1") != L"0"; }

void SetSwitchCacheShared(const std::wstring& root, bool on) {
    EnsureUnicodeIni(Ini(root));
    WritePrivateProfileStringW(L"Ranga", L"cache_switch", on ? L"1" : L"0", Ini(root).c_str());
}

int MergeSwitchCache(const std::string& theirs, const std::wstring& file) {
    std::vector<std::pair<size_t, size_t>> their, our;
    if (!SwitchEntries(theirs, their)) return -1;
    std::string mine = ReadBytes(file);
    const bool fresh = mine.empty();
    if (fresh) mine = theirs.substr(0, 12);
    // Only a file of the same version: Eden deletes one of another version, so a friend's from another Eden never
    // costs this PC its own.
    else if (!SwitchEntries(mine, our) || mine.compare(0, 12, theirs, 0, 12) != 0) return -1;
    std::set<std::string> have;
    for (const auto& [at, size] : our) have.insert(LocalHash(mine.substr(at, size)));
    std::string added;
    int count = 0;
    for (const auto& [at, size] : their) {
        std::string entry = theirs.substr(at, size);
        if (!have.insert(LocalHash(entry)).second) continue;
        added += entry;
        ++count;
    }
    if (count == 0) return 0;
    // Appended, the way Eden itself writes it: what was there stays byte for byte.
    MakeFolders(fs::path(file).parent_path().wstring());
    const HANDLE handle = CreateFileW(file.c_str(), FILE_APPEND_DATA, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return -1;
    const std::string out = (fresh ? mine : std::string()) + added;
    DWORD put = 0;
    const bool ok = WriteFile(handle, out.data(), static_cast<DWORD>(out.size()), &put, nullptr) && put == out.size();
    CloseHandle(handle);
    return ok ? count : -1;
}

Ps3CacheReport SendSwitchCache(const std::wstring& root, const std::string& account, const std::string& session, const std::wstring& titleId) {
    if (!TitleIdOk(titleId) || account.empty() || session.empty()) return {};
    const std::string raw = ReadBytes(SwitchCacheFile(root, titleId));
    std::vector<std::pair<size_t, size_t>> entries;
    // Only a file Ranga can read entry by entry goes: the friends merge it that way.
    if (raw.size() > kMaxRaw || !SwitchEntries(raw, entries) || entries.empty()) return {};
    return SendPack(root, account, session, SwitchGame(titleId), raw, static_cast<int>(entries.size()));
}

Ps3CacheReport FetchSwitchCache(const std::wstring& root, const std::string& account, const std::string& session, const std::wstring& titleId) {
    if (!TitleIdOk(titleId) || account.empty() || session.empty()) return {};
    const std::wstring file = SwitchCacheFile(root, titleId);
    return FetchPacks(root, account, session, SwitchGame(titleId), [&](const std::string& bytes) { return MergeSwitchCache(bytes, file); });
}

}
