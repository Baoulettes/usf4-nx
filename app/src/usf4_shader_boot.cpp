#include "usf4_shader_boot.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <system_error>

#include <rex/logging.h>

#include "me/native/usf4_shader_build.h"

void Usf4BuildShaders(const std::filesystem::path& exe, const std::filesystem::path& game) {
  namespace fs = std::filesystem;
  std::error_code ec;
  const char* env = std::getenv("SA2_SHADER_LIBRARY");
  const fs::path package = env && *env ? fs::path(env) : exe / "sa2_shaders.mesp";

  fs::path pack = game;
  pack += ".nxpack";
  usf4::shaders::BuildPaths build;
  build.package = package;
  build.game_data = {fs::is_directory(game, ec) ? game : pack};
  build.dumps = {exe / "shaders", exe / "missing", exe / "dumps"};

  // Pas de console texte ici : consoleInit() est le suspect du plantage au lancement sur Switch 2.
  // Journal à part, fermé après chaque ligne : il reste lisible si la console plante ou si on quitte en route.
  const fs::path log_path = exe / "shader_build.log";
  std::remove(log_path.string().c_str());
  const auto log = [&](const std::string& line) {
    if (std::FILE* f = std::fopen(log_path.string().c_str(), "ab")) {
      std::fprintf(f, "%s\n", line.c_str());
      std::fclose(f);
    }
    REXLOG_INFO("[shaders] {}", line);
  };

  log(" paquet : " + package.string() + (fs::exists(package, ec) ? " (présent)" : " (absent)"));
  log(" jeu : " + build.game_data[0].string() + (fs::exists(build.game_data[0], ec) ? "" : " (INTROUVABLE)"));
  usf4::shaders::UpdatePackage(build, log);
  log(" fin de la préparation des shaders");

}
