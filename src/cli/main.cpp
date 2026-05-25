#include <CLI/CLI.hpp>

#include <cctype>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "lsmdb/storage_engine.h"
#include "lsmdb/utils/logger.h"
#include "lsmdb/utils/version.h"

namespace {

void PrintStatus(const lsmdb::Status &status) {
  if (status.ok()) {
    std::cout << "ok\n";
    return;
  }
  std::cerr << status.ToString() << '\n';
}

int Fail(const lsmdb::Status &status) {
  std::cerr << status.ToString() << '\n';
  return 1;
}

void PrintHelp() {
  std::cout <<
      R"(Commands:
  put <key> <value>       Store a key/value pair
  get <key>               Fetch a value
  delete <key>            Delete a key (tombstone)
  del <key>               Alias for delete
  scan [start [end]]      Ordered range scan (inclusive start, exclusive end)
  flush                   Flush MemTable to an L0 SSTable
  compact                 Run compaction if thresholds are met
  stats                   Show sequence number and per-level file counts
  help                    Show this help
  quit / exit             Leave the interactive shell

One-shot examples:
  lsmdb --db ./data put user:1 alice
  lsmdb --db ./data get user:1
  lsmdb --db ./data scan
  lsmdb --db ./data delete user:1

Enter the shell with:
  lsmdb --db ./data
  lsmdb --db ./data shell
)";
}

// Splits a REPL line into argv-style tokens. Supports "double" and 'single'
// quotes so values can contain spaces.
std::vector<std::string> Tokenize(std::string_view line) {
  std::vector<std::string> tokens;
  std::string current;
  char quote = '\0';

  auto flush = [&]() {
    if (!current.empty() || quote != '\0') {
      tokens.push_back(current);
      current.clear();
    }
  };

  for (std::size_t i = 0; i < line.size(); ++i) {
    const char c = line[i];
    if (quote != '\0') {
      if (c == quote) {
        quote = '\0';
      } else if (c == '\\' && i + 1 < line.size()) {
        current.push_back(line[++i]);
      } else {
        current.push_back(c);
      }
      continue;
    }

    if (c == '"' || c == '\'') {
      quote = c;
      continue;
    }
    if (std::isspace(static_cast<unsigned char>(c))) {
      if (!current.empty()) {
        flush();
      }
      continue;
    }
    current.push_back(c);
  }

  if (quote != '\0') {
    // Unclosed quote: keep what we have so the caller can report a usage error.
    tokens.push_back(current);
  } else if (!current.empty()) {
    flush();
  }
  return tokens;
}

int CmdPut(lsmdb::StorageEngine &db, const std::vector<std::string> &args) {
  if (args.size() < 3) {
    std::cerr << "usage: put <key> <value>\n";
    return 1;
  }
  // Join remaining tokens so `put k hello world` stores "hello world".
  std::string value = args[2];
  for (std::size_t i = 3; i < args.size(); ++i) {
    value.push_back(' ');
    value.append(args[i]);
  }
  if (auto s = db.Put(args[1], value); !s.ok()) {
    return Fail(s);
  }
  PrintStatus(lsmdb::Status::OK());
  return 0;
}

int CmdGet(lsmdb::StorageEngine &db, const std::vector<std::string> &args) {
  if (args.size() != 2) {
    std::cerr << "usage: get <key>\n";
    return 1;
  }
  auto result = db.Get(args[1]);
  if (!result.ok()) {
    if (result.status().IsNotFound()) {
      std::cout << "(not found)\n";
      return 0;
    }
    return Fail(result.status());
  }
  std::cout << result.value() << '\n';
  return 0;
}

int CmdDelete(lsmdb::StorageEngine &db, const std::vector<std::string> &args) {
  if (args.size() != 2) {
    std::cerr << "usage: delete <key>\n";
    return 1;
  }
  if (auto s = db.Delete(args[1]); !s.ok()) {
    return Fail(s);
  }
  PrintStatus(lsmdb::Status::OK());
  return 0;
}

int CmdScan(lsmdb::StorageEngine &db, const std::vector<std::string> &args) {
  if (args.size() > 3) {
    std::cerr << "usage: scan [start [end]]\n";
    return 1;
  }
  const std::string_view start = args.size() >= 2 ? args[1] : "";
  const std::string_view end = args.size() >= 3 ? args[2] : "";

  auto it = db.NewIterator(start, end);
  std::size_t count = 0;
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    std::cout << it->key() << '\t' << it->value() << '\n';
    ++count;
  }
  std::cout << "(" << count << " keys)\n";
  return 0;
}

int CmdFlush(lsmdb::StorageEngine &db, const std::vector<std::string> &) {
  if (auto s = db.Flush(); !s.ok()) {
    return Fail(s);
  }
  PrintStatus(lsmdb::Status::OK());
  return 0;
}

int CmdCompact(lsmdb::StorageEngine &db, const std::vector<std::string> &) {
  if (auto s = db.Compact(); !s.ok()) {
    return Fail(s);
  }
  PrintStatus(lsmdb::Status::OK());
  return 0;
}

int CmdStats(lsmdb::StorageEngine &db, const std::vector<std::string> &) {
  const auto &opts = db.options();
  std::cout << "db_path=" << opts.db_path.string() << '\n'
            << "last_sequence=" << db.LastSequence() << '\n'
            << "sstables=" << db.SSTableCount() << '\n'
            << "immutable_memtable="
            << (db.HasImmutableMemTable() ? "yes" : "no") << '\n'
            << "sync_writes=" << (opts.options.sync_writes ? "true" : "false")
            << '\n'
            << "write_buffer_size=" << opts.options.write_buffer_size << '\n'
            << "size_tiered_threshold=" << opts.options.size_tiered_threshold
            << '\n';
  for (int level = 0; level <= opts.options.max_level; ++level) {
    std::cout << "L" << level << "=" << db.LevelFileCount(level) << '\n';
  }
  return 0;
}

int Dispatch(lsmdb::StorageEngine &db, const std::vector<std::string> &args) {
  if (args.empty()) {
    return 0;
  }
  const auto &cmd = args[0];
  if (cmd == "help" || cmd == "?") {
    PrintHelp();
    return 0;
  }
  if (cmd == "put") {
    return CmdPut(db, args);
  }
  if (cmd == "get") {
    return CmdGet(db, args);
  }
  if (cmd == "delete" || cmd == "del" || cmd == "rm") {
    return CmdDelete(db, args);
  }
  if (cmd == "scan" || cmd == "range") {
    return CmdScan(db, args);
  }
  if (cmd == "flush") {
    return CmdFlush(db, args);
  }
  if (cmd == "compact") {
    return CmdCompact(db, args);
  }
  if (cmd == "stats" || cmd == "status") {
    return CmdStats(db, args);
  }
  if (cmd == "quit" || cmd == "exit" || cmd == "q") {
    return -1; // signal REPL exit
  }
  std::cerr << "unknown command: " << cmd << " (try 'help')\n";
  return 1;
}

int RunRepl(lsmdb::StorageEngine &db) {
  std::cout << "lsmdb " << lsmdb::VersionString() << " interactive shell\n"
            << "database: " << db.options().db_path.string() << '\n'
            << "commands: put get delete scan flush compact stats help\n"
            << "type 'exit' to leave\n";

  std::string line;
  while (true) {
    std::cout << "lsmdb> " << std::flush;
    if (!std::getline(std::cin, line)) {
      std::cout << '\n';
      break;
    }
    const auto args = Tokenize(line);
    if (args.empty()) {
      continue;
    }
    const int rc = Dispatch(db, args);
    if (rc < 0) {
      std::cout << "bye\n";
      break;
    }
  }
  return 0;
}

} // namespace

int main(int argc, char **argv) {
  CLI::App app{"lsmdb — educational LSM-Tree key-value storage engine"};
  argv = app.ensure_utf8(argv);
  app.require_subcommand(0, 1);

  bool show_version = false;
  bool verbose = false;
  std::string db_path = "data";
  bool sync_writes = true;
  std::size_t write_buffer_size = 4 * 1024 * 1024;
  int size_tiered_threshold = 4;

  app.add_flag("-V,--version", show_version, "Print version and exit");
  app.add_flag("-v,--verbose", verbose, "Emit engine info logs on stderr");
  app.add_option("--db", db_path, "Database directory")->capture_default_str();
  app.add_flag("--sync,!--no-sync", sync_writes,
               "fsync the WAL on every write (default: on)")
      ->capture_default_str();
  app.add_option("--write-buffer-size", write_buffer_size,
                 "MemTable flush threshold in bytes")
      ->capture_default_str();
  app.add_option("--compaction-threshold", size_tiered_threshold,
                 "Compact a level once it has this many files")
      ->capture_default_str();

  std::string put_key;
  std::string put_value;
  auto *put_cmd = app.add_subcommand("put", "Store a key/value pair");
  put_cmd->add_option("key", put_key, "Key")->required();
  put_cmd->add_option("value", put_value, "Value")->required();

  std::string get_key;
  auto *get_cmd = app.add_subcommand("get", "Fetch a value by key");
  get_cmd->add_option("key", get_key, "Key")->required();

  std::string delete_key;
  auto *delete_cmd = app.add_subcommand("delete", "Delete a key");
  delete_cmd->add_option("key", delete_key, "Key")->required();
  auto *del_cmd = app.add_subcommand("del", "Alias for delete");
  del_cmd->add_option("key", delete_key, "Key")->required();

  std::string scan_start;
  std::string scan_end;
  auto *scan_cmd = app.add_subcommand(
      "scan", "Ordered range scan (start inclusive, end exclusive)");
  scan_cmd->add_option("start", scan_start, "Optional start key (inclusive)");
  scan_cmd->add_option("end", scan_end, "Optional end key (exclusive)");

  auto *flush_cmd = app.add_subcommand("flush", "Flush MemTable to L0");
  auto *compact_cmd =
      app.add_subcommand("compact", "Run size-tiered compaction if needed");
  auto *stats_cmd =
      app.add_subcommand("stats", "Show sequence number and level file counts");
  auto *shell_cmd =
      app.add_subcommand("shell", "Open the interactive lsmdb shell");
  auto *repl_cmd = app.add_subcommand("repl", "Alias for shell");
  auto *cli_cmd = app.add_subcommand("cli", "Alias for shell");

  CLI11_PARSE(app, argc, argv);

  if (show_version) {
    std::cout << "lsmdb " << lsmdb::VersionString() << '\n';
    return 0;
  }

  lsmdb::Logger::Instance().SetLevel(verbose ? lsmdb::LogLevel::kInfo
                                             : lsmdb::LogLevel::kWarn);

  lsmdb::DBOptions opts;
  opts.db_path = db_path;
  opts.options.sync_writes = sync_writes;
  opts.options.write_buffer_size = write_buffer_size;
  opts.options.size_tiered_threshold = size_tiered_threshold;

  auto opened = lsmdb::StorageEngine::Open(opts);
  if (!opened.ok()) {
    std::cerr << "failed to open " << db_path << ": "
              << opened.status().ToString() << '\n';
    return 1;
  }
  auto &db = opened.value();

  int rc = 0;
  if (*put_cmd) {
    rc = CmdPut(db, {"put", put_key, put_value});
  } else if (*get_cmd) {
    rc = CmdGet(db, {"get", get_key});
  } else if (*delete_cmd || *del_cmd) {
    rc = CmdDelete(db, {"delete", delete_key});
  } else if (*scan_cmd) {
    std::vector<std::string> args{"scan"};
    if (!scan_start.empty()) {
      args.push_back(scan_start);
    }
    if (!scan_end.empty()) {
      args.push_back(scan_end);
    }
    rc = CmdScan(db, args);
  } else if (*flush_cmd) {
    rc = CmdFlush(db, {"flush"});
  } else if (*compact_cmd) {
    rc = CmdCompact(db, {"compact"});
  } else if (*stats_cmd) {
    rc = CmdStats(db, {"stats"});
  } else if (*shell_cmd || *repl_cmd || *cli_cmd ||
             app.get_subcommands().empty()) {
    rc = RunRepl(db);
  }

  if (auto s = db.Close(); !s.ok()) {
    std::cerr << "close failed: " << s.ToString() << '\n';
    return 1;
  }
  return rc < 0 ? 0 : rc;
}
