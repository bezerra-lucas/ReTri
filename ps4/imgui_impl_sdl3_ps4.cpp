// Minimal ImGui SDL3 backend for PS4 Orbis OS (1920x1080 VideoOut; controller nav handled by ReTri's launcher_pad_event).
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include <SDL3/SDL.h>

static Uint64 g_last_ns = 0;

bool ImGui_ImplSDL3_InitForVulkan(SDL_Window *window) {
    (void)window;
    ImGuiIO &io = ImGui::GetIO();
    io.BackendPlatformName = "imgui_impl_sdl3_ps4";
    io.DisplaySize = ImVec2(1920.0f, 1080.0f);
    io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
    g_last_ns = SDL_GetTicksNS();
    return true;
}

void ImGui_ImplSDL3_Shutdown() {
    ImGuiIO &io = ImGui::GetIO();
    io.BackendPlatformName = nullptr;
}

void ImGui_ImplSDL3_NewFrame() {
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2(1920.0f, 1080.0f);
    io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
    Uint64 now = SDL_GetTicksNS();
    float dt = g_last_ns ? (float)((double)(now - g_last_ns) / 1e9) : (1.0f / 60.0f);
    g_last_ns = now;
    io.DeltaTime = (dt > 0.0f && dt < 0.5f) ? dt : (1.0f / 60.0f);
}

bool ImGui_ImplSDL3_ProcessEvent(const SDL_Event *event) {
    (void)event;
    return false;
}

void ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode mode, SDL_Gamepad **manual_gamepads_array,
                                   int manual_gamepads_count) {
    (void)mode;
    (void)manual_gamepads_array;
    (void)manual_gamepads_count;
}
