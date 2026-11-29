// The DLSS 5 kit made by Ranga itself (the button "Baixar o DLSS 5"): each piece from its official place, checked against
// the SHA-256 of the kit that works (C:\ps5\addons\dlss5 on 29/11/2026), and the video card it is meant for.
//
// Pieces and where they come from:
//   ReShade 6.8.0 with add-ons ........ reshade.me (BSD-3), the zip at the end of its setup read in the process
//   DLSS5-Feeder 1.17.0 ............... github.com/jlrouzies-fr/DLSS5-Feeder (its own releases page only: fakes exist)
//   RenoDX DLSS 5 add-on 6.5.3 ........ github.com/RankFTW/rhi-repo (RenoDX, MIT; the build DLSS 5 Swapper uses)
//   nvngx_dlss.dll 310.9.1 ............ github.com/NVIDIA/DLSS, NVIDIA's own
//   vort_Shaders, reshade-shaders ..... their GitHub repos (MIT / BSD), at a fixed commit
//   nvngx_dlssnr.dll .................. NOT downloaded: NVIDIA publishes it nowhere and does not allow passing it on. It is
//                                       taken from a DLSS 5 Swapper or 1ClickDLSS5 already on this PC, or the player
//                                       picks it. Any copy goes in, by the owner's choice (29/11/2026), as long as it is
//                                       a 64-bit DLL; one NVIDIA's signature does not hold for gets a warning (the copy
//                                       DLSS 5 Swapper ships was changed after NVIDIA signed it: HashMismatch).
#include "Dlss5.hpp"
#include "Http.hpp"
#include "Library.hpp"
#include "Media.hpp"
#include "Update.hpp"

#include <dxgi.h>
#include <softpub.h>
#include <wincrypt.h>
#include <wintrust.h>

#include <cstdio>
#include <cwctype>
#include <filesystem>

namespace Ranga {

namespace {

namespace fs = std::filesystem;

std::wstring LayerFolder(const std::wstring& root) { return Dlss5Folder(root) + L"\\camada"; }
std::wstring GameFolder(const std::wstring& root) { return Dlss5Folder(root) + L"\\jogo"; }

// Where a piece comes from: an archive (read with ZipEntry), or a plain file.
struct Source {
    const char* url;
    const char* sha256;  // of what is downloaded
    bool archive;
};

const Source kReShade = {"https://reshade.me/downloads/ReShade_Setup_6.8.0_Addon.exe", "afe4c8f13048306307983b8b3d41d5bf00a86820440b0e57dea10950e1176445", true};
const Source kFeeder = {"https://github.com/jlrouzies-fr/DLSS5-Feeder/releases/download/v1.17.0/DLSS5-Feeder-1.17.0.zip",
                        "11a96b36ae89ef75b3cff0e03849db35591143fe4df171986502905809469e12", true};
const Source kRenoDx = {"https://github.com/RankFTW/rhi-repo/releases/download/renodx-dlss5-6.5.3/renodx-dlss5_6.5.3.zip",
                        "553b1619b9e5ddfbcb4ebc7f2f3bffff9256a48a25b988f4817f5c63f4caa1de", true};

// One file of the kit: where it goes (under addons\dlss5), the archive it comes out of and its name there, or its own URL.
struct Piece {
    const wchar_t* target;
    const Source* from;     // nullptr: url is the file itself
    const char* inside;     // the file's path in the archive
    const char* url;
    const char* sha256;     // of the file as it lands
};

#define VORT "https://raw.githubusercontent.com/vortigern11/vort_Shaders/b410b9f0c0fbb83c8cb42164aaf1655fab386f4a/"
#define RSFX "https://raw.githubusercontent.com/crosire/reshade-shaders/fd0022170615ce0d8162d219bff07232fa6dd84f/"
#define SH L"jogo\\reshade-shaders\\"

const Piece kPieces[] = {
    {L"camada\\ReShade64.dll", &kReShade, "ReShade64.dll", nullptr, "0cee63f9c9f13f3ac909c5b4903f4dbb4b719a7ab3b4f13b0deaf83c814b94f7"},
    {L"camada\\ReShade64.json", &kReShade, "ReShade64.json", nullptr, "aa21713718843e531da396e2bfc80772c9cb3c369d6c30b836be6b0ae812d503"},
    {L"jogo\\dlss5-feed.addon64", &kFeeder, "dlss5-feed.addon64", nullptr, "6854d012eac307021cd31c978bafd42f1e22c5b7b2922c80e0a0010d428a3fd7"},
    {SH L"Shaders\\DLSS5_Feed.fx", &kFeeder, "reshade-shaders/Shaders/DLSS5_Feed.fx", nullptr, "c4ba1610df8e1593faa7c203d6d0517058d3a8ecf2dfda18ca67849844391456"},
    {L"jogo\\renodx-dlss5.addon64", &kRenoDx, "renodx-dlss5.addon64", nullptr, "342341f669f1d64e0c70c8593a07a2fab5075e073dfae97c331c9a6776260a0a"},
    {L"jogo\\nvngx_dlss.dll", nullptr, nullptr, "https://github.com/NVIDIA/DLSS/raw/v310.9.1/lib/Windows_x86_64/rel/nvngx_dlss.dll",
     "3975567b8943c53acce397f2b72380092f84f162d00b0d2c7d08a1025c563983"},
    {SH L"Shaders\\ReShade.fxh", nullptr, nullptr, RSFX "Shaders/ReShade.fxh", "6dabfbbaf968c3871905d2ea17f96572ff7b1cec01310b5d0e5252b66b30174f"},
    {SH L"Shaders\\ReShadeUI.fxh", nullptr, nullptr, RSFX "Shaders/ReShadeUI.fxh", "78adf672df47460297eb9fe6dd238d2aafa24510b52b84feb1a745dff70eb901"},
    {SH L"Shaders\\vort_Motion.fx", nullptr, nullptr, VORT "Shaders/vort_Motion.fx", "71ef3086ccf86792f5a333346eebb7b857434583712d3a51b9998db99e562edc"},
    {SH L"Shaders\\Includes\\vort_ACES.fxh", nullptr, nullptr, VORT "Shaders/Includes/vort_ACES.fxh", "967cb4914457f18cc91e8844e6f7ccef0b353e4091e38f9c8667d36d45309b61"},
    {SH L"Shaders\\Includes\\vort_Bloom.fxh", nullptr, nullptr, VORT "Shaders/Includes/vort_Bloom.fxh", "a3ab7942b73c61dcabe9b83ae42dafe65956c7a60d627aea27ede48a7cfb3c04"},
    {SH L"Shaders\\Includes\\vort_BlueNoise.fxh", nullptr, nullptr, VORT "Shaders/Includes/vort_BlueNoise.fxh", "a1eca01ddc6bdfef2b0c52601d297c59d7dabd71039d1489b7092532407cb455"},
    {SH L"Shaders\\Includes\\vort_ColorChanges.fxh", nullptr, nullptr, VORT "Shaders/Includes/vort_ColorChanges.fxh", "0cbd91dff9aa5ab615a206f56ba760378810a5540d4f2928e35138c7980b1538"},
    {SH L"Shaders\\Includes\\vort_ColorTex.fxh", nullptr, nullptr, VORT "Shaders/Includes/vort_ColorTex.fxh", "f5eef2db313c73b0419503295731c03bc4365fe1ed219f4afa618707b59e8d6c"},
    {SH L"Shaders\\Includes\\vort_Defs.fxh", nullptr, nullptr, VORT "Shaders/Includes/vort_Defs.fxh", "a00e99ece8b07899a7918a5248a2d603fd7f98882c795e3d31b9470cfe70a61c"},
    {SH L"Shaders\\Includes\\vort_Depth.fxh", nullptr, nullptr, VORT "Shaders/Includes/vort_Depth.fxh", "92d4f0a93b3945452c861e580117bb875bb594157694b3c8741790eaf3826205"},
    {SH L"Shaders\\Includes\\vort_Filters.fxh", nullptr, nullptr, VORT "Shaders/Includes/vort_Filters.fxh", "8d98a78f2fd7fe91f34bf4044d81094bd40fbb2c7b8f520ef66c5043f720f98d"},
    {SH L"Shaders\\Includes\\vort_HDRTex.fxh", nullptr, nullptr, VORT "Shaders/Includes/vort_HDRTex.fxh", "5d3d002a6d4d0fc6e67dcdd4a68497163268fbb590c7477220dac8f1293f916e"},
    {SH L"Shaders\\Includes\\vort_MotionBlur.fxh", nullptr, nullptr, VORT "Shaders/Includes/vort_MotionBlur.fxh", "67edbc5db1645d3c10c08375eb0bec0911c59c4fc1d3dde2d3e9c46a292ea35b"},
    {SH L"Shaders\\Includes\\vort_MotionBlur_Cheap.fxh", nullptr, nullptr, VORT "Shaders/Includes/vort_MotionBlur_Cheap.fxh", "0837c8151a50ef57c77bab7a3b14dd4c3b92354e4021ee37f54eb47f3f5589c7"},
    {SH L"Shaders\\Includes\\vort_MotionUtils.fxh", nullptr, nullptr, VORT "Shaders/Includes/vort_MotionUtils.fxh", "2d353b23cea6961ca40308a6aebf1e56d509485a728399d5f6b36427b7023027"},
    {SH L"Shaders\\Includes\\vort_MotionVectors.fxh", nullptr, nullptr, VORT "Shaders/Includes/vort_MotionVectors.fxh", "22d5c8f8a5f2cccee0ddde994ba04a7bc5379c54b1b3e9c7cf7d46f1f8ead87d"},
    {SH L"Shaders\\Includes\\vort_Motion_UI.fxh", nullptr, nullptr, VORT "Shaders/Includes/vort_Motion_UI.fxh", "29783705b01d7b83a408d29a9d4b72c5a90012a91fb05ebdf1166ba9e9aeac2b"},
    {SH L"Shaders\\Includes\\vort_OKColors.fxh", nullptr, nullptr, VORT "Shaders/Includes/vort_OKColors.fxh", "5a0a8468e97eaa9e8e018246e12002a86e3fb0c7a9cb97a3bc38390fc3f854e2"},
    {SH L"Shaders\\Includes\\vort_Static_UI.fxh", nullptr, nullptr, VORT "Shaders/Includes/vort_Static_UI.fxh", "ccd75ef28359b5324cf479fe568fbad7586ac203f6b1921f1b6fae48ae19bef2"},
    {SH L"Shaders\\Includes\\vort_TAA.fxh", nullptr, nullptr, VORT "Shaders/Includes/vort_TAA.fxh", "9b5c701fdacb37f15e565ca1aa3a861e4df3f55db493cd6589d509927ed08ede"},
    {SH L"Shaders\\Includes\\vort_Tonemap.fxh", nullptr, nullptr, VORT "Shaders/Includes/vort_Tonemap.fxh", "9413eef6190303e920356310bc3aa2a270c052a1bcfde44f024f0a8986095f30"},
    {SH L"Textures\\vort_BlueNoise.png", nullptr, nullptr, VORT "Textures/vort_BlueNoise.png", "050d26db9283fbaece3b6883e300d22403631d83a12a5f2f79dc8b789b860305"},
    {SH L"Textures\\vort_MLUT.png", nullptr, nullptr, VORT "Textures/vort_MLUT.png", "acb25ed926e7e847aeb0ef521745287d4ddda3c7f22e472ee42d61bb3064bbd7"},
};

// The settings of the kit that works, written only where missing (a player's own tuning stays).
const struct {
    const wchar_t* target;
    const char* text;
} kSettings[] = {
    {L"jogo\\ReShade.ini",
     "[ADDON]\r\nAddonPath=.\\\r\n\r\n[GENERAL]\r\nEffectSearchPaths=.\\reshade-shaders\\Shaders\\**\r\nTextureSearchPaths=.\\reshade-shaders\\Textures\\**\r\n"
     "PresetPath=.\\ReShadePreset.ini\r\nStartupPresetPath=\r\nNoReloadOnInit=0\r\nPreprocessorDefinitions=DLSS5_MV_PROVIDER=2\r\n\r\n[OVERLAY]\r\n"
     "TutorialProgress=4\r\n\r\n[RenoDX.DLSS5]\r\nEnableHooks=2\r\nNeuralUplift=1\r\nNREnableUpscaling=0\r\n"},
    {L"jogo\\ReShadePreset.ini",
     "PreprocessorDefinitions=DLSS5_MV_PROVIDER=2\r\nTechniques=vort_MotionEffects@vort_Motion.fx,DLSS5_Feed@DLSS5_Feed.fx\r\n"
     "TechniqueSorting=vort_MotionEffects@vort_Motion.fx,DLSS5_Feed@DLSS5_Feed.fx\r\n\r\n[DLSS5_Feed.fx]\r\nPreprocessorDefinitions=DLSS5_MV_PROVIDER=2\r\n"},
    {L"jogo\\dlss5-feed.cfg",
     "enabled=1\r\nmode=2\r\nhdr=-1\r\ndepth_inverted=-1\r\nflags=-1\r\nreset_every=0\r\nwarmup_rebuild=180\r\nrebuild=0\r\nlog_frames=3\r\n"
     "create_delay=60\r\npreset=0\r\nwork_resolution=100\r\nmv_scale_x=1.000\r\nmv_scale_y=1.000\r\nhost_window=0\r\nasync_home=1\r\n"},
};

bool WriteWhole(const std::wstring& path, const std::string& bytes) {
    std::error_code error;
    fs::create_directories(fs::path(path).parent_path(), error);
    FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"wb") != 0 || file == nullptr) return false;
    const bool ok = fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
    fclose(file);
    return ok;
}

// One file out of a zip held in memory, by its name there ('/' or '\' alike: the Feeder's zip uses '\'). Also a zip with
// something before it (ReShade's setup is a program with its zip at the end): the offsets are moved by what comes first.
// Stored or Deflate entries only, as these packages have.
bool ZipEntry(const std::string& zip, const std::string& wanted, std::string& out) {
    const auto u16 = [&](size_t at) { return at + 2 <= zip.size() ? static_cast<unsigned>(static_cast<unsigned char>(zip[at]) | static_cast<unsigned char>(zip[at + 1]) << 8) : 0u; };
    const auto u32 = [&](size_t at) { return u16(at) | u16(at + 2) << 16; };
    const auto same = [](std::string a, std::string b) {
        for (auto& c : a) if (c == '\\') c = '/';
        for (auto& c : b) if (c == '\\') c = '/';
        return a == b;
    };
    if (zip.size() < 22) return false;
    size_t end = std::string::npos;
    for (size_t at = zip.size() - 22, stop = zip.size() > 65557 ? zip.size() - 65557 : 0;; --at) {
        if (zip.compare(at, 4, "PK\x05\x06", 4) == 0) { end = at; break; }
        if (at == stop) break;
    }
    if (end == std::string::npos) return false;
    const size_t count = u16(end + 10), size = u32(end + 12), offset = u32(end + 16);
    if (size > end) return false;
    const size_t start = end - size, shift = start - offset;
    for (size_t at = start, i = 0; i < count && at + 46 <= end && zip.compare(at, 4, "PK\x01\x02", 4) == 0; ++i) {
        const unsigned method = u16(at + 10), nameLength = u16(at + 28), extra = u16(at + 30), comment = u16(at + 32);
        const size_t packed = u32(at + 20), unpacked = u32(at + 24), local = u32(at + 42) + shift;
        const std::string name = zip.substr(at + 46, nameLength);
        at += 46 + nameLength + extra + comment;
        if (!same(name, wanted)) continue;
        if (local + 30 > zip.size() || zip.compare(local, 4, "PK\x03\x04", 4) != 0) return false;
        const size_t data = local + 30 + u16(local + 26) + u16(local + 28);
        if (data + packed > zip.size()) return false;
        const std::string body = zip.substr(data, packed);
        if (method == 0) {
            out = body;
            return out.size() == unpacked;
        }
        return method == 8 && InflateRaw(body, unpacked, out);
    }
    return false;
}

// Downloads url into path and checks it; empty on success, otherwise why not.
std::wstring Fetch(const char* url, const char* sha256, const std::wstring& path) {
    const HttpResult got = HttpRequest("GET", url, "", "", "RangaEmu", 10 * 60 * 1000);
    if (got.status != 200 || got.body.empty())
        return L"não deu para baixar " + Wide(url) + (got.status == 0 ? L" (sem resposta: confira a internet)" : L" (resposta " + std::to_wstring(got.status) + L")");
    if (!WriteWhole(path, got.body)) return L"não deu para gravar " + path;
    if (Sha256OfFile(path) != sha256) {
        DeleteFileW(path.c_str());
        return L"o arquivo de " + Wide(url) + L" veio diferente do conferido (pode ter mudado na fonte); nada foi instalado com ele";
    }
    return L"";
}

// A 64-bit Windows DLL: the "MZ" header, then "PE" and a machine of x64 (0x8664) with the DLL flag.
bool IsDll64(const std::wstring& path) {
    const std::string head = ReadBytes(path).substr(0, 4096);
    if (head.size() < 0x40 || head[0] != 'M' || head[1] != 'Z') return false;
    const unsigned pe = static_cast<unsigned char>(head[0x3c]) | static_cast<unsigned char>(head[0x3d]) << 8;
    if (pe + 24 > head.size() || head.compare(pe, 4, std::string("PE\0\0", 4)) != 0) return false;
    const unsigned machine = static_cast<unsigned char>(head[pe + 4]) | static_cast<unsigned char>(head[pe + 5]) << 8;
    const unsigned flags = static_cast<unsigned char>(head[pe + 22]) | static_cast<unsigned char>(head[pe + 23]) << 8;
    return machine == 0x8664 && (flags & 0x2000) != 0;
}

bool SignedByNvidia(const std::wstring& path) {
    WINTRUST_FILE_INFO file{sizeof(file)};
    file.pcwszFilePath = path.c_str();
    WINTRUST_DATA data{sizeof(data)};
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &file;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const LONG trust = WinVerifyTrust(nullptr, &action, &data);
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(nullptr, &action, &data);
    if (trust != ERROR_SUCCESS) return false;
    // Valid, and by whom: the signer's name must be NVIDIA's.
    HCERTSTORE store = nullptr;
    HCRYPTMSG message = nullptr;
    if (!CryptQueryObject(CERT_QUERY_OBJECT_FILE, path.c_str(), CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED_EMBED, CERT_QUERY_FORMAT_FLAG_BINARY, 0, nullptr,
                          nullptr, nullptr, &store, &message, nullptr))
        return false;
    bool nvidia = false;
    DWORD size = 0;
    if (CryptMsgGetParam(message, CMSG_SIGNER_INFO_PARAM, 0, nullptr, &size)) {
        std::vector<unsigned char> buffer(size);
        auto* signer = reinterpret_cast<CMSG_SIGNER_INFO*>(buffer.data());
        if (CryptMsgGetParam(message, CMSG_SIGNER_INFO_PARAM, 0, signer, &size)) {
            CERT_INFO wanted{};
            wanted.Issuer = signer->Issuer;
            wanted.SerialNumber = signer->SerialNumber;
            if (PCCERT_CONTEXT cert = CertFindCertificateInStore(store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0, CERT_FIND_SUBJECT_CERT, &wanted, nullptr)) {
                wchar_t name[256] = L"";
                CertGetNameStringW(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name, 256);
                nvidia = std::wstring(name) == L"NVIDIA Corporation";
                CertFreeCertificateContext(cert);
            }
        }
    }
    CryptMsgClose(message);
    CertCloseStore(store, 0);
    return nvidia;
}

}

GpuInfo DetectGpu() {
    GpuInfo best;
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) return best;
    SIZE_T bestMemory = 0;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        adapter->Release();
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) continue;
        // The card with the most video memory is the one games run on (a laptop's NVIDIA over its integrated graphics).
        if (desc.DedicatedVideoMemory <= bestMemory) continue;
        bestMemory = desc.DedicatedVideoMemory;
        best.name = desc.Description;
        best.vendor = desc.VendorId;
    }
    factory->Release();
    if (best.vendor == 0x10DE) {
        // "NVIDIA GeForce RTX 5060" -> 50; "RTX PRO 6000 Blackwell" -> 50 too.
        const std::wstring upper = [&] {
            std::wstring text = best.name;
            for (auto& c : text) c = static_cast<wchar_t>(towupper(c));
            return text;
        }();
        if (upper.find(L"BLACKWELL") != std::wstring::npos) best.rtxSeries = 50;
        else if (const size_t at = upper.find(L"RTX "); at != std::wstring::npos) {
            size_t digit = at + 4;
            while (digit < upper.size() && !iswdigit(upper[digit])) ++digit;
            if (digit + 1 < upper.size() && iswdigit(upper[digit]) && iswdigit(upper[digit + 1])) {
                const int first = upper[digit] - L'0', second = upper[digit + 1] - L'0';
                // RTX 2060..5090: the series is the first two digits when four follow (5060 -> 50, 4090 -> 40).
                if (digit + 3 < upper.size() && iswdigit(upper[digit + 2]) && iswdigit(upper[digit + 3])) best.rtxSeries = first * 10 + second;
            }
        }
    }
    return best;
}

std::wstring DownloadDlss5(const std::wstring& root, const std::function<void(const std::wstring&)>& step) {
    CreateDlss5Folder(root);
    const std::wstring work = Dlss5Folder(root) + L"\\baixando";
    RemoveFolderTree(work);
    std::error_code error;
    fs::create_directories(work, error);
    const std::wstring folder = Dlss5Folder(root);
    std::wstring problem;
    // Each archive once; its pieces are read out of it here in the process (ZipEntry), with no other program run: Ranga
    // 1.8.8 ran Windows' tar hidden for this, and that with the rest made Defender's model call it Wacatac.B!ml.
    const Source* archives[] = {&kReShade, &kFeeder, &kRenoDx};
    const wchar_t* labels[] = {L"o ReShade", L"o DLSS5-Feeder", L"o add-on do RenoDX"};
    std::string packages[3];
    for (size_t a = 0; a < 3 && problem.empty(); ++a) {
        step(L"Baixando " + std::wstring(labels[a]) + L"...");
        const std::wstring file = work + L"\\pacote" + std::to_wstring(a);
        problem = Fetch(archives[a]->url, archives[a]->sha256, file);
        if (problem.empty()) packages[a] = ReadBytes(file);
    }
    // Then every piece: out of its archive, or downloaded by itself; it goes in only with the checked SHA-256.
    for (size_t i = 0; i < std::size(kPieces) && problem.empty(); ++i) {
        const Piece& piece = kPieces[i];
        const std::wstring target = folder + L"\\" + piece.target;
        if (Exists(target) && Sha256OfFile(target) == piece.sha256) continue;
        if (piece.from != nullptr) {
            size_t a = 0;
            while (archives[a] != piece.from) ++a;
            const std::wstring inside = Wide(piece.inside);
            std::string bytes;
            if (!ZipEntry(packages[a], piece.inside, bytes) || !WriteWhole(target + L".novo", bytes) || Sha256OfFile(target + L".novo") != piece.sha256) {
                DeleteFileW((target + L".novo").c_str());
                problem = L"o pacote baixado não tem " + inside + L" como o conferido";
                break;
            }
            if (!MoveFileExW((target + L".novo").c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) problem = L"não deu para colocar " + inside;
        } else {
            step(L"Baixando " + fs::path(piece.target).filename().wstring() + L"...");
            problem = Fetch(piece.url, piece.sha256, target + L".novo");
            if (problem.empty() && !MoveFileExW((target + L".novo").c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING))
                problem = L"não deu para colocar " + std::wstring(piece.target);
        }
    }
    RemoveFolderTree(work);
    if (!problem.empty()) return problem;
    for (const auto& setting : kSettings) {
        const std::wstring target = folder + L"\\" + setting.target;
        if (!Exists(target)) WriteWhole(target, setting.text);
    }
    return L"";
}

std::wstring FindDlssnr() {
    wchar_t local[MAX_PATH] = L"";
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH) == 0) return L"";
    std::vector<std::wstring> places = {std::wstring(local) + L"\\Programs\\DLSS 5 Swapper\\resources\\payload\\streamline\\nvngx_dlssnr.dll"};
    // 1ClickDLSS5 keeps it under user-payload-<id>\streamline.
    std::error_code error;
    for (fs::directory_iterator it(std::wstring(local) + L"\\1ClickDLSS5", error), end; !error && it != end; it.increment(error))
        if (it->is_directory(error)) places.push_back((it->path() / L"streamline" / L"nvngx_dlssnr.dll").wstring());
    for (const auto& place : places) {
        if (Exists(place) && IsDll64(place)) return place;
    }
    return L"";
}

std::wstring PlaceDlssnr(const std::wstring& root, const std::wstring& path, bool* changedCopy) {
    if (changedCopy != nullptr) *changedCopy = false;
    if (!Exists(path)) return L"o arquivo não existe mais";
    if (Lower(fs::path(path).filename().wstring()) != L"nvngx_dlssnr.dll") return L"o arquivo tem que ser o nvngx_dlssnr.dll";
    if (!IsDll64(path)) return L"esse arquivo não é uma DLL de 64 bits (não é o nvngx_dlssnr.dll de verdade); não foi usado";
    if (changedCopy != nullptr) *changedCopy = !SignedByNvidia(path);
    CreateDlss5Folder(root);
    const std::wstring target = GameFolder(root) + L"\\nvngx_dlssnr.dll";
    if (Lower(path) == Lower(target)) return L"";
    if (!CopyFileW(path.c_str(), target.c_str(), FALSE)) return L"não deu para copiar para " + target;
    return L"";
}

}
