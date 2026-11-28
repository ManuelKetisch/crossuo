// dear imgui: Renderer Backend for SDL_GPU
// Adapted for Dear ImGui 1.92.9b (ImGuiBackendFlags_RendererHasTextures / ImTextureData)
// and SDL3 3.4.21 (SDL_gpu.h) in CrossUO (MOD-030 / ADR-001b).

#include "imgui.h"
#ifndef IMGUI_DISABLE
#include "imgui_impl_sdlgpu3.h"

#include <stdint.h>
#include <string.h>

// Embedded MSL shaders for Apple Silicon Metal (SDL_GPU_SHADERFORMAT_MSL).
// Follows SDL_GPU Metal slot conventions:
//   Vertex:   [[buffer(0)]] uniform, [[stage_in]] attributes (pos@0, uv@1, col@2)
//   Fragment: [[texture(0)]]/[[sampler(0)]]
static const char kImGuiMslVertex[] = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct VertexIn
{
    float2 pos [[attribute(0)]];
    float2 uv  [[attribute(1)]];
    float4 col [[attribute(2)]];
};

struct VertexOut
{
    float4 position [[position]];
    float2 uv;
    float4 col;
};

struct Uniforms
{
    float2 scale;
    float2 translate;
};

vertex VertexOut main0(
    VertexIn in [[stage_in]],
    constant Uniforms& u [[buffer(0)]])
{
    VertexOut out;
    out.position = float4(in.pos * u.scale + u.translate, 0.0f, 1.0f);
    out.uv = in.uv;
    out.col = in.col;
    return out;
}
)MSL";

static const char kImGuiMslFragment[] = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct VertexOut
{
    float4 position [[position]];
    float2 uv;
    float4 col;
};

fragment float4 main0(
    VertexOut in [[stage_in]],
    texture2d<float> uTex [[texture(0)]],
    sampler sTex [[sampler(0)]])
{
    return in.col * uTex.sample(sTex, in.uv);
}
)MSL";

struct ImGui_ImplSDLGPU3_FrameData
{
    SDL_GPUBuffer*         VertexBuffer = nullptr;
    SDL_GPUTransferBuffer* VertexTransferBuffer = nullptr;
    uint32_t               VertexBufferSize = 0;

    SDL_GPUBuffer*         IndexBuffer = nullptr;
    SDL_GPUTransferBuffer* IndexTransferBuffer = nullptr;
    uint32_t               IndexBufferSize = 0;
};

struct ImGui_ImplSDLGPU3_ViewportData
{
    SDL_Window* Window = nullptr;
    SDL_GPUGraphicsPipeline* Pipeline = nullptr;
    ImGui_ImplSDLGPU3_FrameData FrameData;
};

struct ImGui_ImplSDLGPU3_Data
{
    ImGui_ImplSDLGPU3_InitInfo InitInfo;

    SDL_GPUShader*           VertexShader = nullptr;
    SDL_GPUShader*           FragmentShader = nullptr;
    SDL_GPUGraphicsPipeline* Pipeline = nullptr;
    SDL_GPUSampler*          SamplerLinear = nullptr;
    SDL_GPUSampler*          SamplerNearest = nullptr;

    SDL_GPUTransferBuffer*   TexTransferBuffer = nullptr;
    uint32_t                 TexTransferBufferSize = 0;

    ImGui_ImplSDLGPU3_FrameData MainWindowFrameData;
};

static ImGui_ImplSDLGPU3_Data* ImGui_ImplSDLGPU3_GetBackendData()
{
    return ImGui::GetCurrentContext()
        ? (ImGui_ImplSDLGPU3_Data*)ImGui::GetIO().BackendRendererUserData
        : nullptr;
}

static bool ImGui_ImplSDLGPU3_EnsureBuffer(
    SDL_GPUDevice* device,
    SDL_GPUBufferUsageFlags usage,
    SDL_GPUBuffer** buffer,
    SDL_GPUTransferBuffer** transferBuffer,
    uint32_t* currentSize,
    uint32_t requiredSize)
{
    if (requiredSize == 0)
        return true;
    if (*currentSize >= requiredSize && *buffer != nullptr && *transferBuffer != nullptr)
        return true;

    uint32_t newSize = (*currentSize > 0) ? *currentSize : 65536u;
    while (newSize < requiredSize)
    {
        if (newSize > (UINT32_MAX / 2u))
        {
            newSize = requiredSize;
            break;
        }
        newSize *= 2u;
    }

    SDL_GPUBufferCreateInfo bufInfo = {};
    bufInfo.usage = usage;
    bufInfo.size = newSize;
    SDL_GPUBuffer* newBuf = SDL_CreateGPUBuffer(device, &bufInfo);
    if (newBuf == nullptr)
        return false;

    SDL_GPUTransferBufferCreateInfo xferInfo = {};
    xferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    xferInfo.size = newSize;
    SDL_GPUTransferBuffer* newXfer = SDL_CreateGPUTransferBuffer(device, &xferInfo);
    if (newXfer == nullptr)
    {
        SDL_ReleaseGPUBuffer(device, newBuf);
        return false;
    }

    if (*buffer != nullptr)
        SDL_ReleaseGPUBuffer(device, *buffer);
    if (*transferBuffer != nullptr)
        SDL_ReleaseGPUTransferBuffer(device, *transferBuffer);

    *buffer = newBuf;
    *transferBuffer = newXfer;
    *currentSize = newSize;
    return true;
}

static bool ImGui_ImplSDLGPU3_EnsureTexTransferBuffer(ImGui_ImplSDLGPU3_Data* bd, uint32_t requiredSize)
{
    if (requiredSize == 0)
        return true;
    if (bd->TexTransferBuffer != nullptr && bd->TexTransferBufferSize >= requiredSize)
        return true;

    uint32_t newSize = (bd->TexTransferBufferSize > 0) ? bd->TexTransferBufferSize : (256u * 1024u);
    while (newSize < requiredSize)
    {
        if (newSize > (UINT32_MAX / 2u))
        {
            newSize = requiredSize;
            break;
        }
        newSize *= 2u;
    }

    SDL_GPUTransferBufferCreateInfo xferInfo = {};
    xferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    xferInfo.size = newSize;
    SDL_GPUTransferBuffer* newXfer = SDL_CreateGPUTransferBuffer(bd->InitInfo.Device, &xferInfo);
    if (newXfer == nullptr)
        return false;

    if (bd->TexTransferBuffer != nullptr)
        SDL_ReleaseGPUTransferBuffer(bd->InitInfo.Device, bd->TexTransferBuffer);

    bd->TexTransferBuffer = newXfer;
    bd->TexTransferBufferSize = newSize;
    return true;
}

static void ImGui_ImplSDLGPU3_DestroyTexture(ImGui_ImplSDLGPU3_Data* bd, ImTextureData* tex)
{
    if (tex == nullptr)
        return;
    SDL_GPUTexture* gpuTex = (SDL_GPUTexture*)(intptr_t)tex->GetTexID();
    if (gpuTex != nullptr && bd != nullptr && bd->InitInfo.Device != nullptr)
        SDL_ReleaseGPUTexture(bd->InitInfo.Device, gpuTex);
    tex->SetTexID(ImTextureID_Invalid);
    tex->SetStatus(ImTextureStatus_Destroyed);
    tex->BackendUserData = nullptr;
}

static void ImGui_ImplSDLGPU3_UploadTextureRegion(
    ImGui_ImplSDLGPU3_Data* bd,
    SDL_GPUCommandBuffer* cmdBuf,
    ImTextureData* tex,
    uint32_t x,
    uint32_t y,
    uint32_t w,
    uint32_t h)
{
    if (w == 0 || h == 0 || tex->Pixels == nullptr)
        return;
    SDL_GPUTexture* gpuTex = (SDL_GPUTexture*)(intptr_t)tex->GetTexID();
    if (gpuTex == nullptr)
        return;

    const uint32_t dstPitch = w * 4u;
    const uint32_t uploadBytes = dstPitch * h;
    if (!ImGui_ImplSDLGPU3_EnsureTexTransferBuffer(bd, uploadBytes))
        return;

    uint8_t* mapped = (uint8_t*)SDL_MapGPUTransferBuffer(bd->InitInfo.Device, bd->TexTransferBuffer, true);
    if (mapped == nullptr)
        return;

    if (tex->Format == ImTextureFormat_RGBA32)
    {
        for (uint32_t row = 0; row < h; ++row)
        {
            const void* srcRow = tex->GetPixelsAt((int)x, (int)(y + row));
            memcpy(mapped + size_t(row) * size_t(dstPitch), srcRow, dstPitch);
        }
    }
    else
    {
        // Expand ImTextureFormat_Alpha8 -> RGBA32 (255, 255, 255, alpha)
        for (uint32_t row = 0; row < h; ++row)
        {
            const uint8_t* srcRow = (const uint8_t*)tex->GetPixelsAt((int)x, (int)(y + row));
            uint8_t* dstRow = mapped + size_t(row) * size_t(dstPitch);
            for (uint32_t col = 0; col < w; ++col)
            {
                dstRow[col * 4u + 0u] = 255u;
                dstRow[col * 4u + 1u] = 255u;
                dstRow[col * 4u + 2u] = 255u;
                dstRow[col * 4u + 3u] = srcRow[col];
            }
        }
    }

    SDL_UnmapGPUTransferBuffer(bd->InitInfo.Device, bd->TexTransferBuffer);

    SDL_GPUCopyPass* copyPass = SDL_BeginGPUCopyPass(cmdBuf);
    if (copyPass != nullptr)
    {
        SDL_GPUTextureTransferInfo srcInfo = {};
        srcInfo.transfer_buffer = bd->TexTransferBuffer;
        srcInfo.offset = 0;
        srcInfo.pixels_per_row = w;
        srcInfo.rows_per_layer = h;

        SDL_GPUTextureRegion dstRegion = {};
        dstRegion.texture = gpuTex;
        dstRegion.mip_level = 0;
        dstRegion.layer = 0;
        dstRegion.x = x;
        dstRegion.y = y;
        dstRegion.z = 0;
        dstRegion.w = w;
        dstRegion.h = h;
        dstRegion.d = 1;

        SDL_UploadToGPUTexture(copyPass, &srcInfo, &dstRegion, false);
        SDL_EndGPUCopyPass(copyPass);
    }
}

static void ImGui_ImplSDLGPU3_ProcessTextureWithCmdBuf(
    ImGui_ImplSDLGPU3_Data* bd,
    SDL_GPUCommandBuffer* cmdBuf,
    ImTextureData* tex)
{
    if (tex->Status == ImTextureStatus_WantCreate)
    {
        IM_ASSERT(tex->TexID == ImTextureID_Invalid && tex->BackendUserData == nullptr);
        SDL_GPUTextureCreateInfo texInfo = {};
        texInfo.type = SDL_GPU_TEXTURETYPE_2D;
        texInfo.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        texInfo.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        texInfo.width = (Uint32)tex->Width;
        texInfo.height = (Uint32)tex->Height;
        texInfo.layer_count_or_depth = 1;
        texInfo.num_levels = 1;
        texInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;

        SDL_GPUTexture* gpuTex = SDL_CreateGPUTexture(bd->InitInfo.Device, &texInfo);
        if (gpuTex == nullptr)
            return;

        tex->SetTexID((ImTextureID)(intptr_t)gpuTex);
        tex->BackendUserData = (void*)gpuTex;
        ImGui_ImplSDLGPU3_UploadTextureRegion(
            bd, cmdBuf, tex, 0u, 0u, (uint32_t)tex->Width, (uint32_t)tex->Height);
        tex->SetStatus(ImTextureStatus_OK);
    }
    else if (tex->Status == ImTextureStatus_WantUpdates)
    {
        if (tex->Updates.Size > 0)
        {
            for (int i = 0; i < tex->Updates.Size; ++i)
            {
                const ImTextureRect& r = tex->Updates[i];
                ImGui_ImplSDLGPU3_UploadTextureRegion(bd, cmdBuf, tex, r.x, r.y, r.w, r.h);
            }
        }
        else if (tex->UpdateRect.w > 0 && tex->UpdateRect.h > 0)
        {
            const ImTextureRect& r = tex->UpdateRect;
            ImGui_ImplSDLGPU3_UploadTextureRegion(bd, cmdBuf, tex, r.x, r.y, r.w, r.h);
        }
        tex->SetStatus(ImTextureStatus_OK);
    }
    else if (tex->Status == ImTextureStatus_WantDestroy && tex->UnusedFrames > 0)
    {
        ImGui_ImplSDLGPU3_DestroyTexture(bd, tex);
    }
}

void ImGui_ImplSDLGPU3_UpdateTexture(ImTextureData* tex)
{
    ImGui_ImplSDLGPU3_Data* bd = ImGui_ImplSDLGPU3_GetBackendData();
    if (bd == nullptr || bd->InitInfo.Device == nullptr || tex == nullptr)
        return;

    if (tex->Status == ImTextureStatus_WantDestroy && tex->UnusedFrames > 0)
    {
        ImGui_ImplSDLGPU3_DestroyTexture(bd, tex);
        return;
    }

    if (tex->Status == ImTextureStatus_WantCreate || tex->Status == ImTextureStatus_WantUpdates)
    {
        SDL_GPUCommandBuffer* cmdBuf = SDL_AcquireGPUCommandBuffer(bd->InitInfo.Device);
        if (cmdBuf != nullptr)
        {
            ImGui_ImplSDLGPU3_ProcessTextureWithCmdBuf(bd, cmdBuf, tex);
            SDL_SubmitGPUCommandBuffer(cmdBuf);
        }
    }
}

static SDL_GPUGraphicsPipeline* ImGui_ImplSDLGPU3_CreatePipeline(
    ImGui_ImplSDLGPU3_Data* bd, SDL_GPUTextureFormat color_format, SDL_GPUTextureFormat depth_format)
{
    SDL_GPUVertexBufferDescription vbDesc = {};
    vbDesc.slot = 0;
    vbDesc.pitch = sizeof(ImDrawVert);
    vbDesc.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
    vbDesc.instance_step_rate = 0;

    SDL_GPUVertexAttribute attrs[3] = {};
    attrs[0].location = 0;
    attrs[0].buffer_slot = 0;
    attrs[0].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
    attrs[0].offset = (Uint32)offsetof(ImDrawVert, pos);

    attrs[1].location = 1;
    attrs[1].buffer_slot = 0;
    attrs[1].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
    attrs[1].offset = (Uint32)offsetof(ImDrawVert, uv);

    attrs[2].location = 2;
    attrs[2].buffer_slot = 0;
    attrs[2].format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM;
    attrs[2].offset = (Uint32)offsetof(ImDrawVert, col);

    SDL_GPUColorTargetDescription colorDesc = {};
    colorDesc.format = color_format;
    colorDesc.blend_state.enable_blend = true;
    colorDesc.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
    colorDesc.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    colorDesc.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
    colorDesc.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    colorDesc.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    colorDesc.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    colorDesc.blend_state.color_write_mask =
        SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_G |
        SDL_GPU_COLORCOMPONENT_B | SDL_GPU_COLORCOMPONENT_A;

    SDL_GPUGraphicsPipelineCreateInfo pipInfo = {};
    pipInfo.vertex_shader = bd->VertexShader;
    pipInfo.fragment_shader = bd->FragmentShader;
    pipInfo.vertex_input_state.vertex_buffer_descriptions = &vbDesc;
    pipInfo.vertex_input_state.num_vertex_buffers = 1;
    pipInfo.vertex_input_state.vertex_attributes = attrs;
    pipInfo.vertex_input_state.num_vertex_attributes = 3;
    pipInfo.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    pipInfo.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    pipInfo.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    pipInfo.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    pipInfo.multisample_state.sample_count = bd->InitInfo.MSAASamples;
    pipInfo.depth_stencil_state.enable_depth_test = false;
    pipInfo.depth_stencil_state.enable_depth_write = false;
    pipInfo.depth_stencil_state.enable_stencil_test = false;
    pipInfo.target_info.color_target_descriptions = &colorDesc;
    pipInfo.target_info.num_color_targets = 1;
    if (depth_format != SDL_GPU_TEXTUREFORMAT_INVALID)
    {
        pipInfo.target_info.has_depth_stencil_target = true;
        pipInfo.target_info.depth_stencil_format = depth_format;
    }

    return SDL_CreateGPUGraphicsPipeline(bd->InitInfo.Device, &pipInfo);
}

static void ImGui_ImplSDLGPU3_ReleaseFrame(
    SDL_GPUDevice* device, ImGui_ImplSDLGPU3_FrameData& frame)
{
    if (frame.VertexBuffer) SDL_ReleaseGPUBuffer(device, frame.VertexBuffer);
    if (frame.IndexBuffer) SDL_ReleaseGPUBuffer(device, frame.IndexBuffer);
    if (frame.VertexTransferBuffer) SDL_ReleaseGPUTransferBuffer(device, frame.VertexTransferBuffer);
    if (frame.IndexTransferBuffer) SDL_ReleaseGPUTransferBuffer(device, frame.IndexTransferBuffer);
    frame = {};
}

static ImGui_ImplSDLGPU3_FrameData& ImGui_ImplSDLGPU3_GetFrame(
    ImGui_ImplSDLGPU3_Data* bd, const ImDrawData* draw_data)
{
    auto* viewport = draw_data->OwnerViewport;
    auto* data = viewport && viewport != ImGui::GetMainViewport()
        ? static_cast<ImGui_ImplSDLGPU3_ViewportData*>(viewport->RendererUserData) : nullptr;
    return data ? data->FrameData : bd->MainWindowFrameData;
}

static void ImGui_ImplSDLGPU3_CreateViewport(ImGuiViewport* viewport)
{
    auto* bd = ImGui_ImplSDLGPU3_GetBackendData();
    auto* window = SDL_GetWindowFromID(static_cast<SDL_WindowID>(
        reinterpret_cast<uintptr_t>(viewport->PlatformHandle)));
    if (!window || !SDL_ClaimWindowForGPUDevice(bd->InitInfo.Device, window))
        return;

    auto* data = IM_NEW(ImGui_ImplSDLGPU3_ViewportData)();
    data->Window = window;
    if (SDL_WindowSupportsGPUPresentMode(
            bd->InitInfo.Device, window, SDL_GPU_PRESENTMODE_MAILBOX))
    {
        SDL_SetGPUSwapchainParameters(bd->InitInfo.Device, window,
            SDL_GPU_SWAPCHAINCOMPOSITION_SDR, SDL_GPU_PRESENTMODE_MAILBOX);
    }
    data->Pipeline = ImGui_ImplSDLGPU3_CreatePipeline(bd,
        SDL_GetGPUSwapchainTextureFormat(bd->InitInfo.Device, window), SDL_GPU_TEXTUREFORMAT_INVALID);
    if (data->Pipeline == nullptr)
    {
        SDL_ReleaseWindowFromGPUDevice(bd->InitInfo.Device, window);
        IM_DELETE(data);
        return;
    }
    viewport->RendererUserData = data;
}

static void ImGui_ImplSDLGPU3_DestroyViewport(ImGuiViewport* viewport)
{
    auto* data = static_cast<ImGui_ImplSDLGPU3_ViewportData*>(viewport->RendererUserData);
    if (data == nullptr)
        return;
    auto* bd = ImGui_ImplSDLGPU3_GetBackendData();
    if (bd->InitInfo.Device)
    {
        ImGui_ImplSDLGPU3_ReleaseFrame(bd->InitInfo.Device, data->FrameData);
        SDL_ReleaseGPUGraphicsPipeline(bd->InitInfo.Device, data->Pipeline);
        SDL_ReleaseWindowFromGPUDevice(bd->InitInfo.Device, data->Window);
    }
    IM_DELETE(data);
    viewport->RendererUserData = nullptr;
}

static void ImGui_ImplSDLGPU3_RenderViewport(ImGuiViewport* viewport, void*)
{
    auto* bd = ImGui_ImplSDLGPU3_GetBackendData();
    auto* data = static_cast<ImGui_ImplSDLGPU3_ViewportData*>(viewport->RendererUserData);
    if (!data || !bd->InitInfo.Device || !viewport->DrawData)
        return;

    SDL_GPUCommandBuffer* commands = SDL_AcquireGPUCommandBuffer(bd->InitInfo.Device);
    if (!commands)
        return;
    SDL_GPUTexture* texture = nullptr;
    uint32_t width = 0, height = 0;
    if (!SDL_AcquireGPUSwapchainTexture(commands, data->Window, &texture, &width, &height) || !texture)
    {
        SDL_CancelGPUCommandBuffer(commands);
        return;
    }

    ImGui_ImplSDLGPU3_PrepareDrawData(viewport->DrawData, commands);
    SDL_GPUColorTargetInfo target = {};
    target.texture = texture;
    target.clear_color = { 0.03f, 0.04f, 0.05f, 1.0f };
    target.load_op = SDL_GPU_LOADOP_CLEAR;
    target.store_op = SDL_GPU_STOREOP_STORE;
    if (auto* pass = SDL_BeginGPURenderPass(commands, &target, 1, nullptr))
    {
        ImGui_ImplSDLGPU3_RenderDrawData(viewport->DrawData, commands, pass,
            data->Pipeline, width, height);
        SDL_EndGPURenderPass(pass);
    }
    SDL_SubmitGPUCommandBuffer(commands);
}

void ImGui_ImplSDLGPU3_CreateDeviceObjects()
{
    ImGui_ImplSDLGPU3_Data* bd = ImGui_ImplSDLGPU3_GetBackendData();
    if (bd == nullptr || bd->InitInfo.Device == nullptr)
        return;
    if (bd->Pipeline != nullptr)
        return;

    SDL_GPUDevice* device = bd->InitInfo.Device;

    SDL_GPUSamplerCreateInfo linInfo = {};
    linInfo.min_filter = SDL_GPU_FILTER_LINEAR;
    linInfo.mag_filter = SDL_GPU_FILTER_LINEAR;
    linInfo.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
    linInfo.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    linInfo.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    linInfo.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    linInfo.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
    linInfo.max_anisotropy = 1.0f;
    bd->SamplerLinear = SDL_CreateGPUSampler(device, &linInfo);

    SDL_GPUSamplerCreateInfo nearInfo = linInfo;
    nearInfo.min_filter = SDL_GPU_FILTER_NEAREST;
    nearInfo.mag_filter = SDL_GPU_FILTER_NEAREST;
    nearInfo.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    bd->SamplerNearest = SDL_CreateGPUSampler(device, &nearInfo);

    const SDL_GPUShaderFormat formats = SDL_GetGPUShaderFormats(device);
    if ((formats & SDL_GPU_SHADERFORMAT_MSL) != 0u)
    {
        SDL_GPUShaderCreateInfo vsInfo = {};
        vsInfo.code = (const Uint8*)kImGuiMslVertex;
        vsInfo.code_size = strlen(kImGuiMslVertex);
        vsInfo.entrypoint = "main0";
        vsInfo.format = SDL_GPU_SHADERFORMAT_MSL;
        vsInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;
        vsInfo.num_uniform_buffers = 1;
        bd->VertexShader = SDL_CreateGPUShader(device, &vsInfo);

        SDL_GPUShaderCreateInfo fsInfo = {};
        fsInfo.code = (const Uint8*)kImGuiMslFragment;
        fsInfo.code_size = strlen(kImGuiMslFragment);
        fsInfo.entrypoint = "main0";
        fsInfo.format = SDL_GPU_SHADERFORMAT_MSL;
        fsInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
        fsInfo.num_samplers = 1;
        bd->FragmentShader = SDL_CreateGPUShader(device, &fsInfo);
    }

    if (bd->VertexShader == nullptr || bd->FragmentShader == nullptr)
        return;

    bd->Pipeline = ImGui_ImplSDLGPU3_CreatePipeline(
        bd, bd->InitInfo.ColorTargetFormat, bd->InitInfo.DepthStencilFormat);
}

void ImGui_ImplSDLGPU3_DestroyDeviceObjects()
{
    ImGui_ImplSDLGPU3_Data* bd = ImGui_ImplSDLGPU3_GetBackendData();
    if (bd == nullptr)
        return;

    SDL_GPUDevice* device = bd->InitInfo.Device;

    // Destroy all registered textures owned exclusively by this context (ImGui 1.92 contract).
    for (ImTextureData* tex : ImGui::GetPlatformIO().Textures)
    {
        if (tex->RefCount == 1)
            ImGui_ImplSDLGPU3_DestroyTexture(bd, tex);
    }

    if (device != nullptr)
    {
        ImGui_ImplSDLGPU3_ReleaseFrame(device, bd->MainWindowFrameData);

        if (bd->TexTransferBuffer != nullptr) { SDL_ReleaseGPUTransferBuffer(device, bd->TexTransferBuffer); bd->TexTransferBuffer = nullptr; }
        bd->TexTransferBufferSize = 0;

        if (bd->Pipeline != nullptr)       { SDL_ReleaseGPUGraphicsPipeline(device, bd->Pipeline); bd->Pipeline = nullptr; }
        if (bd->VertexShader != nullptr)   { SDL_ReleaseGPUShader(device, bd->VertexShader); bd->VertexShader = nullptr; }
        if (bd->FragmentShader != nullptr) { SDL_ReleaseGPUShader(device, bd->FragmentShader); bd->FragmentShader = nullptr; }
        if (bd->SamplerLinear != nullptr)  { SDL_ReleaseGPUSampler(device, bd->SamplerLinear); bd->SamplerLinear = nullptr; }
        if (bd->SamplerNearest != nullptr) { SDL_ReleaseGPUSampler(device, bd->SamplerNearest); bd->SamplerNearest = nullptr; }
    }
}

bool ImGui_ImplSDLGPU3_Init(ImGui_ImplSDLGPU3_InitInfo* info)
{
    ImGuiIO& io = ImGui::GetIO();
    IMGUI_CHECKVERSION();
    IM_ASSERT(io.BackendRendererUserData == nullptr && "Already initialized a renderer backend!");
    if (info == nullptr || info->Device == nullptr)
        return false;

    ImGui_ImplSDLGPU3_Data* bd = IM_NEW(ImGui_ImplSDLGPU3_Data)();
    io.BackendRendererUserData = (void*)bd;
    io.BackendRendererName = "imgui_impl_sdlgpu3";
    io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    if (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable)
    {
        io.BackendFlags |= ImGuiBackendFlags_RendererHasViewports;
        auto& platform = ImGui::GetPlatformIO();
        platform.Renderer_CreateWindow = ImGui_ImplSDLGPU3_CreateViewport;
        platform.Renderer_DestroyWindow = ImGui_ImplSDLGPU3_DestroyViewport;
        platform.Renderer_RenderWindow = ImGui_ImplSDLGPU3_RenderViewport;
    }

    bd->InitInfo = *info;
    ImGui_ImplSDLGPU3_CreateDeviceObjects();
    if (bd->Pipeline == nullptr)
    {
        ImGui_ImplSDLGPU3_Shutdown();
        return false;
    }
    return true;
}

void ImGui_ImplSDLGPU3_DetachDevice()
{
    ImGui_ImplSDLGPU3_Data* bd = ImGui_ImplSDLGPU3_GetBackendData();
    if (bd == nullptr)
        return;

    bd->InitInfo.Device = nullptr;
    bd->MainWindowFrameData.VertexBuffer = nullptr;
    bd->MainWindowFrameData.VertexTransferBuffer = nullptr;
    bd->MainWindowFrameData.IndexBuffer = nullptr;
    bd->MainWindowFrameData.IndexTransferBuffer = nullptr;
    bd->MainWindowFrameData.VertexBufferSize = 0;
    bd->MainWindowFrameData.IndexBufferSize = 0;
    bd->TexTransferBuffer = nullptr;
    bd->TexTransferBufferSize = 0;
    bd->Pipeline = nullptr;
    bd->VertexShader = nullptr;
    bd->FragmentShader = nullptr;
    bd->SamplerLinear = nullptr;
    bd->SamplerNearest = nullptr;

    for (ImTextureData* tex : ImGui::GetPlatformIO().Textures)
    {
        if (tex->RefCount == 1)
        {
            tex->SetTexID(ImTextureID_Invalid);
            tex->SetStatus(ImTextureStatus_Destroyed);
        }
    }
}

void ImGui_ImplSDLGPU3_Shutdown()
{
    ImGui_ImplSDLGPU3_Data* bd = ImGui_ImplSDLGPU3_GetBackendData();
    if (bd == nullptr)
        return;

    ImGuiIO& io = ImGui::GetIO();
    ImGui::DestroyPlatformWindows();
    ImGui_ImplSDLGPU3_DestroyDeviceObjects();

    io.BackendRendererName = nullptr;
    io.BackendRendererUserData = nullptr;
    io.BackendFlags &= ~(ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures |
                         ImGuiBackendFlags_RendererHasViewports);
    IM_DELETE(bd);
}

void ImGui_ImplSDLGPU3_NewFrame()
{
    ImGui_ImplSDLGPU3_Data* bd = ImGui_ImplSDLGPU3_GetBackendData();
    if (bd == nullptr)
        return;
    if (bd->Pipeline == nullptr)
        ImGui_ImplSDLGPU3_CreateDeviceObjects();
}

void ImGui_ImplSDLGPU3_PrepareDrawData(ImDrawData* draw_data, SDL_GPUCommandBuffer* command_buffer)
{
    ImGui_ImplSDLGPU3_Data* bd = ImGui_ImplSDLGPU3_GetBackendData();
    if (bd == nullptr || bd->InitInfo.Device == nullptr || draw_data == nullptr || command_buffer == nullptr)
        return;

    // 1. Catch up with ImGui 1.92 dynamic texture atlas + registered user textures
    //    STRICTLY BEFORE any render pass starts (ADR-001b §3.2).
    if (draw_data->Textures != nullptr)
    {
        for (ImTextureData* tex : *draw_data->Textures)
        {
            if (tex->Status != ImTextureStatus_OK)
                ImGui_ImplSDLGPU3_ProcessTextureWithCmdBuf(bd, command_buffer, tex);
        }
    }

    if (draw_data->TotalVtxCount <= 0 || draw_data->TotalIdxCount <= 0)
        return;

    const uint32_t vtxBytes = (uint32_t)(draw_data->TotalVtxCount * (int)sizeof(ImDrawVert));
    const uint32_t idxBytes = (uint32_t)(draw_data->TotalIdxCount * (int)sizeof(ImDrawIdx));
    ImGui_ImplSDLGPU3_FrameData& fd = ImGui_ImplSDLGPU3_GetFrame(bd, draw_data);

    if (!ImGui_ImplSDLGPU3_EnsureBuffer(
            bd->InitInfo.Device,
            SDL_GPU_BUFFERUSAGE_VERTEX,
            &fd.VertexBuffer,
            &fd.VertexTransferBuffer,
            &fd.VertexBufferSize,
            vtxBytes))
        return;

    if (!ImGui_ImplSDLGPU3_EnsureBuffer(
            bd->InitInfo.Device,
            SDL_GPU_BUFFERUSAGE_INDEX,
            &fd.IndexBuffer,
            &fd.IndexTransferBuffer,
            &fd.IndexBufferSize,
            idxBytes))
        return;

    ImDrawVert* vtxDst = (ImDrawVert*)SDL_MapGPUTransferBuffer(bd->InitInfo.Device, fd.VertexTransferBuffer, true);
    ImDrawIdx* idxDst = (ImDrawIdx*)SDL_MapGPUTransferBuffer(bd->InitInfo.Device, fd.IndexTransferBuffer, true);
    if (vtxDst != nullptr && idxDst != nullptr)
    {
        for (int n = 0; n < draw_data->CmdLists.Size; ++n)
        {
            const ImDrawList* cmdList = draw_data->CmdLists[n];
            memcpy(vtxDst, cmdList->VtxBuffer.Data, (size_t)cmdList->VtxBuffer.Size * sizeof(ImDrawVert));
            memcpy(idxDst, cmdList->IdxBuffer.Data, (size_t)cmdList->IdxBuffer.Size * sizeof(ImDrawIdx));
            vtxDst += cmdList->VtxBuffer.Size;
            idxDst += cmdList->IdxBuffer.Size;
        }
    }
    if (vtxDst != nullptr)
        SDL_UnmapGPUTransferBuffer(bd->InitInfo.Device, fd.VertexTransferBuffer);
    if (idxDst != nullptr)
        SDL_UnmapGPUTransferBuffer(bd->InitInfo.Device, fd.IndexTransferBuffer);

    if (vtxDst == nullptr || idxDst == nullptr)
        return;

    SDL_GPUCopyPass* copyPass = SDL_BeginGPUCopyPass(command_buffer);
    if (copyPass != nullptr)
    {
        SDL_GPUTransferBufferLocation vtxSrc = {};
        vtxSrc.transfer_buffer = fd.VertexTransferBuffer;
        vtxSrc.offset = 0;
        SDL_GPUBufferRegion vtxReg = {};
        vtxReg.buffer = fd.VertexBuffer;
        vtxReg.offset = 0;
        vtxReg.size = vtxBytes;
        SDL_UploadToGPUBuffer(copyPass, &vtxSrc, &vtxReg, true);

        SDL_GPUTransferBufferLocation idxSrc = {};
        idxSrc.transfer_buffer = fd.IndexTransferBuffer;
        idxSrc.offset = 0;
        SDL_GPUBufferRegion idxReg = {};
        idxReg.buffer = fd.IndexBuffer;
        idxReg.offset = 0;
        idxReg.size = idxBytes;
        SDL_UploadToGPUBuffer(copyPass, &idxSrc, &idxReg, true);

        SDL_EndGPUCopyPass(copyPass);
    }
}

static void ImGui_ImplSDLGPU3_SetupRenderState(
    ImDrawData* draw_data,
    SDL_GPUGraphicsPipeline* pipeline,
    SDL_GPUCommandBuffer* command_buffer,
    SDL_GPURenderPass* render_pass,
    ImGui_ImplSDLGPU3_FrameData* fd,
    int fb_width,
    int fb_height)
{
    SDL_BindGPUGraphicsPipeline(render_pass, pipeline);

    SDL_GPUViewport viewport = {};
    viewport.x = 0.0f;
    viewport.y = 0.0f;
    viewport.w = (float)fb_width;
    viewport.h = (float)fb_height;
    viewport.min_depth = 0.0f;
    viewport.max_depth = 1.0f;
    SDL_SetGPUViewport(render_pass, &viewport);

    float vertexUniform[4];
    vertexUniform[0] = 2.0f / draw_data->DisplaySize.x;
    vertexUniform[1] = -2.0f / draw_data->DisplaySize.y;
    vertexUniform[2] = -1.0f - draw_data->DisplayPos.x * vertexUniform[0];
    vertexUniform[3] = 1.0f - draw_data->DisplayPos.y * vertexUniform[1];
    SDL_PushGPUVertexUniformData(command_buffer, 0, vertexUniform, sizeof(vertexUniform));

    SDL_GPUBufferBinding vbBind = {};
    vbBind.buffer = fd->VertexBuffer;
    vbBind.offset = 0;
    SDL_BindGPUVertexBuffers(render_pass, 0, &vbBind, 1);

    SDL_GPUBufferBinding ibBind = {};
    ibBind.buffer = fd->IndexBuffer;
    ibBind.offset = 0;
    SDL_BindGPUIndexBuffer(
        render_pass,
        &ibBind,
        sizeof(ImDrawIdx) == 2 ? SDL_GPU_INDEXELEMENTSIZE_16BIT : SDL_GPU_INDEXELEMENTSIZE_32BIT);
}

void ImGui_ImplSDLGPU3_RenderDrawData(
    ImDrawData* draw_data,
    SDL_GPUCommandBuffer* command_buffer,
    SDL_GPURenderPass* render_pass,
    SDL_GPUGraphicsPipeline* pipeline,
    uint32_t target_width,
    uint32_t target_height)
{
    ImGui_ImplSDLGPU3_Data* bd = ImGui_ImplSDLGPU3_GetBackendData();
    if (bd == nullptr || draw_data == nullptr || command_buffer == nullptr || render_pass == nullptr)
        return;

    int fb_width = (int)(draw_data->DisplaySize.x * draw_data->FramebufferScale.x);
    int fb_height = (int)(draw_data->DisplaySize.y * draw_data->FramebufferScale.y);
    if (fb_width <= 0 || fb_height <= 0 || draw_data->TotalVtxCount <= 0)
        return;

    const int clamp_w = (target_width > 0u) ? (int)target_width : fb_width;
    const int clamp_h = (target_height > 0u) ? (int)target_height : fb_height;
    if (clamp_w <= 0 || clamp_h <= 0)
        return;

    SDL_GPUGraphicsPipeline* activePipeline = (pipeline != nullptr) ? pipeline : bd->Pipeline;
    ImGui_ImplSDLGPU3_FrameData& fd = ImGui_ImplSDLGPU3_GetFrame(bd, draw_data);
    if (activePipeline == nullptr || fd.VertexBuffer == nullptr || fd.IndexBuffer == nullptr)
        return;

    ImGui_ImplSDLGPU3_RenderState renderState;
    renderState.Device = bd->InitInfo.Device;
    renderState.SamplerLinear = bd->SamplerLinear;
    renderState.SamplerNearest = bd->SamplerNearest;
    renderState.SamplerCurrent = bd->SamplerLinear;

    ImGuiPlatformIO& platform_io = ImGui::GetPlatformIO();
    platform_io.Renderer_RenderState = &renderState;

    ImGui_ImplSDLGPU3_SetupRenderState(
        draw_data, activePipeline, command_buffer, render_pass, &fd, fb_width, fb_height);

    ImVec2 clip_off = draw_data->DisplayPos;
    ImVec2 clip_scale = draw_data->FramebufferScale;

    int global_vtx_offset = 0;
    int global_idx_offset = 0;
    SDL_GPUTexture* lastTex = nullptr;
    SDL_GPUSampler* lastSampler = nullptr;

    for (int n = 0; n < draw_data->CmdLists.Size; ++n)
    {
        const ImDrawList* draw_list = draw_data->CmdLists[n];
        for (int cmd_i = 0; cmd_i < draw_list->CmdBuffer.Size; ++cmd_i)
        {
            const ImDrawCmd* pcmd = &draw_list->CmdBuffer[cmd_i];
            if (pcmd->UserCallback != nullptr)
            {
                if (pcmd->UserCallback == ImDrawCallback_ResetRenderState)
                {
                    ImGui_ImplSDLGPU3_SetupRenderState(
                        draw_data, activePipeline, command_buffer, render_pass, &fd, fb_width, fb_height);
                    lastTex = nullptr;
                    lastSampler = nullptr;
                }
                else
                {
                    pcmd->UserCallback(draw_list, pcmd);
                }
            }
            else
            {
                ImVec2 clip_min(
                    (pcmd->ClipRect.x - clip_off.x) * clip_scale.x,
                    (pcmd->ClipRect.y - clip_off.y) * clip_scale.y);
                ImVec2 clip_max(
                    (pcmd->ClipRect.z - clip_off.x) * clip_scale.x,
                    (pcmd->ClipRect.w - clip_off.y) * clip_scale.y);

                if (clip_min.x < 0.0f) clip_min.x = 0.0f;
                if (clip_min.y < 0.0f) clip_min.y = 0.0f;
                if (clip_max.x > (float)clamp_w) clip_max.x = (float)clamp_w;
                if (clip_max.y > (float)clamp_h) clip_max.y = (float)clamp_h;
                if (clip_max.x <= clip_min.x || clip_max.y <= clip_min.y)
                    continue;

                SDL_Rect scissor = {};
                scissor.x = (int)clip_min.x;
                scissor.y = (int)clip_min.y;
                scissor.w = (int)(clip_max.x - clip_min.x);
                scissor.h = (int)(clip_max.y - clip_min.y);
                if (scissor.x < 0)
                {
                    scissor.w += scissor.x;
                    scissor.x = 0;
                }
                if (scissor.y < 0)
                {
                    scissor.h += scissor.y;
                    scissor.y = 0;
                }
                if (scissor.x >= clamp_w || scissor.y >= clamp_h || scissor.w <= 0 || scissor.h <= 0)
                    continue;
                if (scissor.x + scissor.w > clamp_w)
                    scissor.w = clamp_w - scissor.x;
                if (scissor.y + scissor.h > clamp_h)
                    scissor.h = clamp_h - scissor.y;
                if (scissor.w <= 0 || scissor.h <= 0)
                    continue;
                SDL_SetGPUScissor(render_pass, &scissor);

                SDL_GPUTexture* gpuTex = (SDL_GPUTexture*)(intptr_t)pcmd->GetTexID();
                if (gpuTex == nullptr)
                    continue;
                SDL_GPUSampler* sampler = renderState.SamplerCurrent != nullptr
                    ? renderState.SamplerCurrent
                    : bd->SamplerLinear;
                if (gpuTex != lastTex || sampler != lastSampler)
                {
                    SDL_GPUTextureSamplerBinding bind = {};
                    bind.texture = gpuTex;
                    bind.sampler = sampler;
                    SDL_BindGPUFragmentSamplers(render_pass, 0, &bind, 1);
                    lastTex = gpuTex;
                    lastSampler = sampler;
                }

                SDL_DrawGPUIndexedPrimitives(
                    render_pass,
                    pcmd->ElemCount,
                    1,
                    pcmd->IdxOffset + (uint32_t)global_idx_offset,
                    (int32_t)(pcmd->VtxOffset + (uint32_t)global_vtx_offset),
                    0);
            }
        }
        global_idx_offset += draw_list->IdxBuffer.Size;
        global_vtx_offset += draw_list->VtxBuffer.Size;
    }

    platform_io.Renderer_RenderState = nullptr;
}

#endif // #ifndef IMGUI_DISABLE
