#pragma once

#include "policy.h"
#include "shader.h"

namespace flux::roi {

// Submit before the existing marker readback. If the tiny signature is not
// yet readable afterwards, the encoder must invalidate its last selection.
class Motion {
public:
    void sample(ID3D11Device* device, ID3D11Texture2D* bgra) noexcept;
    View read(unsigned layout) const;

private:
    Shader shader_;
    ComPtr<ID3D11Texture2D> current_, samples_, staging_;
    ComPtr<ID3D11ShaderResourceView> source_;
    ComPtr<ID3D11UnorderedAccessView> target_;
    bool failed_ = false;
    mutable bool mapError_ = false;
};

} // namespace flux::roi
