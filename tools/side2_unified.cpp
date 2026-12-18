#include "daemon/self_check.hpp"
#include "tools/tui.hpp"
#include "tools/updater.hpp"
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace side2 {
int side2_hold_main(int argc, char **argv);
}
int side2_daemon_main(int argc, char **argv);
int side2_ctl_main(int argc, char **argv);

namespace {
void print_help() {
  std::cout
      << "SIDE2 — unified headless daemon, CLI, and rescue TUI binary\n\n"
      << "Usage:\n"
      << "  side2d [daemon] [opts...]        Run headless daemon (default)\n"
      << "      --ws-v2-listen HOST:PORT [--ws-v2-tls]  Optional TCP listener\n"
      << "      --ws-v2-tls-listen HOST:PORT            Dedicated TLS 1.3 listener\n"
      << "      --ws-v2-tls-cert CHAIN --ws-v2-tls-key KEY  WSS PEM files\n"
      << "      --ws-v2-idle-ping-ms MS                 TCP idle check (120000)\n"
      << "  side2d --self-check [--checkpoint <dir> | --state-dir <dir>]\n"
      << "                                   Run pure read-only binary & state self-check\n"
      << "  side2d updater <apply|resume|status> [opts...]\n"
      << "                                   Run external supervised updater helper\n"
      << "  side2d hold [opts...] -- <cmd>   Run detached terminal holder\n"
      << "  side2d tui [opts...] [sid]       Launch console TUI\n"
      << "  side2d ui [launch] [--tui]       Launch console TUI (alias for tui)\n"
      << "  side2d ctl <subcmd> ...          Run CLI / MCP / SSH bridge\n"
      << "  side2d connect | mcp | status | space | tab | shell | run | read | send | "
         "interrupt | register-session | doctor | token | mesh | release | config | ws-serve\n\n"
      << "Symlink aliases:\n"
      << "  side2 [opts...]                  Launches console TUI directly\n"
      << "  side2ctl <subcmd> ...            Runs CLI directly\n";
}

int run_self_check_cli(int argc, char **argv, int start_idx) {
  side2::SelfCheckOptions opts;
  for (int i = start_idx; i < argc; ++i) {
    std::string_view a = argv[i];
    if (a == "-h" || a == "--help") {
      std::cout << "Usage: side2d --self-check [--checkpoint <dir> | --state-dir <dir>] [--require-checkpoint]\n";
      return 0;
    }
    if (a == "--require-checkpoint") {
      opts.require_checkpoint_dir = true;
      continue;
    }
    if (a.starts_with("--checkpoint=")) {
      opts.checkpoint_dir = std::string(a.substr(13));
      continue;
    }
    if (a.starts_with("--state-dir=")) {
      opts.checkpoint_dir = std::string(a.substr(12));
      continue;
    }
    if ((a == "--checkpoint" || a == "--state-dir") && i + 1 < argc) {
      opts.checkpoint_dir = argv[++i];
      continue;
    }
    std::cerr << "side2d --self-check: unknown or incomplete option: " << a << "\n";
    return 1;
  }
  auto res = side2::run_self_check(opts);
  std::cout << side2::to_json(res) << "\n";
  return res.ok ? 0 : 1;
}

bool is_ctl_subcmd(std::string_view s) {
  return s == "connect" || s == "mcp" || s == "status" || s == "space" ||
         s == "tab" || s == "shell" || s == "run" || s == "read" ||
         s == "send" || s == "interrupt" || s == "register-session" ||
         s == "report-agent" || s == "wait" || s == "hook-install" ||
         s == "mcp-install" || s == "term-list" || s == "term-new" ||
         s == "buf-list" || s == "buf-open" || s == "ws-serve" ||
         s == "doctor" || s == "token" || s == "mesh" || s == "release" || s == "config";
}
} // namespace

int main(int argc, char **argv) {
  std::string prog =
      argc > 0 ? std::filesystem::path(argv[0]).filename().string() : "side2d";
  if (prog == "side2") {
    std::vector<char *> fwd;
    fwd.push_back(argv[0]);
    for (int i = 1; i < argc; ++i) {
      std::string_view a = argv[i];
      if (a == "--tui")
        continue;
      if (a == "--gui") {
        std::cerr << "side2: embedded GUI client has been removed (use console TUI without --gui)\n";
        return 1;
      }
      fwd.push_back(argv[i]);
    }
    return side2::side2_tui_main(int(fwd.size()), fwd.data());
  }
  if (prog == "side2ctl") {
    if (argc >= 2) {
      std::string_view sub = argv[1];
      if (sub == "tui") {
        std::vector<char *> fwd;
        fwd.push_back(argv[0]);
        for (int i = 2; i < argc; ++i)
          fwd.push_back(argv[i]);
        return side2::side2_tui_main(int(fwd.size()), fwd.data());
      }
      if (sub == "updater") {
        std::vector<char *> fwd;
        fwd.push_back(argv[0]);
        for (int i = 2; i < argc; ++i)
          fwd.push_back(argv[i]);
        return side2::side2_updater_main(int(fwd.size()), fwd.data());
      }
      if (sub == "--self-check" || sub == "self-check") {
        return run_self_check_cli(argc, argv, 2);
      }
    }
    return side2_ctl_main(argc, argv);
  }

  if (argc < 2)
    return side2_daemon_main(argc, argv);

  std::string_view cmd = argv[1];
  if (cmd == "--help" || cmd == "-h" || cmd == "help") {
    print_help();
    return 0;
  }
  if (cmd == "--self-check" || cmd == "self-check") {
    return run_self_check_cli(argc, argv, 2);
  }
  if (cmd == "updater") {
    std::vector<char *> fwd;
    fwd.push_back(argv[0]);
    for (int i = 2; i < argc; ++i)
      fwd.push_back(argv[i]);
    return side2::side2_updater_main(int(fwd.size()), fwd.data());
  }
  if (cmd == "hold") {
    std::vector<char *> fwd;
    fwd.push_back(argv[0]);
    for (int i = 2; i < argc; ++i)
      fwd.push_back(argv[i]);
    return side2::side2_hold_main(int(fwd.size()), fwd.data());
  }
  if (cmd == "daemon") {
    std::vector<char *> fwd;
    fwd.push_back(argv[0]);
    for (int i = 2; i < argc; ++i)
      fwd.push_back(argv[i]);
    return side2_daemon_main(int(fwd.size()), fwd.data());
  }
  if (cmd == "ctl") {
    std::vector<char *> fwd;
    fwd.push_back(argv[0]);
    for (int i = 2; i < argc; ++i)
      fwd.push_back(argv[i]);
    return side2_ctl_main(int(fwd.size()), fwd.data());
  }
  if (is_ctl_subcmd(cmd)) {
    return side2_ctl_main(argc, argv);
  }
  if (cmd == "tui") {
    std::vector<char *> fwd;
    fwd.push_back(argv[0]);
    for (int i = 2; i < argc; ++i)
      fwd.push_back(argv[i]);
    return side2::side2_tui_main(int(fwd.size()), fwd.data());
  }
  if (cmd == "ui") {
    std::vector<char *> fwd;
    fwd.push_back(argv[0]);
    int i = 2;
    if (i < argc && std::string_view(argv[i]) == "launch")
      ++i;
    for (; i < argc; ++i) {
      std::string_view a = argv[i];
      if (a == "--gui") {
        std::cerr << "side2d: embedded GUI client has been removed (try: side2d tui)\n";
        return 1;
      }
      if (a == "--tui")
        continue;
      fwd.push_back(argv[i]);
    }
    return side2::side2_tui_main(int(fwd.size()), fwd.data());
  }

  // Default: daemon flags like --socket, --state-dir, etc.
  return side2_daemon_main(argc, argv);
}
