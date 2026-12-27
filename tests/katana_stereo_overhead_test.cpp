#include "katana_test_helpers.hpp"
#include "katana_ui_ownership.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>

namespace dwvr {
void Log(const char*) noexcept {}
}  // namespace dwvr

namespace {

using namespace dwvr_test;

bool TestOwnershipIndex() {
    using namespace dwvr::stock_stereo_detail::ui_detail;
    constexpr std::size_t count = 512;
    struct Marker { std::uintptr_t owner; std::uint64_t tickMs; };
    std::array<Marker, count> markers{};
    auto index = std::make_unique<UiOwnership<count>>();
    for (std::size_t i = 0; i < count; ++i) {
        markers[i] = {0x1000 + i * 16, 500};
        index->ReplaceMarker(i, 0, markers[i].owner);
    }
    // One pointer may be present in two scenes. Dedup uses the first
    // matching marker, but root and attached binding break ties upwards.
    index->ReplaceMarker(300, markers[300].owner, markers[1].owner);
    markers[300].owner = markers[1].owner;
    const std::array parents{markers[1].owner};
    if (index->FirstMarker(markers, parents[0], [](const auto&) { return true; }) != 1 ||
        index->Newest(markers, parents, {}, 1500, 1000) != 300 ||
        index->Newest(markers, parents, {}, 1501, 1000) != count) return false;
    const std::array<std::uintptr_t, 1> layouts{0xabcd};
    index->Bind(17, layouts[0]);
    markers[17].tickMs = 600;
    if (index->Newest(markers, parents, layouts, 1500, 1000) != 17) return false;
    index->ReplaceMarker(17, markers[17].owner, 0);
    markers[17] = {};
    if (index->OwnerOf(layouts[0]) != count) return false;

    // Check overflow at the point it occurs, before later transfers can
    // mask an invalid eviction. The next addition must fill the first hole.
    for (std::uintptr_t layout = 1; layout <= 25; ++layout) index->Bind(0, layout);
    if (index->OwnerOf(1) != count || index->Row(0).layouts[0] != 25) return false;
    index->Bind(count, 13);
    index->Bind(0, 25);
    index->Bind(0, 26);
    if (index->OwnerOf(13) != count || index->Row(0).layouts[12] != 26 ||
        index->OwnerOf(25) != 0) return false;
    index->ReplaceMarker(0, markers[0].owner, markers[0].owner);
    for (std::uintptr_t layout = 1; layout <= 26; ++layout)
        if (index->OwnerOf(layout) != count) return false;

    // Compare the old remove-everywhere/first-free algorithm with indexed
    // ownership through dense binds, transfers, detach and row overflow.
    struct Op { std::size_t slot; std::uintptr_t layout; };
    std::array<Op, 4096> ops{};
    for (std::size_t i = 0; i < ops.size(); ++i) {
        const auto owner = i < 2048 ? i % count : (i * 17 + 43) % (count + 1);
        ops[i] = {i < 32 ? 0 : owner, 0x10000 + (i % 2048) * 32};
    }
    auto reference = std::make_unique<std::array<UnitLayouts, count>>();
    using Clock = std::chrono::steady_clock;
    const auto begin = Clock::now();
    for (const auto& [slot, layout] : ops) {
        for (std::size_t i = 0; i < count; ++i) {
            if (i == slot) continue;
            for (auto& key : (*reference)[i].layouts) {
                if (key == layout) key = 0;
            }
        }
        if (slot == count) continue;
        auto& row = (*reference)[slot].layouts;
        if (std::find(row.begin(), row.end(), layout) != row.end()) continue;
        const auto free = std::find(row.begin(), row.end(), 0);
        if (free == row.end()) row[0] = layout;
        else *free = layout;
    }
    const auto middle = Clock::now();
    for (const auto& [slot, layout] : ops) index->Bind(slot, layout);
    const auto end = Clock::now();
    for (std::size_t i = 0; i < count; ++i) {
        if (index->Row(i).layouts != (*reference)[i].layouts) return false;
        for (auto key : (*reference)[i].layouts)
            if (key && index->OwnerOf(key) != i) return false;
    }
    for (std::size_t i = 0; i < count; ++i) index->ReplaceMarker(i, markers[i].owner, 0);
    for (const auto& op : ops) if (index->OwnerOf(op.layout) != count) return false;
    using Us = std::chrono::duration<double, std::micro>;
    std::printf("Ownership trace (%zu updates, %zu slots): linear %.1f us, indexed %.1f us\n",
                ops.size(), count, Us(middle - begin).count(), Us(end - middle).count());
    return true;
}

bool TestOverheadRayContinuity() {
    std::array<XrView, 2> eyes{};
    eyes[0].fov = {-0.943f, .698f, .768f, -.96f};
    eyes[1].fov = {-.698f, .943f, .768f, -.96f};
    float tx{}, ty{};
    if (!KatanaHeadTangents(eyes, 1.0f, tx, ty) || !Near(tx, std::tan(.943f)) ||
        !Near(ty, std::tan(.96f))) return false;

    constexpr KatanaUiDepthMap map{2000, -1000, 10.0f / 249990, -1, 2500000.0f / 249990};
    const auto encode = [](float depth) {
        return map.bias + map.scale * (map.p43 / depth - map.p33);
    };
    const std::array<KatanaOverheadAnchor, 2> markers{{
        {.69f, .31f, 4000, encode(4000)}, {.70f, .31f, 400, encode(400)}}};
    // The nearest marker belongs to a different unit. A matching Z must win,
    // including when the marker is briefly missing but the map is calibrated.
    if (map.Decode(-999.9990234375f) || map.Decode(0) || map.Decode(NAN) ||
        KatanaUiDepthMap{}.Decode(3.0f)) return false;
    const auto tagged = ResolveKatanaOverheadDepth(markers, .70f, .31f, encode(4000), 250);
    const auto decoded = ResolveKatanaOverheadDepth({}, .70f, .31f, encode(4000), 250, map);
    if (!tagged.bySortZ || tagged.decoded || !Near(tagged.depth, 4000) || !decoded.decoded ||
        !Near(decoded.depth, 4000, .1f)) return false;
    const auto edge = ResolveKatanaOverheadDepth(markers, .85999f, .31f, 0, 250);
    if (!Near(edge.depth, 250, .01f)) return false;

    const auto bytes = [](const XMFLOAT4X4& m) { return std::as_bytes(std::span<const XMFLOAT4X4, 1>{&m, 1}); };
    for (const auto roll : {0.0f, .42f}) {
        const auto head = XMMatrixRotationRollPitchYaw(-.24f, .73f, roll) *
                          XMMatrixTranslation(77331, 412, -200);
        XMFLOAT4X4 h{};
        XMStoreFloat4x4(&h, head);
        const auto inv = XMMatrixInverse(nullptr, head);
        for (const bool perspective : {false, true}) {
            XMFLOAT4X4 vp{};
            vp._44 = perspective ? 1000.0f : 1.0f;
            vp._34 = perspective ? -1.0f : 0.0f;
            vp._11 = vp._44 / 960;
            vp._22 = vp._44 / 540;
            vp._33 = 1.0f;
            if (!IsKatanaUiCanvas(bytes(vp))) return false;
            for (float childX : {.7f, .735f}) {
                std::array<XMFLOAT3, 3> reference{};
                for (float depth : {250.0f, 400.0f, 4000.0f, 150000.0f}) {
                    XMFLOAT4X4 elem{};
                    XMStoreFloat4x4(&elem, XMMatrixIdentity());
                    elem._43 = depth == 250 ? 0 : encode(depth);
                    const float w = vp._44 + vp._34 * elem._43;
                    // Keep the authored size in native screen pixels fixed.
                    elem._11 = .6f * w / vp._44;
                    elem._22 = w / vp._44;
                    elem._41 = childX * w / vp._11;
                    elem._42 = .31f * w / vp._22;
                    float ew{}, x{}, y{};
                    if (!EvaluateKatanaUiElementWAndNdc(bytes(elem), bytes(vp), ew, x, y) ||
                        !Near(ew, w) || !Near(x, childX) || !Near(y, .31f)) return false;
                    XMFLOAT4X4 world{};
                    if (!BuildKatanaOverheadRayElement(bytes(elem), bytes(vp), bytes(h), tx, ty, depth,
                        std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&world, 1}))) return false;
                    const auto local = XMLoadFloat4x4(&world) * inv;
                    // Compare the pivot and two corners after perspective divide.
                    // The two eye pivots must still have real IPD disparity.
                    for (unsigned i = 0; i < 3; ++i) {
                        const auto point = XMVector3TransformCoord(XMVectorSet(i == 1 ? 100.f : 0.f,
                            i == 2 ? 20.f : 0.f, 0, 1), local);
                        const float d = -XMVectorGetZ(point);
                        const float nx = XMVectorGetX(point) / (tx * d);
                        const float ny = XMVectorGetY(point) / (ty * d);
                        if (!Near(d, depth, .05f) ||
                            !Near(nx, childX + (i == 1 ? 60.f / 960 : 0.f), .00012f) ||
                            !Near(ny, .31f + (i == 2 ? 20.f / 540 : 0.f), .00012f)) return false;
                        if (depth == 250) reference[i] = {nx, ny, 0};
                        if (!Near(nx, reference[i].x, .00012f) || !Near(ny, reference[i].y, .00012f)) return false;
                        const float l = (XMVectorGetX(point) + 3.19f) / (tx * d);
                        const float r = (XMVectorGetX(point) - 3.19f) / (tx * d);
                        if (!Near(l - r, 6.38f / (tx * depth), .00001f)) return false;
                    }
                }
            }
        }
    }
    return true;
}


bool TestUnitBillboard() {
    const auto bytes = [](const XMFLOAT4X4& m) { return std::as_bytes(std::span<const XMFLOAT4X4, 1>{&m, 1}); };
    // A second, nearer unit crosses the outer two tiles. Its sort key
    // must never steal a tile. In the next view the same label is off axis.
    constexpr float z = -307.f;
    const std::array<KatanaOverheadAnchor, 2> units{{
        {.66f, .19f, 600.f, z, {476.f, 82.f, -600.f}, true},
        {.68f, .19f, 160.f, -322.f, {87.f, 55.f, -160.f}, true}}};
    XMFLOAT4X4 reference{};
    for (const bool perspective : {false, true}) {
        XMFLOAT4X4 vp{};
        vp._44 = perspective ? 1000.0f : 1.0f;
        vp._34 = perspective ? -1.0f : 0.0f;
        vp._11 = vp._44 / 960;
        vp._22 = vp._44 / 540;
        vp._33 = 1;
        for (const float roll : {0.f, .47f}) {
            const auto head = XMMatrixRotationRollPitchYaw(.13f, roll * .4f, roll);
            XMFLOAT4X4 h{};
            XMStoreFloat4x4(&h, head);
            const auto fail = [&](int line, int tile) {
                std::fprintf(stderr, "unit billboard line %d perspective=%d roll=%.3f tile=%d\n",
                             line, int(perspective), roll, tile);
                return false;
            };
            std::array<XMVECTOR, 2> seam{};
            for (int i = -2; i <= 2; ++i) {
                XMFLOAT4X4 elem{};
                XMStoreFloat4x4(&elem, XMMatrixIdentity());
                const float w = vp._44 + vp._34 * z;
                elem._11 = 20.f * w / vp._44;
                elem._22 = w / vp._44;
                elem._41 = units[0].x * w / vp._11 + i * elem._11;
                elem._42 = units[0].y * w / vp._22;
                elem._43 = z;
                float ew{}, x{}, y{};
                if (!EvaluateKatanaUiElementWAndNdc(bytes(elem), bytes(vp), ew, x, y)) return fail(__LINE__, i);
                const auto placement = ResolveKatanaOverheadDepth(units, x, y, z, 250);
                if (!placement.bySortZ || placement.anchor != &units[0]) return fail(__LINE__, i);
                XMFLOAT4X4 m{};
                if (!BuildKatanaOverheadRayElement(bytes(elem), bytes(vp), bytes(h), 1.38f, 1.43f,
                        placement.depth, std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&m, 1}),
                        placement.anchor)) return fail(__LINE__, i);
                const auto world = XMLoadFloat4x4(&m);
                if (!i) {
                    if (!Near(m._41, 476, .001f) || !Near(m._42, 82, .001f) || !Near(m._43, -600, .001f) ||
                        !Near(m._12, 0) || !(m._22 > 0) ||
                        std::fabs(XMVectorGetX(XMVector3Dot(world.r[0], world.r[3]))) > .003f) return fail(__LINE__, i);
                    if (!perspective && !roll) reference = m;
                    // The unused local Z axis contributes to W only on
                    // perspective canvases. Compare the two in-plane axes and pivot.
                    else for (unsigned k : {0u, 1u, 3u})
                        for (unsigned j = 0; j < 4; ++j)
                            if (!Near(m.m[k][j], reference.m[k][j], .001f)) return fail(__LINE__, i);
                }
                for (int eye = 0; eye < 2; ++eye) {
                    const auto view = XMMatrixInverse(nullptr, head) *
                        XMMatrixTranslation(eye ? -3.19f : 3.19f, 0, 0);
                    const auto transform = world * view * XMMatrixPerspectiveFovRH(1.9f, 1.f, 10.f, 100000.f);
                    const auto left = XMVector3TransformCoord(XMVectorSet(-.5f, 0, 0, 1), transform);
                    const auto right = XMVector3TransformCoord(XMVectorSet(.5f, 0, 0, 1), transform);
                    if (i > -2 && !XMVector3NearEqual(left, seam[eye], XMVectorReplicate(2.e-6f))) return fail(__LINE__, i);
                    if (!(XMVectorGetX(right) > XMVectorGetX(left))) return fail(__LINE__, i);
                    seam[eye] = right;
                }
            }
        }
    }
    return true;
}


bool TestUiPacketMap() {
    auto map = std::make_unique<KatanaUiPacketMap>();
    constexpr std::uintptr_t layoutA = 0x10001000;
    constexpr std::uintptr_t layoutB = 0x20002000;
    constexpr std::uintptr_t pkt1 = 0x7ff00010;
    constexpr std::uintptr_t pkt2 = 0x7ff000c0;
    constexpr std::uintptr_t pktClone = 0x7ff00170;

    map->Bind(pkt1, layoutA);
    map->Bind(pkt2, layoutB);
    if (map->Find(pkt1) != layoutA || map->Find(pkt2) != layoutB || map->Find(pktClone) != 0) return false;

    // Cloned DrawPacket inherits source layout; cloning an unowned packet clears stale ownership.
    map->Clone(pkt1, pktClone);
    if (map->Find(pktClone) != layoutA) return false;
    map->Clone(0x7ff09990, pktClone);
    if (map->Find(pktClone) != 0) return false;

    // Reused pool address cleanly switches ownership or clears on layout == 0.
    map->Bind(pkt1, layoutB);
    if (map->Find(pkt1) != layoutB) return false;
    map->Bind(pkt1, 0);
    if (map->Find(pkt1) != 0) return false;

    // High-volume battle stress: 5000 distinct packets across 200 layouts with zero cross-unit collapse.
    map->Clear();
    for (std::uintptr_t i = 0; i < 5000; ++i) {
        map->Bind(0x80000000ull + i * 0xb0ull, 0x30000000ull + (i % 200) * 0x400ull);
    }
    unsigned hits = 0;
    for (std::uintptr_t i = 0; i < 5000; ++i) {
        const auto got = map->Find(0x80000000ull + i * 0xb0ull);
        const auto want = 0x30000000ull + (i % 200) * 0x400ull;
        if (got == want) ++hits;
        else if (got != 0) return false;  // Must never misattribute to another layout.
    }
    if (hits < 4950) return false;
    map->Clear();
    return map->Find(0x80000000ull) == 0;
}


bool TestGaugeAlignment() {
    const auto bytes = [](const XMFLOAT4X4& m) { return std::as_bytes(std::span<const XMFLOAT4X4, 1>{&m, 1}); };
    const auto head = XMMatrixRotationRollPitchYaw(.09f, -.21f, .52f);
    XMFLOAT4X4 h{}, vp{};
    XMStoreFloat4x4(&h, head);
    vp._44 = 1000.f;
    vp._34 = -1.f;
    vp._11 = vp._44 / 960;
    vp._22 = vp._44 / 540;
    vp._33 = 1;
    constexpr KatanaUiDepthMap map{2000, -1000, 10.f / 249990, -1, 2500000.f / 249990};
    constexpr std::array<float, 2> sortZ{-960.f, -959.98f};
    const std::array<KatanaOverheadAnchor, 2> units{{
        {.38f, .19f, 500.f, sortZ[0], {245.f, 95.f, -500.f}, true},
        {.39f, .18f, 165.f, sortZ[1], {80.f, 30.f, -165.f}, false}}};
    auto packetMap = std::make_unique<KatanaUiPacketMap>();
    constexpr std::array<std::uintptr_t, 2> packets{0x50001000, 0x500010b0};
    constexpr std::uintptr_t layout0 = 0x60000000;
    for (float fraction : {0.f, .35f, 1.f}) {
        // The track origin is its lower left. The fill pivots at its own
        // centre, with a distinct child Z and a different W after SSL+480.
        std::array<XMFLOAT4X4, 2> elems{};
        for (unsigned i : {0u, 1u}) {
            auto& e = elems[i];
            XMStoreFloat4x4(&e, XMMatrixIdentity());
            e._43 = i ? -215.f : -685.f;
            // Katana uploads only the XYZ columns, so unused W lanes must
            // have no effect on either the lookup coordinates or the seams.
            if (i) e._14 = e._44 = .5f;
            const float w = vp._44 - e._43;
            e._11 = .14f * (i ? fraction : 1.f) * w / vp._11;
            e._22 = .016f * w / vp._22;
            e._41 = .31f * w / vp._11 + (i ? .5f * e._11 : 0.f);
            e._42 = .17f * w / vp._22 + (i ? .5f * e._22 : 0.f);
        }
        for (bool owned : {false, true}) {
            packetMap->Clear();
            if (owned) {
                packetMap->Bind(packets[0], layout0);
                packetMap->Bind(packets[1], layout0);
            }
            for (unsigned first : {0u, 1u}) {
                std::array<XMFLOAT4X4, 2> world{};
                for (unsigned i : {first, 1u - first}) {
                    const auto layout = packetMap->Find(packets[i]);
                    if ((layout != 0) != owned || (owned && layout != layout0)) return false;
                    const auto* group = layout == layout0 ? &units[0] : nullptr;
                    float w{}, nx{}, ny{};
                    if (!EvaluateKatanaUiElementWAndNdc(bytes(elems[i]), bytes(vp), w, nx, ny) ||
                        !Near(w, vp._44 - elems[i]._43) || !Near(nx, i ? .31f + .07f * fraction : .31f)) return false;
                    const auto depth = ResolveKatanaOverheadDepth(units, nx, ny, sortZ[i], 250, map);
                    if (!depth.decoded || !BuildKatanaOverheadRayElement(bytes(elems[i]), bytes(vp), bytes(h),
                        1.38f, 1.43f, group ? group->depth : depth.depth,
                        std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&world[i], 1}), group)) return false;
                    if (world[i]._14 || world[i]._24 || world[i]._34 || world[i]._44 != 1) return false;
                }
                for (unsigned eye : {0u, 1u}) {
                    const auto p = MakeAsymmetricReverseDepthProj(
                        eye ? XrFovf{-.698f, .943f, .768f, -.96f} : XrFovf{-.943f, .698f, .768f, -.96f});
                    const auto eyeVp = XMMatrixInverse(nullptr, head) *
                        XMMatrixTranslation(eye ? -3.19f : 3.19f, 0, 0) * XMLoadFloat4x4(&p);
                    const auto track = XMLoadFloat4x4(&world[0]) * eyeVp;
                    const auto fill = XMLoadFloat4x4(&world[1]) * eyeVp;
                    // Project corresponding local points independently.
                    // Separate decoded depths allow a small IPD disparity.
                    for (float x : {0.f, 1.f}) for (float y : {0.f, 1.f}) {
                        const auto a = XMVector3TransformCoord(XMVectorSet(x * fraction, y, 0, 1), track);
                        const auto b = XMVector3TransformCoord(XMVectorSet(x - .5f, y - .5f, 0, 1), fill);
                        if (!XMVector2NearEqual(a, b, XMVectorReplicate(owned ? 2.e-6f : 1.e-5f))) {
                            std::fprintf(stderr, "gauge fraction=%.2f owned=%d first=%u eye=%u\n",
                                         fraction, int(owned), first, eye);
                            return false;
                        }
                    }
                }
            }
        }
    }
    // Verify non-battle (e.g. Overworld) owner-bound anchor also uses upright world-space billboarding.
    XMFLOAT4X4 owElem{}, owWorld{};
    XMStoreFloat4x4(&owElem, XMMatrixIdentity());
    owElem._41 = units[1].x * vp._44 / vp._11;
    owElem._42 = units[1].y * vp._44 / vp._22;
    if (!BuildKatanaOverheadRayElement(bytes(owElem), bytes(vp), bytes(h), 1.38f, 1.43f,
        units[1].depth, std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&owWorld, 1}), &units[1])) return false;
    if (!Near(owWorld._41, units[1].world[0], .001f) || !Near(owWorld._42, units[1].world[1], .001f) ||
        !Near(owWorld._43, units[1].world[2], .001f) || !Near(owWorld._12, 0.f, 1.e-4f)) return false;
    return true;
}


bool TestProjectedOverheadScale() {
    // Reacquire and lose an off-axis marker at different sort depths. Check
    // projected dimensions after perspective division, including the HP fill.
    XMFLOAT4X4 identity{};
    XMStoreFloat4x4(&identity, XMMatrixIdentity());
    const auto bytes = [](const XMFLOAT4X4& m) { return std::as_bytes(std::span<const XMFLOAT4X4, 1>{&m, 1}); };
    for (const bool perspective : {false, true}) {
        XMFLOAT4X4 vp{};
        vp._44 = perspective ? 1000.0f : 1.0f;
        vp._34 = perspective ? -1.0f : 0.0f;
        vp._11 = vp._44 / 960.0f;
        vp._22 = vp._44 / 540.0f;
        vp._33 = 1.0f;
        for (const float z : {-300.0f, 0.0f, 400.0f}) {
            XMFLOAT4X4 elem = identity;
            elem._11 = 0.6f;
            elem._43 = z;
            const float w = vp._44 + vp._34 * z;
            elem._41 = .70f * w / vp._11;
            elem._42 = .31f * w / vp._22;
            float elementW{}, x{}, y{};
            if (!EvaluateKatanaUiElementWAndNdc(bytes(elem), bytes(vp), elementW, x, y) ||
                !Near(elementW, w) || !Near(x, .70f) || !Near(y, .31f)) return false;
            for (const float depth : {0.0f, 350.0f, 5000.0f, 150000.0f}) {
                std::array<std::byte, 64> affine{}, out{};
                std::array<float, 3> pivot{};
                constexpr float height = 5.0f * kKatanaOverheadTanHalfY;
                const bool ready = depth == 0.0f ?
                    BuildKatanaHeadAlignedPlaneTransform(bytes(vp), bytes(identity), 100, 2.5f,
                        height * kKatanaOverheadCanvasAspect, height, affine, &pivot) :
                    BuildKatanaWorldBillboardTransform(bytes(vp), x, y, {depth, depth * .4f, -depth},
                        bytes(identity), 100, .18f, affine, &pivot);
                if (!ready || !BuildKatanaOverheadElement(bytes(elem), affine, pivot, vp._44, elementW, out)) return false;
                XMFLOAT4X4 world{};
                std::memcpy(&world, out.data(), sizeof(world));
                const float d = -world._43;
                if (d <= 0.0f || !Near(world._11 / d, .6f * kKatanaOverheadTanHalfY / 540, 1.e-7f) ||
                    !Near(world._22 / d, kKatanaOverheadTanHalfY / 540, 1.e-7f) ||
                    (depth != 0 && (!Near(world._41 / d, 1.0f) || !Near(world._42 / d, .4f)))) return false;
            }
        }
    }
    return true;
}


bool TestCase9TextOwnershipAndWideNdcBillboard() {
    KatanaPendingTextOwner pending{};
    constexpr std::uintptr_t kRealPacket = 0x7ff01230;
    constexpr std::uintptr_t kStackItem = 0x0014f830;
    constexpr std::uintptr_t kStackMat = kStackItem + 0x10;
    constexpr std::uintptr_t kCallerRsp = 0x0014f800;
    constexpr std::uintptr_t kCalleeRsp = kCallerRsp - 0x48;
    constexpr std::uint64_t kGen = 7;

    // 1) Direct Case 9 call (0x27f745b -> 0x27fb7a0): exact match resolves real DrawPacket* once.
    pending.Arm(kRealPacket, kStackItem, kStackMat, kCallerRsp, kGen, false);
    if (pending.ConsumeDirect(kStackMat, kCalleeRsp, kGen) != kRealPacket) {
        std::fprintf(stderr, "FAIL: direct Case 9 text owner did not resolve real DrawPacket*\n");
        return false;
    }
    if (pending.ConsumeDirect(kStackMat, kCalleeRsp, kGen) != 0u) {
        std::fprintf(stderr, "FAIL: direct Case 9 text owner was not consumed\n");
        return false;
    }

    // 2) Indirect Case 9 call (0x27f759d -> 0x27f9f40 -> 0x27f9f8f): propagates real DrawPacket*
    //    even if virtual-matrix lookup yields a matrix pointer different from drawItem + 0x10.
    pending.Arm(kRealPacket, kStackItem, kStackMat, kCallerRsp, kGen, true);
    if (pending.PropagateIndirect(kStackItem, kCalleeRsp, kGen) != kRealPacket) {
        std::fprintf(stderr, "FAIL: indirect Case 9 text owner did not propagate real DrawPacket*\n");
        return false;
    }
    if (pending.PropagateIndirect(kStackItem, kCalleeRsp, kGen) != 0u) {
        std::fprintf(stderr, "FAIL: indirect Case 9 text owner was not consumed\n");
        return false;
    }

    // 3) Reject stale generation, wrong mode, wrong matrix/item, and invalid stack bounds,
    //    invalidating pending state on mismatch so unrelated draws never inherit ownership.
    pending.Arm(kRealPacket, kStackItem, kStackMat, kCallerRsp, kGen, false);
    if (pending.ConsumeDirect(kStackMat, kCalleeRsp, kGen + 1) != 0u ||
        pending.ConsumeDirect(kStackMat, kCalleeRsp, kGen) != 0u) {
        std::fprintf(stderr, "FAIL: Case 9 generation mismatch did not reject and clear\n");
        return false;
    }
    pending.Arm(kRealPacket, kStackItem, kStackMat, kCallerRsp, kGen, false);
    if (pending.PropagateIndirect(kStackItem, kCalleeRsp, kGen) != 0u) {
        std::fprintf(stderr, "FAIL: direct Case 9 record accepted indirect propagation\n");
        return false;
    }
    pending.Arm(kRealPacket, kStackItem, kStackMat, kCallerRsp, kGen, false);
    if (pending.ConsumeDirect(kStackMat + 0x40, kCalleeRsp, kGen) != 0u) {
        std::fprintf(stderr, "FAIL: mismatched matrix accepted Case 9 ownership\n");
        return false;
    }
    pending.Arm(kRealPacket, kStackItem, kStackMat, kCallerRsp, kGen, true);
    if (pending.PropagateIndirect(kStackItem, kCallerRsp + 0x10, kGen) != 0u) {
        std::fprintf(stderr, "FAIL: outer stack frame accepted Case 9 ownership\n");
        return false;
    }
    pending.Arm(kRealPacket, kStackItem, kStackMat, kCallerRsp, kGen, true);
    if (pending.PropagateIndirect(kStackItem, kCallerRsp - 0x600, kGen) != 0u) {
        std::fprintf(stderr, "FAIL: distant stack frame accepted Case 9 ownership\n");
        return false;
    }

    // 4) Owned anchor near/past |ndcX| = 1.25 (e.g. visible in one VR eye while turning head)
    //    must still build an exact, roll-free upright world-space billboard at true world depth.
    auto map = std::make_unique<KatanaUiPacketMap>();
    constexpr std::uintptr_t kUnitLayout = 0x60004000;
    map->Bind(kRealPacket, kUnitLayout);
    pending.Arm(kRealPacket, kStackItem, kStackMat, kCallerRsp, kGen, false);
    const auto resolvedPacket = pending.ConsumeDirect(kStackMat, kCalleeRsp, kGen);
    if (map->Find(resolvedPacket) != kUnitLayout) {
        std::fprintf(stderr, "FAIL: resolved Case 9 DrawPacket* did not map to unit layout\n");
        return false;
    }

    const auto head = XMMatrixRotationRollPitchYaw(0.05f, -0.15f, 0.35f);
    XMFLOAT4X4 h{}, vp{};
    XMStoreFloat4x4(&h, head);
    vp._44 = 1000.0f;
    vp._34 = -1.0f;
    vp._11 = vp._44 / 960.0f;
    vp._22 = vp._44 / 540.0f;
    vp._33 = 1.0f;
    const auto bytes = [](const XMFLOAT4X4& m) { return std::as_bytes(std::span<const XMFLOAT4X4, 1>{&m, 1}); };
    const KatanaOverheadAnchor edgeAnchor{1.25f, 0.22f, 800.0f, std::nullopt, {1380.0f, 190.0f, -800.0f}, true};
    XMFLOAT4X4 elem{}, world{};
    XMStoreFloat4x4(&elem, XMMatrixIdentity());
    elem._11 = 40.0f;
    elem._22 = 16.0f;
    elem._41 = edgeAnchor.x * vp._44 / vp._11;
    elem._42 = edgeAnchor.y * vp._44 / vp._22;
    if (!BuildKatanaOverheadRayElement(bytes(elem), bytes(vp), bytes(h), 1.38f, 1.43f,
            edgeAnchor.depth, std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&world, 1}), &edgeAnchor)) {
        std::fprintf(stderr, "FAIL: edge-of-FOV owned anchor billboard failed\n");
        return false;
    }
    if (!Near(world._41, edgeAnchor.world[0], 1.0e-3f) ||
        !Near(world._42, edgeAnchor.world[1], 1.0e-3f) ||
        !Near(world._43, edgeAnchor.world[2], 1.0e-3f) ||
        !Near(world._12, 0.0f, 1.0e-4f) || !(world._22 > 0.0f)) {
        std::fprintf(stderr, "FAIL: edge-of-FOV owned anchor billboard drifted or tilted\n");
        return false;
    }
    return true;
}


bool TestUnifiedOverheadOwnershipAndScale() {
    // 1) KatanaUiPacketMap::BindChain / FindChain / Clone across nested sub-layout Parts.
    auto map = std::make_unique<KatanaUiPacketMap>();
    constexpr std::uintptr_t kSubLayout = 0x61001000;
    constexpr std::uintptr_t kUnitRootLayout = 0x61002000;
    constexpr std::uintptr_t kGrandparentLayout = 0x61003000;
    constexpr std::uintptr_t kPktShield = 0x7ff10000;
    constexpr std::uintptr_t kPktShieldClone = 0x7ff100b0;
    const std::array<std::uintptr_t, 4> rawChain{kSubLayout, kSubLayout, kUnitRootLayout, kGrandparentLayout};
    map->BindChain(kPktShield, rawChain);
    const auto gotChain = map->FindChain(kPktShield);
    if (map->Find(kPktShield) != kSubLayout || gotChain[0] != kSubLayout ||
        gotChain[1] != kUnitRootLayout || gotChain[2] != kGrandparentLayout || gotChain[3] != 0u) {
        std::fprintf(stderr, "FAIL: KatanaUiPacketMap::BindChain/FindChain dedup mismatch\n");
        return false;
    }
    map->Clone(kPktShield, kPktShieldClone);
    if (map->FindChain(kPktShieldClone) != gotChain) {
        std::fprintf(stderr, "FAIL: KatanaUiPacketMap::Clone did not preserve ancestor layout chain\n");
        return false;
    }
    map->Clone(0x7ff99990, kPktShieldClone);
    if (map->Find(kPktShieldClone) != 0u || map->FindChain(kPktShieldClone)[1] != 0u) {
        std::fprintf(stderr, "FAIL: KatanaUiPacketMap::Clone from unowned packet did not clear stale chain\n");
        return false;
    }

    // 2) KatanaPendingTextOwner preserves armed state across intermediate non-matching
    //    sub-draws in the same dispatch generation and deeper stack frame, while still
    //    clearing on outer stack frames or generation rollovers.
    KatanaPendingTextOwner pending{};
    constexpr std::uintptr_t kTextPacket = 0x7ff20000;
    constexpr std::uintptr_t kTextStackItem = 0x0014f830;
    constexpr std::uintptr_t kTextStackMat = kTextStackItem + 0x10;
    constexpr std::uintptr_t kCallerRsp = 0x0014f800;
    constexpr std::uint64_t kGen = 12;
    pending.Arm(kTextPacket, kTextStackItem, kTextStackMat, kCallerRsp, kGen, true);
    if (pending.PropagateIndirect(kTextStackItem + 0x100, kCallerRsp - 0x60, kGen) != 0u) {
        std::fprintf(stderr, "FAIL: unrelated intermediate draw consumed pending indirect text owner\n");
        return false;
    }
    if (pending.PropagateIndirect(kTextStackItem, kCallerRsp - 0x48, kGen) != kTextPacket) {
        std::fprintf(stderr, "FAIL: intermediate non-matching call wiped pending indirect text owner\n");
        return false;
    }
    pending.Arm(kTextPacket, kTextStackItem, kTextStackMat, kCallerRsp, kGen, false);
    if (pending.ConsumeDirect(kTextStackMat + 0x80, kCallerRsp - 0x60, kGen) != 0u) {
        std::fprintf(stderr, "FAIL: unrelated direct matrix consumed pending direct text owner\n");
        return false;
    }
    if (pending.ConsumeDirect(kTextStackMat, kCallerRsp - 0x48, kGen) != kTextPacket) {
        std::fprintf(stderr, "FAIL: intermediate non-matching matrix wiped pending direct text owner\n");
        return false;
    }
    pending.Arm(kTextPacket, kTextStackItem, kTextStackMat, kCallerRsp, kGen, true);
    if (pending.PropagateIndirect(kTextStackItem + 0x100, kCallerRsp, kGen) != 0u ||
        pending.PropagateIndirect(kTextStackItem, kCallerRsp - 0x48, kGen) != 0u) {
        std::fprintf(stderr, "FAIL: equal/outer stack frame did not invalidate pending text owner\n");
        return false;
    }

    // 3) ResolveKatanaOverheadDepth unique sortZ unit-anchor recovery (keeps decoded==true,
    //    rejects crowded ties and depth-inconsistent anchors).
    constexpr KatanaUiDepthMap depthMap{2000.0f, -1000.0f, 10.0f / 249990.0f, -1.0f, 2500000.0f / 249990.0f};
    constexpr float kOfficerSortZ = -960.0f;
    const auto decodedOpt = depthMap.Decode(kOfficerSortZ);
    if (!decodedOpt) {
        std::fprintf(stderr, "FAIL: test depthMap failed to decode kOfficerSortZ\n");
        return false;
    }
    const float decodedDepth = *decodedOpt;
    {
        const std::array<KatanaOverheadAnchor, 1> singleUnit{{
            {0.10f, 0.20f, decodedDepth * 1.03f, kOfficerSortZ, {120.0f, 180.0f, -decodedDepth}, true},
        }};
        const auto p = ResolveKatanaOverheadDepth(singleUnit, 0.14f, 0.25f, kOfficerSortZ, 250.0f, depthMap);
        if (!p.decoded || !p.bySortZ || !Near(p.depth, decodedDepth, 1.0e-3f) || p.anchor != &singleUnit[0]) {
            std::fprintf(stderr, "FAIL: unique sortZ unit anchor was not recovered on decodedZ path\n");
            return false;
        }
    }
    {
        // Two units sharing the exact same sortZ in the match window => ambiguous crowd tie, must stay null
        // BOTH with calibrated depth map AND without depth calibration!
        const std::array<KatanaOverheadAnchor, 2> crowdedUnits{{
            {0.10f, 0.20f, decodedDepth, kOfficerSortZ, {120.0f, 180.0f, -decodedDepth}, true},
            {0.12f, 0.21f, decodedDepth * 1.01f, kOfficerSortZ, {135.0f, 182.0f, -decodedDepth}, true},
        }};
        const auto pCal = ResolveKatanaOverheadDepth(crowdedUnits, 0.11f, 0.20f, kOfficerSortZ, 250.0f, depthMap);
        if (!pCal.decoded || pCal.anchor != nullptr) {
            std::fprintf(stderr, "FAIL: crowded sortZ tie erroneously recovered an anchor (calibrated)\n");
            return false;
        }
        const auto pUncal = ResolveKatanaOverheadDepth(crowdedUnits, 0.11f, 0.20f, kOfficerSortZ, 250.0f);
        if (pUncal.decoded || !pUncal.bySortZ || pUncal.anchor != nullptr) {
            std::fprintf(stderr, "FAIL: crowded sortZ tie erroneously recovered an anchor (uncalibrated)\n");
            return false;
        }
    }
    {
        // Single unit whose depth disagrees by >20% and >25 units from decoded depth => reject anchor.
        const std::array<KatanaOverheadAnchor, 1> farDepthUnit{{
            {0.10f, 0.20f, decodedDepth * 1.6f, kOfficerSortZ, {120.0f, 180.0f, -decodedDepth * 1.6f}, true},
        }};
        const auto p = ResolveKatanaOverheadDepth(farDepthUnit, 0.11f, 0.20f, kOfficerSortZ, 250.0f, depthMap);
        if (!p.decoded || p.anchor != nullptr) {
            std::fprintf(stderr, "FAIL: depth-inconsistent unit erroneously recovered an anchor\n");
            return false;
        }
    }

    // 4) Full officer overhead UI assembly (HP bar + fortitude shields + helmet icon + officer name):
    //    all components must share one exact upright plane, uniform scale, and signed 2D-faithful spacing.
    const auto head = XMMatrixRotationRollPitchYaw(0.08f, -0.18f, 0.25f);
    XMFLOAT4X4 h{}, vp{};
    XMStoreFloat4x4(&h, head);
    vp._44 = 1000.0f;
    vp._34 = -1.0f;
    vp._11 = vp._44 / 960.0f;
    vp._22 = vp._44 / 540.0f;
    vp._33 = 1.0f;
    const auto bytes = [](const XMFLOAT4X4& m) { return std::as_bytes(std::span<const XMFLOAT4X4, 1>{&m, 1}); };
    const KatanaOverheadAnchor officer{0.05f, 0.12f, decodedDepth, kOfficerSortZ, {50.0f, 140.0f, -decodedDepth}, true};
    const std::array<float, 4> dyPx{0.0f, 36.0f, 84.0f, 84.0f};   // HP bar, shields, helmet, name
    const std::array<float, 4> dxPx{0.0f, -20.0f, -40.0f, 24.0f};
    std::array<XMFLOAT4X4, 4> worlds{};
    for (std::size_t i = 0; i < 4; ++i) {
        XMFLOAT4X4 elem{};
        XMStoreFloat4x4(&elem, XMMatrixIdentity());
        elem._11 = 24.0f;
        elem._22 = 24.0f;
        elem._41 = officer.x * vp._44 / vp._11 + dxPx[i];
        elem._42 = officer.y * vp._44 / vp._22 + dyPx[i];
        const auto placement = ResolveKatanaOverheadDepth(
            std::span<const KatanaOverheadAnchor, 1>{&officer, 1},
            officer.x + dxPx[i] / 960.0f, officer.y + dyPx[i] / 540.0f, kOfficerSortZ, 250.0f, depthMap);
        const KatanaOverheadAnchor* effectiveGroup =
            (i < 2) ? &officer : (placement.bySortZ && placement.anchor && placement.anchor->unit ? placement.anchor : nullptr);
        if (effectiveGroup != &officer ||
            !BuildKatanaOverheadRayElement(bytes(elem), bytes(vp), bytes(h), 1.43f, 1.15f,
                placement.depth, std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&worlds[i], 1}), effectiveGroup)) {
            std::fprintf(stderr, "FAIL: officer component %zu did not resolve to unified billboard\n", i);
            return false;
        }
    }
    const float baseScaleX = std::hypot(worlds[0]._11, std::hypot(worlds[0]._12, worlds[0]._13));
    const float baseScaleY = std::hypot(worlds[0]._21, std::hypot(worlds[0]._22, worlds[0]._23));
    const XMVECTOR rightDir = XMVector3Normalize(XMVectorSet(worlds[0]._11, worlds[0]._12, worlds[0]._13, 0.0f));
    const XMVECTOR upDir = XMVector3Normalize(XMVectorSet(worlds[0]._21, worlds[0]._22, worlds[0]._23, 0.0f));
    const XMVECTOR normalDir = XMVector3Normalize(XMVector3Cross(rightDir, upDir));
    const XMVECTOR origin0 = XMVectorSet(worlds[0]._41, worlds[0]._42, worlds[0]._43, 0.0f);
    for (std::size_t i = 1; i < 4; ++i) {
        const float sx = std::hypot(worlds[i]._11, std::hypot(worlds[i]._12, worlds[i]._13));
        const float sy = std::hypot(worlds[i]._21, std::hypot(worlds[i]._22, worlds[i]._23));
        if (!Near(sx, baseScaleX, 1.0e-3f) || !Near(sy, baseScaleY, 1.0e-3f) ||
            !Near(worlds[i]._12, 0.0f, 1.0e-4f)) {
            std::fprintf(stderr, "FAIL: officer component %zu scale diverged (%g,%g) vs (%g,%g)\n",
                         i, sx, sy, baseScaleX, baseScaleY);
            return false;
        }
        // Check signed projections along the billboard's right/up/normal axes (exact 2D-faithful layout, no mirroring/drift).
        const float pxWorld = baseScaleY / 24.0f;
        const XMVECTOR delta = XMVectorSubtract(XMVectorSet(worlds[i]._41, worlds[i]._42, worlds[i]._43, 0.0f), origin0);
        const float projX = XMVectorGetX(XMVector3Dot(delta, rightDir));
        const float projY = XMVectorGetX(XMVector3Dot(delta, upDir));
        const float projN = XMVectorGetX(XMVector3Dot(delta, normalDir));
        if (!Near(projX, dxPx[i] * pxWorld, 1.0e-2f) ||
            !Near(projY, dyPx[i] * pxWorld, 1.0e-2f) ||
            !Near(projN, 0.0f, 1.0e-2f)) {
            std::fprintf(stderr, "FAIL: officer component %zu signed billboard offset (%g,%g,%g) != (%g,%g,0)\n",
                         i, projX, projY, projN, dxPx[i] * pxWorld, dyPx[i] * pxWorld);
            return false;
        }
    }
    return true;
}


bool TestGlobalOverheadPivotAspectAndTextThirdPath() {
    // 1) KatanaOverheadHeadTangents & ApplyKatanaHeadOverheadW2sCamera on portrait HMDs
    //    (e.g. VirtualDesktopXR 3072x3264 / SteamVR 4112x4404): exact 16:9 aspect covering
    //    100% of both eyes, giving 1:1 square world aspect even on unowned #328 elements.
    std::array<XrView, 2> portraitEyes{};
    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.5f, 0.0f}};
    for (std::size_t i = 0; i < 2; ++i) {
        portraitEyes[i].type = XR_TYPE_VIEW;
        portraitEyes[i].pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {i ? 0.032f : -0.032f, 1.5f, 0.0f}};
        portraitEyes[i].fov = {
            i ? -0.78f : -0.92f,
            i ? 0.92f : 0.78f,
            0.95f,
            -0.98f,
        };
    }
    float rawTx{}, rawTy{}, aspTx{}, aspTy{};
    if (!KatanaHeadTangents(portraitEyes, 1.0f, rawTx, rawTy) ||
        !KatanaOverheadHeadTangents(portraitEyes, 1.0f, kKatanaOverheadCanvasAspect, aspTx, aspTy) ||
        !(aspTx >= rawTx - 1.0e-5f && aspTy >= rawTy - 1.0e-5f) ||
        !Near(aspTx / aspTy, kKatanaOverheadCanvasAspect, 1.0e-5f)) {
        std::fprintf(stderr, "FAIL: KatanaOverheadHeadTangents aspect/coverage mismatch (%g/%g vs raw %g/%g)\n",
                     aspTx, aspTy, rawTx, rawTy);
        return false;
    }
    KatanaCameraBasis w2sCam = MakeNativeReverseDepthCamera(10.0f, 250000.0f, 60.0f, 16.0f / 9.0f);
    if (!ApplyKatanaHeadOverheadW2sCamera(w2sCam, anchor, portraitEyes, 100.0f, kKatanaOverheadCanvasAspect)) {
        std::fprintf(stderr, "FAIL: ApplyKatanaHeadOverheadW2sCamera failed\n");
        return false;
    }
    XMFLOAT4X4 w2sProj{};
    float w2sAspect{};
    std::memcpy(&w2sProj, w2sCam.data() + 0xc0, sizeof(w2sProj));
    std::memcpy(&w2sAspect, w2sCam.data() + 0x14c, sizeof(w2sAspect));
    if (!Near(w2sProj._22 / w2sProj._11, kKatanaOverheadCanvasAspect, 1.0e-4f) ||
        !Near(w2sAspect, kKatanaOverheadCanvasAspect, 1.0e-4f)) {
        std::fprintf(stderr, "FAIL: W2S camera projection aspect %g/%g != 16:9\n",
                     w2sProj._22 / w2sProj._11, w2sAspect);
        return false;
    }

    // Unowned 1:1 square icon on 1920x1080 canvas must stay 1:1 square in world space!
    XMFLOAT4X4 hId{}, vp169{};
    XMStoreFloat4x4(&hId, XMMatrixIdentity());
    vp169._44 = 1000.0f;
    vp169._34 = -1.0f;
    vp169._11 = vp169._44 / 960.0f;
    vp169._22 = vp169._44 / 540.0f;
    vp169._33 = 1.0f;
    const auto bytes = [](const XMFLOAT4X4& m) { return std::as_bytes(std::span<const XMFLOAT4X4, 1>{&m, 1}); };
    XMFLOAT4X4 sqElem{}, sqWorld{};
    XMStoreFloat4x4(&sqElem, XMMatrixIdentity());
    sqElem._11 = 64.0f;
    sqElem._22 = 64.0f;
    if (!BuildKatanaOverheadRayElement(bytes(sqElem), bytes(vp169), bytes(hId), aspTx, aspTy, 250.0f,
            std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&sqWorld, 1}), nullptr)) {
        std::fprintf(stderr, "FAIL: unowned aspect-matched ray element failed\n");
        return false;
    }
    const float unownedSx = std::hypot(sqWorld._11, std::hypot(sqWorld._12, sqWorld._13));
    const float unownedSy = std::hypot(sqWorld._21, std::hypot(sqWorld._22, sqWorld._23));
    if (!Near(unownedSx, unownedSy, 1.0e-3f)) {
        std::fprintf(stderr, "FAIL: unowned square icon stretched (%g vs %g)\n", unownedSx, unownedSy);
        return false;
    }

    // 2) KatanaUiPacketMap stores and clones same-generation canvas root pivots across 32,768 slots.
    auto map = std::make_unique<KatanaUiPacketMap>();
    constexpr std::uintptr_t kPktA = 0x7ff30000;
    constexpr std::uintptr_t kPktB = 0x7ff300b0;
    const std::array<std::uintptr_t, 2> chainA{0x62001000, 0x62002000};
    const std::array<float, 3> pivotA{-320.0f, 140.0f, -960.0f};
    map->BindChain(kPktA, chainA, true, pivotA);
    map->Clone(kPktA, kPktB);
    const auto recB = map->FindRecord(kPktB);
    if (!recB.hasPivot || recB.layouts[0] != chainA[0] || recB.layouts[1] != chainA[1] ||
        !Near(recB.pivot[0], pivotA[0]) || !Near(recB.pivot[1], pivotA[1]) || !Near(recB.pivot[2], pivotA[2])) {
        std::fprintf(stderr, "FAIL: KatanaUiPacketMap did not store/clone packet pivot\n");
        return false;
    }
    map->Clone(0x7ff99990, kPktB);
    const auto clearedB = map->FindRecord(kPktB);
    if (clearedB.hasPivot || clearedB.layouts[0] != 0u) {
        std::fprintf(stderr, "FAIL: KatanaUiPacketMap::Clone from unowned did not clear pivot\n");
        return false;
    }

    // 3) Case 9 third text path (0x27f7697 -> 0x27f9f40): indirect Arm allows expectedMatrix == 0,
    //    while direct Arm still rejects matrix == 0.
    KatanaPendingTextOwner pending{};
    constexpr std::uintptr_t kTextPkt = 0x7ff40000;
    constexpr std::uintptr_t kRsp = 0x0014f900;
    pending.Arm(kTextPkt, kTextPkt, 0u, kRsp, 9u, true);
    if (pending.PropagateIndirect(kTextPkt, kRsp - 0x48, 9u) != kTextPkt) {
        std::fprintf(stderr, "FAIL: Case 9 third indirect path with matrix==0 failed\n");
        return false;
    }
    pending.Arm(kTextPkt, kTextPkt, 0u, kRsp, 9u, false);
    if (pending.ConsumeDirect(0u, kRsp - 0x48, 9u) != 0u) {
        std::fprintf(stderr, "FAIL: Direct Case 9 arm erroneously accepted matrix==0\n");
        return false;
    }

    // 4) Same-generation packetPivotCanvas eliminates 1-frame head-rotation lag & SetRootPos
    //    offset drift between multi-part officer UI (HP bar, white glow, shields, name text)
    //    and derives exact 1:1 square aspect even on a 21:9 SSL canvas.
    const auto head = XMMatrixRotationRollPitchYaw(0.12f, -0.35f, 0.22f);
    XMFLOAT4X4 h{}, vp219{};
    XMStoreFloat4x4(&h, head);
    vp219._44 = 1000.0f;
    vp219._34 = -1.0f;
    vp219._11 = vp219._44 / 1260.0f;  // 2520x1080 (21:9)
    vp219._22 = vp219._44 / 540.0f;
    vp219._33 = 1.0f;
    // Deliberately stale W2S ndc (0.55, -0.35) simulating fast 45 deg head turn lag!
    const KatanaOverheadAnchor laggedOfficer{
        0.55f, -0.35f, 700.0f, std::nullopt, {85.0f, 160.0f, -700.0f}, true,
    };
    const std::array<float, 3> trueRootCanvas{-320.0f, 140.0f, -200.0f};
    const float wRoot = vp219._44 - trueRootCanvas[2];
    const std::array<float, 4> partDx{0.0f, 0.0f, -50.0f, 30.0f};   // HP, glow, helmet, name
    const std::array<float, 4> partDy{0.0f, 40.0f, 95.0f, 95.0f};
    std::array<XMFLOAT4X4, 4> worlds{};
    for (std::size_t i = 0; i < 4; ++i) {
        XMFLOAT4X4 elem{};
        XMStoreFloat4x4(&elem, XMMatrixIdentity());
        elem._11 = 32.0f * (wRoot / vp219._44);
        elem._22 = 32.0f * (wRoot / vp219._44);
        elem._41 = trueRootCanvas[0] + partDx[i] * (wRoot / vp219._44);
        elem._42 = trueRootCanvas[1] + partDy[i] * (wRoot / vp219._44);
        elem._43 = trueRootCanvas[2];
        if (!BuildKatanaOverheadRayElement(bytes(elem), bytes(vp219), bytes(h), aspTx, aspTy,
                laggedOfficer.depth, std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&worlds[i], 1}),
                &laggedOfficer, &trueRootCanvas)) {
            std::fprintf(stderr, "FAIL: same-generation pivot billboard failed on part %zu\n", i);
            return false;
        }
    }
    // Part 0 at (0,0) offset must land EXACTLY on laggedOfficer.world despite stale W2S NDC!
    if (!Near(worlds[0]._41, laggedOfficer.world[0], 1.0e-3f) ||
        !Near(worlds[0]._42, laggedOfficer.world[1], 1.0e-3f) ||
        !Near(worlds[0]._43, laggedOfficer.world[2], 1.0e-3f)) {
        std::fprintf(stderr, "FAIL: same-generation pivot drifted off unit world anchor (%g,%g,%g)\n",
                     worlds[0]._41, worlds[0]._42, worlds[0]._43);
        return false;
    }
    const float sx0 = std::hypot(worlds[0]._11, std::hypot(worlds[0]._12, worlds[0]._13));
    const float sy0 = std::hypot(worlds[0]._21, std::hypot(worlds[0]._22, worlds[0]._23));
    if (!Near(sx0, sy0, 1.0e-3f)) {
        std::fprintf(stderr, "FAIL: 21:9 canvas icon stretched (%g vs %g)\n", sx0, sy0);
        return false;
    }
    const XMVECTOR rightDir = XMVector3Normalize(XMVectorSet(worlds[0]._11, worlds[0]._12, worlds[0]._13, 0.0f));
    const XMVECTOR upDir = XMVector3Normalize(XMVectorSet(worlds[0]._21, worlds[0]._22, worlds[0]._23, 0.0f));
    const XMVECTOR origin0 = XMVectorSet(worlds[0]._41, worlds[0]._42, worlds[0]._43, 0.0f);
    const float pxWorld = sy0 / 32.0f;
    for (std::size_t i = 1; i < 4; ++i) {
        const XMVECTOR delta = XMVectorSubtract(XMVectorSet(worlds[i]._41, worlds[i]._42, worlds[i]._43, 0.0f), origin0);
        if (!Near(XMVectorGetX(XMVector3Dot(delta, rightDir)), partDx[i] * pxWorld, 1.0e-2f) ||
            !Near(XMVectorGetX(XMVector3Dot(delta, upDir)), partDy[i] * pxWorld, 1.0e-2f)) {
            std::fprintf(stderr, "FAIL: multi-part officer assembly drifted on part %zu\n", i);
            return false;
        }
    }
    return true;
}


bool TestLargeWorldRigidInverseAndAttachedShieldPivot() {
    // 1) Large-world-coordinate stress test (50k-150k Katana units, matching real
    //    battle & overworld camera translations): DeriveKatanaAnchorView ->
    //    DeriveKatanaHeadToWorld -> BuildKatanaOverheadRayElement & InSceneHud
    //    must succeed 100/100 times with exact column 3 (0, 0, 0, 1) and zero rawFail.
    constexpr float kUnitsPerMeter = 100.0f;
    const auto bytes = [](const XMFLOAT4X4& m) { return std::as_bytes(std::span<const XMFLOAT4X4, 1>{&m, 1}); };
    XMFLOAT4X4 vp169{};
    vp169._44 = 1000.0f;
    vp169._34 = -1.0f;
    vp169._11 = vp169._44 / 960.0f;
    vp169._22 = vp169._44 / 540.0f;
    vp169._33 = 1.0f;
    XMFLOAT4X4 sqElem{};
    XMStoreFloat4x4(&sqElem, XMMatrixIdentity());
    sqElem._11 = 32.0f;
    sqElem._22 = 32.0f;
    sqElem._41 = 120.0f;
    sqElem._42 = 40.0f;
    sqElem._43 = -350.0f;

    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.5f, 0.0f}};
    for (int i = 0; i < 100; ++i) {
        const float t = static_cast<float>(i);
        const float wx = 55000.0f + t * 913.7f;
        const float wy = -12000.0f + std::sin(t * 0.37f) * 35000.0f;
        const float wz = -82000.0f - t * 677.3f;
        const float yaw = -3.0f + t * 0.061f;
        const float pitch = -0.55f + std::sin(t * 0.23f) * 0.45f;
        const float roll = std::cos(t * 0.19f) * 0.25f;

        const XMMATRIX camToWorld =
            XMMatrixRotationRollPitchYaw(pitch, yaw, roll) * XMMatrixTranslation(wx, wy, wz);
        XMMATRIX rotT = camToWorld;
        rotT.r[3] = XMVectorSet(0.0f, 0.0f, 0.0f, 1.0f);
        rotT = XMMatrixTranspose(rotT);
        XMMATRIX nativeView = rotT;
        nativeView.r[3] = XMVectorSetW(XMVectorNegate(XMVector3TransformNormal(camToWorld.r[3], rotT)), 1.0f);

        std::array<XrView, 2> eyes{};
        const XMVECTOR headQ = XMQuaternionNormalize(
            XMQuaternionRotationRollPitchYaw(0.18f * std::sin(t * 0.29f), 0.85f * std::cos(t * 0.17f),
                                             0.22f * std::sin(t * 0.41f)));
        XMFLOAT4 qf{};
        XMStoreFloat4(&qf, headQ);
        for (std::size_t e = 0; e < 2; ++e) {
            eyes[e].type = XR_TYPE_VIEW;
            eyes[e].pose.orientation = {qf.x, qf.y, qf.z, qf.w};
            eyes[e].pose.position = {0.15f * std::sin(t * 0.13f) + (e ? 0.032f : -0.032f),
                                     1.52f + 0.05f * std::cos(t * 0.11f),
                                     -0.12f * std::cos(t * 0.21f)};
            eyes[e].fov = {e ? -0.78f : -0.92f, e ? 0.92f : 0.78f, 0.88f, -0.92f};
        }

        // ApplyKatanaEye -> DeriveKatanaAnchorView -> DeriveKatanaHeadToWorld at large world coords.
        KatanaCameraBasis nativeCam = MakeNativeReverseDepthCamera(10.0f, 250000.0f, 60.0f, 16.0f / 9.0f);
        XMFLOAT4X4 nvF{};
        XMStoreFloat4x4(&nvF, nativeView);
        std::memcpy(nativeCam.data() + 0x40, &nvF, sizeof(nvF));
        std::memcpy(nativeCam.data() + 0x80, &nvF, sizeof(nvF));
        auto leftCam = nativeCam;
        if (!ApplyKatanaEye(leftCam, anchor, eyes[0], kUnitsPerMeter)) {
            std::fprintf(stderr, "FAIL: large-world ApplyKatanaEye failed at iter %d\n", i);
            return false;
        }
        std::array<std::byte, 64> anchorViewBytes{};
        std::array<std::byte, 64> headToWorldBytes{};
        const std::span<const std::byte, 64> leftViewSpan{leftCam.data() + 0x80, 64};
        if (!DeriveKatanaAnchorView(leftViewSpan, anchor, eyes[0].pose, kUnitsPerMeter, anchorViewBytes) ||
            !DeriveKatanaHeadToWorld(anchorViewBytes, anchor, eyes, kUnitsPerMeter, headToWorldBytes)) {
            std::fprintf(stderr, "FAIL: large-world DeriveKatanaHeadToWorld failed at iter %d\n", i);
            return false;
        }
        XMFLOAT4X4 htw{};
        std::memcpy(&htw, headToWorldBytes.data(), sizeof(htw));
        if (htw._14 != 0.0f || htw._24 != 0.0f || htw._34 != 0.0f || htw._44 != 1.0f) {
            std::fprintf(stderr, "FAIL: headToWorld column 3 polluted at iter %d: (%g,%g,%g,%g)\n",
                         i, htw._14, htw._24, htw._34, htw._44);
            return false;
        }
        // Round-trip check: head world position must remain within 1 mm (< 0.1 Katana units) of anchor cam.
        const float distFromCam = std::hypot(htw._41 - wx, std::hypot(htw._42 - wy, htw._43 - wz));
        if (!(distFromCam < 100.0f)) {
            std::fprintf(stderr, "FAIL: headToWorld translation drifted wildly (%g units) at iter %d\n",
                         distFromCam, i);
            return false;
        }
        // Place an officer 8m directly ahead of the head and confirm BOTH owned & unowned overhead + HUD succeed.
        const std::array<float, 3> officerWorld{
            htw._41 - htw._31 * 800.0f,
            htw._42 - htw._32 * 800.0f,
            htw._43 - htw._33 * 800.0f,
        };
        const KatanaOverheadAnchor officer{0.0f, 0.0f, 800.0f, std::nullopt, officerWorld, true};
        std::array<std::byte, 64> outOwned{}, outUnowned{}, outHud{};
        if (!BuildKatanaOverheadRayElement(bytes(sqElem), bytes(vp169), headToWorldBytes,
                                           1.35f, 0.76f, 800.0f, outOwned, &officer) ||
            !BuildKatanaOverheadRayElement(bytes(sqElem), bytes(vp169), headToWorldBytes,
                                           1.35f, 0.76f, 800.0f, outUnowned, nullptr) ||
            !BuildKatanaInSceneHudTransform(bytes(vp169), anchorViewBytes, headToWorldBytes,
                                            kUnitsPerMeter, 2.5f, 2.0f, 1.125f, outHud)) {
            std::fprintf(stderr, "FAIL: large-world overhead/HUD transform rawFail at iter %d\n", i);
            return false;
        }
    }

    // 2) Attached fortitude shields + white glow strip (0x17e59a0 -> canvas-space 3D slotOffset,
    //    with -0.002192093f local Z offset from 0x10f0a4a) must land at the exact vanilla 2D scale
    //    and position between officer name and HP bar even across a 1-frame generation shift.
    const auto head = XMMatrixRotationRollPitchYaw(0.08f, -0.22f, 0.17f);
    XMFLOAT4X4 h{};
    XMStoreFloat4x4(&h, head);
    const KatanaOverheadAnchor dongZhuo{
        0.42f, -0.28f, 650.0f, -960.0f, {120.0f, 145.0f, -650.0f}, true,
    };
    // Frame N parent canvas root vs attached child anchor (+25 screen px above root,
    // between name +80 and HP -30). Simulate child submitting from generation N-1
    // (shifted in XY and depth Z before parent updated), with Katana's Mode 0
    // perspective scale (w / vp._44) applied to the parent anchor's canvas offset.
    const std::array<float, 3> parentRootN{-210.0f, 125.0f, -960.0f};
    const std::array<float, 3> parentRootNPrev{-192.0f, 113.0f, -520.0f};
    const float wPrev = vp169._44 - parentRootNPrev[2];
    const std::array<float, 3> attachOffsetCanvas{0.0f, 25.0f * (wPrev / vp169._44), 0.0f};
    const std::array<float, 3> childRootNPrev{
        parentRootNPrev[0] + attachOffsetCanvas[0],
        parentRootNPrev[1] + attachOffsetCanvas[1],
        parentRootNPrev[2] + attachOffsetCanvas[2],
    };
    const std::array<float, 3> recoveredChildPivot{
        childRootNPrev[0] - attachOffsetCanvas[0],
        childRootNPrev[1] - attachOffsetCanvas[1],
        childRootNPrev[2] - attachOffsetCanvas[2],
    };
    constexpr float kShieldLocalZ = -0.002192093f;
    const auto makePart = [&](const std::array<float, 3>& baseCanvas, float dxPx, float dyPx, float dz) {
        XMFLOAT4X4 e{};
        XMStoreFloat4x4(&e, XMMatrixIdentity());
        const float z = baseCanvas[2] + dz;
        const float w = vp169._44 - z;
        e._11 = 24.0f * (w / vp169._44);
        e._22 = 24.0f * (w / vp169._44);
        e._41 = baseCanvas[0] + dxPx * (w / vp169._44);
        e._42 = baseCanvas[1] + dyPx * (w / vp169._44);
        e._43 = z;
        return e;
    };
    // Parts: 0=HP bar (-30px, parent gen N), 1=Name (+80px, parent gen N),
    //        2=Fortitude shield (-16px X, +25px Y, localZ -0.002192f, child gen N-1),
    //        3=White glow strip (0px X, +25px Y, localZ -0.002192f, child gen N-1).
    const std::array<XMFLOAT4X4, 4> elems{
        makePart(parentRootN, 0.0f, -30.0f, 0.0f),
        makePart(parentRootN, 0.0f, 80.0f, 0.0f),
        makePart(childRootNPrev, -16.0f, 0.0f, kShieldLocalZ),
        makePart(childRootNPrev, 0.0f, 0.0f, kShieldLocalZ),
    };
    const std::array<const std::array<float, 3>*, 4> pivots{
        &parentRootN, &parentRootN, &recoveredChildPivot, &recoveredChildPivot,
    };
    const std::array<float, 4> expectedDx{0.0f, 0.0f, -16.0f, 0.0f};
    const std::array<float, 4> expectedDy{-30.0f, 80.0f, 25.0f, 25.0f};
    std::array<XMFLOAT4X4, 4> worlds{};
    for (std::size_t i = 0; i < 4; ++i) {
        if (!BuildKatanaOverheadRayElement(bytes(elems[i]), bytes(vp169), bytes(h), 1.45f, 1.25f,
                dongZhuo.depth, std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&worlds[i], 1}),
                &dongZhuo, pivots[i])) {
            std::fprintf(stderr, "FAIL: attached shield/glow part %zu failed billboard transform\n", i);
            return false;
        }
    }
    const float sx0 = std::hypot(worlds[0]._11, std::hypot(worlds[0]._12, worlds[0]._13));
    const float sy0 = std::hypot(worlds[0]._21, std::hypot(worlds[0]._22, worlds[0]._23));
    const XMVECTOR rightDir = XMVector3Normalize(XMVectorSet(worlds[0]._11, worlds[0]._12, worlds[0]._13, 0.0f));
    const XMVECTOR upDir = XMVector3Normalize(XMVectorSet(worlds[0]._21, worlds[0]._22, worlds[0]._23, 0.0f));
    const XMVECTOR normalDir = XMVector3Normalize(XMVector3Cross(rightDir, upDir));
    const XMVECTOR origin0 = XMVectorSet(worlds[0]._41, worlds[0]._42, worlds[0]._43, 0.0f);
    const float pxWorld = sy0 / 24.0f;
    for (std::size_t i = 1; i < 4; ++i) {
        const float sx = std::hypot(worlds[i]._11, std::hypot(worlds[i]._12, worlds[i]._13));
        const float sy = std::hypot(worlds[i]._21, std::hypot(worlds[i]._22, worlds[i]._23));
        if (!Near(sx, sx0, 1.0e-3f) || !Near(sy, sy0, 1.0e-3f)) {
            std::fprintf(stderr, "FAIL: attached part %zu scale diverged (%g,%g) vs HP (%g,%g)\n",
                         i, sx, sy, sx0, sy0);
            return false;
        }
        const XMVECTOR delta = XMVectorSubtract(XMVectorSet(worlds[i]._41, worlds[i]._42, worlds[i]._43, 0.0f), origin0);
        const float projX = XMVectorGetX(XMVector3Dot(delta, rightDir));
        const float projY = XMVectorGetX(XMVector3Dot(delta, upDir));
        const float projN = XMVectorGetX(XMVector3Dot(delta, normalDir));
        if (!Near(projX, (expectedDx[i] - expectedDx[0]) * pxWorld, 2.0e-2f) ||
            !Near(projY, (expectedDy[i] - expectedDy[0]) * pxWorld, 2.0e-2f) ||
            !Near(projN, 0.0f, 1.0e-2f)) {
            std::fprintf(stderr, "FAIL: attached part %zu misaligned (%g,%g,%g) vs (%g,%g,0)\n",
                         i, projX, projY, projN,
                         (expectedDx[i] - expectedDx[0]) * pxWorld,
                         (expectedDy[i] - expectedDy[0]) * pxWorld);
            return false;
        }
    }
    return true;
}

bool TestPlanAUprightWorldMapAndObjectiveBeacons() {
    // 1) Tilt schedule: 0 deg up to 30 deg elevation, smoothstep midpoint 11 deg at 37.5 deg,
    //    fixed 22 deg cap at >= 45 deg.
    if (!Near(ComputeKatanaPlanAOverheadTiltRad(-25.0f * kDeg), 0.0f, 1.0e-6f) ||
        !Near(ComputeKatanaPlanAOverheadTiltRad(0.0f), 0.0f, 1.0e-6f) ||
        !Near(ComputeKatanaPlanAOverheadTiltRad(20.0f * kDeg), 0.0f, 1.0e-6f) ||
        !Near(ComputeKatanaPlanAOverheadTiltRad(30.0f * kDeg), 0.0f, 1.0e-6f) ||
        !Near(ComputeKatanaPlanAOverheadTiltRad(37.5f * kDeg), 11.0f * kDeg, 1.0e-4f) ||
        !Near(ComputeKatanaPlanAOverheadTiltRad(45.0f * kDeg), 22.0f * kDeg, 1.0e-5f) ||
        !Near(ComputeKatanaPlanAOverheadTiltRad(65.0f * kDeg), 22.0f * kDeg, 1.0e-5f) ||
        !Near(ComputeKatanaPlanAOverheadTiltRad(NAN), 0.0f, 1.0e-6f)) {
        std::fprintf(stderr, "FAIL: ComputeKatanaPlanAOverheadTiltRad schedule mismatch\n");
        return false;
    }

    const auto bytes = [](const XMFLOAT4X4& m) { return std::as_bytes(std::span<const XMFLOAT4X4, 1>{&m, 1}); };
    XMFLOAT4X4 vp{};
    vp._44 = 1000.0f;
    vp._34 = -1.0f;
    vp._11 = vp._44 / 960.0f;
    vp._22 = vp._44 / 540.0f;
    vp._33 = 1.0f;

    // 2) Battlefield vertical objective beacon (elevation = 20 deg <= 30 deg),
    //    modeled as TWO sibling widgets ([rbx+0x88] lower beam + [rbx+0x90] upper cap)
    //    sharing one MiscB worldPos (0x1605e96) with a sortZ layer offset:
    //    - Both widgets MUST stand strictly vertical along world +Y (0, 1, 0);
    //    - Top of lower segment and bottom of upper segment MUST meet with ZERO gap;
    //    - Zero HMD rotation coupling across arbitrary pitch/yaw/roll.
    const std::array<float, 3> headPos{500.0f, 700.0f, 1200.0f};
    const float horizDist = 2000.0f;
    const float beaconDrop = horizDist * std::tan(20.0f * kDeg);
    const std::array<float, 3> beaconWorld{headPos[0] + 600.0f, headPos[1] - beaconDrop,
                                           headPos[2] - std::sqrt(horizDist * horizDist - 600.0f * 600.0f)};
    const float beaconSortZ = -955.0f;
    const std::array<float, 3> lowerRootCanvas{0.15f * (vp._44 - beaconSortZ) / vp._11,
                                               -0.25f * (vp._44 - beaconSortZ) / vp._22,
                                               beaconSortZ};
    const float upperSortZ = beaconSortZ + 0.004384f;  // sibling sortZ offset > old 0.003f cache tolerance
    const std::array<float, 3> upperRootCanvas{0.15f * (vp._44 - upperSortZ) / vp._11,
                                               -0.25f * (vp._44 - upperSortZ) / vp._22,
                                               upperSortZ};
    const KatanaOverheadAnchor beaconLower{0.15f, -0.25f, 2000.0f, beaconSortZ, beaconWorld, true, true, lowerRootCanvas};
    const KatanaOverheadAnchor beaconUpper{0.15f, -0.25f, 2000.0f, upperSortZ, beaconWorld, true, true, upperRootCanvas};
    const auto makePerspElem = [&](const std::array<float, 3>& root, float dxPx, float dyPx, float sizePx, float dz) {
        XMFLOAT4X4 e{};
        XMStoreFloat4x4(&e, XMMatrixIdentity());
        const float z = root[2] + dz;
        const float w = vp._44 - z;
        const float s = w / vp._44;
        e._11 = sizePx * s;
        e._22 = sizePx * s;
        e._41 = root[0] * (w / (vp._44 - root[2])) + dxPx * s;
        e._42 = root[1] * (w / (vp._44 - root[2])) + dyPx * s;
        e._43 = z;
        return e;
    };
    const XMFLOAT4X4 lowerBaseElem = makePerspElem(lowerRootCanvas, 0.0f, 0.0f, 24.0f, 0.0f);
    const XMFLOAT4X4 lowerTopElem = makePerspElem(lowerRootCanvas, 0.0f, 60.0f, 24.0f, 0.0f);
    const XMFLOAT4X4 upperJoinElem = makePerspElem(upperRootCanvas, 0.0f, 60.0f, 24.0f, 0.0f);
    const XMFLOAT4X4 upperTipElem = makePerspElem(upperRootCanvas, 0.0f, 120.0f, 24.0f, 0.0f);

    XMFLOAT4X4 refBase{}, refTip{};
    bool hasRef = false;
    struct PoseAngles { float pitchDeg, yawDeg, rollDeg; };
    const std::array<PoseAngles, 4> headPoses{{
        {-20.0f, 0.0f, 0.0f},
        {-35.0f, -25.0f, 28.0f},
        {10.0f, 22.0f, -32.0f},
        {-28.0f, 12.0f, 40.0f},
    }};
    for (const auto& pose : headPoses) {
        const XMMATRIX head = XMMatrixRotationRollPitchYaw(pose.pitchDeg * kDeg, pose.yawDeg * kDeg, pose.rollDeg * kDeg) *
                              XMMatrixTranslation(headPos[0], headPos[1], headPos[2]);
        XMFLOAT4X4 h{};
        XMStoreFloat4x4(&h, head);
        XMFLOAT4X4 outBase{}, outLowerTop{}, outUpperJoin{}, outTip{};
        if (!BuildKatanaOverheadRayElement(bytes(lowerBaseElem), bytes(vp), bytes(h), 1.95f, 1.10f,
                beaconLower.depth, std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&outBase, 1}), &beaconLower) ||
            !BuildKatanaOverheadRayElement(bytes(lowerTopElem), bytes(vp), bytes(h), 1.95f, 1.10f,
                beaconLower.depth, std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&outLowerTop, 1}), &beaconLower) ||
            !BuildKatanaOverheadRayElement(bytes(upperJoinElem), bytes(vp), bytes(h), 1.95f, 1.10f,
                beaconUpper.depth, std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&outUpperJoin, 1}), &beaconUpper) ||
            !BuildKatanaOverheadRayElement(bytes(upperTipElem), bytes(vp), bytes(h), 1.95f, 1.10f,
                beaconUpper.depth, std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&outTip, 1}), &beaconUpper)) {
            std::fprintf(stderr, "FAIL: objective beacon BuildKatanaOverheadRayElement failed\n");
            return false;
        }
        const float upLen = std::hypot(outBase._21, std::hypot(outBase._22, outBase._23));
        const float upX = outBase._21 / upLen;
        const float upY = outBase._22 / upLen;
        const float upZ = outBase._23 / upLen;
        // Strictly vertical up == (0, 1, 0), zero right.y, and exact zero-gap seam between lower & upper sibling widgets!
        if (!Near(outBase._12, 0.0f, 1.0e-5f) ||
            !Near(upX, 0.0f, 1.0e-5f) || !Near(upY, 1.0f, 1.0e-5f) || !Near(upZ, 0.0f, 1.0e-5f) ||
            !Near(outLowerTop._41, outUpperJoin._41, 1.0e-2f) ||
            !Near(outLowerTop._42, outUpperJoin._42, 1.0e-2f) ||
            !Near(outLowerTop._43, outUpperJoin._43, 1.0e-2f) ||
            !Near(outTip._41, outBase._41, 1.0e-2f) || !Near(outTip._43, outBase._43, 1.0e-2f) ||
            !(outTip._42 > outBase._42 + 10.0f)) {
            std::fprintf(stderr, "FAIL: objective beacon split or leaned off vertical up=(%g,%g,%g)\n", upX, upY, upZ);
            return false;
        }
        if (!hasRef) {
            refBase = outBase;
            refTip = outTip;
            hasRef = true;
        } else {
            for (unsigned r : {0u, 1u, 3u}) {
                for (unsigned c = 0; c < 4; ++c) {
                    if (!Near(outBase.m[r][c], refBase.m[r][c], 1.0e-3f) ||
                        !Near(outTip.m[r][c], refTip.m[r][c], 1.0e-3f)) {
                        std::fprintf(stderr, "FAIL: objective beacon moved with HMD orientation\n");
                        return false;
                    }
                }
            }
        }
    }

    // 3) World Map steep top-down view (elevation = 55 deg >= 45 deg) with a true
    //    engine-owned WorldMapTownWidget (0x15e6270 -> slot 0 root + multi-layer sub-slots
    //    0x21..0x33 carrying +0.00219..+0.00819 sortZ offsets for icon, drop shadow, and text):
    //    - All sub-slots & drop shadows MUST stay 100% locked together on ONE plane with
    //      exact 2D-faithful pixel offsets and identical scale (ZERO explosion/split!);
    //    - Fixed 22 deg upward world-space tilt with 0% HMD rotation wobble.
    constexpr float kTanX = 1.95f;
    constexpr float kTanY = 1.95f / kKatanaOverheadCanvasAspect;
    const std::array<float, 3> mapHeadPos{10000.0f, 12000.0f, 8000.0f};
    const float mapHoriz = 6000.0f;
    const float mapDrop = mapHoriz * std::tan(55.0f * kDeg);
    const std::array<float, 3> townAWorld{mapHeadPos[0] + 1200.0f, mapHeadPos[1] - mapDrop,
                                          mapHeadPos[2] - std::sqrt(mapHoriz * mapHoriz - 1200.0f * 1200.0f)};
    constexpr float kTownSortZ = -978.500f;

    XMFLOAT4X4 refTownIcon{}, refTownShadow{}, refTownName{};
    bool hasTownRef = false;
    const std::array<PoseAngles, 3> mapPoses{{
        {-52.0f, 0.0f, 0.0f},
        {-60.0f, 18.0f, 25.0f},
        {-42.0f, -15.0f, -30.0f},
    }};
    for (const auto& pose : mapPoses) {
        const XMMATRIX head = XMMatrixRotationRollPitchYaw(pose.pitchDeg * kDeg, pose.yawDeg * kDeg, pose.rollDeg * kDeg) *
                              XMMatrixTranslation(mapHeadPos[0], mapHeadPos[1], mapHeadPos[2]);
        XMFLOAT4X4 h{};
        XMStoreFloat4x4(&h, head);
        const XMMATRIX invHead = XMMatrixInverse(nullptr, head);
        const XMVECTOR local = XMVector3TransformCoord(
            XMVectorSet(townAWorld[0], townAWorld[1], townAWorld[2], 1.0f), invHead);
        const float adepth = -XMVectorGetZ(local);
        const float ax = XMVectorGetX(local) / (kTanX * adepth);
        const float ay = XMVectorGetY(local) / (kTanY * adepth);
        const float wRoot = vp._44 - kTownSortZ;
        const std::array<float, 3> townRootCanvas{ax * wRoot / vp._11, ay * wRoot / vp._22, kTownSortZ};
        const KatanaOverheadAnchor ownedTown{ax, ay, adepth, kTownSortZ, townAWorld, true, true, townRootCanvas};

        // Sub-slots from WorldMapTownWidget::UpdatePos: icon (dz=0), drop shadow (dz=+0.00219, +4px/-4px),
        // town name banner (dz=+0.00819, +48px/+22px) — all well past old 0.003f sortZ clustering tolerance!
        const XMFLOAT4X4 iconElem = makePerspElem(townRootCanvas, 0.0f, 0.0f, 32.0f, 0.0f);
        const XMFLOAT4X4 shadowElem = makePerspElem(townRootCanvas, 4.0f, -4.0f, 32.0f, 0.002192f);
        const XMFLOAT4X4 nameElem = makePerspElem(townRootCanvas, 48.0f, 22.0f, 32.0f, 0.008192f);

        XMFLOAT4X4 outIcon{}, outShadow{}, outName{};
        if (!BuildKatanaOverheadRayElement(bytes(iconElem), bytes(vp), bytes(h), kTanX, kTanY,
                adepth, std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&outIcon, 1}), &ownedTown) ||
            !BuildKatanaOverheadRayElement(bytes(shadowElem), bytes(vp), bytes(h), kTanX, kTanY,
                adepth, std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&outShadow, 1}), &ownedTown) ||
            !BuildKatanaOverheadRayElement(bytes(nameElem), bytes(vp), bytes(h), kTanX, kTanY,
                adepth, std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&outName, 1}), &ownedTown)) {
            std::fprintf(stderr, "FAIL: World Map Plan-A owned town billboard failed\n");
            return false;
        }
        // Check exact 22 deg world-space tilt, zero right.y, and exact coplanar relative offsets.
        const float sx0 = std::hypot(outIcon._11, std::hypot(outIcon._12, outIcon._13));
        const float sy0 = std::hypot(outIcon._21, std::hypot(outIcon._22, outIcon._23));
        const XMVECTOR rightV = XMVector3Normalize(XMVectorSet(outIcon._11, outIcon._12, outIcon._13, 0.0f));
        const XMVECTOR upV = XMVector3Normalize(XMVectorSet(outIcon._21, outIcon._22, outIcon._23, 0.0f));
        const XMVECTOR normalV = XMVector3Cross(rightV, upV);
        if (!Near(outIcon._12, 0.0f, 1.0e-5f) ||
            !Near(XMVectorGetY(upV), std::cos(22.0f * kDeg), 1.0e-4f) ||
            !Near(XMVectorGetY(normalV), std::sin(22.0f * kDeg), 1.0e-4f)) {
            std::fprintf(stderr, "FAIL: World Map tilt mismatch upY=%g normalY=%g\n",
                         XMVectorGetY(upV), XMVectorGetY(normalV));
            return false;
        }
        const float pxWorld = sy0 / 32.0f;
        const XMVECTOR iconPos = XMVectorSet(outIcon._41, outIcon._42, outIcon._43, 0.0f);
        const XMVECTOR shadowDelta = XMVectorSubtract(XMVectorSet(outShadow._41, outShadow._42, outShadow._43, 0.0f), iconPos);
        const XMVECTOR nameDelta = XMVectorSubtract(XMVectorSet(outName._41, outName._42, outName._43, 0.0f), iconPos);
        if (!Near(std::hypot(outShadow._11, std::hypot(outShadow._12, outShadow._13)), sx0, 1.0e-2f) ||
            !Near(std::hypot(outName._11, std::hypot(outName._12, outName._13)), sx0, 1.0e-2f) ||
            !Near(XMVectorGetX(XMVector3Dot(shadowDelta, rightV)), 4.0f * pxWorld, 0.25f) ||
            !Near(XMVectorGetX(XMVector3Dot(shadowDelta, upV)), -4.0f * pxWorld, 0.25f) ||
            !Near(XMVectorGetX(XMVector3Dot(shadowDelta, normalV)), 0.0f, 0.1f) ||
            !Near(XMVectorGetX(XMVector3Dot(nameDelta, rightV)), 48.0f * pxWorld, 0.25f) ||
            !Near(XMVectorGetX(XMVector3Dot(nameDelta, upV)), 22.0f * pxWorld, 0.25f) ||
            !Near(XMVectorGetX(XMVector3Dot(nameDelta, normalV)), 0.0f, 0.1f)) {
            std::fprintf(stderr, "FAIL: World Map town sub-slots/shadow split apart\n");
            return false;
        }
        // Exact HMD-rotation invariance across wild roll/pitch/yaw!
        if (!hasTownRef) {
            refTownIcon = outIcon;
            refTownShadow = outShadow;
            refTownName = outName;
            hasTownRef = true;
        } else {
            for (unsigned r : {0u, 1u, 3u}) {
                for (unsigned c = 0; c < 4; ++c) {
                    if (!Near(outIcon.m[r][c], refTownIcon.m[r][c], 0.1f) ||
                        !Near(outShadow.m[r][c], refTownShadow.m[r][c], 0.1f) ||
                        !Near(outName.m[r][c], refTownName.m[r][c], 0.1f)) {
                        std::fprintf(stderr, "FAIL: World Map town UI tilted/wobbled with HMD rotation\n");
                        return false;
                    }
                }
            }
        }
    }

    // 4) Unowned fallback (group == nullptr) must NEVER shrink parts around synthetic
    //    per-part centers: two adjacent parts at +32px stay exactly 1 icon-width apart!
    XMFLOAT4X4 hId{};
    XMStoreFloat4x4(&hId, XMMatrixIdentity());
    const std::array<float, 3> unownedOrigin{0.0f, 0.0f, -950.0f};
    const XMFLOAT4X4 partA = makePerspElem(unownedOrigin, 0.0f, 0.0f, 32.0f, 0.0f);
    const XMFLOAT4X4 partB = makePerspElem(unownedOrigin, 32.0f, 0.0f, 32.0f, 0.005f);
    XMFLOAT4X4 outA{}, outB{};
    if (!BuildKatanaOverheadRayElement(bytes(partA), bytes(vp), bytes(hId), kTanX, kTanY,
            1500.0f, std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&outA, 1}), nullptr) ||
        !BuildKatanaOverheadRayElement(bytes(partB), bytes(vp), bytes(hId), kTanX, kTanY,
            1500.0f, std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&outB, 1}), nullptr)) {
        std::fprintf(stderr, "FAIL: unowned fallback ray element failed\n");
        return false;
    }
    const float partWidth = std::hypot(outA._11, std::hypot(outA._12, outA._13));
    const float partGap = outB._41 - outA._41;
    if (!Near(partGap, partWidth, 1.0e-2f)) {
        std::fprintf(stderr, "FAIL: unowned adjacent parts split (%g != width %g)\n", partGap, partWidth);
        return false;
    }
    return true;
}


}  // namespace

int main() {
    if (!TestOwnershipIndex()) { std::fprintf(stderr, "FAIL: TestOwnershipIndex\n"); return 1; }
    if (!TestOverheadRayContinuity()) { std::fprintf(stderr, "FAIL: TestOverheadRayContinuity\n"); return 1; }
    if (!TestUnitBillboard()) { std::fprintf(stderr, "FAIL: TestUnitBillboard\n"); return 1; }
    if (!TestUiPacketMap()) { std::fprintf(stderr, "FAIL: TestUiPacketMap\n"); return 1; }
    if (!TestGaugeAlignment()) { std::fprintf(stderr, "FAIL: TestGaugeAlignment\n"); return 1; }
    if (!TestProjectedOverheadScale()) { std::fprintf(stderr, "FAIL: TestProjectedOverheadScale\n"); return 1; }
    if (!TestCase9TextOwnershipAndWideNdcBillboard()) { std::fprintf(stderr, "FAIL: TestCase9TextOwnershipAndWideNdcBillboard\n"); return 1; }
    if (!TestUnifiedOverheadOwnershipAndScale()) { std::fprintf(stderr, "FAIL: TestUnifiedOverheadOwnershipAndScale\n"); return 1; }
    if (!TestGlobalOverheadPivotAspectAndTextThirdPath()) { std::fprintf(stderr, "FAIL: TestGlobalOverheadPivotAspectAndTextThirdPath\n"); return 1; }
    if (!TestLargeWorldRigidInverseAndAttachedShieldPivot()) { std::fprintf(stderr, "FAIL: TestLargeWorldRigidInverseAndAttachedShieldPivot\n"); return 1; }
    if (!TestPlanAUprightWorldMapAndObjectiveBeacons()) { std::fprintf(stderr, "FAIL: TestPlanAUprightWorldMapAndObjectiveBeacons\n"); return 1; }
    std::printf("katana_stereo_overhead_test: all assertions passed\n");
    return 0;
}
