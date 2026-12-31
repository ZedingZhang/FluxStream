#pragma once

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cstring>
#include <stdexcept>

namespace flux::roi {

using Microsoft::WRL::ComPtr;

inline void check(HRESULT result)
{
    if (FAILED(result))
        throw std::runtime_error("ROI D3D11 initialization failed");
}

inline ComPtr<ID3D11Texture2D> texture(ID3D11Device* device, unsigned w, unsigned h,
                                      DXGI_FORMAT format, unsigned bind)
{
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = w;
    desc.Height = h;
    desc.Format = format;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.BindFlags = bind;
    if (!bind) {
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    }
    ComPtr<ID3D11Texture2D> result;
    check(device->CreateTexture2D(&desc, nullptr, &result));
    return result;
}

// Motion sampling and the model thumbnail share the immediate context with
// NVENC. Keep the bind/dispatch/unbind sequence atomic, never a GPU wait.
class Shader {
public:
    void init(ID3D11Device* device, const char* source)
    {
        ComPtr<ID3DBlob> code;
        check(D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr, "main", "cs_5_0",
                         D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr));
        check(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader_));
        device->GetImmediateContext(&context);
        check(context.As(&guard_));
        guard_->SetMultithreadProtected(TRUE);
    }

    void run(ID3D11ShaderResourceView* source, ID3D11UnorderedAccessView* target,
             unsigned x, unsigned y) const
    {
        guard_->Enter();
        context->CSSetShader(shader_.Get(), nullptr, 0);
        context->CSSetShaderResources(0, 1, &source);
        context->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
        context->Dispatch(x, y, 1);
        target = nullptr;
        source = nullptr;
        context->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
        context->CSSetShaderResources(0, 1, &source);
        context->CSSetShader(nullptr, nullptr, 0);
        guard_->Leave();
    }

    ComPtr<ID3D11DeviceContext> context;

private:
    ComPtr<ID3D11Multithread> guard_;
    ComPtr<ID3D11ComputeShader> shader_;
};

} // namespace flux::roi
