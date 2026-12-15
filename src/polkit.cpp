#include "vw/polkit.hpp"

#include "dbus.hpp"

#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <condition_variable>
#include <optional>
#include <stdexcept>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

extern char** environ;

namespace vw::polkit {
namespace {

using dbus::Message;
using dbus::Reply;
using dbus::Value;

constexpr const char* authority_name = "org.freedesktop.PolicyKit1";
constexpr const char* authority_path = "/org/freedesktop/PolicyKit1/Authority";
constexpr const char* agent_interface = "org.freedesktop.PolicyKit1.AuthenticationAgent";
constexpr const char* agent_path = "/org/vw/PolicyKit1/AuthenticationAgent";
constexpr const char* helper_socket = "/run/polkit/agent-helper.socket";
constexpr const char* interface_xml =
    "<method name=\"BeginAuthentication\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/>"
    "<arg type=\"s\" direction=\"in\"/><arg type=\"a{ss}\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/>"
    "<arg type=\"a(sa{sv})\" direction=\"in\"/></method>"
    "<method name=\"CancelAuthentication\"><arg type=\"s\" direction=\"in\"/></method>";

// The helper's lines are escaped like g_strescape.
std::string unescape(std::string_view text) {
  std::string out;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '\\' || i + 1 == text.size()) {
      out += text[i];
      continue;
    }
    const char c = text[++i];
    if (c >= '0' && c <= '7') {
      int value = 0;
      for (int digits = 0; digits < 3 && i < text.size() && text[i] >= '0' && text[i] <= '7'; ++digits, ++i)
        value = value * 8 + (text[i] - '0');
      --i;
      out += static_cast<char>(value);
      continue;
    }
    switch (c) {
      case 'n': out += '\n'; break;
      case 't': out += '\t'; break;
      case 'r': out += '\r'; break;
      case 'b': out += '\b'; break;
      case 'f': out += '\f'; break;
      default: out += c;
    }
  }
  return out;
}

bool write_all(int fd, std::string_view text) {
  while (!text.empty()) {
    const ssize_t n = ::write(fd, text.data(), text.size());
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    text.remove_prefix(static_cast<std::size_t>(n));
  }
  return true;
}

void wipe(std::string& secret) {
  std::fill(secret.begin(), secret.end(), '\0');
  secret.clear();
}

// One conversation with polkit's helper: the socket, or the setuid binary
// on older systems.
struct Channel {
  int in = -1;   // we read the helper's lines
  int out = -1;  // we write answers
  pid_t pid = -1;

  bool open(const std::string& user, const std::string& cookie) {
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, helper_socket, sizeof address.sun_path - 1);
    if (fd >= 0 && connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0) {
      in = fd;
      out = fd;
      return write_all(out, user + "\n" + cookie + "\n");
    }
    if (fd >= 0) ::close(fd);
    for (const char* helper : {"/run/wrappers/bin/polkit-agent-helper-1", "/usr/lib/polkit-1/polkit-agent-helper-1",
                               "/usr/libexec/polkit-agent-helper-1", "/usr/lib/policykit-1/polkit-agent-helper-1"}) {
      if (access(helper, X_OK) != 0) continue;
      int to_helper[2];
      int from_helper[2];
      if (pipe2(to_helper, O_CLOEXEC) != 0) return false;
      if (pipe2(from_helper, O_CLOEXEC) != 0) {
        ::close(to_helper[0]);
        ::close(to_helper[1]);
        return false;
      }
      posix_spawn_file_actions_t actions;
      posix_spawn_file_actions_init(&actions);
      posix_spawn_file_actions_adddup2(&actions, to_helper[0], STDIN_FILENO);
      posix_spawn_file_actions_adddup2(&actions, from_helper[1], STDOUT_FILENO);
      std::string program = helper;
      std::string name = user;
      char* argv[] = {program.data(), name.data(), nullptr};
      const int failed = posix_spawn(&pid, helper, &actions, nullptr, argv, environ);
      posix_spawn_file_actions_destroy(&actions);
      ::close(to_helper[0]);
      ::close(from_helper[1]);
      in = from_helper[0];
      out = to_helper[1];
      if (failed != 0) {
        pid = -1;
        close();
        return false;
      }
      return write_all(out, cookie + "\n");
    }
    return false;
  }

  void close() {
    if (in >= 0) ::close(in);
    if (out >= 0 && out != in) ::close(out);
    in = out = -1;
    if (pid > 0) {
      kill(pid, SIGTERM);
      waitpid(pid, nullptr, 0);
      pid = -1;
    }
  }
};

struct Session {
  Request request;
  std::string cookie;
  Message call;
  int wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  // Guarded by the service mutex.
  std::string answer;
  bool answered = false;
  bool cancelled = false;

  ~Session() {
    if (wake >= 0) ::close(wake);
  }
};

class Service {
 public:
  Service() : event_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}

  StartResult start() {
    std::unique_lock lock(mutex_);
    if (!started_) {
      started_ = true;
      thread_ = std::jthread([this](const std::stop_token& stop) { run(stop); });
    }
    ready_condition_.wait(lock, [this] { return ready_; });
    return {running_, error_};
  }

  bool running() {
    std::lock_guard _(mutex_);
    return running_;
  }

  std::optional<Request> request() {
    std::lock_guard _(mutex_);
    if (sessions_.empty()) return std::nullopt;
    return sessions_.front()->request;
  }

  void respond(std::uint64_t id, std::string_view answer) {
    std::lock_guard _(mutex_);
    for (const auto& session : sessions_)
      if (session->request.id == id && !session->request.checking) {
        session->answer = answer;
        session->answered = true;
        session->request.checking = true;
        session->request.error.clear();
        poke(session->wake);
        changed_locked();
      }
  }

  void cancel(std::uint64_t id) {
    std::lock_guard _(mutex_);
    for (const auto& session : sessions_)
      if (session->request.id == id) {
        session->cancelled = true;
        poke(session->wake);
      }
  }

  int fd() const { return event_; }

  bool drain() {
    std::uint64_t count = 0;
    bool any = false;
    while (::read(event_, &count, sizeof count) > 0) any = true;
    return any;
  }

 private:
  static void poke(int fd) {
    const std::uint64_t one = 1;
    (void)::write(fd, &one, sizeof one);
  }

  void changed_locked() { poke(event_); }

  // Where polkit should send this session's requests: the login session,
  // else just this process.
  static Value subject() {
    const char* session = std::getenv("XDG_SESSION_ID");
    if (session != nullptr && *session != '\0')
      return Value::structure({Value::string("unix-session"),
                               Value::dict("s", "v", {{Value::string("session-id"), Value::variant(Value::string(session))}})});
    std::uint64_t start_time = 0;
    {
      std::ifstream stat("/proc/self/stat");
      std::string text{std::istreambuf_iterator<char>(stat), {}};
      std::istringstream fields(text.substr(text.rfind(')') + 2));
      std::string field;
      for (int index = 3; index <= 22 && fields >> field; ++index)
        if (index == 22) start_time = std::stoull(field);
    }
    return Value::structure(
        {Value::string("unix-process"),
         Value::dict("s", "v",
                     {{Value::string("pid"), Value::variant(Value::uint32(static_cast<std::uint32_t>(getpid())))},
                      {Value::string("start-time"), Value::variant(Value::uint64(start_time))},
                      {Value::string("uid"), Value::variant(Value::int32(static_cast<std::int32_t>(getuid())))}})});
  }

  static std::string locale() {
    for (const char* name : {"LC_ALL", "LC_MESSAGES", "LANG"})
      if (const char* value = std::getenv(name); value != nullptr && *value != '\0') return value;
    return "C";
  }

  // The identity to authenticate as: this user when polkit offers it, else
  // the first one (an administrator).
  static std::pair<std::uint32_t, std::string> identity(const Value* identities) {
    std::optional<std::uint32_t> chosen;
    if (identities != nullptr)
      for (const Value& item : identities->items) {
        if (item.size() < 2 || item.items[0].str() != "unix-user") continue;
        const auto uid = dbus::get_int(&item.items[1], "uid", -1);
        if (uid < 0) continue;
        if (!chosen || static_cast<uid_t>(uid) == getuid()) chosen = static_cast<std::uint32_t>(uid);
        if (static_cast<uid_t>(uid) == getuid()) break;
      }
    const std::uint32_t uid = chosen.value_or(getuid());
    const passwd* entry = getpwuid(uid);
    return {uid, entry != nullptr ? entry->pw_name : std::to_string(uid)};
  }

  Reply method_call(const Message& call) {
    if (call.member == "BeginAuthentication") {
      if (call.body.size() < 6) throw std::invalid_argument("BeginAuthentication takes (sssa{ss}sa(sa{sv}))");
      auto session = std::make_shared<Session>();
      session->call = call;
      session->cookie = std::string(call.body[4].str());
      session->request.action = std::string(call.body[0].str());
      session->request.message = std::string(call.body[1].str());
      session->request.icon = std::string(call.body[2].str());
      session->request.user = identity(&call.body[5]).second;
      {
        std::lock_guard _(mutex_);
        session->request.id = next_id_++;
        sessions_.push_back(session);
        changed_locked();
      }
      std::thread([this, session] { converse(session); }).detach();
      return Reply::later();
    }
    if (call.member == "CancelAuthentication") {
      const Value* cookie = call.arg(0);
      std::lock_guard _(mutex_);
      for (const auto& session : sessions_)
        if (cookie != nullptr && session->cookie == cookie->str()) {
          session->cancelled = true;
          poke(session->wake);
        }
      return {};
    }
    return Reply::error("org.freedesktop.DBus.Error.UnknownMethod", "unknown agent method " + call.member);
  }

  void finish(const std::shared_ptr<Session>& session, Reply reply) {
    {
      std::lock_guard _(connection_mutex_);
      if (connection_ != nullptr) connection_->answer(session->call, std::move(reply));
    }
    std::lock_guard _(mutex_);
    std::erase(sessions_, session);
    wipe(session->answer);
    changed_locked();
  }

  // Runs the helper until it says SUCCESS, the user cancels, or it keeps
  // failing without asking anything.
  void converse(const std::shared_ptr<Session>& session) {
    const std::string user = session->request.user;
    int silent_failures = 0;
    while (true) {
      Channel channel;
      if (!channel.open(user, session->cookie)) {
        channel.close();
        finish(session, Reply::error("org.freedesktop.PolicyKit1.Error.Failed", "no polkit agent helper"));
        return;
      }
      bool asked = false;
      std::string buffer;
      enum class End { success, failure, cancelled } end = End::failure;
      bool open = true;
      while (open) {
        std::size_t newline;
        while ((newline = buffer.find('\n')) != std::string::npos) {
          const std::string line = unescape(std::string_view(buffer).substr(0, newline));
          buffer.erase(0, newline + 1);
          const auto set = [&](auto change) {
            std::lock_guard _(mutex_);
            change(session->request);
            changed_locked();
          };
          if (line.starts_with("PAM_PROMPT_ECHO_OFF ") || line.starts_with("PAM_PROMPT_ECHO_ON ")) {
            asked = true;
            const bool echo = line.starts_with("PAM_PROMPT_ECHO_ON ");
            const std::string prompt = line.substr(line.find(' ') + 1);
            set([&](Request& r) {
              r.prompt = prompt;
              r.echo = echo;
              r.checking = false;
            });
          } else if (line.starts_with("PAM_ERROR_MSG ")) {
            set([&](Request& r) { r.error = line.substr(14); });
          } else if (line.starts_with("PAM_TEXT_INFO ")) {
            set([&](Request& r) { r.info = line.substr(14); });
          } else if (line.starts_with("SUCCESS")) {
            end = End::success;
            open = false;
            break;
          } else {
            open = false;
            break;
          }
        }
        if (!open) break;

        pollfd fds[2]{{channel.in, POLLIN, 0}, {session->wake, POLLIN, 0}};
        if (poll(fds, 2, -1) < 0) {
          if (errno == EINTR) continue;
          break;
        }
        if ((fds[1].revents & POLLIN) != 0) {
          std::uint64_t count = 0;
          (void)::read(session->wake, &count, sizeof count);
          std::string answer;
          bool took = false;
          {
            std::lock_guard _(mutex_);
            if (session->cancelled) {
              end = End::cancelled;
              break;
            }
            if (session->answered) {
              answer = std::move(session->answer);
              session->answered = false;
              took = true;
            }
          }
          if (took) {
            const bool sent = write_all(channel.out, answer + "\n");
            wipe(answer);
            if (!sent) break;
          }
        }
        if ((fds[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
          char chunk[512];
          const ssize_t n = ::read(channel.in, chunk, sizeof chunk);
          if (n <= 0) break;
          buffer.append(chunk, static_cast<std::size_t>(n));
        }
      }
      channel.close();

      if (end == End::success) return finish(session, {});
      if (end == End::cancelled)
        return finish(session, Reply::error("org.freedesktop.PolicyKit1.Error.Cancelled", "cancelled by the user"));
      bool cancelled = false;
      {
        std::lock_guard _(mutex_);
        cancelled = session->cancelled;
        if (session->request.error.empty()) session->request.error = "Authentication failed";
        session->request.checking = false;
        changed_locked();
      }
      if (cancelled)
        return finish(session, Reply::error("org.freedesktop.PolicyKit1.Error.Cancelled", "cancelled by the user"));
      if (!asked && ++silent_failures >= 2)
        return finish(session, Reply::error("org.freedesktop.PolicyKit1.Error.Failed", "authentication failed"));
      if (asked) silent_failures = 0;
    }
  }

  void run(const std::stop_token& stop) {
    std::unique_ptr<dbus::Connection> connection;
    try {
      connection = std::make_unique<dbus::Connection>(dbus::Bus::system, loop_);
      connection->export_object(agent_path, {agent_interface, interface_xml,
                                             [this](const Message& call) { return method_call(call); }, {}});
      std::string error;
      const auto reply = connection->call(
          Message::method_call(authority_name, authority_path, "org.freedesktop.PolicyKit1.Authority",
                               "RegisterAuthenticationAgent",
                               {subject(), Value::string(locale()), Value::object_path(agent_path)}),
          5000, &error);
      if (!reply) throw std::runtime_error(error.empty() ? "polkit refused the agent" : error);
      {
        std::lock_guard _(connection_mutex_);
        connection_ = connection.get();
      }
      connection->on_closed([this] { loop_.quit(); });
      {
        std::lock_guard _(mutex_);
        running_ = true;
        ready_ = true;
      }
      ready_condition_.notify_all();
      if (!stop.stop_requested()) loop_.run();
    } catch (const std::exception& error) {
      std::lock_guard _(mutex_);
      error_ = error.what();
    }
    {
      std::lock_guard _(connection_mutex_);
      connection_ = nullptr;
    }
    std::lock_guard _(mutex_);
    running_ = false;
    ready_ = true;
    ready_condition_.notify_all();
    changed_locked();
  }

  const int event_;
  dbus::Loop loop_;
  std::jthread thread_;
  std::mutex mutex_;
  std::condition_variable ready_condition_;
  std::mutex connection_mutex_;
  dbus::Connection* connection_ = nullptr;
  std::vector<std::shared_ptr<Session>> sessions_;
  std::uint64_t next_id_ = 1;
  std::string error_;
  bool started_ = false;
  bool ready_ = false;
  bool running_ = false;
};

// Never destroyed: helper threads may still be finishing at exit.
Service& service() {
  static Service* instance = new Service;
  return *instance;
}

}  // namespace

StartResult start() { return service().start(); }
bool running() { return service().running(); }
std::optional<Request> request() { return service().request(); }
void respond(std::uint64_t id, std::string_view answer) { service().respond(id, answer); }
void cancel(std::uint64_t id) { service().cancel(id); }
int event_fd() { return service().fd(); }
bool drain_events() { return service().drain(); }

}  // namespace vw::polkit
