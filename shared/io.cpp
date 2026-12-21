#include "shared/io.hpp"
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <sys/file.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include <system_error>

namespace side2 {
bool is_loopback_address(const sockaddr *addr) {
  if (!addr)
    return false;
  if (addr->sa_family == AF_INET)
    return (ntohl(reinterpret_cast<const sockaddr_in *>(addr)->sin_addr.s_addr) >> 24) == 127;
  if (addr->sa_family == AF_INET6)
    return IN6_IS_ADDR_LOOPBACK(&reinterpret_cast<const sockaddr_in6 *>(addr)->sin6_addr);
  return false;
}

void sys_check(bool ok, const char *what) {
  if (!ok)
    throw std::system_error(errno, std::generic_category(), what);
}
static std::string env_or(const char *k, std::string fallback) {
  auto v = getenv(k);
  return v && *v ? v : std::move(fallback);
}
std::string default_socket_for(const char *side2_socket,
                               const char *xdg_runtime_dir,
                               const std::string &run_user_dir, uid_t uid) {
  if (side2_socket && *side2_socket)
    return side2_socket;
  if (xdg_runtime_dir && *xdg_runtime_dir)
    return std::string(xdg_runtime_dir) + "/side2/side2d.sock";
  if (!run_user_dir.empty()) {
    struct stat st{};
    if (lstat(run_user_dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode) &&
        st.st_uid == uid && (st.st_mode & 077) == 0)
      return run_user_dir + "/side2/side2d.sock";
  }
  return "/tmp/side2/side2d.sock";
}
std::string default_socket() {
  uid_t uid = geteuid();
  return default_socket_for(getenv("SIDE2_SOCKET"), getenv("XDG_RUNTIME_DIR"),
                            "/run/user/" + std::to_string(uid), uid);
}
std::string default_state() {
  return env_or("XDG_STATE_HOME", env_or("HOME", "") + "/.local/state") +
         "/side2";
}
void private_directory(const std::string &path) {
  auto parent = std::filesystem::path(path).parent_path();
  if (!parent.empty())
    std::filesystem::create_directories(parent);
  if (mkdir(path.c_str(), 0700) < 0 && errno != EEXIST)
    sys_check(false, "mkdir");
  struct stat s{};
  sys_check(lstat(path.c_str(), &s) == 0, "lstat directory");
  if (!S_ISDIR(s.st_mode) || s.st_uid != geteuid() || (s.st_mode & 077) != 0)
    throw Problem(ErrorCode::Invalid,
                  "expected private, user-owned directory: " + path);
}
Fd lock_file(const std::string &path) {
  Fd f(open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600));
  sys_check(f.fd >= 0, "open lock");
  sys_check(flock(f.fd, LOCK_EX | LOCK_NB) == 0, "directory already in use");
  return f;
}
sockaddr_un address(const std::string &path) {
  sockaddr_un a{};
  a.sun_family = AF_UNIX;
  if (path.empty() || path.size() >= sizeof(a.sun_path) ||
      path.find('\0') != path.npos)
    throw Problem(ErrorCode::Invalid, "invalid unix socket path");
  std::memcpy(a.sun_path, path.data(), path.size());
  return a;
}
bool peer_is(int fd, uid_t uid) {
  ucred c{};
  socklen_t n = sizeof(c);
  return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &c, &n) == 0 &&
         n == sizeof(c) && c.uid == uid;
}
Fd connect_local(const std::string &path) {
  auto a = address(path);
  Fd s(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
  sys_check(s.fd >= 0, "socket");
  sys_check(connect(s.fd, (sockaddr *)&a, sizeof(a)) == 0, "connect");
  if (!peer_is(s.fd, geteuid()))
    throw Problem(ErrorCode::Invalid, "unexpected daemon uid");
  return s;
}
void send_packet(int fd, const Packet &p) {
  auto b = encode(p);
  size_t pos = 0;
  while (pos < b.size()) {
    auto n = send(fd, b.data() + pos, b.size() - pos, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR)
      continue;
    sys_check(n > 0, "send");
    pos += n;
  }
}
static void receive(int fd, std::span<uint8_t> b) {
  while (!b.empty()) {
    auto n = recv(fd, b.data(), b.size(), 0);
    if (n < 0 && errno == EINTR)
      continue;
    if (n == 0)
      throw Problem(ErrorCode::Io, "socket closed");
    sys_check(n > 0, "recv");
    b = b.subspan(n);
  }
}
Packet receive_packet(int fd) {
  uint8_t header[4];
  receive(fd, header);
  Bytes b(payload_size(header));
  receive(fd, b);
  return decode(b);
}
} // namespace side2
