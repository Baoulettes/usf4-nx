// Message « Compilation des shaders » (ImGui), présent seulement pendant qu'on compile.
#pragma once

#include <chrono>

#include <rex/ui/imgui_dialog.h>
#include <imgui.h>

#include "me/me_native_system.h"

class Usf4ShaderOverlay final : public rex::ui::ImGuiDialog {
 public:
  // Fil de l'interface uniquement. `self` revient à nullptr quand le message se ferme.
  Usf4ShaderOverlay(rex::ui::ImGuiDrawer* drawer, Usf4ShaderOverlay** self)
      : rex::ui::ImGuiDialog(drawer), self_(self) {}
  ~Usf4ShaderOverlay() override { *self_ = nullptr; }

 protected:
  void OnDraw(ImGuiIO& io) override {
    uint32_t active = 0, done = 0;
    me::native::ShaderCompileStatus(active, done);
    const auto now = std::chrono::steady_clock::now();
    if (active) until_ = now + std::chrono::seconds(2);  // reste lisible même si c'est très court
    if (now > until_) {
      Close();
      return;
    }
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y - 60.0f), ImGuiCond_Always,
                            ImVec2(0.5f, 1.0f));
    ImGui::Begin("##usf4_shaders", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs);
    ImGui::Text("Compiling shaders... (%u)", done);
    ImGui::End();
  }

 private:
  Usf4ShaderOverlay** self_;
  std::chrono::steady_clock::time_point until_ = std::chrono::steady_clock::now() + std::chrono::seconds(2);
};
