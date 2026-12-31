// Construit ou complète sa2_shaders.mesp sur la console.
#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace usf4::shaders {

struct BuildPaths {
  std::filesystem::path package;                   // sa2_shaders.mesp
  std::vector<std::filesystem::path> game_data;    // dossiers ou .nxpack, lus seulement si le paquet manque
  std::vector<std::filesystem::path> dumps;        // dossiers de vs_*.bin / ps_*.bin, lus à chaque démarrage
};

// Ne recompile jamais un conteneur déjà dans le paquet. Ne lève pas d'exception.
void UpdatePackage(const BuildPaths& paths, const std::function<void(const std::string&)>& log);

}  // namespace usf4::shaders
