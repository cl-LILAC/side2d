#pragma once
#include "shared/protocol.hpp"
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>

namespace side2 {
struct Fd {
  int fd{-1};
  Fd() = default;
  explicit Fd(int value) : fd(value) {}
  Fd(const Fd &) = delete;
  Fd(Fd &&o) noexcept : fd(std::exchange(o.fd, -1)) {}
  Fd &operator=(Fd &&o) noexcept {
    if (this != &o) {
      if (fd >= 0)
        close(fd);
      fd = std::exchange(o.fd, -1);
    }
    return *this;
  }
  ~Fd() {
    if (fd >= 0)
      close(fd);
  }
};
void sys_check(bool ok, const char *what);
void private_directory(const std::string &path);
Fd lock_file(const std::string &path);
std::string default_socket_for(const char *side2_socket,
                               const char *xdg_runtime_dir,
                               const std::string &run_user_dir, uid_t uid);
std::string default_socket();
std::string default_state();
sockaddr_un address(const std::string &path);
bool peer_is(int fd, uid_t uid);
bool is_loopback_address(const sockaddr *addr);
Fd connect_local(const std::string &path);
void send_packet(int fd, const Packet &);
Packet receive_packet(int fd);
} // namespace side2
