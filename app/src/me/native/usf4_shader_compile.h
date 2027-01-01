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

// Un vertex shader que Direct3D a réécrit peut garder l'en-tête d'un autre programme (déclarations fausses).
// Cherche parmi `models` un en-tête dont les déclarations et les lectures de sommets sont celles du microcode de
// `container`, et le remplace. false : aucun modèle ne convient.
bool RepairVertexHeader(const std::vector<uint8_t>& container,
                        const std::vector<const std::vector<uint8_t>*>& models, std::vector<uint8_t>& repaired);

// Conteneur pour un programme que Direct3D a fabriqué ou réécrit : le microcode exact chargé par le jeu, sans
// table de constantes, relié par numéro de registre (la même chose que shaders/tools/wrap_raw_shader.py).
std::vector<uint8_t> WrapRawShader(const std::vector<uint32_t>& microcode, bool vertex);

// Réécritures nécessaires au front-end HLSL de glslang (exposées pour les tests).
std::string AdaptForGlslang(std::string hlsl);

}  // namespace usf4::shaders
