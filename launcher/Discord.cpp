#include "Discord.hpp"
#include "Common.hpp"
#include "Covers.hpp"
#include "Http.hpp"
#include "Media.hpp"
#include "PlayerProfile.hpp"
#include "Systems.hpp"

#include <windows.h>

#include <cstdint>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>

namespace Ranga::Discord {
namespace {

// O app "Ranga EMU" no Discord Developer Portal (conta do dono). Não é segredo: diz ao Discord de quem é o status, e
// o nome de lá é o que aparece em "Jogando ___".
constexpr char kClientId[] = "1583686131369640068";

std::mutex lock;
HANDLE pipe = INVALID_HANDLE_VALUE;
int nonce = 0;

std::wstring Ini(const std::wstring& root) { return root + L"\\engines.ini"; }

// Teste: RANGA_DISCORD_LOG=<arquivo> guarda o que vai e o que o Discord responde.
void Log(const std::string& line) {
    const wchar_t* path = _wgetenv(L"RANGA_DISCORD_LOG");
    if (path == nullptr) return;
    if (FILE* file = _wfopen(path, L"ab")) {
        std::fwrite(line.data(), 1, line.size(), file);
        std::fputc('\n', file);
        std::fclose(file);
    }
}

void Close() {
    if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe);
    pipe = INVALID_HANDLE_VALUE;
}

std::string Quote(const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (c == '\n') out += "\\n";
        else if (static_cast<unsigned char>(c) < 0x20) out += ' ';
        else out += c;
    }
    return out + "\"";
}

// O Discord recusa o status inteiro com um texto de mais de 128 bytes ou menos de 2: corta sem partir uma letra.
std::string Fit(std::string text) {
    if (text.size() > 128) {
        size_t cut = 125;
        while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
        text = text.substr(0, cut) + "...";
    }
    while (!text.empty() && text.size() < 2) text += ' ';
    return text;
}

bool Send(uint32_t op, const std::string& json) {
    if (pipe == INVALID_HANDLE_VALUE) return false;
    Log("-> " + json);
    std::string frame(8, '\0');
    const uint32_t size = static_cast<uint32_t>(json.size());
    std::memcpy(frame.data(), &op, 4);
    std::memcpy(frame.data() + 4, &size, 4);
    frame += json;
    DWORD written = 0;
    if (!WriteFile(pipe, frame.data(), static_cast<DWORD>(frame.size()), &written, nullptr) || written != frame.size()) {
        Close();
        return false;
    }
    return true;
}

// A resposta do Discord, esperando até waitMs sem ficar preso (só lê o que já chegou). Vazio: nada, ou o cano caiu.
std::string Answer(DWORD waitMs) {
    const ULONGLONG until = GetTickCount64() + waitMs;
    while (pipe != INVALID_HANDLE_VALUE) {
        DWORD available = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) {
            Close();
            return {};
        }
        if (available >= 8) {
            uint32_t header[2];
            DWORD got = 0;
            if (!ReadFile(pipe, header, 8, &got, nullptr) || got != 8 || header[1] > 64 * 1024) {
                Close();
                return {};
            }
            std::string body(header[1], '\0');
            DWORD done = 0;
            while (done < header[1]) {
                if (!ReadFile(pipe, body.data() + done, header[1] - done, &got, nullptr) || got == 0) {
                    Close();
                    return {};
                }
                done += got;
            }
            Log("<- " + body);
            if (header[0] == 2) Close(); // o Discord fechou: recusou, ou saiu
            return body;
        }
        if (GetTickCount64() >= until) return {};
        Sleep(20);
    }
    return {};
}

bool Connect() {
    // O Discord abre o primeiro número livre de 0 a 9 (há quem rode o normal e o PTB juntos).
    for (int i = 0; i < 10 && pipe == INVALID_HANDLE_VALUE; ++i) {
        const std::wstring name = L"\\\\.\\pipe\\discord-ipc-" + std::to_wstring(i);
        pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    }
    if (pipe == INVALID_HANDLE_VALUE) return false;
    if (!Send(0, std::string("{\"v\":1,\"client_id\":\"") + kClientId + "\"}")) return false;
    if (Answer(3000).find("\"READY\"") == std::string::npos) {
        Close();
        return false;
    }
    return true;
}

bool WriteAll(const std::wstring& path, const std::string& bytes) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    const bool ok = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &put, nullptr) && put == bytes.size();
    CloseHandle(file);
    return ok;
}

std::string FirstLine(const std::wstring& path) {
    std::string line = ReadBytes(path);
    line = line.substr(0, line.find_first_of("\r\n"));
    return line;
}

bool Https(const std::string& url) { return url.rfind("https://", 0) == 0 && url.size() <= 256; }

// O ícone do jogo que vem de dentro dele (Switch: icon.jpg, gravado pelo core; PS3: ICON0.PNG), mandado à central do
// Ranga (POST /icone), que o serve num link público: o Discord só mostra imagem por link. Precisa estar na conta do
// Ranga. O link fica em art\icone.txt com o tamanho e a data do arquivo, para não mandar de novo a cada jogo.
std::string UploadedIcon(const std::wstring& root, const Game& game) {
    const std::wstring art = game.workspace + L"\\art\\";
    std::wstring source;
    for (const wchar_t* name : {L"icon.jpg", L"icon.png", L"ICON0.PNG", L"boxart.png"}) {
        if (Exists(art + name)) { source = art + name; break; }
    }
    if (source.empty()) return {};
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (!GetFileAttributesExW(source.c_str(), GetFileExInfoStandard, &info)) return {};
    const std::string stamp = Utf8(FileName(source)) + " " + std::to_string(info.nFileSizeLow) + " " + std::to_string(info.ftLastWriteTime.dwLowDateTime);
    const std::string kept = ReadBytes(art + L"icone.txt");
    if (const size_t tab = kept.find('\t'); tab != std::string::npos && kept.substr(0, tab) == stamp) {
        const std::string url = kept.substr(tab + 1, kept.find_first_of("\r\n", tab) - tab - 1);
        if (Https(url)) return url;
    }
    const std::string central = CentralServer(root);
    if (central.rfind("https://", 0) != 0) return {};
    PlayerProfile profile;
    profile.Load(root);
    if (profile.session.empty()) return {};
    const std::string jpeg = SmallJpeg(source, 256);
    if (jpeg.empty() || jpeg.size() > 70 * 1024) return {};
    const HttpResult sent = CentralCall(root, "POST", "/icone", "dados\t" + Base64(jpeg) + "\n", profile.session, 8000);
    const std::string id = sent.status == 200 ? ReplyField(sent.body, "id") : std::string();
    Log("icone: " + std::to_string(sent.status) + " " + id);
    if (id.size() != 32) return {};
    const std::string url = central + "/icone/" + id + ".jpg";
    if (!Https(url)) return {};
    WriteAll(art + L"icone.txt", stamp + "\t" + url + "\n");
    return url;
}

// A imagem do status: a capa da libretro (art\boxart.url, gravado pelo Covers; ou achada de novo na lista guardada),
// senão o ícone do próprio jogo pela central; vazio: fica o logo do Ranga (a imagem "ranga" do app no portal).
std::string Picture(const std::wstring& root, const Game& game) {
    std::string url = FirstLine(game.workspace + L"\\art\\boxart.url");
    if (Https(url)) return url;
    if (Exists(BoxartFile(game)) && !CoverFolder(game.system, Extension(game.folder)).empty()) {
        url = LibretroBoxartUrl(root, game);
        if (Https(url)) {
            WriteAll(game.workspace + L"\\art\\boxart.url", url + "\n");
            return url;
        }
    }
    return UploadedIcon(root, game);
}

}

bool Enabled(const std::wstring& root) { return ReadIni(Ini(root), L"Ranga", L"discord", L"1") != L"0"; }

void SetEnabled(const std::wstring& root, bool on) {
    EnsureUnicodeIni(Ini(root));
    WritePrivateProfileStringW(L"Ranga", L"discord", on ? L"1" : L"0", Ini(root).c_str());
    if (!on) Stopped();
}

void Playing(const std::wstring& root, const Game& game) {
    if (!Enabled(root) || game.title.empty()) return;
    std::lock_guard guard(lock);
    if (pipe == INVALID_HANDLE_VALUE && !Connect()) return;
    const std::string console = SystemName(game.system);
    const std::string cover = Picture(root, game);
    std::string activity = "{\"type\":0,\"status_display_type\":2";
    activity += ",\"details\":" + Quote(Fit(Utf8(game.title)));
    if (!console.empty()) activity += ",\"state\":" + Quote(Fit(console));
    activity += ",\"timestamps\":{\"start\":" + std::to_string(static_cast<long long>(std::time(nullptr)) * 1000) + "}";
    // A capa grande e o logo do Ranga pequeno no canto; sem capa, o logo grande.
    if (!cover.empty())
        activity += ",\"assets\":{\"large_image\":" + Quote(cover) + ",\"large_text\":" + Quote(Fit(Utf8(game.title))) +
                    ",\"small_image\":\"ranga\",\"small_text\":\"Ranga EMU\"}";
    else activity += ",\"assets\":{\"large_image\":\"ranga\",\"large_text\":\"Ranga EMU\"}";
    activity += "}";
    const std::string json = "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":" + std::to_string(GetCurrentProcessId()) + ",\"activity\":" + activity +
                             "},\"nonce\":\"" + std::to_string(++nonce) + "\"}";
    if (Send(1, json)) Answer(1500);
}

void Stopped() {
    std::lock_guard guard(lock);
    if (pipe == INVALID_HANDLE_VALUE) return;
    // Tirar o status e fechar o cano: o Discord também tira ao ver o cano fechar, mas assim é na hora.
    if (Send(1, "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":" + std::to_string(GetCurrentProcessId()) + ",\"activity\":null},\"nonce\":\"" +
                    std::to_string(++nonce) + "\"}"))
        Answer(1000);
    Close();
}

}
