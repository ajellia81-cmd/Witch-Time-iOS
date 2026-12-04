#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Adapt the iOS copy of SDL3 for the SMO iOS port. Stops if SDL changed.

Taken from the DOAXBV iOS port (github.com/ajellia81-cmd/doaxbv-macos-ios, tools/patch_sdl_ios.py and
tools/sdl/mfi_rumble.m, GPL-3.0-or-later): the same SDL release, the same fixes. The names inside keep "DOAXBV"
so a patched tree is recognised by either port.

1. Every UIKit window is high pixel density. Upstream's presenter
   (recomp-runtime/d3d_presenter_sdl_gpu.cpp) creates its window without
   SDL_WINDOW_HIGH_PIXEL_DENSITY: right on macOS, where the window is a
   desktop window, but on UIKit SDL then sizes the Metal drawable in points,
   a third of an iPhone's pixels. The app is always full screen.
2. The MFi rumble is tools/sdl/mfi_rumble.m (see there): no stutter at the
   first vibration, vibration again after the background, no buzz that iOS
   ends after 30 s.
"""
from pathlib import Path
import sys

root = Path(sys.argv[1])
here = Path(__file__).resolve().parent


def patch(relative, edits):
    """Each edit once: one already in place is left, any other must match exactly once."""
    path = root / relative
    source = path.read_text()
    changed = False
    for old, new in edits:
        if new in source:
            continue
        if source.count(old) != 1:
            sys.exit(f"SDL iOS patch: {relative} changed near:\n{old[:200]}\nreview tools/patch_sdl_ios.py")
        source = source.replace(old, new)
        changed = True
    if changed:
        path.write_text(source)
    print(f"SDL iOS patch: {relative}{'' if changed else ' (already patched)'}")


# 1. Native pixels.
patch("src/video/uikit/SDL_uikitwindow.m", [(
    """bool UIKit_CreateWindow(SDL_VideoDevice *_this, SDL_Window *window, SDL_PropertiesID create_props)
{
    @autoreleasepool {
""",
    """bool UIKit_CreateWindow(SDL_VideoDevice *_this, SDL_Window *window, SDL_PropertiesID create_props)
{
    @autoreleasepool {
        /* DOAXBV iOS port: native pixels */
        window->flags |= SDL_WINDOW_HIGH_PIXEL_DENSITY;
""")])

# 2. The rumble: SDL's classes from SDL3_RumbleMotor to IOS_JoystickInitRumble
#    replaced, and the engines readied as a pad is opened.
mfi = "src/joystick/apple/SDL_mfijoystick.m"
source = (root / mfi).read_text()
if "DOAXBV iOS port (tools/patch_sdl_ios.py): SDL's MFi rumble replaced" not in source:
    start = source.find("@interface SDL3_RumbleMotor : NSObject")
    init = source.find("static SDL3_RumbleContext *IOS_JoystickInitRumble(GCController *controller)")
    end = source.find("#endif // SDL_JOYSTICK_MFI", init)
    if min(start, init, end) < 0 or not start < init < end or source.count("@interface SDL3_RumbleMotor") != 1:
        sys.exit("SDL iOS patch: the MFi rumble code changed; review tools/sdl/mfi_rumble.m")
    source = source[:start] + (here / "sdl/mfi_rumble.m").read_text() + source[end:]
    (root / mfi).write_text(source)
patch(mfi, [
    ("""static bool IOS_JoystickOpen(SDL_Joystick *joystick, int device_index)
{""",
     """#ifdef SDL_JOYSTICK_MFI
static void SDL_DOAXBV_WarmRumble(SDL_JoystickDeviceItem *device); /* DOAXBV iOS port */
#endif

static bool IOS_JoystickOpen(SDL_Joystick *joystick, int device_index)
{"""),
    ("""#endif // SDL_JOYSTICK_MFI
    }
    if (device->is_siri_remote) {
        ++SDL_AppleTVRemoteOpenedAsJoystick;
    }

    return true;
}""",
     """#endif // SDL_JOYSTICK_MFI
    }
    if (device->is_siri_remote) {
        ++SDL_AppleTVRemoteOpenedAsJoystick;
    }
#ifdef SDL_JOYSTICK_MFI
    SDL_DOAXBV_WarmRumble(device);
#endif

    return true;
}"""),
])

