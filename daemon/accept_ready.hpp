#pragma once
#include "shared/io.hpp"
#include <cerrno>
#include <sys/socket.h>

namespace side2 {
// The caller must pause just this listener until the kernel can allocate
// another connection. Do not spin on a level-triggered accept failure.
struct AcceptPressure {
  int listener;
};

inline Fd accept_ready(int listener) {
  Fd s(accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
  if (s.fd < 0 && (errno == EMFILE || errno == ENFILE ||
                   errno == ENOBUFS || errno == ENOMEM))
    throw AcceptPressure{listener};
  return s;
}
} // namespace side2
