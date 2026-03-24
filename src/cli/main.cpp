#include <CLI/CLI.hpp>
#include <iostream>

#include "lsmdb/storage_engine.h"
#include "lsmdb/utils/logger.h"
#include "lsmdb/utils/version.h"

int main(int argc, char** argv) {
  CLI::App app{"lsmdb — educational LSM-Tree key-value storage engine"};
  argv = app.ensure_utf8(argv);

  bool show_version = false;
  std::string db_path = "data";
  app.add_flag("-V,--version", show_version, "Print version and exit");
  app.add_option("--db", db_path, "Database directory")->capture_default_str();

  CLI11_PARSE(app, argc, argv);

  if (show_version) {
    std::cout << "lsmdb " << lsmdb::VersionString() << '\n';
    return 0;
  }

  lsmdb::DBOptions opts;
  opts.db_path = db_path;
  auto opened = lsmdb::StorageEngine::Open(opts);
  if (!opened.ok()) {
    lsmdb::LogError("failed to open db: {}", opened.status().ToString());
    return 1;
  }

  std::cout << "lsmdb " << lsmdb::VersionString() << " opened " << db_path
            << '\n';
  (void)opened.value().Close();
  return 0;
}
