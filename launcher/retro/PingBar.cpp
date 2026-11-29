#include "PingBar.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <icmpapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <thread>

namespace PingBar {

namespace {

HWND g_game = nullptr, g_tag = nullptr;
std::thread g_thread;
std::atomic<bool> g_stop{false};
std::atomic<int> g_serverMs{-1};
std::atomic<bool> g_tried{false};
ULONGLONG g_drawnAt = 0;
int g_shownMs = -2;
bool g_shownFriend = false;

// One round trip to host: ICMP first; when the host does not answer it (many tunnels and clouds drop it), a TCP
// connection to port, which comes back accepted or refused after about one round trip. -1 when neither answered.
int Measure(const sockaddr_in& address, unsigned short port) {
    if (HANDLE icmp = IcmpCreateFile(); icmp != INVALID_HANDLE_VALUE) {
        char data[8] = "ranga";
        char reply[sizeof(ICMP_ECHO_REPLY) + sizeof(data) + 8];
        const DWORD got = IcmpSendEcho(icmp, address.sin_addr.S_un.S_addr, data, sizeof(data), nullptr, reply, sizeof(reply), 1000);
        IcmpCloseHandle(icmp);
        const auto* echo = reinterpret_cast<const ICMP_ECHO_REPLY*>(reply);
        if (got > 0 && echo->Status == IP_SUCCESS) return static_cast<int>(echo->RoundTripTime);
    }
    if (port == 0) return -1;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return -1;
    u_long nonBlocking = 1;
    ioctlsocket(s, FIONBIO, &nonBlocking);
    sockaddr_in to = address;
    to.sin_port = htons(port);
    const auto from = std::chrono::steady_clock::now();
    connect(s, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
    fd_set writable, failed;
    FD_ZERO(&writable);
    FD_ZERO(&failed);
    FD_SET(s, &writable);
    FD_SET(s, &failed);
    timeval wait{1, 0};
    const int ready = select(0, nullptr, &writable, &failed, &wait);
    const int ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - from).count());
    closesocket(s);
    // Accepted or refused, the answer came from the server; only silence (the wait ran out) says nothing.
    return ready > 0 ? ms : -1;
}

void Measuring(std::string target) {
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    unsigned short port = 0;
    std::string host = target;
    if (const size_t colon = target.rfind(':'); colon != std::string::npos) {
        host = target.substr(0, colon);
        port = static_cast<unsigned short>(std::atoi(target.c_str() + colon + 1));
    }
    sockaddr_in address{};
    bool resolved = false;
    while (!g_stop) {
        if (!resolved) {
            addrinfo hints{}, *found = nullptr;
            hints.ai_family = AF_INET;
            if (getaddrinfo(host.c_str(), nullptr, &hints, &found) == 0 && found != nullptr) {
                address = *reinterpret_cast<sockaddr_in*>(found->ai_addr);
                resolved = true;
            }
            if (found != nullptr) freeaddrinfo(found);
        }
        if (resolved) {
            const int ms = Measure(address, port);
            // A single slow answer is not the link: the shown value moves halfway toward each new one.
            const int before = g_serverMs;
            g_serverMs = ms < 0 ? -1 : before < 0 ? ms : (before + ms) / 2;
        }
        g_tried = true;
        for (int i = 0; i < 20 && !g_stop; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    WSACleanup();
}

LRESULT CALLBACK TagProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCHITTEST) return HTTRANSPARENT;
    if (message == WM_PAINT) {
        PAINTSTRUCT paint;
        HDC dc = BeginPaint(window, &paint);
        RECT all;
        GetClientRect(window, &all);
        HBRUSH back = CreateSolidBrush(RGB(17, 18, 22));
        FillRect(dc, &all, back);
        DeleteObject(back);
        const int ms = g_shownMs;
        const COLORREF dot = ms < 0 ? RGB(139, 141, 147) : ms < 80 ? RGB(70, 167, 88) : ms < 150 ? RGB(245, 165, 36) : RGB(229, 72, 77);
        const int h = all.bottom;
        HBRUSH brush = CreateSolidBrush(dot);
        HGDIOBJ old = SelectObject(dc, brush);
        SelectObject(dc, GetStockObject(NULL_PEN));
        Ellipse(dc, h / 3, h / 3, h / 3 + h / 3 + 1, h / 3 + h / 3 + 1);
        SelectObject(dc, old);
        DeleteObject(brush);
        // Four bars, as on a phone: how many lit says the same as the colour.
        const int lit = ms < 0 ? 0 : ms < 50 ? 4 : ms < 100 ? 3 : ms < 150 ? 2 : 1;
        for (int i = 0; i < 4; ++i) {
            const int barH = h / 6 + i * h / 8, x = h + i * (h / 5);
            RECT bar{x, h - h / 4 - barH, x + h / 7, h - h / 4};
            HBRUSH fill = CreateSolidBrush(i < lit ? dot : RGB(60, 62, 70));
            FillRect(dc, &bar, fill);
            DeleteObject(fill);
        }
        HFONT font = CreateFontW(-h * 11 / 20, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HGDIOBJ oldFont = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(232, 232, 234));
        std::wstring text = ms < 0 ? std::wstring(g_tried ? L"sem resposta" : L"medindo...") : std::to_wstring(ms) + L" ms";
        if (g_shownFriend && ms >= 0) text += L" (amigo)";
        RECT place{h + 4 * (h / 5) + h / 4, 0, all.right - h / 4, h};
        DrawTextW(dc, text.c_str(), -1, &place, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, oldFont);
        DeleteObject(font);
        EndPaint(window, &paint);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

}

void Start(HWND game, const std::string& target) {
    if (game == nullptr || target.empty() || g_tag != nullptr) return;
    g_game = game;
    WNDCLASSW type{};
    type.lpfnWndProc = TagProc;
    type.hInstance = GetModuleHandleW(nullptr);
    type.lpszClassName = L"RangaRetroPing";
    type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&type);
    // Owned by the game window: above it, below anything else; clicks go through to the game.
    g_tag = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, type.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, game, nullptr,
                            type.hInstance, nullptr);
    if (g_tag == nullptr) return;
    SetLayeredWindowAttributes(g_tag, 0, 215, LWA_ALPHA);
    g_stop = false;
    g_thread = std::thread(Measuring, target);
}

void Tick(int friendMs) {
    if (g_tag == nullptr) return;
    const ULONGLONG now = GetTickCount64();
    if (now - g_drawnAt < 500) return;
    g_drawnAt = now;
    // Only while the game window is shown and not minimized.
    if (!IsWindowVisible(g_game) || IsIconic(g_game)) {
        ShowWindow(g_tag, SW_HIDE);
        return;
    }
    RECT client;
    GetClientRect(g_game, &client);
    POINT corner{0, 0};
    ClientToScreen(g_game, &corner);
    const int h = std::max(22, static_cast<int>(client.bottom / 30));
    const int w = h * 6;
    const int margin = h / 2;
    SetWindowPos(g_tag, nullptr, corner.x + margin, corner.y + margin, w, h, SWP_NOACTIVATE | SWP_NOZORDER | SWP_SHOWWINDOW);
    const bool useFriend = friendMs >= 0;
    const int ms = useFriend ? friendMs : g_serverMs.load();
    if (ms != g_shownMs || useFriend != g_shownFriend) {
        g_shownMs = ms;
        g_shownFriend = useFriend;
        InvalidateRect(g_tag, nullptr, FALSE);
    }
}

void Stop() {
    g_stop = true;
    if (g_thread.joinable()) g_thread.join();
    if (g_tag != nullptr) DestroyWindow(g_tag);
    g_tag = nullptr;
}

}
