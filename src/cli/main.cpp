#include <CLI/CLI.hpp>
#include <iostream>

#include "lsmdb/utils/logger.h"
#include "lsmdb/utils/version.h"

int main(int argc, char** argv) {
  CLI::App app{"lsmdb — educational LSM-Tree key-value storage engine"};
  argv = app.ensure_utf8(argv);

  bool show_version = false;
  app.add_flag("-V,--version", show_version, "Print version and exit");

  CLI11_PARSE(app, argc, argv);

  if (show_version) {
    std::cout << "lsmdb " << lsmdb::VersionString() << '\n';
    return 0;
  }

  lsmdb::LogInfo("lsmdb {} ready (storage engine not yet wired)",
                 lsmdb::VersionString());
  std::cout << "lsmdb " << lsmdb::VersionString()
            << " — use --help for commands\n";
  return 0;
}
