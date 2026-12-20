#include "katana_dlss_stereo.hpp"
#include "katana_ui_viewport.hpp"
#include "katana_xr_resolution.hpp"

#include <limits>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

bool Expect(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        return false;
    }
    return true;
}

}  // namespace

int main() {
    using namespace dwvr;

    // 1. Right viewport inherits Streamline BaseStructure header and sets id = 1 at +0x20.
    KatanaDlssAdapterState state{};
    std::array<std::byte, 40> stockViewport{};
    for (std::size_t i = 0; i < 32; ++i) {
        stockViewport[i] = static_cast<std::byte>(0xA0 + i);
    }
    constexpr std::uint32_t stockId = 0;
    std::memcpy(stockViewport.data() + 0x20, &stockId, sizeof(stockId));
    InitializeKatanaDlssRightViewport(state, stockViewport);
    if (!Expect(state.rightViewportInitialized, "right viewport initialized")) return 1;
    if (!Expect(std::memcmp(state.rightViewport.data(), stockViewport.data(), 32) == 0,
                "Streamline BaseStructure header preserved")) {
        return 1;
    }
    std::uint32_t rightId = 0;
    std::memcpy(&rightId, state.rightViewport.data() + 0x20, sizeof(rightId));
    if (!Expect(rightId == 1, "right viewport id == 1")) return 1;

    // 2. Plane bank swaps cleanly between slot 0 and slot 6 without aliasing or losing pointers.
    std::array<std::uintptr_t, 3> adapterPlanes{0x1001, 0x1002, 0x1003};  // left planes
    if (!Expect(!SyncKatanaDlssPlaneBank(state, 0, adapterPlanes), "left active -> left is no-op")) return 1;
    if (!Expect(SyncKatanaDlssPlaneBank(state, 6, adapterPlanes), "left -> right swaps")) return 1;
    if (!Expect(adapterPlanes == std::array<std::uintptr_t, 3>{0, 0, 0},
                "first right Apply starts with null planes so Katana allocates private targets")) {
        return 1;
    }
    if (!Expect(state.savedPlanes == std::array<std::uintptr_t, 3>{0x1001, 0x1002, 0x1003},
                "left planes preserved in savedPlanes")) {
        return 1;
    }
    // Simulate Katana allocating private right-eye planes on the adapter.
    adapterPlanes = {0x2001, 0x2002, 0x2003};
    // Next frame: left eye returns.
    if (!Expect(SyncKatanaDlssPlaneBank(state, 0, adapterPlanes), "right -> left swaps back")) return 1;
    if (!Expect(adapterPlanes == std::array<std::uintptr_t, 3>{0x1001, 0x1002, 0x1003},
                "left planes restored identically")) {
        return 1;
    }
    if (!Expect(state.savedPlanes == std::array<std::uintptr_t, 3>{0x2001, 0x2002, 0x2003},
                "right planes preserved across frames")) {
        return 1;
    }
    // Second right eye frame reuses its private planes.
    if (!Expect(SyncKatanaDlssPlaneBank(state, 6, adapterPlanes), "left -> right second frame")) return 1;
    if (!Expect(adapterPlanes == std::array<std::uintptr_t, 3>{0x2001, 0x2002, 0x2003},
                "right planes reused on frame 2")) {
        return 1;
    }

    const auto reset = [&](unsigned slot, unsigned frame, unsigned generation, bool cut = false) {
        return PropagateKatanaDlssResetFlag(state, slot, cut, frame, generation);
    };
    if (!Expect(reset(0, 10, 1) && reset(6, 10, 1), "both first frames reset") ||
        !Expect(!reset(0, 11, 1) && !reset(6, 11, 1), "continuous pair") ||
        !Expect(reset(0, 12, 1, true) && state.pendingRightReset && reset(6, 12, 1) &&
                !state.pendingRightReset, "camera cut propagates once") ||
        !Expect(!reset(0, 13, 1) && !reset(0, 14, 1) && reset(6, 14, 1), "mono gap resets right") ||
        !Expect(reset(6, 14, 1) && !reset(6, 15, 1), "duplicate frame resets") ||
        !Expect(reset(0, 15, 2) && reset(6, 16, 2), "each eye consumes generation independently") ||
        !Expect(reset(0, UINT32_MAX, 2) && !reset(0, 0, 2), "unsigned counter wrap") ||
        !Expect(!reset(7, 10, 3) && !reset(0, 1, 2), "unrelated slot ignored")) return 1;

    KatanaDlssPayloadSlots slots;
    for (std::size_t i = 0; i < slots.capacity; ++i) {
        if (!Expect(slots.Claim() == i, "independent in-flight payloads")) return 1;
    }
    if (!Expect(slots.Claim() == slots.capacity, "full pool never overwrites queued commands")) return 1;
    slots.Release(slots.capacity);
    slots.Release(63);
    slots.Release(17);
    if (!Expect(slots.Claim() == 17 && slots.Claim() == 63 && slots.Claim() == slots.capacity,
                "only completed payloads can be reused out of order")) return 1;

    if (!Expect(SnapshotKatanaDlss(123, 111, 333, 0.5f, 0.75f).extent == std::array{0u, 0u, 55u, 249u},
                "fractional input extents truncate")) return 1;
    const auto snap = SnapshotKatanaDlss(123, 2048, 2176, 0.75f, 0.5f);
    std::uintptr_t token = 456;
    std::array<unsigned, 4> extent{4, 8, 3072, 3264};
    if (!Expect(snap.CorrectToken(token) && token == 123 && !snap.CorrectToken(token), "worker token race") ||
        !Expect(snap.CorrectExtent(extent) && extent == std::array{0u, 0u, 1536u, 1088u} &&
                !snap.CorrectExtent(extent), "worker tag race") ||
        !Expect(!SnapshotKatanaDlss(0, 10, 20, 1, 1).CorrectToken(token) && token == 123, "null token") ||
        !Expect(!SnapshotKatanaDlss(1, 2048, 2176, 0, 1).CorrectExtent(extent) &&
                !SnapshotKatanaDlss(1, 2048, 2176, 1, std::numeric_limits<float>::quiet_NaN()).CorrectExtent(extent)
                && !SnapshotKatanaDlss(1, 0, 2176, 1, 1).CorrectExtent(extent), "invalid tags preserved")) return 1;

    KatanaDlssJitter guard{};
    KatanaDlssProjections plain{}, jittered{};
    jittered[0][32] = jittered[1][32] = jittered[2][32] = std::byte{3};
    if (!Expect(!guard.Begin(1, 2, false, plain), "first jitter")) return 1;
    guard.after = jittered;
    if (!Expect(guard.Begin(1, 2, true, jittered) && guard.before == plain, "exact replay restores projections") ||
        !Expect(!guard.Begin(1, 2, true, plain), "native Apply already undid jitter")) return 1;
    guard.after = jittered;
    if (!Expect(!guard.Begin(3, 2, true, jittered), "different package must not be overwritten")) return 1;
    guard.before = plain;
    if (!Expect(!guard.Begin(3, 2, false, jittered), "new frame must not be overwritten")) return 1;

    const KatanaXrExtent eye{3072, 3264}, desktop{3840, 2160}, input{2048, 2176};
    KatanaUpscalerSizes adapter{eye, input};
    if (!Expect(KatanaRenderInput(eye, 0, adapter) == eye, "native ignores stale adapter") ||
        !Expect(KatanaRenderInput(eye, 1, adapter) == input, "repeated dirty refresh retains input") ||
        !Expect(KatanaRenderInput(eye, 1, {desktop, input}) == KatanaXrExtent{} &&
                KatanaRenderInput(eye, 1, {eye, {0, 2176}}) == KatanaXrExtent{}, "bad adapter invalidates stamp") ||
        !Expect(KatanaNeedsResolutionRefresh({}, input, input) &&
                KatanaNeedsResolutionRefresh(input, desktop, input) &&
                KatanaNeedsResolutionRefresh(input, input, desktop) &&
                !KatanaNeedsResolutionRefresh(input, input, input), "context and globals checked") ||
        !Expect(KatanaRefreshDue(0) && KatanaRefreshDue(2) && !KatanaRefreshDue(3) && KatanaRefreshDue(120),
                "bounded retry with recovery")) return 1;

    using namespace stock_stereo_detail;
    const WriterViewportScissorState saved{{0, 552, 3072, 2160}, {15, 24, 2048, 2176}, 1, 2, 1, true};
    const auto hud = FullSslState(saved, desktop.width, desktop.height);
    const auto world = FullSslState(hud, eye.width, eye.height);
    if (!Expect(hud.viewport == std::array{0, 0, 3840, 2160} && hud.scissor == hud.viewport &&
                !hud.scissorEnable && hud.minZBits == 1 && hud.maxZBits == 2, "desktop HUD full canvas") ||
        !Expect(world.viewport == std::array{0, 0, 3072, 3264} && world.scissor == world.viewport &&
                FullSslState(world, 3840, 2160) == hud, "overhead and HUD replay use independent targets") ||
        !Expect(saved.viewport[1] == 552 && saved.scissorEnable && !FullSslState(saved, 0, 2160).valid &&
                !FullSslState({}, 3840, 2160).valid, "restore state and invalid bindings")) return 1;

    const KatanaXrExtent dlssOnDepth{3840, 2176}, dlssOffDepth{3840, 3264};
    if (!Expect(KatanaHdrOutputExtent(eye, 0, desktop, {}) == KatanaXrExtent{} &&
                KatanaHdrOutputExtent(eye, 0, eye, {}) == eye &&
                KatanaHdrOutputExtent(eye, 4, input, {desktop, input}) == KatanaXrExtent{} &&
                KatanaHdrOutputExtent(eye, 4, input, adapter) == eye &&
                KatanaHdrOutputExtent({}, 0, eye, {}) == KatanaXrExtent{},
                "HdrOutput extent waits for matching scene depth") ||
        !Expect(KatanaShouldDetachHdrOutputDepth(dlssOnDepth, eye) &&
                KatanaShouldDetachHdrOutputDepth(dlssOffDepth, eye) &&
                !KatanaShouldDetachHdrOutputDepth(eye, eye) &&
                !KatanaShouldDetachHdrOutputDepth(dlssOffDepth, {}), "HdrOutput depth detach parity") ||
        !Expect(KatanaShouldClampDepthViewportToColor(dlssOffDepth, desktop) &&
                KatanaShouldClampDepthViewportToColor(dlssOnDepth, desktop) &&
                KatanaShouldClampDepthViewportToColor(dlssOffDepth, eye) &&
                !KatanaShouldClampDepthViewportToColor(eye, eye) &&
                !KatanaShouldClampDepthViewportToColor(desktop, desktop) &&
                !KatanaShouldClampDepthViewportToColor(dlssOffDepth, {}), "oversized DS viewport clamp")) return 1;

    std::printf("PASS: katana_dlss_stereo_test\n");
    return 0;
}
