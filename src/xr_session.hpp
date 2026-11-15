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

// Serialize calls on the render path. Configure can be called each frame with
// the same tuple, allowing a lost runtime or headset to be recovered.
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

    // Call once after BeginFrame even when no eye was requested. The source
    // must contain the requested eye and be in PRESENT state on the bound queue.
    void EndFrame(ID3D12Resource* renderedEye);
    void Reset();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace dwvr
