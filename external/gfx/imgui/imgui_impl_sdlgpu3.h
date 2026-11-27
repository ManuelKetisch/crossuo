// dear imgui: Renderer Backend for SDL_GPU
// Adapted for Dear ImGui 1.92.9b (ImGuiBackendFlags_RendererHasTextures / ImTextureData)
// and SDL3 3.4.21 (SDL_gpu.h) in CrossUO (MOD-030 / ADR-001b).
//
// Important SDL_GPU rule:
//   ImGui_ImplSDLGPU3_PrepareDrawData() MUST be called STRICTLY BEFORE beginning
//   the target SDL_GPURenderPass (uploads dynamic font/user textures and VB/IB).
//   ImGui_ImplSDLGPU3_RenderDrawData() MUST be called STRICTLY INSIDE the active
//   SDL_GPURenderPass.

#pragma once
#include "imgui.h"
#ifndef IMGUI_DISABLE

#include <SDL3/SDL_gpu.h>

struct ImGui_ImplSDLGPU3_InitInfo
{
    SDL_GPUDevice*              Device = nullptr;
    SDL_GPUTextureFormat        ColorTargetFormat = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_GPUTextureFormat        DepthStencilFormat = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_GPUSampleCount          MSAASamples = SDL_GPU_SAMPLECOUNT_1;
    SDL_GPUSwapchainComposition SwapchainComposition = SDL_GPU_SWAPCHAINCOMPOSITION_SDR;
    SDL_GPUPresentMode          PresentMode = SDL_GPU_PRESENTMODE_VSYNC;
};

struct ImGui_ImplSDLGPU3_RenderState
{
    SDL_GPUDevice*  Device = nullptr;
    SDL_GPUSampler* SamplerLinear = nullptr;
    SDL_GPUSampler* SamplerNearest = nullptr;
    SDL_GPUSampler* SamplerCurrent = nullptr;
};

IMGUI_IMPL_API bool ImGui_ImplSDLGPU3_Init(ImGui_ImplSDLGPU3_InitInfo* info);
IMGUI_IMPL_API void ImGui_ImplSDLGPU3_Shutdown();
// Detach backend from an already-destroyed SDL_GPUDevice so ImGui_ImplSDLGPU3_Shutdown()
// frees CPU backend state and marks textures destroyed without calling SDL_Release* on a dead device.
IMGUI_IMPL_API void ImGui_ImplSDLGPU3_DetachDevice();
IMGUI_IMPL_API void ImGui_ImplSDLGPU3_NewFrame();
IMGUI_IMPL_API void ImGui_ImplSDLGPU3_PrepareDrawData(ImDrawData* draw_data, SDL_GPUCommandBuffer* command_buffer);
IMGUI_IMPL_API void ImGui_ImplSDLGPU3_RenderDrawData(
    ImDrawData* draw_data,
    SDL_GPUCommandBuffer* command_buffer,
    SDL_GPURenderPass* render_pass,
    SDL_GPUGraphicsPipeline* pipeline = nullptr,
    uint32_t target_width = 0,
    uint32_t target_height = 0);

IMGUI_IMPL_API void ImGui_ImplSDLGPU3_CreateDeviceObjects();
IMGUI_IMPL_API void ImGui_ImplSDLGPU3_DestroyDeviceObjects();
IMGUI_IMPL_API void ImGui_ImplSDLGPU3_UpdateTexture(ImTextureData* tex);

#endif // #ifndef IMGUI_DISABLE
