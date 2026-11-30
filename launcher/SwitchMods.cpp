#include "SwitchMods.hpp"
#include "Common.hpp"
#include "Library.hpp"
#include "Media.hpp"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <filesystem>

namespace Ranga {

namespace {

namespace fs = std::filesystem;

constexpr size_t kMaxZip = 1024ull * 1024 * 1024;  // a mod's zip read whole into memory

std::wstring Upper(std::wstring text) {
    for (auto& c : text) c = static_cast<wchar_t>(towupper(c));
    return text;
}

std::wstring OffFolder(const std::wstring& root, const std::wstring& titleId) {
    return root + L"\\bios\\retroarch\\eden\\load-desligados\\" + Upper(titleId);
}

bool IsModPart(const std::wstring& name) {
    const std::wstring low = Lower(name);
    return low == L"exefs" || low == L"romfs" || low == L"cheats";
}

// A name the player can read and Windows takes: no path characters, not empty, not "." or "..".
std::wstring CleanName(std::wstring name) {
    for (auto& c : name)
        if (c < 32 || wcschr(L"<>:\"/\\|?*", c) != nullptr) c = L'_';
    while (!name.empty() && (name.back() == L' ' || name.back() == L'.')) name.pop_back();
    if (name.empty() || name == L"." || name == L"..") name = L"Mod";
    return name.substr(0, 80);
}

std::wstring FreeName(const std::wstring& root, const std::wstring& titleId, const std::wstring& wanted) {
    const std::wstring base = CleanName(wanted);
    std::wstring name = base;
    for (int i = 2; IsDirectory(SwitchModsFolder(root, titleId) + L"\\" + name) || IsDirectory(OffFolder(root, titleId) + L"\\" + name); ++i)
        name = base + L" (" + std::to_wstring(i) + L")";
    return name;
}

// The folder of a mod inside what the player chose: itself, or the first folder below (up to 5 levels, as in
// "Mod\atmosphere\contents\0100...\romfs") that has exefs, romfs or cheats.
std::wstring FindModRoot(const fs::path& folder, int depth = 0) {
    std::error_code error;
    std::vector<fs::path> children;
    for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
        if (!it->is_directory(error)) continue;
        if (IsModPart(it->path().filename().wstring())) return folder.wstring();
        children.push_back(it->path());
    }
    if (depth >= 5) return L"";
    std::sort(children.begin(), children.end());
    for (const auto& child : children)
        if (std::wstring found = FindModRoot(child, depth + 1); !found.empty()) return found;
    return L"";
}

bool WriteAll(const std::wstring& path, const char* data, size_t size) {
    std::error_code error;
    fs::create_directories(fs::path(path).parent_path(), error);
    FILE* file = _wfopen(path.c_str(), L"wb");
    if (file == nullptr) return false;
    const bool ok = std::fwrite(data, 1, size, file) == size;
    std::fclose(file);
    return ok;
}

struct ZipItem {
    std::string name;  // with '/'
    unsigned method = 0;
    size_t packed = 0, unpacked = 0, data = 0;
};

// The entries of a zip held in memory (stored or Deflate, not zip64): false when it is not a zip Ranga can read.
bool ZipItems(const std::string& zip, std::vector<ZipItem>& items) {
    const auto u16 = [&](size_t at) { return at + 2 <= zip.size() ? static_cast<unsigned>(static_cast<unsigned char>(zip[at]) | static_cast<unsigned char>(zip[at + 1]) << 8) : 0u; };
    const auto u32 = [&](size_t at) { return static_cast<size_t>(u16(at)) | static_cast<size_t>(u16(at + 2)) << 16; };
    if (zip.size() < 22) return false;
    size_t end = std::string::npos;
    for (size_t at = zip.size() - 22, stop = zip.size() > 65557 ? zip.size() - 65557 : 0;; --at) {
        if (zip.compare(at, 4, "PK\x05\x06", 4) == 0) { end = at; break; }
        if (at == stop) break;
    }
    if (end == std::string::npos) return false;
    const size_t count = u16(end + 10), size = u32(end + 12), offset = u32(end + 16);
    if (count == 0xFFFF || offset == 0xFFFFFFFF || size > end) return false;
    const size_t start = end - size, shift = start - offset;
    size_t at = start;
    for (size_t i = 0; i < count; ++i) {
        if (at + 46 > end || zip.compare(at, 4, "PK\x01\x02", 4) != 0) return false;
        ZipItem item;
        item.method = u16(at + 10);
        const unsigned nameLength = u16(at + 28), extra = u16(at + 30), comment = u16(at + 32);
        item.packed = u32(at + 20);
        item.unpacked = u32(at + 24);
        const size_t local = u32(at + 42) + shift;
        item.name = zip.substr(at + 46, nameLength);
        std::replace(item.name.begin(), item.name.end(), '\\', '/');
        at += 46 + nameLength + extra + comment;
        if (local + 30 > zip.size() || zip.compare(local, 4, "PK\x03\x04", 4) != 0) return false;
        item.data = local + 30 + u16(local + 26) + u16(local + 28);
        if (item.data + item.packed > zip.size()) return false;
        items.push_back(item);
    }
    return true;
}

// A path inside the zip that stays inside the mod's folder: no "..", no drive, no leading slash.
bool SafePath(const std::string& path) {
    if (path.empty() || path[0] == '/' || path.find(':') != std::string::npos) return false;
    size_t start = 0;
    while (start <= path.size()) {
        size_t end = path.find('/', start);
        if (end == std::string::npos) end = path.size();
        const std::string piece = path.substr(start, end - start);
        if (piece == "..") return false;
        start = end + 1;
    }
    return true;
}

std::wstring AddZip(const std::wstring& root, const std::wstring& titleId, const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return L"Não deu para abrir o arquivo.";
    if (data.nFileSizeHigh != 0 || data.nFileSizeLow > kMaxZip) return L"Esse zip é grande demais para o Ranga abrir: extraia ele e escolha a pasta.";
    const std::string zip = ReadBytes(path);
    std::vector<ZipItem> items;
    if (!ZipItems(zip, items)) return L"O Ranga não consegue abrir esse zip (talvez seja .7z ou .rar com outro nome): extraia ele e escolha a pasta.";
    // The mod's root: the shortest prefix whose next part is exefs, romfs or cheats.
    std::string prefix;
    bool found = false;
    for (const auto& item : items) {
        size_t start = 0;
        while (true) {
            const size_t slash = item.name.find('/', start);
            if (slash == std::string::npos) break;
            const std::wstring part = Wide(item.name.substr(start, slash - start));
            if (IsModPart(part)) {
                const std::string candidate = item.name.substr(0, start);
                if (!found || candidate.size() < prefix.size()) prefix = candidate, found = true;
                break;
            }
            start = slash + 1;
        }
    }
    if (!found) return L"Esse zip não tem as pastas de um mod de Switch (exefs, romfs ou cheats).";
    std::wstring name = fs::path(path).stem().wstring();
    name = FreeName(root, titleId, name);
    const std::wstring target = SwitchModsFolder(root, titleId) + L"\\" + name;
    int written = 0;
    for (const auto& item : items) {
        if (item.name.compare(0, prefix.size(), prefix) != 0 || item.name.back() == '/') continue;
        const std::string rel = item.name.substr(prefix.size());
        if (!SafePath(rel)) continue;
        std::string body;
        if (item.method == 0) body = zip.substr(item.data, item.packed);
        else if (item.method != 8 || !InflateRaw(zip.substr(item.data, item.packed), item.unpacked, body)) return L"Uma parte desse zip não abriu (" + Wide(item.name) + L"): extraia ele e escolha a pasta.";
        std::wstring file = target + L"\\" + Wide(rel);
        std::replace(file.begin(), file.end(), L'/', L'\\');
        if (!WriteAll(file, body.data(), body.size())) return L"Não deu para gravar " + Wide(rel) + L".";
        ++written;
    }
    return written > 0 ? L"" : L"Esse zip não tem arquivos de mod.";
}

}

std::wstring SwitchModsFolder(const std::wstring& root, const std::wstring& titleId) {
    return root + L"\\bios\\retroarch\\eden\\load\\" + Upper(titleId);
}

std::vector<SwitchMod> ListSwitchMods(const std::wstring& root, const std::wstring& titleId) {
    std::vector<SwitchMod> mods;
    for (const bool on : {true, false}) {
        std::error_code error;
        for (fs::directory_iterator it(on ? SwitchModsFolder(root, titleId) : OffFolder(root, titleId), error), end; !error && it != end; it.increment(error)) {
            if (!it->is_directory(error)) continue;
            SwitchMod mod;
            mod.name = it->path().filename().wstring();
            mod.on = on;
            mod.code = IsDirectory(it->path().wstring() + L"\\exefs");
            mod.files = IsDirectory(it->path().wstring() + L"\\romfs");
            mod.cheats = IsDirectory(it->path().wstring() + L"\\cheats");
            mods.push_back(mod);
        }
    }
    std::sort(mods.begin(), mods.end(), [](const SwitchMod& a, const SwitchMod& b) { return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0; });
    return mods;
}

std::wstring SetSwitchModOn(const std::wstring& root, const std::wstring& titleId, const std::wstring& name, bool on) {
    const std::wstring from = (on ? OffFolder(root, titleId) : SwitchModsFolder(root, titleId)) + L"\\" + name;
    const std::wstring toFolder = on ? SwitchModsFolder(root, titleId) : OffFolder(root, titleId);
    MakeFolders(toFolder);
    if (!MoveFileExW(from.c_str(), (toFolder + L"\\" + name).c_str(), 0)) return L"Não deu para mover o mod (ele está aberto em outro programa?).";
    return L"";
}

std::wstring AddSwitchMod(const std::wstring& root, const std::wstring& titleId, const std::wstring& path) {
    if (Lower(fs::path(path).extension().wstring()) == L".zip") return AddZip(root, titleId, path);
    if (!IsDirectory(path)) return L"Escolha a pasta do mod ou o .zip dele.";
    const std::wstring source = FindModRoot(fs::path(path));
    if (source.empty()) return L"Essa pasta não tem as pastas de um mod de Switch (exefs, romfs ou cheats).";
    const std::wstring target = SwitchModsFolder(root, titleId) + L"\\" + FreeName(root, titleId, fs::path(path).filename().wstring());
    std::error_code error;
    fs::create_directories(target, error);
    for (fs::directory_iterator it(source, error), end; !error && it != end; it.increment(error)) {
        if (!it->is_directory(error) || !IsModPart(it->path().filename().wstring())) continue;
        fs::copy(it->path(), fs::path(target) / it->path().filename(), fs::copy_options::recursive, error);
        if (error) return L"Não deu para copiar o mod: " + Wide(error.message());
    }
    return L"";
}

std::wstring AddSwitchCheat(const std::wstring& root, const std::wstring& titleId, const std::wstring& file) {
    const std::wstring stem = fs::path(file).stem().wstring();
    bool buildId = stem.size() == 16;
    for (const wchar_t c : stem) buildId = buildId && iswxdigit(c);
    if (!buildId)
        return L"O nome do arquivo de cheat precisa ser o código da versão do jogo (16 letras e números, como 3CA12DFAAF9C82DA.txt), "
               L"que é como os sites de cheat entregam. Renomeie e tente de novo.";
    const std::string text = ReadBytes(file);
    if (text.empty() || text.find('[') == std::string::npos) return L"Esse arquivo não parece um cheat de Switch (falta o [nome] de cada cheat).";
    const std::wstring target = SwitchModsFolder(root, titleId) + L"\\" + FreeName(root, titleId, L"Cheats " + Upper(stem)) + L"\\cheats\\" + Upper(stem) + L".txt";
    return WriteAll(target, text.data(), text.size()) ? L"" : L"Não deu para gravar o cheat.";
}


std::wstring SwitchAmiiboFolder(const std::wstring& root) { return root + L"\\bios\\retroarch\\eden\\amiibo"; }

std::vector<std::wstring> ListSwitchAmiibo(const std::wstring& root) {
    std::vector<std::wstring> files;
    std::error_code error;
    for (fs::directory_iterator it(SwitchAmiiboFolder(root), error), end; !error && it != end; it.increment(error)) {
        if (it->is_regular_file(error) && Lower(it->path().extension().wstring()) == L".bin") files.push_back(it->path().filename().wstring());
    }
    std::sort(files.begin(), files.end(), [](const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
    return files;
}

bool SwitchAmiiboKeys(const std::wstring& root) { return Exists(root + L"\\bios\\retroarch\\eden\\keys\\key_retail.bin"); }

std::wstring AddSwitchAmiibo(const std::wstring& root, const std::vector<std::wstring>& files) {
    int added = 0;
    bool keys = false;
    std::wstring refused;
    for (const auto& file : files) {
        std::error_code error;
        const std::wstring name = fs::path(file).filename().wstring();
        if (_wcsicmp(name.c_str(), L"key_retail.bin") == 0) {
            MakeFolders(root + L"\\bios\\retroarch\\eden\\keys");
            fs::copy_file(file, root + L"\\bios\\retroarch\\eden\\keys\\key_retail.bin", fs::copy_options::overwrite_existing, error);
            keys = !error;
            continue;
        }
        // An amiibo dump is 540, 532 or 572 bytes (NTAG215, with or without its password or signature).
        const auto size = fs::file_size(file, error);
        if (error || (size != 540 && size != 532 && size != 572)) {
            refused += (refused.empty() ? L"" : L", ") + name;
            continue;
        }
        MakeFolders(SwitchAmiiboFolder(root));
        fs::copy_file(file, SwitchAmiiboFolder(root) + L"\\" + name, fs::copy_options::overwrite_existing, error);
        if (!error) ++added;
    }
    std::wstring said;
    if (added > 0) said = std::to_wstring(added) + (added == 1 ? L" amiibo adicionado." : L" amiibos adicionados.");
    if (keys) said += (said.empty() ? L"" : L" ") + std::wstring(L"Chave dos amiibos (key_retail.bin) colocada.");
    if (!refused.empty()) said += (said.empty() ? L"" : L" ") + std::wstring(L"Não são amiibo (tamanho errado): ") + refused + L".";
    return said.empty() ? L"Nada foi adicionado." : said;
}

std::wstring SwitchSaveFolder(const std::wstring& root, const std::wstring& titleId) {
    const std::wstring users = root + L"\\bios\\retroarch\\eden\\nand\\user\\save\\0000000000000000";
    std::wstring found;
    fs::file_time_type newest{};
    std::error_code error;
    for (fs::directory_iterator it(users, error), end; !error && it != end; it.increment(error)) {
        const std::wstring save = it->path().wstring() + L"\\" + Upper(titleId);
        if (!IsDirectory(save)) continue;
        const auto when = fs::last_write_time(save, error);
        // The profile that played last: the one whose save changed last.
        if (found.empty() || when > newest) found = save, newest = when;
    }
    return found;
}

std::wstring ImportSwitchSave(const std::wstring& root, const std::wstring& titleId, const std::wstring& folder) {
    std::error_code error;
    bool any = false;
    for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) any = true;
    if (!any) return L"Essa pasta está vazia.";
    std::wstring target = SwitchSaveFolder(root, titleId);
    if (target.empty()) {
        // Never saved here: the newest profile that is not the system's (all zeros).
        const std::wstring users = root + L"\\bios\\retroarch\\eden\\nand\\user\\save\\0000000000000000";
        fs::file_time_type newest{};
        std::wstring user;
        for (fs::directory_iterator it(users, error), end; !error && it != end; it.increment(error)) {
            const std::wstring name = it->path().filename().wstring();
            if (!it->is_directory(error) || name.find_first_not_of(L'0') == std::wstring::npos) continue;
            const auto when = fs::last_write_time(it->path(), error);
            if (user.empty() || when > newest) user = it->path().wstring(), newest = when;
        }
        if (user.empty()) return L"Abra o jogo uma vez antes (o Switch cria o perfil na primeira vez), depois traga o save.";
        target = user + L"\\" + Upper(titleId);
    } else {
        const std::wstring aside = root + L"\\bios\\retroarch\\eden\\saves-guardados\\" + Upper(titleId) + L"-" + std::to_wstring(std::time(nullptr));
        MakeFolders(fs::path(aside).parent_path().wstring());
        fs::copy(target, aside, fs::copy_options::recursive, error);
        if (error) return L"Não deu para guardar o save que já estava aqui: " + Wide(error.message());
        fs::remove_all(target, error);
    }
    MakeFolders(target);
    fs::copy(folder, target, fs::copy_options::recursive | fs::copy_options::overwrite_existing, error);
    if (error) return L"Não deu para copiar o save: " + Wide(error.message());
    return L"Save trazido. O que estava aqui antes ficou guardado em eden\\saves-guardados.";
}

}
