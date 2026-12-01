#include "Ps2Patches.hpp"
#include "Common.hpp"
#include "Http.hpp"
#include "Library.hpp"
#include "Media.hpp"
#include "Update.hpp"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace Ranga {

namespace {

constexpr const char* kUrl = "https://github.com/PCSX2/pcsx2/raw/v1.6.0/bin/cheats_ws.zip";
constexpr const char* kSha256 = "961ccd502c6c7f9c16e0f2ae7989171f06e267671dc3b1a859566274dcc6ce30";

bool WriteWhole(const std::wstring& path, const std::string& bytes) {
    FILE* file = _wfopen(path.c_str(), L"wb");
    if (file == nullptr) return false;
    const bool ok = std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
    std::fclose(file);
    return ok;
}

// A file name inside the zip that is a code: "<8 hex digits>.pnach", nothing else (no folders, no "..").
bool CodeName(const std::string& name) {
    if (name.size() != 14 || name.compare(8, 6, ".pnach") != 0) return false;
    return std::all_of(name.begin(), name.begin() + 8, [](unsigned char c) { return std::isxdigit(c) != 0; });
}

}

std::string EnsurePs2Widescreen(const std::wstring& root) {
    const std::wstring pcsx2 = root + L"\\bios\\retroarch\\pcsx2", codes = pcsx2 + L"\\cheats_ws", cheats = pcsx2 + L"\\cheats";
    const std::wstring done = codes + L"\\.ranga-pronto";
    if (Exists(done)) return "";
    const HttpResult got = HttpRequest("GET", kUrl, "", "", "RangaEmu", 60000);
    if (got.status != 200 || got.body.empty()) return got.status == 0 ? "sem resposta do GitHub" : "o GitHub respondeu " + std::to_string(got.status);
    const std::wstring zipFile = pcsx2 + L"\\cheats_ws.zip.novo";
    MakeFolders(pcsx2);
    if (!WriteWhole(zipFile, got.body)) return "não deu para gravar o pacote";
    const bool same = Sha256OfFile(zipFile) == kSha256;
    DeleteFileW(zipFile.c_str());
    if (!same) return "o pacote veio diferente do conferido; nada foi instalado";
    // The zip's entries (stored or Deflate, as PCSX2's is).
    const std::string& zip = got.body;
    const auto u16 = [&](size_t at) { return at + 2 <= zip.size() ? static_cast<unsigned>(static_cast<unsigned char>(zip[at]) | static_cast<unsigned char>(zip[at + 1]) << 8) : 0u; };
    const auto u32 = [&](size_t at) { return static_cast<size_t>(u16(at)) | static_cast<size_t>(u16(at + 2)) << 16; };
    size_t end = std::string::npos;
    for (size_t at = zip.size() - 22, stop = zip.size() > 65557 ? zip.size() - 65557 : 0;; --at) {
        if (zip.compare(at, 4, "PK\x05\x06", 4) == 0) { end = at; break; }
        if (at == stop) break;
    }
    if (end == std::string::npos) return "o pacote não abriu";
    MakeFolders(codes);
    MakeFolders(cheats);
    const size_t count = u16(end + 10);
    size_t at = u32(end + 16);
    int placed = 0;
    for (size_t i = 0; i < count && at + 46 <= end && zip.compare(at, 4, "PK\x01\x02", 4) == 0; ++i) {
        const unsigned method = u16(at + 10), nameLength = u16(at + 28), extra = u16(at + 30), comment = u16(at + 32);
        const size_t packed = u32(at + 20), unpacked = u32(at + 24), local = u32(at + 42);
        const std::string name = zip.substr(at + 46, nameLength);
        at += 46 + nameLength + extra + comment;
        if (!CodeName(name) || local + 30 > zip.size()) continue;
        const size_t data = local + 30 + u16(local + 26) + u16(local + 28);
        if (data + packed > zip.size()) continue;
        std::string body;
        if (method == 0) body = zip.substr(data, packed);
        else if (method != 8 || !InflateRaw(zip.substr(data, packed), unpacked, body)) continue;
        WriteWhole(codes + L"\\" + Wide(name), body);
        // The player's own cheats for a game stay: the widescreen code goes in only where there is none.
        const std::wstring own = cheats + L"\\" + Wide(name);
        if (!Exists(own)) WriteWhole(own, body);
        ++placed;
    }
    if (placed == 0) return "o pacote não tinha códigos";
    WriteWhole(done, std::to_string(placed) + " códigos de tela larga\n");
    return "";
}

}
