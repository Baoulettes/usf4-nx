// Construit ou complète sa2_shaders.mesp sur la console.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "sa2_shader_library.h"

namespace usf4::shaders {

struct BuildPaths {
  std::filesystem::path package;                   // sa2_shaders.mesp
  std::vector<std::filesystem::path> game_data;    // dossiers ou .nxpack, lus seulement si le paquet manque
  std::vector<std::filesystem::path> dumps;        // dossiers de vs_*.bin / ps_*.bin, lus à chaque démarrage
};

// Ne recompile jamais un conteneur déjà dans le paquet. Ne lève pas d'exception.
void UpdatePackage(const BuildPaths& paths, const std::function<void(const std::string&)>& log);

// Shaders compilés en cours de partie : ajoutés à un petit fichier à côté du paquet, puis fusionnés dans
// sa2_shaders.mesp (et .idx) au lancement suivant, avant que le paquet ne soit ouvert. Ne lèvent pas d'exception.
void AppendPending(const std::filesystem::path& package, const std::vector<uint8_t>& container,
                   const std::vector<uint32_t>& spirv);
// Réécrit tout le paquet (et l'index) puis retire le fichier .new. false : `error` dit pourquoi.
bool SavePackage(const std::filesystem::path& package, std::vector<sa2::native::Shader> shaders, std::string& error);
void MergePending(const std::filesystem::path& package, const std::function<void(const std::string&)>& log);

}  // namespace usf4::shaders
