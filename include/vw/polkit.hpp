#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

// A polkit authentication agent for the session: when an app asks for an
// action that needs a password (udisks mounting a disk, pkexec), polkit
// sends the request here and the app draws the dialog.
//
//   vw::polkit::start();
//   app.on_event(vw::polkit::event_fd(), vw::polkit::drain_events);
//   if (auto request = vw::polkit::request()) ... draw it ...
//   vw::polkit::respond(request->id, password);   or   vw::polkit::cancel(request->id);
//
// The password goes from respond() straight to polkit's own helper
// (/run/polkit/agent-helper.socket, else the setuid polkit-agent-helper-1),
// which checks it with PAM. A wrong one leaves the request open with error
// set, ready for another try.
namespace vw::polkit {

struct Request {
  std::uint64_t id = 0;
  std::string action;   // e.g. org.freedesktop.udisks2.filesystem-mount-system
  std::string message;  // what is being asked, from the action's policy
  std::string icon;
  std::string user;     // whose password
  std::string prompt;   // the helper's current question ("Password: ")
  bool echo = false;    // the answer may be shown (not a password)
  std::string info;     // PAM text, e.g. a fingerprint hint
  std::string error;    // the last failure, "" before any
  bool checking = false;  // waiting for the helper's verdict
};

struct StartResult {
  bool running = false;
  std::string error;
};

// Registers with polkit for this login session; blocks until polkit answers.
// Fails when another agent already serves the session.
StartResult start();
bool running();

// The oldest open request.
std::optional<Request> request();
void respond(std::uint64_t id, std::string_view answer);
void cancel(std::uint64_t id);

int event_fd();
bool drain_events();

}  // namespace vw::polkit
