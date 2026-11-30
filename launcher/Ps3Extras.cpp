#include "Ps3Extras.hpp"
#include "Common.hpp"
#include "Http.hpp"
#include "Library.hpp"
#include "Systems.hpp"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cctype>
#include <cstring>
#include <ctime>
#include <filesystem>

namespace Ranga {

namespace {

namespace fs = std::filesystem;

std::wstring Rpcs3(const std::wstring& root) { return root + L"\\bios\\retroarch\\rpcs3"; }

bool WriteText(const std::wstring& path, const std::string& text) {
    MakeFolders(fs::path(path).parent_path().wstring());
    FILE* file = _wfopen(path.c_str(), L"wb");
    if (file == nullptr) return false;
    const bool ok = std::fwrite(text.data(), 1, text.size(), file) == text.size();
    std::fclose(file);
    return ok;
}

// Runs Ranga Retro with the PS3 core; the log it wrote, and its exit code (-1 when it did not start or was stopped).
int RunCore(const std::wstring& root, const std::wstring& rom, const std::wstring& title, const std::vector<std::wstring>& options, bool hidden, DWORD timeout,
            std::string& log) {
    const System* system = FindSystem(L"PS3");
    if (system == nullptr) return -1;
    wchar_t temp[MAX_PATH] = L"";
    GetTempPathW(MAX_PATH, temp);
    const std::wstring logFile = std::wstring(temp) + L"ranga-ps3-" + std::to_wstring(GetTickCount64()) + L".log";
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE out = CreateFileW(logFile.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) return -1;
    STARTUPINFOW startup{sizeof(startup)};
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = startup.hStdError = out;
    PROCESS_INFORMATION process{};
    std::wstring command = L"\"" + root + L"\\ranga_retro.exe\" --core \"" + NativeCorePath(root, *system) + L"\" " +
                           (rom.empty() ? std::wstring(L"--no-game") : L"--rom \"" + rom + L"\"") + L" --title \"" + title + L"\" --system \"" + root + L"\\bios\\retroarch\"";
    for (const auto& option : options) command += L" --option \"" + option + L"\"";
    if (hidden) SetEnvironmentVariableW(L"RANGA_RETRO_ESCONDIDO", L"1");
    const bool started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, root.c_str(), &startup, &process);
    if (hidden) SetEnvironmentVariableW(L"RANGA_RETRO_ESCONDIDO", nullptr);
    CloseHandle(out);
    if (!started) return -1;
    const bool ended = WaitForSingleObject(process.hProcess, timeout) == WAIT_OBJECT_0;
    if (!ended) TerminateProcess(process.hProcess, 1);
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hProcess);
    CloseHandle(process.hThread);
    log = ReadBytes(logFile);
    DeleteFileW(logFile.c_str());
    return ended ? static_cast<int>(code) : -1;
}

std::vector<std::string> After(const std::string& text, const std::string& mark) {
    std::vector<std::string> found;
    for (size_t at = text.find(mark); at != std::string::npos; at = text.find(mark, at + 1)) {
        const size_t from = at + mark.size();
        found.push_back(text.substr(from, text.find_first_of("\r\n", from) - from));
    }
    return found;
}

// Letters and digits only, lower case: "Call of Duty® Ghosts" and "Call of Duty Ghosts" are the same title.
std::string Plain(const std::string& text) {
    std::string out;
    for (const unsigned char c : text)
        if (std::isalnum(c)) out += static_cast<char>(std::tolower(c));
    return out;
}

std::string Between(const std::string& text, const std::string& open, const std::string& close, size_t from = 0) {
    const size_t a = text.find(open, from);
    if (a == std::string::npos) return "";
    const size_t b = text.find(close, a + open.size());
    return b == std::string::npos ? "" : text.substr(a + open.size(), b - a - open.size());
}

std::string Unescape(std::string text) {
    const std::pair<const char*, const char*> entities[] = {{"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}};
    for (const auto& [from, to] : entities)
        for (size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + 1)) text.replace(at, std::strlen(from), to);
    return text;
}

}

std::wstring InstallPs3Packages(const std::wstring& root, const std::vector<std::wstring>& files) {
    if (files.empty()) return L"";
    std::wstring list;
    for (const auto& file : files) list += (list.empty() ? L"" : L"|") + file;
    std::string log;
    const int code = RunCore(root, L"", L"Pacotes do PS3", {L"rpcs3_instalar_pkg=" + list}, false, 30 * 60 * 1000, log);
    const auto done = After(log, "[pkg] instalado: "), failed = After(log, "[pkg] erro: ");
    if (code == 0 && !done.empty()) {
        std::wstring what;
        for (const auto& one : done) what += (what.empty() ? L"" : L", ") + Wide(one);
        return L"Instalado: " + what + L". Vale quando o jogo abrir de novo.";
    }
    if (!failed.empty()) return L"Não deu: " + Wide(failed.front()) + L".";
    return code < 0 ? L"Não deu: a instalação passou de 30 minutos ou não abriu." : L"Não deu: a instalação parou sem dizer por quê.";
}

bool Ps3Prepared(const Game& game) { return Exists(game.workspace + L"\\ps3-preparado.txt"); }

std::wstring PreparePs3Game(const std::wstring& root, const Game& game) {
    std::string log;
    // Hidden, at a lower priority, so the PC stays usable; a big game can take a long while the first time.
    const int code = RunCore(root, game.folder, L"Preparando " + game.title, {L"rpcs3_preparar=ligado"}, true, 60 * 60 * 1000, log);
    if (code == 0 && log.find("[preparar] pronto") != std::string::npos) {
        WriteText(game.workspace + L"\\ps3-preparado.txt", std::to_string(std::time(nullptr)));
        return L"Pronto: o jogo já está preparado para este PC e abre direto.";
    }
    if (const auto failed = After(log, "[preparar] erro: "); !failed.empty()) return L"Não deu para preparar: " + Wide(failed.front()) + L".";
    return code < 0 ? L"Não deu para preparar: passou de uma hora." : L"Não deu para preparar (o jogo fechou antes).";
}

Ps3Compat ReadPs3Compat(const Game& game) {
    Ps3Compat compat;
    const std::string text = ReadBytes(game.workspace + L"\\ps3-compat.txt");
    const size_t tab = text.find('\t');
    if (tab == std::string::npos) return compat;
    compat.status = text.substr(0, tab);
    const size_t tab2 = text.find('\t', tab + 1);
    compat.date = text.substr(tab + 1, tab2 == std::string::npos ? std::string::npos : tab2 - tab - 1);
    return compat;
}

Ps3Compat FetchPs3Compat(const Game& game) {
    const std::wstring kept = game.workspace + L"\\ps3-compat.txt";
    const std::string text = ReadBytes(kept);
    if (const size_t last = text.rfind('\t'); last != std::string::npos && std::time(nullptr) - std::atoll(text.c_str() + last + 1) < 7 * 24 * 3600) return ReadPs3Compat(game);
    if (game.serial.empty()) return {};
    const HttpResult got = HttpRequest("GET", "https://rpcs3.net/compatibility?api=v1&g=" + Utf8(game.serial), "", "", "RangaEmu", 20000);
    if (got.status != 200) return ReadPs3Compat(game);
    Ps3Compat compat;
    // The answer lists every edition of the title; this one is under its own serial.
    if (const size_t at = got.body.find("\"" + Utf8(game.serial) + "\""); at != std::string::npos) {
        const size_t end = got.body.find('}', at);
        compat.status = JsonString(got.body.substr(at, end - at), "status");
        compat.date = JsonString(got.body.substr(at, end - at), "date");
    }
    WriteText(kept, compat.status + "\t" + compat.date + "\t" + std::to_string(std::time(nullptr)));
    return compat;
}

const char* Ps3CompatName(const std::string& status) {
    if (status == "Playable") return "Jogável";
    if (status == "Ingame") return "Entra no jogo";
    if (status == "Intro") return "Só a abertura";
    if (status == "Loadable") return "Só carrega";
    if (status == "Nothing") return "Não abre";
    return "Sem teste";
}

const char* Ps3CompatText(const std::string& status) {
    if (status == "Playable") return "Dá para jogar do começo ao fim, com no máximo problemas pequenos.";
    if (status == "Ingame") return "Chega no jogo, mas tem problemas que podem atrapalhar ou impedir de terminar.";
    if (status == "Intro") return "Passa só dos menus ou dos vídeos do começo.";
    if (status == "Loadable") return "Abre, mas fica na tela preta ou trava antes do menu.";
    if (status == "Nothing") return "Não abre no RPCS3 de hoje.";
    return "O pessoal do RPCS3 ainda não testou esse jogo (ou essa versão dele).";
}

std::vector<Ps3Trophy> Ps3Trophies(const std::wstring& root, const Game& game) {
    std::vector<Ps3Trophy> trophies;
    const std::string wanted = Plain(Utf8(game.title));
    std::error_code error;
    for (fs::directory_iterator it(Rpcs3(root) + L"\\dev_hdd0\\home\\00000001\\trophy", error), end; !error && it != end; it.increment(error)) {
        const std::string conf = ReadBytes(it->path().wstring() + L"\\TROPCONF.SFM");
        if (conf.empty() || Plain(Unescape(Between(conf, "<title-name>", "</title-name>"))) != wanted) continue;
        // TROPUSR.DAT: big-endian tables; the type 6 one has, per trophy, its id and whether it was won.
        const std::string usr = ReadBytes(it->path().wstring() + L"\\TROPUSR.DAT");
        const auto u32 = [&usr](size_t at) {
            return at + 4 > usr.size() ? 0u : static_cast<unsigned>(static_cast<unsigned char>(usr[at])) << 24 | static_cast<unsigned char>(usr[at + 1]) << 16 |
                                                   static_cast<unsigned char>(usr[at + 2]) << 8 | static_cast<unsigned char>(usr[at + 3]);
        };
        std::vector<bool> won;
        const unsigned tables = u32(8);
        for (unsigned t = 0; t < tables && t < 8; ++t) {
            const size_t header = 0x30 + t * 0x20;
            if (u32(header) != 6) continue;
            const unsigned size = u32(header + 4), count = u32(header + 12);
            const size_t offset = static_cast<size_t>(u32(header + 16)) << 32 | u32(header + 20);
            for (unsigned i = 0; i < count && i < 1024; ++i) {
                const size_t entry = offset + i * (static_cast<size_t>(size) + 16);
                const unsigned id = u32(entry + 16);
                if (id >= won.size()) won.resize(id + 1);
                if (id < 1024) won[id] = u32(entry + 20) != 0;
            }
        }
        for (size_t at = conf.find("<trophy "); at != std::string::npos; at = conf.find("<trophy ", at + 1)) {
            Ps3Trophy trophy;
            const std::string head = conf.substr(at, conf.find('>', at) - at);
            const unsigned id = static_cast<unsigned>(std::atoi(Between(head, "id=\"", "\"").c_str()));
            trophy.grade = Between(head, "ttype=\"", "\"").empty() ? 'B' : Between(head, "ttype=\"", "\"")[0];
            trophy.hidden = Between(head, "hidden=\"", "\"") == "yes";
            trophy.name = Unescape(Between(conf, "<name>", "</name>", at));
            trophy.detail = Unescape(Between(conf, "<detail>", "</detail>", at));
            trophy.unlocked = id < won.size() && won[id];
            trophies.push_back(trophy);
        }
        break;
    }
    return trophies;
}

std::wstring Ps3SavesFolder(const std::wstring& root) { return Rpcs3(root) + L"\\dev_hdd0\\home\\00000001\\savedata"; }

std::vector<std::wstring> Ps3Saves(const std::wstring& root, const std::wstring& serial) {
    std::vector<std::wstring> saves;
    if (serial.empty()) return saves;
    std::error_code error;
    for (fs::directory_iterator it(Ps3SavesFolder(root), error), end; !error && it != end; it.increment(error)) {
        const std::wstring name = it->path().filename().wstring();
        if (it->is_directory(error) && name.rfind(serial, 0) == 0) saves.push_back(name);
    }
    std::sort(saves.begin(), saves.end());
    return saves;
}

std::wstring ImportPs3Save(const std::wstring& root, const std::wstring& folder) {
    if (!Exists(folder + L"\\PARAM.SFO")) return L"Essa pasta não é um save de PS3 (falta o PARAM.SFO dentro dela).";
    const std::wstring name = fs::path(folder).filename().wstring(), target = Ps3SavesFolder(root) + L"\\" + name;
    std::error_code error;
    if (IsDirectory(target)) {
        // The save already here goes aside with the date, so bringing one in never loses the other.
        const std::wstring aside = Rpcs3(root) + L"\\saves-guardados\\" + name + L"-" + std::to_wstring(std::time(nullptr));
        MakeFolders(fs::path(aside).parent_path().wstring());
        fs::rename(target, aside, error);
        if (error) return L"Não deu para guardar o save que já estava aqui: " + Wide(error.message());
    }
    MakeFolders(Ps3SavesFolder(root));
    fs::copy(folder, target, fs::copy_options::recursive, error);
    if (error) return L"Não deu para copiar o save: " + Wide(error.message());
    return L"Save " + name + L" trazido. Saves de um PS3 de verdade só funcionam se não forem protegidos pelo console.";
}

std::wstring Ps3LatestState(const std::wstring& root, const std::wstring& serial) {
    if (serial.empty()) return L"";
    std::wstring newest;
    fs::file_time_type when{};
    std::error_code error;
    for (fs::directory_iterator it(Rpcs3(root) + L"\\savestates\\" + serial, error), end; !error && it != end; it.increment(error)) {
        const std::wstring name = it->path().filename().wstring();
        if (name.find(L".SAVESTAT") == std::wstring::npos) continue;
        const auto stamp = it->last_write_time(error);
        if (newest.empty() || stamp > when) newest = it->path().wstring(), when = stamp;
    }
    return newest;
}

void PrunePs3States(const std::wstring& root, const std::wstring& serial, size_t keep) {
    if (serial.empty()) return;
    std::vector<std::pair<fs::file_time_type, fs::path>> states;
    std::error_code error;
    for (fs::directory_iterator it(Rpcs3(root) + L"\\savestates\\" + serial, error), end; !error && it != end; it.increment(error))
        if (it->path().filename().wstring().find(L".SAVESTAT") != std::wstring::npos) states.push_back({it->last_write_time(error), it->path()});
    std::sort(states.begin(), states.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t i = keep; i < states.size(); ++i) fs::remove(states[i].second, error);
}

}
