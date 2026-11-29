#include "Ps3Patches.hpp"
#include "Common.hpp"
#include "Http.hpp"
#include "Library.hpp"
#include "Systems.hpp"
#include "Update.hpp"

#include <windows.h>

#include <cstdio>
#include <filesystem>

namespace Ranga {

namespace {

// The patch engine version RPCS3 asks for (Utilities/bin_patch.h patch_engine_version).
constexpr const char* kPatchUrl = "https://rpcs3.net/compatibility?patch&api=v1&v=1.2";

std::wstring ListFile(const std::wstring& workspace) { return workspace + L"\\ps3-patches.txt"; }

bool WriteWhole(const std::wstring& path, const std::string& bytes) {
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), error);
    FILE* file = _wfopen(path.c_str(), L"wb");
    if (file == nullptr) return false;
    const bool ok = std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
    std::fclose(file);
    return ok;
}

}

std::wstring Ps3PatchFile(const std::wstring& root) { return root + L"\\bios\\retroarch\\rpcs3\\patches\\patch.yml"; }

std::string DownloadPs3Patches(const std::wstring& root) {
    const HttpResult got = HttpRequest("GET", kPatchUrl, "", "", "RangaEmu", 60000);
    if (got.status != 200) return got.status == 0 ? "O site do RPCS3 não respondeu. Confira a internet." : "O site do RPCS3 respondeu com erro " + std::to_string(got.status) + ".";
    const std::string text = JsonString(got.body, "patch"), sha = JsonString(got.body, "sha256");
    if (text.empty() || sha.size() != 64) return "O site do RPCS3 mandou uma resposta que o Ranga não entendeu.";
    // Checked before it replaces anything: a file that does not match its SHA-256 never goes in.
    const std::wstring target = Ps3PatchFile(root), fresh = target + L".novo";
    if (!WriteWhole(fresh, text)) return "Não deu para gravar a lista de patches.";
    if (Sha256OfFile(fresh) != sha) {
        DeleteFileW(fresh.c_str());
        return "A lista de patches veio diferente do que o site do RPCS3 diz; nada foi trocado.";
    }
    if (!MoveFileExW(fresh.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) return "Não deu para colocar a lista de patches no lugar.";
    return "";
}

std::vector<Ps3Patch> ReadPs3Patches(const std::wstring& workspace) {
    std::vector<Ps3Patch> list;
    const std::string text = ReadBytes(ListFile(workspace));
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(start, end - start);
        start = end + 1;
        const size_t a = line.find('\t'), b = a == std::string::npos ? a : line.find('\t', a + 1);
        if (a == std::string::npos || a == 0) continue;
        list.push_back({line.substr(0, a), b == std::string::npos ? line.substr(a + 1) : line.substr(a + 1, b - a - 1),
                        b == std::string::npos ? "" : line.substr(b + 1)});
    }
    return list;
}

namespace {

constexpr const char* kConfigUrl = "https://api.rpcs3.net/config/?api=v1";
constexpr const char* kConfigMark = "# Ranga: configuração recomendada para este jogo (banco oficial do RPCS3)";

std::wstring CustomConfigFile(const std::wstring& root, const std::wstring& serial) {
    return root + L"\\bios\\retroarch\\rpcs3\\config\\custom_configs\\config_" + serial + L".yml";
}

// Only what is about the game: the core, the picture and the sound. Out: the renderer (the core draws only with
// Vulkan inside Ranga's window), the resolution scale (Ranga's quality picks it), the sound's backend, and the
// keyboard/camera/mic/folders sections, which are Ranga's.
std::string FilterConfig(const std::string& yaml, bool keepAniso) {
    std::string out, section;
    bool skipping = false;
    size_t start = 0;
    while (start < yaml.size()) {
        size_t end = yaml.find('\n', start);
        if (end == std::string::npos) end = yaml.size();
        std::string line = yaml.substr(start, end - start);
        start = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find_first_not_of(' ') == std::string::npos) continue;
        const size_t indent = line.find_first_not_of(' ');
        const std::string key = line.substr(indent, line.find(':', indent) == std::string::npos ? std::string::npos : line.find(':', indent) - indent);
        if (indent == 0) {
            section = key;
            skipping = section != "Core" && section != "Video" && section != "Audio";
        } else if (indent == 2) {
            skipping = section != "Core" && section != "Video" && section != "Audio";
            if (key == "Renderer" || key == "Resolution Scale" || (key == "Anisotropic Filter Override" && !keepAniso)) skipping = true;
        }
        if (indent > 2 && skipping) continue;
        if (!skipping) out += line + "\n";
    }
    // A section left without anything under it goes too.
    std::string clean;
    start = 0;
    while (start < out.size()) {
        const size_t end = out.find('\n', start);
        const std::string line = out.substr(start, end - start);
        start = end + 1;
        if (line[0] != ' ' && (start >= out.size() || out[start] != ' ')) continue;
        clean += line + "\n";
    }
    return clean;
}

}

std::wstring Ps3ConfigDbFile(const std::wstring& root) { return root + L"\\bios\\retroarch\\rpcs3\\config\\config_database.json"; }

std::string DownloadPs3ConfigDb(const std::wstring& root) {
    const HttpResult got = HttpRequest("GET", kConfigUrl, "", "", "RangaEmu", 30000);
    if (got.status != 200) return got.status == 0 ? "O site do RPCS3 não respondeu. Confira a internet." : "O site do RPCS3 respondeu com erro " + std::to_string(got.status) + ".";
    // RPCS3 itself takes it only with return_code 0 and a "games" object; the same here, before replacing anything.
    const size_t code = got.body.find("\"return_code\"");
    const size_t value = code == std::string::npos ? code : got.body.find_first_not_of(" :", code + 13);
    if (value == std::string::npos || got.body[value] != '0' || got.body.find("\"games\"") == std::string::npos)
        return "O site do RPCS3 mandou uma resposta que o Ranga não entendeu.";
    const std::wstring target = Ps3ConfigDbFile(root), fresh = target + L".novo";
    if (!WriteWhole(fresh, got.body)) return "Não deu para gravar a lista de configurações.";
    if (!MoveFileExW(fresh.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) return "Não deu para colocar a lista de configurações no lugar.";
    return "";
}

void RefreshPs3ConfigDb(const std::wstring& root) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (GetFileAttributesExW(Ps3ConfigDbFile(root).c_str(), GetFileExInfoStandard, &data)) {
        FILETIME now{};
        GetSystemTimeAsFileTime(&now);
        const auto ticks = [](const FILETIME& time) { return (static_cast<unsigned long long>(time.dwHighDateTime) << 32) | time.dwLowDateTime; };
        if (ticks(now) - ticks(data.ftLastWriteTime) < 7ull * 24 * 3600 * 10000000) return;
    }
    DownloadPs3ConfigDb(root);
}

std::string Ps3RecommendedConfig(const std::wstring& root, const std::wstring& serial, bool keepAniso) {
    if (serial.empty()) return "";
    const std::string text = ReadBytes(Ps3ConfigDbFile(root));
    const size_t at = text.find("\"" + Utf8(serial) + "\"");
    if (at == std::string::npos) return "";
    // The game's own object: its "config" comes before the next game's key closes it.
    const size_t close = text.find('}', at);
    const size_t config = text.find("\"config\"", at);
    if (config == std::string::npos || config > close) return "";
    return FilterConfig(JsonString(text, "config", at), keepAniso);
}

void ApplyPs3RecommendedConfig(const std::wstring& root, const std::wstring& serial, bool on, bool keepAniso) {
    if (serial.empty()) return;
    const std::wstring path = CustomConfigFile(root, serial);
    const std::string existing = ReadBytes(path);
    const bool ours = existing.rfind(kConfigMark, 0) == 0;
    if (!existing.empty() && !ours) return;
    const std::string config = on ? Ps3RecommendedConfig(root, serial, keepAniso) : "";
    if (config.empty()) {
        if (ours) DeleteFileW(path.c_str());
        return;
    }
    const std::string whole = std::string(kConfigMark) + "\n" + config;
    if (whole != existing) WriteWhole(path, whole);
}

std::vector<Ps3Patch> ListPs3Patches(const std::wstring& root, const std::wstring& serial, const std::wstring& workspace, std::string& error) {
    const System* system = FindSystem(L"PS3");
    if (system == nullptr || serial.empty()) {
        error = "Esse jogo não tem o código (serial) que os patches usam.";
        return {};
    }
    if (!Exists(Ps3PatchFile(root))) {
        if (const std::string why = DownloadPs3Patches(root); !why.empty()) {
            error = why;
            return {};
        }
    }
    MakeFolders(workspace);
    const std::wstring out = ListFile(workspace);
    DeleteFileW(out.c_str());
    std::wstring command = L"\"" + root + L"\\ranga_retro.exe\" --core \"" + NativeCorePath(root, *system) + L"\" --no-game --title \"Patches do PS3\" --system \"" + root +
                           L"\\bios\\retroarch\" --option \"rpcs3_listar_patches=" + serial + L"|" + out + L"\"";
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, root.c_str(), &startup, &process)) {
        error = "O ranga_retro.exe não abriu.";
        return {};
    }
    const bool ended = WaitForSingleObject(process.hProcess, 120000) == WAIT_OBJECT_0;
    if (!ended) TerminateProcess(process.hProcess, 1);
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hProcess);
    CloseHandle(process.hThread);
    if (!ended || code != 0 || !Exists(out)) {
        error = "Não deu para ler os patches desse jogo.";
        return {};
    }
    return ReadPs3Patches(workspace);
}

}
