// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2020 Danny Angelo Carminati Grein

#ifndef _UI_H_
#define _UI_H_

#include "gfx.h"
#include "imgui/imgui.h"
#include "imgui/IconsForkAwesome.h"

#include <stdint.h>

struct SDL_GPUDevice;
struct SDL_GPUCommandBuffer;
struct SDL_GPURenderPass;

struct ui_context
{
    win_context *win = nullptr;
    void *userdata = nullptr;
    bool viewports_enabled = true;
    bool show_stats_window = false;
    bool show_demo_window = false;
    bool show_another_window = false;
    ImVec4 clear_color = ImVec4(0.22f, 0.22f, 0.22f, 1.00f);
    bool use_sdlgpu = false;
};

ui_context ui_init(win_context &win, bool enable_viewports = true);
ui_context ui_init_sdlgpu(
    win_context &win,
    SDL_GPUDevice *gpu_device,
    uint32_t color_target_format,
    uint32_t depth_stencil_format,
    bool enable_viewports = false);
// shared CrossUO launcher/assistant theme: colors + style metrics applied on
// top of ui_init's default style (fonts and app-specific tweaks stay local)
void ui_style_launcher();
void ui_process_event(ui_context &, const SDL_Event *event);
void ui_newframe(ui_context &ctx);
void ui_draw(ui_context &ctx);
void ui_sdlgpu_prepare(ui_context &ctx, ImDrawData *draw_data, SDL_GPUCommandBuffer *cmd_buf);
void ui_sdlgpu_render(
    ui_context &ctx,
    ImDrawData *draw_data,
    SDL_GPUCommandBuffer *cmd_buf,
    SDL_GPURenderPass *render_pass,
    uint32_t target_width = 0,
    uint32_t target_height = 0);
void ui_sdlgpu_detach_device(ui_context &ctx);
void ui_update(ui_context &ctx);
void ui_shutdown(ui_context &ctx);

#endif // _UI_H_
