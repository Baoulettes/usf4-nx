// Compilation d'un conteneur de shader Xbox 360 en SPIR-V, sur la console :
// XenosRecomp (-> HLSL), adaptation du HLSL, puis glslang. Aucun appel à DXC.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace usf4::shaders {

void CompilerInit();      // une fois, avant les threads
void CompilerShutdown();  // une fois, après les threads

// Sûr entre threads. false : `error` dit pourquoi.
bool Compile(const std::vector<uint8_t>& container, std::vector<uint32_t>& spirv, std::string& error);

// Réécritures nécessaires au front-end HLSL de glslang (exposées pour les tests).
std::string AdaptForGlslang(std::string hlsl);

}  // namespace usf4::shaders
