// Gravador da configuração de rede do PS2 (ver Ps2Rede.hpp).
//
// Formato do cartão de 8 MB pelo que é público (PS2SDK mcman, mymc): páginas de 512 bytes + 16 de ECC, cluster de 2
// páginas, FAT indireta, entradas de diretório de 512 bytes. A formatação deixa o cartão igual ao que o mcman_format2
// deixa (conferido byte a byte com um cartão formatado pelo BIOS do console). Os .dat da rede vão codificados com o ID
// i.LINK do console (rotação de 16 bits + inversão), como a biblioteca de rede da Sony espera; os .cnf vão em texto.
// O ícone e o icon.sys são nossos (os da Sony não podem ser distribuídos).
//
// Conferido em 09/12/2026: o SOCOM II, ligado do zero com um cartão em branco preparado por isto, lista a
// configuração "Ranga" com o hardware SCE/Ethernet.
#include "Ps2Rede.hpp"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

namespace ps2rede {
namespace {

constexpr int kPagina = 512, kCrua = 528, kClusters = 8192, kCluster = 1024;
constexpr size_t kTamanho = static_cast<size_t>(kClusters) * 2 * kCrua;  // 8.650.752
constexpr uint32_t kLivre = 0x7FFFFFFF, kFim = 0xFFFFFFFF;
const char kMagica[] = "Sony PS2 Memory Card Format ";

using Bytes = std::vector<uint8_t>;

void Por32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }
void Por16(uint8_t* p, uint16_t v) { std::memcpy(p, &v, 2); }
uint32_t Ler32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
void Mais32(Bytes& b, uint32_t v) { uint8_t t[4]; Por32(t, v); b.insert(b.end(), t, t + 4); }
void Mais16(Bytes& b, uint16_t v) { uint8_t t[2]; Por16(t, v); b.insert(b.end(), t, t + 2); }
void MaisF(Bytes& b, float v) { uint32_t u; std::memcpy(&u, &v, 4); Mais32(b, u); }

// ---- ECC: 3 bytes por 128 (Hamming de coluna + linha), o do mcman ----
int Paridade(unsigned v) { int p = 0; while (v) { p ^= 1; v &= v - 1; } return p; }

void Ecc128(const uint8_t* s, uint8_t out[3]) {
    static uint8_t coluna[256];
    static bool pronto = false;
    if (!pronto) {
        const unsigned mascaras[7] = {0x55, 0x33, 0x0F, 0x00, 0xAA, 0xCC, 0xF0};
        for (int b = 0; b < 256; ++b) {
            int c = 0;
            for (int i = 0; i < 7; ++i) c |= Paridade(b & mascaras[i]) << i;
            coluna[b] = static_cast<uint8_t>(c);
        }
        pronto = true;
    }
    int c = 0x77, l0 = 0x7F, l1 = 0x7F;
    for (int i = 0; i < 128; ++i) {
        c ^= coluna[s[i]];
        if (Paridade(s[i])) { l0 ^= ~i; l1 ^= i; }
    }
    out[0] = static_cast<uint8_t>(c);
    out[1] = static_cast<uint8_t>(l0 & 0x7F);
    out[2] = static_cast<uint8_t>(l1);
}

// ---- hora do cartão: a do Japão, como o console guarda ----
struct Tempo { uint8_t b[8]; };

Tempo Agora() {
    Tempo t{};
    if (const char* fixo = std::getenv("RANGA_PS2REDE_TEMPO"); fixo != nullptr && std::strlen(fixo) == 16) {  // testes
        for (int i = 0; i < 8; ++i) t.b[i] = static_cast<uint8_t>(std::strtoul(std::string(fixo + i * 2, 2).c_str(), nullptr, 16));
        return t;
    }
    const std::time_t agora = std::time(nullptr) + 9 * 3600;
    std::tm tm{};
    gmtime_s(&tm, &agora);
    t.b[0] = 0;
    t.b[1] = static_cast<uint8_t>(tm.tm_sec);
    t.b[2] = static_cast<uint8_t>(tm.tm_min);
    t.b[3] = static_cast<uint8_t>(tm.tm_hour);
    t.b[4] = static_cast<uint8_t>(tm.tm_mday);
    t.b[5] = static_cast<uint8_t>(tm.tm_mon + 1);
    Por16(t.b + 6, static_cast<uint16_t>(tm.tm_year + 1900));
    return t;
}

Bytes Entrada(uint16_t modo, uint32_t tamanho, uint32_t cluster, uint32_t dent, const char* nome, const Tempo& t) {
    Bytes e(512, 0);
    Por16(&e[0], modo);
    Por32(&e[4], tamanho);
    std::memcpy(&e[8], t.b, 8);
    Por32(&e[0x10], cluster);
    Por32(&e[0x14], dent);
    std::memcpy(&e[0x18], t.b, 8);
    std::memcpy(&e[0x40], nome, std::strlen(nome));
    return e;
}

// ---- o cartão ----
class Cartao {
public:
    explicit Cartao(Bytes imagem) : img_(std::move(imagem)) {}
    const Bytes& Imagem() const { return img_; }
    int Mudadas() const { return mudadas_; }

    Bytes Pagina(int n) const { return Bytes(img_.begin() + n * kCrua, img_.begin() + n * kCrua + kPagina); }
    void PorPagina(int n, const uint8_t* dados, size_t tamanho) {
        uint8_t p[kPagina];
        std::memset(p, 0xFF, sizeof(p));
        std::memcpy(p, dados, std::min<size_t>(tamanho, kPagina));
        uint8_t* o = &img_[static_cast<size_t>(n) * kCrua];
        std::memcpy(o, p, kPagina);
        for (int i = 0; i < 4; ++i) Ecc128(p + i * 128, o + kPagina + i * 3);
        std::memset(o + kPagina + 12, 0xFF, 4);
        ++mudadas_;
    }
    Bytes LerCluster(uint32_t c) const {
        Bytes a = Pagina(static_cast<int>(c * 2)), b = Pagina(static_cast<int>(c * 2 + 1));
        a.insert(a.end(), b.begin(), b.end());
        return a;
    }
    void PorCluster(uint32_t c, const uint8_t* dados, size_t tamanho) {
        uint8_t buf[kCluster];
        std::memset(buf, 0xFF, sizeof(buf));
        std::memcpy(buf, dados, std::min<size_t>(tamanho, kCluster));
        PorPagina(static_cast<int>(c * 2), buf, kPagina);
        PorPagina(static_cast<int>(c * 2 + 1), buf + kPagina, kPagina);
    }
    void PorCluster(uint32_t c, const Bytes& dados) { PorCluster(c, dados.data(), dados.size()); }

    bool Formatado() const { return std::memcmp(&img_[0], kMagica, 28) == 0; }
    bool TodoApagado() const {
        return std::all_of(img_.begin(), img_.end(), [](uint8_t b) { return b == 0xFF; });
    }

    // Mesma estrutura do mcman_format2 num cartão de 8 MB sem blocos ruins.
    void Formatar(const Tempo& t) {
        const uint32_t ifc = 8, primeiraFat = 9, nFats = 32;
        const uint32_t alloc = primeiraFat + nFats;                // 41
        const uint32_t bb1 = kClusters / 8 - 1, bb2 = kClusters / 8 - 2;
        const uint32_t allocEnd = bb2 * 8 - alloc;                 // 8135
        const uint32_t maxAloc = (kClusters / 1000) * 1000 + 1;    // 8001
        uint8_t sb[kPagina];
        std::memset(sb, 0, sizeof(sb));
        std::memcpy(sb, kMagica, 28);
        std::memcpy(sb + 28, "1.2.0.0", 7);
        Por16(sb + 0x28, kPagina);
        Por16(sb + 0x2A, 2);
        Por16(sb + 0x2C, 16);
        Por16(sb + 0x2E, 0xFF00);
        Por32(sb + 0x30, kClusters);
        Por32(sb + 0x34, alloc);
        Por32(sb + 0x38, allocEnd);
        Por32(sb + 0x3C, 0);
        Por32(sb + 0x40, bb1);
        Por32(sb + 0x44, bb2);
        Por32(sb + 0x50, ifc);
        for (int i = 0; i < 32; ++i) Por32(sb + 0xD0 + i * 4, 0xFFFFFFFF);
        sb[0x150] = 2;
        sb[0x151] = 0x2B;
        Por16(sb + 0x152, 0xFFFF);
        const uint32_t resto[11] = {kCluster, kCluster / 4, 8, 0xFFFFFFFF, 0, 0, 0, maxAloc, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF};
        for (int i = 0; i < 11; ++i) Por32(sb + 0x154 + i * 4, resto[i]);
        PorPagina(0, sb, 0x154 + 44);

        Bytes lista(kCluster, 0xFF);
        for (uint32_t i = 0; i < nFats; ++i) Por32(&lista[i * 4], primeiraFat + i);
        PorCluster(ifc, lista);
        fats_.clear();
        for (uint32_t i = 0; i < nFats; ++i) fats_.push_back(primeiraFat + i);
        alloc_ = alloc;
        allocEnd_ = allocEnd;
        fat_.assign(kClusters, kLivre);
        fat_[0] = kFim;                                            // raiz: 1 cluster
        for (uint32_t k = allocEnd; k < kClusters; ++k) fat_[k] = kFim;
        GravarFat();
        Bytes raiz = Entrada(0x8427, 2, 0, 0, ".", t);
        const Bytes pai = Entrada(0xA426, 0, 0, 0, "..", t);
        raiz.insert(raiz.end(), pai.begin(), pai.end());
        PorCluster(alloc + 0, raiz);
    }

    bool LerFs() {
        const Bytes sb = Pagina(0);
        alloc_ = Ler32(&sb[0x34]);
        allocEnd_ = Ler32(&sb[0x38]);
        if (Ler32(&sb[0x30]) != kClusters || Ler32(&sb[0x154]) != kCluster || alloc_ >= kClusters || allocEnd_ > kClusters)
            return false;
        fats_.clear();
        for (int i = 0; i < 32; ++i) {
            const uint32_t ifc = Ler32(&sb[0x50 + i * 4]);
            if (ifc == 0) break;
            if (ifc >= kClusters) return false;
            const Bytes c = LerCluster(ifc);
            for (int k = 0; k < 256; ++k) {
                const uint32_t fc = Ler32(&c[k * 4]);
                if (fc == 0 || fc == 0xFFFFFFFF) break;
                if (fc >= kClusters) return false;
                fats_.push_back(fc);
            }
        }
        fat_.clear();
        for (uint32_t fc : fats_) {
            const Bytes c = LerCluster(fc);
            for (int k = 0; k < 256 && fat_.size() < kClusters; ++k) fat_.push_back(Ler32(&c[k * 4]));
        }
        return fat_.size() >= allocEnd_;
    }

    void GravarFat() {
        for (size_t k = 0; k < fats_.size(); ++k) {
            Bytes nova(kCluster);
            for (int i = 0; i < 256; ++i) {
                const size_t idx = k * 256 + i;
                Por32(&nova[i * 4], idx < fat_.size() ? fat_[idx] : kLivre);
            }
            if (nova != LerCluster(fats_[k])) PorCluster(fats_[k], nova);
        }
    }

    bool Livres(size_t n, std::vector<uint32_t>& saida) const {
        saida.clear();
        for (uint32_t c = 0; c < allocEnd_ && saida.size() < n; ++c)
            if (fat_[c] == kLivre) saida.push_back(c);
        return saida.size() == n;
    }

    std::vector<uint32_t> Cadeia(uint32_t c) const {
        std::vector<uint32_t> r;
        while (c < fat_.size() && r.size() < kClusters) {
            r.push_back(c);
            const uint32_t e = fat_[c];
            if (!(e & 0x80000000u) || (e & 0x7FFFFFFFu) == 0x7FFFFFFFu) break;
            c = e & 0x7FFFFFFFu;
        }
        return r;
    }

    bool Alocar(size_t n, std::vector<uint32_t>& cs) {
        if (!Livres(n, cs)) return false;
        for (size_t i = 0; i + 1 < cs.size(); ++i) fat_[cs[i]] = 0x80000000u | cs[i + 1];
        fat_[cs.back()] = kFim;
        return true;
    }

    std::vector<Bytes> Entradas(uint32_t c0, uint32_t n) const {
        Bytes dados;
        for (uint32_t c : Cadeia(c0)) {
            const Bytes cl = LerCluster(alloc_ + c);
            dados.insert(dados.end(), cl.begin(), cl.end());
        }
        std::vector<Bytes> r;
        for (uint32_t i = 0; i < n && (i + 1) * 512 <= dados.size(); ++i) r.emplace_back(dados.begin() + i * 512, dados.begin() + (i + 1) * 512);
        return r;
    }

    bool PorEntrada(uint32_t c0, uint32_t idx, const Bytes& ent) {
        std::vector<uint32_t> cs = Cadeia(c0);
        while (idx / 2 >= cs.size()) {
            std::vector<uint32_t> novo;
            if (!Livres(1, novo)) return false;
            fat_[cs.back()] = 0x80000000u | novo[0];
            fat_[novo[0]] = kFim;
            cs.push_back(novo[0]);
        }
        const uint32_t c = alloc_ + cs[idx / 2];
        Bytes dados = LerCluster(c);
        std::memcpy(&dados[(idx % 2) * 512], ent.data(), 512);
        PorCluster(c, dados);
        return true;
    }

    uint32_t alloc_ = 0, allocEnd_ = 0;

private:
    Bytes img_;
    std::vector<uint32_t> fats_, fat_;
    int mudadas_ = 0;
};

// ---- codificação dos .dat com o ID i.LINK ----
Bytes Codificar(const char* texto, const uint8_t id[8]) {
    int tabela[24];
    for (int i = 0; i < 8; ++i) {
        tabela[i * 3 + 0] = (id[i] >> 5) + 1;
        tabela[i * 3 + 1] = ((id[i] >> 2) & 7) + 1;
        tabela[i * 3 + 2] = (id[i] & 3) + 1;
    }
    const size_t n = std::strlen(texto);
    Bytes o;
    for (size_t i = 0; i < n / 2; ++i) {
        unsigned w = static_cast<uint8_t>(texto[2 * i]) | (static_cast<uint8_t>(texto[2 * i + 1]) << 8);
        const int k = tabela[i % 24];
        w = ((w << k) | (w >> (16 - k))) & 0xFFFF;
        w ^= 0xFFFF;
        o.push_back(static_cast<uint8_t>(w & 0xFF));
        o.push_back(static_cast<uint8_t>(w >> 8));
    }
    if (n & 1) {
        unsigned b = static_cast<uint8_t>(texto[n - 1]);
        const int k = tabela[(n / 2) % 24] % 8;
        b = ((b << k) | (b >> (8 - k))) & 0xFF;
        o.push_back(static_cast<uint8_t>(b ^ 0xFF));
    }
    return o;
}

Bytes Texto(const char* s) { return Bytes(s, s + std::strlen(s)); }

Bytes IconeSys() {
    Bytes d(964, 0);
    std::memcpy(&d[0], "PS2D", 4);
    Por16(&d[6], 7);  // a 2ª linha do título começa em "rede"
    Por32(&d[0x0C], 0x40);
    const int cores[4][3] = {{0x20, 0x30, 0x60}, {0x20, 0x30, 0x60}, {0x10, 0x18, 0x30}, {0x10, 0x18, 0x30}};
    for (int i = 0; i < 4; ++i)
        for (int k = 0; k < 3; ++k) Por32(&d[0x10 + i * 16 + k * 4], cores[i][k]);
    const float luzes[3][4] = {{0.5f, 0.5f, 0.5f, 0.0f}, {0.0f, -0.4f, -0.1f, 0.0f}, {-0.5f, -0.5f, 0.5f, 0.0f}};
    for (int i = 0; i < 3; ++i) std::memcpy(&d[0x50 + i * 16], luzes[i], 16);
    const float cinza[4] = {0.5f, 0.5f, 0.5f, 0.0f}, ambiente[4] = {0.3f, 0.3f, 0.3f, 0.0f};
    for (int i = 0; i < 3; ++i) std::memcpy(&d[0x80 + i * 16], cinza, 16);
    std::memcpy(&d[0xB0], ambiente, 16);
    std::memcpy(&d[0xC0], "Ranga: rede", 11);
    for (int i = 0; i < 3; ++i) std::memcpy(&d[0x104 + i * 64], "SYS_NET.ICO", 11);
    return d;
}

// Ícone 3D mínimo: um quadrado com textura 128x128 (RGB555) de um globo.
Bytes Icone() {
    const int vert[6][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, -1}, {1, 1}, {-1, 1}};
    Bytes o;
    Mais32(o, 0x00010000);
    Mais32(o, 1);
    Mais32(o, 0x07);
    MaisF(o, 1.0f);
    Mais32(o, 6);
    for (const auto& v : vert) {
        const int x = v[0], y = v[1];
        Mais16(o, static_cast<uint16_t>(x * 0x0C00));
        Mais16(o, static_cast<uint16_t>(-y * 0x0C00 - 0x0C00));
        Mais16(o, 0);
        Mais16(o, 0);
        Mais16(o, 0);
        Mais16(o, 0);
        Mais16(o, 0x1000);
        Mais16(o, 0);
        Mais16(o, static_cast<uint16_t>((x + 1) * 0x800));
        Mais16(o, static_cast<uint16_t>((1 - y) * 0x800));
        for (int i = 0; i < 4; ++i) o.push_back(0x80);
    }
    Mais32(o, 0x01);
    Mais32(o, 1);
    MaisF(o, 1.0f);
    Mais32(o, 0);
    Mais32(o, 1);
    Mais32(o, 0);
    Mais32(o, 1);
    Mais32(o, 0);
    Mais32(o, 0);
    MaisF(o, 0.0f);
    MaisF(o, 1.0f);
    const auto modulo = [](double a, double b) { return a - b * std::floor(a / b); };  // o % do Python
    for (int y = 0; y < 128; ++y)
        for (int x = 0; x < 128; ++x) {
            const double dx = x - 63.5, dy = y - 63.5;
            int r = 0, g = 0, b = 0;
            if (dx * dx + dy * dy < 56.0 * 56.0) {
                const bool linha = std::fabs(modulo(dy, 16)) < 1.5 ||
                                   std::fabs(modulo(dx * 56 / std::max(1.0, std::sqrt(56.0 * 56.0 - dy * dy)), 16)) < 1.5;
                if (linha) r = g = b = 31;
                else { r = 4; g = 14; b = 26; }
            }
            Mais16(o, static_cast<uint16_t>(r | (g << 5) | (b << 10) | 0x8000));
        }
    return o;
}

struct Arquivo { const char* nome; Bytes dados; };

std::vector<Arquivo> Arquivos(const uint8_t id[8]) {
    static const char kCab[] = "# <Sony Computer Entertainment Inc.>\n\n";
    const std::string dev = std::string(kCab) + "type nic\nvendor \"SCE\"\nproduct \"Ethernet (Network Adaptor)\"\nphy_config auto\n";
    const std::string ifc = std::string(kCab) + "type nic\ndhcp\n";
    const std::string net = std::string(kCab) + "interface \"ifc000.dat + dev000.dat\" \"ifc000.dat\" \"dev000.dat\"\n";
    return {
        {"icon.sys", IconeSys()},
        {"SYS_NET.ICO", Icone()},
        {"dev000.dat", Codificar(dev.c_str(), id)},
        {"ifc000.dat", Codificar(ifc.c_str(), id)},
        {"net000.cnf", Texto(net.c_str())},
        {"BWNETCNF", Texto("0,1,net000.cnf,Combination1\n1,1,ifc000.dat,Ranga\n2,1,dev000.dat,SCE/Ethernet (Network Adaptor)\n")},
    };
}

// ---- arquivos do Windows ----
bool LerTudo(const std::wstring& caminho, Bytes& saida) {
    FILE* f = _wfopen(caminho.c_str(), L"rb");
    if (f == nullptr) return false;
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    saida.resize(n > 0 ? static_cast<size_t>(n) : 0);
    const bool ok = n >= 0 && std::fread(saida.data(), 1, saida.size(), f) == saida.size();
    std::fclose(f);
    return ok;
}

// Grava num arquivo ao lado e troca de uma vez: um corte no meio não deixa o cartão pela metade.
bool GravarTrocando(const std::wstring& caminho, const Bytes& dados) {
    const std::wstring novo = caminho + L".gravando";
    FILE* f = _wfopen(novo.c_str(), L"wb");
    if (f == nullptr) return false;
    const bool ok = std::fwrite(dados.data(), 1, dados.size(), f) == dados.size() && std::fflush(f) == 0;
    std::fclose(f);
    if (!ok || !MoveFileExW(novo.c_str(), caminho.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(novo.c_str());
        return false;
    }
    return true;
}

// O ID i.LINK que o core vai responder ao jogo: o do .nvm ao lado do BIOS, no lugar que a versão do BIOS manda
// (BiosTools.c e CDVD.c do core); zerado ou sem .nvm, o padrão do core.
void IdDoConsole(const std::wstring& bios, uint8_t id[8], std::string& origem) {
    static const uint8_t kPadrao[8] = {0x00, 0xAC, 0xFF, 0xFF, 0xFF, 0xFF, 0xB9, 0x86};
    std::memcpy(id, kPadrao, 8);
    origem = "padrão";
    Bytes rom;
    if (bios.empty() || !LerTudo(bios, rom)) return;
    // ROMDIR: entradas de 16 bytes (nome[10], extinfo u16, tamanho u32) a partir da "RESET"; arquivos alinhados a 16.
    long versao = -1;
    for (size_t at = 0; at + 16 <= rom.size() && at < 512 * 1024 * 16; at += 16) {
        if (std::memcmp(&rom[at], "RESET\0", 6) != 0) continue;
        size_t offset = 0;
        for (size_t e = at; e + 16 <= rom.size() && rom[e] != 0; e += 16) {
            const uint32_t tam = Ler32(&rom[e + 12]);
            if (std::memcmp(&rom[e], "ROMVER\0", 7) == 0 && offset + 4 <= rom.size()) {
                const std::string maj(reinterpret_cast<const char*>(&rom[offset]), 2), min(reinterpret_cast<const char*>(&rom[offset + 2]), 2);
                versao = (std::strtol(maj.c_str(), nullptr, 0) << 8) | std::strtol(min.c_str(), nullptr, 0);  // igual ao core
                break;
            }
            offset += (tam % 16 == 0) ? tam : ((tam + 16) & ~15u);
        }
        break;
    }
    if (versao < 0) return;
    const size_t posicao = versao >= 0x146 ? 0x1E0 : 0x1C0;
    const size_t ponto = bios.find_last_of(L'.'), barra = bios.find_last_of(L"\\/");
    const std::wstring nvm = (ponto != std::wstring::npos && (barra == std::wstring::npos || ponto > barra) ? bios.substr(0, ponto) : bios) + L".nvm";
    Bytes dados;
    if (!LerTudo(nvm, dados) || dados.size() < posicao + 8) return;
    if (dados[posicao + 2] == 0 && dados[posicao + 3] == 0) {
        origem = "padrão (o .nvm não tem ID)";
        return;
    }
    std::memcpy(id, &dados[posicao], 8);
    origem = "do .nvm";
}

}  // namespace

std::string Preparar(const std::wstring& caminho, const std::wstring& bios) {
    Bytes imagem;
    const bool existia = LerTudo(caminho, imagem);
    if (!existia) imagem.assign(kTamanho, 0xFF);
    if (imagem.size() != kTamanho) return "cartão não é de 8 MB com ECC: não mexi";
    Cartao c(std::move(imagem));
    const Tempo agora = Agora();
    bool formatou = false;
    if (!c.Formatado()) {
        // Só um cartão em branco de verdade é formatado; um com dados que não se reconhecem fica como está.
        if (!c.TodoApagado()) return "cartão sem formato reconhecido e com dados: não mexi";
        c.Formatar(agora);
        formatou = true;
    }
    if (!c.LerFs()) return "sistema de arquivos do cartão não reconhecido: não mexi";
    const std::vector<Bytes> raiz0 = c.Entradas(0, 1);
    if (raiz0.empty()) return "raiz do cartão ilegível: não mexi";
    const uint32_t nRaiz = Ler32(&raiz0[0][4]);
    if (nRaiz < 2 || nRaiz > 4096) return "raiz do cartão ilegível: não mexi";
    const std::vector<Bytes> raiz = c.Entradas(0, nRaiz);
    if (raiz.size() != nRaiz) return "raiz do cartão ilegível: não mexi";
    for (const Bytes& e : raiz)
        if ((e[0] | (e[1] << 8)) & 0x8000 && std::strncmp(reinterpret_cast<const char*>(&e[0x40]), "BWNETCNF", 32) == 0)
            return "o cartão já tem a configuração de rede (BWNETCNF)";

    uint8_t id[8];
    std::string origem;
    IdDoConsole(bios, id, origem);
    std::vector<Arquivo> arquivos = Arquivos(id);
    const uint32_t nEnt = 2 + static_cast<uint32_t>(arquivos.size());
    std::vector<uint32_t> pasta;
    if (!c.Alocar((nEnt + 1) / 2, pasta)) return "cartão cheio: não gravei a rede";
    std::vector<Bytes> ents = {Entrada(0x8427, nEnt, 0, nRaiz, ".", agora), Entrada(0x8427, 0, 0, 0, "..", agora)};
    for (const Arquivo& a : arquivos) {
        std::vector<uint32_t> cs;
        if (!c.Alocar(std::max<size_t>(1, (a.dados.size() + kCluster - 1) / kCluster), cs)) return "cartão cheio: não gravei a rede";
        for (size_t k = 0; k < cs.size(); ++k) {
            const size_t ini = k * kCluster;
            c.PorCluster(c.alloc_ + cs[k], a.dados.data() + ini, std::min<size_t>(kCluster, a.dados.size() - ini));
        }
        ents.push_back(Entrada(0x8497, static_cast<uint32_t>(a.dados.size()), cs[0], 0, a.nome, agora));
    }
    for (size_t k = 0; k < ents.size(); k += 2) {
        Bytes dois = ents[k];
        if (k + 1 < ents.size()) dois.insert(dois.end(), ents[k + 1].begin(), ents[k + 1].end());
        c.PorCluster(c.alloc_ + pasta[k / 2], dois);
    }
    if (!c.PorEntrada(0, nRaiz, Entrada(0x842F, nEnt, pasta[0], 0, "BWNETCNF", agora))) return "cartão cheio: não gravei a rede";
    Bytes ponto = raiz[0];
    Por32(&ponto[4], nRaiz + 1);
    std::memcpy(&ponto[0x18], agora.b, 8);
    c.PorEntrada(0, 0, ponto);
    c.GravarFat();

    if (existia && !formatou) {
        const std::wstring copia = caminho + L".antes-da-rede";
        if (GetFileAttributesW(copia.c_str()) == INVALID_FILE_ATTRIBUTES && !CopyFileW(caminho.c_str(), copia.c_str(), TRUE))
            return "não consegui fazer a cópia de segurança do cartão: não mexi";
    }
    if (!GravarTrocando(caminho, c.Imagem())) return "não consegui gravar o cartão";
    char linha[160];
    std::snprintf(linha, sizeof(linha), "configuração de rede gravada no cartão%s (%d páginas, ID i.LINK %s %02X%02X%02X%02X%02X%02X%02X%02X)",
                  formatou ? ", que estava em branco e foi formatado" : "", c.Mudadas(), origem.c_str(),
                  id[0], id[1], id[2], id[3], id[4], id[5], id[6], id[7]);
    return linha;
}

}  // namespace ps2rede
