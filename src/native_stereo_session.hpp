#pragma once

#include "katana_eye_capture.hpp"
#include "katana_native_views.hpp"
#include "mod.hpp"
#include "xr_session.hpp"

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>

namespace dwvr {

class NativeStereoCoordinator {
public:
    using Clock = std::chrono::steady_clock;

    NativeStereoCoordinator(HMODULE game, bool stereoReady) noexcept;

    void SelectScene(const void* scene, XrSession& xr, std::optional<XrPosef>& anchor);
    bool TrySupplyViews(const void* scene, bool configured, XrSession& xr,
                        std::optional<XrPosef>& anchor, std::uint64_t& anchorOrigin);
    std::optional<KatanaNativeViewPair> ClaimViews(const KatanaScenePackage& frame, XrSession& xr,
                                                   std::optional<XrPosef>& anchor,
                                                   std::uint64_t& anchorOrigin);
    bool PublishEyes(const KatanaNativeViewPair& pair, const std::array<KatanaEyeOutput, 2>& outputs,
                     const std::array<KatanaEyeOutput, 2>& hud, ID3D12CommandQueue* queue);
    std::optional<KatanaEyeTargets> EyeTargets(const KatanaNativeViewPair& pair,
                                               ID3D12CommandQueue* queue,
                                               std::uint32_t width, std::uint32_t height,
                                               DXGI_FORMAT format) const;
    void Present(ID3D12Resource* backbuffer, ID3D12CommandQueue* queue, XrSession& xr,
                 std::optional<XrPosef>& anchor, std::uint64_t& anchorOrigin);
    void CancelCapture() noexcept;
    void ResetPendingFrame() noexcept;

private:
    struct NativeEye {
        Microsoft::WRL::ComPtr<ID3D12Resource> texture;
        D3D12_RESOURCE_STATES state{};
        std::uint32_t subresource{};
    };

    struct ClaimedNativePair {
        StereoFrame frame;
        KatanaNativeViewPair pair;
    };

    struct ReadyNativeOutput {
        StereoFrame frame;
        KatanaNativeViewPair pair;
        std::array<NativeEye, 2> eyes;
        std::array<NativeEye, 2> hud;
    };

    bool IssueRequestLocked(const StereoFrame& frame, const std::optional<XrPosef>& anchor) noexcept;
    std::optional<StereoFrame> FindIssuedRequestLocked(std::uint64_t serial) const noexcept;
    ClaimedNativePair* FindClaimedPairLocked(const KatanaNativeViewPair& pair) noexcept;
    const ClaimedNativePair* FindClaimedPairLocked(const KatanaNativeViewPair& pair) const noexcept;
    bool HasAnyClaimedPairLocked() const noexcept;
    void PushReadyOutputLocked(ReadyNativeOutput&& ready) noexcept;
    std::optional<ReadyNativeOutput> PopNewestReadyOutputLocked() noexcept;
    void MaybeLogHealth(Clock::time_point now, bool force) noexcept;

    HMODULE game_{};
    bool stereoReady_{};
    bool stereoActive_{};
    const void* nativeScene_ = nullptr;
    std::optional<StereoFrame> nativeFrame_;
    Clock::time_point nativeFrameDeadline_{};
    std::array<std::optional<StereoFrame>, 8> issuedRequests_{};
    std::size_t nextIssuedRequest_{};
    std::array<std::optional<ClaimedNativePair>, 8> claimedPairs_{};
    std::size_t nextClaimedPair_{};
    std::array<std::optional<ReadyNativeOutput>, 2> readyOutputs_{};
    bool loggedNativeClaim_{};
    bool loggedNativeOutput_{};
    bool loggedNativeDeadline_{};
    std::uint64_t nativeSubmitted_{};
    std::uint64_t nativeMissedHandoff_{};
    std::uint64_t nativeMissedColor_{};
    std::uint64_t lastHealthTotal_{};
    Clock::time_point nextNativeHealthLog_{};
};

}  // namespace dwvr
