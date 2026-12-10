#include "native_stereo_session.hpp"

#include "katana_dlss_stereo.hpp"
#include "katana_menu_state.hpp"
#include "log.hpp"
#include "xr_blit.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <numbers>
#include <utility>

namespace dwvr {
namespace {

void UpdateLeveledAnchor(std::optional<XrPosef>& anchor, std::uint64_t& anchorOrigin,
                         const XrPosef& head, std::uint64_t trackingOrigin) noexcept {
    anchor = LevelXrAnchorPose(head);
    anchorOrigin = trackingOrigin;
    const float qx = head.orientation.x;
    const float qy = head.orientation.y;
    const float qz = head.orientation.z;
    const float qw = head.orientation.w;
    const float normSq = qx * qx + qy * qy + qz * qz + qw * qw;
    if (std::isfinite(normSq) && normSq > 1.0e-6f) {
        const float inv = 1.0f / std::sqrt(normSq);
        const float nx = qx * inv;
        const float ny = qy * inv;
        const float nz = qz * inv;
        const float nw = qw * inv;
        const float fwdY = -2.0f * (ny * nz - nw * nx);
        const float rightY = 2.0f * (nx * ny + nw * nz);
        const float radToDeg = 180.0f / std::numbers::pi_v<float>;
        const float pitchDeg = std::asin(std::clamp(fwdY, -1.0f, 1.0f)) * radToDeg;
        const float rollDeg = std::asin(std::clamp(rightY, -1.0f, 1.0f)) * radToDeg;
        char message[192]{};
        std::snprintf(message, sizeof(message),
                      "OpenXR leveled anchor pose (removed pitch=%+.1f deg, roll=%+.1f deg) for strictly upright world and front UI.",
                      static_cast<double>(pitchDeg), static_cast<double>(rollDeg));
        Log(message);
    }
}

}  // namespace

NativeStereoCoordinator::NativeStereoCoordinator(HMODULE game, bool stereoReady) noexcept
    : game_(game), stereoReady_(stereoReady) {}

void NativeStereoCoordinator::SelectScene(const void* scene, XrSession& xr, std::optional<XrPosef>&) {
    if (scene != nativeScene_) {
        MaybeLogHealth(Clock::now(), true);
        nativeScene_ = scene;
        CancelCapture();
        nativeFrameDeadline_ = {};
        xr.DiscardStereoHistory();
    }
}

bool NativeStereoCoordinator::TrySupplyViews(const void* scene, bool configured, XrSession& xr,
                                             std::optional<XrPosef>& anchor, std::uint64_t& anchorOrigin) {
    if (!stereoReady_ || !stereoActive_ || !configured || !scene || scene != nativeScene_ ||
        !anchor || IsKatanaFullScreenMenu(game_)) {
        return false;
    }
    if (HasPendingKatanaNativeViews()) {
        return true;
    }
    auto next = xr.SampleNextStereoViews();
    if (!next) {
        return false;
    }
    if (anchorOrigin != next->trackingOrigin) {
        UpdateLeveledAnchor(anchor, anchorOrigin, next->head, next->trackingOrigin);
    }
    return IssueRequestLocked(*next, anchor);
}

std::optional<KatanaNativeViewPair> NativeStereoCoordinator::ClaimViews(const KatanaScenePackage& frame,
                                                                        XrSession& xr,
                                                                        std::optional<XrPosef>& anchor,
                                                                        std::uint64_t& anchorOrigin) {
    if (!stereoActive_ || !frame.scene || frame.scene != nativeScene_ ||
        !frame.package || frame.sceneEpoch == 0) {
        return std::nullopt;
    }
    auto claimed = TakeKatanaNativeViewsForPackage(frame.package);
    if (!claimed || claimed->scene != frame.scene || claimed->sceneEpoch != frame.sceneEpoch) {
        return std::nullopt;
    }
    const auto issued = FindIssuedRequestLocked(claimed->frameSerial);
    if (!issued) {
        return std::nullopt;
    }
    claimedPairs_[nextClaimedPair_] = ClaimedNativePair{*issued, *claimed};
    nextClaimedPair_ = (nextClaimedPair_ + 1) % claimedPairs_.size();
    if (!loggedNativeClaim_) {
        loggedNativeClaim_ = true;
        Log("Katana render graph claimed a same-frame native eye pair.");
    }
    // Immediately queue the next pipelined stereo request so CPU frame K+1
    // never runs as a wasted mono frame while frame K is decoding/presenting.
    if (!HasPendingKatanaNativeViews()) {
        if (auto next = xr.SampleNextStereoViews()) {
            if (anchorOrigin != next->trackingOrigin) {
                anchor = next->head;
                anchorOrigin = next->trackingOrigin;
            }
            IssueRequestLocked(*next, anchor);
        }
    }
    return claimed;
}

bool NativeStereoCoordinator::PublishEyes(const KatanaNativeViewPair& pair,
                                          const std::array<KatanaEyeOutput, 2>& outputs,
                                          const std::array<KatanaEyeOutput, 2>& hud,
                                          ID3D12CommandQueue* queue) {
    auto* claimed = FindClaimedPairLocked(pair);
    if (!claimed || !queue || outputs[0].queue != queue || outputs[1].queue != queue ||
        pair.sceneEpoch == 0 || !outputs[0].texture || !outputs[1].texture ||
        outputs[0].texture == outputs[1].texture) {
        return false;
    }
    ReadyNativeOutput ready{};
    ready.frame = claimed->frame;
    ready.pair = claimed->pair;
    for (std::size_t eye = 0; eye < outputs.size(); ++eye) {
        const auto& output = outputs[eye];
        ready.eyes[eye] = {output.texture, output.state, output.subresource};
    }
    if (hud[0].texture && hud[1].texture && hud[0].queue == queue && hud[1].queue == queue &&
        hud[0].texture != hud[1].texture) {
        ready.hud[0] = {hud[0].texture, hud[0].state, hud[0].subresource};
        ready.hud[1] = {hud[1].texture, hud[1].state, hud[1].subresource};
    }
    for (auto& slot : claimedPairs_) {
        if (slot && slot->pair == pair) {
            slot.reset();
            break;
        }
    }
    PushReadyOutputLocked(std::move(ready));
    if (!loggedNativeOutput_) {
        loggedNativeOutput_ = true;
        Log("Katana submitted both eye color copies on the OpenXR queue.");
    }
    return true;
}

std::optional<KatanaEyeTargets> NativeStereoCoordinator::EyeTargets(const KatanaNativeViewPair& pair,
                                                                    ID3D12CommandQueue* queue,
                                                                    std::uint32_t width,
                                                                    std::uint32_t height,
                                                                    DXGI_FORMAT format) const {
    constexpr auto maxExtent = static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max());
    const auto* claimed = FindClaimedPairLocked(pair);
    if (!claimed || !queue || pair.sceneEpoch == 0 || width > maxExtent || height > maxExtent) {
        return std::nullopt;
    }
    return KatanaEyeTargets{queue, claimed->frame.renderExtents,
                            {static_cast<std::int32_t>(width), static_cast<std::int32_t>(height)}, format};
}

bool NativeStereoCoordinator::IssueRequestLocked(const StereoFrame& frame,
                                                 const std::optional<XrPosef>& anchor) noexcept {
    if (!anchor || !nativeScene_ || !RequestKatanaNativeViews(frame, *anchor, nativeScene_)) {
        return false;
    }
    issuedRequests_[nextIssuedRequest_] = frame;
    nextIssuedRequest_ = (nextIssuedRequest_ + 1) % issuedRequests_.size();
    return true;
}

std::optional<StereoFrame> NativeStereoCoordinator::FindIssuedRequestLocked(std::uint64_t serial) const noexcept {
    for (const auto& entry : issuedRequests_) {
        if (entry && entry->serial == serial) {
            return entry;
        }
    }
    return std::nullopt;
}

NativeStereoCoordinator::ClaimedNativePair* NativeStereoCoordinator::FindClaimedPairLocked(
    const KatanaNativeViewPair& pair) noexcept {
    for (auto& entry : claimedPairs_) {
        if (entry && entry->pair == pair) {
            return &(*entry);
        }
    }
    return nullptr;
}

const NativeStereoCoordinator::ClaimedNativePair* NativeStereoCoordinator::FindClaimedPairLocked(
    const KatanaNativeViewPair& pair) const noexcept {
    for (const auto& entry : claimedPairs_) {
        if (entry && entry->pair == pair) {
            return &(*entry);
        }
    }
    return nullptr;
}

bool NativeStereoCoordinator::HasAnyClaimedPairLocked() const noexcept {
    for (const auto& entry : claimedPairs_) {
        if (entry) {
            return true;
        }
    }
    return false;
}

void NativeStereoCoordinator::PushReadyOutputLocked(ReadyNativeOutput&& ready) noexcept {
    if (!readyOutputs_[0]) {
        readyOutputs_[0] = std::move(ready);
        return;
    }
    if (!readyOutputs_[1]) {
        readyOutputs_[1] = std::move(ready);
        return;
    }
    const std::size_t replaceIndex =
        readyOutputs_[0]->frame.serial <= readyOutputs_[1]->frame.serial ? 0 : 1;
    readyOutputs_[replaceIndex] = std::move(ready);
}

std::optional<NativeStereoCoordinator::ReadyNativeOutput> NativeStereoCoordinator::PopNewestReadyOutputLocked() noexcept {
    if (!readyOutputs_[0] && !readyOutputs_[1]) {
        return std::nullopt;
    }
    std::optional<ReadyNativeOutput> newest;
    if (readyOutputs_[0] && readyOutputs_[1]) {
        newest = std::move(readyOutputs_[0]->frame.serial >= readyOutputs_[1]->frame.serial
                               ? *readyOutputs_[0]
                               : *readyOutputs_[1]);
    } else if (readyOutputs_[0]) {
        newest = std::move(*readyOutputs_[0]);
    } else {
        newest = std::move(*readyOutputs_[1]);
    }
    readyOutputs_[0].reset();
    readyOutputs_[1].reset();
    return newest;
}

void NativeStereoCoordinator::MaybeLogHealth(Clock::time_point now, bool force) noexcept {
    const auto total = nativeSubmitted_ + nativeMissedHandoff_ + nativeMissedColor_;
    if (total == lastHealthTotal_) {
        return;
    }
    if (!force && nextNativeHealthLog_ != Clock::time_point{} && now < nextNativeHealthLog_) {
        return;
    }
    lastHealthTotal_ = total;
    nextNativeHealthLog_ = now + std::chrono::seconds(10);
    const auto viewStats = GetKatanaNativeViewStats();
    const auto dlssStats = GetKatanaDlssStats();
    char message[288]{};
    sprintf_s(message,
              "Katana stereo health (total): submitted=%llu missedHandoff=%llu missedColor=%llu "
              "jobsReady=%llu unculled=%llu jobsMissed=%llu monoSkipped=%llu pkgMissing=%llu "
              "dlss=%llu/%llu dlssgOff=%u.",
              nativeSubmitted_, nativeMissedHandoff_, nativeMissedColor_, viewStats.pairsReady,
              viewStats.pairsUnculled, viewStats.pairsMissedHandoff, viewStats.monoSkippedRight,
              viewStats.packagesMissing, dlssStats.leftEvaluations, dlssStats.rightEvaluations,
              static_cast<unsigned>(dlssStats.frameGenForcedOff));
    Log(message);
}

void NativeStereoCoordinator::Present(ID3D12Resource* backbuffer, ID3D12CommandQueue* queue, XrSession& xr,
                                      std::optional<XrPosef>& anchor, std::uint64_t& anchorOrigin) {
    const auto now = Clock::now();
    if (!stereoReady_ || !nativeScene_ || IsKatanaFullScreenMenu(game_)) {
        if (nativeFrame_) {
            CancelCapture();
            const auto frame = *nativeFrame_;
            nativeFrame_.reset();
            if (!anchor || anchorOrigin != frame.trackingOrigin) {
                UpdateLeveledAnchor(anchor, anchorOrigin, frame.head, frame.trackingOrigin);
            }
            xr.EndMenuFrame(frame, backbuffer, anchor ? &*anchor : nullptr);
        } else if (const auto frame = xr.BeginStereoFrame()) {
            if (!anchor || anchorOrigin != frame->trackingOrigin) {
                UpdateLeveledAnchor(anchor, anchorOrigin, frame->head, frame->trackingOrigin);
            }
            xr.EndMenuFrame(*frame, backbuffer, anchor ? &*anchor : nullptr);
        }
        return;
    }
    if (nativeFrame_) {
        auto ready = PopNewestReadyOutputLocked();
        // The next Present can precede the render worker's consumption
        // of a newly built package. Keep its sample open through that
        // handoff, up to a bounded deadline if the game stops producing.
        if (!ready && now < nativeFrameDeadline_) {
            return;
        }
        std::array<EyeRenderSource, 2> sources{};
        if (ready) {
            ++nativeSubmitted_;
            for (std::uint32_t eye = 0; eye < sources.size(); ++eye) {
                const auto& output = ready->eyes[eye];
                sources[eye] = {output.texture.Get(), output.state, output.subresource, queue,
                                ready->pair.sceneEpoch, ready->frame.serial, eye};
            }
            const bool hasHud = ready->hud[0].texture && ready->hud[1].texture;
            const HudOverlaySource hudOverlay{
                hasHud ? ready->hud[0].texture.Get() : nullptr,
                hasHud ? ready->hud[1].texture.Get() : nullptr,
                ready->hud[0].state,
                ready->hud[1].state,
                hasHud ? queue : nullptr,
            };
            const XrPosef* hudAnchor = ready->pair.hasPose ? &ready->pair.anchor : (anchor ? &*anchor : nullptr);
            xr.EndStereoFrame(*nativeFrame_, ready->frame, sources, nativeScene_ != nullptr,
                              hasHud ? &hudOverlay : nullptr, hudAnchor);
        } else {
            const bool hadClaimed = HasAnyClaimedPairLocked();
            if (hadClaimed) {
                ++nativeMissedColor_;
            } else {
                ++nativeMissedHandoff_;
            }
            if (nativeScene_ && !loggedNativeDeadline_) {
                loggedNativeDeadline_ = true;
                Log(hadClaimed ? "Katana eye color submission missed its frame deadline."
                               : "Katana eye view handoff missed its frame deadline.");
            }
            xr.EndStereoFrame(*nativeFrame_, *nativeFrame_, {}, nativeScene_ != nullptr);
        }
        nativeFrame_.reset();
        MaybeLogHealth(now, false);
    }
    auto frame = xr.BeginStereoFrame();
    if (!frame) {
        return;
    }
    if (!anchor || anchorOrigin != frame->trackingOrigin) {
        UpdateLeveledAnchor(anchor, anchorOrigin, frame->head, frame->trackingOrigin);
    }
    if (!xr.PrepareStereoSubmission()) {
        xr.EndStereoFrame(*frame, {});
        return;
    }
    stereoActive_ = true;
    if (!IssueRequestLocked(*frame, anchor)) {
        xr.EndStereoFrame(*frame, {});
        return;
    }
    nativeFrame_ = frame;
    // Allow up to 120ms for heavy stereo scenes and scene transitions to
    // complete their view job + GPU color copy handoff before dropping.
    nativeFrameDeadline_ = Clock::now() + std::chrono::milliseconds(120);
}

void NativeStereoCoordinator::CancelCapture() noexcept {
    stereoActive_ = false;
    FinishKatanaNativeFrame(true);
    ResetKatanaEyeCapture(0);
    issuedRequests_ = {};
    claimedPairs_ = {};
    readyOutputs_ = {};
}

void NativeStereoCoordinator::ResetPendingFrame() noexcept {
    nativeFrame_.reset();
}

}  // namespace dwvr
