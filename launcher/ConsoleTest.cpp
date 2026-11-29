#include "ConsoleTest.hpp"
#include "Common.hpp"
#include "Library.hpp"
#include "Systems.hpp"

#include <windows.h>

#include <cstdio>
#include <filesystem>

namespace Ranga {

namespace {

// What one run says: how the process ended and what its log has.
struct Run {
    bool started = false, ended = false;
    DWORD code = 0;
    std::string log;
};

Run RunGame(const std::wstring& root, const System& system, const Game& game, const std::wstring& folder, int seconds) {
    Run run;
    const std::wstring log = folder + L"\\" + system.id + L".log", saves = folder + L"\\saves-" + system.id;
    MakeFolders(saves);
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    const HANDLE out = CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) return run;
    std::wstring command = L"\"" + root + L"\\ranga_retro.exe\" --core \"" + NativeCorePath(root, system) + L"\" --rom \"" + game.folder + L"\" --title \"Teste do Ranga\" --system \"" +
                           root + L"\\bios\\retroarch\" --saves \"" + saves + L"\"";
    STARTUPINFOW startup{sizeof(startup)};
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = out;
    startup.hStdError = out;
    PROCESS_INFORMATION process{};
    SetEnvironmentVariableW(L"RANGA_RETRO_QUIT_AFTER_MS", std::to_wstring(seconds * 1000).c_str());
    run.started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr, root.c_str(), &startup, &process) != 0;
    SetEnvironmentVariableW(L"RANGA_RETRO_QUIT_AFTER_MS", nullptr);
    CloseHandle(out);
    if (!run.started) return run;
    // The time to play plus what a first start may take (a PS3 or Switch game prepares its code once).
    run.ended = WaitForSingleObject(process.hProcess, (seconds + 240) * 1000) == WAIT_OBJECT_0;
    if (!run.ended) TerminateProcess(process.hProcess, 99);
    GetExitCodeProcess(process.hProcess, &run.code);
    CloseHandle(process.hProcess);
    CloseHandle(process.hThread);
    run.log = ReadBytes(log);
    return run;
}

std::wstring Verdict(const Run& run, bool& ok) {
    ok = false;
    if (!run.started) return L"FALHOU: o ranga_retro.exe não abriu";
    if (!run.ended) return L"FALHOU: travou (não fechou sozinho em tempo)";
    const size_t first = run.log.find("primeiro quadro aos ");
    if (first == std::string::npos) return L"FALHOU: não desenhou nenhum quadro (código " + std::to_wstring(run.code) + L")";
    if (run.code != 0) {
        wchar_t text[64];
        swprintf(text, 64, L"FALHOU: fechou com erro 0x%08lX", run.code);
        return text;
    }
    ok = true;
    const std::string ms = run.log.substr(first + 20, run.log.find(' ', first + 20) - first - 20);
    return L"ok (primeiro quadro aos " + Wide(ms) + L" ms)";
}

}

ConsoleTestResult TestConsoles(const std::wstring& root, int seconds) {
    ConsoleTestResult result;
    Library library(root);
    library.Load();
    wchar_t temp[MAX_PATH] = L"";
    GetTempPathW(MAX_PATH, temp);
    const std::wstring folder = std::wstring(temp) + L"ranga-teste-consoles";
    std::error_code error;
    std::filesystem::remove_all(folder, error);
    MakeFolders(folder);
    for (const System& system : Systems()) {
        if (system.nativeCore.empty() || !Exists(NativeCorePath(root, system))) continue;
        const Game* chosen = nullptr;
        for (const Game& game : library.Games())
            if (game.system == system.id && GameAvailable(game)) {
                chosen = &game;
                break;
            }
        std::wstring line = Wide(system.name) + L": ";
        if (chosen == nullptr) {
            line += L"sem jogo aqui para testar";
            ++result.untested;
        } else {
            bool ok = false;
            const Run first = RunGame(root, system, *chosen, folder, seconds);
            std::wstring said = Verdict(first, ok);
            // A crash only on closing, after the game drew (Eden's, now and then, 29/11/2026), gets one more try; the
            // report keeps the first one, so it is not hidden.
            if (!ok && first.ended && first.log.find("primeiro quadro aos ") != std::string::npos) {
                const std::wstring again = Verdict(RunGame(root, system, *chosen, folder, seconds), ok);
                said = ok ? again + L" na 2ª tentativa (na 1ª: " + said + L")" : said + L"; de novo: " + again;
            }
            line += said + L" — " + chosen->title;
            ++(ok ? result.passed : result.failed);
        }
        result.report += line + L"\r\n";
    }
    result.report += L"\r\n" + std::to_wstring(result.passed) + L" ok, " + std::to_wstring(result.failed) + L" falharam, " + std::to_wstring(result.untested) +
                     L" sem jogo. Os logs ficam em " + folder + L".\r\n";
    return result;
}

}
