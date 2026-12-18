#pragma once

// The public C++ API of libvw. A service's header comes in when its vw::<name>
// library is linked.
#include "vw/animation.hpp"
#include "vw/app.hpp"
#include "vw/host.hpp"
#include "vw/icon.hpp"
#include "vw/image.hpp"
#include "vw/ipc.hpp"
#include "vw/outputs.hpp"
#include "vw/process.hpp"
#include "vw/scene.hpp"
#include "vw/ui.hpp"
#if VW_HAS_APPLICATIONS
#include "vw/applications.hpp"
#endif
#if VW_HAS_BLUETOOTH
#include "vw/bluetooth.hpp"
#endif
#if VW_HAS_BRIGHTNESS
#include "vw/brightness.hpp"
#endif
#if VW_HAS_CAPTURE
#include "vw/capture.hpp"
#endif
#if VW_HAS_GREETD
#include "vw/greetd.hpp"
#endif
#if VW_HAS_HYPRLAND
#include "vw/hyprland.hpp"
#endif
#if VW_HAS_MPRIS
#include "vw/mpris.hpp"
#endif
#if VW_HAS_NETWORK
#include "vw/network.hpp"
#endif
#if VW_HAS_NOTIFICATIONS
#include "vw/notifications.hpp"
#endif
#if VW_HAS_PIPEWIRE
#include "vw/pipewire.hpp"
#endif
#if VW_HAS_POLKIT
#include "vw/polkit.hpp"
#endif
#if VW_HAS_TRAY
#include "vw/tray.hpp"
#endif
#if VW_HAS_UPOWER
#include "vw/upower.hpp"
#endif
#if VW_HAS_ZWWM
#include "vw/zwwm.hpp"
#endif
