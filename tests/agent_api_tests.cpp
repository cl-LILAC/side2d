#include "daemon/ops.hpp"
#include <iostream>
#include <stdexcept>

namespace {
using namespace side2;

#define CHECK(expr)                                                            \
  do {                                                                         \
    if (!(expr))                                                               \
      throw std::runtime_error(std::string(__FILE__) + ":" +                   \
                               std::to_string(__LINE__) + " " #expr);           \
  } while (false)

template <class Fn> bool denied(Fn fn) {
  try {
    fn();
  } catch (const PermissionDenied &) {
    return true;
  }
  return false;
}

void metadata_is_read_only() {
  CallerContext caller;
  for (auto scope : {Scope::TermMeta, Scope::TermRead}) {
    caller.scopes = scope | Scope::FleetRoute;
    CHECK(authorize_message(caller, TerminalList{}).kind == OpKind::Read);
    CHECK(authorize_message(caller, AgentStatusList{}).kind == OpKind::Read);
    CHECK(denied([&] { authorize_message(caller, TerminalClearFlags{}); }));
    CHECK(denied([&] { authorize_message(caller, AgentReport{}); }));
    for (bool remote : {false, true}) {
      CHECK(authorize_ws_v2_method(caller, "terminal.list", remote).kind ==
            OpKind::Read);
      CHECK(denied([&] {
        authorize_ws_v2_method(caller, "terminal.clear_flags", remote);
      }));
    }
  }
  caller.scopes = Scope::TermWrite;
  CHECK(authorize_ws_v2_method(caller, "terminal.clear_flags").required_scopes ==
        Scope::TermWrite);
  CHECK(authorize_message(caller, TerminalClearFlags{}).required_scopes ==
        Scope::TermWrite);
  CHECK(authorize_message(caller, AgentReport{}).required_scopes ==
        Scope::TermWrite);
}
} // namespace

int main() {
  try {
    metadata_is_read_only();
    std::cout << "agent_api_tests passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
