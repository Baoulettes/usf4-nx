// Message « Compilation des shaders » (ImGui), présent seulement pendant qu'on compile.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

#include <rex/ui/imgui_dialog.h>
#include <imgui.h>

#include "me/me_native_system.h"

extern std::atomic<uint64_t> g_usf4_game_frames;  // usf4_frame_counter.cpp

// Images par seconde du jeu (pas de l'interface), en haut à gauche.
class Usf4FpsOverlay final : public rex::ui::ImGuiDialog {
 public:
  explicit Usf4FpsOverlay(rex::ui::ImGuiDrawer* drawer) : rex::ui::ImGuiDialog(drawer) {}

 protected:
  void OnDraw(ImGuiIO&) override {
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - since_).count();
    if (seconds >= 0.5) {
      const uint64_t frames = g_usf4_game_frames.load(std::memory_order_relaxed);
      fps_ = double(frames - frames_) / seconds;
      frames_ = frames;
      since_ = now;
    }
    ImGui::SetNextWindowPos(ImVec2(10.0f, 10.0f), ImGuiCond_Always);
    ImGui::Begin("##usf4_fps", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::Text("%.0f FPS", fps_);
    ImGui::End();
  }

 private:
  std::chrono::steady_clock::time_point since_ = std::chrono::steady_clock::now();
  uint64_t frames_ = 0;
  double fps_ = 0;
};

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
