#pragma once

#include <windows.h>

#include <vector>

// How many gamepads and joysticks Windows has plugged in (Raw Input's HID list: usage page 1, joystick or gamepad),
// read in well under a millisecond. Ranga leaves SDL's DirectInput look out (it costs about 300 ms) when the pads it
// finds without it are all there are; when this count is higher, a pad that only DirectInput reads (an old generic
// USB pad next to an Xbox or PlayStation one) is plugged in, and the look with DirectInput is worth it.
namespace Ranga {

inline int HidGamepadCount() {
    UINT count = 0;
    if (GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) != 0 || count == 0) return 0;
    std::vector<RAWINPUTDEVICELIST> devices(count);
    const UINT got = GetRawInputDeviceList(devices.data(), &count, sizeof(RAWINPUTDEVICELIST));
    if (got == static_cast<UINT>(-1)) return 0;
    int pads = 0;
    for (UINT i = 0; i < got; ++i) {
        if (devices[i].dwType != RIM_TYPEHID) continue;
        RID_DEVICE_INFO info{};
        info.cbSize = sizeof(info);
        UINT size = sizeof(info);
        if (GetRawInputDeviceInfoW(devices[i].hDevice, RIDI_DEVICEINFO, &info, &size) == static_cast<UINT>(-1)) continue;
        if (info.hid.usUsagePage == 1 && (info.hid.usUsage == 4 || info.hid.usUsage == 5)) ++pads;
    }
    return pads;
}

}
