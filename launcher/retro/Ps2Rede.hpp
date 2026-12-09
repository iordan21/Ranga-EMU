// Configuração de rede do PS2 gravada no memory card antes do jogo ligar (a pasta BWNETCNF que o "Your Network
// Configuration file" dos jogos lê): adaptador de rede da Sony, IP automático (DHCP). Assim um jogo online acha a
// configuração sem o jogador passar pelo assistente de rede de outro jogo.
#pragma once

#include <string>

namespace ps2rede {

// cartao: o .ps2 do slot 1 (8 MB com ECC; se não existir, é criado). bios: o BIOS que o core vai usar; o ID i.LINK que
// codifica os arquivos vem do .nvm ao lado dele, como o core faz. Só mexe se faltar a BWNETCNF: cartão em branco é
// formatado; cartão já usado ganha uma cópia de segurança (<cartao>.antes-da-rede) antes da primeira gravação.
// Devolve uma linha para o log, dizendo o que fez ou por que não fez.
std::string Preparar(const std::wstring& cartao, const std::wstring& bios);

}  // namespace ps2rede
