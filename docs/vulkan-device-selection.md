# Vulkan device selection

VW prefers the hardware Vulkan device matching Wayland DMA-BUF v4 default
feedback when available. It accepts both primary and render DRM node IDs and
otherwise uses the first device able to export a linear RGBA DMA-BUF.
Set `VW_DEVICE` to a zero-based Vulkan enumeration index or a unique
case-sensitive device name substring to override the preference. A CPU device
can only be chosen if the software fallback was enabled at build time.
