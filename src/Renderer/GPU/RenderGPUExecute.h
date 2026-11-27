// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

struct RenderCmdList;

bool RenderGPUExecute_Init();
void RenderGPUExecute_Shutdown();
// Parses and stages the command list; actual GPU submission occurs on
// RenderGPUExecute_ConsumeFramePresented() (inside Render_SwapBuffers) so the
// ImGui overlay built in AssistantWindow_DrawOverlay() composites on the same frame.
bool RenderGPUExecute_Execute(RenderCmdList *cmdList);
bool RenderGPUExecute_ConsumeFramePresented();
