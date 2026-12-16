#include "Addon.hpp"
#include "Common.hpp"
#include "Library.hpp"
#include "Systems.hpp"
#include "Update.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>

namespace Ranga {

namespace {

namespace fs = std::filesystem;

constexpr char kMagic[] = "RANGA-ADDON-1\n";
constexpr size_t kMagicSize = sizeof(kMagic) - 1, kSignatureSize = 64;
// The consoles that come as add-ons.
constexpr const wchar_t* kAddonSystems[] = {L"SWITCH"};

struct Entry {
    std::string sha256;
    uint64_t size = 0;
    std::wstring path;
};

struct Closer {
    void operator()(FILE* file) const { std::fclose(file); }
};
using File = std::unique_ptr<FILE, Closer>;

File Open(const std::wstring& path, const wchar_t* mode) { return File(_wfopen(path.c_str(), mode)); }

std::wstring Folder(const std::wstring& root, const std::string& id) { return root + L"\\complementos\\" + Wide(id); }

bool GoodId(const std::string& id) {
    return !id.empty() && id.size() < 40 && std::all_of(id.begin(), id.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
}

// A core, or a file of the add-on's own folder: nothing else of the PC can be written.
bool GoodPath(const std::string& id, const std::wstring& path) {
    const std::wstring lower = Lower(path), tail = L"_libretro.dll", own = L"complementos\\" + Wide(id) + L"\\";
    if (lower.find_first_of(L"/:*?\"<>|") != std::wstring::npos || lower.find(L"..") != std::wstring::npos) return false;
    std::wstring name;
    if (lower.rfind(L"cores\\", 0) == 0) {
        name = lower.substr(6);
        return IsAddonCore(name) && name.find(L'\\') == std::wstring::npos;
    }
    if (lower.rfind(own, 0) != 0) return false;
    name = lower.substr(own.size());
    return !name.empty() && name.find(L'\\') == std::wstring::npos && (name.ends_with(L".txt") || name.ends_with(L".zip"));
}

bool ReadList(const std::string& list, ConsoleAddon& addon, std::vector<Entry>& files) {
    bool first = true;
    for (size_t start = 0; start < list.size();) {
        size_t stop = list.find('\n', start);
        if (stop == std::string::npos) stop = list.size();
        const std::string line = list.substr(start, stop - start);
        start = stop + 1;
        if (first) {
            if (line != "ranga-addon 1") return false;
            first = false;
            continue;
        }
        const size_t space = line.find(' ');
        if (space == std::string::npos) continue;
        const std::string key = line.substr(0, space), value = line.substr(space + 1);
        if (key == "id") addon.id = value;
        else if (key == "nome") addon.name = value;
        else if (key == "versao") addon.version = value;
        else if (key == "sistema") addon.system = value;
        else if (key == "conteudo") {
            const size_t second = value.find(' '), third = second == std::string::npos ? second : value.find(' ', second + 1);
            if (second != 64 || third == std::string::npos) return false;
            files.push_back({value.substr(0, 64), std::strtoull(value.c_str() + second + 1, nullptr, 10), Wide(value.substr(third + 1))});
        }
    }
    if (!GoodId(addon.id) || addon.name.empty() || files.empty()) return false;
    return std::all_of(files.begin(), files.end(), [&](const Entry& file) { return GoodPath(addon.id, file.path); });
}

// size bytes from one open file to another.
bool CopyBytes(FILE* from, FILE* to, uint64_t size) {
    std::vector<char> block(1 << 20);
    while (size > 0) {
        const size_t want = static_cast<size_t>(std::min<uint64_t>(size, block.size()));
        if (std::fread(block.data(), 1, want, from) != want || std::fwrite(block.data(), 1, want, to) != want) return false;
        size -= want;
    }
    return true;
}

}

bool IsAddonSystem(const std::wstring& system) {
    return std::any_of(std::begin(kAddonSystems), std::end(kAddonSystems), [&](const wchar_t* id) { return system == id; });
}

bool AddonMissing(const std::wstring& root, const std::wstring& id) {
    if (!IsAddonSystem(id)) return false;
    const System* system = FindSystem(id);
    return system != nullptr && !Exists(NativeCorePath(root, *system));
}

bool IsAddonCore(const std::wstring& fileName) {
    const std::wstring name = Lower(fileName);
    return std::any_of(std::begin(kAddonSystems), std::end(kAddonSystems), [&](const wchar_t* id) {
        const System* system = FindSystem(id);
        return system != nullptr && name == system->nativeCore + L"_libretro.dll";
    });
}

std::vector<ConsoleAddon> InstalledAddons(const std::wstring& root) {
    std::vector<ConsoleAddon> found;
    std::error_code error;
    for (fs::directory_iterator it(root + L"\\complementos", error), end; !error && it != end; it.increment(error)) {
        ConsoleAddon addon;
        std::vector<Entry> files;
        if (!ReadList(ReadBytes(it->path().wstring() + L"\\addon.txt"), addon, files)) continue;
        if (Lower(it->path().filename().wstring()) != Wide(addon.id)) continue;
        // Its core gone (deleted by hand): the console does not show, so neither does the add-on.
        if (AddonMissing(root, Wide(addon.system))) continue;
        found.push_back(addon);
    }
    return found;
}

std::wstring InstallAddon(const std::wstring& root, const std::wstring& path, ConsoleAddon& addon) {
    const File file = Open(path, L"rb");
    if (!file) return L"Não deu para abrir o arquivo do add-on.";
    char head[kMagicSize + 8] = {};
    if (std::fread(head, 1, sizeof(head), file.get()) != sizeof(head) || std::string(head, kMagicSize) != kMagic) return L"Este arquivo não é um add-on do Ranga.";
    const unsigned long size = std::strtoul(std::string(head + kMagicSize, 8).c_str(), nullptr, 16);
    std::string signature(kSignatureSize, '\0'), list(size <= (1u << 20) ? size : 0, '\0');
    if (list.empty() || std::fread(signature.data(), 1, signature.size(), file.get()) != signature.size() ||
        std::fread(list.data(), 1, list.size(), file.get()) != list.size())
        return L"O arquivo do add-on está incompleto: peça de novo.";
    if (!SignedByRanga(list, signature)) return L"O add-on não tem a assinatura do Ranga: nada foi instalado.";
    std::vector<Entry> files;
    if (!ReadList(list, addon, files)) return L"Este add-on é de outra versão do Ranga: atualize o Ranga e tente de novo.";

    // Everything goes to a folder aside first; only a whole, checked add-on replaces what is here.
    const std::wstring staging = root + L"\\complementos\\.novo";
    RemoveFolderTree(staging);
    MakeFolders(staging);
    std::wstring problem;
    for (size_t i = 0; i < files.size() && problem.empty(); ++i) {
        const std::wstring to = staging + L"\\" + std::to_wstring(i);
        bool copied = false;
        if (const File out = Open(to, L"wb")) copied = CopyBytes(file.get(), out.get(), files[i].size) && std::fflush(out.get()) == 0;
        if (!copied) problem = L"O arquivo do add-on está incompleto, ou o disco está cheio: nada foi instalado.";
        else if (Sha256OfFile(to) != files[i].sha256) problem = L"O arquivo do add-on está estragado: peça de novo. Nada foi instalado.";
    }
    if (problem.empty()) {
        std::vector<std::pair<std::wstring, bool>> done; // the place, and whether something was there
        const auto undo = [&] {
            for (auto it = done.rbegin(); it != done.rend(); ++it) {
                DeleteFileW(it->first.c_str());
                if (it->second) MoveFileExW((it->first + L".old").c_str(), it->first.c_str(), MOVEFILE_REPLACE_EXISTING);
            }
        };
        MakeFolders(root + L"\\cores");
        MakeFolders(Folder(root, addon.id));
        for (size_t i = 0; i < files.size() && problem.empty(); ++i) {
            const std::wstring to = root + L"\\" + files[i].path;
            const bool had = Exists(to);
            if (had && !MoveFileExW(to.c_str(), (to + L".old").c_str(), MOVEFILE_REPLACE_EXISTING)) {
                problem = L"O add-on está em uso: feche o jogo e tente de novo.";
                break;
            }
            done.push_back({to, had});
            if (!MoveFileExW((staging + L"\\" + std::to_wstring(i)).c_str(), to.c_str(), 0)) problem = L"Não deu para gravar " + files[i].path + L".";
        }
        if (problem.empty()) {
            const File out = Open(Folder(root, addon.id) + L"\\addon.txt", L"wb");
            if (!out || std::fwrite(list.data(), 1, list.size(), out.get()) != list.size()) problem = L"Não deu para gravar a lista do add-on.";
        }
        if (!problem.empty()) undo();
        else for (const auto& [to, had] : done) if (had) DeleteFileW((to + L".old").c_str());
    }
    RemoveFolderTree(staging);
    return problem;
}

std::wstring RemoveAddon(const std::wstring& root, const std::string& id) {
    if (!GoodId(id)) return L"Add-on desconhecido.";
    ConsoleAddon addon;
    std::vector<Entry> files;
    if (!ReadList(ReadBytes(Folder(root, id) + L"\\addon.txt"), addon, files) || addon.id != id) return L"Add-on desconhecido.";
    // The cores first: one in use stops here, with the add-on still whole.
    for (const Entry& file : files) {
        const std::wstring at = root + L"\\" + file.path;
        if (Exists(at) && !DeleteFileW(at.c_str())) return L"O add-on está em uso: feche o jogo e tente de novo.";
    }
    DeleteFileW((Folder(root, id) + L"\\addon.txt").c_str());
    RemoveDirectoryW(Folder(root, id).c_str());
    return L"";
}

std::wstring BuildSwitchAddon(const std::wstring& root, const std::string& version, const std::wstring& folder, std::wstring& made) {
    const std::vector<std::wstring> paths = {L"cores\\eden_libretro.dll", L"complementos\\switch\\licenca.txt", L"complementos\\switch\\codigo-fonte.zip"};
    if (version.empty() || version.find_first_not_of("0123456789.") != std::string::npos) return L"A versão do add-on é só número (1.0).";
    std::string list = "ranga-addon 1\nid switch\nnome Nintendo Switch\nversao " + version + "\nsistema SWITCH\n";
    for (const std::wstring& path : paths) {
        const std::wstring at = root + L"\\" + path;
        if (!Exists(at)) return L"Falta " + path + L".";
        list += "conteudo " + Sha256OfFile(at) + " " + std::to_string(FileSize(at)) + " " + Utf8(path) + "\n";
    }
    std::string signature;
    if (const std::wstring error = SignWithRangaKey(root, list, signature); !error.empty()) return error;
    MakeFolders(folder);
    made = folder + L"\\Ranga-addon-switch-" + Wide(version) + L".rangaaddon";
    const File out = Open(made, L"wb");
    char size[9];
    std::snprintf(size, sizeof(size), "%08x", static_cast<unsigned>(list.size()));
    const std::string head = std::string(kMagic, kMagicSize) + size + signature + list;
    bool good = out && std::fwrite(head.data(), 1, head.size(), out.get()) == head.size();
    for (const std::wstring& path : paths) {
        const File in = Open(root + L"\\" + path, L"rb");
        good = good && in && CopyBytes(in.get(), out.get(), static_cast<uint64_t>(FileSize(root + L"\\" + path)));
    }
    return good ? L"" : L"Não deu para gravar o add-on.";
}

}
