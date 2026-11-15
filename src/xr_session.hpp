#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>

#include <d3d12.h>
#include <openxr/openxr.h>

namespace dwvr {

struct EyeFrame {
    std::uint32_t eye;
    std::uint64_t trackingOrigin;
    XrPosef head;
    std::array<XrView, 2> views;
};

// Serialize calls on the render path. A new source size or format can use the
// existing session as long as the D3D12 graphics binding stays the same.
class XrSession {
public:
    XrSession();
    ~XrSession();
    XrSession(const XrSession&) = delete;
    XrSession& operator=(const XrSession&) = delete;

    bool Configure(ID3D12Device* device, ID3D12CommandQueue* queue, DXGI_FORMAT format,
                   std::uint32_t width, std::uint32_t height);
    bool NeedsReconfigure() const noexcept;
    std::optional<EyeFrame> BeginFrame();
    bool PrepareStereoSubmission();

    // The source must contain the requested eye and be in PRESENT state on
    // the bound queue. The present serial identifies the originating game frame.
    void EndFrame(ID3D12Resource* renderedEye, std::uint64_t present = 0);
    void InvalidateSource();
    void Reset();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace dwvr
