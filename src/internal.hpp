#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

#include "vw/host.hpp"

namespace vw {

void set_toplevel_size(std::uint32_t width, std::uint32_t height);
void set_toplevel_server_decorated(bool server);
bool toplevel_close_requested();

void set_surface_size(Size size);
void set_lock_surface_context(std::uint32_t width, std::uint32_t height, const std::string& output);

void configure_session_authentication(std::string service, std::string pam_conf);
void set_session_locked(bool locked);
void reset_session_authentication();
bool session_unlock_requested();

void set_focus_grab_state(bool available, bool active);

void begin_animation_frame();
void set_next_frame_time(std::chrono::steady_clock::time_point time);

}  // namespace vw
