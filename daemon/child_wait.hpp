#pragma once

#include <cerrno>
#include <csignal>
#include <map>
#include <mutex>
#include <sys/wait.h>
#include <unistd.h>

namespace side2 {

// A worker may need the exit status of its own helper. SIGCHLD can arrive
// on the main loop first. Serialize registration and nonblocking waits, and
// transfer any such status to its owner instead of losing it. Never hold
// the gate while waiting for a process to exit.
class WorkerChild {
  inline static std::map<pid_t, WorkerChild *> pending;
  pid_t pid{-1};
  int saved_status{};

public:
  inline static std::mutex gate;
  WorkerChild() = default;
  WorkerChild(const WorkerChild &) = delete;
  WorkerChild &operator=(const WorkerChild &) = delete;

  ~WorkerChild() {
    std::lock_guard lock(gate);
    if (pid > 0)
      pending.erase(pid);
  }

  // Child must immediately exec or _exit. No C++ cleanup after fork.
  pid_t start() {
    std::unique_lock lock(gate);
    pid_t child = ::fork();
    if (!child) {
      lock.release();
      return 0;
    }
    if (child > 0) {
      pid = child;
      pending.emplace(pid, this);
    }
    return child;
  }

  // As waitpid(WNOHANG), with 1 for a delivered status.
  int poll_exit(int &status) {
    std::lock_guard lock(gate);
    if (pid == 0) {
      status = saved_status;
      return 1;
    }
    pid_t rc = ::waitpid(pid, &status, WNOHANG);
    if (rc > 0) {
      pending.erase(pid);
      pid = 0;
      saved_status = status;
      return 1;
    }
    return rc;
  }

  void kill_group() {
    std::lock_guard lock(gate);
    if (pid > 0) {
      ::kill(-pid, SIGKILL);
      ::kill(pid, SIGKILL);
    }
  }

  friend pid_t reap_child(int *status);
};

inline pid_t reap_child(int *status) {
  std::lock_guard lock(WorkerChild::gate);
  for (;;) {
    pid_t pid = ::waitpid(-1, status, WNOHANG);
    if (pid < 0 && errno == EINTR)
      continue;
    auto &pending = WorkerChild::pending;
    auto it = pending.find(pid);
    if (it == pending.end())
      return pid;
    it->second->pid = 0;
    it->second->saved_status = *status;
    pending.erase(it);
  }
}
} // namespace side2
