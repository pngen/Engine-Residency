#include "arguments.hpp"
#include "coordinator/session.hpp"

#include <cstdint>
#include <cstdio>
#include <string>

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::uint16_t port = 27200;
  std::string state_path;
  bool ok = true, port_given = false;
  for (int i = 1; ok && i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--state" && i + 1 < argc && argv[i + 1][0] != '\0') state_path = argv[++i];
    else if (!port_given) ok = port_given = engine_residency::parseNumber(argv[i], port);
    else ok = false;
  }
  if (!ok) { std::printf("usage: er_coordinator [port-or-0] [--state <file>]\n"); return 2; }
  const int rc = engine_residency::run_coordinator(port, state_path);
  std::printf("coordinator exit %d\n", rc);
  return rc;
}
