#include "katana_dlss_stereo.hpp"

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

    // 3. Camera-cut reset propagation: left reset=1 triggers right reset=1 once, then clears.
    if (!Expect(PropagateKatanaDlssResetFlag(state, 0, true), "left native reset preserved")) return 1;
    if (!Expect(state.pendingRightReset, "right reset armed")) return 1;
    if (!Expect(PropagateKatanaDlssResetFlag(state, 6, false), "right receives propagated reset")) return 1;
    if (!Expect(!state.pendingRightReset, "right reset cleared after consumption")) return 1;
    if (!Expect(!PropagateKatanaDlssResetFlag(state, 6, false), "subsequent right call stays false")) return 1;

    std::printf("PASS: katana_dlss_stereo_test\n");
    return 0;
}
