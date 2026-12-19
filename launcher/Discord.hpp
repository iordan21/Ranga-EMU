#ifndef LAUNCHER_DISCORD_HPP
#define LAUNCHER_DISCORD_HPP

#include "Library.hpp"

#include <string>

// "Jogando <jogo>" no perfil do Discord, com o console e a capa: o Rich Presence. O Discord de PC aberto escuta num
// cano local do Windows (\\.\pipe\discord-ipc-0); nada vai pela internet daqui. O mesmo protocolo do Ranga YTM e do
// Ranga TV: [op uint32][tamanho uint32][JSON]. Sem o Discord aberto, nada acontece.
//
// Quem chama é o Runner::Await, que todo jogo atravessa (runtime, port, emulador de fora e Ranga Retro): Playing ao
// começar a esperar o processo, Stopped quando ele termina. Liga e desliga em Emuladores > Backup e nuvem
// (engines.ini [Ranga] discord, ligado por padrão).
namespace Ranga::Discord {

bool Enabled(const std::wstring& root);
void SetEnabled(const std::wstring& root, bool on);

void Playing(const std::wstring& root, const Game& game);
void Stopped();

}

#endif
