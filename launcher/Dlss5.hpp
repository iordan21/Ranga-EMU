#ifndef LAUNCHER_DLSS5_HPP
#define LAUNCHER_DLSS5_HPP

#include "Common.hpp"

#include <functional>
#include <string>
#include <vector>

// DLSS 5 the way DLSS 5 Swapper gives it to emulators: ReShade's Vulkan layer, the DLSS5-Feeder add-on and one neural
// add-on, all supplied by the user in addons\dlss5 beside this program. Nothing is installed in Windows: the layers are
// turned on only for the game's own process, through its environment, and the files put beside the game's executable are
// links listed in dlss5.placed in the workspace, so turning the option off takes away exactly those and nothing else.
namespace Ranga {

struct Dlss5Kit {
    bool ready = false;
    // Why the kit cannot be used yet; empty when it is ready.
    std::wstring problem;
    // Layer names for VK_INSTANCE_LAYERS, ReShade's last so the others sit above it.
    std::vector<std::wstring> layers;
};

std::wstring Dlss5Folder(const std::wstring& root);
Dlss5Kit InspectDlss5(const std::wstring& root);
// Makes the kit's folders and its LEIA-ME, so the user knows what goes where.
void CreateDlss5Folder(const std::wstring& root);
// Puts the kit's game files beside the executable in exeFolder and sets the layer variables; empty on success, otherwise
// why DLSS 5 could not be turned on.
std::wstring EnableDlss5(const std::wstring& root, const std::wstring& exeFolder, const std::wstring& workspace, const std::wstring& log);
// Takes away what EnableDlss5 put beside the executable and clears the layer variables.
void DisableDlss5(const std::wstring& exeFolder, const std::wstring& workspace);

// The video card games run on (the one with the most video memory): its name, PCI vendor (0x10DE NVIDIA, 0x1002 AMD,
// 0x8086 Intel) and, on an NVIDIA RTX, its series (20, 30, 40, 50; 0 otherwise). DLSS 5's neural model runs on RTX 50.
struct GpuInfo {
    std::wstring name;
    unsigned vendor = 0;
    int rtxSeries = 0;
};
GpuInfo DetectGpu();

// Dlss5Baixar.cpp: downloads the kit's pieces from their official places, each checked against a fixed SHA-256, into
// addons\dlss5; step says what it is doing. All but nvngx_dlssnr.dll, which no one may pass on. Empty on success.
// It blocks: run it off the thread that draws.
std::wstring DownloadDlss5(const std::wstring& root, const std::function<void(const std::wstring&)>& step);
// A nvngx_dlssnr.dll already on this PC (DLSS 5 Swapper's or 1ClickDLSS5's) that PlaceDlssnr takes, or empty.
std::wstring FindDlssnr();
// Copies the player's nvngx_dlssnr.dll into the kit: any copy that is a 64-bit DLL, by the owner's choice; changedCopy
// says when NVIDIA's signature does not hold for it (a modified copy, as DLSS 5 Swapper's), for a warning. Empty on success.
std::wstring PlaceDlssnr(const std::wstring& root, const std::wstring& path, bool* changedCopy = nullptr);

}

#endif
