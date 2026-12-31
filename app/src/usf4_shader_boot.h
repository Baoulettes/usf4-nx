// Construction du paquet de shaders au démarrage, avant que la fenêtre et Vulkan n'existent.
#pragma once

#include <filesystem>

void Usf4BuildShaders(const std::filesystem::path& exe_folder, const std::filesystem::path& game_data_root);
