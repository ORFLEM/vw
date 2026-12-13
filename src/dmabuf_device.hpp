#pragma once

#include <linux-dmabuf-zwayland-client.hpp>
#include <wayland-zwayland-client.hpp>
#include <zwayland/client/core.hpp>
#include <zwayland/client/display.hpp>

#include <cstring>
#include <optional>
#include <sys/types.h>
#include <unistd.h>

namespace vw::detail {

// Probe default feedback before the renderer allocates its first frame. Use a
// separate connection: the existing per-surface v3 import path stays intact.
inline std::optional<dev_t> compositor_drm_device() {
  using namespace zwayland;
  try {
    auto display = client::Display::connect();
    if (!display) return std::nullopt;
    auto* registry = client::core::get_registry(*display);
    if (!registry) return std::nullopt;
    std::uint32_t name = 0;
    struct Registry {
      std::uint32_t& name;
      void global(client::Proxy&, std::uint32_t id, const std::string& interface,
                  std::uint32_t version) {
        if (version >= 4 && interface == generated::zwp_linux_dmabuf_v1_interface.name)
          name = id;
      }
      void global_remove(client::Proxy&, std::uint32_t id) {
        if (name == id) name = 0;
      }
    };
    registry->set_observer(generated::wl_registry_observer(Registry{name}));
    if (!display->roundtrip() || name == 0) return std::nullopt;
    auto* dmabuf = client::core::bind(*display, *registry, name,
        generated::zwp_linux_dmabuf_v1_interface, 4);
    if (!dmabuf) return std::nullopt;
    const auto id = generated::zwp_linux_dmabuf_v1_get_default_feedback(*display, dmabuf->id);
    auto* feedback = display->find_proxy(id);
    if (!feedback) return std::nullopt;
    std::optional<dev_t> pending, result;
    struct Feedback {
      std::optional<dev_t>& pending;
      std::optional<dev_t>& result;
      void done(client::Proxy&) { result = pending; }
      void format_table(client::Proxy&, int fd, std::uint32_t) {
        if (fd >= 0) close(fd);
      }
      void main_device(client::Proxy&, std::span<const std::byte> bytes) {
        dev_t value{};
        if (bytes.size() != sizeof(value)) {
          pending.reset();
          return;
        }
        std::memcpy(&value, bytes.data(), sizeof(value));
        pending = value;
      }
      void tranche_done(client::Proxy&) {}
      void tranche_target_device(client::Proxy&, std::span<const std::byte>) {}
      void tranche_formats(client::Proxy&, std::span<const std::byte>) {}
      void tranche_flags(client::Proxy&, std::uint32_t) {}
    };
    feedback->set_observer(generated::zwp_linux_dmabuf_feedback_v1_observer(
        Feedback{pending, result}));
    if (!display->roundtrip()) return std::nullopt;
    return result;
  } catch (const std::exception&) {
    // Older, unavailable, or disconnected compositor: choose a compatible
    // device without a preference, rather than making startup depend on v4.
    return std::nullopt;
  }
}

}  // namespace vw::detail
