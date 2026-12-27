#include "native_stereo_session.hpp"

#include "katana_asymmetric_probe.hpp"
#include "katana_dlss_stereo.hpp"
#include "katana_menu_state.hpp"
#include "log.hpp"
#include "stereo_perf.hpp"
#include "xr_blit.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <numbers>
#include <utility>

namespace dwvr {
namespace {

constexpr auto kStereoHandoffDeadline = std::chrono::milliseconds(90);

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
    const auto presentation = InspectKatanaPresentationState(game_);
    if (!stereoReady_ || !stereoActive_ || !configured || !scene || scene != nativeScene_ ||
        !anchor || presentation.UseMenuQuad()) {
        return false;
    }
    if (HasPendingKatanaNativeViews()) {
        return true;
    }
    auto next = xr.SampleNextStereoViews();
    if (!next) {
        return false;
    }
    SyncUnifiedAnchor(anchor, anchorOrigin, next->head, next->trackingOrigin, presentation);
    return IssueRequestLocked(*next, anchor);
}

std::optional<KatanaNativeViewPair> NativeStereoCoordinator::ClaimViews(
    const KatanaScenePackage& frame, XrSession& xr, std::optional<XrPosef>& anchor,
    std::uint64_t& anchorOrigin, KatanaEyeTargets targets) {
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
    {
        std::lock_guard lock(deliveryMutex_);
        targets.renderExtents = issued->renderExtents;
        claimedPairs_[nextClaimedPair_] = ClaimedNativePair{*issued, *claimed, std::move(targets)};
        nextClaimedPair_ = (nextClaimedPair_ + 1) % claimedPairs_.size();
    }
    if (!loggedNativeClaim_) {
        loggedNativeClaim_ = true;
        Log("Katana render graph claimed a same-frame native eye pair.");
    }
    // Immediately queue the next pipelined stereo request so CPU frame K+1
    // never runs as a wasted mono frame while frame K is decoding/presenting.
    const auto presentation = InspectKatanaPresentationState(game_);
    if (!HasPendingKatanaNativeViews() && !presentation.UseMenuQuad()) {
        if (auto next = xr.SampleNextStereoViews()) {
            SyncUnifiedAnchor(anchor, anchorOrigin, next->head, next->trackingOrigin, presentation);
            IssueRequestLocked(*next, anchor);
        }
    }
    return claimed;
}

bool NativeStereoCoordinator::PublishEyes(const KatanaNativeViewPair& pair,
                                          const std::array<KatanaEyeOutput, 2>& outputs,
                                          const std::array<KatanaEyeOutput, 2>& hud,
                                          const std::array<KatanaEyeDepthOutput, 2>& depth) {
    std::unique_lock lock(deliveryMutex_);
    const auto* claimed = FindClaimedPairLocked(pair);
    auto* queue = claimed ? claimed->targets.queue.Get() : nullptr;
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
    if (depth[0].texture && depth[1].texture && depth[0].queue == queue && depth[1].queue == queue &&
        depth[0].texture != depth[1].texture &&
        std::isfinite(depth[0].nearZ) && std::isfinite(depth[0].farZ) && depth[0].nearZ > 0.0f &&
        depth[0].farZ > depth[0].nearZ &&
        std::isfinite(depth[1].nearZ) && std::isfinite(depth[1].farZ) && depth[1].nearZ > 0.0f &&
        depth[1].farZ > depth[1].nearZ) {
        for (std::size_t eye = 0; eye < depth.size(); ++eye) {
            ready.depth[eye] = {depth[eye].texture, depth[eye].state, depth[eye].nearZ, depth[eye].farZ,
                                depth[eye].activeUvRect};
        }
    }
    for (auto& slot : claimedPairs_) {
        if (slot && slot->pair == pair) {
            slot.reset();
            break;
        }
    }
    PushReadyOutputLocked(std::move(ready));
    stereo_perf::published.Add();
    const bool first = !std::exchange(loggedNativeOutput_, true);
    lock.unlock();
    if (first) {
        Log("Katana submitted both eye color copies on the OpenXR queue.");
    }
    return true;
}

std::optional<KatanaEyeTargets> NativeStereoCoordinator::EyeTargets(const KatanaNativeViewPair& pair) const {
    std::lock_guard lock(deliveryMutex_);
    const auto* claimed = FindClaimedPairLocked(pair);
    if (!claimed || pair.sceneEpoch == 0) return std::nullopt;
    return claimed->targets;
}

bool NativeStereoCoordinator::IssueRequestLocked(const StereoFrame& frame,
                                                 const std::optional<XrPosef>& anchor) noexcept {
    if (!anchor || !nativeScene_) {
        return false;
    }
    StereoFrame requestFrame = frame;
    XrPosef requestAnchor = *anchor;
    ApplyKatanaAsymmetricProbeToRequest(requestFrame, requestAnchor, nativeScene_);
    if (!RequestKatanaNativeViews(requestFrame, requestAnchor, nativeScene_)) {
        return false;
    }
    issuedRequests_[nextIssuedRequest_] = requestFrame;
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
    stereo_perf::superseded.Add();
    readyOutputs_[replaceIndex] = std::move(ready);
}

bool NativeStereoCoordinator::HasPendingOutputs() const {
    std::lock_guard lock(deliveryMutex_);
    return HasAnyClaimedPairLocked() || readyOutputs_[0] || readyOutputs_[1];
}

std::optional<NativeStereoCoordinator::ReadyNativeOutput> NativeStereoCoordinator::PopNewestReadyOutput(bool* hadClaimed) {
    std::lock_guard lock(deliveryMutex_);
    if (hadClaimed) *hadClaimed = HasAnyClaimedPairLocked();
    if (!readyOutputs_[0] && !readyOutputs_[1]) {
        return std::nullopt;
    }
    std::optional<ReadyNativeOutput> newest;
    if (readyOutputs_[0] && readyOutputs_[1]) {
        stereo_perf::superseded.Add();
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
    char message[1536]{};
    sprintf_s(message,
              "Katana stereo health (total): submitted=%llu depth=%llu missedHandoff=%llu missedColor=%llu hudHeld=%llu "
              "menuFallback=%llu jobsReady=%llu unculled=%llu jobsMissed=%llu monoSkipped=%llu pkgMissing=%llu "
              "dlss=%llu/%llu dlssgOff=%u tokenFix=%llu extentFix=%llu resets=%llu/%llu jitterReuse=%llu "
              "published=%llu superseded=%llu accepted=%llu alloc/acquire=%llu/%llu signals=%llu "
              "sampleDirect/staged=%llu/%llu depthDirect/staged=%llu/%llu hud(cyl/shader)=%llu/%llu "
              "shadow(shared/perEye/local)=%llu/%llu/%llu skyAmb=%llu oceanFft=%llu "
              "skinDedup=%llu/%llu simDedup=%llu terrainA=%llu uiCache=%llu mistLock=%llu xrBatch=%llu "
              "slotsBusy=%llu timeoutColor/depth=%llu/%llu xrUs(waitFrame/waitImage/endFrame)=%llu/%llu/%llu.",
              nativeSubmitted_, nativeDepthSubmitted_, nativeMissedHandoff_, nativeMissedColor_, nativeHudHeld_,
              stereoFallbacksToMenu_, viewStats.pairsReady, viewStats.pairsUnculled,
              viewStats.pairsMissedHandoff, viewStats.monoSkippedRight, viewStats.packagesMissing,
              dlssStats.leftEvaluations, dlssStats.rightEvaluations,
              static_cast<unsigned>(dlssStats.frameGenForcedOff), dlssStats.tokenCorrections,
              dlssStats.extentCorrections, dlssStats.resets[0], dlssStats.resets[1], dlssStats.jitterReuses,
              stereo_perf::published.Read(), stereo_perf::superseded.Read(), stereo_perf::accepted.Read(),
              stereo_perf::allocations.Read(), stereo_perf::acquisitions.Read(), stereo_perf::signals.Read(),
              stereo_perf::directSamples.Read(), stereo_perf::stagedSamples.Read(),
              stereo_perf::depthDirectSamples.Read(), stereo_perf::depthStagedSamples.Read(),
              stereo_perf::hudCylinderFrames.Read(), stereo_perf::hudShaderFrames.Read(),
              stereo_perf::shadowsShared.Read(), stereo_perf::shadowsPerEye.Read(),
              stereo_perf::localShadowsShared.Read(),
              stereo_perf::skyAmbientShared.Read(),
              stereo_perf::oceanFftShared.Read(),
              stereo_perf::skinningDeduped.Read(), stereo_perf::skinningShadowSkipped.Read(),
              stereo_perf::simMeshesDeduped.Read(), stereo_perf::terrainAtlasShared.Read(),
              stereo_perf::uiPacketCacheHits.Read(),
              stereo_perf::wmMistLocked.Read(),
              stereo_perf::xrBatchedSubmits.Read(), stereo_perf::slotsBusy.Read(),
              stereo_perf::colorTimeouts.Read(), stereo_perf::depthTimeouts.Read(),
              stereo_perf::waitFrameNs.Read() / 1000, stereo_perf::waitImageNs.Read() / 1000,
              stereo_perf::endFrameNs.Read() / 1000);
    Log(message);
}

bool NativeStereoCoordinator::SubmitReadyStereoFrame(const StereoFrame& presentFrame,
                                                     const ReadyNativeOutput& ready,
                                                     ID3D12CommandQueue* queue, XrSession& xr,
                                                     const std::optional<XrPosef>& anchor) {
    ++nativeSubmitted_;
    std::array<EyeRenderSource, 2> sources{};
    for (std::uint32_t eye = 0; eye < sources.size(); ++eye) {
        const auto& output = ready.eyes[eye];
        sources[eye] = {output.texture.get(), output.state, output.subresource, queue,
                        ready.pair.sceneEpoch, ready.frame.serial, eye, output.texture};
    }
    const bool hasFreshHud = ready.hud[0].texture && ready.hud[1].texture;
    const std::array<NativeEye, 2>* activeHud = nullptr;
    if (hasFreshHud) {
        lastValidHud_ = {ready.pair.scene, queue, ready.hud, 0u};
        activeHud = &ready.hud;
    } else if (lastValidHud_.scene == ready.pair.scene &&
               lastValidHud_.queue == queue &&
               lastValidHud_.hud[0].texture && lastValidHud_.hud[1].texture &&
               lastValidHud_.staleFrames < 4u) {
        ++lastValidHud_.staleFrames;
        ++nativeHudHeld_;
        activeHud = &lastValidHud_.hud;
    } else {
        lastValidHud_ = {};
    }
    const bool hasHud = activeHud != nullptr;
    const HudOverlaySource hudOverlay{
        hasHud ? (*activeHud)[0].texture.get() : nullptr,
        hasHud ? (*activeHud)[1].texture.get() : nullptr,
        hasHud ? (*activeHud)[0].state : D3D12_RESOURCE_STATE_COMMON,
        hasHud ? (*activeHud)[1].state : D3D12_RESOURCE_STATE_COMMON,
        hasHud ? queue : nullptr,
        {hasHud ? (*activeHud)[0].texture : nullptr, hasHud ? (*activeHud)[1].texture : nullptr},
    };
    const bool hasDepth = ready.depth[0].texture && ready.depth[1].texture;
    std::array<EyeDepthSource, 2> depthSources{};
    if (hasDepth) {
        ++nativeDepthSubmitted_;
        for (std::size_t eye = 0; eye < depthSources.size(); ++eye) {
            const auto& eyeDepth = ready.depth[eye];
            depthSources[eye] = {eyeDepth.texture.get(), eyeDepth.state, queue, eyeDepth.nearZ,
                                 eyeDepth.farZ, eyeDepth.activeUvRect, eyeDepth.texture};
        }
    }
    const XrPosef* hudAnchor = ready.pair.hasPose ? &ready.pair.anchor : (anchor ? &*anchor : nullptr);
    const bool accepted = xr.EndStereoFrame(presentFrame, ready.frame, sources, nativeScene_ != nullptr,
                                            hasHud ? &hudOverlay : nullptr, hudAnchor,
                                            hasDepth ? &depthSources : nullptr);
    if (accepted) stereo_perf::accepted.Add();
    return accepted;
}

bool NativeStereoCoordinator::SyncUnifiedAnchor(std::optional<XrPosef>& anchor,
                                                std::uint64_t& anchorOrigin, const XrPosef& head,
                                                std::uint64_t trackingOrigin,
                                                const KatanaPresentationState& presentation) noexcept {
    if (IsKatanaBootOrResetState(presentation.topStateVtable)) {
        pendingBootRecenter_ = true;
    }
    const AnchorRecenterInput decision{
        anchor.has_value(),
        anchor.has_value() && anchorOrigin != trackingOrigin,
        pendingBootRecenter_,
        presentation,
    };
    const bool recentered = ShouldRecenterUnifiedAnchor(decision);
    if (recentered) {
        UpdateLeveledAnchor(anchor, anchorOrigin, head, trackingOrigin);
    }
    if (pendingBootRecenter_ && !IsKatanaBootOrResetState(presentation.topStateVtable) &&
        !presentation.IsLoadingOrMovie() && !presentation.opaqueFade &&
        (presentation.topStateVtable == kKatanaTitleStateVtableRva || !presentation.UseMenuQuad())) {
        pendingBootRecenter_ = false;
    }
    return recentered;
}

void NativeStereoCoordinator::BeginNextStereoFrame(XrSession& xr, std::optional<XrPosef>& anchor,
                                                   std::uint64_t& anchorOrigin,
                                                   const KatanaPresentationState& presentation) {
    auto frame = xr.BeginStereoFrame();
    if (!frame) {
        return;
    }
    SyncUnifiedAnchor(anchor, anchorOrigin, frame->head, frame->trackingOrigin, presentation);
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
    nativeFrameDeadline_ = Clock::now() + kStereoHandoffDeadline;
}

void NativeStereoCoordinator::PresentMenuFrame(const StereoFrame& frame, ID3D12Resource* backbuffer,
                                               XrSession& xr, std::optional<XrPosef>& anchor,
                                               std::uint64_t& anchorOrigin,
                                               const KatanaPresentationState& presentation) {
    SyncUnifiedAnchor(anchor, anchorOrigin, frame.head, frame.trackingOrigin, presentation);
    xr.EndMenuFrame(frame, backbuffer, anchor ? &*anchor : nullptr);
}

void NativeStereoCoordinator::Present(ID3D12Resource* backbuffer, ID3D12CommandQueue* queue, XrSession& xr,
                                      std::optional<XrPosef>& anchor, std::uint64_t& anchorOrigin) {
    PollKatanaAsymmetricProbe();
    const auto now = Clock::now();
    const auto presentation = InspectKatanaPresentationState(game_);
    if (!stereoReady_ || !nativeScene_ || presentation.UseMenuQuad()) {
        SetKatanaFlat2dPresentation(true);
        lastValidHud_ = {};
        consecutiveMissedStereo_ = 0;
        stereoWarmup_ = true;
        if (nativeFrame_) {
            CancelCapture();
            const auto frame = *nativeFrame_;
            nativeFrame_.reset();
            PresentMenuFrame(frame, backbuffer, xr, anchor, anchorOrigin, presentation);
        } else {
            if (stereoActive_ || HasPendingOutputs()) {
                CancelCapture();
            }
            if (const auto frame = xr.BeginStereoFrame()) {
                PresentMenuFrame(*frame, backbuffer, xr, anchor, anchorOrigin, presentation);
            }
        }
        return;
    }

    if (stereoWarmup_) {
        // Close any leftover pending frame cleanly onto the centered menu quad
        // before running the flicker-free stereo warmup probe.
        if (nativeFrame_) {
            const auto frame = *nativeFrame_;
            nativeFrame_.reset();
            PresentMenuFrame(frame, backbuffer, xr, anchor, anchorOrigin, presentation);
            return;
        }
        auto ready = PopNewestReadyOutput();
        auto frame = xr.BeginStereoFrame();
        if (!frame) {
            return;
        }
        const bool recentered =
            SyncUnifiedAnchor(anchor, anchorOrigin, frame->head, frame->trackingOrigin, presentation);
        // Only enter steady-state stereo once a verified dual-eye pair matching
        // the current scene and leveled anchor has actually completed GPU copy.
        const bool usableReady =
            ready && !recentered && ready->pair.scene == nativeScene_ &&
            ready->frame.trackingOrigin == frame->trackingOrigin;
        if (usableReady && xr.PrepareStereoSubmission()) {
            if (SubmitReadyStereoFrame(*frame, *ready, queue, xr, anchor)) {
                SetKatanaFlat2dPresentation(false);
                stereoWarmup_ = false;
                consecutiveMissedStereo_ = 0;
                lastStereoReadyAt_ = now;
                MaybeLogHealth(now, false);
                BeginNextStereoFrame(xr, anchor, anchorOrigin, presentation);
            }
            return;
        }
        if (xr.PrepareStereoSubmission()) {
            stereoActive_ = true;
            IssueRequestLocked(*frame, anchor);
        }
        PresentMenuFrame(*frame, backbuffer, xr, anchor, anchorOrigin, presentation);
        return;
    }

    if (nativeFrame_) {
        bool hadClaimed{};
        auto ready = PopNewestReadyOutput(&hadClaimed);
        // The next Present can precede the render worker's consumption
        // of a newly built package. Keep its sample open through that
        // handoff, up to a bounded deadline if the game stops producing.
        if (!ready && now < nativeFrameDeadline_) {
            return;
        }
        if (ready) {
            SetKatanaFlat2dPresentation(false);
            consecutiveMissedStereo_ = 0;
            lastStereoReadyAt_ = now;
            SubmitReadyStereoFrame(*nativeFrame_, *ready, queue, xr, anchor);
            nativeFrame_.reset();
            MaybeLogHealth(now, false);
        } else {
            if (hadClaimed) {
                ++nativeMissedColor_;
            } else {
                ++nativeMissedHandoff_;
            }
            ++consecutiveMissedStereo_;
            if (nativeScene_ && !loggedNativeDeadline_) {
                loggedNativeDeadline_ = true;
                Log(hadClaimed ? "Katana eye color submission missed its frame deadline."
                               : "Katana eye view handoff missed its frame deadline.");
            }
            const auto sinceLastReady =
                lastStereoReadyAt_ != Clock::time_point{}
                    ? std::chrono::duration_cast<std::chrono::milliseconds>(now - lastStereoReadyAt_)
                    : std::chrono::milliseconds(0);
            if (ShouldFallbackStalledStereo(consecutiveMissedStereo_, sinceLastReady)) {
                // Stereo stopped arriving (e.g. an unlisted loading screen or
                // cutscene transition). Fall back seamlessly to the centered 2D
                // backbuffer instead of starving OpenXR or flashing 0-layer black.
                ++stereoFallbacksToMenu_;
                if (!loggedStereoFallback_) {
                    loggedStereoFallback_ = true;
                    Log("Katana stereo output stalled during transition; holding centered 2D quad until stereo resumes.");
                }
                const auto frame = *nativeFrame_;
                nativeFrame_.reset();
                SetKatanaFlat2dPresentation(true);
                lastValidHud_ = {};
                stereoWarmup_ = true;
                PresentMenuFrame(frame, backbuffer, xr, anchor, anchorOrigin, presentation);
                MaybeLogHealth(now, false);
                return;
            }
            xr.EndStereoFrame(*nativeFrame_, *nativeFrame_, {}, nativeScene_ != nullptr);
            nativeFrame_.reset();
            MaybeLogHealth(now, false);
        }
    }
    BeginNextStereoFrame(xr, anchor, anchorOrigin, presentation);
}

void NativeStereoCoordinator::CancelCapture() noexcept {
    SetKatanaFlat2dPresentation(true);
    NotifyKatanaAsymmetricProbeSceneReset();
    stereoActive_ = false;
    stereoWarmup_ = true;
    consecutiveMissedStereo_ = 0;
    FinishKatanaNativeFrame(true);
    issuedRequests_ = {};
    {
        std::lock_guard lock(deliveryMutex_);
        claimedPairs_ = {};
        readyOutputs_ = {};
    }
    // Invalidate all claims first. Begin takes the capture lock before
    // looking up a claim, so never hold deliveryMutex_ across this call.
    ResetKatanaEyeCapture(0);
    lastValidHud_ = {};
}

void NativeStereoCoordinator::ResetPendingFrame() noexcept {
    nativeFrame_.reset();
}

}  // namespace dwvr
