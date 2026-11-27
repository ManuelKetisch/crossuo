// SPDX-License-Identifier: AGPL-3.0-or-later

#include "IUpscaler.h"

namespace {

class UpscalerDLSS final : public IUpscaler
{
public:
    UpscalerBackendKind GetKind() const override { return UpscalerBackendKind::DLSS; }
    const char *GetName() const override { return "NVIDIA DLSS"; }
    bool IsAvailable() const override { return false; }
    const char *GetAvailabilityReason() const override
    {
        return "NVIDIA DLSS unavailable on macOS/Metal; falling back to pure-SDL_GPU FSR 1.0";
    }

    bool Init(SDL_GPUDevice *) override { return false; }

    bool Execute(SDL_GPUDevice *, SDL_GPUCommandBuffer *, const UpscalerDispatchDesc &) override
    {
        return false;
    }

    void ReleaseResources(SDL_GPUDevice *) override {}
    void Shutdown(SDL_GPUDevice *) override {}
};

std::unique_ptr<IUpscaler> CreateUpscalerDLSS()
{
    return std::unique_ptr<IUpscaler>(new UpscalerDLSS());
}

struct UpscalerDLSSAutoRegistrar
{
    UpscalerDLSSAutoRegistrar() { RegisterUpscalerFactory(UpscalerBackendKind::DLSS, &CreateUpscalerDLSS); }
};

static UpscalerDLSSAutoRegistrar s_DlssAutoRegistrar;

} // namespace

void UpscalerDLSS_RegisterFactory()
{
    RegisterUpscalerFactory(UpscalerBackendKind::DLSS, &CreateUpscalerDLSS);
}
