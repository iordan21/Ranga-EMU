#pragma once

// O endereço do PC que hospeda: uma fonte da atualização automática além do GitHub. O de verdade fica em Enderecos.local.hpp, que não vai para o git (assim o código pode ir para o GitHub sem
// mostrar onde está o servidor). Sem ele, o Ranga compila com o endereço vazio: a atualização vem do GitHub e do que
// estiver no engines.ini ([Ranga] atualizacao).
#if __has_include("Enderecos.local.hpp")
#include "Enderecos.local.hpp"
#else
#define RANGA_FONTE_ATUALIZACAO L""
#endif
