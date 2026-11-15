#pragma once

#include <Windows.h>

namespace dwvr {

enum class CaptureScene {
    Menu,
    World,
    Battle,
};

bool InstallCameraProbe(HMODULE game) noexcept;
void StartCameraCapture(CaptureScene scene) noexcept;
void PollCameraCapture() noexcept;

}
