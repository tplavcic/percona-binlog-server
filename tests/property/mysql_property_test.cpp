// Copyright (c) 2026 Percona and/or its affiliates.
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License, version 2.0,
// as published by the Free Software Foundation.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License, version 2.0, for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program; if not, write to the Free Software
// Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA

// Property-based tests against a real MySQL server (layer D of
// extra/qa/PBT_PLAN.md). Every test case resets the server's binary logs,
// runs a random workload (row changes, multi-statement and rolled back
// transactions, large rows, DDL, FLUSH BINARY LOGS, small max_binlog_size,
// compressed transactions, tagged GTIDs on 8.3+), runs the real
// binlog_server binary ('fetch' / 'pull', killed and restarted) with a
// random configuration and compares the storage with the server:
//  - the stored binlogs are byte-identical to the server's binlog files
//    (the server's open binlog has LOG_EVENT_BINLOG_IN_USE_F set in its
//    FORMAT_DESCRIPTION, which the dump thread clears - as in the MTR test
//    binlog_streaming.binsrv);
//  - 'list' reports the server's binlogs, sizes and (GTID mode) per-file
//    previous / added GTIDs (from SHOW BINLOG EVENTS and gtid_executed);
//  - 'search_by_gtid_set' returns the binlogs holding the GTIDs;
//  - rewrite mode keeps every transaction, in order, in well-formed files;
//  - the replication source listener of 'pull' sends exactly the events
//    the server sends from the same position, and a MySQL replica of the
//    listener catches up with the source;
//  - server restarts / crashes during 'pull' and PURGE BINARY LOGS on the
//    server leave a storage that matches the server (or a fetch that fails
//    cleanly when the server no longer has what the storage needs).
//
// The server: PBT_MYSQL_HOST / _PORT / _USER / _PASSWORD (set by
// run_property_tests.py, which starts a private server with
// extra/qa/mysqld.sh). It must run with log_bin, gtid_mode=ON and
// binlog_checksum=CRC32, and its binlog files must be readable by this
// process. Its binary logs and GTIDs are reset - never point these tests
// at a server whose data matters. The replica properties use a second
// server (PBT_MYSQL_REPLICA_PORT, mysqld.sh --replica), the restart
// properties restart the server with PBT_MYSQLD_CTL (mysqld.sh).

#define BOOST_TEST_MODULE MySqlPropertyTests

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <poll.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <mysql/mysql.h>

#include <zlib.h>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>

#include <boost/test/unit_test.hpp>

#include <boost/json/array.hpp>
#include <boost/json/object.hpp>
#include <boost/json/parse.hpp>
#include <boost/json/serialize.hpp>
#include <boost/json/value.hpp>

#include "binsrv/events/code_type.hpp"
#include "binsrv/events/gtid_tagged_log_body_impl.hpp"
#include "binsrv/gtids/gtid.hpp"
#include "binsrv/gtids/gtid_set.hpp"

#include "common/binlog_server_process.hpp"
#include "common/pbt_helpers.hpp"

#include "util/byte_span.hpp"

namespace {

namespace gs = hegel::generators;
namespace fs = std::filesystem;
namespace json = boost::json;
namespace gtids = binsrv::gtids;

using pbt::process::background_run;
using pbt::process::run;
using pbt::process::run_result;
using pbt::process::temporary_directory;

// ===========================================================================
// MySQL connection
// ===========================================================================
struct server_settings {
  std::string host;
  unsigned port{};
  std::string user;
  std::string password;
};

server_settings settings() {
  const auto host{pbt::detail::env("PBT_MYSQL_HOST")};
  const auto port{pbt::detail::env("PBT_MYSQL_PORT")};
  const auto user{pbt::detail::env("PBT_MYSQL_USER")};
  if (!host || !port || !user) {
    pbt::infrastructure_error(
        "MySQL server not configured: set PBT_MYSQL_HOST / _PORT / _USER / "
        "_PASSWORD (eval \"$(extra/qa/mysqld.sh env)\" after "
        "extra/qa/mysqld.sh start; run_property_tests.py does this)");
  }
  return {*host, static_cast<unsigned>(std::stoul(*port)), *user,
          pbt::detail::env("PBT_MYSQL_PASSWORD").value_or("")};
}

using row = std::vector<std::optional<std::string>>;

class sql_connection {
public:
  sql_connection() : sql_connection(std::nullopt) {}
  // 'port': another server on the same host with the same account (the
  // replica instance)
  explicit sql_connection(std::optional<std::uint16_t> port)
      : handle_{::mysql_init(nullptr)} {
    if (handle_ == nullptr) {
      throw std::runtime_error{"mysql_init failed"};
    }
    auto server{settings()};
    if (port) {
      server.port = *port;
    }
    const unsigned timeout{10U};
    ::mysql_options(handle_, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
    if (::mysql_real_connect(handle_, server.host.c_str(), server.user.c_str(),
                             server.password.c_str(), nullptr, server.port,
                             nullptr, 0) == nullptr) {
      const std::string message{::mysql_error(handle_)};
      ::mysql_close(handle_);
      handle_ = nullptr;
      pbt::infrastructure_error("cannot connect to MySQL at " + server.host +
                                ":" + std::to_string(server.port) + ": " +
                                message);
    }
  }
  sql_connection(const sql_connection &) = delete;
  sql_connection &operator=(const sql_connection &) = delete;
  sql_connection(sql_connection &&) = delete;
  sql_connection &operator=(sql_connection &&) = delete;
  ~sql_connection() {
    if (handle_ != nullptr) {
      ::mysql_close(handle_);
    }
  }

  std::vector<row> query(std::string_view statement) {
    if (::mysql_real_query(handle_, statement.data(),
                           statement.size()) != 0) {
      throw std::runtime_error{"SQL error: " + std::string{statement} + ": " +
                               ::mysql_error(handle_)};
    }
    std::vector<row> rows;
    MYSQL_RES *result{::mysql_store_result(handle_)};
    if (result == nullptr) {
      if (::mysql_field_count(handle_) != 0U) {
        throw std::runtime_error{"SQL error (result): " +
                                 std::string{statement} + ": " +
                                 ::mysql_error(handle_)};
      }
      return rows;
    }
    const auto fields{::mysql_num_fields(result)};
    while (MYSQL_ROW values = ::mysql_fetch_row(result)) {
      const auto *lengths{::mysql_fetch_lengths(result)};
      row current;
      for (unsigned i{0U}; i < fields; ++i) {
        if (values[i] == nullptr) {
          current.emplace_back(std::nullopt);
        } else {
          current.emplace_back(std::string{values[i], lengths[i]});
        }
      }
      rows.push_back(std::move(current));
    }
    ::mysql_free_result(result);
    return rows;
  }

  void exec(std::string_view statement) { std::ignore = query(statement); }

  // the first row as column name -> value (empty if no row)
  std::vector<std::pair<std::string, std::string>>
  first_row_named(std::string_view statement) {
    if (::mysql_real_query(handle_, statement.data(), statement.size()) != 0) {
      throw std::runtime_error{"SQL error: " + std::string{statement} + ": " +
                               ::mysql_error(handle_)};
    }
    std::vector<std::pair<std::string, std::string>> result;
    MYSQL_RES *rows{::mysql_store_result(handle_)};
    if (rows == nullptr) {
      return result;
    }
    const auto fields{::mysql_num_fields(rows)};
    const MYSQL_FIELD *names{::mysql_fetch_fields(rows)};
    if (MYSQL_ROW values = ::mysql_fetch_row(rows)) {
      const auto *lengths{::mysql_fetch_lengths(rows)};
      for (unsigned i{0U}; i < fields; ++i) {
        result.emplace_back(names[i].name,
                            values[i] == nullptr
                                ? std::string{}
                                : std::string{values[i], lengths[i]});
      }
    }
    ::mysql_free_result(rows);
    return result;
  }

  std::string scalar(std::string_view statement) {
    const auto rows{query(statement)};
    if (rows.empty() || rows.front().empty() || !rows.front().front()) {
      return {};
    }
    return *rows.front().front();
  }

private:
  MYSQL *handle_{nullptr};
};

struct server_info {
  int major{};
  int minor{};
  std::string version;
  fs::path binlog_dir;
  std::string gtid_mode;  // @@GLOBAL.gtid_mode (set per case: start_case)

  [[nodiscard]] bool at_least(int ma, int mi) const {
    return major > ma || (major == ma && minor >= mi);
  }
  // tagged GTIDs: MySQL 8.3+ and GTID_MODE=ON (SET gtid_next =
  // 'AUTOMATIC:<tag>')
  [[nodiscard]] bool has_tagged_gtids() const {
    return at_least(8, 3) && gtid_mode == "ON";
  }
  [[nodiscard]] std::string binlog_status_statement() const {
    return at_least(8, 2) ? "SHOW BINARY LOG STATUS" : "SHOW MASTER STATUS";
  }
  [[nodiscard]] std::string reset_statement() const {
    return at_least(8, 2) ? "RESET BINARY LOGS AND GTIDS" : "RESET MASTER";
  }
};

server_info inspect(sql_connection &sql) {
  server_info info;
  info.version = sql.scalar("SELECT @@GLOBAL.version");
  std::istringstream parts{info.version};
  char dot{};
  parts >> info.major >> dot >> info.minor;
  // binlog_checksum / binlog_row_metadata: reset_server() sets them per
  // case (the varied workload changes them)
  if (sql.scalar("SELECT @@GLOBAL.log_bin") != "1" ||
      sql.scalar("SELECT @@GLOBAL.enforce_gtid_consistency") != "ON") {
    pbt::infrastructure_error("the MySQL server must run with log_bin and "
                              "enforce_gtid_consistency=ON "
                              "(extra/qa/mysqld.sh)");
  }
  info.gtid_mode = sql.scalar("SELECT @@GLOBAL.gtid_mode");
  info.binlog_dir =
      fs::path{sql.scalar("SELECT @@GLOBAL.log_bin_basename")}.parent_path();
  std::error_code error;
  if (!fs::is_directory(info.binlog_dir, error)) {
    pbt::infrastructure_error("the server's binlog directory " +
                              info.binlog_dir.string() +
                              " is not readable by the test (the server "
                              "must run on this host)");
  }
  return info;
}

// @@GLOBAL.gtid_mode changes one step at a time (OFF <-> OFF_PERMISSIVE <->
// ON_PERMISSIVE <-> ON); the session must not be replicating
void set_gtid_mode(sql_connection &sql, server_info &info,
                   const std::string &target) {
  static const std::vector<std::string> steps{"OFF", "OFF_PERMISSIVE",
                                              "ON_PERMISSIVE", "ON"};
  const auto position{[](const std::string &mode) {
    return std::ranges::find(steps, mode) - steps.begin();
  }};
  auto current{position(sql.scalar("SELECT @@GLOBAL.gtid_mode"))};
  const auto wanted{position(target)};
  while (current != wanted) {
    current += current < wanted ? 1 : -1;
    sql.exec("SET GLOBAL gtid_mode = " + steps[static_cast<std::size_t>(current)]);
  }
  info.gtid_mode = target;
}

// ends every binlog dump thread of the server (the clients see a
// connection killed by the server)
void kill_dump_threads(sql_connection &sql) {
  for (const auto &dump : sql.query(
           "SELECT id FROM information_schema.processlist "
           "WHERE command LIKE 'Binlog Dump%'")) {
    try {
      sql.exec("KILL " + dump.at(0).value_or("0"));
    } catch (const std::exception &) {
      // already gone
    }
  }
}

// a fresh binary log: no dump threads, the test schema, binlog.000001 only
void reset_server(sql_connection &sql, const server_info &info,
                  std::uint64_t max_binlog_size) {
  kill_dump_threads(sql);
  sql.exec("SET GLOBAL binlog_checksum = 'CRC32'");
  sql.exec("SET GLOBAL binlog_row_metadata = 'MINIMAL'");
  sql.exec("DROP DATABASE IF EXISTS pbt");
  sql.exec("CREATE DATABASE pbt");
  sql.exec("CREATE TABLE pbt.t1 (id INT NOT NULL AUTO_INCREMENT PRIMARY KEY, "
           "v INT NOT NULL, b LONGBLOB) ENGINE=InnoDB");
  sql.exec("SET GLOBAL max_binlog_size = " + std::to_string(max_binlog_size));
  sql.exec(info.reset_statement());
}

// ===========================================================================
// workload
// ===========================================================================
enum class op_kind : std::uint8_t {
  insert_rows,
  transaction,
  rollback,
  large_row,
  ddl,
  flush,
  compressed,
  tagged,
  update_rows,
  delete_rows,
  // the varied workload (workload_set::varied): other event types and
  // server settings
  checksum_switch,   // SET GLOBAL binlog_checksum (rotates the binlog)
  row_metadata,      // SET GLOBAL binlog_row_metadata (TABLE_MAP contents)
  statement_format,  // binlog_format=STATEMENT: QUERY, INTVAR, RAND, USER_VAR
  mixed_format,      // binlog_format=MIXED: an unsafe and a safe statement
  row_image,         // binlog_row_image=MINIMAL / NOBLOB updates and deletes
  rows_query,        // binlog_rows_query_log_events=ON: ROWS_QUERY
  xa,                // XA PREPARE + XA COMMIT / ROLLBACK, XA COMMIT ONE PHASE
  partial_json,      // binlog_row_value_options=PARTIAL_JSON: PARTIAL_UPDATE_ROWS
  myisam,            // a non-transactional table (ends with QUERY COMMIT)
  load_data,         // LOAD DATA in statement format: BEGIN / EXECUTE_LOAD_QUERY
  big_transaction    // a transaction of 80-400 KB (binlog cache spills to disk)
};

// which operations a workload is drawn from
enum class workload_set : std::uint8_t {
  basic,
  // also the operations after delete_rows
  varied,
  // the same without checksum_switch: rewrite mode needs CRC32 checksums
  // (README "replication.rewrite")
  varied_crc32
};

struct operation {
  op_kind kind{};
  int count{};
  std::size_t size{};
  std::string tag;
};

std::string describe(const operation &op) {
  switch (op.kind) {
  case op_kind::insert_rows:
    return "insert " + std::to_string(op.count) + " row(s)";
  case op_kind::transaction:
    return "transaction of " + std::to_string(op.count) + " statement(s)";
  case op_kind::rollback:
    return "rolled back transaction";
  case op_kind::large_row:
    return "insert a " + std::to_string(op.size) + " byte row";
  case op_kind::ddl:
    return op.count == 0 ? "CREATE TABLE" : "DROP TABLE";
  case op_kind::flush:
    return "FLUSH BINARY LOGS";
  case op_kind::compressed:
    return "compressed transaction of " + std::to_string(op.count) + " row(s)";
  case op_kind::tagged:
    return "transaction tagged '" + op.tag + "'";
  case op_kind::update_rows:
    return "update rows with id % 3 = " + std::to_string(op.count);
  case op_kind::delete_rows:
    return "delete " + std::to_string(op.count) + " row(s)";
  case op_kind::checksum_switch:
    return op.count == 0 ? "SET GLOBAL binlog_checksum = NONE"
                         : "SET GLOBAL binlog_checksum = CRC32";
  case op_kind::row_metadata:
    return op.count == 0 ? "SET GLOBAL binlog_row_metadata = MINIMAL"
                         : "SET GLOBAL binlog_row_metadata = FULL";
  case op_kind::statement_format: {
    static const std::array<std::string_view, 5> variants{
        "plain INSERT", "INSERT with a user variable", "INSERT with RAND()",
        "INSERT with LAST_INSERT_ID()", "unsafe UPDATE ... LIMIT"};
    return "binlog_format=STATEMENT: " +
           std::string{variants.at(static_cast<std::size_t>(op.count))};
  }
  case op_kind::mixed_format:
    return "binlog_format=MIXED: INSERT with UUID(), then a plain INSERT";
  case op_kind::row_image:
    return std::string{"binlog_row_image="} + (op.count == 0 ? "MINIMAL" : "NOBLOB") +
           ": UPDATE and DELETE";
  case op_kind::rows_query:
    return "binlog_rows_query_log_events=ON: INSERT";
  case op_kind::xa: {
    static const std::array<std::string_view, 3> variants{
        "XA PREPARE + XA COMMIT", "XA PREPARE + XA ROLLBACK",
        "XA COMMIT ONE PHASE"};
    return std::string{variants.at(static_cast<std::size_t>(op.count))};
  }
  case op_kind::partial_json:
    return "JSON_SET update with binlog_row_value_options=PARTIAL_JSON";
  case op_kind::myisam:
    return std::string{"MyISAM table: "} +
           (op.count == 0 ? "INSERT (row format)" : "INSERT (statement format)");
  case op_kind::load_data:
    return "LOAD DATA INFILE of " + std::to_string(op.count) +
           " row(s) (statement format)";
  case op_kind::big_transaction:
    return std::string{"transaction of "} + std::to_string(op.count) +
           " x 2000 byte rows" + (op.size != 0U ? " (compressed)" : "");
  }
  return "?";
}

std::vector<operation> draw_workload(hegel::TestCase &tc,
                                     const server_info &info,
                                     std::size_t max_operations,
                                     workload_set set = workload_set::basic) {
  std::vector<op_kind> kinds{
      op_kind::insert_rows, op_kind::transaction, op_kind::rollback,
      op_kind::large_row,   op_kind::ddl,         op_kind::flush,
      op_kind::compressed,  op_kind::update_rows, op_kind::delete_rows};
  if (info.has_tagged_gtids()) {
    kinds.push_back(op_kind::tagged);
  }
  if (set != workload_set::basic) {
    kinds.insert(kinds.end(),
                 {op_kind::row_metadata, op_kind::statement_format,
                  op_kind::mixed_format, op_kind::row_image, op_kind::rows_query,
                  op_kind::xa, op_kind::partial_json, op_kind::myisam,
                  op_kind::load_data, op_kind::big_transaction});
    if (set == workload_set::varied) {
      kinds.push_back(op_kind::checksum_switch);
    }
  }
  const auto count{tc.draw(
      "operations", gs::integers<std::size_t>({.max_value = max_operations}))};
  std::vector<operation> result;
  for (std::size_t i{0U}; i < count; ++i) {
    operation op;
    op.kind = tc.draw("kind", gs::sampled_from(kinds));
    switch (op.kind) {
    case op_kind::insert_rows:
    case op_kind::compressed:
      op.count = tc.draw("rows", gs::integers<int>({.min_value = 1,
                                                    .max_value = 5}));
      break;
    case op_kind::transaction:
      op.count = tc.draw("statements", gs::integers<int>({.min_value = 1,
                                                          .max_value = 6}));
      break;
    case op_kind::large_row:
      op.size = tc.draw("row_size", gs::sampled_from<std::size_t>(
                                        {1000U, 5000U, 70000U, 300000U}));
      break;
    case op_kind::ddl:
    case op_kind::update_rows:
      op.count = tc.draw("variant", gs::integers<int>({.min_value = 0,
                                                       .max_value = 2}));
      break;
    case op_kind::delete_rows:
      op.count = tc.draw("rows", gs::integers<int>({.min_value = 1,
                                                    .max_value = 3}));
      break;
    case op_kind::tagged:
      // MySQL lower-cases tags (PBT-004 is about PBS's own parser)
      op.tag = tc.draw("tag", gs::sampled_from<std::string>(
                                  {"alpha", "b_2", "Upper", "t"}));
      break;
    case op_kind::checksum_switch:
    case op_kind::row_metadata:
    case op_kind::row_image:
    case op_kind::myisam:
      op.count = tc.draw("variant", gs::integers<int>({.min_value = 0,
                                                       .max_value = 1}));
      break;
    case op_kind::statement_format:
      op.count = tc.draw("variant", gs::integers<int>({.min_value = 0,
                                                       .max_value = 4}));
      break;
    case op_kind::xa:
      op.count = tc.draw("variant", gs::integers<int>({.min_value = 0,
                                                       .max_value = 2}));
      break;
    case op_kind::load_data:
      op.count = tc.draw("rows", gs::integers<int>({.min_value = 1,
                                                    .max_value = 20}));
      break;
    case op_kind::big_transaction:
      op.count = tc.draw("rows", gs::sampled_from<int>({40, 200}));
      op.size = tc.draw("compressed", gs::booleans()) ? 1U : 0U;
      break;
    default:
      break;
    }
    result.push_back(std::move(op));
  }
  return result;
}

void apply(sql_connection &sql, const operation &op) {
  const auto insert_values{[](int rows) {
    std::string statement{"INSERT INTO pbt.t1 (v, b) VALUES "};
    for (int i{0}; i < rows; ++i) {
      statement += (i == 0 ? "" : ", ") + std::string{"("} +
                   std::to_string(i) + ", REPEAT('r', " +
                   std::to_string(10 * (i + 1)) + "))";
    }
    return statement;
  }};
  switch (op.kind) {
  case op_kind::insert_rows:
    sql.exec(insert_values(op.count));
    break;
  case op_kind::transaction:
    sql.exec("BEGIN");
    for (int i{0}; i < op.count; ++i) {
      switch (i % 3) {
      case 0:
        sql.exec(insert_values(1 + (i % 2)));
        break;
      case 1:
        sql.exec("UPDATE pbt.t1 SET v = v + 1 ORDER BY id DESC LIMIT 2");
        break;
      default:
        sql.exec("DELETE FROM pbt.t1 ORDER BY id LIMIT 1");
        break;
      }
    }
    sql.exec("COMMIT");
    break;
  case op_kind::rollback:
    sql.exec("BEGIN");
    sql.exec(insert_values(2));
    sql.exec("ROLLBACK");
    break;
  case op_kind::large_row:
    sql.exec("INSERT INTO pbt.t1 (v, b) VALUES (7, REPEAT('L', " +
             std::to_string(op.size) + "))");
    break;
  case op_kind::ddl:
    if (op.count == 0) {
      sql.exec("CREATE TABLE IF NOT EXISTS pbt.t2 (id INT PRIMARY KEY, "
               "c VARCHAR(32)) ENGINE=InnoDB");
    } else {
      sql.exec("DROP TABLE IF EXISTS pbt.t2");
    }
    break;
  case op_kind::flush:
    sql.exec("FLUSH BINARY LOGS");
    break;
  case op_kind::compressed:
    sql.exec("SET SESSION binlog_transaction_compression = ON");
    sql.exec(insert_values(op.count));
    sql.exec("SET SESSION binlog_transaction_compression = OFF");
    break;
  case op_kind::tagged:
    sql.exec("SET SESSION gtid_next = 'AUTOMATIC:" + op.tag + "'");
    sql.exec(insert_values(1));
    sql.exec("SET SESSION gtid_next = 'AUTOMATIC'");
    break;
  case op_kind::update_rows:
    sql.exec("UPDATE pbt.t1 SET v = v * 2 + 1 WHERE id % 3 = " +
             std::to_string(op.count));
    break;
  case op_kind::delete_rows:
    sql.exec("DELETE FROM pbt.t1 ORDER BY id DESC LIMIT " +
             std::to_string(op.count));
    break;
  case op_kind::checksum_switch:
    sql.exec(op.count == 0 ? "SET GLOBAL binlog_checksum = 'NONE'"
                           : "SET GLOBAL binlog_checksum = 'CRC32'");
    break;
  case op_kind::row_metadata:
    sql.exec(op.count == 0 ? "SET GLOBAL binlog_row_metadata = 'MINIMAL'"
                           : "SET GLOBAL binlog_row_metadata = 'FULL'");
    break;
  case op_kind::statement_format:
    sql.exec("SET SESSION binlog_format = 'STATEMENT'");
    switch (op.count) {
    case 0:
      sql.exec("INSERT INTO pbt.t1 (v, b) VALUES (1, 'statement')");
      break;
    case 1:
      sql.exec("SET @pbt_value = 42");
      sql.exec("INSERT INTO pbt.t1 (v, b) VALUES (@pbt_value, 'user variable')");
      break;
    case 2:
      sql.exec("INSERT INTO pbt.t1 (v, b) VALUES (FLOOR(RAND() * 1000), 'rand')");
      break;
    case 3:
      sql.exec("INSERT INTO pbt.t1 (v, b) VALUES (LAST_INSERT_ID(), 'intvar')");
      break;
    default:
      // unsafe for statement format: logged as a statement with a warning
      sql.exec("UPDATE pbt.t1 SET v = v + 1 LIMIT 1");
      break;
    }
    sql.exec("SET SESSION binlog_format = 'ROW'");
    break;
  case op_kind::mixed_format:
    sql.exec("SET SESSION binlog_format = 'MIXED'");
    sql.exec("INSERT INTO pbt.t1 (v, b) VALUES (3, UUID())");
    sql.exec("INSERT INTO pbt.t1 (v, b) VALUES (4, 'mixed')");
    sql.exec("SET SESSION binlog_format = 'ROW'");
    break;
  case op_kind::row_image:
    sql.exec(op.count == 0 ? "SET SESSION binlog_row_image = 'MINIMAL'"
                           : "SET SESSION binlog_row_image = 'NOBLOB'");
    sql.exec("UPDATE pbt.t1 SET v = v + 3 WHERE id % 2 = 0");
    sql.exec("DELETE FROM pbt.t1 ORDER BY id LIMIT 1");
    sql.exec("SET SESSION binlog_row_image = 'FULL'");
    break;
  case op_kind::rows_query:
    sql.exec("SET SESSION binlog_rows_query_log_events = ON");
    sql.exec(insert_values(2));
    sql.exec("SET SESSION binlog_rows_query_log_events = OFF");
    break;
  case op_kind::xa: {
    static unsigned xid_counter{0U};
    const auto xid{"'pbt-" + std::to_string(::getpid()) + "-" +
                   std::to_string(++xid_counter) + "'"};
    sql.exec("XA START " + xid);
    sql.exec(insert_values(1));
    sql.exec("XA END " + xid);
    if (op.count == 2) {
      sql.exec("XA COMMIT " + xid + " ONE PHASE");
    } else {
      sql.exec("XA PREPARE " + xid);
      sql.exec((op.count == 0 ? "XA COMMIT " : "XA ROLLBACK ") + xid);
    }
    break;
  }
  case op_kind::partial_json:
    sql.exec("CREATE TABLE IF NOT EXISTS pbt.tj (id INT NOT NULL "
             "AUTO_INCREMENT PRIMARY KEY, j JSON NOT NULL) ENGINE=InnoDB");
    sql.exec("INSERT INTO pbt.tj (j) VALUES "
             "('{\"a\": 1, \"s\": \"abcdefghijklmnopqrstuvwxyz\"}')");
    sql.exec("SET SESSION binlog_row_image = 'MINIMAL'");
    sql.exec("SET SESSION binlog_row_value_options = 'PARTIAL_JSON'");
    sql.exec("UPDATE pbt.tj SET j = JSON_SET(j, '$.a', id + 1), "
             "j = JSON_REPLACE(j, '$.s', 'xy')");
    sql.exec("SET SESSION binlog_row_value_options = ''");
    sql.exec("SET SESSION binlog_row_image = 'FULL'");
    break;
  case op_kind::myisam:
    sql.exec("CREATE TABLE IF NOT EXISTS pbt.tm (id INT NOT NULL "
             "AUTO_INCREMENT PRIMARY KEY, v INT NOT NULL) ENGINE=MyISAM");
    if (op.count == 1) {
      sql.exec("SET SESSION binlog_format = 'STATEMENT'");
    }
    sql.exec("INSERT INTO pbt.tm (v) VALUES (1), (2)");
    sql.exec("SET SESSION binlog_format = 'ROW'");
    break;
  case op_kind::load_data: {
    // read by the server: it runs on this host (secure_file_priv empty,
    // extra/qa/mysqld.sh)
    const auto path{fs::temp_directory_path() /
                    ("pbs-pbt-load-" + std::to_string(::getpid()) + ".tsv")};
    {
      std::ofstream file{path};
      for (int i{0}; i < op.count; ++i) {
        file << i << "\tload-" << i << "\n";
      }
    }
    fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write |
                              fs::perms::group_read | fs::perms::others_read);
    sql.exec("SET SESSION binlog_format = 'STATEMENT'");
    sql.exec("LOAD DATA INFILE '" + path.string() +
             "' INTO TABLE pbt.t1 (v, b)");
    sql.exec("SET SESSION binlog_format = 'ROW'");
    break;
  }
  case op_kind::big_transaction:
    if (op.size != 0U) {
      sql.exec("SET SESSION binlog_transaction_compression = ON");
    }
    sql.exec("BEGIN");
    for (int i{0}; i < op.count; i += 20) {
      std::string statement{"INSERT INTO pbt.t1 (v, b) VALUES "};
      for (int j{0}; j < 20 && i + j < op.count; ++j) {
        statement += (j == 0 ? "(" : ", (") + std::to_string(i + j) +
                     ", REPEAT('B', 2000))";
      }
      sql.exec(statement);
    }
    sql.exec("COMMIT");
    sql.exec("SET SESSION binlog_transaction_compression = OFF");
    break;
  }
}

void apply_all(hegel::TestCase &tc, sql_connection &sql,
               const std::vector<operation> &ops) {
  for (const auto &op : ops) {
    pbt::note(tc, "  " + describe(op));
    apply(sql, op);
  }
}

// ===========================================================================
// binlog_server configuration
// ===========================================================================
struct pbs_options {
  bool gtid_mode{};
  bool verify_checksum{true};
  std::optional<std::string> checkpoint_size;
  std::optional<std::string> checkpoint_interval;
  std::optional<std::string> rewrite_file_size;
  bool s3{false};  // storage.backend s3 (SeaweedFS, PBT_S3_*) instead of file
  // S3 endpoint port PBS connects to instead of PBT_S3_ENDPOINT's (the
  // outage proxy); the oracle still reads through the filer
  std::optional<std::uint16_t> s3_port;
  // MySQL port PBS connects to instead of PBT_MYSQL_PORT (the network fault
  // proxy); the oracle still talks to the server directly
  std::optional<std::uint16_t> mysql_port;
  // storage.encryption: KEK (keyring) and data cipher
  struct encryption_options {
    std::string kek_cipher;
    std::string kek_hex;
    std::string data_cipher;
  };
  std::optional<encryption_options> encryption;
  // connection: another MySQL account and the 'ssl' / 'tls' sections (D22)
  std::optional<std::string> mysql_user;
  std::optional<std::string> mysql_password;
  std::optional<json::object> ssl;
  std::optional<json::object> tls;
  // replication_source: the listener's certificate and key (its 'ssl'
  // section) and require_secure_transport (D25)
  std::optional<std::pair<std::string, std::string>> listener_certificate;
  bool listener_requires_tls{false};
  // connection.read_timeout (default 1 s, so that an idle pull reconnects
  // every second) (D29)
  std::optional<unsigned> read_timeout;
};

std::string describe(const pbs_options &options) {
  std::string result{options.gtid_mode ? "gtid" : "position"};
  result += options.verify_checksum ? ", verify_checksum" : ", no checksum check";
  if (options.checkpoint_size) {
    result += ", checkpoint_size " + *options.checkpoint_size;
  }
  if (options.checkpoint_interval) {
    result += ", checkpoint_interval " + *options.checkpoint_interval;
  }
  if (options.rewrite_file_size) {
    result += ", rewrite file_size " + *options.rewrite_file_size;
  }
  if (options.s3) {
    result += ", S3 storage";
  }
  if (options.mysql_port) {
    result += ", MySQL through the fault proxy";
  }
  if (options.encryption) {
    result += ", encrypted (KEK " + options.encryption->kek_cipher + ", data " +
              options.encryption->data_cipher + ")";
  }
  if (options.mysql_user) {
    result += ", MySQL user " + *options.mysql_user;
  }
  if (options.ssl) {
    result += ", ssl " + json::serialize(*options.ssl);
  }
  if (options.tls) {
    result += ", tls " + json::serialize(*options.tls);
  }
  return result;
}

pbs_options draw_options(hegel::TestCase &tc, std::optional<bool> gtid_mode = {}) {
  pbs_options options;
  options.gtid_mode =
      gtid_mode ? *gtid_mode : tc.draw("gtid_mode", gs::booleans());
  options.verify_checksum = tc.draw("verify_checksum", gs::booleans());
  if (options.gtid_mode) {
    // upstream 4717df9 (PBS-80, PBS-98): GTID mode requires the rewrite
    // section (own binlog names rw.NNNNNN and size-based rotation). Rewrite
    // mode needs CRC32 events and checksum verification: without it is
    // PBT-022 (RewriteModeWithoutChecksumVerificationMySQL).
    options.verify_checksum = true;
    options.rewrite_file_size = tc.draw(
        "rewrite_file_size", gs::sampled_from<std::string>({"1G", "16K", "64K"}));
  }
  if (tc.draw("has_checkpoint_size", gs::booleans())) {
    options.checkpoint_size = tc.draw(
        "checkpoint_size", gs::sampled_from<std::string>({"1", "1K", "64K"}));
  }
  if (tc.draw("has_checkpoint_interval", gs::booleans())) {
    options.checkpoint_interval = "1s";
  }
  // README "storage.encryption": the data cipher must be in CTR mode; the
  // KEK's mode one of ECB / CBC / CTR / GCM; an ECB / CBC KEK can only
  // encrypt file keys whose length is a multiple of 16 bytes. Exact
  // OpenSSL names (PBT-012 / PBT-013 are covered elsewhere).
  if (tc.draw("encrypted", gs::integers<int>({.min_value = 0, .max_value = 2})) == 0) {
    const auto kek_cipher{tc.draw(
        "kek_cipher", gs::sampled_from<std::string>(
                          {"AES-128-ECB", "AES-256-CBC", "AES-256-GCM",
                           "AES-192-CTR", "CAMELLIA-128-CBC"}))};
    const bool block_kek{kek_cipher.ends_with("ECB") || kek_cipher.ends_with("CBC")};
    std::vector<std::string> data_ciphers{"AES-128-CTR", "AES-256-CTR",
                                          "ARIA-128-CTR", "CAMELLIA-256-CTR"};
    if (!block_kek) {
      data_ciphers.emplace_back("AES-192-CTR");
    }
    const auto key_bytes{kek_cipher.find("-128-") != std::string::npos ? 16U
                         : kek_cipher.find("-192-") != std::string::npos ? 24U
                                                                         : 32U};
    std::string kek_hex;
    static constexpr std::string_view digits{"0123456789abcdef"};
    for (std::size_t i{0U}; i < key_bytes * 2U; ++i) {
      kek_hex += digits[(i * 7U + key_bytes) % 16U];
    }
    options.encryption = pbs_options::encryption_options{
        kek_cipher, kek_hex,
        tc.draw("data_cipher", gs::sampled_from(data_ciphers))};
  }
  return options;
}

// S3: the objects are read back independently of PBS, through the
// SeaweedFS filer's plain HTTP interface (PBT_S3_FILER, unsigned; the same
// one extra/qa/seaweedfs.sh uses for its readiness check):
// <filer>/buckets/<bucket>/<prefix>/<object>
// rewrite mode needs CRC32 checksums: in GTID mode the varied workload
// leaves out SET GLOBAL binlog_checksum
workload_set for_options(workload_set set, const pbs_options &options) {
  return options.gtid_mode && set == workload_set::varied ? workload_set::varied_crc32 : set;
}

// the name of the first binlog an empty storage gets from the server:
// rewrite mode (GTID mode) names it rw.000001, position mode keeps the
// server's names
std::string first_binlog_of_empty_storage(const pbs_options &options, sql_connection &sql);

// the first binlog a position-based replica of the listener names: the
// server's first one (position mode), or - GTID (rewrite) mode - the first
// stored one, which pull creates with its first transaction: one
// transaction is committed and the test waits (up to 30 s) until the storage
// lists it. A named binlog the storage does not have yet is refused with
// error 1236 since PBS-120 (PBT-054, covered by D28).
struct pbs_storage;
std::string first_binlog_for_replica(hegel::TestCase &tc, const pbs_options &options,
                                     sql_connection &sql, const pbs_storage &storage);

struct s3_location {
  std::string uri;     // storage.uri (README: http://key:secret@host:port/bucket/path)
  std::string filer;   // <filer>/buckets/<bucket>/<prefix>
};

s3_location s3_location_for(const std::string &prefix,
                            std::optional<std::uint16_t> port = {}) {
  const auto endpoint{pbt::detail::env("PBT_S3_ENDPOINT")};
  const auto access_key{pbt::detail::env("PBT_S3_ACCESS_KEY")};
  const auto secret_key{pbt::detail::env("PBT_S3_SECRET_KEY")};
  const auto bucket{pbt::detail::env("PBT_S3_BUCKET")};
  const auto filer{pbt::detail::env("PBT_S3_FILER")};
  if (!endpoint || !access_key || !secret_key || !bucket || !filer) {
    pbt::infrastructure_error(
        "S3 endpoint not configured: set PBT_S3_ENDPOINT / _ACCESS_KEY / "
        "_SECRET_KEY / _BUCKET / _FILER (extra/qa/seaweedfs.sh env; "
        "run_property_tests.py starts SeaweedFS)");
  }
  const auto scheme_end{endpoint->find("://")};
  if (scheme_end == std::string::npos) {
    pbt::infrastructure_error("PBT_S3_ENDPOINT must be http[s]://host:port");
  }
  auto host_port{endpoint->substr(scheme_end + 3U)};
  if (port) {
    host_port = "127.0.0.1:" + std::to_string(*port);
  }
  return {endpoint->substr(0U, scheme_end + 3U) + *access_key + ":" +
              *secret_key + "@" + host_port + "/" + *bucket + "/" + prefix,
          *filer + "/buckets/" + *bucket + "/" + prefix};
}

// properties without "S3" in their name draw the S3 backend only when an
// endpoint is configured (run_property_tests.py starts SeaweedFS only for
// properties named *S3*, and not at all with --s3 off)
bool s3_available() { return pbt::detail::env("PBT_S3_ENDPOINT").has_value(); }

struct pbs_storage {
  temporary_directory directory{"pbs-pbt-mysql"};
  pbs_options options;
  std::string config_path;
  std::optional<s3_location> s3;

  pbs_storage() = default;
  pbs_storage(const pbs_storage &) = delete;
  pbs_storage &operator=(const pbs_storage &) = delete;
  pbs_storage(pbs_storage &&) = delete;
  pbs_storage &operator=(pbs_storage &&) = delete;
  ~pbs_storage();

  [[nodiscard]] fs::path vault() const { return directory.path() / "vault"; }
  [[nodiscard]] fs::path log() const { return directory.path() / "binsrv.log"; }
  // instance.local_settings_path (where PBS keeps its instance_id file)
  [[nodiscard]] fs::path local_settings() const {
    return directory.path() / "local-settings";
  }
  // the stored binlog file / object
  [[nodiscard]] std::string stored(const std::string &name) const;
  // its plaintext: decrypted independently of PBS (OpenSSL EVP, the KEK of
  // the test's keyring and the envelopes in <binlog>.json) when the storage
  // is encrypted, else the stored bytes
  [[nodiscard]] std::string plaintext(const std::string &name) const;
};

// whether nothing listens on 'port' (and on 'port' + 1) right now: a bind
// to it with SO_REUSEADDR, as pull's acceptor does, succeeds
bool listener_ports_free(std::uint16_t port) {
  for (const std::uint16_t candidate : {port, static_cast<std::uint16_t>(port + 1U)}) {
    const int fd{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    if (fd < 0) {
      return false;
    }
    const int on{1};
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(candidate);
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const bool bound{::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof address) == 0};
    ::close(fd);
    if (!bound) {
      return false;
    }
  }
  return true;
}

std::uint16_t listener_port() {
  // replication_source listener of 'pull'; one per test process (D18's
  // second process uses the next port). Below Linux's ephemeral port range
  // (32768-60999 by default): a port in it can be in use by any outgoing
  // connection on the host. Chosen once per process from the pid, skipping
  // ports something already listens on (Jenkins #40: pull of
  // ListenerSurvivesInvalidDumpRequestsMySQL failed with "bind: Address
  // already in use" on its very first start)
  static const std::uint16_t port{[]() {
    const auto start{static_cast<unsigned>(::getpid()) % 12000U};
    for (unsigned step{0U}; step < 400U; ++step) {
      const auto candidate{static_cast<std::uint16_t>(20000U + (start + step * 37U) % 11998U)};
      if (listener_ports_free(candidate)) {
        return candidate;
      }
    }
    return static_cast<std::uint16_t>(20000U + start);
  }()};
  return port;
}

// one RSA key per test process for the listener (openssl genrsa)
const fs::path &listener_rsa_key() {
  static const fs::path key{[]() {
    const auto path{fs::temp_directory_path() /
                    ("pbs-pbt-rsa-" + std::to_string(::getpid()) + ".pem")};
    std::error_code ignored;
    if (!fs::exists(path, ignored)) {
      const std::string command{"openssl genrsa -out '" + path.string() +
                                "' 2048 >/dev/null 2>&1"};
      // NOLINTNEXTLINE(concurrency-mt-unsafe,cert-env33-c)
      if (std::system(command.c_str()) != 0) {
        pbt::infrastructure_error(
            "cannot generate the listener's RSA key (openssl genrsa)");
      }
    }
    return path;
  }()};
  return key;
}

std::unique_ptr<pbs_storage> make_storage(const pbs_options &options) {
  auto result{std::make_unique<pbs_storage>()};
  result->options = options;
  fs::create_directories(result->vault());
  const auto server{settings()};
  json::object config;
  // README <instance>: mandatory, an existing directory for the instance's
  // own state (the instance_id file); one per storage, inside its directory
  fs::create_directories(result->local_settings());
  config["instance"] =
      json::object{{"local_settings_path", result->local_settings().string()}};
  config["logger"] = json::object{{"level", "info"},
                                  {"file", result->log().string()}};
  // README <telemetry>: on by default in 'pull', which then writes reports to
  // /usr/local/percona/telemetry/pbs, outside $TMPDIR
  config["telemetry"] = json::object{{"enabled", false}};
  config["connection"] = json::object{{"host", server.host},
                                      {"port", options.mysql_port
                                                   ? unsigned{*options.mysql_port}
                                                   : server.port},
                                      {"user", options.mysql_user.value_or(server.user)},
                                      {"password", options.mysql_password.value_or(server.password)},
                                      {"connect_timeout", 10},
                                      {"read_timeout", options.read_timeout.value_or(1U)},
                                      {"write_timeout", 10}};
  if (options.ssl) {
    config["connection"].as_object()["ssl"] = *options.ssl;
  }
  if (options.tls) {
    config["connection"].as_object()["tls"] = *options.tls;
  }
  json::object replication{{"server_id", 4242},
                           {"idle_time", 1},
                           {"verify_checksum", options.verify_checksum},
                           {"mode", options.gtid_mode ? "gtid" : "position"}};
  if (options.rewrite_file_size) {
    replication["rewrite"] = json::object{
        {"base_file_name", "rw"}, {"file_size", *options.rewrite_file_size}};
  }
  config["replication"] = replication;
  // README: server_id / server_uuid are what downstream replicas see (must
  // differ from theirs: the source is 1, the replica 2); without TLS the
  // listener's caching_sha2_password full authentication needs the RSA key
  config["replication_source"] = json::object{
      {"port", listener_port()},
      {"server_id", 142},
      {"server_uuid", "00000000-0000-0000-0000-00000000008e"},
      {"auth_rsa_private_key", listener_rsa_key().string()},
      // README: true needs the 'ssl' section (D25)
      {"require_secure_transport", options.listener_requires_tls},
      {"read_timeout", 5},
      {"write_timeout", 5},
      {"authentication", json::object{{"user", "replica"},
                                      {"password", "replica-password"},
                                      {"plugin", "caching_sha2_password"}}}};
  if (options.listener_certificate) {
    config["replication_source"].as_object()["ssl"] =
        json::object{{"cert", options.listener_certificate->first},
                     {"key", options.listener_certificate->second}};
  }
  json::object storage{{"backend", "file"},
                       {"uri", "file://" + result->vault().generic_string()}};
  if (options.s3) {
    result->s3 = s3_location_for(result->directory.path().filename().string(),
                                 options.s3_port);
    storage["backend"] = "s3";
    storage["uri"] = result->s3->uri;
    // partially uploaded binlogs: inside the test's directory ($TMPDIR)
    fs::create_directories(result->directory.path() / "s3-buffer");
    storage["fs_buffer_directory"] =
        (result->directory.path() / "s3-buffer").string();
  }
  if (options.checkpoint_size) {
    storage["checkpoint_size"] = *options.checkpoint_size;
  }
  if (options.checkpoint_interval) {
    storage["checkpoint_interval"] = *options.checkpoint_interval;
  }
  if (options.encryption) {
    const auto keyring_path{result->directory.path() / "keyring.json"};
    std::ofstream{keyring_path} << json::serialize(json::object{
        {"version", 1},
        {"keys", json::array{json::object{{"id", "pbt-kek"},
                                          {"cipher", options.encryption->kek_cipher},
                                          {"data_hex", options.encryption->kek_hex}}}}});
    config["keyring"] = json::object{{"uri", "file://" + keyring_path.string()}};
    storage["encryption"] = json::object{{"format", "generic"},
                                         {"kek_id", "pbt-kek"},
                                         {"cipher", options.encryption->data_cipher}};
  }
  config["storage"] = storage;
  result->config_path = (result->directory.path() / "config.json").string();
  std::ofstream{result->config_path} << json::serialize(config);
  return result;
}

std::string log_tail(const pbs_storage &storage, std::size_t lines = 25U) {
  std::ifstream input{storage.log()};
  std::vector<std::string> all;
  for (std::string line; std::getline(input, line);) {
    all.push_back(std::move(line));
  }
  std::string result;
  for (auto i{all.size() > lines ? all.size() - lines : 0U}; i < all.size();
       ++i) {
    result += "\n    | " + all[i];
  }
  return result;
}

void fetch(hegel::TestCase &tc, const pbs_storage &storage) {
  const auto result{run({"fetch", storage.config_path})};
  if (result.signaled || result.exit_code != 0) {
    pbt::note(tc, "binlog_server log:" + log_tail(storage));
  }
  pbt::require(!result.signaled && result.exit_code == 0,
               "binlog_server fetch failed (" + result.describe() + ")");
}

json::object list(hegel::TestCase &tc, const pbs_storage &storage) {
  const auto result{run({"list", storage.config_path})};
  pbt::require(!result.signaled && result.exit_code == 0,
               "binlog_server list failed (" + result.describe() + "): " +
                   result.output);
  json::value parsed;
  try {
    parsed = json::parse(result.output);
  } catch (const std::exception &e) {
    pbt::note(tc, "list output: " + result.output);
    pbt::fail(std::string{"list output is not JSON: "} + e.what());
  }
  return parsed.as_object();
}

// ===========================================================================
// binlog files
// ===========================================================================
std::string read_file(const fs::path &path) {
  std::ifstream input{path, std::ios::binary};
  if (!input) {
    throw std::runtime_error{"cannot read " + path.string()};
  }
  std::ostringstream content;
  content << input.rdbuf();
  return std::move(content).str();
}

std::string read_file_if_exists(const fs::path &path) {
  std::error_code error;
  return fs::exists(path, error) ? read_file(path) : std::string{};
}

// curl, as extra/qa/seaweedfs.sh uses it
int run_curl(const std::string &arguments) {
  const std::string command{"curl --silent --show-error --max-time 60 " +
                            arguments + " >/dev/null 2>&1"};
  // NOLINTNEXTLINE(concurrency-mt-unsafe,cert-env33-c)
  return std::system(command.c_str());
}

// the storage's objects with their sizes, for failure notes: the vault
// directory, or the S3 prefix listed through the SeaweedFS filer
std::string storage_objects_text(const pbs_storage &storage) {
  std::string result;
  if (!storage.s3) {
    std::error_code error;
    std::vector<std::string> names;
    for (const auto &entry : fs::directory_iterator{storage.vault(), error}) {
      names.push_back(entry.path().filename().string() + "(" +
                      std::to_string(entry.is_regular_file() ? entry.file_size() : 0U) +
                      ")");
    }
    std::ranges::sort(names);
    for (const auto &name : names) {
      result += name + " ";
    }
    return result;
  }
  const std::string command{"curl --silent --max-time 30 -H 'Accept: application/json' '" +
                            storage.s3->filer + "/?limit=1000' 2>/dev/null"};
  // NOLINTNEXTLINE(cert-env33-c)
  FILE *pipe{::popen(command.c_str(), "r")};
  if (pipe == nullptr) {
    return "(cannot list the S3 prefix)";
  }
  std::string output;
  std::array<char, 4096> chunk{};
  while (const auto count{std::fread(chunk.data(), 1U, chunk.size(), pipe)}) {
    output.append(chunk.data(), count);
  }
  ::pclose(pipe);
  try {
    const auto listing{json::parse(output).as_object()};
    if (const auto *entries{listing.if_contains("Entries")};
        entries != nullptr && entries->is_array()) {
      for (const auto &entry : entries->as_array()) {
        const auto &object{entry.as_object()};
        std::string name{object.at("FullPath").as_string()};
        name = name.substr(name.rfind('/') + 1U);
        std::uint64_t size{0U};
        if (const auto *size_value{object.if_contains("FileSize")}; size_value != nullptr) {
          size = size_value->to_number<std::uint64_t>();
        }
        result += name + "(" + std::to_string(size) + ") ";
      }
    }
  } catch (const std::exception &) {
    return "(S3 listing: " + output.substr(0U, 300U) + ")";
  }
  return result.empty() ? std::string{"(no objects)"} : result;
}

std::string pbs_storage::stored(const std::string &name) const {
  if (!s3) {
    return read_file(vault() / name);
  }
  const auto target{directory.path() / ("downloaded." + name)};
  std::error_code ignored;
  fs::remove(target, ignored);
  if (run_curl("--fail --output '" + target.string() + "' '" + s3->filer +
               "/" + name + "'") != 0) {
    throw std::runtime_error{"cannot read the S3 object " + name +
                             " through the SeaweedFS filer"};
  }
  auto content{read_file(target)};
  fs::remove(target, ignored);
  return content;
}

namespace {

std::string from_hex(std::string_view text) {
  const auto digit{[](char value) -> int {
    if (value >= '0' && value <= '9') {
      return value - '0';
    }
    if (value >= 'a' && value <= 'f') {
      return value - 'a' + 10;
    }
    if (value >= 'A' && value <= 'F') {
      return value - 'A' + 10;
    }
    throw std::invalid_argument{"invalid hex digit"};
  }};
  std::string result;
  for (std::size_t i{0U}; i + 1U < text.size(); i += 2U) {
    result += static_cast<char>((digit(text[i]) << 4) | digit(text[i + 1U]));
  }
  return result;
}

std::string evp_decrypt(const std::string &cipher_name, const std::string &key,
                        const std::string &iv, const std::string &tag,
                        const std::string &input) {
  const EVP_CIPHER *cipher{EVP_get_cipherbyname(cipher_name.c_str())};
  pbt::require(cipher != nullptr, "oracle: unknown cipher " + cipher_name);
  const std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx{
      EVP_CIPHER_CTX_new(), &EVP_CIPHER_CTX_free};
  // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
  const auto *key_bytes{reinterpret_cast<const unsigned char *>(key.data())};
  const auto *iv_bytes{iv.empty() ? nullptr
                                  : reinterpret_cast<const unsigned char *>(iv.data())};
  pbt::require(EVP_DecryptInit_ex(ctx.get(), cipher, nullptr, key_bytes,
                                  iv_bytes) == 1,
               "oracle: EVP_DecryptInit_ex");
  EVP_CIPHER_CTX_set_padding(ctx.get(), 0);
  std::string output(input.size() + 32U, '\0');
  int length{0};
  pbt::require(EVP_DecryptUpdate(ctx.get(),
                                 reinterpret_cast<unsigned char *>(output.data()),
                                 &length,
                                 reinterpret_cast<const unsigned char *>(input.data()),
                                 static_cast<int>(input.size())) == 1,
               "oracle: EVP_DecryptUpdate");
  auto total{static_cast<std::size_t>(length)};
  if (!tag.empty()) {
    std::string tag_copy{tag};
    pbt::require(EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_AEAD_SET_TAG,
                                     static_cast<int>(tag_copy.size()),
                                     tag_copy.data()) == 1,
                 "oracle: set tag");
  }
  pbt::require(EVP_DecryptFinal_ex(
                   ctx.get(),
                   reinterpret_cast<unsigned char *>(output.data()) + total,
                   &length) == 1,
               "oracle: EVP_DecryptFinal_ex (file key authentication)");
  // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
  total += static_cast<std::size_t>(length);
  output.resize(total);
  return output;
}

std::string optional_hex(const json::object &object, std::string_view key) {
  const auto *value{object.if_contains(key)};
  if (value == nullptr || value->is_null()) {
    return {};
  }
  return from_hex(value->as_string());
}

} // namespace

// README: file key = KEK-decrypt(file_key_envelope), data =
// <file_data_envelope.cipher>-decrypt(file key, iv) from offset 0
std::string pbs_storage::plaintext(const std::string &name) const {
  auto data{stored(name)};
  if (!options.encryption) {
    return data;
  }
  const auto metadata{json::parse(stored(name + ".json")).as_object()};
  const auto *encryption{metadata.if_contains("encryption")};
  pbt::require(encryption != nullptr && encryption->is_object(),
               "binlog " + name + " of an encrypted storage has no "
               "encryption envelopes in its metadata");
  const auto &key_envelope{encryption->as_object().at("file_key_envelope").as_object()};
  const auto &data_envelope{encryption->as_object().at("file_data_envelope").as_object()};
  pbt::require_equal(std::string{key_envelope.at("kek_id").as_string()},
                     std::string{"pbt-kek"}, "file_key_envelope.kek_id of " + name);
  pbt::require_equal(std::string{data_envelope.at("cipher").as_string()},
                     options.encryption->data_cipher,
                     "file_data_envelope.cipher of " + name);
  const auto file_key{evp_decrypt(options.encryption->kek_cipher,
                                  from_hex(options.encryption->kek_hex),
                                  optional_hex(key_envelope, "iv_hex"),
                                  optional_hex(key_envelope, "tag_hex"),
                                  from_hex(key_envelope.at("data_hex").as_string()))};
  return evp_decrypt(options.encryption->data_cipher, file_key,
                     from_hex(data_envelope.at("iv_hex").as_string()), {}, data);
}

pbs_storage::~pbs_storage() {
  if (s3) {
    // every case uses its own prefix: remove it, the bucket is shared
    std::ignore = run_curl("-X DELETE '" + s3->filer + "/?recursive=true'");
  }
}

// the server's binlog file as the dump thread sends it: in-use flag of the
// FORMAT_DESCRIPTION (common header flags at offset 4 + 17) cleared
std::string server_file(const server_info &info, const std::string &name) {
  auto content{read_file(info.binlog_dir / name)};
  constexpr std::size_t flags_offset{4U + 17U};
  if (content.size() > flags_offset) {
    content[flags_offset] = static_cast<char>(
        static_cast<unsigned char>(content[flags_offset]) & 0xFEU);
  }
  return content;
}

struct server_binlog {
  std::string name;
  std::uint64_t size{};
};

std::vector<server_binlog> server_binlogs(sql_connection &sql) {
  std::vector<server_binlog> result;
  for (const auto &item : sql.query("SHOW BINARY LOGS")) {
    result.push_back({item.at(0).value_or(""), std::stoull(item.at(1).value_or("0"))});
  }
  return result;
}

std::string first_binlog_of_empty_storage(const pbs_options &options, sql_connection &sql) {
  return options.gtid_mode ? std::string{"rw.000001"} : server_binlogs(sql).front().name;
}

std::string strip_spaces(std::string text) {
  std::erase_if(text, [](char c) { return c == ' ' || c == '\n' || c == '\r'; });
  return text;
}

gtids::gtid_set server_previous_gtids(sql_connection &sql,
                                      const std::string &name) {
  const auto rows{
      sql.query("SHOW BINLOG EVENTS IN '" + name + "' LIMIT 1, 1")};
  if (rows.empty() || rows.front().at(2).value_or("") != "Previous_gtids") {
    throw std::runtime_error{"no Previous_gtids event in " + name};
  }
  return gtids::gtid_set{strip_spaces(rows.front().at(5).value_or(""))};
}

gtids::gtid_set server_executed(sql_connection &sql) {
  return gtids::gtid_set{strip_spaces(sql.scalar("SELECT @@GLOBAL.gtid_executed"))};
}

std::uint32_t le32(const std::string &data, std::size_t offset) {
  std::uint32_t value{0U};
  for (std::size_t i{0U}; i < 4U; ++i) {
    value |= static_cast<std::uint32_t>(
                 static_cast<unsigned char>(data[offset + i]))
             << (8U * i);
  }
  return value;
}

std::string uuid_text(const std::string &data, std::size_t offset) {
  static constexpr std::string_view digits{"0123456789abcdef"};
  std::string result;
  for (std::size_t i{0U}; i < 16U; ++i) {
    if (i == 4U || i == 6U || i == 8U || i == 10U) {
      result += '-';
    }
    const auto byte{static_cast<unsigned char>(data[offset + i])};
    result += digits[byte >> 4U];
    result += digits[byte & 0x0FU];
  }
  return result;
}

constexpr std::uint8_t stop_event{3U};
constexpr std::uint8_t rotate_event{4U};
constexpr std::uint8_t format_description_event{15U};
constexpr std::uint8_t previous_gtids_event{35U};
constexpr std::uint8_t gtid_event{33U};
constexpr std::uint8_t anonymous_gtid_event{34U};
constexpr std::uint8_t gtid_tagged_event{42U};

struct walked_file {
  std::vector<std::uint8_t> types;
  std::vector<std::string> untagged_gtids;  // "uuid:gno", in file order
  std::size_t transactions{};               // GTID / tagged / anonymous events
  std::size_t last_event_size{};
  std::vector<std::size_t> offsets;  // start of every event
  std::uint32_t min_timestamp{};     // over every event (0: no event)
  std::uint32_t max_timestamp{};
  bool checksummed{true};            // the FORMAT_DESCRIPTION's algorithm
};

// Walks the events of a binlog file with an independent reader: magic,
// event sizes, log_pos (= end of the event) and CRC32 footers. The
// FORMAT_DESCRIPTION names the checksum algorithm of the events after it
// (the byte before its own CRC32, which it always has): binlog_checksum =
// NONE binlogs have no footer on any other event. Violations are reported
// with 'what'.
walked_file walk(const std::string &data, const std::string &what) {
  pbt::require(data.size() >= 4U && data.compare(0U, 4U, "\xFE" "bin") == 0,
               what + ": binlog magic");
  walked_file result;
  std::size_t offset{4U};
  constexpr std::size_t header_size{19U};
  bool checksummed{true};  // until a FORMAT_DESCRIPTION says otherwise
  while (offset < data.size()) {
    pbt::require(data.size() - offset >= header_size,
                 what + ": truncated event header at offset " +
                     std::to_string(offset));
    const auto type{static_cast<std::uint8_t>(data[offset + 4U])};
    const auto size{le32(data, offset + 9U)};
    const auto log_pos{le32(data, offset + 13U)};
    const bool has_footer{checksummed || type == format_description_event};
    // footer: CRC32 (4 bytes); a FORMAT_DESCRIPTION also has the algorithm
    // byte before it (a STOP event is just header + footer: 23 bytes)
    const std::size_t minimum_size{
        header_size + (has_footer ? 4U : 0U) +
        (type == format_description_event ? 1U : 0U)};
    pbt::require(size >= minimum_size && size <= data.size() - offset,
                 what + ": event size " + std::to_string(size) +
                     " at offset " + std::to_string(offset));
    pbt::require_equal(static_cast<std::size_t>(log_pos), offset + size,
                       what + ": log_pos of the event at offset " +
                           std::to_string(offset));
    if (has_footer) {
      const auto *bytes{reinterpret_cast<const Bytef *>(data.data() + offset)};
      const auto crc{static_cast<std::uint32_t>(
          ::crc32(0UL, bytes, size - 4U))};
      pbt::require_equal(crc, le32(data, offset + size - 4U),
                         what + ": CRC32 of the event at offset " +
                             std::to_string(offset) + " (type " +
                             std::to_string(type) + ")");
    }
    if (type == format_description_event) {
      const auto algorithm{static_cast<unsigned char>(data[offset + size - 5U])};
      pbt::require(algorithm <= 1U, what + ": checksum algorithm " +
                                        std::to_string(algorithm) +
                                        " in the FORMAT_DESCRIPTION");
      checksummed = algorithm == 1U;
      result.checksummed = checksummed;
    }
    result.types.push_back(type);
    result.offsets.push_back(offset);
    const auto timestamp{le32(data, offset)};
    result.min_timestamp = result.types.size() == 1U
                               ? timestamp
                               : std::min(result.min_timestamp, timestamp);
    result.max_timestamp = std::max(result.max_timestamp, timestamp);
    result.last_event_size = size;
    if (type == gtid_event) {
      // post header: flags (1), uuid (16), gno (8)
      const auto body{offset + header_size};
      std::uint64_t gno{0U};
      for (std::size_t i{0U}; i < 8U; ++i) {
        gno |= static_cast<std::uint64_t>(
                   static_cast<unsigned char>(data[body + 17U + i]))
               << (8U * i);
      }
      result.untagged_gtids.push_back(uuid_text(data, body + 1U) + ":" +
                                      std::to_string(gno));
    }
    if (type == gtid_event || type == gtid_tagged_event ||
        type == anonymous_gtid_event) {
      ++result.transactions;
    }
    offset += size;
  }
  return result;
}

std::string first_difference(const std::string &expected,
                             const std::string &actual) {
  const auto common{std::min(expected.size(), actual.size())};
  std::size_t position{0U};
  while (position < common && expected[position] == actual[position]) {
    ++position;
  }
  // up to 8 bytes from there, in hex
  const auto hex_at{[position](const std::string &data) {
    static constexpr std::string_view digits{"0123456789abcdef"};
    std::string text;
    for (std::size_t i{position}; i < data.size() && i < position + 8U; ++i) {
      const auto byte{static_cast<unsigned char>(data[i])};
      text += digits[byte >> 4U];
      text += digits[byte & 0x0FU];
    }
    return text.empty() ? std::string{"-"} : text;
  }};
  return "first difference at offset " + std::to_string(position) +
         " (server " + std::to_string(expected.size()) + " bytes, stored " +
         std::to_string(actual.size()) + " bytes; server " + hex_at(expected) +
         ", stored " + hex_at(actual) + ")";
}

// ===========================================================================
// oracles
// ===========================================================================

// PBT-020: after the FORMAT_DESCRIPTION / PREVIOUS_GTIDS of a new binlog
// the reader is not at a transaction boundary, so a fetch / pull that ends
// before the first transaction of the server's newest binlog stores that
// binlog as the 4-byte magic only. In position mode the next run stores
// the rest; in GTID mode the server may start the next dump at a newer
// binlog (auto-positioning), and the 4-byte binlog stays as it is.
// 'tolerated' accepts exactly that (checked strictly by
// FetchStoresBinlogWithoutTransactionsMySQL) so that the other properties
// are not dominated by it.
//
// PBT-033: in GTID mode a binlog that the storage has up to its last
// transaction never gets the server's final ROTATE (rotation) or STOP
// (server shutdown) event: the next dump starts at the new binlog
// (auto-positioning).
// Checked strictly by GtidResumeStoresRotateEventMySQL.
struct tolerances {
  bool pbt_020{true};
  bool pbt_033{true};
  // the storage was purged (purge_binlogs): the server's binlogs before the
  // first stored one are not expected in it
  bool storage_purged{false};
  // the server purged binlogs the storage still has (GTID mode: the
  // server's transactions are the end of the stored ones)
  bool server_purged{false};
};

// a transaction as rewrite mode keeps it: its GTID (empty for a tagged or
// anonymous one) and its events, each without the log_pos field of its
// header (bytes 13 - 16, rewritten) and without its CRC32 footer
struct normalized_transaction {
  std::string gtid;
  std::vector<std::string> events;
};

std::vector<normalized_transaction> normalized_transactions(const std::string &data,
                                                            const std::string &what) {
  std::vector<normalized_transaction> result;
  if (data.size() <= 4U) {
    return result;
  }
  const auto walked{walk(data, what)};
  const std::size_t footer{walked.checksummed ? 4U : 0U};
  std::size_t untagged{0U};
  bool open{false};
  for (std::size_t i{0U}; i < walked.types.size(); ++i) {
    const auto type{walked.types[i]};
    const auto offset{walked.offsets[i]};
    const auto end{i + 1U < walked.offsets.size() ? walked.offsets[i + 1U] : data.size()};
    if (type == gtid_event || type == gtid_tagged_event || type == anonymous_gtid_event) {
      result.push_back({type == gtid_event ? walked.untagged_gtids[untagged++] : std::string{},
                        {}});
      open = true;
    } else if (type == format_description_event || type == previous_gtids_event ||
               type == rotate_event || type == stop_event) {
      open = false;
      continue;
    }
    if (!open || end - offset < 17U + footer) {
      continue;
    }
    std::string event{data.substr(offset, 13U)};
    event += data.substr(offset + 17U, end - offset - 17U - footer);
    // rewrite mode recomputes the logical clock of each transaction for the
    // binlog file it writes it to (MySQL's last_committed / sequence_number
    // are per file): left out of the comparison. GTID_LOG / ANONYMOUS_GTID:
    // body bytes 26 - 41 (here 41 - 56, after the 13 header bytes kept and
    // log_pos removed); a tagged GTID event serializes them among its
    // fields, so only its type is compared (its GTID is in the set check)
    if (type == gtid_event || type == anonymous_gtid_event) {
      constexpr std::size_t clock_begin{13U + 2U + 26U};
      constexpr std::size_t clock_end{clock_begin + 16U};
      if (event.size() >= clock_end) {
        std::fill(event.begin() + static_cast<std::ptrdiff_t>(clock_begin),
                  event.begin() + static_cast<std::ptrdiff_t>(clock_end), '\0');
      }
    } else if (type == gtid_tagged_event) {
      event.resize(13U);
    }
    result.back().events.push_back(std::move(event));
  }
  return result;
}

std::string transaction_label(const normalized_transaction &transaction, std::size_t index) {
  return "#" + std::to_string(index) + " (" +
         (transaction.gtid.empty() ? std::string{"tagged / anonymous"} : transaction.gtid) + ", " +
         std::to_string(transaction.events.size()) + " events)";
}

// GTID mode (always rewrite mode since upstream 4717df9): the stored
// binlogs hold the server's transactions, in order, each exactly once,
// event by event (except log_pos and the CRC32 footer, which rewrite mode
// recomputes), in well-formed files (walk(): magic, sizes, log_pos, CRC32);
// 'list' reports per-file previous / added GTIDs that chain up to the
// server's gtid_executed, and the files' min / max timestamps.
void require_storage_holds_server_transactions(hegel::TestCase &tc, sql_connection &sql,
                                               const server_info &info,
                                               const pbs_storage &storage,
                                               tolerances tolerate) {
  std::vector<normalized_transaction> on_server;
  for (const auto &binlog : server_binlogs(sql)) {
    auto transactions{normalized_transactions(server_file(info, binlog.name),
                                              "server " + binlog.name)};
    on_server.insert(on_server.end(), std::make_move_iterator(transactions.begin()),
                     std::make_move_iterator(transactions.end()));
  }
  const auto response{list(tc, storage)};
  pbt::require_equal(std::string{response.at("status").as_string()},
                     std::string{"success"}, "list status");
  std::vector<normalized_transaction> stored;
  gtids::gtid_set stored_gtids;
  bool first_file{true};
  for (const auto &value : response.at("result").as_array()) {
    const auto &item{value.as_object()};
    const std::string name{item.at("name").as_string()};
    const auto data{storage.plaintext(name)};
    pbt::require_equal(std::uint64_t{data.size()}, item.at("size").to_number<std::uint64_t>(),
                       "list: size of " + name);
    auto transactions{normalized_transactions(data, "stored " + name)};
    stored.insert(stored.end(), std::make_move_iterator(transactions.begin()),
                  std::make_move_iterator(transactions.end()));
    const gtids::gtid_set previous{std::string_view{item.at("previous_gtids").as_string()}};
    // the first binlog's previous_gtids: what the server had purged when
    // the storage was started (the collector sets it from gtid_purged)
    if (!first_file) {
      pbt::require_equal(previous, stored_gtids, "list: previous_gtids of " + name);
    }
    stored_gtids = previous;
    stored_gtids += gtids::gtid_set{std::string_view{item.at("added_gtids").as_string()}};
    first_file = false;
  }
  const auto &longer{tolerate.server_purged ? stored : on_server};
  const auto &shorter{tolerate.server_purged ? on_server : stored};
  const bool tail_only{tolerate.server_purged || tolerate.storage_purged};
  const auto skip{tail_only && longer.size() >= shorter.size() ? longer.size() - shorter.size()
                                                               : std::size_t{0U}};
  if (!tail_only || longer.size() < shorter.size()) {
    if (stored.size() != on_server.size()) {
      pbt::note(tc, "storage objects: " + storage_objects_text(storage));
    }
    pbt::require_equal(stored.size(), on_server.size(),
                       "number of stored transactions = the server's");
  }
  for (std::size_t i{0U}; i < shorter.size(); ++i) {
    const auto &expected{tolerate.server_purged ? stored[skip + i] : on_server[skip + i]};
    const auto &actual{tolerate.server_purged ? on_server[i] : stored[i]};
    const auto &server_side{tolerate.server_purged ? actual : expected};
    const auto &stored_side{tolerate.server_purged ? expected : actual};
    if (server_side.gtid != stored_side.gtid || server_side.events != stored_side.events) {
      std::string detail{"server " + transaction_label(server_side, i) + ", stored " +
                         transaction_label(stored_side, i)};
      for (std::size_t e{0U};
           e < std::min(server_side.events.size(), stored_side.events.size()); ++e) {
        if (server_side.events[e] != stored_side.events[e]) {
          detail += "; event " + std::to_string(e) + ": " +
                    first_difference(server_side.events[e], stored_side.events[e]);
          break;
        }
      }
      pbt::fail("stored transactions differ from the server's (in order, event by event): " +
                detail);
    }
  }
  if (!tolerate.storage_purged) {
    pbt::require_equal(stored_gtids, server_executed(sql),
                       "stored GTIDs (list) = the server's gtid_executed");
  }
}

// the storage holds exactly the server's binlogs, byte for byte, and 'list'
// reports them. GTID mode (rewrite mode): require_storage_holds_server_transactions.
// Stored binlogs named in 'ignore_stored' (purged on the server) are left
// out.
void require_storage_matches_server(
    hegel::TestCase &tc, sql_connection &sql, const server_info &info,
    const pbs_storage &storage, tolerances tolerate = {},
    const std::vector<std::string> &ignore_stored = {}) {
  if (storage.options.gtid_mode) {
    if (!ignore_stored.empty()) {
      tolerate.server_purged = true;
    }
    require_storage_holds_server_transactions(tc, sql, info, storage, tolerate);
    return;
  }
  auto binlogs{server_binlogs(sql)};
  const auto response{list(tc, storage)};
  pbt::require_equal(std::string{response.at("status").as_string()},
                     std::string{"success"}, "list status");
  json::array stored_items;
  for (const auto &item : response.at("result").as_array()) {
    if (std::ranges::find(ignore_stored,
                          std::string{item.at("name").as_string()}) ==
        ignore_stored.end()) {
      stored_items.push_back(item);
    }
  }
  // GTID auto-positioning: the server starts the dump at the newest binlog
  // whose PREVIOUS_GTIDS is a subset of the client's GTID set, so binlogs
  // without any transaction before that point are legitimately not sent.
  // Keep those the storage does not have only if they hold no transaction.
  if (storage.options.gtid_mode) {
    std::vector<std::string> stored_list;
    for (const auto &item : stored_items) {
      stored_list.emplace_back(item.at("name").as_string());
    }
    std::erase_if(binlogs, [&](const server_binlog &binlog) {
      if (std::ranges::find(stored_list, binlog.name) != stored_list.end()) {
        return false;
      }
      if (walk(server_file(info, binlog.name), "server " + binlog.name)
              .transactions != 0U) {
        return false;  // must be stored: reported by the comparison below
      }
      pbt::note(tc, "(" + binlog.name + " has no transaction and was not sent "
              "by the server: GTID auto-positioning)");
      return true;
    });
  }
  if (tolerate.storage_purged && !stored_items.empty()) {
    const std::string first{stored_items.front().at("name").as_string()};
    std::erase_if(binlogs, [&first](const server_binlog &binlog) {
      return binlog.name < first;
    });
  }
  const auto &stored{stored_items};
  // stored binlogs (by name) that PBT-020 left as the 4-byte magic
  std::vector<std::string> preamble_only;
  if (tolerate.pbt_020) {
    for (std::size_t i{0U}; i < stored.size(); ++i) {
      const auto &item{stored[i]};
      const std::string name{item.at("name").as_string()};
      // position mode resumes in that binlog: only the newest can be left
      // so, or one the server left without ROTATE / STOP (killed: the dump
      // re-sends its preamble and moves on to the next binlog); GTID mode
      // can leave any behind (see above)
      if (!storage.options.gtid_mode && i + 1U != stored.size()) {
        const auto events{walk(server_file(info, name), "server " + name)};
        if (!events.types.empty() && (events.types.back() == rotate_event ||
                                      events.types.back() == stop_event)) {
          continue;
        }
      }
      const auto server_binlog_it{std::ranges::find(
          binlogs, name, [](const server_binlog &binlog) { return binlog.name; })};
      if (item.at("size").to_number<std::uint64_t>() == 4U &&
          server_binlog_it != binlogs.end() &&
          walk(server_file(info, name), "server " + name).transactions == 0U) {
        preamble_only.push_back(name);
        server_binlog_it->size = 4U;
        pbt::note(tc, "(PBT-020 tolerated: " + name +
                " stored without its preamble)");
      }
    }
  }
  // stored binlogs (by name) that PBT-033 left without the final ROTATE
  std::vector<std::string> without_rotate;
  if (tolerate.pbt_033 && storage.options.gtid_mode) {
    for (std::size_t i{0U}; i + 1U < stored.size(); ++i) {
      const std::string name{stored[i].at("name").as_string()};
      const auto server_binlog_it{std::ranges::find(
          binlogs, name, [](const server_binlog &binlog) { return binlog.name; })};
      if (server_binlog_it == binlogs.end()) {
        continue;
      }
      const auto expected{server_file(info, name)};
      const auto actual{storage.plaintext(name)};
      const auto events{walk(expected, "server " + name)};
      if (actual.size() < expected.size() && !events.types.empty() &&
          (events.types.back() == rotate_event ||
           events.types.back() == stop_event) &&
          expected.size() - actual.size() == events.last_event_size &&
          expected.compare(0U, actual.size(), actual) == 0) {
        without_rotate.push_back(name);
        server_binlog_it->size = actual.size();
        pbt::note(tc, "(PBT-033 tolerated: " + name +
                " stored without the server's final ROTATE / STOP)");
      }
    }
  }
  std::string server_names;
  std::string stored_names;
  for (const auto &binlog : binlogs) {
    server_names += binlog.name + "(" + std::to_string(binlog.size) + ") ";
  }
  for (const auto &item : stored) {
    stored_names += std::string{item.at("name").as_string()} + "(" +
                    std::to_string(item.at("size").to_number<std::uint64_t>()) +
                    ") ";
  }
  if (stored_names != server_names) {
    pbt::note(tc, "storage objects: " + storage_objects_text(storage));
  }
  pbt::require_equal(stored_names, server_names,
                     "list: the server's binlogs with their sizes");

  std::vector<gtids::gtid_set> previous;
  if (storage.options.gtid_mode) {
    for (const auto &binlog : binlogs) {
      previous.push_back(server_previous_gtids(sql, binlog.name));
    }
    previous.push_back(server_executed(sql));
  }
  for (std::size_t i{0U}; i < binlogs.size(); ++i) {
    const auto &name{binlogs[i].name};
    auto expected{std::ranges::find(preamble_only, name) !=
                          preamble_only.end()
                      ? std::string{"\xFE" "bin"}
                      : server_file(info, name)};
    if (std::ranges::find(without_rotate, name) != without_rotate.end()) {
      expected.resize(binlogs[i].size);
    }
    const auto actual{storage.plaintext(name)};
    pbt::require(actual == expected, "stored " + name +
                                         " differs from the server's file: " +
                                         first_difference(expected, actual));
    // list: the timestamps of the events the stored binlog holds
    {
      const auto events{walk(actual, "stored " + name)};
      const auto iso_of{[](std::uint32_t value) {
        const auto seconds{static_cast<std::time_t>(value)};
        std::tm parts{};
        ::gmtime_r(&seconds, &parts);
        std::array<char, 32> text{};
        const auto length{std::strftime(text.data(), text.size(),
                                        "%Y-%m-%dT%H:%M:%S", &parts)};
        return std::string{text.data(), length};
      }};
      const auto &item{stored[i].as_object()};
      pbt::require_equal(std::string{item.at("min_timestamp").as_string()},
                         iso_of(events.min_timestamp),
                         "list: min_timestamp of " + name +
                             " (earliest event in the stored file)");
      pbt::require_equal(std::string{item.at("max_timestamp").as_string()},
                         iso_of(events.max_timestamp),
                         "list: max_timestamp of " + name +
                             " (latest event in the stored file)");
    }
    if (storage.options.gtid_mode) {
      const auto &item{stored[i].as_object()};
      pbt::require_equal(
          gtids::gtid_set{std::string_view{item.at("previous_gtids").as_string()}},
          previous[i], "list: previous_gtids of " + name);
      pbt::require_equal(
          gtids::gtid_set{std::string_view{item.at("added_gtids").as_string()}},
          previous[i + 1U] - previous[i], "list: added_gtids of " + name);
    }
  }
}

struct server_session {
  sql_connection sql;
  server_info info{inspect(sql)};
};

// every case sets the server's GTID mode it needs (ON unless it tests
// another one) before the reset
void start_case(hegel::TestCase &tc, server_session &server,
                const std::string &gtid_mode = "ON") {
  const auto max_binlog_size{tc.draw(
      "max_binlog_size",
      gs::sampled_from<std::uint64_t>({4096U, 16384U, 1073741824U}))};
  pbt::note(tc, "server " + server.info.version + ", max_binlog_size " +
          std::to_string(max_binlog_size) + ", gtid_mode " + gtid_mode);
  set_gtid_mode(server.sql, server.info, gtid_mode);
  reset_server(server.sql, server.info, max_binlog_size);
}

void wait_ms(std::uint64_t milliseconds) {
  std::this_thread::sleep_for(std::chrono::milliseconds{milliseconds});
}

bool port_accepts_connections(std::uint16_t port) {
  const int fd{::socket(AF_INET, SOCK_STREAM, 0)};
  if (fd < 0) {
    return false;
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  const bool connected{::connect(fd, reinterpret_cast<sockaddr *>(&address),
                                 sizeof address) == 0};
  ::close(fd);
  return connected;
}

// 'binlog_server pull' in the background, restartable. binlog_server
// truncates its log when it starts: the logs of earlier runs are kept as
// binsrv.log.<n>.
class pull_process {
public:
  // 'file_size_limit': see pbt::process::detail::exec_child (a full disk)
  pull_process(hegel::TestCase &tc, const pbs_storage &storage,
               std::optional<std::uint64_t> file_size_limit = {})
      : tc_{tc}, storage_{storage}, file_size_limit_{file_size_limit} {
    launch();
  }

  void launch() {
    std::error_code ignored;
    if (fs::exists(storage_.log(), ignored)) {
      fs::rename(storage_.log(),
                 storage_.log().string() + "." + std::to_string(++runs_),
                 ignored);
    }
    process_ = std::make_unique<background_run>(
        std::vector<std::string>{"pull", storage_.config_path}, file_size_limit_,
        output_path().string());
  }

  // pull's stdout and stderr (of the current run)
  [[nodiscard]] fs::path output_path() const {
    return storage_.directory.path() / "pull-output.log";
  }

  void require_running() {
    if (const auto exited{process_->poll()}; exited) {
      pbt::note(tc_, "binlog_server log:" + log_tail(storage_));
      // what it printed: an error before its file logger exists, or a
      // sanitizer report, goes only to stdout / stderr
      auto output{read_file_if_exists(output_path())};
      if (output.size() > 3000U) {
        output = "..." + output.substr(output.size() - 3000U);
      }
      pbt::note(tc_, "binlog_server pull stdout / stderr: " + output);
      pbt::fail("binlog_server pull exited on its own (" + exited->describe() +
                ")");
    }
  }

  // waits up to 'timeout' for pull to exit on its own (nullopt: still
  // running)
  std::optional<run_result> wait_for_exit(std::chrono::seconds timeout) {
    const auto deadline{std::chrono::steady_clock::now() + timeout};
    while (std::chrono::steady_clock::now() < deadline) {
      if (const auto result{process_->poll()}; result) {
        return result;
      }
      wait_ms(100U);
    }
    return std::nullopt;
  }

  [[nodiscard]] pid_t pid() const noexcept { return process_->pid(); }

  // pull has exited (without failing the case)
  [[nodiscard]] bool has_exited() { return process_->poll().has_value(); }

  // SIGTERM without waiting for anything (e.g. on a full disk, where the
  // log that stop() waits for may stay empty)
  void send_term() { process_->send(SIGTERM); }

  void kill() {
    process_->send(SIGKILL);
    std::ignore = process_->wait();
  }

  // SIGTERM: stops within 20 s with exit code 0. A SIGTERM before the
  // handlers are installed terminates any program, so wait for 'pull' to
  // log that it has them.
  void stop() {
    wait_for_log("set custom handlers for SIGINT and SIGTERM",
                 "pull did not install its signal handlers in 20 s");
    process_->send(SIGTERM);
    const auto [result, in_time]{process_->wait_for(std::chrono::seconds{20})};
    if (!in_time || result.signaled || result.exit_code != 0) {
      pbt::note(tc_, "binlog_server log:" + log_tail(storage_));
    }
    pbt::require(in_time, "pull did not stop within 20 s of SIGTERM");
    pbt::require(!result.signaled && result.exit_code == 0,
                 "pull stopped by SIGTERM with " + result.describe());
  }

  // the replication source listener accepts connections
  void wait_until_listening() {
    const auto deadline{std::chrono::steady_clock::now() +
                        std::chrono::seconds{20}};
    while (!port_accepts_connections(listener_port())) {
      require_running();
      pbt::require(std::chrono::steady_clock::now() < deadline,
                   "the replication source listener did not accept "
                   "connections in 20 s");
      wait_ms(20U);
    }
  }

private:
  void wait_for_log(std::string_view text, const std::string &timeout_message) {
    const auto deadline{std::chrono::steady_clock::now() +
                        std::chrono::seconds{20}};
    while (read_file_if_exists(storage_.log()).find(text) == std::string::npos) {
      require_running();
      pbt::require(std::chrono::steady_clock::now() < deadline, timeout_message);
      wait_ms(10U);
    }
  }

  hegel::TestCase &tc_;
  const pbs_storage &storage_;
  std::optional<std::uint64_t> file_size_limit_;
  std::size_t runs_{0U};
  std::unique_ptr<background_run> process_;
};

// 'pull' has everything: the server's dump thread for it reports that it
// has sent the whole binary log (seen twice 300 ms apart, then 500 ms for
// PBS to process the last events). Without checkpointing the storage is
// written only when pull stops, so the server's view is the only one.
void wait_until_pull_caught_up(hegel::TestCase &tc, sql_connection &sql,
                               pull_process &pull) {
  // a dump thread of a killed earlier pull (or of a connection a fault
  // closed) can stay in "has sent all binlog" until the server writes
  // again: end every dump thread first, so that only the one of the
  // current pull's next connection counts (pull reconnects after
  // idle_time, a network error for it)
  kill_dump_threads(sql);
  wait_ms(300U);
  const auto deadline{std::chrono::steady_clock::now() +
                      std::chrono::seconds{60}};
  const auto all_sent{[&sql]() {
    return !sql.query("SELECT id FROM information_schema.processlist "
                      "WHERE command LIKE 'Binlog Dump%' AND state LIKE "
                      "'%has sent all binlog%'")
                .empty();
  }};
  std::size_t seen{0U};
  while (seen < 2U) {
    pull.require_running();
    if (std::chrono::steady_clock::now() >= deadline) {
      pbt::note(tc, "(pull did not report catching up in 60 s)");
      break;
    }
    seen = all_sent() ? seen + 1U : 0U;
    wait_ms(300U);
  }
  wait_ms(500U);
}

// ---------------------------------------------------------------------------
// a binlog dump client (libmysqlclient MYSQL_RPL, as PBS itself uses it):
// the events a replica receives, non-blocking (ends at the last event)
// ---------------------------------------------------------------------------
struct dump_result {
  std::vector<std::string> events;  // without the 0x00 packet prefix
  std::string error;                // empty: the dump reached the end
};

dump_result dump_binlog(std::uint16_t port, const std::string &user,
                        const std::string &password, const std::string &file,
                        std::uint64_t position, bool checksum) {
  dump_result result;
  MYSQL *handle{::mysql_init(nullptr)};
  if (handle == nullptr) {
    throw std::runtime_error{"mysql_init failed"};
  }
  const unsigned timeout{10U};
  ::mysql_options(handle, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
  ::mysql_options(handle, MYSQL_OPT_READ_TIMEOUT, &timeout);
  const bool get_public_key{true};
  ::mysql_options(handle, MYSQL_OPT_GET_SERVER_PUBLIC_KEY, &get_public_key);
  ::mysql_options(handle, MYSQL_DEFAULT_AUTH, "caching_sha2_password");
  const auto fail{[&](const std::string &what) {
    result.error = what + ": " + ::mysql_error(handle);
    ::mysql_close(handle);
    return result;
  }};
  if (::mysql_real_connect(handle, "127.0.0.1", user.c_str(), password.c_str(),
                           nullptr, port, nullptr, 0) == nullptr) {
    return fail("connect");
  }
  // the statement PBS's own client sends (easymysql::connection)
  const std::string label{checksum ? "CRC32" : "NONE"};
  const std::string statement{"SET @source_binlog_checksum = '" + label +
                              "', @master_binlog_checksum = '" + label + "'"};
  if (::mysql_real_query(handle, statement.data(), statement.size()) != 0) {
    return fail("SET @source_binlog_checksum");
  }
  constexpr unsigned binlog_dump_non_block{1U};
  MYSQL_RPL rpl{.file_name_length = file.size(),
                .file_name = file.c_str(),
                .start_position = position,
                .server_id = 6161U,
                .flags = MYSQL_RPL_SKIP_HEARTBEAT | binlog_dump_non_block,
                .gtid_set_encoded_size = 0U,
                .fix_gtid_set = nullptr,
                .gtid_set_arg = nullptr,
                .size = 0U,
                .buffer = nullptr};
  if (::mysql_binlog_open(handle, &rpl) != 0) {
    return fail("mysql_binlog_open");
  }
  for (;;) {
    if (::mysql_binlog_fetch(handle, &rpl) != 0) {
      result.error = std::string{"mysql_binlog_fetch: "} + ::mysql_error(handle);
      break;
    }
    if (rpl.size == 0U) {
      break;  // end of the non-blocking dump
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const auto *bytes{reinterpret_cast<const char *>(rpl.buffer)};
    if (bytes[0] != 0) {
      result.error = "event packet without the 0x00 prefix";
      break;
    }
    result.events.emplace_back(bytes + 1, rpl.size - 1U);
  }
  ::mysql_binlog_close(handle, &rpl);
  ::mysql_close(handle);
  return result;
}

// the same event, except for one field that is not verified by anybody:
// in a binlog_checksum = NONE binlog the CRC32 of a FORMAT_DESCRIPTION
// that the dump modifies (the artificial one at the start, log_pos 0) is
// sent unchanged by MySQL (so it no longer matches the event) and
// recomputed by PBS. Readers check a FORMAT_DESCRIPTION against the
// algorithm it names itself (none).
bool same_event(const std::string &server, const std::string &listener) {
  if (server == listener) {
    return true;
  }
  constexpr std::size_t header_size{19U};
  return server.size() == listener.size() && server.size() > header_size + 5U &&
         static_cast<std::uint8_t>(server[4]) == format_description_event &&
         static_cast<unsigned char>(server[server.size() - 5U]) == 0U &&
         server.compare(0U, server.size() - 4U, listener, 0U,
                        listener.size() - 4U) == 0;
}

std::string describe_event(const std::string &event) {
  if (event.size() < 19U) {
    return "(" + std::to_string(event.size()) + " bytes)";
  }
  return "type " +
         std::to_string(static_cast<unsigned>(static_cast<unsigned char>(event[4]))) +
         ", size " + std::to_string(event.size()) + ", log_pos " +
         std::to_string(le32(event, 13U)) + ", flags " +
         std::to_string(static_cast<unsigned>(static_cast<unsigned char>(event[17])) |
                        (static_cast<unsigned>(static_cast<unsigned char>(event[18])) << 8U));
}

// ---------------------------------------------------------------------------
// restarting / crashing the server (extra/qa/mysqld.sh, PBT_MYSQLD_CTL)
// ---------------------------------------------------------------------------
void control_server(const std::string &command) {
  const auto script{pbt::detail::env("PBT_MYSQLD_CTL")};
  if (!script) {
    pbt::infrastructure_error(
        "server restarts need PBT_MYSQLD_CTL (the private server of "
        "extra/qa/mysqld.sh, started by run_property_tests.py)");
  }
  std::string shell_command;
  if (const auto workdir{pbt::detail::env("PBT_MYSQLD_WORKDIR")}; workdir) {
    shell_command += "WORKDIR='" + *workdir + "' ";
  }
  shell_command += "'" + *script + "' " + command + " >/dev/null 2>&1";
  // NOLINTNEXTLINE(concurrency-mt-unsafe,cert-env33-c)
  if (std::system(shell_command.c_str()) != 0) {
    pbt::infrastructure_error("extra/qa/mysqld.sh " + command + " failed");
  }
}

} // namespace

// ===========================================================================
// D1: fetch copies the server's binlogs
// ===========================================================================

// After any workload one 'fetch' leaves the storage byte-identical to the
// server's binlog files (position and GTID mode, any checkpointing,
// verify_checksum on and off), and 'list' describes them.
namespace {

// gtid_off: the server runs with GTID_MODE=OFF (anonymous transactions),
// the storage in position mode (GTID mode needs a GTID_MODE=ON server)
void fetch_matches_server(hegel::TestCase &tc, bool s3, bool gtid_off = false,
                          workload_set set = workload_set::basic) {
        server_session server;
        start_case(tc, server, gtid_off ? "OFF" : "ON");
        auto options{gtid_off ? draw_options(tc, false) : draw_options(tc)};
        options.s3 = s3;
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        apply_all(tc, server.sql, draw_workload(tc, server.info, 12U, for_options(set, options)));
        fetch(tc, *storage);
        require_storage_matches_server(tc, server.sql, server.info, *storage);
        if (gtid_off) {
          // the setup: only anonymous transactions
          for (const auto &binlog : server_binlogs(server.sql)) {
            const auto events{walk(server_file(server.info, binlog.name),
                                   "server " + binlog.name)};
            pbt::require(std::ranges::none_of(events.types, [](std::uint8_t type) {
                           return type == gtid_event || type == gtid_tagged_event;
                         }),
                         "a GTID_MODE=OFF server wrote a GTID event");
          }
        }
}

} // namespace

BOOST_AUTO_TEST_CASE(FetchMatchesServerBinlogsMySQL) {
  pbt::check([](hegel::TestCase &tc) { fetch_matches_server(tc, false); },
             {.test_cases = 100U, .slow = true});
}

// The same with the S3 storage backend (SeaweedFS).
BOOST_AUTO_TEST_CASE(FetchMatchesServerBinlogsOnS3MySQL) {
  pbt::check([](hegel::TestCase &tc) { fetch_matches_server(tc, true); },
             {.test_cases = 30U, .slow = true});
}

// The same with a GTID_MODE=OFF server (anonymous transactions) and a
// position-mode storage.
BOOST_AUTO_TEST_CASE(FetchMatchesServerBinlogsGtidOffMySQL) {
  pbt::check([](hegel::TestCase &tc) { fetch_matches_server(tc, false, true); },
             {.test_cases = 40U, .slow = true});
}

// The server's newest binlog may have no transaction yet (right after
// FLUSH BINARY LOGS, a rotation or a reset): fetch still stores it as the
// server has it, with its FORMAT_DESCRIPTION and PREVIOUS_GTIDS events.
BOOST_AUTO_TEST_CASE(FetchStoresBinlogWithoutTransactionsMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        auto workload{draw_workload(tc, server.info, 4U)};
        workload.push_back(operation{.kind = op_kind::flush});
        apply_all(tc, server.sql, workload);
        fetch(tc, *storage);
        require_storage_matches_server(tc, server.sql, server.info, *storage,
                                       {.pbt_020 = false, .pbt_033 = true});
      },
      {.test_cases = 10U, .slow = true});
}

// ===========================================================================
// D2: repeated fetch resumes where the previous one stopped
// ===========================================================================

// Workload and 'fetch' alternate on the same storage (resume from the last
// stored position / GTID set, also in the middle of an open binlog and after
// rotations); after every fetch the storage matches the server.
namespace {

// gtid_off: the server runs with GTID_MODE=OFF (anonymous transactions),
// the storage in position mode (GTID mode needs a GTID_MODE=ON server)
void repeated_fetch_resumes(hegel::TestCase &tc, bool s3, bool gtid_off = false,
                            workload_set set = workload_set::basic) {
        server_session server;
        start_case(tc, server, gtid_off ? "OFF" : "ON");
        auto options{gtid_off ? draw_options(tc, false) : draw_options(tc)};
        options.s3 = s3;
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        const auto rounds{tc.draw(
            "rounds", gs::integers<std::size_t>({.min_value = 2U, .max_value = 4U}))};
        for (std::size_t round{0U}; round < rounds; ++round) {
          pbt::note(tc, "round " + std::to_string(round + 1U) + ":");
          apply_all(tc, server.sql, draw_workload(tc, server.info, 5U, for_options(set, options)));
          fetch(tc, *storage);
          require_storage_matches_server(tc, server.sql, server.info, *storage);
        }
}

} // namespace

BOOST_AUTO_TEST_CASE(RepeatedFetchResumesMySQL) {
  pbt::check([](hegel::TestCase &tc) { repeated_fetch_resumes(tc, false); },
             {.test_cases = 60U, .slow = true});
}

// The same with the S3 storage backend (SeaweedFS).
BOOST_AUTO_TEST_CASE(RepeatedFetchResumesOnS3MySQL) {
  pbt::check([](hegel::TestCase &tc) { repeated_fetch_resumes(tc, true); },
             {.test_cases = 20U, .slow = true});
}

// The same with a GTID_MODE=OFF server (anonymous transactions) and a
// position-mode storage.
BOOST_AUTO_TEST_CASE(RepeatedFetchResumesGtidOffMySQL) {
  pbt::check([](hegel::TestCase &tc) { repeated_fetch_resumes(tc, false, true); },
             {.test_cases = 20U, .slow = true});
}

// GTID mode: the storage has a binlog up to its last transaction, then the
// server rotates (FLUSH BINARY LOGS) and writes more; the next fetch must
// still store the server's ROTATE at the end of the old binlog, so that
// the stored binlogs stay copies of the server's.
BOOST_AUTO_TEST_CASE(GtidResumeStoresRotateEventMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc, true)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "round 1:");
        auto first{draw_workload(tc, server.info, 3U)};
        first.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, first);
        fetch(tc, *storage);
        pbt::note(tc, "round 2:");
        std::vector<operation> second{operation{.kind = op_kind::flush}};
        const auto more{draw_workload(tc, server.info, 3U)};
        second.insert(second.end(), more.begin(), more.end());
        second.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, second);
        fetch(tc, *storage);
        require_storage_matches_server(tc, server.sql, server.info, *storage,
                                       {.pbt_020 = true, .pbt_033 = false});
      },
      {.test_cases = 10U, .slow = true});
}

// ===========================================================================
// D3: pull, killed and restarted
// ===========================================================================

// 'pull' runs while the workload runs and is killed (SIGKILL) or stopped
// (SIGTERM) and restarted at random points. It never exits on its own,
// stops within a few seconds on SIGTERM with exit code 0, and the storage
// the last 'pull' leaves matches the server (also after a 'fetch'): a kill
// never leaves a storage that cannot be resumed or that has lost /
// duplicated transactions.
namespace {

// gtid_off: the server runs with GTID_MODE=OFF (anonymous transactions),
// the storage in position mode (GTID mode needs a GTID_MODE=ON server)
void killed_pull_resumes(hegel::TestCase &tc, bool s3, bool gtid_off = false,
                         workload_set set = workload_set::basic) {
        server_session server;
        start_case(tc, server, gtid_off ? "OFF" : "ON");
        auto options{gtid_off ? draw_options(tc, false) : draw_options(tc)};
        options.s3 = s3;
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pull_process pull{tc, *storage};
        const auto steps{tc.draw(
            "steps", gs::integers<std::size_t>({.min_value = 1U, .max_value = 8U}))};
        for (std::size_t step{0U}; step < steps; ++step) {
          const auto action{tc.draw(
              "action", gs::sampled_from<std::string>(
                            {"workload", "workload", "sleep", "kill", "stop"}))};
          if (action == "workload") {
            pbt::note(tc, "workload:");
            apply_all(tc, server.sql, draw_workload(tc, server.info, 3U, for_options(set, options)));
          } else if (action == "sleep") {
            const auto delay{tc.draw("sleep_ms", gs::sampled_from<std::uint64_t>(
                                                     {10U, 100U, 400U, 1500U}))};
            pbt::note(tc, "sleep " + std::to_string(delay) + " ms");
            wait_ms(delay);
          } else {
            const auto delay{tc.draw(
                "delay_ms", gs::sampled_from<std::uint64_t>({0U, 5U, 50U, 300U}))};
            wait_ms(delay);
            pull.require_running();
            if (action == "kill") {
              pbt::note(tc, "kill -9 pull after " + std::to_string(delay) + " ms");
              pull.kill();
            } else {
              pbt::note(tc, "SIGTERM pull after " + std::to_string(delay) + " ms");
              pull.stop();
            }
            pull.launch();
          }
        }
        wait_until_pull_caught_up(tc, server.sql, pull);
        pull.require_running();
        pbt::note(tc, "SIGTERM pull, compare, then fetch and compare again");
        pull.stop();
        require_storage_matches_server(tc, server.sql, server.info, *storage);
        fetch(tc, *storage);
        require_storage_matches_server(tc, server.sql, server.info, *storage);
}

} // namespace

BOOST_AUTO_TEST_CASE(KilledPullResumesMySQL) {
  pbt::check([](hegel::TestCase &tc) { killed_pull_resumes(tc, false); },
             {.test_cases = 20U, .slow = true});
}

// The same with the S3 storage backend (SeaweedFS).
BOOST_AUTO_TEST_CASE(KilledPullResumesOnS3MySQL) {
  pbt::check([](hegel::TestCase &tc) { killed_pull_resumes(tc, true); },
             {.test_cases = 20U, .slow = true});
}

// The same with a GTID_MODE=OFF server (anonymous transactions) and a
// position-mode storage.
BOOST_AUTO_TEST_CASE(KilledPullResumesGtidOffMySQL) {
  pbt::check([](hegel::TestCase &tc) { killed_pull_resumes(tc, false, true); },
             {.test_cases = 15U, .slow = true});
}

// ===========================================================================
// D4: search_by_gtid_set on real data
// ===========================================================================

// After a GTID-mode fetch, searching for some of the server's GTIDs returns
// exactly the binlogs (in order) whose GTID_LOG events hold them (the
// minimal covering set: every GTID is in exactly one binlog).
BOOST_AUTO_TEST_CASE(SearchByGtidSetMatchesServerMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc, true)};
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        apply_all(tc, server.sql,
                  {operation{.kind = op_kind::insert_rows, .count = 1}});
        apply_all(tc, server.sql, draw_workload(tc, server.info, 10U));
        fetch(tc, *storage);

        // the stored binlogs holding each GTID (rewrite mode: PBS's own
        // binlog names and sizes)
        std::vector<std::pair<std::string, std::string>> located;  // gtid, binlog
        const auto stored_listing{list(tc, *storage)};
        for (const auto &item : stored_listing.at("result").as_array()) {
          const std::string name{item.at("name").as_string()};
          const auto walked{walk(storage->plaintext(name), "stored " + name)};
          for (const auto &gtid : walked.untagged_gtids) {
            located.emplace_back(gtid, name);
          }
        }
        pbt::require(!located.empty(), "the workload wrote GTID_LOG events");
        const auto picks{tc.draw(
            "picks", gs::integers<std::size_t>({.min_value = 1U, .max_value = 4U}))};
        gtids::gtid_set query;
        std::vector<std::string> expected;
        for (std::size_t i{0U}; i < picks; ++i) {
          const auto index{tc.draw(
              "gtid", gs::integers<std::size_t>({.max_value = located.size() - 1U}))};
          query += gtids::gtid_set{located[index].first};
          expected.push_back(located[index].second);
        }
        std::ranges::sort(expected);
        expected.erase(std::unique(expected.begin(), expected.end()), expected.end());
        pbt::note(tc, "search_by_gtid_set " + query.str());
        const auto result{run({"search_by_gtid_set", storage->config_path, query.str()})};
        pbt::note(tc, "output: " + result.output);
        pbt::require(!result.signaled && result.exit_code == 0,
                     "search_by_gtid_set failed (" + result.describe() + ")");
        const auto response{json::parse(result.output).as_object()};
        std::string actual_names;
        for (const auto &item : response.at("result").as_array()) {
          actual_names += std::string{item.at("name").as_string()} + " ";
        }
        std::string expected_names;
        for (const auto &name : expected) {
          expected_names += name + " ";
        }
        pbt::require_equal(actual_names, expected_names,
                           "binlogs holding the GTIDs");
      },
      {.test_cases = 60U, .slow = true});
}

// ===========================================================================
// D5: rewrite mode
// ===========================================================================

// In rewrite mode the stored binlogs (rw.000001, rw.000002, ...) are
// well-formed (magic, FORMAT_DESCRIPTION, PREVIOUS_GTIDS, consistent
// log_pos, valid CRC32), every binlog but the last reaches file_size or
// ends with the STOP event of a fetch run (since PBS-165 every run starts
// a new binlog), the last one ends with STOP, and
// together they hold every transaction of the server in the server's
// order; 'list' reports their GTIDs.
namespace {

void check_rewrite_mode(hegel::TestCase &tc, bool verify_checksum,
                        workload_set set = workload_set::basic) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc, true)};
        options.verify_checksum = verify_checksum;
        options.rewrite_file_size = tc.draw(
            "file_size", gs::sampled_from<std::string>({"1K", "4K", "64K"}));
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        const auto rounds{tc.draw(
            "rounds", gs::integers<std::size_t>({.min_value = 1U, .max_value = 3U}))};
        for (std::size_t round{0U}; round < rounds; ++round) {
          pbt::note(tc, "round " + std::to_string(round + 1U) + ":");
          apply_all(tc, server.sql, draw_workload(tc, server.info, 8U, set));
          fetch(tc, *storage);
        }

        std::vector<std::string> server_order;
        std::size_t server_transactions{0U};
        for (const auto &binlog : server_binlogs(server.sql)) {
          const auto walked{
              walk(server_file(server.info, binlog.name), "server " + binlog.name)};
          server_order.insert(server_order.end(), walked.untagged_gtids.begin(),
                              walked.untagged_gtids.end());
          server_transactions += walked.transactions;
        }

        const auto response{list(tc, *storage)};
        const auto &stored{response.at("result").as_array()};
        const auto file_size{[&]() -> std::uint64_t {
          const auto &text{*options.rewrite_file_size};
          return std::stoull(text) * (text.back() == 'K' ? 1024U : 1U);
        }()};
        std::vector<std::string> stored_order;
        std::size_t stored_transactions{0U};
        gtids::gtid_set stored_gtids;
        for (std::size_t i{0U}; i < stored.size(); ++i) {
          const auto &item{stored[i].as_object()};
          const std::string name{item.at("name").as_string()};
          auto expected_name{std::to_string(i + 1U)};
          expected_name.insert(0U, expected_name.size() < 6U
                                       ? 6U - expected_name.size()
                                       : 0U,
                               '0');
          expected_name.insert(0U, "rw.");
          pbt::require_equal(name, expected_name,
                             "rewritten binlog names are consecutive");
          const auto data{storage->plaintext(name)};
          pbt::require_equal(std::uint64_t{data.size()},
                             item.at("size").to_number<std::uint64_t>(),
                             "list: size of " + name);
          const auto walked{walk(data, "stored " + name)};
          pbt::require(walked.types.size() >= 2U &&
                           walked.types[0] == format_description_event &&
                           walked.types[1] == previous_gtids_event,
                       name + " starts with FORMAT_DESCRIPTION, PREVIOUS_GTIDS");
          // upstream PBS-165 (cb2e46c, aaa11e9): every run starts a new
          // binlog and a run that stops in a controlled way (every fetch
          // here) closes its binlog with a STOP event, so a binlog may be
          // closed before file_size - but then by a STOP (the end of a
          // fetch run), never by a ROTATE
          const auto last_type{walked.types.back()};
          if (i + 1U < stored.size() && data.size() < file_size) {
            pbt::require(last_type == stop_event,
                         name + " (" + std::to_string(data.size()) +
                             " bytes) was closed before reaching file_size without a STOP "
                             "event (last event type " + std::to_string(last_type) + ")");
          }
          if (i + 1U < stored.size()) {
            pbt::require(last_type == rotate_event || last_type == stop_event,
                         name + " is not the last binlog but ends with neither ROTATE nor "
                         "STOP (last event type " + std::to_string(last_type) + ")");
          } else if (walked.transactions != 0U) {
            pbt::require(last_type == stop_event,
                         "the last binlog " + name + " does not end with the STOP event of "
                         "the last (completed) fetch run (last event type " +
                             std::to_string(last_type) + ")");
          }
          pbt::require_equal(
              gtids::gtid_set{std::string_view{item.at("previous_gtids").as_string()}},
              stored_gtids, "list: previous_gtids of " + name);
          const gtids::gtid_set added{
              std::string_view{item.at("added_gtids").as_string()}};
          stored_gtids += added;
          stored_order.insert(stored_order.end(), walked.untagged_gtids.begin(),
                              walked.untagged_gtids.end());
          stored_transactions += walked.transactions;
        }
        pbt::require_equal(stored_gtids, server_executed(server.sql),
                           "stored GTIDs = the server's gtid_executed");
        pbt::require_equal(stored_transactions, server_transactions,
                           "number of transactions");
        std::string server_text;
        std::string stored_text;
        for (const auto &gtid : server_order) {
          server_text += gtid + " ";
        }
        for (const auto &gtid : stored_order) {
          stored_text += gtid + " ";
        }
        pbt::require_equal(stored_text, server_text,
                           "transactions in the server's order");
}

} // namespace

BOOST_AUTO_TEST_CASE(RewriteModeKeepsTransactionsMySQL) {
  pbt::check([](hegel::TestCase &tc) { check_rewrite_mode(tc, true); },
             {.test_cases = 60U, .slow = true});
}

// The same with replication.verify_checksum = false (README: rewrite mode
// needs a source that writes CRC32 checksums, which this server does; the
// option only controls whether PBS verifies them).
BOOST_AUTO_TEST_CASE(RewriteModeWithoutChecksumVerificationMySQL) {
  pbt::check([](hegel::TestCase &tc) { check_rewrite_mode(tc, false); },
             {.test_cases = 10U, .slow = true});
}

// ===========================================================================
// D6: the replication source listener serves the server's events
// ===========================================================================

// After a fetch, 'pull' serves the storage on its replication source
// listener. A binlog dump from the listener (libmysqlclient MYSQL_RPL,
// COM_BINLOG_DUMP, non-blocking) starting at any event of any stored binlog
// receives exactly the events a dump from the MySQL server itself
// receives from the same position, including the artificial ROTATE /
// FORMAT_DESCRIPTION at the start and the ROTATEs between binlogs.
namespace {

void listener_serves_server_events(hegel::TestCase &tc, bool s3,
                                   workload_set set = workload_set::basic) {
        server_session server;
        start_case(tc, server);
        // position mode only: the comparison is with the server's own dump
        // from the same binlog and position, which rewrite mode (GTID mode
        // since upstream 4717df9) does not keep; GTID storages are served by
        // the D23 properties (compared with the stored events)
        auto options{draw_options(tc, false)};
        options.s3 = s3;
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        auto workload{draw_workload(tc, server.info, 10U, for_options(set, options))};
        // the newest binlog ends with a transaction (PBT-020)
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);
        // that last insert can itself rotate (max_binlog_size): the new
        // binlog would be stored as the magic only (PBT-020), and the
        // listener could not send its preamble; one more small insert
        for (int attempt{0}; attempt < 3; ++attempt) {
          const auto newest{server_binlogs(server.sql).back().name};
          if (walk(server_file(server.info, newest), "server " + newest)
                  .transactions != 0U) {
            break;
          }
          apply_all(tc, server.sql,
                    {operation{.kind = op_kind::insert_rows, .count = 1}});
        }
        fetch(tc, *storage);
        require_storage_matches_server(tc, server.sql, server.info, *storage);

        // a stored binlog and one of its event boundaries
        std::vector<std::string> names;
        const auto stored_listing{list(tc, *storage)};
        for (const auto &item : stored_listing.at("result").as_array()) {
          names.emplace_back(item.at("name").as_string());
        }
        const auto file{names[tc.draw(
            "file", gs::integers<std::size_t>({.max_value = names.size() - 1U}))]};
        const auto offsets{walk(server_file(server.info, file), "server " + file).offsets};
        const auto position{offsets[tc.draw(
            "event", gs::integers<std::size_t>({.max_value = offsets.size() - 1U}))]};
        const auto checksum{tc.draw("checksum", gs::booleans())};
        pbt::note(tc, "dump from " + file + ":" + std::to_string(position) +
                (checksum ? ", CRC32" : ", NONE"));

        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        const auto server_settings_value{settings()};
        const auto direct{dump_binlog(static_cast<std::uint16_t>(server_settings_value.port),
                                      server_settings_value.user,
                                      server_settings_value.password, file,
                                      position, checksum)};
        const auto served{dump_binlog(listener_port(), "replica",
                                      "replica-password", file, position,
                                      checksum)};
        pull.stop();
        pbt::require(direct.error.empty(),
                     "dump from the MySQL server failed: " + direct.error);
        pbt::require(direct.events.size() >= 2U,
                     "the server's dump starts with ROTATE and "
                     "FORMAT_DESCRIPTION");
        pbt::note(tc, "server sent " + std::to_string(direct.events.size()) +
                " events, the listener " + std::to_string(served.events.size()));
        pbt::require(served.error.empty(),
                     "dump from the replication source listener failed: " +
                         served.error);
        const auto common{std::min(direct.events.size(), served.events.size())};
        for (std::size_t i{0U}; i < common; ++i) {
          const bool same{same_event(direct.events[i], served.events[i])};
          if (!same) {
            pbt::note(tc, "event " + std::to_string(i) + ": server " +
                    describe_event(direct.events[i]) + "; listener " +
                    describe_event(served.events[i]) + "; " +
                    first_difference(direct.events[i], served.events[i]));
          }
          pbt::require(same, "the listener sent an event that differs from the "
                             "server's");
        }
        pbt::require_equal(served.events.size(), direct.events.size(),
                           "number of events");
}

} // namespace

BOOST_AUTO_TEST_CASE(ListenerServesServerEventsMySQL) {
  pbt::check([](hegel::TestCase &tc) { listener_serves_server_events(tc, false); },
             {.test_cases = 40U, .slow = true});
}

// The same with the S3 storage backend (SeaweedFS).
BOOST_AUTO_TEST_CASE(ListenerServesServerEventsOnS3MySQL) {
  pbt::check([](hegel::TestCase &tc) { listener_serves_server_events(tc, true); },
             {.test_cases = 20U, .slow = true});
}
// A binlog dump request the storage cannot serve - a binlog it does not
// have, a position beyond the end of a binlog, a position inside an event
// - is answered like MySQL answers it: with an error packet (MySQL 1236:
// "Could not find first log file name in binary log index file", "Client
// requested source to start replication from position > file size",
// "binlog truncated in the middle of event"), not with a dropped
// connection and not with an empty, successful dump. A replica stops on
// the error; on a lost connection it retries for ever.
namespace {

// answer: the error answer is checked (the process may have died: that is
// ListenerSurvivesInvalidDumpRequestsMySQL); else only that pull survives
void invalid_dump_request(hegel::TestCase &tc, bool answer) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        auto workload{draw_workload(tc, server.info, 4U)};
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);
        fetch(tc, *storage);
        std::vector<std::pair<std::string, std::uint64_t>> stored;
        const auto listing{list(tc, *storage)};
        for (const auto &item : listing.at("result").as_array()) {
          stored.emplace_back(item.at("name").as_string(),
                              item.at("size").to_number<std::uint64_t>());
        }
        const auto index{tc.draw(
            "binlog", gs::integers<std::size_t>({.max_value = stored.size() - 1U}))};
        const auto &[name, size]{stored[index]};
        const auto request{tc.draw(
            "request", gs::sampled_from<std::string>(
                           {"unknown binlog", "beyond the end", "inside an event"}))};
        std::string file{name};
        std::uint64_t position{4U};
        if (request == "unknown binlog") {
          // the next name after the newest stored binlog, or another base
          const auto &newest{stored.back().first};
          const auto number{std::stoul(newest.substr(newest.rfind('.') + 1U))};
          std::string digits{std::to_string(number + 1U)};
          digits.insert(0U, digits.size() < 6U ? 6U - digits.size() : 0U, '0');
          file = tc.draw("other_base", gs::booleans())
                     ? std::string{"nosuch.000001"}
                     : newest.substr(0U, newest.rfind('.') + 1U) + digits;
        } else if (request == "beyond the end") {
          position = size + tc.draw("beyond", gs::sampled_from<std::uint64_t>(
                                                   {1U, 1000U, 1000000U}));
        } else {
          const auto events{walk(storage->plaintext(name), "stored " + name)};
          const auto event{tc.draw(
              "event", gs::integers<std::size_t>({.max_value = events.offsets.size() - 1U}))};
          const auto start{events.offsets[event]};
          const auto end{event + 1U < events.offsets.size()
                             ? events.offsets[event + 1U]
                             : static_cast<std::size_t>(size)};
          position = start + 1U +
                     tc.draw("inside", gs::integers<std::size_t>(
                                           {.max_value = end - start - 2U}));
        }
        pbt::note(tc, "dump " + file + ":" + std::to_string(position) + " (" +
                          request + ")");
        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        const auto served{dump_binlog(listener_port(), "replica",
                                      "replica-password", file, position, true)};
        pbt::note(tc, "listener: " + (served.error.empty() ? std::string{"no error"}
                                                          : served.error) +
                          ", " + std::to_string(served.events.size()) + " events");
        if (!answer) {
          // a request ends at most its own session, never the process
          // (and so the collection and every other client)
          pull.require_running();
          pull.stop();
          return;
        }
        pull.send_term();
        std::ignore = pull.wait_for_exit(std::chrono::seconds{20});
        // one requirement for both wrong answers (an empty, successful dump
        // or a dropped connection): which of the two a request inside an
        // event gets depends on timing
        pbt::require(!served.error.empty() &&
                         served.error.find("Lost connection") == std::string::npos,
                     "the listener did not answer an invalid dump request "
                     "with an error (" + request + ")");
}

} // namespace

BOOST_AUTO_TEST_CASE(ListenerRejectsInvalidDumpRequestsMySQL) {
  pbt::check([](hegel::TestCase &tc) { invalid_dump_request(tc, true); },
             {.test_cases = 30U, .slow = true});
}

// The same requests never end the 'pull' process: an invalid request from
// one client must not stop the collection and every other client.
BOOST_AUTO_TEST_CASE(ListenerSurvivesInvalidDumpRequestsMySQL) {
  pbt::check([](hegel::TestCase &tc) { invalid_dump_request(tc, false); },
             {.test_cases = 30U, .slow = true});
}

// ===========================================================================
// D7: a MySQL replica of the replication source listener
// ===========================================================================

namespace {

std::string field(const std::vector<std::pair<std::string, std::string>> &columns,
                  std::string_view name) {
  for (const auto &[key, value] : columns) {
    if (key == name) {
      return value;
    }
  }
  return {};
}

// the second private server (mysqld.sh --replica), reset to an empty
// replica with the test schema
class replica_session {
public:
  explicit replica_session(const std::string &gtid_mode = "ON")
      : sql_{[]() -> std::uint16_t {
          const auto port{pbt::detail::env("PBT_MYSQL_REPLICA_PORT")};
          if (!port) {
            pbt::infrastructure_error(
                "replica server not configured: PBT_MYSQL_REPLICA_PORT "
                "(extra/qa/mysqld.sh --replica start; run_property_tests.py "
                "does this)");
          }
          return static_cast<std::uint16_t>(std::stoul(*port));
        }()} {
    sql_.exec("STOP REPLICA");
    sql_.exec("RESET REPLICA ALL");
    // the default (D21 lowers it)
    sql_.exec("SET GLOBAL replica_net_timeout = 60");
    server_info info{inspect(sql_)};
    set_gtid_mode(sql_, info, gtid_mode);
    sql_.exec(info.reset_statement());
    sql_.exec("SET SESSION sql_log_bin = 0");
    sql_.exec("DROP DATABASE IF EXISTS pbt");
    sql_.exec("CREATE DATABASE pbt");
    sql_.exec("CREATE TABLE pbt.t1 (id INT NOT NULL AUTO_INCREMENT PRIMARY "
              "KEY, v INT NOT NULL, b LONGBLOB) ENGINE=InnoDB");
    sql_.exec("SET SESSION sql_log_bin = 1");
  }
  replica_session(const replica_session &) = delete;
  replica_session &operator=(const replica_session &) = delete;
  replica_session(replica_session &&) = delete;
  replica_session &operator=(replica_session &&) = delete;
  ~replica_session() {
    try {
      sql_.exec("STOP REPLICA");
    } catch (const std::exception &) {
    }
  }

  sql_connection &sql() { return sql_; }

private:
  sql_connection sql_;
};

} // namespace

// The README: "real MySQL replicas (position-based ...) can dump binary
// log events from the utility". A MySQL server configured as a
// position-based replica of the listener (from the first binlog) while
// 'pull' runs and the workload continues ends up with the source's
// gtid_executed and the same table contents.
namespace {

void replica_of_listener_matches_source(hegel::TestCase &tc,
                                        workload_set set = workload_set::basic,
                                        bool position_storage = false) {
        server_session server;
        replica_session replica;
        start_case(tc, server);
        // the listener reports GTID_MODE from the storage's mode (README):
        // the replica runs with gtid_mode=ON, and MySQL refuses an ON
        // replica of an OFF source, so the storage is in GTID mode
        // (the replication itself is position-based) - except for
        // 'position_storage' (D35): a position-mode storage of the same
        // gtid_mode=ON source, whose stored binlogs carry GTID_LOG events
        const auto options{draw_options(tc, !position_storage)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        const auto first{first_binlog_for_replica(tc, options, server.sql, *storage)};
        replica.sql().exec(
            "CHANGE REPLICATION SOURCE TO SOURCE_HOST = '127.0.0.1', "
            "SOURCE_PORT = " + std::to_string(listener_port()) +
            ", SOURCE_USER = 'replica', SOURCE_PASSWORD = 'replica-password', "
            "SOURCE_LOG_FILE = '" + first + "', SOURCE_LOG_POS = 4, "
            "GET_SOURCE_PUBLIC_KEY = 1, SOURCE_CONNECT_RETRY = 1");
        replica.sql().exec("START REPLICA");
        const auto require_no_replica_error{[&]() {
          const auto status{replica.sql().first_row_named("SHOW REPLICA STATUS")};
          const auto io_error{field(status, "Last_IO_Error")};
          const auto sql_error{field(status, "Last_SQL_Error")};
          if (!io_error.empty() || !sql_error.empty()) {
            pbt::note(tc, "Last_IO_Error: " + io_error);
            pbt::note(tc, "Last_SQL_Error: " + sql_error);
            pbt::note(tc, "binlog_server log:" + log_tail(*storage));
          }
          pbt::require(io_error.empty(), "replica I/O thread error: " + io_error);
          pbt::require(sql_error.empty(), "replica SQL thread error: " + sql_error);
          return status;
        }};
        // the replica connects and waits for events (checked before any
        // workload: a connection failure does not depend on it)
        {
          const auto deadline{std::chrono::steady_clock::now() +
                              std::chrono::seconds{15}};
          for (;;) {
            const auto status{require_no_replica_error()};
            if (field(status, "Replica_IO_State").find("Waiting for") !=
                    std::string::npos &&
                field(status, "Replica_IO_Running") == "Yes") {
              break;
            }
            pbt::require(std::chrono::steady_clock::now() < deadline,
                         "the replica did not connect to the listener in 15 s");
            wait_ms(50U);
          }
        }
        pbt::note(tc, "workload while replicating:");
        auto workload{draw_workload(tc, server.info, 8U, for_options(set, options))};
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);

        const auto expected{server_executed(server.sql)};
        const auto deadline{std::chrono::steady_clock::now() +
                            std::chrono::seconds{30}};
        for (;;) {
          std::ignore = require_no_replica_error();
          if (server_executed(replica.sql()) == expected) {
            break;
          }
          pull.require_running();
          pbt::require(std::chrono::steady_clock::now() < deadline,
                       "the replica did not catch up with the source in 30 s");
          wait_ms(100U);
        }
        // every table of the test schema (the varied workload adds some)
        const auto checksums_of{[](sql_connection &sql) {
          std::string result;
          for (const auto &table : sql.query(
                   "SELECT table_name FROM information_schema.tables WHERE "
                   "table_schema = 'pbt' ORDER BY table_name")) {
            const auto name{table.at(0).value_or("")};
            result += name + "=" +
                      sql.query("CHECKSUM TABLE pbt." + name).at(0).at(1).value_or("NULL") +
                      " ";
          }
          return result;
        }};
        pbt::require_equal(checksums_of(replica.sql()), checksums_of(server.sql),
                           "CHECKSUM TABLE of the pbt tables on the replica and "
                           "the source");
        pull.stop();
}

} // namespace

BOOST_AUTO_TEST_CASE(ReplicaOfListenerMatchesSourceMySQL) {
  pbt::check([](hegel::TestCase &tc) { replica_of_listener_matches_source(tc); },
             {.test_cases = 20U, .slow = true});
}

// ===========================================================================
// D8: the server restarts / crashes while pull runs
// ===========================================================================

// The MySQL server is restarted (graceful shutdown: the binlog ends with
// STOP) or killed with SIGKILL and restarted (crash recovery: the binlog
// ends without STOP / ROTATE) at random points while 'pull' runs. 'pull'
// treats it as a network error, reconnects and never exits; afterwards the
// storage matches the server, also after a 'fetch'.
BOOST_AUTO_TEST_CASE(ServerRestartDuringPullMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        auto server{std::make_unique<server_session>()};
        start_case(tc, *server);
        const auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        // a crash in a binlog without transactions is PBT-035 (checked by
        // CrashInBinlogWithoutTransactionsMySQL); after a restart the new
        // binlog starts with the account statements of mysqld.sh's
        // init file
        apply_all(tc, server->sql,
                  {operation{.kind = op_kind::insert_rows, .count = 1}});
        pull_process pull{tc, *storage};
        const auto steps{tc.draw(
            "steps", gs::integers<std::size_t>({.min_value = 1U, .max_value = 5U}))};
        for (std::size_t step{0U}; step < steps; ++step) {
          const auto action{tc.draw(
              "action", gs::sampled_from<std::string>(
                            {"workload", "workload", "restart", "crash", "sleep"}))};
          if (action == "workload") {
            pbt::note(tc, "workload:");
            apply_all(tc, server->sql, draw_workload(tc, server->info, 3U));
          } else if (action == "sleep") {
            const auto delay{tc.draw("sleep_ms", gs::sampled_from<std::uint64_t>(
                                                     {50U, 500U, 2500U}))};
            pbt::note(tc, "sleep " + std::to_string(delay) + " ms");
            wait_ms(delay);
          } else {
            pbt::note(tc, action == "restart" ? "restart the server"
                                        : "kill -9 the server and restart it");
            server.reset();
            control_server(action);
            server = std::make_unique<server_session>();
            pull.require_running();
          }
        }
        // reconnects every idle_time (1 s) while the server is down
        wait_until_pull_caught_up(tc, server->sql, pull);
        pull.require_running();
        pbt::note(tc, "SIGTERM pull, compare, then fetch and compare again");
        pull.stop();
        require_storage_matches_server(tc, server->sql, server->info, *storage);
        fetch(tc, *storage);
        require_storage_matches_server(tc, server->sql, server->info, *storage);
      },
      {.test_cases = 12U, .slow = true});
}

// The server is killed while its newest binlog has no transaction yet
// (right after a reset or FLUSH BINARY LOGS), so after crash recovery that
// binlog ends without ROTATE / STOP and the server continues in a new one.
// A fetch then succeeds and the storage (contents, list timestamps)
// matches the server.
BOOST_AUTO_TEST_CASE(CrashInBinlogWithoutTransactionsMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        auto server{std::make_unique<server_session>()};
        start_case(tc, *server);
        const auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        auto workload{draw_workload(tc, server->info, 3U)};
        if (!workload.empty()) {
          workload.push_back(operation{.kind = op_kind::flush});
        }
        apply_all(tc, server->sql, workload);
        if (tc.draw("fetch_before_crash", gs::booleans())) {
          pbt::note(tc, "fetch");
          fetch(tc, *storage);
        }
        pbt::note(tc, "kill -9 the server and restart it");
        server.reset();
        control_server("crash");
        server = std::make_unique<server_session>();
        fetch(tc, *storage);
        require_storage_matches_server(tc, server->sql, server->info, *storage);
      },
      {.test_cases = 10U, .slow = true});
}

// ===========================================================================
// D9: PURGE BINARY LOGS on the server
// ===========================================================================

// The server purges binlogs (PURGE BINARY LOGS TO) before / after the
// storage got them. When everything the storage still needs is on the
// server (position mode: its newest binlog; GTID mode: gtid_purged is
// covered by the stored GTIDs; an empty storage starts at the oldest
// binlog / from gtid_purged) the next fetch succeeds and the storage
// matches the server's remaining binlogs, with the binlogs only the
// storage has left unchanged. Otherwise fetch fails (exit code 1, no
// crash) and leaves the storage unchanged.
BOOST_AUTO_TEST_CASE(PurgeOnServerMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "round 1:");
        auto first{draw_workload(tc, server.info, 4U)};
        first.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        first.push_back(operation{.kind = op_kind::flush});
        apply_all(tc, server.sql, first);
        const auto fetch_before{tc.draw("fetch_before_purge", gs::booleans())};
        if (fetch_before) {
          pbt::note(tc, "fetch");
          fetch(tc, *storage);
        }
        pbt::note(tc, "round 2:");
        auto second{draw_workload(tc, server.info, 4U)};
        second.push_back(operation{.kind = op_kind::flush});
        second.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, second);

        const auto before_purge{server_binlogs(server.sql)};
        const auto keep_from{tc.draw(
            "purge_to", gs::integers<std::size_t>({.max_value = before_purge.size() - 1U}))};
        pbt::note(tc, "PURGE BINARY LOGS TO '" + before_purge[keep_from].name + "'");
        server.sql.exec("PURGE BINARY LOGS TO '" + before_purge[keep_from].name + "'");
        const auto remaining{server_binlogs(server.sql)};

        // the storage before the second fetch
        std::vector<std::pair<std::string, std::string>> snapshot;
        gtids::gtid_set stored_gtids;
        const auto listing{list(tc, *storage)};
        for (const auto &item : listing.at("result").as_array()) {
          const std::string name{item.at("name").as_string()};
          snapshot.emplace_back(name, storage->stored(name));
          if (options.gtid_mode) {
            stored_gtids += gtids::gtid_set{std::string_view{item.at("previous_gtids").as_string()}};
            stored_gtids += gtids::gtid_set{std::string_view{item.at("added_gtids").as_string()}};
          }
        }
        const auto on_server{[&](const std::string &name) {
          return std::ranges::any_of(remaining, [&](const server_binlog &binlog) {
            return binlog.name == name;
          });
        }};
        // true: must succeed; false: must fail; nullopt: either
        std::optional<bool> resumable;
        if (snapshot.empty()) {
          resumable = true;
        } else if (options.gtid_mode) {
          const gtids::gtid_set purged{strip_spaces(
              server.sql.scalar("SELECT @@GLOBAL.gtid_purged"))};
          resumable = (purged - stored_gtids).is_empty();
        } else if (on_server(snapshot.back().first)) {
          resumable = true;
        }

        const auto result{run({"fetch", storage->config_path})};
        pbt::note(tc, "fetch: " + result.describe());
        pbt::require(!result.signaled, "fetch crashed (" + result.describe() + ")");
        const bool succeeded{result.exit_code == 0};
        if (resumable.has_value()) {
          if (*resumable && !succeeded) {
            pbt::note(tc, "binlog_server log:" + log_tail(*storage));
          }
          pbt::require_equal(succeeded, *resumable,
                             "fetch succeeds exactly when the server still has "
                             "what the storage needs");
        }
        std::vector<std::string> only_in_storage;
        for (const auto &[name, content] : snapshot) {
          if (options.gtid_mode) {
            // rewrite mode: PBS's own binlogs, only ever appended to
            const auto now{storage->stored(name)};
            pbt::require(now.compare(0U, content.size(), content) == 0,
                         "fetch changed what " + name + " held before");
          } else if (!on_server(name)) {
            only_in_storage.push_back(name);
            pbt::require(storage->stored(name) == content,
                         "fetch changed " + name +
                             ", which the server has purged");
          }
        }
        if (succeeded) {
          require_storage_matches_server(tc, server.sql, server.info, *storage,
                                         {.server_purged = options.gtid_mode}, only_in_storage);
        } else {
          const auto after{list(tc, *storage)};
          const auto count{after.at("result").as_array().size()};
          pbt::require_equal(count, snapshot.size(),
                             "a failed fetch adds no binlog");
          for (const auto &[name, content] : snapshot) {
            pbt::require(storage->stored(name) == content,
                         "a failed fetch changed " + name);
          }
        }
      },
      {.test_cases = 40U, .slow = true});
}

// ===========================================================================
// D12: S3 outages
// ===========================================================================
//
// The expected behaviour (agreed with the project, not in the README yet):
// PBS relies on the AWS SDK's retries and has no application-level loop
// that waits for S3 to come back. After the SDK gives up:
//  - collecting binlogs from MySQL and writing them to S3: the error is
//    logged, the process stops and exits with a failure exit code;
//  - reading S3 during startup: startup fails, exit with failure;
//  - reading binlogs from S3 to serve a replication client: the exception
//    is logged and that client's session is closed; the process keeps
//    running (if the collector does not fail as well) and the client must
//    reconnect.
// In every case the storage stays consistent: once S3 is back, a fetch
// resumes and the storage matches the server.
//
// The outage is a TCP proxy in the test process between PBS and SeaweedFS
// (storage.uri points at the proxy): "down" closes every open connection
// and closes new ones right after accepting them. The oracle reads the
// objects through the SeaweedFS filer, which the proxy does not affect.

namespace {

class tcp_proxy {
public:
  explicit tcp_proxy(std::uint16_t upstream_port) : upstream_port_{upstream_port} {
    listen_fd_ = open_listener(0U);
    if (listen_fd_ < 0) {
      throw std::runtime_error{"proxy: socket / bind / listen failed"};
    }
    sockaddr_in address{};
    socklen_t length{sizeof address};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    ::getsockname(listen_fd_, reinterpret_cast<sockaddr *>(&address), &length);
    port_ = ntohs(address.sin_port);
    acceptor_ = std::thread{[this]() { accept_loop(); }};
  }
  tcp_proxy(const tcp_proxy &) = delete;
  tcp_proxy &operator=(const tcp_proxy &) = delete;
  tcp_proxy(tcp_proxy &&) = delete;
  tcp_proxy &operator=(tcp_proxy &&) = delete;
  ~tcp_proxy() {
    stop_ = true;
    acceptor_.join();
    std::vector<std::thread> pumps;
    {
      const std::scoped_lock lock{mutex_};
      pumps.swap(pumps_);
    }
    for (auto &pump : pumps) {
      pump.join();
    }
    if (listen_fd_ >= 0) {
      ::close(listen_fd_);
    }
  }

  [[nodiscard]] std::uint16_t port() const noexcept { return port_; }
  // down: open connections are closed, new ones closed right after accept
  void set_down(bool down) { down_ = down; }
  // refusing: the proxy stops listening (a new connection is refused, as
  // by a host whose server process is gone) and closes the open
  // connections; false listens again on the same port (D98)
  void set_refusing(bool refusing) {
    refusing_ = refusing;
    if (refusing) {
      drop_connections();
    }
  }
  // the open connections are closed now; new ones work
  void drop_connections() { ++generation_; }
  // stalled: nothing is forwarded in either direction (connections stay
  // open, also new ones), like a network that stops delivering packets
  void set_stalled(bool stalled) { stalled_ = stalled; }
  // the connection that forwards the next 'bytes' bytes from the upstream
  // server to its client is closed right after them (0: at its next read),
  // e.g. in the middle of an event; once
  void cut_after(std::int64_t bytes) {
    const std::scoped_lock lock{cut_mutex_};
    cut_after_ = bytes;
  }
  [[nodiscard]] bool cut_pending() {
    const std::scoped_lock lock{cut_mutex_};
    return cut_after_ >= 0;
  }
  // bytes forwarded from clients to the upstream server, and the HTTP PUT
  // requests among them ("PUT " anywhere in the stream: the AWS SDK sends
  // absolute-form request lines; D31, what PBS uploads to S3)
  [[nodiscard]] std::uint64_t bytes_to_upstream() const { return bytes_to_upstream_; }
  [[nodiscard]] std::uint64_t put_requests() const { return put_requests_; }
  // new connections go to another upstream port (open ones stay where they
  // are; drop_connections() closes them): another server at the same
  // address (D97)
  void set_upstream_port(std::uint16_t port) { upstream_port_ = port; }
  // HTTP requests forwarded from clients (" HTTP/1." request lines) and the
  // regions of their SigV4 credential scopes
  // ("Credential=<key>/<date>/<region>/s3/aws4_request") (D99)
  [[nodiscard]] std::uint64_t http_requests() const { return http_requests_; }
  [[nodiscard]] std::set<std::string> signed_regions() {
    const std::scoped_lock lock{region_mutex_};
    return signed_regions_;
  }
  void clear_signed_regions() {
    const std::scoped_lock lock{region_mutex_};
    signed_regions_.clear();
  }
  // emulates an S3-compatible server in 'region' (Garage, or MinIO / Ceph
  // RGW with a configured region): a request signed for any other region
  // is answered by the proxy itself with 400 AuthorizationHeaderMalformed
  // and its connection closed; requests signed for 'region' are forwarded
  // (D99)
  void require_region(std::string region) {
    const std::scoped_lock lock{region_mutex_};
    required_region_ = std::move(region);
  }
  // no fault: up, not stalled, no cut pending; the connections opened
  // during a fault are closed
  void clear() {
    cut_after(-1);
    down_ = false;
    stalled_ = false;
    drop_connections();
  }

private:
  // a listening socket on 127.0.0.1:'port' (0: any free port), or -1
  static int open_listener(std::uint16_t port) {
    const int fd{::socket(AF_INET, SOCK_STREAM, 0)};
    if (fd < 0) {
      return -1;
    }
    const int reuse{1};
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    if (::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0 ||
        ::listen(fd, 64) != 0) {
      ::close(fd);
      return -1;
    }
    return fd;
  }

  void accept_loop() {
    while (!stop_) {
      // set_refusing(): close the listening socket, or open it again on
      // the same port (retried until the port can be bound)
      if (refusing_ && listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
      } else if (!refusing_ && listen_fd_ < 0) {
        listen_fd_ = open_listener(port_);
      }
      if (listen_fd_ < 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        continue;
      }
      pollfd waiting{.fd = listen_fd_, .events = POLLIN, .revents = 0};
      if (::poll(&waiting, 1, 50) <= 0) {
        continue;
      }
      const int client{::accept(listen_fd_, nullptr, nullptr)};
      if (client < 0) {
        continue;
      }
      if (down_) {
        ::close(client);  // the outage: connection closed at once
        continue;
      }
      const std::scoped_lock lock{mutex_};
      pumps_.emplace_back([this, client]() { pump(client); });
    }
  }

  void pump(int client) {
    const int upstream{::socket(AF_INET, SOCK_STREAM, 0)};
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(upstream_port_.load());
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    if (upstream < 0 || ::connect(upstream, reinterpret_cast<sockaddr *>(&address),
                                  sizeof address) != 0) {
      ::close(client);
      if (upstream >= 0) {
        ::close(upstream);
      }
      return;
    }
    std::array<char, 65536> buffer{};
    std::array<pollfd, 2> fds{pollfd{.fd = client, .events = POLLIN, .revents = 0},
                              pollfd{.fd = upstream, .events = POLLIN, .revents = 0}};
    const auto generation{generation_.load()};
    while (!stop_ && !down_ && generation_ == generation) {
      if (stalled_) {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        continue;
      }
      if (::poll(fds.data(), fds.size(), 50) <= 0) {
        continue;
      }
      bool closed{false};
      for (std::size_t i{0U}; i < fds.size() && !closed; ++i) {
        if ((fds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
          continue;
        }
        const auto count{::read(fds[i].fd, buffer.data(), buffer.size())};
        if (count <= 0) {
          closed = true;
          break;
        }
        // upstream -> client: a pending cut
        auto forward{static_cast<std::size_t>(count)};
        bool cut_now{false};
        if (i == 1U) {
          const std::scoped_lock lock{cut_mutex_};
          if (cut_after_ >= 0) {
            if (static_cast<std::size_t>(cut_after_) <= forward) {
              forward = static_cast<std::size_t>(cut_after_);
              cut_after_ = -1;
              cut_now = true;
            } else {
              cut_after_ -= static_cast<std::int64_t>(forward);
            }
          }
        }
        if (i == 0U) {
          const std::string_view chunk{buffer.data(), forward};
          for (auto at{chunk.find("PUT ")}; at != std::string_view::npos;
               at = chunk.find("PUT ", at + 1U)) {
            ++put_requests_;
          }
          for (auto at{chunk.find(" HTTP/1.")}; at != std::string_view::npos;
               at = chunk.find(" HTTP/1.", at + 1U)) {
            ++http_requests_;
          }
          if (const auto wrong{check_signed_regions(chunk)}; wrong) {
            // the emulated server's answer; nothing is forwarded
            const auto answer{region_error(*wrong)};
            std::ignore = ::write(client, answer.data(), answer.size());
            closed = true;
            break;
          }

        }
        const int target{fds[1U - i].fd};
        std::size_t written{0U};
        while (written < forward) {
          const auto result{::write(target, buffer.data() + written,
                                    forward - written)};
          if (result <= 0) {
            closed = true;
            break;
          }
          written += static_cast<std::size_t>(result);
        }
        if (i == 0U) {
          bytes_to_upstream_ += written;
        }
        if (cut_now) {
          closed = true;
        }
      }
      if (closed) {
        break;
      }
    }
    ::close(client);
    ::close(upstream);
  }

  // the regions of the credential scopes in a client chunk are recorded;
  // the first one that is not the required region, if any
  std::optional<std::string> check_signed_regions(std::string_view chunk) {
    static constexpr std::string_view marker{"Credential="};
    std::optional<std::string> wrong;
    const std::scoped_lock lock{region_mutex_};
    for (auto at{chunk.find(marker)}; at != std::string_view::npos;
         at = chunk.find(marker, at + 1U)) {
      const auto scope{chunk.substr(at + marker.size(), 256U)};
      const auto first{scope.find('/')};
      const auto second{first == std::string_view::npos ? first : scope.find('/', first + 1U)};
      const auto third{second == std::string_view::npos ? second
                                                        : scope.find('/', second + 1U)};
      if (third == std::string_view::npos) {
        continue;
      }
      std::string region{scope.substr(second + 1U, third - second - 1U)};
      signed_regions_.insert(region);
      if (!required_region_.empty() && region != required_region_ && !wrong) {
        wrong = std::move(region);
      }
    }
    return wrong;
  }

  // what AWS S3 answers a request signed for the wrong region
  std::string region_error(const std::string &wrong) {
    std::string expected;
    {
      const std::scoped_lock lock{region_mutex_};
      expected = required_region_;
    }
    const std::string body{
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<Error><Code>"
        "AuthorizationHeaderMalformed</Code><Message>The authorization header is "
        "malformed; the region '" + wrong + "' is wrong; expecting '" + expected +
        "'</Message><Region>" + expected + "</Region><RequestId>pbt</RequestId></Error>"};
    return "HTTP/1.1 400 Bad Request\r\nContent-Type: application/xml\r\n"
           "Content-Length: " + std::to_string(body.size()) +
           "\r\nConnection: close\r\n\r\n" + body;
  }

  std::atomic<std::uint16_t> upstream_port_;
  std::uint16_t port_{};
  int listen_fd_{-1};  // the acceptor thread's after construction
  std::atomic<bool> refusing_{false};
  std::atomic<bool> stop_{false};
  std::atomic<bool> down_{false};
  std::atomic<bool> stalled_{false};
  std::atomic<std::uint64_t> generation_{0U};
  std::atomic<std::uint64_t> bytes_to_upstream_{0U};
  std::atomic<std::uint64_t> put_requests_{0U};
  std::atomic<std::uint64_t> http_requests_{0U};
  std::mutex region_mutex_;
  std::string required_region_;
  std::set<std::string> signed_regions_;
  std::mutex cut_mutex_;
  std::int64_t cut_after_{-1};
  std::thread acceptor_;
  std::mutex mutex_;
  std::vector<std::thread> pumps_;
};

// the proxy in front of PBT_S3_ENDPOINT
std::unique_ptr<tcp_proxy> make_s3_proxy() {
  const auto endpoint{pbt::detail::env("PBT_S3_ENDPOINT")};
  if (!endpoint) {
    pbt::infrastructure_error("S3 endpoint not configured (PBT_S3_ENDPOINT)");
  }
  const auto colon{endpoint->rfind(':')};
  if (colon == std::string::npos) {
    pbt::infrastructure_error("PBT_S3_ENDPOINT must be http://host:port");
  }
  return std::make_unique<tcp_proxy>(
      static_cast<std::uint16_t>(std::stoul(endpoint->substr(colon + 1U))));
}

// the proxy in front of the MySQL server (PBT_MYSQL_PORT)
std::unique_ptr<tcp_proxy> make_mysql_proxy() {
  return std::make_unique<tcp_proxy>(static_cast<std::uint16_t>(settings().port));
}

// the SDK gives up within this time (generous for ASan builds)
constexpr std::chrono::seconds s3_give_up_time{180};

} // namespace

// Collecting binlogs and writing them to S3 while S3 is down: pull exits
// on its own with a failure exit code (no crash, no hang); once S3 is back
// a fetch resumes and the storage matches the server.
BOOST_AUTO_TEST_CASE(S3OutageWhileCollectingStopsPullMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        const auto proxy{make_s3_proxy()};
        options.s3 = true;
        options.s3_port = proxy->port();
        // every transaction has to reach S3
        options.checkpoint_size = "1";
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload before the outage:");
        auto before{draw_workload(tc, server.info, 4U)};
        before.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, before);
        pull_process pull{tc, *storage};
        wait_until_pull_caught_up(tc, server.sql, pull);
        pull.require_running();

        pbt::note(tc, "S3 down; workload during the outage:");
        proxy->set_down(true);
        auto during{draw_workload(tc, server.info, 3U)};
        during.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, during);
        const auto exited{pull.wait_for_exit(s3_give_up_time)};
        if (!exited || exited->signaled || exited->exit_code == 0) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage));
        }
        pbt::require(exited.has_value(),
                     "pull still running long after S3 became unavailable "
                     "for writing");
        pbt::require(!exited->signaled,
                     "pull crashed after S3 became unavailable (" +
                         exited->describe() + ")");
        pbt::require(exited->exit_code != 0,
                     "pull exited with code 0 after failing to write to S3");

        pbt::note(tc, "S3 up; fetch");
        proxy->set_down(false);
        fetch(tc, *storage);
        require_storage_matches_server(tc, server.sql, server.info, *storage);
      },
      {.test_cases = 6U, .slow = true});
}

// Starting fetch / pull / list while S3 is down: the operation fails with
// a failure exit code (list: a JSON error), no crash, no hang, and the
// storage is unchanged; once S3 is back everything works.
BOOST_AUTO_TEST_CASE(S3OutageAtStartupFailsMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        const auto proxy{make_s3_proxy()};
        options.s3 = true;
        options.s3_port = proxy->port();
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        auto workload{draw_workload(tc, server.info, 4U)};
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);
        std::vector<std::pair<std::string, std::string>> snapshot;
        if (tc.draw("fetch_before_outage", gs::booleans())) {
          pbt::note(tc, "fetch");
          fetch(tc, *storage);
          const auto listing{list(tc, *storage)};
          for (const auto &item : listing.at("result").as_array()) {
            const std::string name{item.at("name").as_string()};
            snapshot.emplace_back(name, storage->stored(name));
          }
        }
        const auto operation_name{tc.draw(
            "operation", gs::sampled_from<std::string>({"fetch", "pull", "list"}))};
        pbt::note(tc, "S3 down; " + operation_name);
        proxy->set_down(true);
        background_run process{{operation_name, storage->config_path}};
        const auto [result, in_time]{process.wait_for(s3_give_up_time)};
        if (!in_time || result.signaled || result.exit_code == 0) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage));
        }
        pbt::require(in_time, operation_name +
                                  " did not give up although S3 is unavailable");
        pbt::require(!result.signaled,
                     operation_name + " crashed while S3 is unavailable (" +
                         result.describe() + ")");
        pbt::require(result.exit_code != 0,
                     operation_name + " succeeded while S3 is unavailable");

        pbt::note(tc, "S3 up");
        proxy->set_down(false);
        for (const auto &[name, content] : snapshot) {
          pbt::require(storage->stored(name) == content,
                       "the failed " + operation_name + " changed " + name);
        }
        fetch(tc, *storage);
        require_storage_matches_server(tc, server.sql, server.info, *storage);
      },
      {.test_cases = 6U, .slow = true});
}

// Serving a replication client from S3 while S3 is down (and the collector
// has nothing to write): the client's dump may fail, but pull keeps
// running, and once S3 is back a new dump receives exactly the server's
// events.
BOOST_AUTO_TEST_CASE(S3OutageWhileServingKeepsPullRunningMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        // position mode only: the oracle is the server's own dump of the
        // same binlog, which rewrite mode (GTID mode) does not keep
        auto options{draw_options(tc, false)};
        const auto proxy{make_s3_proxy()};
        options.s3 = true;
        options.s3_port = proxy->port();
        // nothing for the collector to write during the outage
        options.checkpoint_size.reset();
        options.checkpoint_interval.reset();
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        auto workload{draw_workload(tc, server.info, 4U)};
        // the first binlog is closed and only in S3
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        workload.push_back(operation{.kind = op_kind::flush});
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);
        fetch(tc, *storage);
        // the oldest stored binlog (GTID auto-positioning may have skipped
        // server binlogs without transactions); with two or more stored it
        // is closed and only in S3
        std::vector<std::string> stored_names;
        const auto listing{list(tc, *storage)};
        for (const auto &item : listing.at("result").as_array()) {
          stored_names.emplace_back(item.at("name").as_string());
        }
        pbt::require(stored_names.size() >= 2U,
                     "the workload ends with a rotation and a transaction");
        const auto first{stored_names.front()};

        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        wait_until_pull_caught_up(tc, server.sql, pull);
        const auto server_settings_value{settings()};
        const auto direct{dump_binlog(
            static_cast<std::uint16_t>(server_settings_value.port),
            server_settings_value.user, server_settings_value.password, first, 4U,
            true)};
        pbt::require(direct.error.empty(),
                     "dump from the MySQL server failed: " + direct.error);

        pbt::note(tc, "S3 down; dump " + first + " from the listener");
        proxy->set_down(true);
        const auto during{dump_binlog(listener_port(), "replica",
                                      "replica-password", first, 4U, true)};
        pbt::note(tc, "dump during the outage: " +
                          (during.error.empty() ? std::string{"no error"}
                                                : during.error) +
                          ", " + std::to_string(during.events.size()) + " events");
        // the first binlog exists only in S3: the session is closed
        pbt::require(!during.error.empty(),
                     "a dump that needs S3 succeeded during the outage");
        wait_ms(2000U);
        pull.require_running();

        // "the client must reconnect": the listener runs its sessions on
        // one thread and S3 reads are synchronous, so until the SDK gives
        // up on the outage session's read every new session waits too
        pbt::note(tc, "S3 up; dump again (until it succeeds)");
        proxy->set_down(false);
        const auto recovery_start{std::chrono::steady_clock::now()};
        auto after{dump_binlog(listener_port(), "replica", "replica-password",
                               first, 4U, true)};
        while (!after.error.empty() &&
               std::chrono::steady_clock::now() - recovery_start < s3_give_up_time) {
          pull.require_running();
          wait_ms(1000U);
          after = dump_binlog(listener_port(), "replica", "replica-password",
                              first, 4U, true);
        }
        pbt::note(tc, "listener usable again after " +
                          std::to_string(std::chrono::duration_cast<std::chrono::seconds>(
                                             std::chrono::steady_clock::now() - recovery_start)
                                             .count()) +
                          " s");
        pull.require_running();
        pbt::require(after.error.empty(),
                     "dump from the listener after the outage failed: " +
                         after.error);
        pbt::require_equal(after.events.size(), direct.events.size(),
                           "number of events after the outage");
        for (std::size_t i{0U}; i < after.events.size(); ++i) {
          pbt::require(after.events[i] == direct.events[i],
                       "the listener sent an event that differs from the "
                       "server's after the outage");
        }
        pull.stop();
      },
      {.test_cases = 8U, .slow = true});
}

// ===========================================================================
// D14: GTID_MODE other than ON
// ===========================================================================

// The server changes its GTID mode between workload rounds (one step at a
// time through OFF / OFF_PERMISSIVE / ON_PERMISSIVE / ON), so binlogs hold
// GTID and anonymous transactions, also mixed in one binlog. A
// position-mode storage fetched after every round stays a byte-for-byte
// copy of the server's binlogs.
BOOST_AUTO_TEST_CASE(GtidModeTransitionsMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        static const std::vector<std::string> modes{"OFF", "OFF_PERMISSIVE",
                                                    "ON_PERMISSIVE", "ON"};
        start_case(tc, server, tc.draw("initial_gtid_mode", gs::sampled_from(modes)));
        const auto options{draw_options(tc, false)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        const auto rounds{tc.draw(
            "rounds", gs::integers<std::size_t>({.min_value = 2U, .max_value = 5U}))};
        for (std::size_t round{0U}; round < rounds; ++round) {
          const auto mode{tc.draw("gtid_mode", gs::sampled_from(modes))};
          pbt::note(tc, "round " + std::to_string(round + 1U) + ": gtid_mode " + mode);
          set_gtid_mode(server.sql, server.info, mode);
          apply_all(tc, server.sql, draw_workload(tc, server.info, 4U));
          fetch(tc, *storage);
          require_storage_matches_server(tc, server.sql, server.info, *storage);
        }
      },
      {.test_cases = 30U, .slow = true});
}

// A GTID-mode storage needs a GTID_MODE=ON server (the dump uses
// auto-positioning, which MySQL refuses otherwise): against a server in
// another mode fetch and pull exit with a failure exit code (no crash, no
// endless retrying) and leave the storage as it was - also when the
// storage was filled while the server was still ON.
BOOST_AUTO_TEST_CASE(GtidStorageNeedsGtidOnServerMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc, true)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        std::vector<std::pair<std::string, std::string>> snapshot;
        if (tc.draw("fetch_while_on", gs::booleans())) {
          pbt::note(tc, "workload and fetch while gtid_mode is ON:");
          auto workload{draw_workload(tc, server.info, 4U)};
          workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
          apply_all(tc, server.sql, workload);
          fetch(tc, *storage);
        }
        const auto listing{list(tc, *storage)};
        for (const auto &item : listing.at("result").as_array()) {
          const std::string name{item.at("name").as_string()};
          snapshot.emplace_back(name, storage->stored(name));
        }
        const auto mode{tc.draw("gtid_mode", gs::sampled_from<std::string>(
                                                 {"ON_PERMISSIVE", "OFF_PERMISSIVE", "OFF"}))};
        pbt::note(tc, "gtid_mode " + mode + ", workload:");
        set_gtid_mode(server.sql, server.info, mode);
        auto workload{draw_workload(tc, server.info, 3U)};
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);
        const auto operation_name{tc.draw(
            "operation", gs::sampled_from<std::string>({"fetch", "pull"}))};
        pbt::note(tc, operation_name);
        background_run process{{operation_name, storage->config_path}};
        const auto [result, in_time]{process.wait_for(std::chrono::seconds{60})};
        if (!in_time || result.signaled || result.exit_code == 0) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage));
        }
        pbt::require(in_time, operation_name + " in GTID mode keeps running "
                                               "against a server whose "
                                               "gtid_mode is not ON");
        pbt::require(!result.signaled, operation_name + " crashed (" +
                                           result.describe() + ")");
        pbt::require(result.exit_code != 0,
                     operation_name + " in GTID mode succeeded against a "
                                      "server whose gtid_mode is not ON");
        std::size_t count{0U};
        const auto after{list(tc, *storage)};
        count = after.at("result").as_array().size();
        pbt::require_equal(count, snapshot.size(), "the failed " + operation_name +
                                                       " adds no binlog");
        for (const auto &[name, content] : snapshot) {
          pbt::require(storage->stored(name) == content,
                       "the failed " + operation_name + " changed " + name);
        }
      },
      {.test_cases = 15U, .slow = true});
}

// The README: real MySQL replicas (position-based) can replicate from the
// listener, which reports GTID_MODE from the storage's mode. Source, a
// position-mode storage and the replica all with GTID_MODE=OFF: the
// replica (from the first binlog) catches up with the source's binlog
// position while pull runs and the workload continues, with the same table
// contents.
BOOST_AUTO_TEST_CASE(ReplicaOfPositionStorageGtidOffMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        replica_session replica{"OFF"};
        start_case(tc, server, "OFF");
        const auto options{draw_options(tc, false)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        const auto first{first_binlog_for_replica(tc, options, server.sql, *storage)};
        replica.sql().exec(
            "CHANGE REPLICATION SOURCE TO SOURCE_HOST = '127.0.0.1', "
            "SOURCE_PORT = " + std::to_string(listener_port()) +
            ", SOURCE_USER = 'replica', SOURCE_PASSWORD = 'replica-password', "
            "SOURCE_LOG_FILE = '" + first + "', SOURCE_LOG_POS = 4, "
            "GET_SOURCE_PUBLIC_KEY = 1, SOURCE_CONNECT_RETRY = 1");
        replica.sql().exec("START REPLICA");
        pbt::note(tc, "workload while replicating:");
        auto workload{draw_workload(tc, server.info, 8U)};
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);

        const auto status_row{server.sql.first_row_named(server.info.binlog_status_statement())};
        const auto source_file{field(status_row, "File")};
        const auto source_position{field(status_row, "Position")};
        pbt::note(tc, "source at " + source_file + ":" + source_position);
        const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{30}};
        for (;;) {
          const auto status{replica.sql().first_row_named("SHOW REPLICA STATUS")};
          const auto io_error{field(status, "Last_IO_Error")};
          const auto sql_error{field(status, "Last_SQL_Error")};
          if (!io_error.empty() || !sql_error.empty()) {
            pbt::note(tc, "Last_IO_Error: " + io_error);
            pbt::note(tc, "Last_SQL_Error: " + sql_error);
            pbt::note(tc, "binlog_server log:" + log_tail(*storage));
          }
          pbt::require(io_error.empty(), "replica I/O thread error: " + io_error);
          pbt::require(sql_error.empty(), "replica SQL thread error: " + sql_error);
          if (field(status, "Relay_Source_Log_File") == source_file &&
              field(status, "Exec_Source_Log_Pos") == source_position) {
            break;
          }
          pull.require_running();
          if (std::chrono::steady_clock::now() >= deadline) {
            pbt::note(tc, "replica at " + field(status, "Relay_Source_Log_File") + ":" +
                              field(status, "Exec_Source_Log_Pos"));
            // Which binlogs the storage holds (and how large) tells whether
            // the listener lacks the source's last binlog or only its
            // preamble (PBT-020 listener effect, run #60).
            pbt::note(tc, "storage objects: " + storage_objects_text(*storage));
            std::string server_binlogs;
            for (const auto &row : server.sql.query("SHOW BINARY LOGS")) {
              server_binlogs += row.at(0).value_or("NULL") + "(" +
                                row.at(1).value_or("NULL") + ") ";
            }
            pbt::note(tc, "source binlogs: " + server_binlogs);
          }
          pbt::require(std::chrono::steady_clock::now() < deadline,
                       "the replica did not catch up with the source in 30 s");
          wait_ms(100U);
        }
        const auto checksum_of{[](sql_connection &sql) {
          return sql.query("CHECKSUM TABLE pbt.t1").at(0).at(1).value_or("NULL");
        }};
        pbt::require_equal(checksum_of(replica.sql()), checksum_of(server.sql),
                           "CHECKSUM TABLE pbt.t1 on the replica and the source");
        pull.stop();
      },
      {.test_cases = 15U, .slow = true});
}

// ===========================================================================
// D15: more kinds of binlog content
// ===========================================================================

// The basic workload writes ROW events with full row images, CRC32
// checksums and InnoDB tables only. The varied workload adds what other
// servers write (server settings switched per operation, see op_kind):
// binlog_checksum NONE (and switching back, which rotates the binlog),
// FULL row metadata, STATEMENT / MIXED format with INTVAR / RAND / USER_VAR
// events, MINIMAL / NOBLOB row images, ROWS_QUERY events, XA transactions
// (XA_PREPARE ends a transaction of its own), PARTIAL_UPDATE_ROWS (JSON),
// a non-transactional MyISAM table (its transactions end with a QUERY
// COMMIT, not an XID), LOAD DATA in statement format (BEGIN_LOAD_QUERY /
// EXECUTE_LOAD_QUERY) and transactions of up to 400 KB, compressed or not.
// The properties are the ones of D1, D2, D3, D5, D6 and D7.

BOOST_AUTO_TEST_CASE(VariedEventsFetchMatchesServerMySQL) {
  pbt::check([](hegel::TestCase &tc) {
               fetch_matches_server(tc, false, false, workload_set::varied);
             },
             {.test_cases = 40U, .slow = true});
}

// The same with a GTID_MODE=OFF server and a position-mode storage.
BOOST_AUTO_TEST_CASE(VariedEventsFetchMatchesServerGtidOffMySQL) {
  pbt::check([](hegel::TestCase &tc) {
               fetch_matches_server(tc, false, true, workload_set::varied);
             },
             {.test_cases = 15U, .slow = true});
}

BOOST_AUTO_TEST_CASE(RepeatedFetchResumesVariedEventsMySQL) {
  pbt::check([](hegel::TestCase &tc) {
               repeated_fetch_resumes(tc, false, false, workload_set::varied);
             },
             {.test_cases = 20U, .slow = true});
}

BOOST_AUTO_TEST_CASE(KilledPullResumesVariedEventsMySQL) {
  pbt::check([](hegel::TestCase &tc) {
               killed_pull_resumes(tc, false, false, workload_set::varied);
             },
             {.test_cases = 15U, .slow = true});
}

BOOST_AUTO_TEST_CASE(ListenerServesVariedEventsMySQL) {
  pbt::check([](hegel::TestCase &tc) {
               listener_serves_server_events(tc, false, workload_set::varied);
             },
             {.test_cases = 30U, .slow = true});
}

// Rewrite mode needs CRC32 checksums (README), so no binlog_checksum NONE.
BOOST_AUTO_TEST_CASE(RewriteModeKeepsVariedTransactionsMySQL) {
  pbt::check([](hegel::TestCase &tc) {
               check_rewrite_mode(tc, true, workload_set::varied_crc32);
             },
             {.test_cases = 20U, .slow = true});
}

BOOST_AUTO_TEST_CASE(ReplicaOfListenerVariedEventsMySQL) {
  pbt::check([](hegel::TestCase &tc) {
               replica_of_listener_matches_source(tc, workload_set::varied);
             },
             {.test_cases = 15U, .slow = true});
}

// ===========================================================================
// D16: network faults between PBS and the MySQL server
// ===========================================================================

// README: in 'fetch' mode "any error (network issues, server down, ...)
// results in immediate termination of the program making sure that storage
// is left in consistent state"; in 'pull' mode "any network-related error
// ... does not result in immediate termination of the program. Instead,
// another reconnection attempt is made."
//
// The faults come from a TCP proxy in the test process between PBS and the
// server (connection.port points at it): open connections closed (drop),
// a connection closed after a given number of bytes from the server
// (cut: in the handshake, inside an event header, an event, a packet),
// nothing delivered for a while (stall: longer than read_timeout = 1 s),
// connections refused (outage), and the server killing its dump thread.

namespace {

std::string draw_cut(hegel::TestCase &tc, tcp_proxy &proxy) {
  const auto bytes{tc.draw("cut_after", gs::sampled_from<std::int64_t>(
                                            {0, 1, 4, 19, 60, 200, 1000, 5000,
                                             50000}))};
  proxy.cut_after(bytes);
  return "cut the next connection after " + std::to_string(bytes) +
         " byte(s) from the server";
}

// the dump threads of connections closed by a fault can stay in "has sent
// all binlog" until the server writes again: end them all, so that
// wait_until_pull_caught_up sees only the one of pull's next connection
void restart_dumps(sql_connection &sql) {
  kill_dump_threads(sql);
  wait_ms(500U);
}

} // namespace

// 'pull' through network faults while the workload runs: it never exits,
// and once the network is healthy again it catches up; the storage then
// matches the server, also after a 'fetch'.
BOOST_AUTO_TEST_CASE(NetworkFaultsDuringPullMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        const auto proxy{make_mysql_proxy()};
        options.mysql_port = proxy->port();
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql,
                  {operation{.kind = op_kind::insert_rows, .count = 1}});
        pull_process pull{tc, *storage};
        const auto steps{tc.draw(
            "steps", gs::integers<std::size_t>({.min_value = 1U, .max_value = 8U}))};
        for (std::size_t step{0U}; step < steps; ++step) {
          const auto action{tc.draw(
              "action", gs::sampled_from<std::string>(
                            {"workload", "workload", "sleep", "drop", "cut",
                             "stall", "outage", "kill_dump"}))};
          if (action == "workload") {
            pbt::note(tc, "workload:");
            apply_all(tc, server.sql, draw_workload(tc, server.info, 3U));
          } else if (action == "sleep") {
            const auto delay{tc.draw("sleep_ms", gs::sampled_from<std::uint64_t>(
                                                     {10U, 100U, 400U, 1500U}))};
            pbt::note(tc, "sleep " + std::to_string(delay) + " ms");
            wait_ms(delay);
          } else if (action == "drop") {
            pbt::note(tc, "close pull's connection to the server");
            proxy->drop_connections();
          } else if (action == "cut") {
            pbt::note(tc, draw_cut(tc, *proxy));
          } else if (action == "kill_dump") {
            pbt::note(tc, "the server kills its binlog dump thread");
            kill_dump_threads(server.sql);
          } else {
            const bool stall{action == "stall"};
            const auto duration{tc.draw(
                "fault_ms", gs::sampled_from<std::uint64_t>({300U, 1500U, 4000U}))};
            const bool with_workload{tc.draw("during_fault", gs::booleans())};
            pbt::note(tc, std::string{stall ? "network stalls" : "server unreachable"} +
                              " for " + std::to_string(duration) + " ms" +
                              (with_workload ? ", workload meanwhile:" : ""));
            if (stall) {
              proxy->set_stalled(true);
            } else {
              proxy->set_down(true);
            }
            const auto start{std::chrono::steady_clock::now()};
            if (with_workload) {
              apply_all(tc, server.sql, draw_workload(tc, server.info, 3U));
            }
            const auto elapsed{std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start)};
            if (elapsed.count() < static_cast<std::int64_t>(duration)) {
              wait_ms(duration - static_cast<std::uint64_t>(elapsed.count()));
            }
            proxy->set_stalled(false);
            proxy->set_down(false);
          }
          pull.require_running();
        }
        pbt::note(tc, "network healthy again");
        proxy->clear();
        restart_dumps(server.sql);
        wait_until_pull_caught_up(tc, server.sql, pull);
        pull.require_running();
        pbt::note(tc, "SIGTERM pull, compare, then fetch and compare again");
        pull.stop();
        require_storage_matches_server(tc, server.sql, server.info, *storage);
        fetch(tc, *storage);
        require_storage_matches_server(tc, server.sql, server.info, *storage);
      },
      {.test_cases = 15U, .slow = true});
}

// 'fetch' with a network fault: it terminates (no hang, no crash); if it
// reports success, the storage matches the server; either way the storage
// stays consistent: a fetch over a healthy network afterwards completes it.
BOOST_AUTO_TEST_CASE(NetworkFaultDuringFetchMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        const auto proxy{make_mysql_proxy()};
        options.mysql_port = proxy->port();
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        const auto rounds{tc.draw(
            "rounds", gs::integers<std::size_t>({.min_value = 1U, .max_value = 3U}))};
        for (std::size_t round{0U}; round < rounds; ++round) {
          pbt::note(tc, "round " + std::to_string(round + 1U) + ":");
          apply_all(tc, server.sql, draw_workload(tc, server.info, 6U));
          const auto fault{tc.draw("fault", gs::sampled_from<std::string>(
                                                {"none", "cut", "cut", "stall",
                                                 "outage", "drop"}))};
          std::uint64_t drop_delay{0U};
          if (fault == "cut") {
            pbt::note(tc, draw_cut(tc, *proxy));
          } else if (fault == "stall") {
            pbt::note(tc, "network stalled during the fetch");
            proxy->set_stalled(true);
          } else if (fault == "outage") {
            pbt::note(tc, "server unreachable during the fetch");
            proxy->set_down(true);
          } else if (fault == "drop") {
            drop_delay = tc.draw("drop_ms",
                                 gs::sampled_from<std::uint64_t>({0U, 5U, 30U, 100U}));
            pbt::note(tc, "close the connection " + std::to_string(drop_delay) +
                              " ms into the fetch");
          } else {
            pbt::note(tc, "no fault");
          }
          background_run faulty{{"fetch", storage->config_path}};
          if (fault == "drop") {
            wait_ms(drop_delay);
            proxy->drop_connections();
          }
          const auto [result, in_time]{faulty.wait_for(std::chrono::seconds{60})};
          if (!in_time || result.signaled) {
            pbt::note(tc, "binlog_server log:" + log_tail(*storage));
          }
          pbt::require(in_time, "fetch did not terminate within 60 s of a "
                                "network fault");
          pbt::require(!result.signaled,
                       "fetch crashed after a network fault (" + result.describe() + ")");
          pbt::note(tc, "fetch: " + result.describe());
          if (fault == "none" && result.exit_code != 0) {
            pbt::note(tc, "binlog_server log:" + log_tail(*storage));
          }
          pbt::require(fault != "none" || result.exit_code == 0,
                       "fetch through the proxy failed without a fault (" +
                           result.describe() + ")");
          proxy->clear();
          if (result.exit_code == 0) {
            // a success is a complete copy
            require_storage_matches_server(tc, server.sql, server.info, *storage);
          }
          pbt::note(tc, "fetch over a healthy network");
          fetch(tc, *storage);
          require_storage_matches_server(tc, server.sql, server.info, *storage);
        }
      },
      {.test_cases = 30U, .slow = true});
}

// ===========================================================================
// D17: the storage's disk is full
// ===========================================================================

// README: in 'fetch' mode "any error (network issues, server down, out of
// space, etc) ... results in immediate termination of the program making
// sure that storage is left in consistent state"; in 'pull' mode "more
// serious errors (like out of space, etc.) cause program termination".
//
// A full disk without root rights or a small file system: binlog_server
// runs with RLIMIT_FSIZE (no file may grow beyond the limit) and SIGXFSZ
// ignored, so a write beyond it fails (EFBIG) the way a write to a full
// disk fails (ENOSPC), possibly after a partial write. The limit applies
// to every file binlog_server writes: binlogs, their .json metadata,
// binlog.index, the log, the S3 upload buffer.

namespace {

// small limits are dense: whether a write fails depends on which of the
// small metadata files (metadata.json 31 bytes, <binlog>.json about 120,
// binlog.index 16 per binlog) still fit
std::uint64_t draw_file_size_limit(hegel::TestCase &tc) {
  const auto limit{tc.draw("file_size_limit",
                           gs::sampled_from<std::uint64_t>(
                               {0U, 4U, 32U, 48U, 64U, 80U, 100U, 120U, 160U,
                                300U, 1000U, 5000U, 20000U, 60000U}))};
  pbt::note(tc, "file size limit " + std::to_string(limit) + " bytes");
  return limit;
}

} // namespace

// The storage after a write failure on a full disk is consistent: whatever
// 'fetch' or 'pull' (killed after 60 s if still running) did, a 'fetch'
// with space again succeeds and the storage matches the server.
BOOST_AUTO_TEST_CASE(DiskFullLeavesStorageConsistentMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        options.s3 = (tc.draw("s3", gs::integers<int>({.min_value = 0, .max_value = 3})) == 0) && s3_available();
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        const auto rounds{tc.draw(
            "rounds", gs::integers<std::size_t>({.min_value = 1U, .max_value = 3U}))};
        for (std::size_t round{0U}; round < rounds; ++round) {
          pbt::note(tc, "round " + std::to_string(round + 1U) + ":");
          auto workload{draw_workload(tc, server.info, 6U)};
          if (tc.draw("large_row", gs::booleans())) {
            workload.push_back(operation{.kind = op_kind::large_row, .size = 70000U});
          }
          apply_all(tc, server.sql, workload);
          // always in the first round: creating the first binlog
          if (round == 0U || tc.draw("disk_full", gs::booleans())) {
            const auto limit{draw_file_size_limit(tc)};
            if (tc.draw("pull", gs::booleans())) {
              pull_process pull{tc, *storage, limit};
              auto exited{pull.wait_for_exit(std::chrono::seconds{5})};
              if (!exited) {
                // a graceful stop: kill -9 would mix in PBT-026
                pbt::note(tc, "pull with the limit still running after 5 s: SIGTERM");
                pull.send_term();
                exited = pull.wait_for_exit(std::chrono::seconds{20});
              }
              if (exited) {
                pbt::note(tc, "pull with the limit: " + exited->describe());
              } else {
                pbt::note(tc, "pull ignored SIGTERM for 20 s: kill -9");
                pull.kill();
              }
            } else {
              background_run limited{{"fetch", storage->config_path}, limit};
              const auto [result, in_time]{limited.wait_for(std::chrono::seconds{60})};
              pbt::note(tc, "fetch with the limit: " +
                                (in_time ? result.describe() : std::string{"killed after 60 s"}));
            }
          }
          pbt::note(tc, "fetch with space again");
          fetch(tc, *storage);
          require_storage_matches_server(tc, server.sql, server.info, *storage);
        }
      },
      {.test_cases = 40U, .slow = true});
}

// 'fetch' that cannot write terminates (no crash, no hang); it may report
// success (exit code 0) only if the storage holds a complete copy.
BOOST_AUTO_TEST_CASE(DiskFullFetchSucceedsOnlyWhenCompleteMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        options.s3 = (tc.draw("s3", gs::integers<int>({.min_value = 0, .max_value = 3})) == 0) && s3_available();
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        if (tc.draw("fetch_with_space_first", gs::booleans())) {
          pbt::note(tc, "workload, fetch with space:");
          apply_all(tc, server.sql, draw_workload(tc, server.info, 4U));
          fetch(tc, *storage);
        }
        pbt::note(tc, "workload:");
        auto workload{draw_workload(tc, server.info, 6U)};
        if (tc.draw("large_row", gs::booleans())) {
          workload.push_back(operation{.kind = op_kind::large_row, .size = 70000U});
        }
        apply_all(tc, server.sql, workload);
        const auto limit{draw_file_size_limit(tc)};
        background_run limited{{"fetch", storage->config_path}, limit};
        const auto [result, in_time]{limited.wait_for(std::chrono::seconds{60})};
        pbt::note(tc, "fetch with the limit: " +
                          (in_time ? result.describe() : std::string{"hangs"}));
        if (!in_time || result.signaled) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage));
        }
        pbt::require(in_time, "fetch did not terminate within 60 s on a full disk");
        pbt::require(!result.signaled,
                     "fetch crashed on a full disk (" + result.describe() + ")");
        if (result.exit_code == 0) {
          pbt::note(tc, "(fetch reported success: the storage must be complete)");
          require_storage_matches_server(tc, server.sql, server.info, *storage);
        }
      },
      {.test_cases = 40U, .slow = true});
}

// 'pull' that cannot write stops with a failure exit code (no crash, no
// hang): with checkpoint_size 1 every transaction is written, so it exits
// on its own; without checkpointing the data is written when it stops
// (SIGTERM), and that failure must show in its exit code.
BOOST_AUTO_TEST_CASE(DiskFullStopsPullMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        const bool checkpointing{tc.draw("checkpoint_every_transaction", gs::booleans())};
        options.checkpoint_size = checkpointing ? std::optional<std::string>{"1"}
                                                : std::nullopt;
        options.checkpoint_interval.reset();
        options.s3 = (tc.draw("s3", gs::integers<int>({.min_value = 0, .max_value = 3})) == 0) && s3_available();
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload before pull:");
        apply_all(tc, server.sql, draw_workload(tc, server.info, 4U));
        const auto limit{draw_file_size_limit(tc)};
        pull_process pull{tc, *storage, limit};
        // more than the limit has to be written: a 70000 byte row
        pbt::note(tc, "workload while pull runs:");
        auto workload{draw_workload(tc, server.info, 3U)};
        workload.push_back(operation{.kind = op_kind::large_row, .size = 70000U});
        apply_all(tc, server.sql, workload);
        auto exited{pull.wait_for_exit(std::chrono::seconds{checkpointing ? 60 : 5})};
        if (!exited && !checkpointing) {
          pbt::note(tc, "SIGTERM pull (it writes when it stops)");
          pull.send_term();
          exited = pull.wait_for_exit(std::chrono::seconds{20});
        }
        if (!exited || exited->signaled || exited->exit_code == 0) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage));
        }
        pbt::require(exited.has_value(), "pull did not stop on a full disk");
        pbt::note(tc, "pull: " + exited->describe());
        pbt::require(!exited->signaled,
                     "pull crashed on a full disk (" + exited->describe() + ")");
        pbt::require(exited->exit_code != 0,
                     "pull reported success (exit code 0) although it could not "
                     "write to the storage");
      },
      {.test_cases = 25U, .slow = true});
}

// ===========================================================================
// D18: several processes on one storage
// ===========================================================================

// PBS has no storage lock, and the README warns only about purge_binlogs
// running while another instance fetches / pulls into the same storage. A
// second writer (a cron 'fetch' while 'pull' runs, or a second 'pull')
// therefore has to be either refused or harmless: neither process
// crashes, and once both have stopped, a 'fetch' succeeds and the storage
// matches the server.

namespace {

// a copy of the storage's configuration for a second process: its own log,
// instance.local_settings_path (README: each instance on a host gets its
// own), replication server_id (MySQL ends the older dump of a replica with
// the same server_id) and listener port
std::string second_config(const pbs_storage &storage) {
  auto config{json::parse(read_file(storage.config_path)).as_object()};
  config["logger"].as_object()["file"] =
      (storage.directory.path() / "binsrv-second.log").string();
  const auto second_local_settings{storage.directory.path() /
                                   "local-settings-second"};
  fs::create_directories(second_local_settings);
  config["instance"].as_object()["local_settings_path"] =
      second_local_settings.string();
  config["replication"].as_object()["server_id"] = 4243;
  config["replication_source"].as_object()["port"] =
      static_cast<unsigned>(listener_port()) + 1U;
  const auto path{(storage.directory.path() / "config-second.json").string()};
  std::ofstream{path} << json::serialize(config);
  return path;
}

} // namespace

BOOST_AUTO_TEST_CASE(SecondWriterKeepsStorageConsistentMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        const auto second_path{second_config(*storage)};
        pbt::note(tc, "workload before:");
        apply_all(tc, server.sql, draw_workload(tc, server.info, 4U));
        pull_process pull{tc, *storage};
        // mostly while the first one starts up and writes its first binlog
        const auto delay{tc.draw("second_after_ms", gs::sampled_from<std::uint64_t>(
                                                        {0U, 0U, 20U, 50U, 200U, 1500U}))};
        wait_ms(delay);
        const auto second_kind{tc.draw(
            "second", gs::sampled_from<std::string>({"fetch", "pull"}))};
        pbt::note(tc, "after " + std::to_string(delay) + " ms a second '" +
                          second_kind + "' on the same storage; workload:");
        background_run second{{second_kind, second_path}};
        apply_all(tc, server.sql, draw_workload(tc, server.info, 4U));
        if (second_kind == "pull") {
          wait_ms(tc.draw("both_for_ms",
                          gs::sampled_from<std::uint64_t>({100U, 1000U, 3000U})));
          // a SIGTERM before the handlers are installed terminates any
          // program: wait for the second pull to log them (or to exit)
          const auto second_log{storage->directory.path() / "binsrv-second.log"};
          const auto deadline{std::chrono::steady_clock::now() +
                              std::chrono::seconds{20}};
          while (read_file_if_exists(second_log)
                         .find("set custom handlers for SIGINT and SIGTERM") ==
                     std::string::npos &&
                 !second.poll() && std::chrono::steady_clock::now() < deadline) {
            wait_ms(10U);
          }
          second.send(SIGTERM);
        }
        const auto [second_result, in_time]{second.wait_for(std::chrono::seconds{60})};
        pbt::note(tc, "second " + second_kind + ": " +
                          (in_time ? second_result.describe()
                                   : std::string{"still running after 60 s"}));
        pbt::require(in_time, "the second " + second_kind + " did not stop");
        pbt::require(!second_result.signaled,
                     "the second " + second_kind + " crashed (" +
                         second_result.describe() + ")");
        // the first one may have failed because of the second one: then it
        // must have exited, not crashed
        if (const auto exited{pull.wait_for_exit(std::chrono::seconds{0})}; exited) {
          pbt::note(tc, "first pull exited: " + exited->describe());
          pbt::require(!exited->signaled,
                       "the first pull crashed (" + exited->describe() + ")");
        } else {
          pbt::note(tc, "SIGTERM the first pull");
          pull.send_term();
          const auto stopped{pull.wait_for_exit(std::chrono::seconds{20})};
          pbt::require(stopped.has_value(), "the first pull did not stop on SIGTERM");
          pbt::note(tc, "first pull: " + stopped->describe());
          pbt::require(!stopped->signaled,
                       "the first pull crashed (" + stopped->describe() + ")");
        }
        pbt::note(tc, "fetch alone");
        fetch(tc, *storage);
        require_storage_matches_server(tc, server.sql, server.info, *storage);
      },
      {.test_cases = 60U, .slow = true});
}

// 'list' while 'pull' writes (monitoring): every call succeeds and shows a
// consistent prefix of the server's binary log: binlogs the server has, in
// its order, none larger than on the server.
BOOST_AUTO_TEST_CASE(ListDuringPullIsConsistentMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        // position mode only: the listed names are compared with the server's
        // binlogs, which rewrite mode (GTID mode) renames
        const auto options{draw_options(tc, false)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pull_process pull{tc, *storage};
        const auto rounds{tc.draw(
            "rounds", gs::integers<std::size_t>({.min_value = 1U, .max_value = 6U}))};
        std::size_t calls{0U};
        for (std::size_t round{0U}; round < rounds; ++round) {
          pbt::note(tc, "workload:");
          apply_all(tc, server.sql, draw_workload(tc, server.info, 3U));
          const auto polls{tc.draw("polls", gs::integers<std::size_t>(
                                                {.min_value = 1U, .max_value = 5U}))};
          for (std::size_t poll{0U}; poll < polls; ++poll) {
            const auto result{run({"list", storage->config_path})};
            ++calls;
            if (result.signaled || result.exit_code != 0) {
              pbt::note(tc, "list output: " + result.output);
            }
            pbt::require(!result.signaled && result.exit_code == 0,
                         "list during pull failed (" + result.describe() + ")");
            const auto response{json::parse(result.output).as_object()};
            pbt::require_equal(std::string{response.at("status").as_string()},
                               std::string{"success"}, "list status during pull");
            const auto server_side{server_binlogs(server.sql)};
            const auto &listed{response.at("result").as_array()};
            pbt::require(listed.size() <= server_side.size(),
                         "list during pull shows more binlogs than the server has");
            for (std::size_t i{0U}; i < listed.size(); ++i) {
              const auto &item{listed[i].as_object()};
              const std::string name{item.at("name").as_string()};
              // GTID mode may skip a leading binlog without transactions
              const auto it{std::ranges::find(server_side, name, &server_binlog::name)};
              pbt::require(it != server_side.end(),
                           "list during pull shows " + name +
                               ", which the server does not have");
              pbt::require(item.at("size").to_number<std::uint64_t>() <= it->size,
                           "list during pull: " + name + " larger than on the server");
              if (i > 0U) {
                const std::string previous{listed[i - 1U].as_object().at("name").as_string()};
                pbt::require(previous < name, "list during pull: binlogs out of order");
              }
            }
          }
          pull.require_running();
        }
        pbt::note(tc, std::to_string(calls) + " list call(s) during pull");
        pull.stop();
      },
      {.test_cases = 25U, .slow = true});
}

// ===========================================================================
// D19: the source fails over to its replica
// ===========================================================================

// The second private server becomes a GTID replica (SOURCE_AUTO_POSITION)
// of the source, with its own max_binlog_size, so its binlogs hold the same
// transactions in other files at other positions. The storage is fetched
// from the source, then the replica is promoted (replication stopped and
// reset, its own workload) and the storage is fetched from it: what PBS
// sees when the primary fails over and binlog_server is pointed at the new
// primary (a restart with another connection.port).
//
// The README does not describe a change of source. Rewrite mode exists for
// storages whose layout does not follow the source's, so there the storage
// has to continue. In plain GTID mode the stored binlogs are copies of the
// source's files, which the new primary does not have: PBS may continue
// correctly or refuse, but must not damage the storage.
//
// A lagging replica (it lacks the storage's last transactions) is accepted
// by MySQL as well: a source refuses a replica's GTID set only for GTIDs
// with its own server_uuid. So there too PBS may continue or refuse.
// Continuing means: the storage holds what it held plus the new primary's
// transactions, each once.

namespace {

// a copy of the storage's configuration that connects to another port
std::string config_for_port(const pbs_storage &storage, std::uint16_t port) {
  auto config{json::parse(read_file(storage.config_path)).as_object()};
  config["connection"].as_object()["port"] = unsigned{port};
  const auto path{(storage.directory.path() /
                   ("config-port-" + std::to_string(port) + ".json"))
                      .string()};
  std::ofstream{path} << json::serialize(config);
  return path;
}

std::uint16_t replica_port() {
  const auto port{pbt::detail::env("PBT_MYSQL_REPLICA_PORT")};
  if (!port) {
    pbt::infrastructure_error("replica server not configured: PBT_MYSQL_REPLICA_PORT");
  }
  return static_cast<std::uint16_t>(std::stoul(*port));
}

// the replica server replicating from the source with auto-positioning
void start_gtid_replication(hegel::TestCase &tc, sql_connection &replica) {
  const auto source{settings()};
  const auto max_binlog_size{tc.draw(
      "replica_max_binlog_size",
      gs::sampled_from<std::uint64_t>({4096U, 16384U, 1073741824U}))};
  pbt::note(tc, "replica of the source (auto-positioning), max_binlog_size " +
                    std::to_string(max_binlog_size));
  replica.exec("SET GLOBAL max_binlog_size = " + std::to_string(max_binlog_size));
  replica.exec("CHANGE REPLICATION SOURCE TO SOURCE_HOST = '127.0.0.1', "
               "SOURCE_PORT = " + std::to_string(source.port) +
               ", SOURCE_USER = '" + source.user + "', SOURCE_PASSWORD = '" +
               source.password + "', SOURCE_AUTO_POSITION = 1, "
               "GET_SOURCE_PUBLIC_KEY = 1, SOURCE_CONNECT_RETRY = 1");
  replica.exec("START REPLICA");
}

// waits until the replica has applied everything the source has
void wait_for_replica(hegel::TestCase &tc, sql_connection &source,
                      sql_connection &replica) {
  const auto expected{server_executed(source)};
  const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{30}};
  for (;;) {
    const auto status{replica.first_row_named("SHOW REPLICA STATUS")};
    const auto io_error{field(status, "Last_IO_Error")};
    const auto sql_error{field(status, "Last_SQL_Error")};
    if (!io_error.empty() || !sql_error.empty()) {
      pbt::infrastructure_error("the replica failed: " + io_error + sql_error);
    }
    if (server_executed(replica) == expected) {
      return;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      pbt::note(tc, "replica: " + server_executed(replica).str() +
                        ", source: " + expected.str());
      pbt::infrastructure_error("the replica did not catch up with the source in 30 s");
    }
    wait_ms(100U);
  }
}

// the storage's list result as text (to see that it did not change)
std::string listed_text(hegel::TestCase &tc, const pbs_storage &storage) {
  return json::serialize(list(tc, storage).at("result"));
}

// the union of the stored binlogs' added_gtids
gtids::gtid_set stored_gtids(hegel::TestCase &tc, const pbs_storage &storage) {
  gtids::gtid_set result;
  const auto response{list(tc, storage)};
  for (const auto &value : response.at("result").as_array()) {
    result += gtids::gtid_set{
        std::string_view{value.as_object().at("added_gtids").as_string()}};
  }
  return result;
}

// runs fetch with another configuration file
run_result fetch_with(const std::string &config_path) {
  return run({"fetch", config_path});
}

// the storage holds every GTID of 'expected' exactly once: the binlogs are
// well-formed, each one's previous_gtids is the union of the earlier ones'
// added_gtids, no GTID is added twice, no GTID_LOG event appears twice
void require_storage_holds_once(hegel::TestCase &tc, const pbs_storage &storage,
                                const gtids::gtid_set &expected) {
  const auto response{list(tc, storage)};
  gtids::gtid_set stored;
  std::vector<std::string> events;
  for (const auto &value : response.at("result").as_array()) {
    const auto &item{value.as_object()};
    const std::string name{item.at("name").as_string()};
    const auto walked{walk(storage.plaintext(name), "stored " + name)};
    events.insert(events.end(), walked.untagged_gtids.begin(),
                  walked.untagged_gtids.end());
    pbt::require_equal(
        gtids::gtid_set{std::string_view{item.at("previous_gtids").as_string()}},
        stored, "list: previous_gtids of " + name);
    const gtids::gtid_set added{std::string_view{item.at("added_gtids").as_string()}};
    pbt::require_equal(added - stored, added,
                       "list: " + name + " adds GTIDs an earlier binlog has");
    stored += added;
  }
  pbt::require_equal(stored, expected,
                     "stored GTIDs = the stored ones before plus the new primary's");
  auto sorted{events};
  std::ranges::sort(sorted);
  const auto duplicate{std::ranges::adjacent_find(sorted)};
  pbt::require(duplicate == sorted.end(),
               "a transaction is stored twice: " +
                   (duplicate == sorted.end() ? std::string{} : *duplicate));
}

// SHOW BINARY LOGS of a server with each binlog's Previous_gtids, e.g.
// "binlog.000001(<size>, prev '') binlog.000002(<size>, prev '...:1-4')"
std::string new_primary_binlogs(sql_connection &sql) {
  std::string text;
  for (const auto &binlog : server_binlogs(sql)) {
    text += binlog.name + "(" + std::to_string(binlog.size) + ", prev '" +
            server_previous_gtids(sql, binlog.name).str() + "') ";
  }
  return text;
}

enum class failover_kind : std::uint8_t { up_to_date, lagging };

// position_mode: a position-mode storage (no rewrite)
void failover(hegel::TestCase &tc, bool rewrite, failover_kind kind,
              bool position_mode = false) {
  server_session server;
  start_case(tc, server);
  replica_session replica;
  start_gtid_replication(tc, replica.sql());
  auto options{draw_options(tc, !position_mode)};
  if (rewrite) {
    // without checksum verification rewrite mode is PBT-022
    // (RewriteModeWithoutChecksumVerificationMySQL)
    options.verify_checksum = true;
    options.rewrite_file_size =
        tc.draw("file_size", gs::sampled_from<std::string>({"1K", "4K", "64K"}));
  }
  pbt::note(tc, "binlog_server: " + describe(options));
  const auto storage{make_storage(options)};
  const auto new_primary_config{config_for_port(*storage, replica_port())};

  // the storage follows the source; the replica keeps up (or, lagging,
  // stops before the last transactions the storage gets)
  const auto rounds{tc.draw("rounds", gs::integers<std::size_t>(
                                          {.min_value = 1U, .max_value = 3U}))};
  for (std::size_t round{0U}; round < rounds; ++round) {
    pbt::note(tc, "source round " + std::to_string(round + 1U) + ":");
    auto workload{draw_workload(tc, server.info, 4U)};
    workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
    apply_all(tc, server.sql, workload);
    wait_for_replica(tc, server.sql, replica.sql());
    fetch(tc, *storage);
  }
  if (kind == failover_kind::lagging) {
    pbt::note(tc, "the replica stops; the source writes more, the storage gets it:");
    replica.sql().exec("STOP REPLICA");
    apply_all(tc, server.sql,
              {operation{.kind = op_kind::insert_rows, .count = 1}});
    fetch(tc, *storage);
  } else if (tc.draw("source_ahead_of_storage", gs::booleans())) {
    pbt::note(tc, "the source writes more, the replica gets it, the storage not:");
    apply_all(tc, server.sql, draw_workload(tc, server.info, 3U));
    wait_for_replica(tc, server.sql, replica.sql());
  }

  pbt::note(tc, "failover: the replica becomes the primary; its workload:");
  replica.sql().exec("STOP REPLICA");
  replica.sql().exec("RESET REPLICA ALL");
  server_info replica_info{inspect(replica.sql())};
  apply_all(tc, replica.sql(), draw_workload(tc, replica_info, 4U));
  const auto before{listed_text(tc, *storage)};
  // position mode: list has no GTIDs
  const auto stored_before{position_mode ? gtids::gtid_set{}
                                         : stored_gtids(tc, *storage)};
  const auto result{fetch_with(new_primary_config)};
  pbt::note(tc, "fetch from the new primary: " + result.describe());
  if (result.signaled || (rewrite && kind == failover_kind::up_to_date &&
                          result.exit_code != 0)) {
    pbt::note(tc, "binlog_server log:" + log_tail(*storage));
  }
  pbt::require(!result.signaled,
               "fetch from the new primary crashed (" + result.describe() + ")");
  if (position_mode) {
    // the stored binlog name / position is a place in the old source's
    // files: on another server it means nothing, so following it would
    // splice unrelated data into the storage
    const auto after{listed_text(tc, *storage)};
    if (result.exit_code == 0 || after != before) {
      pbt::note(tc, "list before: " + before);
      pbt::note(tc, "list after:  " + after);
      pbt::note(tc, "binlog_server log:" + log_tail(*storage));
    }
    pbt::require(result.exit_code != 0,
                 "a position-mode storage followed a failover to another server");
    pbt::require(after == before, "the refused fetch left the storage as it was");
    return;
  }
  if (rewrite && kind == failover_kind::up_to_date) {
    pbt::require(result.exit_code == 0, "rewrite mode: fetch from the new primary failed (" +
                                            result.describe() + ")");
  }
  if (result.exit_code == 0) {
    auto expected{stored_before};
    expected += server_executed(replica.sql());
    if (const auto stored_after{stored_gtids(tc, *storage)}; stored_after != expected) {
      // fetch reported success but did not store everything (Jenkins #32)
      pbt::note(tc, "list before: " + before);
      pbt::note(tc, "list after:  " + listed_text(tc, *storage));
      pbt::note(tc, "new primary's binlogs: " + new_primary_binlogs(replica.sql()));
      pbt::note(tc, "binlog_server log:" + log_tail(*storage, 40U));
    }
    require_storage_holds_once(tc, *storage, expected);
  } else {
    pbt::note(tc, "(refused)");
    const auto after{listed_text(tc, *storage)};
    if (after != before) {
      pbt::note(tc, "list before: " + before);
      pbt::note(tc, "list after:  " + after);
      pbt::note(tc, "binlog_server log:" + log_tail(*storage));
    }
    pbt::require(after == before, "the refused fetch left the storage as it was");
  }
}

} // namespace

BOOST_AUTO_TEST_CASE(FailoverRewriteModeContinuesMySQL) {
  pbt::check([](hegel::TestCase &tc) {
               failover(tc, true, failover_kind::up_to_date);
             },
             {.test_cases = 30U, .slow = true});
}

BOOST_AUTO_TEST_CASE(FailoverGtidModeIsCorrectOrRefusedMySQL) {
  pbt::check([](hegel::TestCase &tc) {
               failover(tc, false, failover_kind::up_to_date);
             },
             {.test_cases = 40U, .slow = true});
}

BOOST_AUTO_TEST_CASE(FailoverToLaggingReplicaIsCorrectOrRefusedMySQL) {
  pbt::check([](hegel::TestCase &tc) {
               failover(tc, tc.draw("rewrite", gs::booleans()), failover_kind::lagging);
             },
             {.test_cases = 20U, .slow = true});
}

// ===========================================================================
// D20: recovery after an interrupted operation (README "Storage consistency
// checks", upstream PBS-59)
// ===========================================================================

// README: binlog.index defines the set of binlog files. Objects left by an
// interrupted operation are garbage and removed when the storage is opened
// by fetch / pull / purge_binlogs: the binlog file (and its metadata) that
// follows the last indexed one (interrupted rotation), binlog files with
// the same base name as the first indexed one and a smaller sequence number
// (interrupted purge), a single binlog file without binlog.index
// (interrupted creation of the first binlog), *.tmp objects. Any other
// unindexed object makes the storage inconsistent: the operation fails and
// nothing is removed.

namespace {

std::vector<std::string> listed_names(hegel::TestCase &tc, const pbs_storage &storage);

std::string first_binlog_for_replica(hegel::TestCase &tc, const pbs_options &options,
                                     sql_connection &sql, const pbs_storage &storage) {
  if (!options.gtid_mode) {
    return server_binlogs(sql).front().name;
  }
  sql.exec("INSERT INTO pbt.t1 (v, b) VALUES (0, 'first')");
  const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{30}};
  while (std::chrono::steady_clock::now() < deadline) {
    if (const auto names{listed_names(tc, storage)}; !names.empty()) {
      return names.front();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{200});
  }
  pbt::note(tc, "(pull stored no binlog in 30 s; the replica names rw.000001)");
  return "rw.000001";
}

std::vector<std::string> listed_names(hegel::TestCase &tc, const pbs_storage &storage) {
  std::vector<std::string> result;
  const auto response{list(tc, storage)};
  for (const auto &item : response.at("result").as_array()) {
    result.emplace_back(item.as_object().at("name").as_string());
  }
  return result;
}

std::string joined(const std::vector<std::string> &names) {
  std::string result;
  for (const auto &name : names) {
    result += name + " ";
  }
  return result;
}

// the objects of a file storage (name and size), sorted
std::vector<std::string> vault_objects(const pbs_storage &storage) {
  std::vector<std::string> result;
  for (const auto &entry : fs::directory_iterator{storage.vault()}) {
    result.push_back(entry.path().filename().string() + "(" +
                     std::to_string(entry.is_regular_file() ? entry.file_size() : 0U) + ")");
  }
  std::ranges::sort(result);
  return result;
}

// a file storage holds exactly metadata.json, binlog.index and the listed
// binlogs with their metadata: no garbage left behind
void require_no_leftovers(hegel::TestCase &tc, const pbs_storage &storage) {
  if (storage.options.s3) {
    return;
  }
  std::vector<std::string> expected{"binlog.index", "metadata.json"};
  for (const auto &name : listed_names(tc, storage)) {
    expected.push_back(name);
    expected.push_back(name + ".json");
  }
  std::ranges::sort(expected);
  std::vector<std::string> actual;
  for (const auto &entry : fs::directory_iterator{storage.vault()}) {
    actual.push_back(entry.path().filename().string());
  }
  std::ranges::sort(actual);
  pbt::require_equal(joined(actual), joined(expected),
                     "storage objects: the indexed binlogs and nothing else");
}

std::string binlog_name(std::uint64_t sequence) {
  auto text{std::to_string(sequence)};
  text.insert(0U, text.size() < 6U ? 6U - text.size() : 0U, '0');
  return "binlog." + text;
}

std::uint64_t sequence_of(const std::string &name) {
  return std::stoull(name.substr(name.rfind('.') + 1U));
}

// how long binlog_server takes to start and exit ('version', the fastest
// of three runs), measured once per test process: kill delays are drawn
// around it, so that they hit an operation's work, also in slow (ASan)
// builds
std::uint64_t startup_ms() {
  static const std::uint64_t value{[]() {
    std::uint64_t best{1000U};
    for (int i{0}; i < 3; ++i) {
      const auto start{std::chrono::steady_clock::now()};
      std::ignore = run({"version"});
      const auto elapsed{std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start)};
      best = std::min(best, static_cast<std::uint64_t>(elapsed.count()));
    }
    return best;
  }()};
  return value;
}

// a workload that leaves at least three binlogs
// (5000-byte rows: in rewrite mode (GTID mode) with rewrite_file_size 1K
// each of them ends a stored binlog, so the storage gets three as well)
void apply_multi_binlog_workload(hegel::TestCase &tc, server_session &server) {
  auto workload{draw_workload(tc, server.info, 5U)};
  for (int i{0}; i < 2; ++i) {
    workload.push_back(operation{.kind = op_kind::large_row, .size = 5000U});
    workload.push_back(operation{.kind = op_kind::flush});
  }
  workload.push_back(operation{.kind = op_kind::large_row, .size = 5000U});
  apply_all(tc, server.sql, workload);
}

} // namespace

// purge_binlogs interrupted (kill -9 at a random moment, or a full disk):
// the next fetch opens the storage; it then holds either all binlogs (the
// purge did not commit) or all but the purged ones (it committed) - nothing
// in between - matching the server, without leftover objects; a purge that
// reported success has committed; the storage keeps working.
BOOST_AUTO_TEST_CASE(InterruptedPurgeIsRecoveredMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        options.s3 = (tc.draw("s3", gs::integers<int>({.min_value = 0, .max_value = 2})) == 0) && s3_available();
        if (options.gtid_mode) {
          options.rewrite_file_size = "1K";  // several binlogs from a small workload
        }
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        apply_multi_binlog_workload(tc, server);
        fetch(tc, *storage);
        auto before{listed_names(tc, *storage)};
        // rewrite mode (GTID mode) rotates by size only, at a transaction
        // boundary within one session (PBT-076: not before the first
        // transaction after a reconnect): commit more, two per fetch, until
        // the storage has two binlogs
        for (int attempt{0}; attempt < 5 && before.size() < 2U; ++attempt) {
          apply_all(tc, server.sql, {operation{.kind = op_kind::large_row, .size = 5000U},
                                     operation{.kind = op_kind::large_row, .size = 5000U}});
          fetch(tc, *storage);
          before = listed_names(tc, *storage);
        }
        pbt::require(before.size() >= 2U, "the workload left several stored binlogs");
        // the draw's range must not depend on the stored binlog count (it
        // varies with the server's rotations): Hegel replays a saved example
        // with the same choices and refuses a range that changed (Jenkins #65,
        // "data generation is non-deterministic")
        const auto target_index{
            tc.draw("target", gs::integers<std::size_t>({.max_value = 15U})) %
            (before.size() - 1U)};
        const auto &target{before[target_index]};
        const std::vector<std::string> after_commit(
            before.begin() + static_cast<std::ptrdiff_t>(target_index) + 1, before.end());
        bool reported_success{false};
        if (tc.draw("disk_full", gs::booleans())) {
          const auto limit{tc.draw("file_size_limit", gs::sampled_from<std::uint64_t>(
                                                          {0U, 4U, 16U, 32U, 64U}))};
          pbt::note(tc, "purge_binlogs " + target + " with at most " +
                            std::to_string(limit) + " bytes per file");
          const auto result{run({"purge_binlogs", storage->config_path, target}, limit)};
          pbt::note(tc, "purge_binlogs: " + result.describe() + ", " + result.output);
          pbt::require(!result.signaled, "purge_binlogs crashed (" + result.describe() + ")");
          reported_success = result.exit_code == 0 &&
                             result.output.find("\"status\":\"success\"") != std::string::npos;
        } else {
          // around the end of the startup: the purge itself takes a few ms
          const auto offset{tc.draw("kill_offset_percent", gs::sampled_from<int>(
                                                               {100, 110, 120, 130, 140, 150,
                                                                160, 180, 200, 50, 0}))};
          // an S3 purge spends most of its time like 'list' (SDK, listing):
          // timed on this storage
          std::uint64_t base{startup_ms()};
          if (options.s3) {
            const auto start{std::chrono::steady_clock::now()};
            std::ignore = run({"list", storage->config_path});
            base = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count());
          }
          const auto delay{base * static_cast<std::uint64_t>(offset) / 100U};
          pbt::note(tc, "purge_binlogs " + target + ", kill -9 after " +
                            std::to_string(delay) + " ms");
          background_run purge{{"purge_binlogs", storage->config_path, target}};
          wait_ms(delay);
          purge.send(SIGKILL);
          pbt::note(tc, "purge_binlogs: " + purge.wait().describe());
        }
        pbt::note(tc, "fetch (opens and repairs the storage)");
        fetch(tc, *storage);
        const auto after{listed_names(tc, *storage)};
        pbt::note(tc, "binlogs before: " + joined(before) + "; after: " + joined(after));
        pbt::require(after == before || after == after_commit,
                     "after an interrupted purge the storage holds all binlogs or "
                     "all but the purged ones");
        if (reported_success) {
          pbt::require(after == after_commit,
                       "purge_binlogs reported success but the binlogs are still there");
        }
        require_storage_matches_server(tc, server.sql, server.info, *storage,
                                       {.storage_purged = true});
        require_no_leftovers(tc, *storage);
        pbt::note(tc, "more workload, fetch:");
        apply_all(tc, server.sql, draw_workload(tc, server.info, 3U));
        fetch(tc, *storage);
        require_storage_matches_server(tc, server.sql, server.info, *storage,
                                       {.storage_purged = true});
      },
      {.test_cases = 40U, .slow = true});
}

// fetch into an empty storage killed (kill -9) early, possibly several
// times: the next fetch repairs the storage (an interrupted creation of the
// first binlog) and the storage matches the server, without leftovers.
BOOST_AUTO_TEST_CASE(KilledFirstFetchIsRecoveredMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        options.s3 = (tc.draw("s3", gs::booleans())) && s3_available();
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        auto workload{draw_workload(tc, server.info, 6U)};
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);
        const auto kills{tc.draw("kills", gs::integers<std::size_t>(
                                              {.min_value = 1U, .max_value = 3U}))};
        for (std::size_t kill{0U}; kill < kills; ++kill) {
          const auto delay{tc.draw("kill_after_ms", gs::sampled_from<std::uint64_t>(
                                                        {0U, 2U, 5U, 10U, 20U, 40U, 80U, 150U}))};
          background_run killed{{"fetch", storage->config_path}};
          wait_ms(delay);
          killed.send(SIGKILL);
          const auto result{killed.wait()};
          pbt::note(tc, "fetch, kill -9 after " + std::to_string(delay) + " ms: " +
                            result.describe() +
                            (storage->options.s3 ? std::string{}
                                                 : "; storage: " + joined(vault_objects(*storage))));
        }
        pbt::note(tc, "fetch (opens and repairs the storage)");
        fetch(tc, *storage);
        require_storage_matches_server(tc, server.sql, server.info, *storage);
        require_no_leftovers(tc, *storage);
      },
      {.test_cases = 40U, .slow = true});
}

// An object the storage does not index (file backend): one of the
// README's garbage objects (for the next binlog: only while it holds no
// events, see below) is removed and fetch continues; any other object
// makes fetch fail and nothing is removed; without it, fetch works again.
// 'list' (read-only) works either way.
BOOST_AUTO_TEST_CASE(UnindexedObjectsFollowTheRulesMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        if (options.gtid_mode) {
          options.rewrite_file_size = "1K";  // a stored binlog per 5000-byte row
        }
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        apply_multi_binlog_workload(tc, server);
        fetch(tc, *storage);
        if (tc.draw("purge_first", gs::booleans())) {
          // the first binlog then has a predecessor that an interrupted
          // purge could leave behind
          const auto stored{listed_names(tc, *storage)};
          pbt::note(tc, "purge_binlogs " + stored.front());
          const auto purged{run({"purge_binlogs", storage->config_path, stored.front()})};
          pbt::require(!purged.signaled && purged.exit_code == 0,
                       "purge_binlogs failed (" + purged.describe() + "): " + purged.output);
        }
        const auto names{listed_names(tc, *storage)};
        const auto first{sequence_of(names.front())};
        const auto last{sequence_of(names.back())};
        std::vector<std::string> kinds{"next_binlog", "next_binlog_with_metadata",
                                       "gap_binlog", "next_metadata_only",
                                       "foreign_file", "other_base_name",
                                       "binlog_bak"};
        if (first > 1U) {
          // the interrupted-purge garbage: as likely as the rest together
          kinds.insert(kinds.end(), kinds.size(), "older_binlog");
        }
        // the storage's own base name (rw in rewrite mode, GTID mode)
        const auto base{names.back().substr(0U, names.back().rfind('.'))};
        const auto stored_name{[&base](std::uint64_t sequence) {
          return base + binlog_name(sequence).substr(std::string_view{"binlog"}.size());
        }};
        const auto kind{tc.draw("unindexed", gs::sampled_from(kinds))};
        std::vector<std::string> objects;
        if (kind == "next_binlog" || kind == "next_binlog_with_metadata") {
          objects.push_back(stored_name(last + 1U));
          if (kind == "next_binlog_with_metadata") {
            objects.push_back(stored_name(last + 1U) + ".json");
          }
        } else if (kind == "older_binlog") {
          objects.push_back(stored_name(first - 1U));
          objects.push_back(stored_name(first - 1U) + ".json");
        } else if (kind == "gap_binlog") {
          objects.push_back(stored_name(last + 2U));
        } else if (kind == "next_metadata_only") {
          objects.push_back(stored_name(last + 1U) + ".json");
        } else if (kind == "foreign_file") {
          objects.emplace_back("notes.txt");
        } else if (kind == "other_base_name") {
          objects.emplace_back("other.000001");
        } else {
          objects.push_back(names.back() + ".bak");
        }
        const auto content{tc.draw("content", gs::sampled_from<std::string>(
                                                  {"", std::string{"\xFE" "bin"}, "garbage"}))};
        // a metadata file of the next binlog: junk, or a valid one (the
        // newest binlog's, as written by PBS) recording the 4-byte magic
        // only (what an interrupted rotation leaves) or its real size
        const auto metadata{tc.draw("metadata", gs::sampled_from<std::string>(
                                                    {"junk", "empty binlog", "with events"}))};
        const auto metadata_text{[&]() -> std::string {
          if (metadata == "junk") {
            return content;
          }
          auto object{json::parse(read_file(storage->vault() / (names.back() + ".json")))
                          .as_object()};
          if (metadata == "empty binlog") {
            object["size"] = 4;
          } else if (object.at("size").to_number<std::uint64_t>() <= 4U) {
            // the newest binlog itself can be stored as its magic only
            // (PBT-020, an empty binlog at the end, Jenkins #44): a metadata
            // file "with events" must record more than the magic
            object["size"] = 1004;
          }
          return json::serialize(object);
        }};
        // README "Storage consistency checks"; since upstream PBS-109 /
        // PBS-110 (e2fdd50) the objects of an interrupted creation of the next
        // binlog are garbage only while they hold no events: a data file of
        // at most the 4-byte magic and a valid metadata file recording 4
        // bytes (a binlog index that lost its last entry is not repaired by
        // deleting a binlog with events). Older binlogs left by an
        // interrupted purge are garbage whatever they hold.
        const bool next_data_empty{content.size() <= 4U};
        const bool next_metadata_empty{metadata == "empty binlog"};
        const bool garbage{kind == "older_binlog" ||
                           (kind == "next_binlog" && next_data_empty) ||
                           (kind == "next_binlog_with_metadata" && next_data_empty &&
                            next_metadata_empty) ||
                           (kind == "next_metadata_only" && next_metadata_empty)};
        for (const auto &object : objects) {
          const bool is_metadata{object.ends_with(".json")};
          std::ofstream{storage->vault() / object, std::ios::binary}
              << (is_metadata && kind != "older_binlog" ? metadata_text() : content);
        }
        pbt::note(tc, "unindexed object(s) (" + kind + "): " + joined(objects) +
                          "data " + std::to_string(content.size()) + " byte(s), metadata " +
                          metadata + (garbage ? " - garbage" : " - not garbage"));
        const auto before{vault_objects(*storage)};
        const auto listed{run({"list", storage->config_path})};
        pbt::require(!listed.signaled && listed.exit_code == 0,
                     "list (read-only) failed with an unindexed object (" +
                         listed.describe() + ")");
        pbt::note(tc, "more workload:");
        apply_all(tc, server.sql, draw_workload(tc, server.info, 3U));
        const auto result{run({"fetch", storage->config_path})};
        pbt::note(tc, "fetch: " + result.describe());
        pbt::require(!result.signaled, "fetch crashed (" + result.describe() + ")");
        if (garbage) {
          if (result.exit_code != 0) {
            pbt::note(tc, "binlog_server log:" + log_tail(*storage));
          }
          pbt::require(result.exit_code == 0,
                       "fetch did not remove a garbage object (README) and continue");
          require_storage_matches_server(tc, server.sql, server.info, *storage,
                                       {.storage_purged = true});
          require_no_leftovers(tc, *storage);
          return;
        }
        pbt::require(result.exit_code != 0,
                     "fetch accepted a storage with an unindexed object that is "
                     "not garbage (README: inconsistent)");
        pbt::require_equal(joined(vault_objects(*storage)), joined(before),
                           "nothing removed from an inconsistent storage");
        for (const auto &object : objects) {
          fs::remove(storage->vault() / object);
        }
        pbt::note(tc, "without the object: fetch");
        fetch(tc, *storage);
        require_storage_matches_server(tc, server.sql, server.info, *storage,
                                       {.storage_purged = true});
        require_no_leftovers(tc, *storage);
      },
      {.test_cases = 40U, .slow = true});
}

// A position-mode storage cannot follow a failover: the stored binlog name
// and position are a place in the old source's files. Pointed at the new
// primary, fetch must refuse and leave the storage as it was.
BOOST_AUTO_TEST_CASE(FailoverPositionModeIsRefusedMySQL) {
  pbt::check([](hegel::TestCase &tc) {
               failover(tc, false, failover_kind::up_to_date, true);
             },
             {.test_cases = 30U, .slow = true});
}

// ===========================================================================
// D21: live clients of the replication source listener
// ===========================================================================
//
// Downstream clients follow 'pull' while it collects: blocking binlog dumps
// (libmysqlclient MYSQL_RPL, COM_BINLOG_DUMP without the non-blocking flag,
// like a replica's I/O thread) and optionally a real MySQL replica, each
// through its own TCP proxy in the test. During the workload clients join
// at random points (an empty binlog name = the first binlog, the first
// binlog, any stored event, the end of the newest binlog), their
// connections are cut (closed, or cut after a few bytes: inside an event),
// 'pull' is stopped or killed and restarted, and the stream idles for
// longer than a client's read timeout (the listener sends no heartbeats).
// A client reconnects after every error from the end of the last complete
// event it received, as a replica does.
//
// Properties: every client keeps up with the storage while pull runs (it
// reaches the end of what the storage held once pull caught up); pull stops
// within 20 s on SIGTERM with clients connected; the storage matches the
// server; at the end, the events each client received, across all its
// sessions, are exactly the stored events from its start point on, in
// order, without gaps or duplicates, byte for byte; a real replica reaches
// the source's gtid_executed and table checksums.

namespace {

constexpr std::uint16_t artificial_event_flag{0x20U};

struct received_event {
  std::string file;
  std::uint64_t offset{};
  std::string bytes;
};

class live_dump_client {
public:
  live_dump_client(std::string name, std::string file, std::uint64_t position)
      : name_{std::move(name)}, proxy_{listener_port()}, start_file_{file},
        start_position_{position}, resume_file_{std::move(file)},
        resume_position_{position} {
    thread_ = std::thread{[this]() { run(); }};
  }
  live_dump_client(const live_dump_client &) = delete;
  live_dump_client &operator=(const live_dump_client &) = delete;
  live_dump_client(live_dump_client &&) = delete;
  live_dump_client &operator=(live_dump_client &&) = delete;
  ~live_dump_client() { stop(); }

  void stop() {
    stop_ = true;
    proxy_.drop_connections();
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  [[nodiscard]] const std::string &name() const { return name_; }
  [[nodiscard]] tcp_proxy &proxy() { return proxy_; }
  [[nodiscard]] const std::string &start_file() const { return start_file_; }
  [[nodiscard]] std::uint64_t start_position() const { return start_position_; }

  [[nodiscard]] std::vector<received_event> events() const {
    const std::scoped_lock lock{mutex_};
    return events_;
  }
  // where the next session starts: the end of the last complete event
  [[nodiscard]] std::pair<std::string, std::uint64_t> resume_point() const {
    const std::scoped_lock lock{mutex_};
    return {resume_file_, resume_position_};
  }
  [[nodiscard]] std::string state() const {
    const std::scoped_lock lock{mutex_};
    std::string text{name_ + ": " + std::to_string(sessions_) + " session(s), " +
                     std::to_string(events_.size()) + " event(s), at " +
                     (resume_file_.empty() ? std::string{"(no binlog yet)"}
                                           : resume_file_) +
                     ":" + std::to_string(resume_position_)};
    if (!protocol_error_.empty()) {
      text += "; protocol error: " + protocol_error_;
    }
    if (!last_error_.empty()) {
      text += "; last session ended with: " + last_error_;
    }
    return text;
  }
  [[nodiscard]] std::string protocol_error() const {
    const std::scoped_lock lock{mutex_};
    return protocol_error_;
  }

private:
  void run() {
    ::mysql_thread_init();
    while (!stop_) {
      session();
      for (int i{0}; i < 10 && !stop_; ++i) {
        wait_ms(10U);
      }
    }
    ::mysql_thread_end();
  }

  void session() {
    MYSQL *handle{::mysql_init(nullptr)};
    if (handle == nullptr) {
      return;
    }
    // the read timeout ends a session that receives nothing for 3 s (no
    // heartbeats): the client reconnects, like a replica after
    // replica_net_timeout
    const unsigned connect_timeout{3U};
    const unsigned read_timeout{3U};
    ::mysql_options(handle, MYSQL_OPT_CONNECT_TIMEOUT, &connect_timeout);
    ::mysql_options(handle, MYSQL_OPT_READ_TIMEOUT, &read_timeout);
    const bool get_public_key{true};
    ::mysql_options(handle, MYSQL_OPT_GET_SERVER_PUBLIC_KEY, &get_public_key);
    ::mysql_options(handle, MYSQL_DEFAULT_AUTH, "caching_sha2_password");
    const auto end_session{[&](const std::string &what) {
      const std::scoped_lock lock{mutex_};
      last_error_ = what + ": " + ::mysql_error(handle);
    }};
    if (::mysql_real_connect(handle, "127.0.0.1", "replica", "replica-password",
                             nullptr, proxy_.port(), nullptr, 0) == nullptr) {
      end_session("connect");
      ::mysql_close(handle);
      return;
    }
    const std::string statement{
        "SET @source_binlog_checksum = 'CRC32', @master_binlog_checksum = 'CRC32'"};
    if (::mysql_real_query(handle, statement.data(), statement.size()) != 0) {
      end_session("SET @source_binlog_checksum");
      ::mysql_close(handle);
      return;
    }
    std::string file;
    std::uint64_t position{};
    {
      const std::scoped_lock lock{mutex_};
      file = resume_file_;
      position = resume_position_;
      ++sessions_;
    }
    MYSQL_RPL rpl{.file_name_length = file.size(),
                  .file_name = file.c_str(),
                  .start_position = position,
                  .server_id = 6262U,
                  .flags = MYSQL_RPL_SKIP_HEARTBEAT,
                  .gtid_set_encoded_size = 0U,
                  .fix_gtid_set = nullptr,
                  .gtid_set_arg = nullptr,
                  .size = 0U,
                  .buffer = nullptr};
    if (::mysql_binlog_open(handle, &rpl) != 0) {
      end_session("mysql_binlog_open");
      ::mysql_close(handle);
      return;
    }
    // the binlog the events belong to: named by the ROTATE at the start
    std::string current;
    while (!stop_) {
      if (::mysql_binlog_fetch(handle, &rpl) != 0) {
        end_session("mysql_binlog_fetch");
        break;
      }
      if (rpl.size == 0U) {
        end_session("end of a blocking dump");
        break;
      }
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
      const auto *bytes{reinterpret_cast<const char *>(rpl.buffer)};
      if (!record(current, std::string{bytes, rpl.size})) {
        break;
      }
    }
    ::mysql_binlog_close(handle, &rpl);
    ::mysql_close(handle);
  }

  // false: a protocol error (the session ends; kept for the oracle)
  bool record(std::string &current, const std::string &packet) {
    const std::scoped_lock lock{mutex_};
    const auto fail{[this](const std::string &what) {
      if (protocol_error_.empty()) {
        protocol_error_ = what;
      }
      return false;
    }};
    constexpr std::size_t header_size{19U};
    if (packet.empty() || packet[0] != 0) {
      return fail("event packet without the 0x00 prefix");
    }
    const auto event{packet.substr(1U)};
    if (event.size() < header_size || le32(event, 9U) != event.size()) {
      return fail("event size field " +
                  (event.size() < header_size ? std::string{"missing"}
                                              : std::to_string(le32(event, 9U))) +
                  " for a " + std::to_string(event.size()) + " byte event");
    }
    const auto type{static_cast<std::uint8_t>(event[4])};
    const auto log_pos{le32(event, 13U)};
    const auto flags{static_cast<std::uint16_t>(
        static_cast<unsigned>(static_cast<unsigned char>(event[17])) |
        (static_cast<unsigned>(static_cast<unsigned char>(event[18])) << 8U))};
    const bool artificial{log_pos == 0U || (flags & artificial_event_flag) != 0U};
    std::string rotate_to;
    std::uint64_t rotate_position{};
    if (type == rotate_event) {
      // post header: position (8); body: the name; CRC32 footer (the
      // session asked for CRC32)
      if (event.size() < header_size + 8U + 4U + 1U) {
        return fail("ROTATE event of " + std::to_string(event.size()) + " bytes");
      }
      for (std::size_t i{0U}; i < 8U; ++i) {
        rotate_position |= static_cast<std::uint64_t>(
                               static_cast<unsigned char>(event[header_size + i]))
                           << (8U * i);
      }
      rotate_to = event.substr(header_size + 8U, event.size() - header_size - 8U - 4U);
    }
    if (artificial) {
      if (type == rotate_event) {
        current = rotate_to;
        resume_file_ = rotate_to;
        resume_position_ = rotate_position;
      }
      return true;  // the artificial FORMAT_DESCRIPTION after it: nothing to keep
    }
    if (current.empty()) {
      return fail("an event (" + describe_event(event) +
                  ") before the artificial ROTATE that names the binlog");
    }
    if (log_pos < event.size()) {
      return fail("log_pos " + std::to_string(log_pos) + " before the end of a " +
                  std::to_string(event.size()) + " byte event");
    }
    events_.push_back({current, log_pos - event.size(), event});
    resume_file_ = current;
    resume_position_ = log_pos;
    if (type == rotate_event) {
      // the next binlog follows (the listener starts it with an artificial
      // ROTATE)
      resume_file_ = rotate_to;
      resume_position_ = rotate_position;
    }
    return true;
  }

  std::string name_;
  tcp_proxy proxy_;
  std::string start_file_;
  std::uint64_t start_position_;
  std::atomic<bool> stop_{false};
  mutable std::mutex mutex_;
  std::string resume_file_;
  std::uint64_t resume_position_;
  std::size_t sessions_{0U};
  std::vector<received_event> events_;
  std::string protocol_error_;
  std::string last_error_;
  std::thread thread_;
};

// list while pull writes: retried, 'list' can fail when it reads a binlog's
// metadata while pull renames it (PBT-042)
std::vector<std::pair<std::string, std::uint64_t>>
listed_binlogs(hegel::TestCase &tc, const pbs_storage &storage) {
  for (int attempt{0};; ++attempt) {
    const auto result{run({"list", storage.config_path})};
    try {
      const auto parsed{json::parse(result.output).as_object()};
      if (!result.signaled && result.exit_code == 0 &&
          parsed.at("status").as_string() == "success") {
        std::vector<std::pair<std::string, std::uint64_t>> binlogs;
        for (const auto &item : parsed.at("result").as_array()) {
          binlogs.emplace_back(std::string{item.at("name").as_string()},
                               item.at("size").to_number<std::uint64_t>());
        }
        return binlogs;
      }
    } catch (const std::exception &) {
    }
    pbt::require(attempt < 5, "list failed 6 times in a row while pull ran: " +
                                  result.output);
    pbt::note(tc, "(list failed while pull ran, retried: PBT-042)");
    wait_ms(50U);
  }
}

// (binlog, position) order: binlog names share the base name and have
// 6-digit sequence numbers
bool at_or_after(const std::pair<std::string, std::uint64_t> &point,
                 const std::pair<std::string, std::uint64_t> &target) {
  return point.first != target.first ? point.first > target.first
                                     : point.second >= target.second;
}

// waits until every client's resume point is at the end of 'binlogs' (the
// newest one's size); false on timeout
bool wait_for_clients(std::vector<std::unique_ptr<live_dump_client>> &clients,
                      const std::vector<std::pair<std::string, std::uint64_t>> &binlogs,
                      std::chrono::seconds timeout, pull_process &pull) {
  if (binlogs.empty()) {
    return true;
  }
  const auto deadline{std::chrono::steady_clock::now() + timeout};
  for (;;) {
    pull.require_running();
    if (std::ranges::all_of(clients, [&binlogs](const auto &client) {
          return !client->resume_point().first.empty() &&
                 at_or_after(client->resume_point(), binlogs.back());
        })) {
      return true;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    wait_ms(100U);
  }
}

std::string table_checksums(sql_connection &sql) {
  std::string result;
  for (const auto &table : sql.query("SELECT table_name FROM information_schema.tables "
                                     "WHERE table_schema = 'pbt' ORDER BY table_name")) {
    const auto name{table.at(0).value_or("")};
    result += name + "=" +
              sql.query("CHECKSUM TABLE pbt." + name).at(0).at(1).value_or("NULL") + " ";
  }
  return result;
}

void live_clients_follow_pull(hegel::TestCase &tc, bool s3) {
  server_session server;
  start_case(tc, server);
  auto options{draw_options(tc)};
  options.s3 = s3;
  // GTID mode is rewrite mode (upstream 4717df9): clients and the oracle
  // use the stored binlogs' names and events
  pbt::note(tc, "binlog_server: " + describe(options));
  const auto storage{make_storage(options)};

  // a real replica needs a GTID-mode storage (the listener reports the
  // storage's GTID_MODE; the replica runs with gtid_mode = ON)
  std::unique_ptr<replica_session> replica;
  std::unique_ptr<tcp_proxy> replica_proxy;
  if (options.gtid_mode && tc.draw("replica", gs::booleans())) {
    replica = std::make_unique<replica_session>();
    replica_proxy = std::make_unique<tcp_proxy>(listener_port());
  }

  pull_process pull{tc, *storage};
  pull.wait_until_listening();
  std::vector<std::unique_ptr<live_dump_client>> clients;

  const auto add_client{[&]() {
    const auto start{tc.draw("client_start",
                             gs::sampled_from<std::string>(
                                 {"empty name", "first binlog", "stored event",
                                  "end of the newest binlog"}))};
    // the binlog and event are drawn as fractions: what the storage holds
    // at this point depends on timing, the choices must not
    const auto binlog_pick{tc.draw("client_binlog", gs::integers<std::size_t>(
                                                        {.max_value = 999U}))};
    const auto event_pick{tc.draw("client_event", gs::integers<std::size_t>(
                                                      {.max_value = 999U}))};
    std::string file;
    std::uint64_t position{4U};
    const auto binlogs{start == "empty name"
                           ? std::vector<std::pair<std::string, std::uint64_t>>{}
                           : listed_binlogs(tc, *storage)};
    if (start == "first binlog" && !binlogs.empty()) {
      file = binlogs.front().first;
    } else if (start == "end of the newest binlog" && !binlogs.empty()) {
      std::tie(file, position) = binlogs.back();
      position = std::max<std::uint64_t>(position, 4U);
    } else if (start == "stored event" && !binlogs.empty()) {
      const auto &[name, size]{binlogs[binlog_pick * binlogs.size() / 1000U]};
      file = name;
      if (size > 4U) {
        const auto walked{walk(storage->plaintext(name).substr(0U, size),
                               "stored " + name)};
        position = walked.offsets[event_pick * walked.offsets.size() / 1000U];
      }
    }
    const auto client_name{"client " + std::to_string(clients.size() + 1U)};
    pbt::note(tc, client_name + " joins at " +
                      (file.empty() ? std::string{"''"} : file) + ":" +
                      std::to_string(position) + " (" + start + ")");
    clients.push_back(std::make_unique<live_dump_client>(client_name, file, position));
  }};
  add_client();

  if (replica) {
    const bool empty_name{tc.draw("replica_empty_name", gs::booleans())};
    const auto net_timeout{tc.draw("replica_net_timeout",
                                   gs::sampled_from<int>({60, 2}))};
    pbt::note(tc, std::string{"MySQL replica joins at "} +
                      (empty_name ? "'' (empty name)" : "the server's first binlog") +
                      ", replica_net_timeout " + std::to_string(net_timeout));
    replica->sql().exec("SET GLOBAL replica_net_timeout = " + std::to_string(net_timeout));
    std::string source{"CHANGE REPLICATION SOURCE TO SOURCE_HOST = '127.0.0.1', "
                       "SOURCE_PORT = " + std::to_string(replica_proxy->port()) +
                       ", SOURCE_USER = 'replica', SOURCE_PASSWORD = "
                       "'replica-password', GET_SOURCE_PUBLIC_KEY = 1, "
                       "SOURCE_CONNECT_RETRY = 1, SOURCE_RETRY_COUNT = 100000"};
    if (net_timeout < 60) {
      source += ", SOURCE_HEARTBEAT_PERIOD = 1";
    }
    if (!empty_name) {
      source += ", SOURCE_LOG_FILE = '" + first_binlog_for_replica(tc, options, server.sql, *storage) +
                "', SOURCE_LOG_POS = 4";
    }
    replica->sql().exec(source);
    replica->sql().exec("START REPLICA");
  }

  const auto steps{tc.draw("steps", gs::integers<std::size_t>({.min_value = 2U,
                                                               .max_value = 9U}))};
  for (std::size_t step{0U}; step < steps; ++step) {
    const auto action{tc.draw(
        "action", gs::sampled_from<std::string>({"workload", "workload", "workload",
                                                 "new client", "cut", "pause",
                                                 "restart pull"}))};
    if (action == "workload") {
      pbt::note(tc, "workload:");
      apply_all(tc, server.sql, draw_workload(tc, server.info, 4U));
    } else if (action == "new client") {
      if (clients.size() < 4U) {
        add_client();
      }
    } else if (action == "cut") {
      const auto targets{clients.size() + (replica ? 1U : 0U)};
      const auto target{tc.draw(
          "cut_target", gs::integers<std::size_t>({.max_value = targets - 1U}))};
      auto &proxy{target < clients.size() ? clients[target]->proxy() : *replica_proxy};
      const auto who{target < clients.size() ? clients[target]->name()
                                             : std::string{"the replica"}};
      const auto after{tc.draw("cut_after", gs::sampled_from<std::int64_t>(
                                                {-1, 0, 1, 7, 19, 100, 5000}))};
      if (after < 0) {
        pbt::note(tc, "close the connection of " + who);
        proxy.drop_connections();
      } else {
        pbt::note(tc, "cut the connection of " + who + " after its next " +
                          std::to_string(after) + " byte(s)");
        proxy.cut_after(after);
      }
    } else if (action == "pause") {
      const auto delay{tc.draw("pause_ms", gs::sampled_from<std::uint64_t>(
                                               {200U, 1000U, 3500U}))};
      pbt::note(tc, "no workload for " + std::to_string(delay) + " ms");
      wait_ms(delay);
    } else {
      const bool kill{tc.draw("kill", gs::booleans())};
      pbt::note(tc, kill ? "kill -9 pull and restart it"
                         : "SIGTERM pull (clients connected) and restart it");
      if (kill) {
        pull.kill();
      } else {
        pull.stop();
      }
      pull.launch();
      pull.wait_until_listening();
    }
  }

  // the newest binlog ends with a transaction (PBT-020: a binlog without
  // one may be stored as the magic only)
  apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
  for (int attempt{0}; attempt < 3; ++attempt) {
    const auto newest{server_binlogs(server.sql).back().name};
    if (walk(server_file(server.info, newest), "server " + newest).transactions != 0U) {
      break;
    }
    apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
  }

  const auto report_clients{[&]() {
    for (const auto &client : clients) {
      pbt::note(tc, client->state());
    }
  }};
  const auto note_if_stuck_on_magic_only{
      [&](const std::vector<std::pair<std::string, std::uint64_t>> &binlogs) {
        for (const auto &client : clients) {
          const auto [file, position]{client->resume_point()};
          const auto it{std::ranges::find(
              binlogs, file, [](const auto &binlog) { return binlog.first; })};
          if (it != binlogs.end() && it->second == 4U && std::next(it) != binlogs.end()) {
            pbt::note(tc, "(" + client->name() + " is at " + file +
                              ", stored as the 4-byte magic only (PBT-020) "
                              "with newer binlogs after it)");
          }
        }
      }};

  // live: every client reaches the end of what the storage holds once pull
  // has caught up, while pull runs
  wait_until_pull_caught_up(tc, server.sql, pull);
  {
    const auto binlogs{listed_binlogs(tc, *storage)};
    if (!wait_for_clients(clients, binlogs, std::chrono::seconds{20}, pull)) {
      report_clients();
      note_if_stuck_on_magic_only(binlogs);
      pbt::note(tc, "binlog_server log:" + log_tail(*storage));
      pbt::fail("a client of the listener did not reach the end of the storage "
                "(" + binlogs.back().first + ":" +
                std::to_string(binlogs.back().second) + ") in 20 s while pull ran");
    }
  }
  pbt::note(tc, "SIGTERM pull (clients connected), compare the storage");
  pull.stop();
  require_storage_matches_server(tc, server.sql, server.info, *storage);

  // pull again (nothing new to collect): the clients reach the end of the
  // final storage
  pull.launch();
  pull.wait_until_listening();
  const auto final_binlogs{listed_binlogs(tc, *storage)};
  if (!wait_for_clients(clients, final_binlogs, std::chrono::seconds{30}, pull)) {
    report_clients();
    note_if_stuck_on_magic_only(final_binlogs);
    pbt::note(tc, "binlog_server log:" + log_tail(*storage));
    pbt::fail("a client of the listener did not reach the end of the final "
              "storage in 30 s");
  }
  if (replica) {
    const auto expected{server_executed(server.sql)};
    const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{60}};
    while (server_executed(replica->sql()) != expected) {
      if (std::chrono::steady_clock::now() >= deadline) {
        const auto status{replica->sql().first_row_named("SHOW REPLICA STATUS")};
        for (const auto *column : {"Replica_IO_Running", "Replica_SQL_Running",
                                   "Last_IO_Error", "Last_SQL_Error",
                                   "Source_Log_File", "Read_Source_Log_Pos"}) {
          pbt::note(tc, std::string{column} + ": " + field(status, column));
        }
        pbt::note(tc, "binlog_server log:" + log_tail(*storage));
        pbt::fail("the replica did not reach the source's gtid_executed in 60 s");
      }
      pull.require_running();
      wait_ms(200U);
    }
    pbt::require_equal(table_checksums(replica->sql()), table_checksums(server.sql),
                       "CHECKSUM TABLE of the pbt tables on the replica and the source");
  }
  for (auto &client : clients) {
    client->stop();
  }
  pull.stop();

  // the events of every client: the stored events from its start point on
  struct stored_event {
    std::string file;
    std::uint64_t offset;
    std::uint64_t size;
  };
  std::vector<stored_event> stored_events;
  std::vector<std::pair<std::string, std::string>> contents;
  for (const auto &[name, size] : final_binlogs) {
    contents.emplace_back(name, storage->plaintext(name));
    if (size <= 4U) {
      continue;
    }
    const auto walked{walk(contents.back().second, "stored " + name)};
    for (std::size_t i{0U}; i < walked.offsets.size(); ++i) {
      const auto end{i + 1U < walked.offsets.size() ? walked.offsets[i + 1U]
                                                    : contents.back().second.size()};
      stored_events.push_back({name, walked.offsets[i], end - walked.offsets[i]});
    }
  }
  const auto content_of{[&contents](const std::string &name) -> const std::string & {
    return std::ranges::find(contents, name, [](const auto &item) { return item.first; })
        ->second;
  }};
  for (const auto &client : clients) {
    pbt::require(client->protocol_error().empty(),
                 client->name() + " received an invalid event packet: " +
                     client->protocol_error());
    // its start point: the first stored event at or after it
    std::size_t first{0U};
    if (!client->start_file().empty()) {
      const std::pair<std::string, std::uint64_t> start{client->start_file(),
                                                        client->start_position()};
      while (first < stored_events.size() &&
             !at_or_after({stored_events[first].file, stored_events[first].offset},
                          start)) {
        ++first;
      }
    }
    const auto received{client->events()};
    const auto expected_count{stored_events.size() - first};
    const auto common{std::min(received.size(), expected_count)};
    for (std::size_t i{0U}; i < common; ++i) {
      const auto &want{stored_events[first + i]};
      const auto &got{received[i]};
      if (got.file != want.file || got.offset != want.offset) {
        pbt::note(tc, client->state());
        pbt::fail(client->name() + ": event " + std::to_string(i) + " received at " +
                  got.file + ":" + std::to_string(got.offset) + " (" +
                  describe_event(got.bytes) + "), expected the stored event at " +
                  want.file + ":" + std::to_string(want.offset) +
                  (got.file == want.file && got.offset > want.offset
                       ? " (events skipped)"
                       : got.file == want.file ? " (an event received twice)" : ""));
      }
      const auto stored{content_of(want.file).substr(want.offset, want.size)};
      if (!same_event(stored, got.bytes)) {
        pbt::note(tc, "stored " + describe_event(stored) + "; received " +
                          describe_event(got.bytes) + "; " +
                          first_difference(stored, got.bytes));
        pbt::fail(client->name() + ": the event at " + want.file + ":" +
                  std::to_string(want.offset) + " differs from the stored one");
      }
    }
    if (received.size() != expected_count) {
      pbt::note(tc, client->state());
    }
    pbt::require_equal(received.size(), expected_count,
                       client->name() + ": number of events received (all "
                                        "sessions) vs stored from its start point");
  }
}

} // namespace

BOOST_AUTO_TEST_CASE(LiveClientsFollowPullMySQL) {
  pbt::check([](hegel::TestCase &tc) { live_clients_follow_pull(tc, false); },
             {.test_cases = 20U, .slow = true});
}

// The same with the S3 storage backend (SeaweedFS).
BOOST_AUTO_TEST_CASE(LiveClientsFollowPullOnS3MySQL) {
  pbt::check([](hegel::TestCase &tc) { live_clients_follow_pull(tc, true); },
             {.test_cases = 10U, .slow = true});
}

// ===========================================================================
// D22: TLS connections to MySQL (connection.ssl / connection.tls)
// ===========================================================================
//
// The server uses the test PKI of extra/qa/mysqld.sh (PBT_MYSQL_TLS_DIR).
// Per case the server's TLS setup is switched at runtime (ALTER INSTANCE
// RELOAD TLS): the normal certificate (subjectAltName IP:127.0.0.1), a
// certificate for another name signed by the same CA, or no TLS at all;
// and its tls_version. A fresh account 'pbt_tls' has REQUIRE NONE / SSL /
// X509. PBS gets a drawn 'ssl' section (mode, the right / an unrelated / no
// CA, a client certificate or not, TLS 1.2 ciphers) and 'tls' section
// (versions, TLS 1.3 cipher suites), or none.
//
// The expected outcome follows the MySQL client library (--ssl-mode etc.,
// which the README links): disabled never encrypts; preferred encrypts when
// the server has TLS; required / verify_ca / verify_identity fail without
// TLS; verify_ca / verify_identity need the server's CA, and a configured CA
// is checked in every mode (libmysqlclient); verify_identity
// also needs the server's certificate to name the host (127.0.0.1); the
// negotiated version is the highest one both sides allow (none: failure);
// an account with REQUIRE SSL / X509 needs TLS / a client certificate.
//
// Properties: fetch succeeds exactly when expected, and the storage then
// matches the server; a failing fetch exits with a failure code within
// 60 s, without a crash, and stores nothing; the session PBS opens on the
// server (performance_schema.status_by_thread of the account's thread,
// while 'pull' runs) is encrypted exactly when expected, with the expected
// TLS version and a cipher from the configured list.

namespace {

fs::path tls_dir() {
  const auto dir{pbt::detail::env("PBT_MYSQL_TLS_DIR")};
  if (!dir) {
    pbt::infrastructure_error(
        "no test certificates: PBT_MYSQL_TLS_DIR (extra/qa/mysqld.sh start "
        "generates them; eval \"$(extra/qa/mysqld.sh env)\")");
  }
  return fs::path{*dir};
}

enum class server_tls_kind : std::uint8_t { normal, wrong_name, off };

std::string describe(server_tls_kind kind) {
  switch (kind) {
  case server_tls_kind::normal:
    return "TLS with a certificate for 127.0.0.1";
  case server_tls_kind::wrong_name:
    return "TLS with a certificate for wrong.invalid (same CA)";
  case server_tls_kind::off:
    return "no TLS";
  }
  return "?";
}

// the server's TLS setup, switched at runtime; restored to the start
// configuration (extra/qa/mysqld.sh) when the case ends
class server_tls_setup {
public:
  server_tls_setup(sql_connection &sql, server_tls_kind kind,
                   const std::string &versions)
      : sql_{sql} {
    apply(kind, versions);
  }
  server_tls_setup(const server_tls_setup &) = delete;
  server_tls_setup &operator=(const server_tls_setup &) = delete;
  server_tls_setup(server_tls_setup &&) = delete;
  server_tls_setup &operator=(server_tls_setup &&) = delete;
  ~server_tls_setup() {
    try {
      apply(server_tls_kind::normal, "TLSv1.2,TLSv1.3");
    } catch (const std::exception &) {
    }
  }

private:
  void apply(server_tls_kind kind, const std::string &versions) {
    const auto dir{tls_dir()};
    if (sql_.scalar("SELECT @@GLOBAL.performance_schema") != "1") {
      pbt::infrastructure_error("the TLS properties need performance_schema "
                                "(a server started by extra/qa/mysqld.sh "
                                "before it enabled it: mysqld.sh restart)");
    }
    const std::string name{kind == server_tls_kind::normal       ? "server"
                           : kind == server_tls_kind::wrong_name ? "wrong-name"
                                                                 : "missing"};
    sql_.exec("SET GLOBAL ssl_ca = '" + (dir / "ca.pem").string() +
              "', ssl_cert = '" + (dir / (name + "-cert.pem")).string() +
              "', ssl_key = '" + (dir / (name + "-key.pem")).string() +
              "', tls_version = '" + versions + "'");
    // a certificate that cannot be loaded and NO ROLLBACK ON ERROR: TLS
    // is disabled for new connections
    sql_.exec(kind == server_tls_kind::off
                  ? "ALTER INSTANCE RELOAD TLS NO ROLLBACK ON ERROR"
                  : "ALTER INSTANCE RELOAD TLS");
    const auto enabled{sql_.scalar(
        "SELECT VALUE FROM performance_schema.tls_channel_status WHERE "
        "CHANNEL = 'mysql_main' AND PROPERTY = 'Enabled'")};
    if (enabled != (kind == server_tls_kind::off ? "No" : "Yes")) {
      pbt::infrastructure_error("switching the server's TLS setup to '" +
                                describe(kind) + "' failed (Enabled = '" +
                                enabled + "')");
    }
  }

  sql_connection &sql_;
};

constexpr std::string_view tls_account{"pbt_tls"};
constexpr std::string_view tls_password{"pbt-tls-password"};

// a fresh account (DROP USER also removes it from the caching_sha2_password
// cache)
void create_tls_account(sql_connection &sql, const std::string &require) {
  const std::string account{"'" + std::string{tls_account} + "'@'127.0.0.1'"};
  sql.exec("DROP USER IF EXISTS " + account);
  sql.exec("CREATE USER " + account + " IDENTIFIED BY '" +
           std::string{tls_password} + "' REQUIRE " + require);
  sql.exec("GRANT ALL PRIVILEGES ON *.* TO " + account);
}

// one login with the server's RSA public key (or over TLS) puts the account
// into the server's caching_sha2_password cache; later logins without TLS
// then use the fast path. The first login without TLS needs the RSA key,
// which PBS does not ask for: UnencryptedFirstLoginWorksMySQL
void prime_auth_cache(bool client_certificate) {
  MYSQL *handle{::mysql_init(nullptr)};
  if (handle == nullptr) {
    return;
  }
  const unsigned timeout{10U};
  ::mysql_options(handle, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
  const bool get_public_key{true};
  ::mysql_options(handle, MYSQL_OPT_GET_SERVER_PUBLIC_KEY, &get_public_key);
  const auto dir{tls_dir()};
  const auto cert{(dir / "client-cert.pem").string()};
  const auto key{(dir / "client-key.pem").string()};
  if (client_certificate) {
    ::mysql_options(handle, MYSQL_OPT_SSL_CERT, cert.c_str());
    ::mysql_options(handle, MYSQL_OPT_SSL_KEY, key.c_str());
  }
  const auto server{settings()};
  std::ignore = ::mysql_real_connect(handle, server.host.c_str(),
                                     std::string{tls_account}.c_str(),
                                     std::string{tls_password}.c_str(), nullptr,
                                     server.port, nullptr, 0);
  ::mysql_close(handle);
}

struct tls_client {
  std::optional<std::string> mode;  // no 'ssl' section: the default (preferred)
  std::string ca;                   // "right" / "unrelated" / "none"
  bool client_certificate{};
  std::vector<std::string> ciphers;  // ssl.cipher (TLS 1.2); empty: not set
  std::vector<std::string> versions; // tls.version; empty: not set
  std::vector<std::string> suites;   // tls.ciphersuites (TLS 1.3); empty: not set
};

std::string joined_list(const std::vector<std::string> &items, char separator) {
  std::string result;
  for (const auto &item : items) {
    result += (result.empty() ? "" : std::string{separator}) + item;
  }
  return result;
}

// a non-empty subset of 'candidates', in their order
std::vector<std::string> draw_subset(hegel::TestCase &tc, const std::string &label,
                                     const std::vector<std::string> &candidates) {
  std::vector<std::string> result;
  for (const auto &candidate : candidates) {
    if (tc.draw(label, gs::booleans())) {
      result.push_back(candidate);
    }
  }
  if (result.empty()) {
    result.push_back(candidates[tc.draw(
        label + "_one", gs::integers<std::size_t>({.max_value = candidates.size() - 1U}))]);
  }
  return result;
}

tls_client draw_tls_client(hegel::TestCase &tc) {
  tls_client client;
  if (tc.draw("has_ssl", gs::integers<int>({.min_value = 0, .max_value = 5})) != 0) {
    client.mode = tc.draw("ssl_mode", gs::sampled_from<std::string>(
                                          {"disabled", "preferred", "required",
                                           "verify_ca", "verify_identity"}));
    client.ca = tc.draw("ssl_ca", gs::sampled_from<std::string>(
                                      {"right", "right", "unrelated", "none"}));
    client.client_certificate = tc.draw("ssl_cert", gs::booleans());
    if (tc.draw("has_cipher", gs::booleans())) {
      // TLS 1.2 ciphers both ends accept (MySQL 8.0 / 8.4 defaults)
      client.ciphers = draw_subset(tc, "cipher", {"ECDHE-RSA-AES128-GCM-SHA256",
                                                  "ECDHE-RSA-AES256-GCM-SHA384"});
    }
  } else {
    client.ca = "none";
  }
  if (tc.draw("has_tls", gs::booleans())) {
    if (tc.draw("has_tls_version", gs::booleans())) {
      client.versions = draw_subset(tc, "tls_version", {"TLSv1.2", "TLSv1.3"});
    }
    if (tc.draw("has_ciphersuites", gs::booleans())) {
      client.suites = draw_subset(tc, "ciphersuite",
                                  {"TLS_AES_128_GCM_SHA256", "TLS_AES_256_GCM_SHA384",
                                   "TLS_CHACHA20_POLY1305_SHA256"});
    }
  }
  return client;
}

void apply_tls_client(pbs_options &options, const tls_client &client) {
  options.mysql_user = std::string{tls_account};
  options.mysql_password = std::string{tls_password};
  const auto dir{tls_dir()};
  if (client.mode) {
    json::object ssl{{"mode", *client.mode}};
    if (client.ca != "none") {
      ssl["ca"] = (dir / (client.ca == "right" ? "ca.pem" : "other-ca.pem")).string();
    }
    if (client.client_certificate) {
      ssl["cert"] = (dir / "client-cert.pem").string();
      ssl["key"] = (dir / "client-key.pem").string();
    }
    if (!client.ciphers.empty()) {
      ssl["cipher"] = joined_list(client.ciphers, ':');
    }
    options.ssl = ssl;
  }
  if (!client.versions.empty() || !client.suites.empty()) {
    json::object tls;
    if (!client.versions.empty()) {
      tls["version"] = joined_list(client.versions, ',');
    }
    if (!client.suites.empty()) {
      tls["ciphersuites"] = joined_list(client.suites, ':');
    }
    options.tls = tls;
  }
}

struct tls_expectation {
  bool success{};
  bool encrypted{};
  std::string version;  // when encrypted
  std::string reason;   // why it must fail / how it must connect
};

tls_expectation expected_tls_outcome(server_tls_kind server,
                                     const std::vector<std::string> &server_versions,
                                     const std::string &require,
                                     const tls_client &client) {
  const auto mode{client.mode.value_or("preferred")};
  const bool verifying{mode == "verify_ca" || mode == "verify_identity"};
  const bool server_tls{server != server_tls_kind::off};
  const auto fail{[](std::string reason) {
    return tls_expectation{.success = false, .encrypted = false, .version = {},
                           .reason = std::move(reason)};
  }};
  if (verifying && client.ca == "none") {
    return fail("ssl.mode " + mode + " without ssl.ca");
  }
  if (!server_tls && mode != "disabled" && mode != "preferred") {
    return fail("ssl.mode " + mode + " and a server without TLS");
  }
  const bool encrypted{server_tls && mode != "disabled"};
  std::string version;
  if (encrypted) {
    const auto &allowed{client.versions.empty()
                            ? std::vector<std::string>{"TLSv1.2", "TLSv1.3"}
                            : client.versions};
    for (const auto *candidate : {"TLSv1.3", "TLSv1.2"}) {
      if (std::ranges::find(allowed, candidate) != allowed.end() &&
          std::ranges::find(server_versions, candidate) != server_versions.end()) {
        version = candidate;
        break;
      }
    }
    if (version.empty()) {
      return fail("no TLS version both sides allow");
    }
    // libmysqlclient verifies the certificate chain whenever a CA is set,
    // also in the preferred / required modes (the mysql command line
    // client drops the CA there, with a warning)
    if (client.ca == "unrelated") {
      return fail("ssl.ca is not the CA of the server's certificate");
    }
    if (mode == "verify_identity" && server == server_tls_kind::wrong_name) {
      return fail("the server's certificate does not name 127.0.0.1");
    }
  }
  if (require != "NONE" && !encrypted) {
    return fail("the account requires TLS (REQUIRE " + require + ")");
  }
  if (require == "X509" && !client.client_certificate) {
    return fail("the account requires a client certificate (REQUIRE X509)");
  }
  return {.success = true, .encrypted = encrypted, .version = version,
          .reason = encrypted ? "encrypted, " + version : "not encrypted"};
}

// Ssl_version / Ssl_cipher of the account's session on the server, while
// 'pull' is connected (performance_schema.status_by_thread); nullopt: no
// session within 15 s
std::optional<std::pair<std::string, std::string>>
pbs_session_tls(sql_connection &sql, pull_process &pull) {
  const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{15}};
  while (std::chrono::steady_clock::now() < deadline) {
    pull.require_running();
    const auto rows{sql.query(
        "SELECT s.VARIABLE_NAME, s.VARIABLE_VALUE FROM performance_schema.threads t "
        "JOIN performance_schema.status_by_thread s ON s.THREAD_ID = t.THREAD_ID "
        "WHERE t.PROCESSLIST_USER = '" + std::string{tls_account} +
        "' AND s.VARIABLE_NAME IN ('Ssl_version', 'Ssl_cipher')")};
    if (rows.size() == 2U) {
      std::pair<std::string, std::string> result;
      for (const auto &item : rows) {
        (item.at(0).value_or("") == "Ssl_version" ? result.first : result.second) =
            item.at(1).value_or("");
      }
      return result;
    }
    wait_ms(50U);
  }
  return std::nullopt;
}

// fetch with a time limit: a refused connection must end it
run_result fetch_within(hegel::TestCase &tc, const pbs_storage &storage,
                        std::chrono::seconds limit) {
  background_run process{{"fetch", storage.config_path}};
  const auto [result, in_time]{process.wait_for(limit)};
  if (!in_time) {
    pbt::note(tc, "binlog_server log:" + log_tail(storage));
  }
  pbt::require(in_time, "fetch did not end within " +
                            std::to_string(limit.count()) + " s");
  return result;
}

} // namespace

BOOST_AUTO_TEST_CASE(TlsSettingsAreHonouredMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto kind{tc.draw("server_tls", gs::sampled_from<server_tls_kind>(
                                                  {server_tls_kind::normal,
                                                   server_tls_kind::normal,
                                                   server_tls_kind::wrong_name,
                                                   server_tls_kind::off}))};
        const auto server_versions{draw_subset(tc, "server_tls_version",
                                               {"TLSv1.2", "TLSv1.3"})};
        const auto require{tc.draw("require", gs::sampled_from<std::string>(
                                                  {"NONE", "SSL", "X509"}))};
        pbt::note(tc, "server: " + describe(kind) + ", tls_version " +
                          joined_list(server_versions, ',') +
                          "; account REQUIRE " + require);
        const server_tls_setup setup{server.sql, kind, joined_list(server_versions, ',')};
        create_tls_account(server.sql, require);
        const auto client{draw_tls_client(tc)};
        auto options{draw_options(tc)};
        apply_tls_client(options, client);
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto expected{expected_tls_outcome(kind, server_versions, require, client)};
        pbt::note(tc, std::string{"expected: "} + (expected.success ? "success, " : "failure: ") +
                          expected.reason);
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 2}});
        // logins without TLS take the fast path (see prime_auth_cache)
        prime_auth_cache(client.client_certificate);

        const auto result{fetch_within(tc, *storage, std::chrono::seconds{60})};
        pbt::note(tc, "fetch: " + result.describe());
        pbt::require(!result.signaled, "fetch crashed (" + result.describe() + ")");
        if (!expected.success) {
          if (result.exit_code == 0) {
            pbt::note(tc, "binlog_server log:" + log_tail(*storage));
          }
          pbt::require(result.exit_code != 0,
                       "fetch succeeded although it must fail: " + expected.reason);
          const auto listing{list(tc, *storage)};
          pbt::require(listing.at("result").as_array().empty(),
                       "a refused fetch stored binlogs");
          return;
        }
        if (result.exit_code != 0) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage));
        }
        pbt::require(result.exit_code == 0,
                     "fetch failed although it must connect (" + expected.reason + ")");
        require_storage_matches_server(tc, server.sql, server.info, *storage);

        // the session PBS opens on the server
        pull_process pull{tc, *storage};
        const auto session{pbs_session_tls(server.sql, pull)};
        if (!session) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage));
        }
        pbt::require(session.has_value(),
                     "no server session of the account while pull ran (15 s)");
        pull.stop();
        const auto &[version, cipher]{*session};
        pbt::note(tc, "PBS session: Ssl_version '" + version + "', Ssl_cipher '" +
                          cipher + "'");
        if (!expected.encrypted) {
          pbt::require(version.empty(), "the connection is encrypted (" + version +
                                            ") although it must not be (" +
                                            expected.reason + ")");
          return;
        }
        pbt::require(!version.empty() && !cipher.empty(),
                     "the connection is not encrypted although it must be");
        pbt::require_equal(version, expected.version, "negotiated TLS version");
        const auto &allowed{version == "TLSv1.3" ? client.suites : client.ciphers};
        pbt::require(allowed.empty() || std::ranges::find(allowed, cipher) != allowed.end(),
                     "cipher " + cipher + " is not in the configured list " +
                         joined_list(allowed, ':'));
      },
      {.test_cases = 60U, .slow = true});
}

// The first login of an account (not in the server's caching_sha2_password
// cache, the default authentication plugin) without TLS - ssl.mode
// disabled, or preferred against a server without TLS - works like in the
// mysql client with --get-server-public-key: the README offers these modes,
// and MySQL creates such accounts by default.
BOOST_AUTO_TEST_CASE(UnencryptedFirstLoginWorksMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const bool server_tls{tc.draw("server_tls", gs::booleans())};
        const auto kind{server_tls ? server_tls_kind::normal : server_tls_kind::off};
        const server_tls_setup setup{server.sql, kind, "TLSv1.2,TLSv1.3"};
        create_tls_account(server.sql, "NONE");
        tls_client client;
        client.ca = "none";
        if (server_tls) {
          client.mode = "disabled";
        } else if (tc.draw("ssl_section", gs::booleans())) {
          client.mode = "preferred";
        }
        auto options{draw_options(tc)};
        apply_tls_client(options, client);
        pbt::note(tc, "server: " + describe(kind) + "; binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        const auto result{fetch_within(tc, *storage, std::chrono::seconds{60})};
        if (result.signaled || result.exit_code != 0) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage));
        }
        pbt::require(!result.signaled && result.exit_code == 0,
                     "fetch without TLS could not log in as a new "
                     "caching_sha2_password account (" + result.describe() + ")");
        require_storage_matches_server(tc, server.sql, server.info, *storage);
      },
      {.test_cases = 10U, .slow = true});
}

// ===========================================================================
// D23 - D25: GTID dumps, heartbeats and TLS of the replication source
// listener (upstream PBS-29 part 2, PBS-30, PBS-31 part 1)
// ===========================================================================

namespace {

constexpr std::uint8_t heartbeat_event{27U};
constexpr std::uint8_t heartbeat_v2_event{41U};
// mysql.h: USE_HEARTBEAT_EVENT_V2; the non-blocking flag of COM_BINLOG_DUMP
constexpr unsigned use_heartbeat_event_v2_flag{1U << 1U};
constexpr unsigned non_blocking_dump_flag{1U};

std::int64_t steady_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::uint8_t event_type(const std::string &event) {
  return event.size() > 4U ? static_cast<std::uint8_t>(event[4]) : 0U;
}

bool is_heartbeat(const std::string &event) {
  return event_type(event) == heartbeat_event ||
         event_type(event) == heartbeat_v2_event;
}

// an event the listener generated (artificial ROTATE / FORMAT_DESCRIPTION:
// log_pos 0 or LOG_EVENT_ARTIFICIAL_F) or a heartbeat: not stored
bool is_generated(const std::string &event) {
  if (event.size() < 19U || is_heartbeat(event)) {
    return true;
  }
  const auto flags{static_cast<unsigned>(static_cast<unsigned char>(event[17])) |
                   (static_cast<unsigned>(static_cast<unsigned char>(event[18])) << 8U)};
  return le32(event, 13U) == 0U || (flags & 0x20U) != 0U;
}

struct dump_options {
  std::uint16_t port{};
  std::string file;
  std::uint64_t position{4U};
  bool blocking{false};
  // COM_BINLOG_DUMP_GTID with this set (file name empty, like a replica with
  // SOURCE_AUTO_POSITION = 1)
  std::optional<gtids::gtid_set> gtids;
  std::uint64_t heartbeat_period_ns{0U};  // SET @source_heartbeat_period
  bool heartbeat_v2{true};                // USE_HEARTBEAT_EVENT_V2
  std::optional<unsigned> ssl_mode;       // MYSQL_OPT_SSL_MODE (SSL_MODE_*)
  std::string ssl_ca;
  // a blocking dump ends this long after the last event that is not a
  // heartbeat
  std::chrono::milliseconds idle_window{3000};
  // the listener's account; the MySQL server's own one for a dump from it
  std::string user{"replica"};
  std::string password{"replica-password"};
  // sent before SET @source_heartbeat_period (D72)
  std::string heartbeat_statement_prefix;
};

struct timed_event {
  std::string bytes;  // without the 0x00 packet prefix
  std::int64_t at_ms{};
};

struct dump_outcome {
  bool connected{};
  std::string cipher;  // TLS cipher of the connection; empty: not encrypted
  std::vector<timed_event> events;
  std::string error;  // empty: the dump ended normally
  unsigned error_number{};
};

// a binlog dump client (libmysqlclient MYSQL_RPL, as a replica's I/O
// thread uses it), through a TCP proxy so that a blocking dump can be ended
// once it has been idle long enough
dump_outcome run_dump(const dump_options &options) {
  dump_outcome outcome;
  tcp_proxy proxy{options.port};
  std::atomic<bool> finished{false};
  std::atomic<bool> ended_by_test{false};
  std::atomic<std::int64_t> last_event_ms{steady_ms()};
  std::thread watchdog;
  if (options.blocking) {
    watchdog = std::thread{[&]() {
      while (!finished) {
        if (steady_ms() - last_event_ms > options.idle_window.count()) {
          ended_by_test = true;
          proxy.drop_connections();
          return;
        }
        wait_ms(10U);
      }
    }};
  }
  const auto finish{[&]() {
    finished = true;
    if (watchdog.joinable()) {
      watchdog.join();
    }
  }};
  MYSQL *handle{::mysql_init(nullptr)};
  if (handle == nullptr) {
    finish();
    throw std::runtime_error{"mysql_init failed"};
  }
  const unsigned timeout{10U};
  ::mysql_options(handle, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
  ::mysql_options(handle, MYSQL_OPT_READ_TIMEOUT, &timeout);
  const bool get_public_key{true};
  ::mysql_options(handle, MYSQL_OPT_GET_SERVER_PUBLIC_KEY, &get_public_key);
  ::mysql_options(handle, MYSQL_DEFAULT_AUTH, "caching_sha2_password");
  if (options.ssl_mode) {
    ::mysql_options(handle, MYSQL_OPT_SSL_MODE, &*options.ssl_mode);
  }
  if (!options.ssl_ca.empty()) {
    ::mysql_options(handle, MYSQL_OPT_SSL_CA, options.ssl_ca.c_str());
  }
  const auto fail{[&](const std::string &what) {
    if (!(options.blocking && ended_by_test)) {
      outcome.error = what + ": " + ::mysql_error(handle);
      outcome.error_number = ::mysql_errno(handle);
    }
  }};
  if (::mysql_real_connect(handle, "127.0.0.1", options.user.c_str(),
                           options.password.c_str(), nullptr, proxy.port(), nullptr,
                           0) == nullptr) {
    fail("connect");
    ::mysql_close(handle);
    finish();
    return outcome;
  }
  outcome.connected = true;
  if (const char *cipher{::mysql_get_ssl_cipher(handle)}; cipher != nullptr) {
    outcome.cipher = cipher;
  }
  std::vector<std::string> statements{
      "SET @source_binlog_checksum = 'CRC32', @master_binlog_checksum = 'CRC32'"};
  if (options.heartbeat_period_ns != 0U) {
    statements.push_back(options.heartbeat_statement_prefix +
                         "SET @source_heartbeat_period = " +
                         std::to_string(options.heartbeat_period_ns));
  }
  for (const auto &statement : statements) {
    if (::mysql_real_query(handle, statement.data(), statement.size()) != 0) {
      fail(statement);
      ::mysql_close(handle);
      finish();
      return outcome;
    }
  }
  std::vector<unsigned char> encoded_gtids;
  if (options.gtids) {
    encoded_gtids.resize(options.gtids->calculate_encoded_size());
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    util::byte_span destination{reinterpret_cast<std::byte *>(encoded_gtids.data()),
                                encoded_gtids.size()};
    options.gtids->encode_to(destination);
  }
  MYSQL_RPL rpl{.file_name_length = options.file.size(),
                .file_name = options.file.c_str(),
                .start_position = options.position,
                .server_id = 6363U,
                .flags = (options.blocking ? 0U : non_blocking_dump_flag) |
                         (options.gtids ? MYSQL_RPL_GTID : 0U) |
                         (options.heartbeat_v2 ? use_heartbeat_event_v2_flag : 0U),
                .gtid_set_encoded_size = encoded_gtids.size(),
                .fix_gtid_set = nullptr,
                .gtid_set_arg = encoded_gtids.empty() ? nullptr : encoded_gtids.data(),
                .size = 0U,
                .buffer = nullptr};
  if (::mysql_binlog_open(handle, &rpl) != 0) {
    fail("mysql_binlog_open");
    ::mysql_close(handle);
    finish();
    return outcome;
  }
  last_event_ms = steady_ms();
  for (;;) {
    if (::mysql_binlog_fetch(handle, &rpl) != 0) {
      fail("mysql_binlog_fetch");
      break;
    }
    if (rpl.size == 0U) {
      break;  // end of a non-blocking dump
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const auto *bytes{reinterpret_cast<const char *>(rpl.buffer)};
    if (bytes[0] != 0) {
      outcome.error = "event packet without the 0x00 prefix";
      break;
    }
    timed_event event{.bytes = std::string{bytes + 1, rpl.size - 1U}, .at_ms = steady_ms()};
    if (!is_heartbeat(event.bytes)) {
      last_event_ms = event.at_ms;
    }
    outcome.events.push_back(std::move(event));
  }
  ::mysql_binlog_close(handle, &rpl);
  ::mysql_close(handle);
  finish();
  return outcome;
}

// the stored events of a storage, in binlog order
struct stored_event {
  std::string file;
  std::size_t offset{};
  std::string bytes;
};

std::vector<stored_event> stored_events_of(hegel::TestCase &tc,
                                           const pbs_storage &storage) {
  std::vector<stored_event> result;
  const auto listing{list(tc, storage)};
  for (const auto &item : listing.at("result").as_array()) {
    const std::string name{item.at("name").as_string()};
    const auto content{storage.plaintext(name)};
    if (content.size() <= 4U) {
      continue;
    }
    const auto walked{walk(content, "stored " + name)};
    for (std::size_t i{0U}; i < walked.offsets.size(); ++i) {
      const auto end{i + 1U < walked.offsets.size() ? walked.offsets[i + 1U]
                                                    : content.size()};
      result.push_back({name, walked.offsets[i],
                        content.substr(walked.offsets[i], end - walked.offsets[i])});
    }
  }
  return result;
}

// the events a dump sent that are stored events (not generated by the
// listener) must be exactly 'expected', in order and byte for byte
void require_same_events(hegel::TestCase &tc, const dump_outcome &outcome,
                         const std::vector<const stored_event *> &expected,
                         const std::string &what) {
  std::vector<const std::string *> received;
  for (const auto &event : outcome.events) {
    if (!is_generated(event.bytes)) {
      received.push_back(&event.bytes);
    }
  }
  const auto common{std::min(received.size(), expected.size())};
  for (std::size_t i{0U}; i < common; ++i) {
    if (!same_event(expected[i]->bytes, *received[i])) {
      pbt::note(tc, what + ": event " + std::to_string(i) + ": expected the stored " +
                        expected[i]->file + ":" + std::to_string(expected[i]->offset) +
                        " (" + describe_event(expected[i]->bytes) + "), received " +
                        describe_event(*received[i]));
      pbt::fail(what + ": the dump sent an event that differs from the stored one");
    }
  }
  pbt::require_equal(received.size(), expected.size(),
                     what + ": number of stored events the dump sent");
}

// the GTID of a transaction's first event (GTID_LOG / GTID_TAGGED_LOG), as
// a one-element set; nullopt for ANONYMOUS_GTID_LOG. CRC32 footers.
std::optional<gtids::gtid_set> transaction_gtid(const std::string &event) {
  if (event_type(event) == gtid_event) {
    // post header: flags (1), uuid (16), gno (8)
    std::uint64_t gno{0U};
    for (std::size_t i{0U}; i < 8U; ++i) {
      gno |= static_cast<std::uint64_t>(static_cast<unsigned char>(event[19U + 17U + i]))
             << (8U * i);
    }
    return gtids::gtid_set{uuid_text(event, 20U) + ":" + std::to_string(gno)};
  }
  if (event_type(event) == gtid_tagged_event) {
    const binsrv::events::generic_body_impl<binsrv::events::code_type::gtid_tagged_log>
        body{util::as_const_byte_span(event).subspan(19U, event.size() - 19U - 4U)};
    return gtids::gtid_set{body.get_gtid()};
  }
  return std::nullopt;
}

bool starts_transaction(std::uint8_t type) {
  return type == gtid_event || type == anonymous_gtid_event || type == gtid_tagged_event;
}

bool ends_transactions(std::uint8_t type) {
  return type == rotate_event || type == stop_event ||
         type == format_description_event || type == previous_gtids_event;
}

struct stored_transaction {
  std::optional<gtids::gtid_set> gtid;
  std::vector<const stored_event *> events;
};

std::vector<stored_transaction> transactions_of(const std::vector<stored_event> &events) {
  std::vector<stored_transaction> result;
  bool inside{false};
  for (const auto &event : events) {
    const auto type{event_type(event.bytes)};
    if (starts_transaction(type)) {
      result.push_back({transaction_gtid(event.bytes), {}});
      inside = true;
    } else if (ends_transactions(type)) {
      inside = false;
    }
    if (inside) {
      result.back().events.push_back(&event);
    }
  }
  return result;
}

} // namespace

// ---------------------------------------------------------------------------
// D23: GTID dumps (COM_BINLOG_DUMP_GTID, upstream PBS-29 part 2)
// ---------------------------------------------------------------------------

// A COM_BINLOG_DUMP_GTID with the GTID set S the client already has sends
// exactly the stored transactions whose GTID is not in S, in storage order,
// byte for byte (MySQL: the source skips the transactions in S); S is
// empty, a prefix of the stored transactions or any subset of them.
BOOST_AUTO_TEST_CASE(GtidDumpSendsMissingTransactionsMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc, true)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        auto workload{draw_workload(tc, server.info, 10U)};
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);
        fetch(tc, *storage);
        require_storage_matches_server(tc, server.sql, server.info, *storage);
        const auto events{stored_events_of(tc, *storage)};
        const auto transactions{transactions_of(events)};

        // the client's set: drawn per transaction (fractions: the number of
        // transactions follows from the workload)
        const auto kind{tc.draw("client_set", gs::sampled_from<std::string>(
                                                  {"empty", "prefix", "subset"}))};
        const auto cut{tc.draw("prefix_length", gs::integers<std::size_t>({.max_value = 1000U}))};
        gtids::gtid_set client;
        std::vector<bool> has(transactions.size(), false);
        for (std::size_t i{0U}; i < transactions.size(); ++i) {
          const bool pick{kind == "prefix" ? i < cut * transactions.size() / 1000U
                          : kind == "subset" ? tc.draw("has_transaction", gs::booleans())
                                             : false};
          if (pick && transactions[i].gtid) {
            client.add(*transactions[i].gtid);
            has[i] = true;
          }
        }
        pbt::note(tc, "client GTID set (" + kind + "): '" + client.str() + "' of " +
                          std::to_string(transactions.size()) + " stored transactions");
        std::vector<const stored_event *> expected;
        for (std::size_t i{0U}; i < transactions.size(); ++i) {
          if (!has[i]) {
            expected.insert(expected.end(), transactions[i].events.begin(),
                            transactions[i].events.end());
          }
        }

        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        const auto outcome{run_dump({.port = listener_port(), .gtids = client})};
        pull.require_running();
        pull.stop();
        if (!outcome.error.empty()) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage));
        }
        pbt::require(outcome.error.empty(), "GTID dump failed: " + outcome.error);
        // the transactions it sent (events outside transactions - ROTATE,
        // FORMAT_DESCRIPTION, PREVIOUS_GTIDS_LOG, STOP - are left out)
        dump_outcome transactions_only{outcome};
        std::erase_if(transactions_only.events, [](const timed_event &event) {
          return ends_transactions(event_type(event.bytes));
        });
        require_same_events(tc, transactions_only, expected,
                            "GTID dump with '" + client.str() + "'");
      },
      {.test_cases = 40U, .slow = true});
}

// A MySQL replica with SOURCE_AUTO_POSITION = 1 (GTID auto-positioning) of
// the listener catches up with the source (gtid_executed, CHECKSUM TABLE),
// also when it is stopped and started again (it then resumes by GTID set)
// and when pull is stopped or killed and restarted meanwhile.
BOOST_AUTO_TEST_CASE(GtidReplicaOfListenerMatchesSourceMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        replica_session replica;
        start_case(tc, server);
        const auto options{draw_options(tc, true)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        replica.sql().exec(
            "CHANGE REPLICATION SOURCE TO SOURCE_HOST = '127.0.0.1', "
            "SOURCE_PORT = " + std::to_string(listener_port()) +
            ", SOURCE_USER = 'replica', SOURCE_PASSWORD = 'replica-password', "
            "SOURCE_AUTO_POSITION = 1, GET_SOURCE_PUBLIC_KEY = 1, "
            "SOURCE_CONNECT_RETRY = 1, SOURCE_RETRY_COUNT = 100000");
        replica.sql().exec("START REPLICA");
        const auto steps{tc.draw("steps", gs::integers<std::size_t>({.min_value = 1U,
                                                                     .max_value = 6U}))};
        for (std::size_t step{0U}; step < steps; ++step) {
          const auto action{tc.draw("action", gs::sampled_from<std::string>(
                                                  {"workload", "workload", "restart replica",
                                                   "restart pull", "pause"}))};
          if (action == "workload") {
            pbt::note(tc, "workload:");
            apply_all(tc, server.sql, draw_workload(tc, server.info, 4U));
          } else if (action == "restart replica") {
            pbt::note(tc, "STOP REPLICA, START REPLICA (resumes by GTID set)");
            replica.sql().exec("STOP REPLICA");
            replica.sql().exec("START REPLICA");
          } else if (action == "restart pull") {
            const bool kill{tc.draw("kill", gs::booleans())};
            pbt::note(tc, kill ? "kill -9 pull and restart it" : "SIGTERM pull and restart it");
            if (kill) {
              pull.kill();
            } else {
              pull.stop();
            }
            pull.launch();
            pull.wait_until_listening();
          } else {
            pbt::note(tc, "no workload for 1500 ms");
            wait_ms(1500U);
          }
        }
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        const auto expected{server_executed(server.sql)};
        const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{60}};
        while (server_executed(replica.sql()) != expected) {
          if (std::chrono::steady_clock::now() >= deadline) {
            const auto status{replica.sql().first_row_named("SHOW REPLICA STATUS")};
            for (const auto *column : {"Replica_IO_Running", "Replica_SQL_Running",
                                       "Last_IO_Error", "Last_SQL_Error",
                                       "Retrieved_Gtid_Set", "Executed_Gtid_Set"}) {
              pbt::note(tc, std::string{column} + ": " + field(status, column));
            }
            pbt::note(tc, "source gtid_executed: " + expected.str());
            pbt::note(tc, "binlog_server log:" + log_tail(*storage));
            pbt::fail("the GTID replica did not reach the source's gtid_executed in 60 s");
          }
          pull.require_running();
          wait_ms(200U);
        }
        const auto status{replica.sql().first_row_named("SHOW REPLICA STATUS")};
        pbt::require(field(status, "Last_SQL_Error").empty(),
                     "replica SQL thread error: " + field(status, "Last_SQL_Error"));
        pbt::require_equal(table_checksums(replica.sql()), table_checksums(server.sql),
                           "CHECKSUM TABLE of the pbt tables on the replica and the source");
        pull.stop();
      },
      {.test_cases = 20U, .slow = true});
}

// ---------------------------------------------------------------------------
// D24: heartbeats on idle blocking dumps (upstream PBS-30)
// ---------------------------------------------------------------------------

namespace {

// MySQL's packed integer (net_field_length): < 251 one byte, 252 + 2 bytes,
// 253 + 3 bytes, 254 + 8 bytes; false when truncated or 251 / 255
bool read_packed(const std::string &data, std::size_t &offset, std::uint64_t &value) {
  if (offset >= data.size()) {
    return false;
  }
  const auto first{static_cast<unsigned char>(data[offset])};
  std::size_t width{0U};
  if (first < 251U) {
    value = first;
    ++offset;
    return true;
  }
  width = first == 252U ? 2U : first == 253U ? 3U : first == 254U ? 8U : 0U;
  if (width == 0U || data.size() - offset - 1U < width) {
    return false;
  }
  value = 0U;
  for (std::size_t i{0U}; i < width; ++i) {
    value |= static_cast<std::uint64_t>(static_cast<unsigned char>(data[offset + 1U + i]))
             << (8U * i);
  }
  offset += 1U + width;
  return true;
}

struct heartbeat_content {
  std::string file;
  std::uint64_t position{};
  std::string problem;  // empty: well-formed
};

// an independent decoder (CRC32 footer: the session asked for CRC32).
// HEARTBEAT_LOG_EVENT: header log_pos = position, body = file name.
// HEARTBEAT_LOG_EVENT_V2: body = <type> <length> <value> fields (packed
// integers; 1 = file name, 2 = position, 0 = end), see MySQL
// libs/mysql/binlog/event/codecs/binary.h
heartbeat_content decode_heartbeat(const std::string &event) {
  heartbeat_content result;
  if (event.size() < 19U + 4U || le32(event, 9U) != event.size()) {
    result.problem = "malformed event header / size";
    return result;
  }
  const auto *bytes{reinterpret_cast<const Bytef *>(event.data())};
  if (static_cast<std::uint32_t>(
          ::crc32(0UL, bytes, static_cast<uInt>(event.size() - 4U))) !=
      le32(event, event.size() - 4U)) {
    result.problem = "wrong CRC32";
    return result;
  }
  const auto body{event.substr(19U, event.size() - 19U - 4U)};
  if (event_type(event) == heartbeat_event) {
    result.file = body;
    result.position = le32(event, 13U);
    return result;
  }
  std::size_t offset{0U};
  while (offset < body.size()) {
    std::uint64_t type{};
    std::uint64_t length{};
    if (!read_packed(body, offset, type)) {
      result.problem = "malformed field type";
      return result;
    }
    if (type == 0U) {
      break;
    }
    if (!read_packed(body, offset, length) || length > body.size() - offset) {
      result.problem = "malformed field length";
      return result;
    }
    if (type == 1U) {
      result.file = body.substr(offset, length);
      offset += length;
    } else if (type == 2U) {
      auto inner{offset};
      if (!read_packed(body, inner, result.position) || inner != offset + length) {
        result.problem = "malformed position field";
        return result;
      }
      offset += length;
    } else {
      offset += length;
    }
  }
  return result;
}

} // namespace

// A blocking dump that is idle at the end of the storage gets a heartbeat
// about every @source_heartbeat_period (none with 0): from 2 below to 1
// above (idle time) / (period), never two within 80 % of the period, each a
// well-formed HEARTBEAT_LOG_EVENT_V2 (the client sets USE_HEARTBEAT_EVENT_V2)
// with a valid CRC32 that names the binlog and position the dump reached
// (the end of the newest stored binlog). The stored events before are
// unaffected.
BOOST_AUTO_TEST_CASE(IdleDumpSendsHeartbeatsMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        auto workload{draw_workload(tc, server.info, 6U)};
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);
        fetch(tc, *storage);
        require_storage_matches_server(tc, server.sql, server.info, *storage);
        const auto events{stored_events_of(tc, *storage)};
        const auto period_ms{tc.draw("heartbeat_period_ms", gs::sampled_from<std::uint64_t>(
                                                                {0U, 250U, 500U, 1000U}))};
        const bool from_start{tc.draw("from_first_binlog", gs::booleans())};
        const auto &newest{events.back()};
        const auto end_position{newest.offset + newest.bytes.size()};
        dump_options dump{.port = listener_port(),
                          .file = from_start ? events.front().file : newest.file,
                          .position = from_start ? 4U : end_position,
                          .blocking = true,
                          .heartbeat_period_ns = period_ms * 1000000U,
                          .heartbeat_v2 = true,
                          .idle_window = std::chrono::milliseconds{3000}};
        pbt::note(tc, "blocking dump from " + dump.file + ":" + std::to_string(dump.position) +
                          ", heartbeat period " + std::to_string(period_ms) +
                          " ms, idle for 3000 ms");
        std::vector<const stored_event *> expected;
        for (const auto &event : events) {
          if (from_start) {
            expected.push_back(&event);
          }
        }

        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        const auto outcome{run_dump(dump)};
        pull.require_running();
        pull.stop();
        pbt::require(outcome.error.empty(), "the dump failed: " + outcome.error);
        require_same_events(tc, outcome, expected, "blocking dump");

        std::vector<const timed_event *> heartbeats;
        std::int64_t idle_since{0};
        for (const auto &event : outcome.events) {
          if (is_heartbeat(event.bytes)) {
            heartbeats.push_back(&event);
          } else {
            idle_since = event.at_ms;
          }
        }
        pbt::note(tc, std::to_string(heartbeats.size()) + " heartbeat(s)");
        if (period_ms == 0U) {
          pbt::require(heartbeats.empty(),
                       "heartbeats although the client asked for none (period 0)");
          return;
        }
        const auto idle_ms{outcome.events.empty()
                               ? std::int64_t{3000}
                               : (heartbeats.empty() ? std::int64_t{3000}
                                                     : std::max<std::int64_t>(
                                                           3000, heartbeats.back()->at_ms - idle_since))};
        const auto nominal{static_cast<std::int64_t>(idle_ms) /
                           static_cast<std::int64_t>(period_ms)};
        pbt::require(static_cast<std::int64_t>(heartbeats.size()) >= std::max<std::int64_t>(1, nominal - 2) &&
                         static_cast<std::int64_t>(heartbeats.size()) <= nominal + 1,
                     "heartbeats in " + std::to_string(idle_ms) + " ms idle with a " +
                         std::to_string(period_ms) + " ms period: " +
                         std::to_string(heartbeats.size()));
        for (std::size_t i{0U}; i < heartbeats.size(); ++i) {
          const auto &bytes{heartbeats[i]->bytes};
          pbt::require_equal(static_cast<unsigned>(event_type(bytes)),
                             unsigned{heartbeat_v2_event},
                             "event type of a heartbeat (USE_HEARTBEAT_EVENT_V2 set)");
          const auto content{decode_heartbeat(bytes)};
          pbt::require(content.problem.empty(), "heartbeat " + std::to_string(i) + ": " +
                                                    content.problem);
          pbt::require_equal(content.file, newest.file, "binlog named by a heartbeat");
          pbt::require_equal(content.position, std::uint64_t{end_position},
                             "position in a heartbeat (end of the newest binlog)");
          if (i != 0U) {
            pbt::require(heartbeats[i]->at_ms - heartbeats[i - 1U]->at_ms >=
                             static_cast<std::int64_t>(period_ms * 8U / 10U),
                         "two heartbeats " +
                             std::to_string(heartbeats[i]->at_ms - heartbeats[i - 1U]->at_ms) +
                             " ms apart with a " + std::to_string(period_ms) + " ms period");
          }
        }
      },
      {.test_cases = 20U, .slow = true});
}

// MySQL sends HEARTBEAT_LOG_EVENT_V2 only to clients that set
// USE_HEARTBEAT_EVENT_V2 in the dump request (replicas from 8.0.26 on), and
// HEARTBEAT_LOG_EVENT to the others (sql/rpl_binlog_sender.cc), which do
// not know the new event.
BOOST_AUTO_TEST_CASE(HeartbeatVersionFollowsDumpFlagMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc)};
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        fetch(tc, *storage);
        const auto events{stored_events_of(tc, *storage)};
        const bool v2{tc.draw("use_heartbeat_event_v2", gs::booleans())};
        pbt::note(tc, std::string{"binlog_server: "} + describe(options) +
                          "; dump flag USE_HEARTBEAT_EVENT_V2 " + (v2 ? "set" : "not set"));
        const auto &newest{events.back()};
        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        const auto outcome{run_dump({.port = listener_port(),
                                     .file = newest.file,
                                     .position = newest.offset + newest.bytes.size(),
                                     .blocking = true,
                                     .heartbeat_period_ns = 200000000U,
                                     .heartbeat_v2 = v2,
                                     .idle_window = std::chrono::milliseconds{1000}})};
        pull.stop();
        pbt::require(outcome.error.empty(), "the dump failed: " + outcome.error);
        std::size_t count{0U};
        for (const auto &event : outcome.events) {
          if (is_heartbeat(event.bytes)) {
            ++count;
            pbt::require_equal(static_cast<unsigned>(event_type(event.bytes)),
                               unsigned{v2 ? heartbeat_v2_event : heartbeat_event},
                               std::string{"heartbeat event type with USE_HEARTBEAT_EVENT_V2 "} +
                                   (v2 ? "set" : "not set"));
            const auto content{decode_heartbeat(event.bytes)};
            pbt::require(content.problem.empty(), "malformed heartbeat: " + content.problem);
          }
        }
        pbt::require(count != 0U, "no heartbeat in 1000 ms idle with a 200 ms period");
      },
      {.test_cases = 6U, .slow = true});
}

// D71: Hrvoje's ticket 75 (PBS-155): a client that asked for a heartbeat
// period below 1 ms (SET @source_heartbeat_period = 1 - 999999 ns) got - and
// pull logged - a heartbeat every few microseconds on an idle blocking dump.
// Since upstream 6ce888c a period below 1 ms means no heartbeats, like 0. A
// caught-up blocking dump with such a period gets no heartbeat in 2000 ms
// idle, the dump is served and pull keeps running.
BOOST_AUTO_TEST_CASE(SubMillisecondHeartbeatPeriodSendsNoHeartbeatsMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        fetch(tc, *storage);
        const auto events{stored_events_of(tc, *storage)};
        const auto period_ns{tc.draw(
            "heartbeat_period_ns",
            gs::one_of<std::uint64_t>(
                {gs::sampled_from<std::uint64_t>({1U, 2U, 1000U, 999999U}),
                 gs::integers<std::uint64_t>({.min_value = 1U, .max_value = 999999U})}))};
        const auto &newest{events.back()};
        pbt::note(tc, "blocking dump from the end of " + newest.file + ", heartbeat period " +
                          std::to_string(period_ns) + " ns, idle for 2000 ms");
        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        const auto outcome{run_dump({.port = listener_port(),
                                     .file = newest.file,
                                     .position = newest.offset + newest.bytes.size(),
                                     .blocking = true,
                                     .heartbeat_period_ns = period_ns,
                                     .heartbeat_v2 = true,
                                     .idle_window = std::chrono::milliseconds{2000}})};
        pull.require_running();
        pull.stop();
        pbt::require(outcome.error.empty(), "the dump failed: " + outcome.error);
        std::size_t count{0U};
        for (const auto &event : outcome.events) {
          if (is_heartbeat(event.bytes)) {
            ++count;
          }
        }
        pbt::note(tc, std::to_string(count) + " heartbeat(s)");
        pbt::require(count == 0U, std::to_string(count) + " heartbeat(s) in 2000 ms idle with a " +
                                      std::to_string(period_ns) +
                                      " ns heartbeat period (below 1 ms: none expected)");
      },
      {.test_cases = 8U, .slow = true});
}

// D72: since upstream dd29e75 (PBS-140) the handshake patterns tolerate
// whitespace before SET, as MySQL's lexer does. A client whose
// SET @source_heartbeat_period statement starts with 1 - 6 spaces / tabs /
// line feeds / carriage returns gets OK and heartbeats on an idle blocking
// dump as without the whitespace: 250 ms period, 2000 ms idle, at least 3
// heartbeats, never two within 200 ms (80 % of the period).
BOOST_AUTO_TEST_CASE(LeadingWhitespaceHeartbeatRequestIsHonouredMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        fetch(tc, *storage);
        const auto events{stored_events_of(tc, *storage)};
        const auto chars{tc.draw("prefix", gs::vectors(gs::sampled_from<char>({' ', '\t', '\n', '\r'}),
                                                       {.min_size = 1U, .max_size = 6U}))};
        const std::string prefix{chars.begin(), chars.end()};
        std::string shown;
        for (const char c : prefix) {
          shown += c == ' ' ? "' '" : c == '\t' ? "\\t" : c == '\n' ? "\\n" : "\\r";
        }
        const auto &newest{events.back()};
        pbt::note(tc, "blocking dump from the end of " + newest.file +
                          ", SET @source_heartbeat_period = 250000000 after " + shown +
                          ", idle for 2000 ms");
        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        const auto outcome{run_dump({.port = listener_port(),
                                     .file = newest.file,
                                     .position = newest.offset + newest.bytes.size(),
                                     .blocking = true,
                                     .heartbeat_period_ns = 250000000U,
                                     .heartbeat_v2 = true,
                                     .idle_window = std::chrono::milliseconds{2000},
                                     .heartbeat_statement_prefix = prefix})};
        pull.require_running();
        pull.stop();
        pbt::require(outcome.error.empty(), "the dump failed: " + outcome.error);
        std::vector<std::int64_t> at;
        for (const auto &event : outcome.events) {
          if (is_heartbeat(event.bytes)) {
            const auto content{decode_heartbeat(event.bytes)};
            pbt::require(content.problem.empty(), "malformed heartbeat: " + content.problem);
            at.push_back(event.at_ms);
          }
        }
        pbt::note(tc, std::to_string(at.size()) + " heartbeat(s)");
        pbt::require(at.size() >= 3U, std::to_string(at.size()) +
                                          " heartbeat(s) in 2000 ms idle with a 250 ms period "
                                          "requested after leading whitespace");
        for (std::size_t i{1U}; i < at.size(); ++i) {
          pbt::require(at[i] - at[i - 1U] >= 200, "two heartbeats " +
                                                      std::to_string(at[i] - at[i - 1U]) +
                                                      " ms apart with a 250 ms period");
        }
      },
      {.test_cases = 6U, .slow = true});
}

// A MySQL replica of the listener with SOURCE_HEARTBEAT_PERIOD below its
// replica_net_timeout stays connected while the source is idle: it
// receives heartbeats (performance_schema.replication_connection_status)
// and does not reconnect (no new listener session), and it still catches up
// afterwards.
BOOST_AUTO_TEST_CASE(ReplicaReceivesHeartbeatsMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        replica_session replica;
        start_case(tc, server);
        const auto options{draw_options(tc, true)};
        const auto period{tc.draw("heartbeat_period", gs::sampled_from<std::string>({"0.5", "1"}))};
        pbt::note(tc, "binlog_server: " + describe(options) + "; SOURCE_HEARTBEAT_PERIOD " +
                          period + ", replica_net_timeout 3");
        const auto storage{make_storage(options)};
        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        replica.sql().exec("SET GLOBAL replica_net_timeout = 3");
        replica.sql().exec(
            "CHANGE REPLICATION SOURCE TO SOURCE_HOST = '127.0.0.1', "
            "SOURCE_PORT = " + std::to_string(listener_port()) +
            ", SOURCE_USER = 'replica', SOURCE_PASSWORD = 'replica-password', "
            "SOURCE_LOG_FILE = '" + first_binlog_for_replica(tc, options, server.sql, *storage) +
            "', SOURCE_LOG_POS = 4, GET_SOURCE_PUBLIC_KEY = 1, "
            "SOURCE_CONNECT_RETRY = 1, SOURCE_HEARTBEAT_PERIOD = " + period);
        replica.sql().exec("START REPLICA");
        apply_all(tc, server.sql, draw_workload(tc, server.info, 4U));
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        const auto wait_caught_up{[&]() {
          const auto expected{server_executed(server.sql)};
          const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{30}};
          while (server_executed(replica.sql()) != expected) {
            pull.require_running();
            if (std::chrono::steady_clock::now() >= deadline) {
              const auto status{replica.sql().first_row_named("SHOW REPLICA STATUS")};
              pbt::note(tc, "Last_IO_Error: " + field(status, "Last_IO_Error"));
              pbt::note(tc, "Source_Log_File / Read_Source_Log_Pos: " +
                                field(status, "Source_Log_File") + ":" +
                                field(status, "Read_Source_Log_Pos"));
              pbt::note(tc, "storage: " + listed_text(tc, *storage));
              pbt::note(tc, "binlog_server log:" + log_tail(*storage, 40U));
              pbt::fail("the replica did not catch up in 30 s");
            }
            wait_ms(100U);
          }
        }};
        wait_caught_up();
        const auto heartbeats{[&]() {
          return std::stoull(replica.sql().scalar(
              "SELECT COUNT_RECEIVED_HEARTBEATS FROM "
              "performance_schema.replication_connection_status"));
        }};
        const auto sessions{[&]() {
          const auto text{read_file_if_exists(storage->log())};
          std::size_t count{0U};
          for (auto at{text.find("net    : accepted connection")}; at != std::string::npos;
               at = text.find("net    : accepted connection", at + 1U)) {
            ++count;
          }
          return count;
        }};
        const auto before{heartbeats()};
        const auto sessions_before{sessions()};
        pbt::note(tc, "idle for 8 s");
        wait_ms(8000U);
        const auto received{heartbeats() - before};
        const auto new_sessions{sessions() - sessions_before};
        pbt::note(tc, std::to_string(received) + " heartbeat(s), " +
                          std::to_string(new_sessions) + " new listener session(s)");
        const auto minimum{period == "1" ? 5U : 10U};
        pbt::require(received >= minimum, "the replica received " + std::to_string(received) +
                                              " heartbeats in 8 s idle with a " + period +
                                              " s period");
        pbt::require_equal(new_sessions, std::size_t{0U},
                           "listener sessions opened while idle (the replica reconnected)");
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        wait_caught_up();
        pull.stop();
      },
      {.test_cases = 6U, .slow = true});
}

// ---------------------------------------------------------------------------
// D25: TLS of the replication source listener (upstream PBS-31 part 1)
// ---------------------------------------------------------------------------

// replication_source.ssl (the test PKI's certificate for 127.0.0.1) or
// none, and a client dumps with ssl-mode disabled / preferred / required /
// verify_ca / verify_identity (CA: the test CA). Expected as with a MySQL
// server: with a certificate the connection is encrypted unless the client
// disables TLS; without one it is not encrypted, and required / verify_*
// fail on the client side. A dump that connects receives exactly the
// stored events; pull keeps running.
BOOST_AUTO_TEST_CASE(ListenerTlsIsHonouredMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        // require_secure_transport: ListenerRequiresSecureTransportMySQL
        const auto listener{tc.draw("listener_tls", gs::sampled_from<std::string>(
                                                       {"none", "certificate"}))};
        const auto dir{tls_dir()};
        if (listener != "none") {
          options.listener_certificate = std::pair{(dir / "server-cert.pem").string(),
                                                   (dir / "server-key.pem").string()};
        }
        const auto mode{tc.draw("client_ssl_mode", gs::sampled_from<std::string>(
                                                      {"disabled", "preferred", "required",
                                                       "verify_ca", "verify_identity"}))};
        pbt::note(tc, "binlog_server: " + describe(options) + "; listener: " + listener +
                          "; client ssl-mode " + mode);
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 2}});
        fetch(tc, *storage);
        const auto events{stored_events_of(tc, *storage)};
        std::vector<const stored_event *> expected;
        for (const auto &event : events) {
          expected.push_back(&event);
        }
        const std::map<std::string, unsigned> modes{
            {"disabled", SSL_MODE_DISABLED}, {"preferred", SSL_MODE_PREFERRED},
            {"required", SSL_MODE_REQUIRED}, {"verify_ca", SSL_MODE_VERIFY_CA},
            {"verify_identity", SSL_MODE_VERIFY_IDENTITY}};
        const bool listener_tls{listener != "none"};
        const bool needs_tls{mode != "disabled" && mode != "preferred"};
        const bool must_connect{listener_tls ? !(mode == "disabled" && options.listener_requires_tls)
                                             : !needs_tls};
        const bool must_encrypt{listener_tls && mode != "disabled"};

        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        const auto outcome{run_dump({.port = listener_port(),
                                     .file = events.front().file,
                                     .position = 4U,
                                     .ssl_mode = modes.at(mode),
                                     .ssl_ca = (dir / "ca.pem").string()})};
        pbt::note(tc, std::string{"client: "} + (outcome.connected ? "connected" : "not connected") +
                          (outcome.cipher.empty() ? "" : ", cipher " + outcome.cipher) +
                          (outcome.error.empty() ? "" : ", " + outcome.error));
        if (!outcome.error.empty() || !outcome.connected) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage));
        }
        pull.require_running();
        pull.stop();
        if (!must_connect) {
          pbt::require(!outcome.connected || !outcome.error.empty(),
                       "the dump succeeded although it must be refused");
          return;
        }
        pbt::require(outcome.connected && outcome.error.empty(),
                     "the dump failed although the listener must accept it: " + outcome.error);
        pbt::require(outcome.cipher.empty() != must_encrypt,
                     must_encrypt ? "the connection is not encrypted although the listener "
                                    "has a certificate and the client did not disable TLS"
                                  : "the connection is encrypted although it must not be");
        require_same_events(tc, outcome, expected, "dump");
      },
      {.test_cases = 40U, .slow = true});
}

// README: with require_secure_transport the listener "requires secure
// transport": like a MySQL server with require_secure_transport = ON it
// refuses a client that does not use TLS (MySQL: error 3159, "Connections
// using insecure transport are prohibited ..."), without sending it any
// event; pull keeps running.
BOOST_AUTO_TEST_CASE(ListenerRequiresSecureTransportMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        const auto dir{tls_dir()};
        options.listener_certificate = std::pair{(dir / "server-cert.pem").string(),
                                                 (dir / "server-key.pem").string()};
        options.listener_requires_tls = true;
        pbt::note(tc, "binlog_server: " + describe(options) +
                          "; listener: certificate, require_secure_transport; client "
                          "ssl-mode disabled");
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        fetch(tc, *storage);
        const auto events{stored_events_of(tc, *storage)};
        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        const auto outcome{run_dump({.port = listener_port(),
                                     .file = events.front().file,
                                     .position = 4U,
                                     .ssl_mode = SSL_MODE_DISABLED})};
        pbt::note(tc, std::string{"client: "} + (outcome.connected ? "connected" : "not connected") +
                          ", " + std::to_string(outcome.events.size()) + " event(s)" +
                          (outcome.error.empty() ? "" : ", " + outcome.error));
        pull.require_running();
        pull.stop();
        pbt::require(!outcome.connected || !outcome.error.empty(),
                     "a client without TLS got a binlog dump although the listener "
                     "requires secure transport");
        pbt::require(outcome.events.empty(),
                     "a client without TLS received events although the listener "
                     "requires secure transport");
        // and it is told why, with an error packet (MySQL: 3159), not with a
        // dropped connection (the client then reports "Lost connection")
        pbt::require(outcome.error.find("Lost connection") == std::string::npos &&
                         outcome.error.find("lost connection") == std::string::npos,
                     "the listener refused a client without TLS without an error "
                     "packet: " + outcome.error);
      },
      {.test_cases = 5U, .slow = true});
}

// ---------------------------------------------------------------------------
// D76: a failed login to the listener tells nothing about the user name
// (Hrvoje's ticket 67, PBS-142, fixed upstream in ffdaf38)
// ---------------------------------------------------------------------------

namespace {

struct login_attempt {
  std::string user;
  std::string password;
  bool tls{};             // ssl-mode required (the listener has a certificate)
  bool get_public_key{};  // MYSQL_OPT_GET_SERVER_PUBLIC_KEY
};

std::string describe(const login_attempt &attempt) {
  return "user '" + attempt.user + "', " +
         (attempt.password.empty() ? std::string{"empty password"}
                                   : "wrong password") +
         (attempt.tls ? ", TLS" : ", no TLS") +
         (attempt.get_public_key ? ", server public key requested" : "");
}

// a caching_sha2_password login to the listener (no statement, no dump):
// the client error number, 0 when it logged in
unsigned try_login(const login_attempt &attempt) {
  MYSQL *handle{::mysql_init(nullptr)};
  if (handle == nullptr) {
    throw std::runtime_error{"mysql_init failed"};
  }
  const unsigned timeout{10U};
  ::mysql_options(handle, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
  ::mysql_options(handle, MYSQL_OPT_READ_TIMEOUT, &timeout);
  ::mysql_options(handle, MYSQL_DEFAULT_AUTH, "caching_sha2_password");
  const bool get_public_key{attempt.get_public_key};
  ::mysql_options(handle, MYSQL_OPT_GET_SERVER_PUBLIC_KEY, &get_public_key);
  const auto mode{static_cast<unsigned>(attempt.tls ? SSL_MODE_REQUIRED
                                                         : SSL_MODE_DISABLED)};
  ::mysql_options(handle, MYSQL_OPT_SSL_MODE, &mode);
  unsigned result{0U};
  if (::mysql_real_connect(handle, "127.0.0.1", attempt.user.c_str(),
                           attempt.password.c_str(), nullptr, listener_port(),
                           nullptr, 0) == nullptr) {
    result = ::mysql_errno(handle);
  }
  ::mysql_close(handle);
  return result;
}

constexpr unsigned er_access_denied_error{1045U};  // ER_ACCESS_DENIED_ERROR

} // namespace

// The same 2 - 6 failing logins (the listener's user name 'replica' or
// another one, a wrong or an empty password, with or without TLS, with or
// without the server public key) are tried against a fresh pull and again
// after a replica has logged in (the listener's authentication cache is
// populated). Like a MySQL server, the listener answers each of them the
// same way both times, and with a wrong password the answer does not
// depend on the user name (before PBS-142 the configured name got an
// immediate "Access denied" from fast authentication, every other name the
// full-authentication request: one connection told whether a user name is
// the configured one). An empty password is refused with
// ER_ACCESS_DENIED_ERROR (1045) right away (before: a full-authentication
// request the client did not expect, CR_MALFORMED_PACKET). The replica's
// account still logs in afterwards and pull keeps running.
BOOST_AUTO_TEST_CASE(ListenerLoginFailureRevealsNoUserNameMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        const bool certificate{tc.draw("listener_certificate", gs::booleans())};
        const auto dir{tls_dir()};
        if (certificate) {
          options.listener_certificate = std::pair{(dir / "server-cert.pem").string(),
                                                   (dir / "server-key.pem").string()};
        }
        const dump_options replica{};
        const auto count{tc.draw("attempts", gs::integers<std::size_t>(
                                                 {.min_value = 2U, .max_value = 6U}))};
        std::vector<login_attempt> attempts;
        for (std::size_t i{0U}; i < count; ++i) {
          login_attempt attempt;
          const auto name{tc.draw("user", gs::sampled_from<std::string>(
                                              {"configured", "configured", "other",
                                               "near miss"}))};
          if (name == "configured") {
            attempt.user = replica.user;
          } else if (name == "near miss") {
            attempt.user = tc.draw("near_miss_user", gs::sampled_from<std::string>(
                                                         {"Replica", "replica2", "replic",
                                                          "REPLICA", "xreplica"}));
          } else {
            attempt.user = tc.draw("other_user", gs::text({.min_size = 1U,
                                                            .max_size = 16U,
                                                            .alphabet = "abcdefghijklmnopqrstuvwxyz0123456789_"})
                                                     .filter([&](const std::string &user) {
                                                       return user != replica.user;
                                                     }));
          }
          attempt.password = tc.draw("empty_password", gs::integers<int>(
                                                           {.min_value = 0, .max_value = 3})) == 0
                                 ? std::string{}
                                 : "wrong-" + replica.password;
          attempt.tls = certificate && tc.draw("tls", gs::booleans());
          attempt.get_public_key = tc.draw("get_public_key", gs::booleans());
          attempts.push_back(attempt);
        }
        pbt::note(tc, "binlog_server: " + describe(options) + "; listener: " +
                          (certificate ? "certificate" : "no certificate"));
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        fetch(tc, *storage);
        const auto events{stored_events_of(tc, *storage)};

        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        const auto run_all{[&](const std::string &state) {
          std::vector<unsigned> results;
          for (const auto &attempt : attempts) {
            results.push_back(try_login(attempt));
            pbt::note(tc, state + ": " + describe(attempt) + " -> error " +
                              std::to_string(results.back()));
          }
          return results;
        }};
        const auto fresh{run_all("fresh")};
        const auto login{run_dump({.port = listener_port(),
                                   .file = events.front().file,
                                   .position = 4U,
                                   .ssl_mode = SSL_MODE_DISABLED})};
        if (!login.connected || !login.error.empty()) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage));
          pull.require_running();
          pbt::infrastructure_error("the replica's own login failed: " + login.error);
        }
        const auto authenticated{run_all("after a replica logged in")};
        const auto again{run_dump({.port = listener_port(),
                                   .file = events.front().file,
                                   .position = 4U,
                                   .ssl_mode = SSL_MODE_DISABLED})};
        pull.require_running();
        pull.stop();

        for (std::size_t i{0U}; i < attempts.size(); ++i) {
          const auto &attempt{attempts[i]};
          pbt::require(fresh[i] != 0U && authenticated[i] != 0U,
                       "a login with a wrong password succeeded: " + describe(attempt));
          if (attempt.password.empty()) {
            pbt::require_equal(fresh[i], er_access_denied_error,
                               "empty password refused with ER_ACCESS_DENIED_ERROR "
                               "(fresh): " + describe(attempt));
            pbt::require_equal(authenticated[i], er_access_denied_error,
                               "empty password refused with ER_ACCESS_DENIED_ERROR "
                               "(after a replica logged in): " + describe(attempt));
            continue;
          }
          pbt::require_equal(authenticated[i], fresh[i],
                             "the answer changed once a replica had logged in: " +
                                 describe(attempt));
          for (std::size_t j{0U}; j < i; ++j) {
            const auto &other{attempts[j]};
            if (other.password.empty() || other.tls != attempt.tls ||
                other.get_public_key != attempt.get_public_key) {
              continue;
            }
            pbt::require_equal(authenticated[i], authenticated[j],
                               "a wrong password is answered differently for '" +
                                   attempt.user + "' and '" + other.user + "'" +
                                   (attempt.tls ? " (TLS)" : " (no TLS)"));
          }
        }
        pbt::require(again.connected && again.error.empty(),
                     "the replica's account cannot log in again after the failed "
                     "logins: " + again.error);
      },
      {.test_cases = 10U, .slow = true});
}

// ---------------------------------------------------------------------------
// D26 - D27: heartbeats after a rotation, GTID sets the storage cannot serve
// ---------------------------------------------------------------------------

// A blocking dump that is caught up at the end of the newest binlog N keeps
// getting a heartbeat about every @source_heartbeat_period when the source
// rotates (FLUSH BINARY LOGS) and then stays quiet, or writes one more
// transaction and stays quiet. The new binlog N+1 can hold only the binlog
// magic for that whole time (its FORMAT_DESCRIPTION / PREVIOUS_GTIDS_LOG
// stay buffered until a transaction is complete and a checkpoint or the next
// rotation writes them), which is when a quiet source most needs heartbeats
// (Hrvoje's ticket 40, PBS-113). From the last event that is not a heartbeat
// until the dump ends (3000 ms idle), at least (idle time) / (period) - 2
// heartbeats (at least 1), each well-formed with a valid CRC32, naming N at
// its end or N+1 (MySQL: the coordinates the replica has reached).
BOOST_AUTO_TEST_CASE(HeartbeatsContinueAfterRotationMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        auto workload{draw_workload(tc, server.info, 4U)};
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);
        fetch(tc, *storage);
        require_storage_matches_server(tc, server.sql, server.info, *storage);
        const auto events{stored_events_of(tc, *storage)};
        const auto &newest{events.back()};
        const auto newest_file{newest.file};
        const auto end_position{newest.offset + newest.bytes.size()};
        const auto period_ms{tc.draw("heartbeat_period_ms",
                                     gs::sampled_from<std::uint64_t>({250U, 500U, 1000U}))};
        const auto after{tc.draw("after_rotation", gs::sampled_from<std::string>(
                                                       {"quiet", "one transaction"}))};
        const auto delay_ms{tc.draw("rotation_after_ms",
                                    gs::sampled_from<std::uint64_t>({300U, 1000U}))};
        pbt::note(tc, "blocking dump from " + newest_file + ":" + std::to_string(end_position) +
                          ", heartbeat period " + std::to_string(period_ms) + " ms; after " +
                          std::to_string(delay_ms) + " ms FLUSH BINARY LOGS, then " + after +
                          "; the dump ends 3000 ms after its last event that is not a "
                          "heartbeat");

        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        wait_until_pull_caught_up(tc, server.sql, pull);
        dump_outcome outcome;
        std::jthread client{[&outcome, &newest_file, end_position, period_ms]() {
          outcome = run_dump({.port = listener_port(),
                              .file = newest_file,
                              .position = end_position,
                              .blocking = true,
                              .heartbeat_period_ns = period_ms * 1000000U,
                              .heartbeat_v2 = true,
                              .idle_window = std::chrono::milliseconds{3000}});
        }};
        wait_ms(delay_ms);
        server.sql.exec("FLUSH BINARY LOGS");
        if (after == "one transaction") {
          apply(server.sql, operation{.kind = op_kind::insert_rows, .count = 1});
        }
        client.join();
        pull.require_running();
        pull.stop();
        pbt::require(outcome.error.empty(), "the dump failed: " + outcome.error);

        std::int64_t last_event_ms{0};
        std::string last_event{"(none)"};
        for (const auto &event : outcome.events) {
          if (!is_heartbeat(event.bytes)) {
            last_event_ms = event.at_ms;
            last_event = describe_event(event.bytes);
          }
        }
        std::vector<const timed_event *> heartbeats;
        std::vector<const timed_event *> idle_heartbeats;
        for (const auto &event : outcome.events) {
          if (is_heartbeat(event.bytes)) {
            heartbeats.push_back(&event);
            if (event.at_ms > last_event_ms) {
              idle_heartbeats.push_back(&event);
            }
          }
        }
        const auto idle_ms{last_event_ms == 0 || outcome.events.empty()
                               ? std::int64_t{3000}
                               : std::max<std::int64_t>(
                                     3000, (idle_heartbeats.empty()
                                                ? last_event_ms
                                                : idle_heartbeats.back()->at_ms) -
                                               last_event_ms)};
        pbt::note(tc, std::to_string(outcome.events.size() - heartbeats.size()) +
                          " event(s), the last " + last_event + "; " +
                          std::to_string(heartbeats.size()) + " heartbeat(s), " +
                          std::to_string(idle_heartbeats.size()) + " after the last event");
        const auto storage_after{list(tc, *storage)};
        std::string next_file;
        std::uint64_t next_size{0U};
        std::uint64_t newest_size{0U};
        for (const auto &item : storage_after.at("result").as_array()) {
          const std::string name{item.at("name").as_string()};
          const auto size{storage->plaintext(name).size()};
          if (name == newest_file) {
            newest_size = size;
          } else if (sequence_of(name) == sequence_of(newest_file) + 1U) {
            next_file = name;
            next_size = size;
          }
        }
        const auto minimum{std::max<std::int64_t>(
            1, idle_ms / static_cast<std::int64_t>(period_ms) - 2)};
        if (static_cast<std::int64_t>(idle_heartbeats.size()) < minimum) {
          pbt::note(tc, "storage after the dump: " + listed_text(tc, *storage));
          pbt::note(tc, "binlog_server log:" + log_tail(*storage));
        }
        pbt::require(static_cast<std::int64_t>(idle_heartbeats.size()) >= minimum,
                     "heartbeats in " + std::to_string(idle_ms) +
                         " ms idle after the rotation with a " + std::to_string(period_ms) +
                         " ms period: " + std::to_string(idle_heartbeats.size()));
        for (std::size_t i{0U}; i < heartbeats.size(); ++i) {
          const auto content{decode_heartbeat(heartbeats[i]->bytes)};
          pbt::require(content.problem.empty(),
                       "heartbeat " + std::to_string(i) + ": " + content.problem);
          if (content.file == newest_file) {
            pbt::require(content.position == end_position || content.position == newest_size,
                         "heartbeat " + std::to_string(i) + " names " + content.file + ":" +
                             std::to_string(content.position) + ", the end of " +
                             newest_file + " is " + std::to_string(newest_size));
          } else {
            pbt::require(!next_file.empty() && content.file == next_file &&
                             content.position >= 4U && content.position <= next_size,
                         "heartbeat " + std::to_string(i) + " names " + content.file + ":" +
                             std::to_string(content.position) + ", not a position the dump "
                             "reached (" + newest_file + " or " + next_file + ")");
          }
        }
      },
      {.test_cases = 20U, .slow = true});
}

namespace {

// a dump that the server refused (MySQL: error 1236, "Got fatal error 1236
// from source when reading data from binary log: ..."); a dropped
// connection or another error is not a refusal
bool refused(const dump_outcome &outcome) { return outcome.error_number == 1236U; }

std::string describe_outcome(const dump_outcome &outcome, const gtids::gtid_set &received) {
  if (!outcome.error.empty()) {
    return "error " + std::to_string(outcome.error_number) + ": " + outcome.error;
  }
  return "served transactions '" + received.str() + "'";
}

// the GTIDs of the transactions a dump sent
gtids::gtid_set received_gtids(const dump_outcome &outcome) {
  gtids::gtid_set result;
  for (const auto &event : outcome.events) {
    if (const auto gtid{transaction_gtid(event.bytes)}; gtid) {
      result += *gtid;
    }
  }
  return result;
}

} // namespace

namespace {

// The source and the storage hold the same binlogs; both purged the same
// ones (PURGE BINARY LOGS TO on the source, purge_binlogs on the storage).
// The same GTID dump (COM_BINLOG_DUMP_GTID, non-blocking) goes to the MySQL
// source and to the listener. 'sets': "servable" (the client sets MySQL
// serves), "missing purged" or "ahead of the source" (ones it refuses).
void gtid_dump_matches_source(hegel::TestCase &tc, const std::string &sets) {
      server_session server;
      start_case(tc, server);
      auto options{draw_options(tc, true)};
      // rewrite mode (GTID mode) rotates by size, not where the source does:
      // with 1K files and each source binlog ending with a 5000-byte row, a
      // stored binlog ends where a source binlog's transactions end, so both
      // can purge the same transactions
      options.rewrite_file_size = "1K";
      pbt::note(tc, "binlog_server: " + describe(options));
      const auto storage{make_storage(options)};
      const auto binlogs{tc.draw("binlogs", gs::integers<std::size_t>({.min_value = 2U,
                                                                       .max_value = 4U}))};
      for (std::size_t i{0U}; i < binlogs; ++i) {
        pbt::note(tc, "workload in binlog " + std::to_string(i + 1U) + ":");
        std::vector<operation> workload{operation{.kind = op_kind::large_row, .size = 5000U}};
        if (i + 1U < binlogs) {
          workload.push_back(operation{.kind = op_kind::flush});
        }
        apply_all(tc, server.sql, workload);
      }
      fetch(tc, *storage);
      require_storage_matches_server(tc, server.sql, server.info, *storage);
      const auto events{stored_events_of(tc, *storage)};
      const auto transactions{transactions_of(events)};
      const auto names{listed_names(tc, *storage)};
      pbt::require(names.size() >= 2U, "the storage holds fewer than 2 binlogs");

      // the first 'purge' binlogs: PURGE BINARY LOGS TO keeps the binlog it
      // names, purge_binlogs removes it too (README)
      const auto purge{tc.draw(
          "purged_binlogs",
          gs::integers<std::size_t>({.min_value = sets == "missing purged" ? 1U : 0U,
                                     .max_value = names.size() - 1U}))};
      if (purge != 0U) {
        const auto &last_purged{names[purge - 1U]};
        // the source binlog that starts where stored binlog names[purge]
        // starts (the same previous GTIDs; the first one of several, e.g.
        // after a size rotation that left an empty binlog)
        gtids::gtid_set stored_previous;
        const auto listing_for_purge{list(tc, *storage)};
        for (const auto &item : listing_for_purge.at("result").as_array()) {
          if (std::string{item.at("name").as_string()} == names[purge]) {
            stored_previous = gtids::gtid_set{std::string_view{item.at("previous_gtids").as_string()}};
          }
        }
        std::string target;
        for (const auto &binlog : server_binlogs(server.sql)) {
          if (server_previous_gtids(server.sql, binlog.name) == stored_previous) {
            target = binlog.name;
            break;
          }
        }
        pbt::require(!target.empty(), "oracle: a source binlog starts where stored " +
                                          names[purge] + " starts ('" + stored_previous.str() +
                                          "')");
        pbt::note(tc, "PURGE BINARY LOGS TO '" + target + "' on the source, purge_binlogs " +
                          last_purged + " on the storage");
        server.sql.exec("PURGE BINARY LOGS TO '" + target + "'");
        const auto purged{run({"purge_binlogs", storage->config_path, last_purged})};
        pbt::require(purged.exit_code == 0 && !purged.signaled,
                     "purge_binlogs failed (" + purged.describe() + "): " + purged.output);
      }
      const auto is_purged{[&](const stored_transaction &transaction) {
        if (transaction.events.empty()) {
          return false;
        }
        const auto &file{transaction.events.front()->file};
        return std::find(names.begin(), names.begin() + static_cast<std::ptrdiff_t>(purge),
                         file) != names.begin() + static_cast<std::ptrdiff_t>(purge);
      }};
      const gtids::gtid_set source_purged{
          strip_spaces(server.sql.scalar("SELECT @@GLOBAL.gtid_purged"))};
      const gtids::gtid_set source_executed{server_executed(server.sql)};
      pbt::note(tc, "source gtid_purged '" + source_purged.str() + "', gtid_executed '" +
                        source_executed.str() + "'");

      // the purged binlogs may hold no transaction (a rotation by
      // max_binlog_size right before FLUSH BINARY LOGS)
      tc.assume(sets != "missing purged" || !source_purged.is_empty());
      const auto kind{sets == "servable"
                          ? tc.draw("client_set", gs::sampled_from<std::string>(
                                                      {"servable", "ahead in another UUID"}))
                          : sets};
      gtids::gtid_set client;
      bool dropped{false};
      for (const auto &transaction : transactions) {
        if (!transaction.gtid) {
          continue;
        }
        const bool purged_one{is_purged(transaction)};
        bool include{purged_one ? true : tc.draw("has_transaction", gs::booleans())};
        if (purged_one && kind == "missing purged") {
          include = tc.draw("has_purged_transaction", gs::booleans());
          dropped = dropped || !include;
        }
        if (include) {
          client += *transaction.gtid;
        }
      }
      // (start_case resets gtid_purged: the purged transactions are the
      // ones of the purged binlogs)
      if (kind != "missing purged") {
        client += source_purged;
      } else {
        if (!dropped) {
          // drop one purged transaction
          for (const auto &transaction : transactions) {
            if (transaction.gtid && is_purged(transaction)) {
              client = client - *transaction.gtid;
              break;
            }
          }
        }
      }
      if (kind == "ahead of the source") {
        const auto count{tc.draw("extra_gtids", gs::integers<std::size_t>({.min_value = 1U,
                                                                           .max_value = 3U}))};
        const auto uuid{server.sql.scalar("SELECT @@GLOBAL.server_uuid")};
        client += gtids::gtid_set{uuid + ":1000000-" + std::to_string(1000000U + count - 1U)};
      } else if (kind == "ahead in another UUID") {
        client += gtids::gtid_set{std::string{"5a5a5a5a-0000-0000-0000-000000000bad:1-3"}};
      }
      pbt::note(tc, "client GTID set (" + kind + "): '" + client.str() + "'");

      const auto source_settings{settings()};
      const auto from_source{run_dump({.port = static_cast<std::uint16_t>(source_settings.port),
                                       .gtids = client,
                                       .user = source_settings.user,
                                       .password = source_settings.password})};
      const auto source_gtids{received_gtids(from_source)};
      pbt::note(tc, "MySQL source: " + describe_outcome(from_source, source_gtids));
      // the test's own premise: MySQL refuses the unservable sets
      pbt::require(from_source.error.empty() || refused(from_source),
                   "the dump from the MySQL source failed: " + from_source.error);
      pbt::require(refused(from_source) == (kind == "missing purged" ||
                                            kind == "ahead of the source"),
                   "test premise: MySQL refuses exactly the 'missing purged' and "
                   "'ahead of the source' sets");

      pull_process pull{tc, *storage};
      pull.wait_until_listening();
      const auto from_listener{run_dump({.port = listener_port(), .gtids = client})};
      pull.require_running();
      pull.stop();
      const auto listener_gtids{received_gtids(from_listener)};
      pbt::note(tc, "listener: " + describe_outcome(from_listener, listener_gtids));
      if (refused(from_source)) {
        pbt::require(!from_listener.connected || !from_listener.error.empty(),
                     "the listener served a GTID set the MySQL source refuses (" + kind +
                         ")");
        pbt::require(refused(from_listener),
                     "the listener refused the GTID set without error 1236: " +
                         from_listener.error);
        pbt::require(listener_gtids.is_empty(),
                     "the listener sent transactions before refusing the GTID set");
        return;
      }
      if (!from_listener.error.empty()) {
        pbt::note(tc, "binlog_server log:" + log_tail(*storage));
      }
      pbt::require(from_listener.error.empty(),
                   "the listener failed a GTID set MySQL serves: " + from_listener.error);
      if (listener_gtids != source_gtids) {
        pbt::note(tc, "storage: " + listed_text(tc, *storage));
        pbt::note(tc, "binlog_server log:" + log_tail(*storage, 40U));
      }
      pbt::require(listener_gtids == source_gtids,
                   "the listener sent transactions '" + listener_gtids.str() +
                       "', the MySQL source '" + source_gtids.str() + "'");
}

} // namespace

// A GTID dump from the listener sends the transactions a dump with the same
// GTID set from the MySQL source sends, after both purged binlogs. The
// client's set has every purged transaction and any subset of the others,
// possibly also GTIDs of a UUID the source does not know (MySQL accepts
// them).
BOOST_AUTO_TEST_CASE(GtidDumpAfterPurgeMatchesMySQL) {
  pbt::check([](hegel::TestCase &tc) { gtid_dump_matches_source(tc, "servable"); },
             {.test_cases = 30U, .slow = true});
}

// A GTID dump whose set lacks a transaction of a purged binlog is refused
// as by the MySQL source: error 1236 (ER_SOURCE_HAS_PURGED_REQUIRED_GTIDS),
// no transaction. Hrvoje's ticket 20 (PBS-120), the open part;
// sender_context::get_event() has the check as a TODO ("Case B").
BOOST_AUTO_TEST_CASE(GtidDumpMissingPurgedIsRefusedMySQL) {
  pbt::check([](hegel::TestCase &tc) { gtid_dump_matches_source(tc, "missing purged"); },
             {.test_cases = 10U, .slow = true});
}

// A GTID dump whose set has GTIDs of the source's server_uuid that the
// source never executed is refused as by the MySQL source: error 1236
// (ER_REPLICA_HAS_MORE_GTIDS_THAN_SOURCE), no transaction. The storage is
// caught up with the source. sender_context::get_event() has the check as
// a TODO ("Case A").
BOOST_AUTO_TEST_CASE(GtidDumpAheadOfSourceIsRefusedMySQL) {
  pbt::check([](hegel::TestCase &tc) { gtid_dump_matches_source(tc, "ahead of the source"); },
             {.test_cases = 10U, .slow = true});
}

// ---------------------------------------------------------------------------
// D28 - D29: clients before the first pull, stopping pull with an idle source
// ---------------------------------------------------------------------------

namespace {

// A client of the listener that connects while the storage is still empty
// (pull has just started and has not stored anything from the source yet)
// is served like one that connects later (PBS-91): a blocking dump waits
// and then receives the stored events from the requested point on, byte
// for byte; a non-blocking dump ends normally (EOF), without an error. The
// request names no binlog (position 4), the first binlog at position 4
// (Hrvoje's ticket 38, PBS-91 regression since c31c880), or the first
// binlog at an event boundary after its FORMAT_DESCRIPTION (ticket 26,
// PBS-96). The source already holds the transactions; pull's connection to
// it goes through a proxy that is down until the client waits.
void client_before_first_pull(hegel::TestCase &tc, bool from_position) {
      server_session server;
      start_case(tc, server);
      // position mode only: the dump names the server's first binlog and its
      // event positions, which rewrite mode (GTID mode) does not keep
      auto options{draw_options(tc, false)};
      const auto proxy{make_mysql_proxy()};
      options.mysql_port = proxy->port();
      pbt::note(tc, "binlog_server: " + describe(options));
      const auto storage{make_storage(options)};
      pbt::note(tc, "workload:");
      auto workload{draw_workload(tc, server.info, 4U)};
      std::erase_if(workload, [](const operation &op) { return op.kind == op_kind::flush; });
      workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
      apply_all(tc, server.sql, workload);
      const auto first{server_binlogs(server.sql).front().name};
      // event start positions in the first binlog after its
      // FORMAT_DESCRIPTION (SHOW BINLOG EVENTS: Pos)
      std::vector<std::uint64_t> positions;
      for (const auto &event : server.sql.query("SHOW BINLOG EVENTS IN '" + first + "'")) {
        if (event.size() > 1U && event[1]) {
          const auto position{std::stoull(*event[1])};
          if (position > 4U) {
            positions.push_back(position);
          }
        }
      }
      const auto request{from_position
                             ? std::string{"first binlog at an event"}
                             : tc.draw("request", gs::sampled_from<std::string>(
                                                      {"no binlog name", "first binlog at 4"}))};
      const auto pick{tc.draw("event_pick", gs::integers<std::size_t>({.max_value = 999U}))};
      const bool blocking{tc.draw("blocking", gs::booleans())};
      std::string file;
      std::uint64_t position{4U};
      if (request != "no binlog name") {
        file = first;
      }
      if (request == "first binlog at an event" && !positions.empty()) {
        position = positions[pick * positions.size() / 1000U];
      }
      pbt::note(tc, std::string{blocking ? "blocking" : "non-blocking"} + " dump of '" +
                        file + "' at " + std::to_string(position) +
                        " while the storage is empty");

      proxy->set_down(true);
      pull_process pull{tc, *storage};
      pull.wait_until_listening();
      wait_ms(300U);
      pbt::require(listed_names(tc, *storage).empty(),
                   "test premise: the storage is empty while pull cannot reach the source");
      dump_outcome outcome;
      std::jthread client{[&outcome, &file, position, blocking]() {
        outcome = run_dump({.port = listener_port(),
                            .file = file,
                            .position = position,
                            .blocking = blocking,
                            .idle_window = std::chrono::milliseconds{6000}});
      }};
      wait_ms(1000U);
      pbt::note(tc, "the source becomes reachable for pull");
      proxy->set_down(false);
      // rotate, so that the first binlog is stored also without
      // checkpointing
      apply_all(tc, server.sql, {operation{.kind = op_kind::flush},
                                 operation{.kind = op_kind::insert_rows, .count = 1}});
      client.join();
      pull.require_running();
      pull.stop();
      if (!outcome.error.empty()) {
        pbt::note(tc, "binlog_server log:" + log_tail(*storage, 40U));
      }
      pbt::require(outcome.error.empty(),
                   "a dump that connected while the storage was empty failed: " +
                       outcome.error);
      std::vector<const std::string *> received;
      for (const auto &event : outcome.events) {
        if (!is_generated(event.bytes)) {
          received.push_back(&event.bytes);
        }
      }
      if (!blocking) {
        pbt::require_equal(received.size(), std::size_t{0U},
                           "stored events a non-blocking dump of an empty storage received");
        return;
      }
      const auto stored{stored_events_of(tc, *storage)};
      std::size_t start{0U};
      if (!file.empty()) {
        while (start < stored.size() &&
               !at_or_after({stored[start].file, stored[start].offset}, {file, position})) {
          ++start;
        }
      }
      std::size_t required{0U};
      for (auto i{start}; i < stored.size(); ++i) {
        if (stored[i].file == first) {
          ++required;
        }
      }
      pbt::note(tc, std::to_string(received.size()) + " stored event(s) received, " +
                        std::to_string(required) + " stored in " + first +
                        " from the start point");
      pbt::require(received.size() <= stored.size() - start,
                   "the dump received more events than are stored from its start point");
      for (std::size_t i{0U}; i < received.size(); ++i) {
        const auto &want{stored[start + i]};
        if (!same_event(want.bytes, *received[i])) {
          pbt::note(tc, "event " + std::to_string(i) + ": expected the stored " + want.file +
                            ":" + std::to_string(want.offset) + " (" +
                            describe_event(want.bytes) + "), received " +
                            describe_event(*received[i]));
          pbt::fail("the dump received an event that differs from the stored one");
        }
      }
      pbt::require(received.size() >= required,
                   "the dump did not receive the events of " + first +
                       " from its start point once they were stored");
}

} // namespace

// no binlog name / the first binlog at position 4 (ticket 38)
BOOST_AUTO_TEST_CASE(ClientBeforeFirstPullIsServedMySQL) {
  pbt::check([](hegel::TestCase &tc) { client_before_first_pull(tc, false); },
             {.test_cases = 20U, .slow = true});
}

// the first binlog at an event boundary after its FORMAT_DESCRIPTION
// (ticket 26)
BOOST_AUTO_TEST_CASE(ClientBeforeFirstPullFromPositionIsServedMySQL) {
  pbt::check([](hegel::TestCase &tc) { client_before_first_pull(tc, true); },
             {.test_cases = 20U, .slow = true});
}

// pull stops promptly after SIGTERM also while the source is idle and its
// connection.read_timeout is long: within 4 s, exit code 0, and the storage
// then matches the server. A blocking dump client may be connected to the
// listener. (Hrvoje's ticket 43, PBS-116: pull waits in the blocking read
// from the source until read_timeout.)
BOOST_AUTO_TEST_CASE(PullStopsPromptlyWithIdleSourceMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        options.read_timeout =
            tc.draw("read_timeout", gs::sampled_from<unsigned>({10U, 30U}));
        pbt::note(tc, "binlog_server: " + describe(options) + ", read_timeout " +
                          std::to_string(*options.read_timeout) + " s");
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        auto workload{draw_workload(tc, server.info, 3U)};
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);
        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        wait_until_pull_caught_up(tc, server.sql, pull);
        const bool with_client{tc.draw("blocking_client", gs::booleans())};
        dump_outcome outcome;
        std::jthread client;
        if (with_client) {
          client = std::jthread{[&outcome]() {
            outcome = run_dump({.port = listener_port(),
                                .blocking = true,
                                .idle_window = std::chrono::milliseconds{120000}});
          }};
        }
        const auto idle_ms{tc.draw("idle_ms", gs::sampled_from<std::uint64_t>({500U, 2000U}))};
        pbt::note(tc, std::string{with_client ? "a blocking dump client connected; " : ""} +
                          "source idle for " + std::to_string(idle_ms) + " ms, then SIGTERM");
        wait_ms(idle_ms);
        const auto signalled{steady_ms()};
        pull.send_term();
        const auto exited{pull.wait_for_exit(std::chrono::seconds{90})};
        const auto stop_ms{steady_ms() - signalled};
        std::int64_t client_ms{0};
        if (with_client) {
          client.join();
          client_ms = steady_ms() - signalled;
        }
        pbt::note(tc, "pull stopped " + std::to_string(stop_ms) + " ms after SIGTERM" +
                          (with_client ? ", the client's connection ended after " +
                                             std::to_string(client_ms) + " ms"
                                       : std::string{}));
        pbt::require(exited.has_value(), "pull did not stop within 90 s of SIGTERM");
        if (exited->signaled || exited->exit_code != 0) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage));
        }
        pbt::require(!exited->signaled && exited->exit_code == 0,
                     "pull stopped by SIGTERM with " + exited->describe());
        pbt::require(stop_ms <= 4000,
                     "pull took " + std::to_string(stop_ms) +
                         " ms to stop after SIGTERM with an idle source (read_timeout " +
                         std::to_string(*options.read_timeout) + " s)");
        fetch(tc, *storage);
        require_storage_matches_server(tc, server.sql, server.info, *storage);
      },
      {.test_cases = 10U, .slow = true});
}

// ---------------------------------------------------------------------------
// D31: what the S3 backend uploads with checkpointing
// ---------------------------------------------------------------------------

// fetch into an S3 storage uploads every byte of a binlog a bounded number
// of times, whatever the checkpoint settings: the bytes sent to S3 (through
// a proxy that counts them) stay within 3 x the stored binlog bytes plus
// 16 KiB per possible flush (one per transaction, plus the binlog's
// creation and close: HTTP headers, the metadata and index objects). One
// binlog (max_binlog_size 1 GiB) of 20 - 50 transactions of 4 - 16 KB. With
// a checkpoint after every transaction, uploading the whole binlog object
// again at each checkpoint (Hrvoje's ticket 17, PBS-82) grows with the
// square of the binlog size. The storage matches the server either way.
BOOST_AUTO_TEST_CASE(S3UploadVolumeIsLinearMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        if (!s3_available()) {
          pbt::infrastructure_error("S3 endpoint not configured (PBT_S3_ENDPOINT)");
        }
        server_session server;
        start_case(tc, server);
        server.sql.exec("SET GLOBAL max_binlog_size = 1073741824");
        auto options{draw_options(tc)};
        options.checkpoint_interval.reset();
        const auto checkpoint{tc.draw("checkpoint", gs::sampled_from<std::string>(
                                                        {"none", "1", "4K", "16K", "64K"}))};
        if (checkpoint == "none") {
          options.checkpoint_size.reset();
        } else {
          options.checkpoint_size = checkpoint;
        }
        const auto proxy{make_s3_proxy()};
        options.s3 = true;
        options.s3_port = proxy->port();
        pbt::note(tc, "binlog_server: " + describe(options) + " (max_binlog_size 1 GiB)");
        const auto storage{make_storage(options)};
        const auto transactions{tc.draw("transactions", gs::integers<std::size_t>(
                                                            {.min_value = 20U, .max_value = 50U}))};
        const auto row_size{tc.draw("row_size", gs::sampled_from<std::size_t>({4000U, 8000U, 16000U}))};
        pbt::note(tc, std::to_string(transactions) + " transactions of a " +
                          std::to_string(row_size) + " byte row");
        for (std::size_t i{0U}; i < transactions; ++i) {
          apply(server.sql, operation{.kind = op_kind::large_row, .size = row_size});
        }
        const auto before_bytes{proxy->bytes_to_upstream()};
        const auto before_puts{proxy->put_requests()};
        fetch(tc, *storage);
        const auto uploaded{proxy->bytes_to_upstream() - before_bytes};
        const auto puts{proxy->put_requests() - before_puts};
        require_storage_matches_server(tc, server.sql, server.info, *storage);
        std::uint64_t stored{0U};
        std::size_t binlogs{0U};
        const auto listing{list(tc, *storage)};
        for (const auto &item : listing.at("result").as_array()) {
          stored += item.at("size").to_number<std::uint64_t>();
          ++binlogs;
        }
        const auto bound{3U * stored + 16384U * (transactions + 2U * binlogs + 2U)};
        pbt::note(tc, "stored " + std::to_string(stored) + " byte(s) in " +
                          std::to_string(binlogs) + " binlog(s); uploaded " +
                          std::to_string(uploaded) + " byte(s) in " + std::to_string(puts) +
                          " PUT request(s) (" +
                          std::to_string(stored == 0U ? 0U : uploaded / stored) +
                          " x the binlog bytes); bound " + std::to_string(bound));
        pbt::require(uploaded <= bound,
                     "fetch uploaded " + std::to_string(uploaded) + " bytes to S3 for " +
                         std::to_string(stored) + " stored binlog bytes (checkpoint_size " +
                         checkpoint + ")");
      },
      {.test_cases = 15U, .slow = true});
}

// ---------------------------------------------------------------------------
// D32: read-only commands leave the storage unchanged
// ---------------------------------------------------------------------------

namespace {

// every object of the storage with its content (filesystem: the vault
// directory, recursively; S3: the objects under the storage's prefix)
std::map<std::string, std::string> storage_snapshot(const pbs_storage &storage) {
  std::map<std::string, std::string> result;
  if (!storage.s3) {
    for (const auto &entry : fs::recursive_directory_iterator{storage.vault()}) {
      if (entry.is_regular_file()) {
        result[fs::relative(entry.path(), storage.vault()).generic_string()] =
            read_file(entry.path());
      }
    }
    return result;
  }
  const auto listing{storage_objects_text(storage)};
  std::size_t start{0U};
  while (start < listing.size()) {
    const auto end{listing.find(' ', start)};
    const auto item{listing.substr(start, end == std::string::npos ? std::string::npos
                                                                    : end - start)};
    start = end == std::string::npos ? listing.size() : end + 1U;
    const auto open{item.rfind('(')};
    if (item.empty() || item.front() == '(' || open == std::string::npos) {
      continue;
    }
    const auto name{item.substr(0U, open)};
    result[name] = storage.stored(name);
  }
  return result;
}

std::string snapshot_difference(const std::map<std::string, std::string> &before,
                                const std::map<std::string, std::string> &after) {
  std::string result;
  for (const auto &[name, content] : before) {
    const auto it{after.find(name)};
    if (it == after.end()) {
      result += "'" + name + "' removed; ";
    } else if (it->second != content) {
      result += "'" + name + "' changed (" + std::to_string(content.size()) + " -> " +
                std::to_string(it->second.size()) + " bytes); ";
    }
  }
  for (const auto &[name, content] : after) {
    if (!before.contains(name)) {
      result += "'" + name + "' added (" + std::to_string(content.size()) + " bytes); ";
    }
  }
  return result;
}

} // namespace

// list, search_by_timestamp and search_by_gtid_set open the storage only to
// read it (querying_only mode): whatever they answer, and also with a
// configuration that differs from the writer's in ways a query does not
// need (encryption added, or another data cipher, other checkpoint
// settings, another log level), every object of the storage stays
// byte-identical. Hrvoje's ticket 28: a query with encryption added to the
// configuration rewrites metadata.json. The commands may fail (e.g. a
// configuration without the KEK of an encrypted storage), but not crash.
BOOST_AUTO_TEST_CASE(ReadOnlyCommandsLeaveStorageUnchangedMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        options.s3 = s3_available() && tc.draw("s3", gs::booleans());
        pbt::note(tc, "binlog_server: " + describe(options) +
                          (options.s3 ? ", S3 storage" : ""));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        auto workload{draw_workload(tc, server.info, 6U)};
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);
        fetch(tc, *storage);

        // the query configuration
        auto config{json::parse(read_file(storage->config_path)).as_object()};
        // (no reference into 'config': inserting a key may move its members)
        const auto storage_section{[&config]() -> json::object & {
          return config["storage"].as_object();
        }};
        const auto change{tc.draw("config_change", gs::sampled_from<std::string>(
                                                       {"same", "encryption", "checkpoints",
                                                        "log level"}))};
        std::unique_ptr<pbs_storage> other;  // owns the other keyring file
        std::string described{change};
        if (change == "encryption") {
          auto other_options{options};
          other_options.s3 = false;
          other_options.encryption = pbs_options::encryption_options{
              "AES-256-GCM", std::string(64U, 'c'),
              tc.draw("query_data_cipher", gs::sampled_from<std::string>(
                                               {"AES-128-CTR", "AES-256-CTR"}))};
          other = make_storage(other_options);
          const auto other_config{json::parse(read_file(other->config_path)).as_object()};
          if (options.encryption && tc.draw("keep_kek", gs::booleans())) {
            // the storage's KEK, another data cipher
            storage_section()["encryption"].as_object()["cipher"] =
                other_options.encryption->data_cipher;
            described = "data cipher " + other_options.encryption->data_cipher;
          } else {
            config["keyring"] = other_config.at("keyring");
            storage_section()["encryption"] =
                other_config.at("storage").as_object().at("encryption");
            described = options.encryption ? "another KEK (the storage's is missing)"
                                           : "encryption added";
          }
        } else if (change == "checkpoints") {
          storage_section()["checkpoint_size"] = "1";
          storage_section()["checkpoint_interval"] = "1s";
        } else if (change == "log level") {
          config["logger"].as_object()["level"] = "trace";
        }
        const auto query_config{(storage->directory.path() / "query-config.json").string()};
        std::ofstream{query_config} << json::serialize(config);

        std::vector<std::vector<std::string>> commands;
        const auto count{tc.draw("commands", gs::integers<std::size_t>({.min_value = 1U,
                                                                        .max_value = 4U}))};
        for (std::size_t i{0U}; i < count; ++i) {
          const auto command{tc.draw("command", gs::sampled_from<std::string>(
                                                    {"list", "search_by_timestamp",
                                                     "search_by_gtid_set"}))};
          if (command == "list") {
            commands.push_back({"list", query_config});
          } else if (command == "search_by_timestamp") {
            const auto when{tc.draw("timestamp", gs::sampled_from<std::string>(
                                                     {"2000-01-01T00:00:00",
                                                      "2099-01-01T00:00:00"}))};
            commands.push_back({"search_by_timestamp", query_config, when});
          } else {
            commands.push_back({"search_by_gtid_set", query_config,
                                server_executed(server.sql).str()});
          }
        }
        const auto before{storage_snapshot(*storage)};
        pbt::note(tc, "query configuration: " + described);
        for (const auto &command : commands) {
          const auto result{run(command)};
          pbt::note(tc, command.front() + ": " + result.describe() + ", " +
                            result.output.substr(0U, 200U));
          pbt::require(!result.signaled, command.front() + " crashed (" + result.describe() + ")");
        }
        const auto after{storage_snapshot(*storage)};
        const auto difference{snapshot_difference(before, after)};
        pbt::require(difference.empty(),
                     "a read-only command changed the storage: " + difference);
      },
      {.test_cases = 30U, .slow = true});
}

// D92: upstream PBS-100 (Hrvoje's ticket 28; on the 0.5 branch since
// f057bdb, not yet on main). A storage written without encryption (file or
// S3, position or GTID mode) is queried by 1 - 3 of list /
// search_by_timestamp / search_by_gtid_set with the same configuration plus
// a keyring and a storage.encryption section: every object stays
// byte-identical (querying_only mode never changes the storage, the format
// recorded in metadata.json is kept). The next fetch with that configuration
// (after 1 - 2 more transactions, with or without FLUSH BINARY LOGS on the
// source) succeeds and records the encryption format ("generic") in
// metadata.json; every binlog it created carries encryption envelopes in its
// <binlog>.json; no binlog stored before is lost; a list with the
// encryption configuration then leaves the storage unchanged. (The plaintext
// tail appended to the binlog open for append in position mode is PBT-101,
// D90: not checked here.)
BOOST_AUTO_TEST_CASE(QueriesKeepPlainStorageUntilEncryptedFetchMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        options.encryption.reset();
        options.s3 = s3_available() && tc.draw("s3", gs::booleans());
        pbt::note(tc, "binlog_server (no encryption): " + describe(options) +
                          (options.s3 ? ", S3 storage" : ""));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        auto workload{draw_workload(tc, server.info, 4U)};
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);
        fetch(tc, *storage);
        std::set<std::string> stored_before;
        const auto first_listing{list(tc, *storage)};
        for (const auto &item : first_listing.at("result").as_array()) {
          stored_before.emplace(item.at("name").as_string());
        }

        // the writer's configuration plus a keyring and storage.encryption
        auto encrypted_options{options};
        encrypted_options.s3 = false;
        encrypted_options.encryption = pbs_options::encryption_options{
            tc.draw("kek_cipher",
                    gs::sampled_from<std::string>({"AES-256-GCM", "AES-128-ECB"})),
            "", tc.draw("data_cipher",
                        gs::sampled_from<std::string>({"AES-128-CTR", "AES-256-CTR"}))};
        encrypted_options.encryption->kek_hex = std::string(
            encrypted_options.encryption->kek_cipher.find("-128-") != std::string::npos
                ? 32U
                : 64U,
            'd');
        const auto other{make_storage(encrypted_options)};  // owns the keyring file
        auto config{json::parse(read_file(storage->config_path)).as_object()};
        const auto other_config{json::parse(read_file(other->config_path)).as_object()};
        config["keyring"] = other_config.at("keyring");
        config["storage"].as_object()["encryption"] =
            other_config.at("storage").as_object().at("encryption");
        const auto encrypted_config{
            (storage->directory.path() / "encrypted-config.json").string()};
        std::ofstream{encrypted_config} << json::serialize(config);
        pbt::note(tc, "encryption added to the configuration: KEK " +
                          encrypted_options.encryption->kek_cipher + ", data " +
                          encrypted_options.encryption->data_cipher);

        const auto before{storage_snapshot(*storage)};
        const auto count{tc.draw("commands", gs::integers<std::size_t>({.min_value = 1U,
                                                                        .max_value = 3U}))};
        for (std::size_t i{0U}; i < count; ++i) {
          const auto command{tc.draw("command", gs::sampled_from<std::string>(
                                                    {"list", "search_by_timestamp",
                                                     "search_by_gtid_set"}))};
          std::vector<std::string> arguments{command, encrypted_config};
          if (command == "search_by_timestamp") {
            arguments.emplace_back("2099-01-01T00:00:00");
          } else if (command == "search_by_gtid_set") {
            arguments.push_back(server_executed(server.sql).str());
          }
          const auto result{run(arguments)};
          pbt::note(tc, command + ": " + result.describe() + ", " +
                            result.output.substr(0U, 200U));
          pbt::require(!result.signaled, command + " crashed (" + result.describe() + ")");
        }
        const auto queried{snapshot_difference(before, storage_snapshot(*storage))};
        pbt::require(queried.empty(),
                     "a query with encryption added to the configuration changed the "
                     "plain storage: " +
                         queried);

        // the next fetch with the encryption configuration records the format
        std::vector<operation> more;
        if (tc.draw("flush_before_fetch", gs::booleans())) {
          more.push_back(operation{.kind = op_kind::flush});
        }
        more.push_back(operation{
            .kind = op_kind::insert_rows,
            .count = tc.draw("rows", gs::integers<int>({.min_value = 1, .max_value = 2}))});
        pbt::note(tc, "then on the source:");
        apply_all(tc, server.sql, more);
        const auto fetched{run({"fetch", encrypted_config})};
        pbt::note(tc, "fetch with the encryption configuration: " + fetched.describe());
        if (fetched.signaled || fetched.exit_code != 0) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage));
        }
        pbt::require(!fetched.signaled && fetched.exit_code == 0,
                     "fetch with encryption added to the configuration failed (" +
                         fetched.describe() + ")");
        const auto metadata{storage->stored("metadata.json")};
        pbt::note(tc, "metadata.json: " + metadata);
        pbt::require(metadata.find("generic") != std::string::npos,
                     "the fetch with encryption configured did not record the encryption "
                     "format in metadata.json");
        const auto listed{run({"list", encrypted_config})};
        pbt::require(!listed.signaled && listed.exit_code == 0,
                     "list with the encryption configuration failed (" + listed.describe() +
                         "): " + listed.output);
        std::set<std::string> stored_after;
        const auto second_listing{json::parse(listed.output)};
        for (const auto &item : second_listing.as_object().at("result").as_array()) {
          stored_after.emplace(item.at("name").as_string());
        }
        for (const auto &name : stored_before) {
          pbt::require(stored_after.contains(name),
                       "binlog " + name + " is no longer listed after the fetch with "
                                          "encryption configured");
        }
        for (const auto &name : stored_after) {
          if (stored_before.contains(name)) {
            continue;
          }
          const auto binlog_metadata{storage->stored(name + ".json")};
          pbt::require(binlog_metadata.find("file_key_envelope") != std::string::npos,
                       "binlog " + name + ", created by the fetch with encryption "
                                          "configured, has no encryption envelope in " +
                           name + ".json: " + binlog_metadata.substr(0U, 200U));
        }
        const auto fetched_state{storage_snapshot(*storage)};
        const auto relisted{run({"list", encrypted_config})};
        pbt::require(!relisted.signaled, "list crashed (" + relisted.describe() + ")");
        const auto after_list{snapshot_difference(fetched_state, storage_snapshot(*storage))};
        pbt::require(after_list.empty(),
                     "a list after the encrypted fetch changed the storage: " + after_list);
      },
      {.test_cases = 20U, .slow = true});
}

// ---------------------------------------------------------------------------
// D33: events of 16 MB and more
// ---------------------------------------------------------------------------

// A row of 1 - 20 MB on the source (the binlog event is about as large):
// fetch stores the binlog byte for byte, and a dump from the listener
// (non-blocking, from the first binlog) receives every stored event byte
// for byte. The MySQL protocol limits a packet to 0xFFFFFF bytes: larger
// events are split into several packets, with an empty packet after a
// payload that is an exact multiple of 0xFFFFFF (Hrvoje's ticket 10,
// PBS-76: the listener cannot send events of 16,777,211 bytes or more).
BOOST_AUTO_TEST_CASE(LargeEventsAreStoredAndServedMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        server.sql.exec("SET GLOBAL max_binlog_size = 1073741824");
        auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        const auto row_size{tc.draw("row_size", gs::sampled_from<std::size_t>(
                                                    {1000000U, 16700000U, 16777100U,
                                                     16800000U, 20000000U}))};
        pbt::note(tc, "insert a " + std::to_string(row_size) + " byte row, then 1 small row");
        apply_all(tc, server.sql, {operation{.kind = op_kind::large_row, .size = row_size},
                                   operation{.kind = op_kind::insert_rows, .count = 1}});
        fetch(tc, *storage);
        require_storage_matches_server(tc, server.sql, server.info, *storage);
        const auto events{stored_events_of(tc, *storage)};
        std::size_t largest{0U};
        for (const auto &event : events) {
          largest = std::max(largest, event.bytes.size());
        }
        pbt::note(tc, "largest stored event: " + std::to_string(largest) + " bytes");
        std::vector<const stored_event *> expected;
        for (const auto &event : events) {
          expected.push_back(&event);
        }
        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        const auto outcome{run_dump({.port = listener_port(), .file = events.front().file})};
        pull.require_running();
        pull.stop();
        if (!outcome.error.empty()) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage));
        }
        pbt::require(outcome.error.empty(),
                     "a dump with a " + std::to_string(largest) + " byte event failed: " +
                         outcome.error);
        require_same_events(tc, outcome, expected, "dump with a large event");
      },
      {.test_cases = 8U, .slow = true});
}

// ---------------------------------------------------------------------------
// D34 - D35: the first binlog skipped by a reconnect; a position-mode
// storage of a GTID source as a replication source
// ---------------------------------------------------------------------------

// pull (GTID mode) starts on an empty storage while the source's first
// binlog holds no transaction (or one), stays idle for 2.5 s (its 1 s
// read_timeout makes it disconnect and reconnect), then loses its
// connection to the source (a proxy goes down) while the source runs
// FLUSH BINARY LOGS and 1 - 3 operations; the connection comes back and
// pull catches up. Its auto-positioned reconnect may start at the new
// binlog. A non-blocking dump from the first binlog at position 4 must then
// succeed and receive every transaction of the source (its gtid_executed).
// This forces the sequence behind the ReplicaReceivesHeartbeatsMySQL failure
// of Jenkins #28 (PBT-043 without a kill: the first binlog stays stored as
// the magic only, PBT-020, and the listener cannot get past it).
BOOST_AUTO_TEST_CASE(ReconnectAfterRotationKeepsFirstBinlogServableMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc, true)};
        const auto proxy{make_mysql_proxy()};
        options.mysql_port = proxy->port();
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        const auto before{tc.draw("transactions_before", gs::integers<int>({.min_value = 0,
                                                                            .max_value = 1}))};
        if (before != 0) {
          apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        }
        const auto first{first_binlog_of_empty_storage(options, server.sql)};
        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        pbt::note(tc, std::to_string(before) + " transaction(s) in " + first +
                          "; pull idle for 2500 ms, then its connection to the source is down "
                          "while the source runs:");
        wait_ms(2500U);
        proxy->set_down(true);
        wait_ms(300U);
        auto workload{draw_workload(tc, server.info, 3U)};
        std::erase_if(workload, [](const operation &op) { return op.kind == op_kind::flush; });
        workload.insert(workload.begin(), operation{.kind = op_kind::flush});
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);
        proxy->set_down(false);
        pbt::note(tc, "the connection is back");
        wait_until_pull_caught_up(tc, server.sql, pull);
        wait_ms(2500U);  // an idle read timeout flushes what pull has (no checkpoint needed)
        const auto expected{server_executed(server.sql)};
        const auto outcome{run_dump({.port = listener_port(), .file = first})};
        const auto received{received_gtids(outcome)};
        pull.require_running();
        const auto stored{listed_text(tc, *storage)};
        pull.stop();
        pbt::note(tc, "storage: " + stored);
        pbt::note(tc, "dump of " + first + ":4: " +
                          (outcome.error.empty() ? std::string{"ended normally"} : outcome.error) +
                          ", transactions '" + received.str() + "'; source gtid_executed '" +
                          expected.str() + "'");
        if (!outcome.error.empty() || received != expected) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage, 40U));
        }
        pbt::require(outcome.error.empty(),
                     "a dump from the first binlog failed after pull reconnected past it: " +
                         outcome.error);
        pbt::require(received == expected,
                     "a dump from the first binlog did not receive every transaction of the "
                     "source after pull reconnected past it");
      },
      {.test_cases = 20U, .slow = true});
}

// The same position-based MySQL replica (gtid_mode=ON, SOURCE_LOG_FILE /
// SOURCE_LOG_POS) of the listener as ReplicaOfListenerMatchesSourceMySQL,
// but the storage is in position mode while the source has gtid_mode=ON:
// the stored binlogs are the source's, GTID_LOG events included, so a GTID
// replica can apply them. The listener reports GTID_MODE from the storage's
// mode (OFF), and MySQL refuses an ON replica of an OFF source (MY-013117).
// MySQL 9.7 has gtid_mode=ON by default. Hrvoje's ticket 30 (PBS-102).
BOOST_AUTO_TEST_CASE(ReplicaOfPositionStorageOfGtidSourceMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        replica_of_listener_matches_source(tc, workload_set::basic, true);
      },
      {.test_cases = 10U, .slow = true});
}

// ---------------------------------------------------------------------------
// D36 - D37: diagnostics in the log
// ---------------------------------------------------------------------------

// fetch that cannot connect to its source fails (exit code 1, within 60 s,
// no crash) and its log says why, with the reason the MySQL client library
// reports: a wrong password ("Access denied"), nothing listening on the
// port ("Can't connect"), a server certificate the configured CA does not
// verify (ssl mode verify_ca with another CA: an SSL error), or an account
// that requires TLS while ssl mode is disabled ("Access denied" / "secure
// connection"). Hrvoje's ticket 47 (PBS-121): the log only says "unable to
// establish connection to mysql server".
BOOST_AUTO_TEST_CASE(ConnectionFailureIsExplainedInLogMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        const auto failure{tc.draw("failure", gs::sampled_from<std::string>(
                                                  {"wrong password", "nothing listening",
                                                   "certificate not verified",
                                                   "account requires TLS"}))};
        std::vector<std::string> reasons;
        if (failure == "wrong password") {
          options.mysql_password = "wrong-password";
          reasons = {"access denied"};
        } else if (failure == "nothing listening") {
          // a port that was free a moment ago
          const int probe{::socket(AF_INET, SOCK_STREAM, 0)};
          sockaddr_in address{};
          address.sin_family = AF_INET;
          address.sin_port = 0;
          address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
          socklen_t length{sizeof address};
          // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
          ::bind(probe, reinterpret_cast<sockaddr *>(&address), sizeof address);
          ::getsockname(probe, reinterpret_cast<sockaddr *>(&address), &length);
          // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
          ::close(probe);
          options.mysql_port = ntohs(address.sin_port);
          reasons = {"can't connect", "cannot connect", "connection refused"};
        } else if (failure == "certificate not verified") {
          options.ssl = json::object{{"mode", "verify_ca"},
                                     {"ca", (tls_dir() / "other-ca.pem").string()}};
          reasons = {"ssl", "certificate", "tls"};
        } else {
          create_tls_account(server.sql, "SSL");
          options.mysql_user = std::string{tls_account};
          options.mysql_password = std::string{tls_password};
          options.ssl = json::object{{"mode", "disabled"}};
          reasons = {"access denied", "secure connection", "ssl"};
        }
        pbt::note(tc, "binlog_server: " + describe(options) + "; failure: " + failure);
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        background_run fetch_run{{"fetch", storage->config_path}};
        const auto [result, in_time]{fetch_run.wait_for(std::chrono::seconds{60})};
        pbt::note(tc, "fetch: " + (in_time ? result.describe() : std::string{"killed after 60 s"}));
        pbt::require(in_time, "fetch that cannot connect did not end within 60 s");
        pbt::require(!result.signaled, "fetch that cannot connect crashed (" + result.describe() + ")");
        pbt::require(result.exit_code != 0, "fetch that cannot connect reported success");
        auto log{read_file_if_exists(storage->log())};
        std::ranges::transform(log, log.begin(), [](unsigned char c) {
          return static_cast<char>(std::tolower(c));
        });
        const bool explained{std::ranges::any_of(reasons, [&log](const std::string &reason) {
          return log.find(reason) != std::string::npos;
        })};
        if (!explained) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage, 15U));
        }
        pbt::require(explained, "the log does not say why fetch could not connect (" + failure +
                                    "; expected one of: " + joined_list(reasons, '/') + ")");
      },
      {.test_cases = 12U, .slow = true});
}

// Clients of the listener that end their dumps normally - a non-blocking
// dump that reached the end, or a blocking dump the client closes - are not
// errors: pull's log has no line at error level for them (Hrvoje's ticket
// 42, PBS-115: every client disconnect is logged as an error, which buries
// real errors and trips log-based alerting).
BOOST_AUTO_TEST_CASE(NormalClientDisconnectIsNotAnErrorMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        fetch(tc, *storage);
        const auto first{stored_events_of(tc, *storage).front().file};
        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        const auto clients{tc.draw("clients", gs::integers<std::size_t>({.min_value = 1U,
                                                                         .max_value = 3U}))};
        for (std::size_t i{0U}; i < clients; ++i) {
          const bool blocking{tc.draw("blocking", gs::booleans())};
          const auto outcome{run_dump({.port = listener_port(),
                                       .file = first,
                                       .blocking = blocking,
                                       .idle_window = std::chrono::milliseconds{1000}})};
          pbt::note(tc, std::string{blocking ? "blocking dump closed by the client"
                                             : "non-blocking dump to the end"} +
                            (outcome.error.empty() ? "" : " (" + outcome.error + ")"));
          pbt::require(outcome.error.empty(), "the dump failed: " + outcome.error);
        }
        wait_ms(500U);
        pull.require_running();
        const auto log{read_file_if_exists(storage->log())};
        pull.stop();
        std::string error_lines;
        std::istringstream lines{log};
        for (std::string line; std::getline(lines, line);) {
          if (line.find("[  error]") != std::string::npos ||
              line.find("[error]") != std::string::npos) {
            error_lines += "\n    | " + line;
          }
        }
        if (!error_lines.empty()) {
          pbt::note(tc, "error lines:" + error_lines);
        }
        pbt::require(error_lines.empty(),
                     "pull logged a normal client disconnect at error level");
      },
      {.test_cases = 10U, .slow = true});
}

// ---------------------------------------------------------------------------
// D38: resource exhaustion of the replication source listener
// ---------------------------------------------------------------------------
namespace {

// open file descriptors of a process (entries of /proc/<pid>/fd)
std::size_t open_descriptors(pid_t pid) {
  std::error_code error;
  std::size_t count{0U};
  for (fs::directory_iterator it{fs::path{"/proc"} / std::to_string(pid) / "fd", error};
       !error && it != fs::directory_iterator{}; it.increment(error)) {
    ++count;
  }
  return count;
}

void set_descriptor_limit(pid_t pid, rlim_t soft) {
  rlimit old_limit{};
  pbt::require(::prlimit(pid, RLIMIT_NOFILE, nullptr, &old_limit) == 0,
               "prlimit(RLIMIT_NOFILE) of pull cannot be read");
  const rlimit new_limit{.rlim_cur = std::min(soft, old_limit.rlim_max),
                         .rlim_max = old_limit.rlim_max};
  pbt::require(::prlimit(pid, RLIMIT_NOFILE, &new_limit, nullptr) == 0,
               "prlimit(RLIMIT_NOFILE) of pull cannot be set");
}

// an idle TCP connection to the listener that never logs in (-1: none)
int idle_connection(std::uint16_t port) {
  const int fd{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
  if (fd < 0) {
    return -1;
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  if (::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

} // namespace

// Running out of file descriptors is temporary: pull, with its soft
// RLIMIT_NOFILE lowered to what it has open plus 8 - 64, gets that many plus
// 1 - 64 idle connections to its listener that never log in (held 0 - 2 s,
// all within the listener's read_timeout of 5 s); once the test closes them
// (and, in some cases, restores the limit), a non-blocking dump from the
// first binlog succeeds within 15 s and pull is still running. Hrvoje's
// ticket 55: the accept loop (network_service::listener()) treats EMFILE
// like any accept error other than operation_aborted / bad_descriptor,
// throws, and handle_exception("listener") ends it; pull keeps collecting
// but never accepts another connection, and a supervisor does not restart
// it. Anyone who can reach the port can do this without credentials.
BOOST_AUTO_TEST_CASE(ListenerRecoversFromDescriptorExhaustionMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        fetch(tc, *storage);
        const auto first{stored_events_of(tc, *storage).front().file};
        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        // the dump that must succeed afterwards also works before
        const auto before{run_dump({.port = listener_port(), .file = first})};
        pbt::require(before.error.empty(),
                     "a dump before the flood failed: " + before.error);
        wait_ms(300U);

        const auto baseline{open_descriptors(pull.pid())};
        const auto headroom{tc.draw("headroom", gs::integers<std::size_t>(
                                                    {.min_value = 8U, .max_value = 64U}))};
        const auto extra{tc.draw("extra_connections", gs::integers<std::size_t>(
                                                          {.min_value = 1U, .max_value = 64U}))};
        const auto hold_ms{tc.draw("hold_ms", gs::integers<std::uint64_t>(
                                                  {.min_value = 0U, .max_value = 2000U}))};
        const bool restore_limit{tc.draw("restore_limit", gs::booleans())};
        rlimit original{};
        pbt::require(::prlimit(pull.pid(), RLIMIT_NOFILE, nullptr, &original) == 0,
                     "prlimit(RLIMIT_NOFILE) of pull cannot be read");
        set_descriptor_limit(pull.pid(), baseline + headroom);

        std::vector<int> connections;
        const auto close_all{[&connections]() {
          for (const int fd : connections) {
            ::close(fd);
          }
          connections.clear();
        }};
        for (std::size_t i{0U}; i < headroom + extra; ++i) {
          const int fd{idle_connection(listener_port())};
          if (fd < 0) {
            break;
          }
          connections.push_back(fd);
        }
        wait_ms(hold_ms);
        const auto during{open_descriptors(pull.pid())};
        pbt::note(tc, "pull had " + std::to_string(baseline) + " descriptors open, limit " +
                          std::to_string(baseline + headroom) + "; " +
                          std::to_string(connections.size()) + " idle connections held " +
                          std::to_string(hold_ms) + " ms (pull then had " +
                          std::to_string(during) + " open); limit " +
                          (restore_limit ? "restored" : "kept") + " afterwards");
        close_all();
        if (restore_limit) {
          pbt::require(::prlimit(pull.pid(), RLIMIT_NOFILE, &original, nullptr) == 0,
                       "prlimit(RLIMIT_NOFILE) of pull cannot be restored");
        }

        // the descriptors are free again: the listener serves clients
        const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{15}};
        std::string last_error;
        bool served{false};
        bool exited{false};
        while (!served && std::chrono::steady_clock::now() < deadline) {
          if (pull.has_exited()) {
            exited = true;
            break;
          }
          const auto after{run_dump({.port = listener_port(), .file = first})};
          served = after.error.empty();
          last_error = after.error;
          if (!served) {
            wait_ms(500U);
          }
        }
        if (!served) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage, 15U));
          pbt::note(tc, "pull now has " + std::to_string(open_descriptors(pull.pid())) +
                            " descriptors open");
        }
        pbt::require(!exited, "pull exited after it ran out of file descriptors");
        pbt::require(served,
                     "the listener did not accept connections again in 15 s after it ran "
                     "out of file descriptors (pull still running; last dump: " +
                         last_error + ")");
        pull.require_running();
        pull.stop();
      },
      {.test_cases = 10U, .slow = true});
}

// ---------------------------------------------------------------------------
// D40: corrupted stored events (Hrvoje's ticket 53, the sender part)
// ---------------------------------------------------------------------------

// One byte of a stored event's body (not its 19-byte header or its CRC32
// footer, not a FORMAT_DESCRIPTION) changed in the storage - bit rot, a
// faulty disk or object store, or a blind change by someone without the
// keyring (in an encrypted storage XOR into the ciphertext XORs the
// plaintext). The binlog announces CRC32, so the event's checksum no longer
// matches. pull either refuses the storage or its listener does not send
// the corrupted event: a non-blocking dump of that binlog ends with an
// error before it. Hrvoje's ticket 53 (PBS-126): the sender indexes events
// by size only (indexed_event_block.cpp, "TODO: consider performing
// checksum validation here") and streams the changed event; only a
// replica that verifies checksums notices.
BOOST_AUTO_TEST_CASE(ListenerDoesNotServeCorruptedEventsMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        auto workload{draw_workload(tc, server.info, 5U)};
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);
        fetch(tc, *storage);
        std::vector<stored_event> candidates;
        for (auto &event : stored_events_of(tc, *storage)) {
          if (event_type(event.bytes) != format_description_event &&
              event.bytes.size() > 19U + 4U) {
            candidates.push_back(std::move(event));
          }
        }
        pbt::require(!candidates.empty(), "oracle: the storage has an event with a body");
        auto target{candidates[tc.draw(
            "event", gs::integers<std::size_t>({.max_value = candidates.size() - 1U}))]};
        const auto at{tc.draw("body_offset",
                              gs::integers<std::size_t>(
                                  {.min_value = 19U, .max_value = target.bytes.size() - 5U}))};
        const auto mask{static_cast<char>(
            tc.draw("mask", gs::integers<int>({.min_value = 1, .max_value = 255})))};
        const auto path{storage->vault() / target.file};
        auto stored{read_file(path)};
        stored[target.offset + at] = static_cast<char>(stored[target.offset + at] ^ mask);
        {
          std::ofstream output{path, std::ios::binary | std::ios::trunc};
          output << stored;
        }
        target.bytes[at] = static_cast<char>(target.bytes[at] ^ mask);
        pbt::note(tc, "corrupted: event of type " + std::to_string(event_type(target.bytes)) +
                          " (" + std::to_string(target.bytes.size()) + " bytes) at " +
                          target.file + ":" + std::to_string(target.offset) +
                          ", body byte " + std::to_string(at));

        pull_process pull{tc, *storage};
        const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{20}};
        while (!port_accepts_connections(listener_port())) {
          if (pull.has_exited()) {
            pbt::note(tc, "pull refused the storage; log:" + log_tail(*storage, 10U));
            return;
          }
          pbt::require(std::chrono::steady_clock::now() < deadline,
                       "the replication source listener did not accept connections in 20 s");
          wait_ms(20U);
        }
        const auto outcome{run_dump({.port = listener_port(), .file = target.file})};
        const bool served{std::ranges::any_of(outcome.events, [&target](const timed_event &event) {
          return event.bytes == target.bytes;
        })};
        pbt::note(tc, "dump: " + std::to_string(outcome.events.size()) + " event(s)" +
                          (outcome.error.empty() ? std::string{", ended normally"}
                                                 : ", error: " + outcome.error));
        pbt::require(!served, "the listener sent a stored event whose CRC32 does not match "
                              "(corrupted in the storage) without an error");
        if (!pull.has_exited()) {
          pull.stop();
        }
      },
      {.test_cases = 12U, .slow = true});
}

// ---------------------------------------------------------------------------
// D41: a source that is not the one the storage was written from
// ---------------------------------------------------------------------------

// After fetch has stored a source's binlogs, the source changes: it resets
// its binary logs (RESET BINARY LOGS AND GTIDS / RESET MASTER: a new,
// unrelated binlog.000001; in GTID mode the same server_uuid with GTIDs
// counted from 1 again), or fetch is pointed at a different server with its
// own binlog.000001 (a promoted server that never replicated from the old
// source). Then 1 - 6 operations and 1 - 30 inserted rows on it, so its
// binlog.000001 may be shorter or longer than the stored one. fetch must
// not silently continue a storage that is not a copy of its source: it
// either refuses (exit code != 0) and leaves the storage as it was, or
// exits 0 with a storage that holds exactly the current source's binlogs.
// Hrvoje's ticket 25: the storage records no server_uuid or binlog lineage,
// so a reset source wedges it (every fetch exits 1 with an offset message)
// and a different server whose binlog.000001 reaches the stored offset is
// followed with exit code 0 - a silently wrong backup.
BOOST_AUTO_TEST_CASE(SourceChangeIsNotFollowedSilentlyMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload before:");
        auto workload{draw_workload(tc, server.info, 6U)};
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);
        fetch(tc, *storage);

        const auto change{tc.draw("change", gs::sampled_from<std::string>(
                                                {"reset source", "different server"}))};
        std::unique_ptr<replica_session> other;
        sql_connection *current{&server.sql};
        std::string config_path{storage->config_path};
        if (change == "reset source") {
          kill_dump_threads(server.sql);
          server.sql.exec(server.info.reset_statement());
        } else {
          other = std::make_unique<replica_session>();
          server_info other_info{inspect(other->sql())};
          reset_server(other->sql(), other_info, 1073741824U);
          current = &other->sql();
          config_path = config_for_port(*storage, replica_port());
        }
        const server_info current_info{inspect(*current)};
        pbt::note(tc, "the source changes: " + change + "; workload after:");
        auto after_workload{draw_workload(tc, current_info, 6U)};
        after_workload.push_back(operation{
            .kind = op_kind::insert_rows,
            .count = tc.draw("rows_after", gs::integers<int>({.min_value = 1, .max_value = 30}))});
        apply_all(tc, *current, after_workload);

        const auto before{listed_text(tc, *storage)};
        const auto result{fetch_with(config_path)};
        pbt::note(tc, "fetch after the change: " + result.describe());
        pbt::require(!result.signaled, "fetch after the source changed crashed (" +
                                           result.describe() + ")");
        if (result.exit_code != 0) {
          const auto after{listed_text(tc, *storage)};
          if (after != before) {
            pbt::note(tc, "list before: " + before);
            pbt::note(tc, "list after:  " + after);
            pbt::note(tc, "binlog_server log:" + log_tail(*storage));
          }
          pbt::require(after == before,
                       "the fetch refused after the source changed left the storage as it was");
          return;
        }
        try {
          require_storage_matches_server(tc, *current, current_info, *storage);
        } catch (const pbt::property_violation &violation) {
          std::string reason{violation.what()};
          if (constexpr std::string_view prefix{"PROPERTY VIOLATED: "}; reason.starts_with(prefix)) {
            reason.erase(0U, prefix.size());
          }
          pbt::note(tc, "list before: " + before);
          pbt::note(tc, "list after:  " + listed_text(tc, *storage));
          pbt::note(tc, "binlog_server log:" + log_tail(*storage));
          pbt::fail("fetch exited 0 after the source changed (" + change +
                    "), but the storage is not a copy of the current source: " +
                    reason);
        }
      },
      {.test_cases = 20U, .slow = true});
}

// ---------------------------------------------------------------------------
// D42: a GTID dump that skips a transaction with a damaged length
// ---------------------------------------------------------------------------
namespace {

// the transaction_length field of an untagged GTID_LOG event (MySQL 8.0+
// Gtid_log_event body: after the 42-byte post header (flags, uuid, gno,
// lt_type, last_committed, sequence_number) come immediate_commit_timestamp
// (7 bytes; its top bit says original_commit_timestamp (7 bytes) follows)
// and transaction_length as a packed integer (net_field_length): its offset
// in the event, its width (1, 3, 4 or 9 bytes) and its value
struct length_field {
  std::size_t offset{};
  std::size_t width{};
  std::uint64_t value{};
};

std::optional<length_field> transaction_length_field(const std::string &event) {
  std::size_t at{19U + 42U};
  if (event.size() < at + 7U + 1U + 4U) {
    return std::nullopt;
  }
  const bool has_original{(static_cast<unsigned char>(event[at + 6U]) & 0x80U) != 0U};
  at += has_original ? 14U : 7U;
  if (event.size() < at + 1U + 4U) {
    return std::nullopt;
  }
  const auto first{static_cast<unsigned char>(event[at])};
  const auto bytes_value{[&event](std::size_t from, std::size_t count) {
    std::uint64_t value{0U};
    for (std::size_t i{0U}; i < count; ++i) {
      value |= static_cast<std::uint64_t>(static_cast<unsigned char>(event[from + i])) << (8U * i);
    }
    return value;
  }};
  if (first < 251U) {
    return length_field{at, 1U, first};
  }
  const std::size_t extra{first == 252U ? 2U : first == 253U ? 3U : first == 254U ? 8U : 0U};
  if (extra == 0U || event.size() < at + 1U + extra + 4U) {
    return std::nullopt;
  }
  return length_field{at, 1U + extra, bytes_value(at + 1U, extra)};
}

void write_length(std::string &event, const length_field &field, std::uint64_t value) {
  if (field.width == 1U) {
    event[field.offset] = static_cast<char>(value);
    return;
  }
  for (std::size_t i{0U}; i + 1U < field.width; ++i) {
    event[field.offset + 1U + i] = static_cast<char>((value >> (8U * i)) & 0xFFU);
  }
}

void put_le32(std::string &data, std::size_t offset, std::uint32_t value) {
  for (std::size_t i{0U}; i < 4U; ++i) {
    data[offset + i] = static_cast<char>((value >> (8U * i)) & 0xFFU);
  }
}

} // namespace

// A GTID-mode storage of a few transactions; in one stored untagged
// GTID_LOG event, transaction_length is made 1 - 64 bytes too long (the
// CRC32 footer recomputed, so only the length is wrong; in an encrypted
// storage the change is XORed into the ciphertext). A COM_BINLOG_DUMP_GTID
// whose set holds that transaction's GTID makes the sender skip it by its
// length and land inside the next event. pull must keep running and keep
// serving (a position dump of the first binlog afterwards succeeds), and
// the damaged dump either ends with an error or sends only events that are
// stored (no bytes from inside an event as an event of their own).
// Hrvoje's ticket 39, the GTID-mode trigger (since PBS-29 part 2): the
// exception escaped a noexcept function and terminated pull; the crash is
// fixed upstream by dd136e5 (PBS-112).
BOOST_AUTO_TEST_CASE(GtidDumpSkippingDamagedTransactionFailsCleanlyMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc, true)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        auto workload{draw_workload(tc, server.info, 6U)};
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);
        fetch(tc, *storage);

        const auto events{stored_events_of(tc, *storage)};
        std::vector<std::size_t> candidates;
        for (std::size_t i{0U}; i < events.size(); ++i) {
          if (event_type(events[i].bytes) == gtid_event &&
              transaction_length_field(events[i].bytes)) {
            candidates.push_back(i);
          }
        }
        pbt::require(!candidates.empty(), "oracle: the storage has an untagged GTID event");
        const auto index{candidates[tc.draw(
            "transaction", gs::integers<std::size_t>({.max_value = candidates.size() - 1U}))]};
        const auto &target{events[index]};
        const auto field{*transaction_length_field(target.bytes)};
        // oracle: the stored length is the transaction's size (up to the
        // next transaction / ROTATE / STOP or the end of the binlog)
        std::size_t actual{0U};
        for (std::size_t i{index}; i < events.size() && events[i].file == target.file; ++i) {
          const auto type{event_type(events[i].bytes)};
          if (i != index && (type == gtid_event || type == gtid_tagged_event ||
                             type == anonymous_gtid_event || type == rotate_event ||
                             type == stop_event)) {
            break;
          }
          actual += events[i].bytes.size();
        }
        pbt::require_equal(field.value, std::uint64_t{actual},
                           "oracle: transaction_length of the GTID event at " + target.file +
                               ":" + std::to_string(target.offset));
        const auto limit{field.width == 1U ? std::uint64_t{250U}
                         : field.width == 3U ? std::uint64_t{0xFFFFU}
                                             : std::uint64_t{0xFFFFFFU}};
        const auto overrun{tc.draw("overrun", gs::integers<std::uint64_t>(
                                                  {.min_value = 1U, .max_value = 64U}))};
        tc.assume(field.value + overrun <= limit);
        auto damaged{target.bytes};
        write_length(damaged, field, field.value + overrun);
        const auto crc{static_cast<std::uint32_t>(::crc32(
            0UL,
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
            reinterpret_cast<const Bytef *>(damaged.data()),
            static_cast<uInt>(damaged.size() - 4U)))};
        put_le32(damaged, damaged.size() - 4U, crc);
        const auto path{storage->vault() / target.file};
        auto stored{read_file(path)};
        for (std::size_t i{0U}; i < damaged.size(); ++i) {
          stored[target.offset + i] = static_cast<char>(
              stored[target.offset + i] ^ target.bytes[i] ^ damaged[i]);
        }
        {
          std::ofstream output{path, std::ios::binary | std::ios::trunc};
          output << stored;
        }
        const auto gtid_text{uuid_text(target.bytes, 20U) + ":" + [&target]() {
          std::uint64_t gno{0U};
          for (std::size_t i{0U}; i < 8U; ++i) {
            gno |= static_cast<std::uint64_t>(static_cast<unsigned char>(target.bytes[36U + i]))
                   << (8U * i);
          }
          return std::to_string(gno);
        }()};
        const gtids::gtid_set client{std::string_view{gtid_text}};
        pbt::note(tc, "transaction_length of " + gtid_text + " (" + target.file + ":" +
                          std::to_string(target.offset) + ") " + std::to_string(field.value) +
                          " -> " + std::to_string(field.value + overrun) +
                          "; GTID dump with the set '" + gtid_text + "'");

        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        const auto outcome{run_dump({.port = listener_port(), .gtids = client})};
        pbt::note(tc, "GTID dump: " + std::to_string(outcome.events.size()) + " event(s)" +
                          (outcome.error.empty() ? std::string{", ended normally"}
                                                 : ", error: " + outcome.error));
        wait_ms(300U);
        if (pull.has_exited()) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage, 15U));
        }
        pbt::require(!pull.has_exited(),
                     "pull terminated after a GTID dump skipped a transaction whose stored "
                     "transaction_length is too long");
        const auto check{run_dump({.port = listener_port(), .file = events.front().file})};
        pbt::require(check.error.empty(),
                     "the listener did not serve a position dump after the damaged GTID dump: " +
                         check.error);

        std::vector<std::string> known;
        for (const auto &event : events) {
          known.push_back(event.bytes);
        }
        known[index] = damaged;
        for (const auto &event : outcome.events) {
          const auto type{event_type(event.bytes)};
          if (type == rotate_event || type == format_description_event ||
              type == previous_gtids_event || is_heartbeat(event.bytes)) {
            continue;  // artificial events of the dump
          }
          if (std::ranges::find(known, event.bytes) == known.end()) {
            pbt::note(tc, "unknown event of type " + std::to_string(type) + ", " +
                              std::to_string(event.bytes.size()) + " bytes");
          }
          pbt::require(std::ranges::find(known, event.bytes) != known.end(),
                       "the GTID dump that skipped the damaged transaction sent bytes that "
                       "are not a stored event");
        }
        pull.stop();
      },
      {.test_cases = 15U, .slow = true});
}

// ---------------------------------------------------------------------------
// D46: log volume of the replication source listener
// ---------------------------------------------------------------------------
namespace {

// lines of a log text; the most frequent message (timestamp and level cut,
// digits replaced by '#', so that per-event lines group together)
std::pair<std::size_t, std::string> log_lines_after(const std::string &log, std::size_t skip) {
  std::istringstream input{log};
  std::map<std::string, std::size_t> messages;
  std::size_t count{0U};
  std::size_t index{0U};
  for (std::string line; std::getline(input, line); ++index) {
    if (index < skip) {
      continue;
    }
    ++count;
    const auto level_end{line.find("] ", line.find("] ") + 2U)};
    std::string message{level_end == std::string::npos ? line : line.substr(level_end + 2U)};
    message = message.substr(0U, 60U);
    for (auto &character : message) {
      if (std::isdigit(static_cast<unsigned char>(character)) != 0) {
        character = '#';
      }
    }
    ++messages[message];
  }
  std::string top;
  std::size_t top_count{0U};
  for (const auto &[message, times] : messages) {
    if (times > top_count) {
      top = message;
      top_count = times;
    }
  }
  return {count, top + " (" + std::to_string(top_count) + "x)"};
}

std::size_t line_count(const std::string &text) {
  return static_cast<std::size_t>(std::ranges::count(text, '\n'));
}

} // namespace

// At the default info level, pull logs per connection and per binlog, not
// per event: after a fetch of 20 - 80 transactions (about 5 events each),
// 1 - 3 non-blocking dumps of the whole storage from the listener may add
// at most 40 log lines per dump - however many events they stream. Hrvoje's
// ticket 45 (PBS-118): pull logs a line for every event it sends to every
// client ("net : generated binlog event packet for ...") and several per
// block read for a client, so the log grows with the event rate times the
// number of clients (67 MB per hour in his soak test).
BOOST_AUTO_TEST_CASE(ListenerLogsPerDumpNotPerEventMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        const auto transactions{tc.draw("transactions", gs::integers<int>(
                                                            {.min_value = 20, .max_value = 80}))};
        std::vector<operation> workload(static_cast<std::size_t>(transactions),
                                        operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);
        fetch(tc, *storage);
        const auto events{stored_events_of(tc, *storage)};
        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        wait_ms(500U);
        const auto skip{line_count(read_file_if_exists(storage->log()))};
        const auto dumps{tc.draw("dumps", gs::integers<std::size_t>(
                                              {.min_value = 1U, .max_value = 3U}))};
        for (std::size_t i{0U}; i < dumps; ++i) {
          const auto outcome{run_dump({.port = listener_port(), .file = events.front().file})};
          pbt::require(outcome.error.empty(), "a dump failed: " + outcome.error);
        }
        wait_ms(500U);
        pull.require_running();
        const auto [lines, top]{log_lines_after(read_file_if_exists(storage->log()), skip)};
        pull.stop();
        pbt::note(tc, std::to_string(lines) + " log lines for " + std::to_string(dumps) +
                          " dump(s) of " + std::to_string(events.size()) +
                          " stored events; most frequent: " + top);
        pbt::require(lines <= 40U * dumps,
                     "pull logged " + std::to_string(lines) + " lines at info level for " +
                         std::to_string(dumps) + " dump(s) of " + std::to_string(events.size()) +
                         " events (at most " + std::to_string(40U * dumps) +
                         "); most frequent: " + top);
      },
      {.test_cases = 8U, .slow = true});
}

// ---------------------------------------------------------------------------
// D47: a long statement from a logged-in client (Hrvoje's ticket 72)
// ---------------------------------------------------------------------------
namespace {

// logs in to the listener as its replication user and sends one COM_QUERY;
// returns the client's view ("answered: ..." / "error: ...")
std::string send_statement_to_listener(const std::string &statement) {
  MYSQL *handle{::mysql_init(nullptr)};
  if (handle == nullptr) {
    throw std::runtime_error{"mysql_init failed"};
  }
  const unsigned timeout{10U};
  ::mysql_options(handle, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
  ::mysql_options(handle, MYSQL_OPT_READ_TIMEOUT, &timeout);
  const bool get_public_key{true};
  ::mysql_options(handle, MYSQL_OPT_GET_SERVER_PUBLIC_KEY, &get_public_key);
  ::mysql_options(handle, MYSQL_DEFAULT_AUTH, "caching_sha2_password");
  std::string outcome;
  if (::mysql_real_connect(handle, "127.0.0.1", "replica", "replica-password", nullptr,
                           listener_port(), nullptr, 0) == nullptr) {
    outcome = std::string{"login failed: "} + ::mysql_error(handle);
  } else if (::mysql_real_query(handle, statement.data(), statement.size()) != 0) {
    outcome = std::string{"error: "} + ::mysql_error(handle);
  } else {
    if (MYSQL_RES *result{::mysql_store_result(handle)}; result != nullptr) {
      ::mysql_free_result(result);
    }
    outcome = "answered";
  }
  ::mysql_close(handle);
  return outcome;
}

} // namespace

// A logged-in client of the listener sends one statement the handshake
// patterns look at - SET followed by a long run of spaces / tabs / line
// feeds / carriage returns, or SET @master_heartbeat_period= followed by a
// long run of digits - of 1,000 to 300,000 characters. pull keeps running
// (the statement is answered or refused, the session may end) and serves
// a new client. Hrvoje's ticket 72 (PBS-140): every statement goes through
// std::regex_search with patterns containing \s+, \s* and [0-9]+, and
// libstdc++'s regex executor recurses once per character: from about
// 20,000 - 40,000 characters on the stack overflows and the whole pull
// process dies with SIGSEGV.
BOOST_AUTO_TEST_CASE(ListenerSurvivesLongStatementsMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        fetch(tc, *storage);
        const auto first{stored_events_of(tc, *storage).front().file};
        pull_process pull{tc, *storage};
        pull.wait_until_listening();

        const auto shape{tc.draw("shape", gs::sampled_from<std::string>(
                                              {"SET + spaces", "SET + tabs before NAMES",
                                               "SET + line feeds before @slave_uuid",
                                               "SET + carriage returns",
                                               "heartbeat period + digits"}))};
        const auto length{tc.draw("length", gs::sampled_from<std::size_t>(
                                                {1000U, 20000U, 40000U, 100000U, 300000U}))};
        std::string statement;
        if (shape == "SET + spaces") {
          statement = "SET" + std::string(length, ' ') + "NAMES utf8mb4";
        } else if (shape == "SET + tabs before NAMES") {
          statement = "SET" + std::string(length, '\t') + "NAMES utf8mb4";
        } else if (shape == "SET + line feeds before @slave_uuid") {
          statement = "SET" + std::string(length, '\n') +
                      "@slave_uuid = '00000000-0000-0000-0000-000000000002'";
        } else if (shape == "SET + carriage returns") {
          statement = "SET" + std::string(length, '\r');
        } else {
          statement = "SET @master_heartbeat_period=" + std::string(length, '1');
        }
        const auto client_view{send_statement_to_listener(statement)};
        pbt::note(tc, shape + ", " + std::to_string(statement.size()) + " bytes: " + client_view);
        wait_ms(500U);
        if (pull.has_exited()) {
          auto output{read_file_if_exists(pull.output_path())};
          if (output.size() > 2000U) {
            output = output.substr(0U, 2000U);
          }
          pbt::note(tc, "binlog_server log:" + log_tail(*storage, 10U));
          pbt::note(tc, "pull stdout / stderr: " + output);
          pbt::fail("pull terminated after a " + std::to_string(statement.size()) +
                    "-byte statement (" + shape + ") from a logged-in client");
        }
        const auto after{run_dump({.port = listener_port(), .file = first})};
        pbt::require(after.error.empty(),
                     "the listener did not serve a dump after a long statement: " + after.error);
        pull.stop();
      },
      {.test_cases = 15U, .slow = true});
}

// ---------------------------------------------------------------------------
// D48: rewrite mode trusts the stored GTID set (Hrvoje's ticket 81)
// ---------------------------------------------------------------------------

// A GTID-mode (rewrite) storage of 2 - 6 transactions; the newest stored
// binlog's metadata gets 1 - 3 GTIDs added to its added_gtids that the
// source has not committed yet (someone who can write the storage, no key
// needed); the source then commits them and 0 - 2 more. fetch either
// refuses, or exits 0 with every transaction of the source stored in the
// binlog files - never skipping the transactions whose GTIDs the metadata
// claims. Hrvoje's ticket 81 (PBS-147): the resume set is taken from the
// last binlog's previous_gtids + added_gtids only, and in rewrite mode
// nothing compares an arriving GTID with the stored events, so those
// transactions are never requested and every run reports success.
BOOST_AUTO_TEST_CASE(EditedStoredGtidsDoNotSkipTransactionsMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc, true)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        const auto before{tc.draw("transactions_before",
                                  gs::integers<std::uint64_t>({.min_value = 2U, .max_value = 6U}))};
        apply_all(tc, server.sql,
                  std::vector<operation>(before,
                                         operation{.kind = op_kind::insert_rows, .count = 1}));
        fetch(tc, *storage);
        const auto uuid{server.sql.scalar("SELECT @@GLOBAL.server_uuid")};
        const auto claimed{tc.draw("claimed", gs::integers<std::uint64_t>(
                                                  {.min_value = 1U, .max_value = 3U}))};
        const auto names{listed_names(tc, *storage)};
        pbt::require(!names.empty(), "oracle: the storage has a binlog");
        const auto metadata_path{storage->vault() / (names.back() + ".json")};
        auto metadata{json::parse(read_file(metadata_path)).as_object()};
        pbt::require(metadata.contains("added_gtids") && metadata.at("added_gtids").is_string(),
                     "oracle: added_gtids is a GTID set text in " + names.back() + ".json");
        gtids::gtid_set added{std::string_view{metadata.at("added_gtids").as_string()}};
        const auto fake{uuid + ":" + std::to_string(before + 1U) + "-" +
                        std::to_string(before + claimed)};
        added += gtids::gtid_set{std::string_view{fake}};
        metadata["added_gtids"] = added.str();
        std::ofstream{metadata_path, std::ios::trunc} << json::serialize(metadata);
        const auto more{tc.draw("transactions_after_claimed",
                                gs::integers<std::uint64_t>({.max_value = 2U}))};
        pbt::note(tc, std::to_string(before) + " transactions fetched; " + names.back() +
                          ".json claims " + fake + "; the source commits " +
                          std::to_string(claimed + more) + " more");
        apply_all(tc, server.sql,
                  std::vector<operation>(claimed + more,
                                         operation{.kind = op_kind::insert_rows, .count = 1}));
        const auto result{fetch_with(storage->config_path)};
        pbt::note(tc, "fetch: " + result.describe());
        pbt::require(!result.signaled, "fetch crashed (" + result.describe() + ")");
        if (result.exit_code != 0) {
          return;  // refused: fine
        }
        gtids::gtid_set in_files;
        const auto listing{list(tc, *storage)};
        for (const auto &item : listing.at("result").as_array()) {
          const std::string name{item.at("name").as_string()};
          for (const auto &gtid : walk(storage->plaintext(name), "stored " + name).untagged_gtids) {
            in_files += gtids::gtid_set{std::string_view{gtid}};
          }
        }
        const auto missing{server_executed(server.sql) - in_files};
        if (!missing.is_empty()) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage, 15U));
        }
        pbt::require(missing.is_empty(),
                     "fetch exited 0 but never stored the transactions " + missing.str() +
                         " whose GTIDs were added to the stored metadata");
      },
      {.test_cases = 15U, .slow = true});
}

// ---------------------------------------------------------------------------
// D50: rewrite.file_size across fetches
// ---------------------------------------------------------------------------

// README: in rewrite mode the utility "will change to a new binary log file
// when the size of the previous one reaches the specified value"
// (<replication.rewrite.file_size>). A GTID (rewrite) storage with
// file_size 1K / 4K is filled by 2 - 8 fetch runs, each getting 1 - 2
// transactions of 600 - 5000 bytes (a cron-driven fetch): no transaction
// starts in a stored binlog at or beyond file_size, except the first one of
// that binlog. Found in Jenkins #39 (InterruptedPurgeIsRecoveredMySQL: 20
// fetches of one 5000-byte row each, file_size 4K, one 100 KB binlog):
// collector_context reopens the current binlog for the first event after a
// reconnect without looking at its size, and checks the size only at the
// next transaction boundary of the same session.
BOOST_AUTO_TEST_CASE(RewriteFileSizeIsHonouredAcrossFetchesMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc, true)};
        options.rewrite_file_size =
            tc.draw("file_size", gs::sampled_from<std::string>({"1K", "4K"}));
        const std::uint64_t file_size{*options.rewrite_file_size == "1K" ? 1024U : 4096U};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        const auto runs{tc.draw("fetch_runs", gs::integers<std::size_t>(
                                                  {.min_value = 2U, .max_value = 8U}))};
        for (std::size_t run_index{0U}; run_index < runs; ++run_index) {
          const auto per_run{tc.draw("transactions", gs::integers<std::size_t>(
                                                         {.min_value = 1U, .max_value = 2U}))};
          std::vector<operation> workload;
          for (std::size_t t{0U}; t < per_run; ++t) {
            workload.push_back(operation{
                .kind = op_kind::large_row,
                .size = tc.draw("row_size", gs::sampled_from<std::size_t>({600U, 2000U, 5000U}))});
          }
          apply_all(tc, server.sql, workload);
          fetch(tc, *storage);
        }
        std::string sizes;
        std::string late;
        const auto listing{list(tc, *storage)};
        for (const auto &item : listing.at("result").as_array()) {
          const std::string name{item.at("name").as_string()};
          const auto data{storage->plaintext(name)};
          sizes += name + "(" + std::to_string(data.size()) + ") ";
          const auto walked{walk(data, "stored " + name)};
          bool first_transaction{true};
          for (std::size_t i{0U}; i < walked.types.size(); ++i) {
            const auto type{walked.types[i]};
            if (type != gtid_event && type != gtid_tagged_event && type != anonymous_gtid_event) {
              continue;
            }
            if (!first_transaction && walked.offsets[i] >= file_size && late.empty()) {
              late = name + ":" + std::to_string(walked.offsets[i]);
            }
            first_transaction = false;
          }
        }
        pbt::note(tc, "stored: " + sizes);
        pbt::require(late.empty(), "a transaction starts at " + late + ", at or beyond rewrite.file_size " +
                                       std::to_string(file_size) +
                                       " (the binlog was not rotated across fetch runs)");
        require_storage_matches_server(tc, server.sql, server.info, *storage);
      },
      {.test_cases = 15U, .slow = true});
}

// ---------------------------------------------------------------------------
// D52: what a client of the listener can write into pull's log (Hrvoje's
// ticket 92)
// ---------------------------------------------------------------------------

// A client logged in to the listener with the replication account sends a
// statement (or asks for a binlog dump of a file name) carrying a line feed
// / CR LF / lone CR followed by a forged PBS log line, an ANSI escape
// sequence, a NUL byte, or 1 MiB of text. pull's log must not contain the
// forged line as a line of its own, raw CR / ESC / NUL bytes, or a line of
// more than 64 KiB. Hrvoje's ticket 92 (PBS-166, a regression of PBS-118 in
// dd6b598): print_client_command() logs every command at info level with
// the statement, the dump's binlog name and GTID set as they came - no
// escaping, no length limit - so a client can forge log lines.
BOOST_AUTO_TEST_CASE(ListenerLogIsNotForgeableMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        fetch(tc, *storage);
        pull_process pull{tc, *storage};
        pull.wait_until_listening();

        const std::string forged{"[1999-01-01T00:00:00.000000] [  error] forged-by-a-client-pbt"};
        const auto payload{tc.draw("payload", gs::sampled_from<std::string>(
                                                  {"line feed", "CR LF", "lone CR", "ANSI escape",
                                                   "NUL", "1 MiB"}))};
        std::string text;
        if (payload == "line feed") {
          text = "\n" + forged;
        } else if (payload == "CR LF") {
          text = "\r\n" + forged;
        } else if (payload == "lone CR") {
          text = "\r" + forged;
        } else if (payload == "ANSI escape") {
          text = "\x1b[2K\x1b[1G" + forged;
        } else if (payload == "NUL") {
          text = std::string{"a"} + '\0' + "b";
        } else {
          text = std::string(1048576U, 'x');
        }
        const auto channel{tc.draw("channel", gs::sampled_from<std::string>(
                                                  {"statement", "dump file name"}))};
        std::string client_view;
        if (channel == "statement") {
          client_view = send_statement_to_listener("SELECT 1" + text);
        } else {
          const auto outcome{run_dump({.port = listener_port(), .file = "binlog" + text})};
          client_view = outcome.error.empty() ? std::string{"dump ended"} : outcome.error;
        }
        pbt::note(tc, payload + " in a " + channel + ": " + client_view.substr(0U, 200U));
        wait_ms(500U);
        pull.require_running();
        const auto log{read_file_if_exists(storage->log())};
        pull.stop();

        std::string problem;
        std::istringstream lines{log};
        for (std::string line; problem.empty() && std::getline(lines, line);) {
          if (line.starts_with(forged.substr(0U, 30U))) {
            problem = "a client forged a log line of its own: '" + line.substr(0U, 120U) + "'";
          } else if (line.size() > 65536U) {
            problem = "a log line of " + std::to_string(line.size()) + " bytes (client input logged whole)";
          } else if (const auto at{line.find_first_of(std::string{"\r\x1b"} + '\0')};
                     at != std::string::npos) {
            problem = "a raw control byte " + std::to_string(static_cast<unsigned>(
                                                  static_cast<unsigned char>(line[at]))) +
                      " from a client in the log";
          }
        }
        pbt::require(problem.empty(), "pull logged client input unescaped (" + payload + " in a " +
                                          channel + "): " + problem);
      },
      {.test_cases = 15U, .slow = true});
}

// ---------------------------------------------------------------------------
// D53: gapped GTIDs and the size of a rewrite-mode storage (Hrvoje's
// ticket 88)
// ---------------------------------------------------------------------------

// The source commits 300 - 600 one-row transactions whose GTIDs skip every
// second number (SET gtid_next = '<uuid>:1', ':3', ...), on a single source
// binlog. A rewrite-mode storage with file_size 4K must stay in proportion
// to what the source wrote: at most 4 x the source's binlog bytes + 64 KiB.
// Hrvoje's ticket 88 (PBS-164): every binlog rewrite mode starts begins with
// a PREVIOUS_GTIDS_LOG event of the storage's whole GTID set, and each gap
// adds an interval; once that event alone exceeds file_size, every
// transaction starts a new binlog carrying the whole set again - the storage
// grows quadratically (6,000 gapped transactions: 362 MiB, then
// std::bad_alloc at start).
BOOST_AUTO_TEST_CASE(GappedGtidsDoNotGrowStorageQuadraticallyMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        server.sql.exec("SET GLOBAL max_binlog_size = 1073741824");
        auto options{draw_options(tc, true)};
        options.rewrite_file_size = "4K";
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        const auto transactions{tc.draw("transactions", gs::integers<std::uint64_t>(
                                                            {.min_value = 300U, .max_value = 600U}))};
        const auto uuid{server.sql.scalar("SELECT @@GLOBAL.server_uuid")};
        for (std::uint64_t i{0U}; i < transactions; ++i) {
          server.sql.exec("SET gtid_next = '" + uuid + ":" + std::to_string(2U * i + 1U) + "'");
          server.sql.exec("INSERT INTO pbt.t1 (v, b) VALUES (1, 'g')");
          server.sql.exec("SET gtid_next = 'AUTOMATIC'");
        }
        fetch(tc, *storage);
        std::uint64_t source_bytes{0U};
        for (const auto &binlog : server_binlogs(server.sql)) {
          source_bytes += binlog.size;
        }
        std::uint64_t stored_bytes{0U};
        std::size_t stored_binlogs{0U};
        const auto listing{list(tc, *storage)};
        for (const auto &item : listing.at("result").as_array()) {
          stored_bytes += item.at("size").to_number<std::uint64_t>();
          ++stored_binlogs;
        }
        pbt::note(tc, std::to_string(transactions) + " gapped transactions: source " +
                          std::to_string(source_bytes) + " bytes, storage " +
                          std::to_string(stored_bytes) + " bytes in " +
                          std::to_string(stored_binlogs) + " binlogs");
        pbt::require(stored_bytes <= 4U * source_bytes + 65536U,
                     "a rewrite-mode storage of " + std::to_string(transactions) +
                         " gapped transactions holds " + std::to_string(stored_bytes) +
                         " bytes in " + std::to_string(stored_binlogs) + " binlogs for " +
                         std::to_string(source_bytes) + " source bytes (file_size 4K)");
        require_storage_matches_server(tc, server.sql, server.info, *storage);
      },
      {.test_cases = 6U, .slow = true});
}

// ---------------------------------------------------------------------------
// D54 / D55: a transaction cut short between the source and PBS (Hrvoje's
// tickets 82 and 83)
// ---------------------------------------------------------------------------

// PBS takes the end of a transaction from one number, the
// transaction_length of its GTID_LOG / ANONYMOUS_GTID_LOG event: once the
// events received add up to it, the stream is "at a transaction boundary",
// and what lies before a boundary is what a checkpoint, the end of a run
// and the error paths store (GTID mode: also as stored GTIDs).
//
// A proxy between PBS and the source (connection.port points at it, TLS
// off so that it can read the protocol) works on one transaction of the
// binlog dump, the target (the one whose rows carry a marker), held back
// until its last event:
//  - D54, honest faults: only its first events are sent (up to GTID,
//    BEGIN, TABLE_MAP or the first ROWS event), then the dump ends the way
//    the source ends one (an EOF packet), the connection closes, or it
//    closes in the middle of the next event;
//  - D55, a man in the middle: its transaction_length is lowered so that
//    it ends after one of those events (or 1 byte before its true end) and
//    the CRC32 is fixed; then the rest is sent, or the dump ends / the
//    connection closes, or the rest of the target is left out and the dump
//    goes on.
// The proxy fires once; later connections pass unchanged. The attacked
// run is a 'fetch' or a running 'pull' (checkpoint_size 1, SIGTERM a few
// seconds after the target). Afterwards the storage may hold only complete
// transactions of the source, as the source wrote them (the comparison of
// require_storage_holds_server_transactions, on the stored prefix), and an
// honest 'fetch' (a second one if the first fails) completes it.
//
// Hrvoje's ticket 82: every lie that ends at an event boundary leaves a
// stub in the storage (GTID mode: and records its GTID); position and GTID
// mode then refuse every later run, rewrite mode goes on without the rows.
// Ticket 83 (fixed by PBS-150): an EOF after GTID + BEGIN left fragments in
// a rewrite-mode storage that pull could no longer serve.

namespace {

constexpr std::string_view cut_target_marker{"pbt-cut-target"};
constexpr std::uint8_t cut_query_event{2U};
constexpr std::uint8_t cut_xid_event{16U};
constexpr std::uint8_t cut_table_map_event{19U};
const std::vector<std::string> transaction_cuts{"after_gtid", "after_begin",
                                                "after_table_map", "after_first_rows"};

// what the proxy does to the target transaction
struct cut_plan {
  std::string lie;  // "": the true transaction_length; else a cut or "minus1"
  std::string send; // "all", or a cut: only the events before it are sent
  std::string then; // after them: go_on, eof, drop, half_drop, skip
};

std::string describe(const cut_plan &plan) {
  std::string result{plan.lie.empty() ? std::string{"true transaction_length"}
                                      : "transaction_length lowered to " + plan.lie};
  result += plan.send == "all" ? std::string{", all its events sent"}
                               : ", the events before " + plan.send + " sent";
  return result + ", then " + plan.then;
}

cut_plan draw_cut_plan(hegel::TestCase &tc, bool lie) {
  cut_plan plan;
  if (!lie) {
    plan.send = tc.draw("send", gs::sampled_from(transaction_cuts));
    plan.then = tc.draw("then", gs::sampled_from<std::string>({"eof", "drop", "half_drop"}));
    return plan;
  }
  auto lies{transaction_cuts};
  lies.emplace_back("minus1");
  plan.lie = tc.draw("lie", gs::sampled_from(lies));
  if (plan.lie == "minus1" || tc.draw("rest_sent", gs::booleans())) {
    plan.send = "all";
    plan.then = "go_on";
    return plan;
  }
  plan.send = plan.lie;
  plan.then = tc.draw("then", gs::sampled_from<std::string>({"eof", "drop", "skip"}));
  return plan;
}

// how many events of the transaction (GTID, BEGIN, TABLE_MAP, ROWS..., XID)
// lie before 'cut'
std::size_t cut_index(const std::vector<std::uint8_t> &codes, const std::string &cut) {
  if (cut == "after_gtid") {
    return 1U;
  }
  if (cut == "after_begin") {
    return 2U;
  }
  const auto table_map{
      static_cast<std::size_t>(std::ranges::find(codes, cut_table_map_event) - codes.begin())};
  return cut == "after_table_map" ? table_map + 1U : table_map + 2U;
}

std::uint32_t packet_crc32(const std::string &payload) {
  return static_cast<std::uint32_t>(::crc32(
      0UL,
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
      reinterpret_cast<const Bytef *>(payload.data() + 1),
      static_cast<uInt>(payload.size() - 5U)));
}

bool packet_crc32_ok(const std::string &payload) {
  return payload.size() > 24U && packet_crc32(payload) == le32(payload, payload.size() - 4U);
}

class transaction_cut_proxy {
public:
  explicit transaction_cut_proxy(cut_plan plan) : plan_{std::move(plan)} {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
      throw std::runtime_error{"cut proxy: socket failed"};
    }
    const int reuse{1};
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = 0;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
    if (::bind(listen_fd_, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0 ||
        ::listen(listen_fd_, 16) != 0) {
      ::close(listen_fd_);
      throw std::runtime_error{"cut proxy: bind / listen failed"};
    }
    socklen_t length{sizeof address};
    ::getsockname(listen_fd_, reinterpret_cast<sockaddr *>(&address), &length);
    // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
    port_ = ntohs(address.sin_port);
    acceptor_ = std::thread{[this]() { accept_loop(); }};
  }
  transaction_cut_proxy(const transaction_cut_proxy &) = delete;
  transaction_cut_proxy &operator=(const transaction_cut_proxy &) = delete;
  transaction_cut_proxy(transaction_cut_proxy &&) = delete;
  transaction_cut_proxy &operator=(transaction_cut_proxy &&) = delete;
  ~transaction_cut_proxy() {
    stop_ = true;
    acceptor_.join();
    std::vector<std::thread> connections;
    {
      const std::scoped_lock lock{mutex_};
      connections.swap(connections_);
    }
    for (auto &connection : connections) {
      connection.join();
    }
    ::close(listen_fd_);
  }

  [[nodiscard]] std::uint16_t port() const noexcept { return port_; }
  // the target went through the proxy (once)
  [[nodiscard]] bool fired() const { return fired_; }
  // what was done to the target
  [[nodiscard]] std::string report() {
    const std::scoped_lock lock{mutex_};
    return report_;
  }
  // why the plan could not be carried out (a target of another shape)
  [[nodiscard]] std::string error() {
    const std::scoped_lock lock{mutex_};
    return error_;
  }

private:
  struct connection_state {
    int client{-1};
    int upstream{-1};
    bool dumping{false};
    std::uint8_t sequence{0U};
    bool continuation{false};
    std::vector<std::string> held; // payloads of a transaction held back
    std::int64_t remaining{0};
  };

  void accept_loop() {
    while (!stop_) {
      pollfd waiting{.fd = listen_fd_, .events = POLLIN, .revents = 0};
      if (::poll(&waiting, 1, 50) <= 0) {
        continue;
      }
      const int client{::accept(listen_fd_, nullptr, nullptr)};
      if (client < 0) {
        continue;
      }
      const std::scoped_lock lock{mutex_};
      connections_.emplace_back([this, client]() { serve(client); });
    }
  }

  static bool write_all(int fd, const std::string &data) {
    std::size_t written{0U};
    while (written < data.size()) {
      const auto result{::write(fd, data.data() + written, data.size() - written)};
      if (result <= 0) {
        return false;
      }
      written += static_cast<std::size_t>(result);
    }
    return true;
  }

  // a packet to PBS, numbered in the dump's own sequence (the proxy may
  // leave packets out); 'part': only the first bytes of the payload
  static bool send(connection_state &state, const std::string &payload,
                   std::size_t part = std::string::npos) {
    state.sequence = static_cast<std::uint8_t>(state.sequence + 1U);
    std::string packet(4U, '\0');
    packet[0] = static_cast<char>(payload.size() & 0xFFU);
    packet[1] = static_cast<char>((payload.size() >> 8U) & 0xFFU);
    packet[2] = static_cast<char>((payload.size() >> 16U) & 0xFFU);
    packet[3] = static_cast<char>(state.sequence);
    packet += payload.substr(0U, part);
    return write_all(state.client, packet);
  }

  static bool send_all(connection_state &state, const std::vector<std::string> &payloads) {
    return std::ranges::all_of(payloads,
                               [&state](const std::string &payload) { return send(state, payload); });
  }

  void serve(int client) {
    const int upstream{::socket(AF_INET, SOCK_STREAM, 0)};
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<std::uint16_t>(settings().port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    if (upstream < 0 || ::connect(upstream, reinterpret_cast<sockaddr *>(&address),
                                  sizeof address) != 0) {
      ::close(client);
      if (upstream >= 0) {
        ::close(upstream);
      }
      return;
    }
    connection_state state{.client = client, .upstream = upstream};
    std::array<std::string, 2> incoming;
    std::array<char, 65536> buffer{};
    std::array<pollfd, 2> fds{pollfd{.fd = client, .events = POLLIN, .revents = 0},
                              pollfd{.fd = upstream, .events = POLLIN, .revents = 0}};
    bool open{true};
    while (!stop_ && open) {
      if (::poll(fds.data(), fds.size(), 50) <= 0) {
        continue;
      }
      for (std::size_t i{0U}; i < fds.size() && open; ++i) {
        if ((fds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
          continue;
        }
        const auto count{::read(fds[i].fd, buffer.data(), buffer.size())};
        if (count <= 0) {
          open = false;
          break;
        }
        auto &bytes{incoming[i]};
        bytes.append(buffer.data(), static_cast<std::size_t>(count));
        while (open && bytes.size() >= 4U) {
          const std::size_t length{std::size_t{static_cast<std::uint8_t>(bytes[0])} |
                                   (std::size_t{static_cast<std::uint8_t>(bytes[1])} << 8U) |
                                   (std::size_t{static_cast<std::uint8_t>(bytes[2])} << 16U)};
          if (bytes.size() < 4U + length) {
            break;
          }
          const auto packet{bytes.substr(0U, 4U + length)};
          bytes.erase(0U, 4U + length);
          open = i == 0U ? to_server(state, packet) : to_client(state, packet);
        }
      }
    }
    ::shutdown(client, SHUT_WR);
    ::close(client);
    ::close(upstream);
  }

  static bool to_server(connection_state &state, const std::string &packet) {
    // COM_BINLOG_DUMP / COM_BINLOG_DUMP_GTID: the server's answers are the dump
    if (packet.size() > 4U && packet[3] == '\0' &&
        (packet[4] == '\x12' || packet[4] == '\x1e')) {
      state.dumping = true;
      state.sequence = 0U;
    }
    return write_all(state.upstream, packet);
  }

  bool to_client(connection_state &state, const std::string &packet) {
    if (!state.dumping) {
      return write_all(state.client, packet);
    }
    const auto length{packet.size() - 4U};
    const auto payload{packet.substr(4U)};
    const bool event{!state.continuation && length != 0xFFFFFFU && payload.size() >= 24U &&
                     payload[0] == '\0'};
    if (!event || fired_) {
      state.continuation = length == 0xFFFFFFU;
      const auto held{std::exchange(state.held, {})};
      return send_all(state, held) && send(state, payload);
    }
    const auto code{static_cast<std::uint8_t>(payload[5])};
    if (state.held.empty()) {
      if (code != gtid_event && code != anonymous_gtid_event) {
        return send(state, payload);
      }
      // transaction_length_field / write_length: D42
      const auto field{transaction_length_field(payload.substr(1U))};
      if (!field) {
        return send(state, payload);
      }
      state.remaining = static_cast<std::int64_t>(field->value);
    }
    state.held.push_back(payload);
    state.remaining -= static_cast<std::int64_t>(payload.size() - 1U);
    if (state.remaining > 0 && state.held.size() < 1000U) {
      return true;
    }
    const auto transaction{std::exchange(state.held, {})};
    const bool target{std::ranges::any_of(transaction, [](const std::string &held) {
      return held.find(cut_target_marker) != std::string::npos;
    })};
    if (!target || state.remaining != 0 || fired_.exchange(true)) {
      return send_all(state, transaction);
    }
    return attack(state, transaction);
  }

  void set(std::string &field, const std::string &text) {
    const std::scoped_lock lock{mutex_};
    field = text;
  }

  bool attack(connection_state &state, std::vector<std::string> transaction) {
    std::vector<std::uint8_t> codes;
    std::uint64_t true_length{0U};
    std::string shape;
    for (const auto &payload : transaction) {
      codes.push_back(static_cast<std::uint8_t>(payload[5]));
      true_length += payload.size() - 1U;
      shape += (shape.empty() ? "" : " ") + std::to_string(codes.back());
    }
    std::string report{"target: " + std::to_string(transaction.size()) + " events (types " +
                       shape + "), " + std::to_string(true_length) + " bytes"};
    const bool expected_shape{codes.size() >= 5U && codes[1] == cut_query_event &&
                              codes[2] == cut_table_map_event && codes.back() == cut_xid_event &&
                              packet_crc32_ok(transaction[0])};
    const auto field{transaction_length_field(transaction[0].substr(1U))};
    if (!expected_shape || !field || field->width < 3U) {
      set(error_, report + ": not GTID, BEGIN, TABLE_MAP, ROWS..., XID with CRC32 and a "
                           "multi-byte transaction_length");
      return send_all(state, transaction);
    }
    const auto bytes_before{[&transaction](std::size_t count) {
      std::uint64_t sum{0U};
      for (std::size_t i{0U}; i < count; ++i) {
        sum += transaction[i].size() - 1U;
      }
      return sum;
    }};
    if (!plan_.lie.empty()) {
      const auto value{plan_.lie == "minus1" ? true_length - 1U
                                             : bytes_before(cut_index(codes, plan_.lie))};
      auto event{transaction[0].substr(1U)};
      write_length(event, *field, value);
      auto &gtid{transaction[0]};
      gtid = '\0' + event;
      const auto crc{packet_crc32(gtid)};
      for (std::size_t i{0U}; i < 4U; ++i) {
        gtid[gtid.size() - 4U + i] = static_cast<char>((crc >> (8U * i)) & 0xFFU);
      }
      report += "; transaction_length " + std::to_string(true_length) + " -> " +
                std::to_string(value);
    }
    const auto count{plan_.send == "all" ? transaction.size() : cut_index(codes, plan_.send)};
    report += "; " + std::to_string(count) + " event(s) sent, then " + plan_.then;
    set(report_, report);
    for (std::size_t i{0U}; i < count; ++i) {
      if (!send(state, transaction[i])) {
        return false;
      }
    }
    if (plan_.then == "eof") {
      // the end of a dump as the source sends it
      std::ignore = send(state, std::string{"\xfe\x00\x00\x02\x00", 5U});
      return false;
    }
    if (plan_.then == "half_drop") {
      std::ignore = send(state, transaction[count], transaction[count].size() / 2U);
      return false;
    }
    return plan_.then != "drop"; // go_on, skip: the dump goes on
  }

  cut_plan plan_;
  std::uint16_t port_{};
  int listen_fd_{-1};
  std::atomic<bool> stop_{false};
  std::atomic<bool> fired_{false};
  std::thread acceptor_;
  std::mutex mutex_;
  std::vector<std::thread> connections_;
  std::string report_;
  std::string error_;
};

// the storage's config with connection.port = the proxy, TLS off
std::string cut_proxy_config(const pbs_storage &storage, std::uint16_t port) {
  auto config{json::parse(read_file(storage.config_path)).as_object()};
  auto &connection{config["connection"].as_object()};
  connection["port"] = unsigned{port};
  connection["ssl"] = json::object{{"mode", "disabled"}};
  const auto path{(storage.directory.path() / "config-cut-proxy.json").string()};
  std::ofstream{path} << json::serialize(config);
  return path;
}

// the stored transactions are the first ones of the server, each complete
// and as the server wrote it (normalized_transactions)
void require_stored_transactions_complete(hegel::TestCase &tc, sql_connection &sql,
                                          const server_info &info, const pbs_storage &storage,
                                          const std::string &when) {
  std::vector<normalized_transaction> on_server;
  for (const auto &binlog : server_binlogs(sql)) {
    auto transactions{
        normalized_transactions(server_file(info, binlog.name), "server " + binlog.name)};
    on_server.insert(on_server.end(), std::make_move_iterator(transactions.begin()),
                     std::make_move_iterator(transactions.end()));
  }
  const auto response{list(tc, storage)};
  pbt::require_equal(std::string{response.at("status").as_string()}, std::string{"success"},
                     "list status " + when);
  std::vector<normalized_transaction> stored;
  for (const auto &value : response.at("result").as_array()) {
    const std::string name{value.as_object().at("name").as_string()};
    auto transactions{
        normalized_transactions(storage.plaintext(name), "stored " + name + " " + when)};
    stored.insert(stored.end(), std::make_move_iterator(transactions.begin()),
                  std::make_move_iterator(transactions.end()));
  }
  pbt::require(stored.size() <= on_server.size(),
               when + ": the storage holds " + std::to_string(stored.size()) +
                   " transactions, the server " + std::to_string(on_server.size()));
  for (std::size_t i{0U}; i < stored.size(); ++i) {
    const auto &server_side{on_server[i]};
    const auto &stored_side{stored[i]};
    if (server_side.gtid == stored_side.gtid && server_side.events == stored_side.events) {
      continue;
    }
    std::string detail{"server " + transaction_label(server_side, i) + ", stored " +
                       transaction_label(stored_side, i)};
    for (std::size_t e{0U}; e < std::min(server_side.events.size(), stored_side.events.size());
         ++e) {
      if (server_side.events[e] != stored_side.events[e]) {
        detail += "; event " + std::to_string(e) + ": " +
                  first_difference(server_side.events[e], stored_side.events[e]);
        break;
      }
    }
    pbt::fail(when + ": the storage holds a transaction that is not the source's "
                     "(cut short or altered): " + detail);
  }
}

// D89: the stored binlogs as a consumer (mysqlbinlog | mysql, a replica)
// reads them: every transaction ends inside the binlog file that holds its
// GTID event - with an XID, a COMMIT or a DDL query. A GTID + BEGIN (+ rows)
// left at the end of a file is followed by the next file's
// FORMAT_DESCRIPTION, and consumers roll it back without an error (Hrvoje's
// ticket 82 update of 2026-12-07, since PBS-165 a new fetch opens a new
// binlog). Returns "" or the first such file and transaction.
std::string first_dangling_transaction(const pbs_storage &storage,
                                       const std::vector<std::string> &names) {
  for (const auto &name : names) {
    const auto data{storage.plaintext(name)};
    if (data.size() <= 4U) {
      continue;
    }
    const auto walked{walk(data, "stored " + name)};
    const std::size_t footer{walked.checksummed ? 4U : 0U};
    bool open{false};
    std::size_t events_in_open{0U};
    std::string open_gtid;
    std::size_t untagged{0U};
    for (std::size_t i{0U}; i < walked.types.size(); ++i) {
      const auto type{walked.types[i]};
      const auto offset{walked.offsets[i]};
      const auto end{i + 1U < walked.offsets.size() ? walked.offsets[i + 1U] : data.size()};
      if (type == gtid_event || type == gtid_tagged_event || type == anonymous_gtid_event) {
        open = true;
        events_in_open = 1U;
        open_gtid = type == gtid_event ? walked.untagged_gtids[untagged++]
                                       : std::string{"tagged / anonymous"};
        continue;
      }
      if (!open) {
        continue;
      }
      ++events_in_open;
      if (type == cut_xid_event) {
        open = false;
      } else if (type == cut_query_event) {
        // QUERY body: post-header 13 bytes (db name length at 8, status
        // variables length at 11), status variables, db name + NUL, query
        const std::size_t body{offset + 19U};
        if (end < body + 13U + footer) {
          continue;
        }
        const std::size_t db_length{static_cast<unsigned char>(data[body + 8U])};
        const std::size_t status_length{static_cast<unsigned char>(data[body + 11U]) |
                                        (static_cast<std::size_t>(
                                             static_cast<unsigned char>(data[body + 12U]))
                                         << 8U)};
        const std::size_t query{body + 13U + status_length + db_length + 1U};
        const std::string text{query + footer <= end
                                   ? data.substr(query, end - footer - query)
                                   : std::string{}};
        if (text != "BEGIN") {
          open = false;  // COMMIT, or a DDL (a transaction on its own)
        }
      }
    }
    if (open) {
      return name + " ends inside transaction " + open_gtid + " (" +
             std::to_string(events_in_open) + " event(s), no XID / COMMIT)";
    }
  }
  return {};
}

void cut_transaction_case(hegel::TestCase &tc, bool lie, bool consumer_view = false) {
  server_session server;
  start_case(tc, server);
  // D89 (consumer_view): GTID mode, where the run after the attack reports
  // success (Hrvoje's ticket 82)
  auto options{consumer_view ? draw_options(tc, true) : draw_options(tc)};
  const bool pull{tc.draw("attacked_pull", gs::integers<int>({.min_value = 0, .max_value = 2})) ==
                  0};
  if (pull) {
    // a running pull writes to the storage at checkpoints only
    options.checkpoint_size = "1";
  }
  const auto plan{draw_cut_plan(tc, lie)};
  pbt::note(tc, "binlog_server: " + describe(options) + "; attacked run: " +
                    (pull ? "pull" : "fetch") + "; target: " + describe(plan));
  const auto storage{make_storage(options)};
  const auto insert{[&server](const std::string &label, int count) {
    for (int i{0}; i < count; ++i) {
      server.sql.exec("INSERT INTO pbt.t1 (v, b) VALUES (" + std::to_string(i) + ", '" + label +
                      "')");
    }
  }};
  insert("before", 2);
  fetch(tc, *storage);
  insert("pre", 1);
  const auto rows{tc.draw("target_rows", gs::integers<int>({.min_value = 2, .max_value = 4}))};
  const auto row_size{
      tc.draw("target_row_size", gs::sampled_from<std::size_t>({300U, 3000U}))};
  std::string values;
  for (int i{0}; i < rows; ++i) {
    values += std::string{i == 0 ? "" : ", "} + "(" + std::to_string(i) + ", CONCAT('" +
              std::string{cut_target_marker} + "', REPEAT('T', " + std::to_string(row_size) +
              ")))";
  }
  server.sql.exec("INSERT INTO pbt.t1 (v, b) VALUES " + values);
  insert("post", 2);

  transaction_cut_proxy proxy{plan};
  const auto proxied{cut_proxy_config(*storage, proxy.port())};
  background_run attacked{{pull ? "pull" : "fetch", proxied}};
  const auto [result, in_time]{[&]() {
    if (!pull) {
      return attacked.wait_for(std::chrono::seconds{60});
    }
    const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{30}};
    while (!proxy.fired() && std::chrono::steady_clock::now() < deadline && !attacked.poll()) {
      wait_ms(50U);
    }
    // what pull stores of it, and its reconnects
    wait_ms(4000U);
    attacked.send(SIGTERM);
    return attacked.wait_for(std::chrono::seconds{20});
  }()};
  pbt::note(tc, "proxy: " + proxy.report());
  pbt::note(tc, std::string{"attacked "} + (pull ? "pull" : "fetch") + ": " +
                    (in_time ? result.describe() : std::string{"killed after the time limit"}));
  if (!in_time || result.signaled) {
    pbt::note(tc, "binlog_server log:" + log_tail(*storage));
  }
  pbt::require(proxy.error().empty(), "the proxy could not cut the target: " + proxy.error());
  pbt::require(proxy.fired(), "the dump through the proxy never reached the target transaction");
  pbt::require(in_time, std::string{"the attacked "} + (pull ? "pull did not stop" : "fetch did not end") +
                            " in time");
  pbt::require(!result.signaled, "the attacked run crashed (" + result.describe() + ")");
  if (consumer_view) {
    // D55 checks the stub itself; here: what the next successful run
    // leaves for consumers
    const auto names{listed_names(tc, *storage)};
    const auto dangling{first_dangling_transaction(*storage, names)};
    pbt::note(tc, "after the attacked run: stored " + joined(names) +
                      (dangling.empty() ? std::string{"- no dangling transaction"}
                                        : "- " + dangling));
  } else {
    require_stored_transactions_complete(tc, server.sql, server.info, *storage,
                                         "after the attacked run");
  }

  pbt::note(tc, "one more transaction, then fetch without the proxy");
  insert("after", 1);
  auto honest{run({"fetch", storage->config_path})};
  if (honest.signaled || honest.exit_code != 0) {
    pbt::note(tc, "fetch without the proxy: " + honest.describe() + ", once more");
    honest = run({"fetch", storage->config_path});
  }
  if (honest.signaled || honest.exit_code != 0) {
    pbt::note(tc, "binlog_server log:" + log_tail(*storage));
  }
  pbt::require(!honest.signaled && honest.exit_code == 0,
               "fetch without the proxy after the attacked run failed twice (" +
                   honest.describe() + ")");
  if (consumer_view) {
    const auto names{listed_names(tc, *storage)};
    const auto dangling{first_dangling_transaction(*storage, names)};
    if (!dangling.empty()) {
      pbt::note(tc, "stored binlogs: " + joined(names));
      pbt::fail("fetch reported success, but the stored " + dangling +
                ": a consumer meets the next binlog's FORMAT_DESCRIPTION and rolls the "
                "transaction back without an error");
    }
  }
  require_storage_matches_server(tc, server.sql, server.info, *storage);
}

} // namespace

// D54: the connection to the source ends in the middle of a transaction
// (an EOF packet, a closed connection, half an event): nothing of it is
// stored; the next fetch stores it whole. Guards Hrvoje's ticket 83.
BOOST_AUTO_TEST_CASE(CutOffTransactionIsNotStoredMySQL) {
  pbt::check([](hegel::TestCase &tc) { cut_transaction_case(tc, false); },
             {.test_cases = 15U, .slow = true});
}

// D55: a lowered transaction_length (CRC32 fixed) does not make PBS store
// the first events of a transaction as all of it. Hrvoje's ticket 82.
BOOST_AUTO_TEST_CASE(LoweredTransactionLengthIsNotStoredMySQL) {
  pbt::check([](hegel::TestCase &tc) { cut_transaction_case(tc, true); },
             {.test_cases = 20U, .slow = true});
}

// D89: after the attack of D55 in GTID mode, a fetch that reports success
// leaves no stored binlog ending inside a transaction (what mysqlbinlog |
// mysql and replicas silently roll back). Hrvoje's ticket 82 update of
// 2026-12-07 (PBS-148, worse since PBS-165).
BOOST_AUTO_TEST_CASE(LoweredTransactionLengthLeavesNoDanglingTransactionMySQL) {
  pbt::check([](hegel::TestCase &tc) { cut_transaction_case(tc, true, true); },
             {.test_cases = 15U, .slow = true});
}

// ---------------------------------------------------------------------------
// D56: the collector's memory and the size of what it collects (Hrvoje's
// ticket 87)
// ---------------------------------------------------------------------------

// The source writes 256 or 384 MiB into one binlog (max_binlog_size 1G;
// rewrite mode: file_size 1G), as 1 MiB transactions or as one transaction
// of 1 MiB rows. A fetch of it may use at most 96 MiB more memory (peak
// resident set size, /proc/<pid>/status VmHWM sampled every 10 ms) than a
// fetch of a single 1 MiB transaction into the same storage, with any
// checkpoint setting (none, checkpoint_size 1M, checkpoint_interval 1s);
// the storage then matches the server. Sanitizer builds keep freed memory
// in a quarantine (256 MiB by default for ASan): the runs get a 1 MiB one.
// Hrvoje's ticket 87 (PBS-163): storage::write_event() keeps everything
// since the last checkpoint in event_buffer_, and an unfinished transaction
// always - without checkpoint settings a whole binlog, and a transaction
// that never ends without limit, until std::bad_alloc.

namespace {

// the environment variable 'name' set to 'value' for the processes started
// while this object lives
class scoped_environment {
public:
  scoped_environment(std::string name, const std::string &value) : name_{std::move(name)} {
    if (const char *old{std::getenv(name_.c_str())}; old != nullptr) {
      old_ = old;
    }
    ::setenv(name_.c_str(), value.c_str(), 1);
  }
  scoped_environment(const scoped_environment &) = delete;
  scoped_environment &operator=(const scoped_environment &) = delete;
  scoped_environment(scoped_environment &&) = delete;
  scoped_environment &operator=(scoped_environment &&) = delete;
  ~scoped_environment() {
    if (old_) {
      ::setenv(name_.c_str(), old_->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }

private:
  std::string name_;
  std::optional<std::string> old_;
};

// the peak resident set size of a running process in KiB (0: gone)
std::uint64_t peak_rss_kib(pid_t pid) {
  std::ifstream status{"/proc/" + std::to_string(pid) + "/status"};
  for (std::string line; std::getline(status, line);) {
    if (line.starts_with("VmHWM:")) {
      return std::stoull(line.substr(6U));
    }
  }
  return 0U;
}

struct measured_run {
  run_result result;
  bool in_time{};
  std::uint64_t peak_kib{};
};

measured_run run_measured(const std::vector<std::string> &arguments,
                          std::chrono::seconds timeout) {
  background_run process{arguments};
  std::uint64_t peak{0U};
  const auto deadline{std::chrono::steady_clock::now() + timeout};
  while (std::chrono::steady_clock::now() < deadline) {
    if (const auto result{process.poll()}; result) {
      return {*result, true, peak};
    }
    peak = std::max(peak, peak_rss_kib(process.pid()));
    wait_ms(10U);
  }
  const auto [result, in_time]{process.wait_for(std::chrono::milliseconds{0})};
  return {result, in_time, peak};
}

} // namespace

BOOST_AUTO_TEST_CASE(CollectorMemoryDoesNotGrowWithDataMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        server.sql.exec("SET GLOBAL max_binlog_size = 1073741824");
        auto options{draw_options(tc)};
        options.checkpoint_size.reset();
        options.checkpoint_interval.reset();
        const auto checkpointing{tc.draw(
            "checkpointing", gs::sampled_from<std::string>(
                                 {"no checkpoint settings", "checkpoint_size 1M",
                                  "checkpoint_interval 1s"}))};
        if (checkpointing == "checkpoint_size 1M") {
          options.checkpoint_size = "1M";
        } else if (checkpointing == "checkpoint_interval 1s") {
          options.checkpoint_interval = "1s";
        }
        if (options.gtid_mode) {
          // a rotation also writes the buffer: one stored binlog
          options.rewrite_file_size = "1G";
        }
        const auto mib{tc.draw("source_mib", gs::sampled_from<std::uint64_t>({256U, 384U}))};
        const bool one_transaction{tc.draw("one_transaction", gs::booleans())};
        const std::string shape{one_transaction ? "one transaction of " + std::to_string(mib) +
                                                      " 1 MiB rows"
                                                : std::to_string(mib) + " transactions of 1 MiB"};
        pbt::note(tc, "binlog_server: " + describe(options) + "; source: " + shape);
        const auto storage{make_storage(options)};
        const std::string row{"INSERT INTO pbt.t1 (v, b) VALUES (1, REPEAT('m', 1048576))"};
        server.sql.exec(row);
        const char *asan_now{std::getenv("ASAN_OPTIONS")};
        const scoped_environment small_quarantine{
            "ASAN_OPTIONS", std::string{asan_now != nullptr ? asan_now : ""} +
                                ":quarantine_size_mb=1:thread_local_quarantine_size_kb=64"};
        const auto baseline{run_measured({"fetch", storage->config_path}, std::chrono::seconds{120})};
        pbt::require(baseline.in_time && !baseline.result.signaled && baseline.result.exit_code == 0,
                     "fetch of one 1 MiB transaction failed (" + baseline.result.describe() + ")");
        if (one_transaction) {
          server.sql.exec("BEGIN");
        }
        for (std::uint64_t i{0U}; i < mib; ++i) {
          server.sql.exec(row);
        }
        if (one_transaction) {
          server.sql.exec("COMMIT");
        }
        const auto measured{run_measured({"fetch", storage->config_path}, std::chrono::seconds{900})};
        const auto growth_mib{
            (measured.peak_kib > baseline.peak_kib ? measured.peak_kib - baseline.peak_kib : 0U) /
            1024U};
        pbt::note(tc, "peak RSS: " + std::to_string(baseline.peak_kib / 1024U) +
                          " MiB fetching 1 MiB, " + std::to_string(measured.peak_kib / 1024U) +
                          " MiB fetching " + std::to_string(mib) + " MiB more (" +
                          measured.result.describe() + ")");
        if (!measured.in_time || measured.result.signaled || measured.result.exit_code != 0) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage));
        }
        pbt::require(measured.in_time, "fetch of " + std::to_string(mib) + " MiB did not end in 900 s");
        pbt::require(!measured.result.signaled && measured.result.exit_code == 0,
                     "fetch of " + std::to_string(mib) + " MiB failed (" +
                         measured.result.describe() + ")");
        pbt::require(growth_mib <= 96U,
                     "fetch of " + shape + " (" + checkpointing + ") used " +
                         std::to_string(growth_mib) +
                         " MiB more memory than a fetch of one 1 MiB transaction (bound 96 MiB)");
        require_storage_matches_server(tc, server.sql, server.info, *storage);
      },
      {.test_cases = 6U, .slow = true});
}

// ---------------------------------------------------------------------------
// D57: the default connection to the source (Hrvoje's ticket 60)
// ---------------------------------------------------------------------------

// Without an 'ssl' section PBS connects like the MySQL client with
// --ssl-mode=PREFERRED: TLS when the server offers it, any certificate
// accepted, and plaintext when it does not (or a man in the middle strips
// CLIENT_SSL from the greeting). Hrvoje's ticket 60 (PBS-134): by default a
// man in the middle captures the replication password (caching_sha2_password
// full authentication over its own TLS) and can rewrite the binlog stream
// (PBT-080, PBT-079, ...). The property states the secure default: without
// an 'ssl' section, fetch does not replicate from a source whose identity
// it has not verified. The source shows what a man in the middle would: a
// certificate of the test CA (which PBS has not been told to trust) for
// 127.0.0.1 or for another name, or no TLS at all. A fix that only makes
// the default 'required' still fails the certificate cases.
// When PBS-134 is fixed, D22's model of "no 'ssl' section" (preferred)
// changes with it.
BOOST_AUTO_TEST_CASE(UnverifiedSourceIsRefusedByDefaultMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto kind{static_cast<server_tls_kind>(
            tc.draw("server_tls", gs::integers<int>({.min_value = 0, .max_value = 2})))};
        const server_tls_setup tls{server.sql, kind, "TLSv1.2,TLSv1.3"};
        auto options{draw_options(tc)};
        options.ssl.reset();
        options.tls.reset();
        pbt::note(tc, "binlog_server: " + describe(options) + " (no 'ssl' section); source: " +
                          describe(kind));
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        background_run fetch_run{{"fetch", storage->config_path}};
        const auto [result, in_time]{fetch_run.wait_for(std::chrono::seconds{60})};
        pbt::note(tc, "fetch: " + (in_time ? result.describe() : std::string{"killed after 60 s"}));
        pbt::require(in_time, "fetch did not end within 60 s");
        pbt::require(!result.signaled, "fetch crashed (" + result.describe() + ")");
        pbt::require(result.exit_code != 0,
                     "fetch without an 'ssl' section replicated from a source whose identity it "
                     "did not verify (" +
                         describe(kind) + ") and exited 0");
      },
      {.test_cases = 6U, .slow = true});
}

// ---------------------------------------------------------------------------
// D58 - D60: binlog names chosen by the source (Hrvoje's tickets 59, 69, 70)
// ---------------------------------------------------------------------------

// In position mode 'fetch' / 'pull' name the stored binlogs after the
// ROTATE events the source sends. A proxy between PBS and the source (TLS
// off, as a man in the middle on an unverified connection - PBT-082 - or a
// compromised source) rewrites the binlog name of the ROTATE events that
// announce the source's next binlog (the closing one at the end of the
// current binlog and the artificial one that starts the next), fixing the
// event size, its log_pos, the CRC32 footer and the packet length. Each
// case: fetch stores the source's binlogs directly and the stored files are
// recorded; the source runs FLUSH BINARY LOGS and commits; fetch resumes
// through the proxy. Whatever that fetch does (it may refuse the name):
//  - every binlog stored before keeps its data (it may only grow at its
//    end), metadata.json is unchanged, binlog.index only grows;
//  - every stored binlog holds at most one FORMAT_DESCRIPTION event;
//  - the storage still opens ('list'), lists no name with a control
//    character, and a direct fetch afterwards does not refuse the storage
//    itself (it may fail because the source has no binlog of a fake name).
// D58 (ticket 59, PBS-131): names with a NUL byte (the C file API stops
// there: 'binlog.000001\0.N', 'metadata.json\0.N', 'binlog.index\0.N'),
// a line feed ('binlog.000077\nbinlog.N'), a base name '..' or of 3000
// bytes. D59 (ticket 69, PBS-144): the current binlog announced again (its
// own name), which appends a second preamble to it. D60 (ticket 70,
// PBS-158): a lower sequence number ('binlog.000002') for a storage that
// starts after the source purged its first binlogs, which the next start
// takes for the leftover of a purge.

namespace {

constexpr std::uint8_t renamed_rotate_event{4U};

// the name as text for a message: NUL / line feed / other control bytes
// spelled out, long names shortened
std::string printable_name(const std::string &name) {
  std::string result;
  for (const char c : name) {
    const auto byte{static_cast<unsigned char>(c)};
    if (byte == 0U) {
      result += "\\0";
    } else if (byte == '\n') {
      result += "\\n";
    } else if (byte < 0x20U || byte >= 0x7FU) {
      result += "\\x" + std::string{"0123456789abcdef"[byte >> 4U]} +
                std::string{"0123456789abcdef"[byte & 0x0FU]};
    } else {
      result += c;
    }
  }
  return result.size() > 80U ? result.substr(0U, 40U) + "...(" + std::to_string(name.size()) +
                                   " bytes)..." + result.substr(result.size() - 20U)
                             : result;
}

// the ROTATE events (in a dump packet) that name 'from' name 'to' instead:
// event size, log_pos (when not 0), CRC32 footer (when the stream has one)
// fixed; counts the events it rewrote
class rotate_renamer {
public:
  rotate_renamer(std::string from, std::string to) : from_{std::move(from)}, to_{std::move(to)} {}

  std::string operator()(const std::string &payload) {
    constexpr std::size_t name_at{1U + 19U + 8U};
    if (payload.size() < name_at || payload[0] != '\0' ||
        static_cast<std::uint8_t>(payload[5]) != renamed_rotate_event) {
      return payload;
    }
    const bool crc{packet_crc32_ok(payload) && payload.size() >= name_at + 4U};
    const std::size_t footer{crc ? 4U : 0U};
    if (payload.substr(name_at, payload.size() - name_at - footer) != from_) {
      return payload;
    }
    std::string result{payload.substr(0U, name_at) + to_ + std::string(footer, '\0')};
    const auto old_size{static_cast<std::uint32_t>(payload.size() - 1U)};
    const auto new_size{static_cast<std::uint32_t>(result.size() - 1U)};
    put_le32(result, 1U + 9U, new_size);
    if (const auto log_pos{le32(result, 1U + 13U)}; log_pos != 0U) {
      put_le32(result, 1U + 13U, log_pos - old_size + new_size);
    }
    if (crc) {
      put_le32(result, result.size() - 4U, packet_crc32(result));
    }
    ++renamed_;
    return result;
  }

  [[nodiscard]] std::size_t renamed() const { return renamed_; }

private:
  std::string from_;
  std::string to_;
  std::atomic<std::size_t> renamed_{0U};
};

// a TCP proxy in front of the MySQL server that passes everything through,
// except the events of a binlog dump, which the renamer may rewrite (one
// packet in, one out)
class binlog_dump_proxy {
public:
  explicit binlog_dump_proxy(std::shared_ptr<rotate_renamer> rewrite)
      : rewrite_{std::move(rewrite)} {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
      throw std::runtime_error{"dump proxy: socket failed"};
    }
    const int reuse{1};
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = 0;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
    if (::bind(listen_fd_, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0 ||
        ::listen(listen_fd_, 16) != 0) {
      ::close(listen_fd_);
      throw std::runtime_error{"dump proxy: bind / listen failed"};
    }
    socklen_t length{sizeof address};
    ::getsockname(listen_fd_, reinterpret_cast<sockaddr *>(&address), &length);
    // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
    port_ = ntohs(address.sin_port);
    acceptor_ = std::thread{[this]() { accept_loop(); }};
  }
  binlog_dump_proxy(const binlog_dump_proxy &) = delete;
  binlog_dump_proxy &operator=(const binlog_dump_proxy &) = delete;
  binlog_dump_proxy(binlog_dump_proxy &&) = delete;
  binlog_dump_proxy &operator=(binlog_dump_proxy &&) = delete;
  ~binlog_dump_proxy() {
    stop_ = true;
    acceptor_.join();
    std::vector<std::thread> connections;
    {
      const std::scoped_lock lock{mutex_};
      connections.swap(connections_);
    }
    for (auto &connection : connections) {
      connection.join();
    }
    ::close(listen_fd_);
  }

  [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

private:
  void accept_loop() {
    while (!stop_) {
      pollfd waiting{.fd = listen_fd_, .events = POLLIN, .revents = 0};
      if (::poll(&waiting, 1, 50) <= 0) {
        continue;
      }
      const int client{::accept(listen_fd_, nullptr, nullptr)};
      if (client < 0) {
        continue;
      }
      const std::scoped_lock lock{mutex_};
      connections_.emplace_back([this, client]() { serve(client); });
    }
  }

  static bool write_all(int fd, const std::string &data) {
    std::size_t written{0U};
    while (written < data.size()) {
      const auto result{::write(fd, data.data() + written, data.size() - written)};
      if (result <= 0) {
        return false;
      }
      written += static_cast<std::size_t>(result);
    }
    return true;
  }

  void serve(int client) {
    const int upstream{::socket(AF_INET, SOCK_STREAM, 0)};
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<std::uint16_t>(settings().port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    if (upstream < 0 || ::connect(upstream, reinterpret_cast<sockaddr *>(&address),
                                  sizeof address) != 0) {
      ::close(client);
      if (upstream >= 0) {
        ::close(upstream);
      }
      return;
    }
    bool dumping{false};
    bool continuation{false};
    std::array<std::string, 2> incoming;
    std::array<char, 65536> buffer{};
    std::array<pollfd, 2> fds{pollfd{.fd = client, .events = POLLIN, .revents = 0},
                              pollfd{.fd = upstream, .events = POLLIN, .revents = 0}};
    bool open{true};
    while (!stop_ && open) {
      if (::poll(fds.data(), fds.size(), 50) <= 0) {
        continue;
      }
      for (std::size_t i{0U}; i < fds.size() && open; ++i) {
        if ((fds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
          continue;
        }
        const auto count{::read(fds[i].fd, buffer.data(), buffer.size())};
        if (count <= 0) {
          open = false;
          break;
        }
        auto &bytes{incoming[i]};
        bytes.append(buffer.data(), static_cast<std::size_t>(count));
        while (open && bytes.size() >= 4U) {
          const std::size_t length{std::size_t{static_cast<std::uint8_t>(bytes[0])} |
                                   (std::size_t{static_cast<std::uint8_t>(bytes[1])} << 8U) |
                                   (std::size_t{static_cast<std::uint8_t>(bytes[2])} << 16U)};
          if (bytes.size() < 4U + length) {
            break;
          }
          auto packet{bytes.substr(0U, 4U + length)};
          bytes.erase(0U, 4U + length);
          if (i == 0U) {
            // COM_BINLOG_DUMP / COM_BINLOG_DUMP_GTID: the answers are the dump
            if (packet.size() > 4U && packet[3] == '\0' &&
                (packet[4] == '\x12' || packet[4] == '\x1e')) {
              dumping = true;
            }
            open = write_all(upstream, packet);
            continue;
          }
          if (dumping && !continuation && length != 0xFFFFFFU) {
            // one packet in, one out: the sequence number stays
            const auto payload{(*rewrite_)(packet.substr(4U))};
            packet.resize(4U);
            packet[0] = static_cast<char>(payload.size() & 0xFFU);
            packet[1] = static_cast<char>((payload.size() >> 8U) & 0xFFU);
            packet[2] = static_cast<char>((payload.size() >> 16U) & 0xFFU);
            packet += payload;
          }
          continuation = dumping && length == 0xFFFFFFU;
          open = write_all(client, packet);
        }
      }
    }
    ::shutdown(client, SHUT_WR);
    ::close(client);
    ::close(upstream);
  }

  std::shared_ptr<rotate_renamer> rewrite_;
  std::uint16_t port_{};
  int listen_fd_{-1};
  std::atomic<bool> stop_{false};
  std::thread acceptor_;
  std::mutex mutex_;
  std::vector<std::thread> connections_;
};

} // namespace

namespace {

// the FORMAT_DESCRIPTION events of a stored (plain) binlog, walked by the
// event sizes only
std::size_t format_descriptions(const std::string &data) {
  std::size_t count{0U};
  std::size_t offset{4U};
  while (offset + 19U <= data.size()) {
    const auto size{le32(data, offset + 9U)};
    if (static_cast<std::uint8_t>(data[offset + 4U]) == format_description_event) {
      ++count;
    }
    if (size < 19U) {
      break;
    }
    offset += size;
  }
  return count;
}

bool is_binlog_data_name(const std::string &name) {
  const auto dot{name.rfind('.')};
  return dot != std::string::npos && name.size() - dot == 7U &&
         std::all_of(name.begin() + static_cast<std::ptrdiff_t>(dot) + 1, name.end(),
                     [](char c) { return c >= '0' && c <= '9'; });
}

std::map<std::string, std::string> storage_files(const pbs_storage &storage) {
  std::map<std::string, std::string> result;
  for (const auto &entry : fs::directory_iterator{storage.vault()}) {
    if (entry.is_regular_file()) {
      result[entry.path().filename().string()] = read_file(entry.path());
    }
  }
  return result;
}

void hostile_binlog_name_case(hegel::TestCase &tc, const std::vector<std::string> &attacks) {
  server_session server;
  start_case(tc, server);
  const auto attack{tc.draw("attack", gs::sampled_from(attacks))};
  auto options{draw_options(tc, false)};
  options.encryption.reset();
  pbt::note(tc, "binlog_server: " + describe(options));
  const auto storage{make_storage(options)};
  const auto insert{[&server]() {
    server.sql.exec("INSERT INTO pbt.t1 (v, b) VALUES (1, 'hostile-name')");
  }};
  if (attack == "lower_sequence") {
    // a storage that starts after the source purged its first binlogs
    for (int i{0}; i < 4; ++i) {
      insert();
      server.sql.exec("FLUSH BINARY LOGS");
    }
    insert();
    const auto current{server_binlogs(server.sql).back().name};
    server.sql.exec("PURGE BINARY LOGS TO '" + current + "'");
    pbt::note(tc, "the source purged its binlogs before " + current);
  } else {
    pbt::note(tc, "workload:");
    apply_all(tc, server.sql, draw_workload(tc, server.info, 3U));
    insert();
  }
  fetch(tc, *storage);
  const auto before{storage_files(*storage)};
  const auto stored_names{listed_names(tc, *storage)};
  const auto current{server_binlogs(server.sql).back().name};
  server.sql.exec("FLUSH BINARY LOGS");
  const auto next{server_binlogs(server.sql).back().name};
  insert();
  insert();
  const auto suffix{next.substr(next.rfind('.'))};
  std::string hostile;
  if (attack == "nul_existing_binlog") {
    hostile = stored_names.front() + '\0' + suffix;
  } else if (attack == "nul_metadata") {
    hostile = std::string{"metadata.json"} + '\0' + suffix;
  } else if (attack == "nul_index") {
    hostile = std::string{"binlog.index"} + '\0' + suffix;
  } else if (attack == "newline") {
    hostile = "binlog.000077\nbinlog" + suffix;
  } else if (attack == "dot_dot") {
    hostile = ".." + suffix;
  } else if (attack == "long_name") {
    hostile = std::string(3000U, 'b') + suffix;
  } else if (attack == "reannounce") {
    hostile = current;
  } else {
    hostile = "binlog.000002";
  }
  pbt::note(tc, "the source rotates from " + current + " to " + next +
                    "; the proxy names that binlog '" + printable_name(hostile) + "' (" +
                    attack + ")");
  auto renamer{std::make_shared<rotate_renamer>(next, hostile)};
  binlog_dump_proxy proxy{renamer};
  const auto proxied{cut_proxy_config(*storage, proxy.port())};
  background_run attacked{{"fetch", proxied}};
  const auto [result, in_time]{attacked.wait_for(std::chrono::seconds{60})};
  pbt::note(tc, "fetch through the proxy: " +
                    (in_time ? result.describe() : std::string{"killed after 60 s"}) + ", " +
                    std::to_string(renamer->renamed()) + " ROTATE event(s) renamed");
  pbt::require(in_time, "fetch through the proxy did not end within 60 s");
  pbt::require(!result.signaled, "fetch crashed on the binlog name '" + printable_name(hostile) +
                                     "' (" + result.describe() + ")");
  pbt::require(renamer->renamed() > 0U, "the dump through the proxy announced no " + next);

  const auto after{storage_files(*storage)};
  pbt::note(tc, "storage after: " + joined(vault_objects(*storage)));
  const std::string named{"after the source named its next binlog '" + printable_name(hostile) +
                          "' (" + attack + ")"};
  for (const auto &[name, content] : before) {
    const auto found{after.find(name)};
    pbt::require(found != after.end(), named + ": " + name + " is gone from the storage");
    const auto &now{found->second};
    if (name == "metadata.json") {
      pbt::require(now == content, named + ": metadata.json was changed");
    } else if (is_binlog_data_name(name) || name == "binlog.index") {
      pbt::require(now.size() >= content.size() && now.starts_with(content),
                   named + ": " + name + " lost its data (" + std::to_string(content.size()) +
                       " bytes before, " + std::to_string(now.size()) +
                       " now, the old content no longer its prefix)");
    }
  }
  for (const auto &[name, content] : after) {
    if (is_binlog_data_name(name)) {
      const auto count{format_descriptions(content)};
      pbt::require(count <= 1U, named + ": " + name + " holds " + std::to_string(count) +
                                    " FORMAT_DESCRIPTION events (a second preamble appended)");
    }
  }
  const auto listed{run({"list", storage->config_path})};
  pbt::require(!listed.signaled && listed.exit_code == 0,
               named + ": the storage no longer opens (list: " + listed.describe() + ": " +
                   listed.output.substr(0U, 300U) + ")");
  for (const auto &name : listed_names(tc, *storage)) {
    pbt::require(std::ranges::none_of(name, [](char c) {
                   return static_cast<unsigned char>(c) < 0x20U;
                 }),
                 named + ": the storage lists a binlog named '" + printable_name(name) + "'");
  }
  // the source has no binlog of a fake name, so the next fetch may fail
  // for that reason, but not because the storage itself is refused
  const auto log_before{read_file_if_exists(storage->log()).size()};
  const auto direct{run({"fetch", storage->config_path})};
  const auto whole_log{read_file_if_exists(storage->log())};
  const auto log{whole_log.size() >= log_before ? whole_log.substr(log_before) : whole_log};
  pbt::note(tc, "fetch from the source directly: " + direct.describe());
  if (direct.exit_code != 0) {
    pbt::note(tc, "binlog_server log:" + log_tail(*storage, 8U));
  }
  for (const std::string_view refusal :
       {"binlog index contains", "storage is not empty", "non-existing object"}) {
    const auto at{log.rfind(refusal)};
    pbt::require(direct.exit_code == 0 || at == std::string::npos,
                 named + ": the next fetch refuses the storage (" +
                     log.substr(at == std::string::npos ? 0U : at, 160U) + ")");
  }
}

} // namespace

// D58: names with a NUL byte, a line feed, a base name '..' or 3000 bytes
// long (Hrvoje's ticket 59)
BOOST_AUTO_TEST_CASE(SourceBinlogNamesDoNotTouchOtherFilesMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        hostile_binlog_name_case(tc, {"nul_existing_binlog", "nul_metadata", "nul_index",
                                      "newline", "dot_dot", "long_name"});
      },
      {.test_cases = 18U, .slow = true});
}

// D59: the current binlog announced again after its closing ROTATE
// (Hrvoje's ticket 69)
BOOST_AUTO_TEST_CASE(ReannouncedBinlogGetsNoSecondPreambleMySQL) {
  pbt::check([](hegel::TestCase &tc) { hostile_binlog_name_case(tc, {"reannounce"}); },
             {.test_cases = 8U, .slow = true});
}

// D60: a lower sequence number for a storage that does not start at
// .000001 (Hrvoje's ticket 70)
BOOST_AUTO_TEST_CASE(LowerBinlogSequenceKeepsStorageOpenMySQL) {
  pbt::check([](hegel::TestCase &tc) { hostile_binlog_name_case(tc, {"lower_sequence"}); },
             {.test_cases = 8U, .slow = true});
}

// ---------------------------------------------------------------------------
// D61: binlog data is durable before the metadata that records it (a guard
// of Hrvoje's ticket 19)
// ---------------------------------------------------------------------------

// A power loss (or a kernel crash) loses what is still in the page cache;
// a killed process does not, so the kill -9 properties cannot show it. What
// can be checked is the order that makes a power loss harmless: a binlog
// metadata file (<binlog>.json, written to a .tmp file and renamed into
// place) that records a size S may become visible only after the binlog's
// data has been synced up to S. Otherwise, after a power loss, the binlog
// can be shorter than its metadata says, and the storage no longer opens
// (InconsistentBinlogSizeIsRejected: "size from the binlog metadata is
// bigger than the actual binlog file size").
//
// binlog_server runs with the LD_PRELOAD library pbt_fsync_trace
// (common/fsync_trace.cpp), which records every successful fsync /
// fdatasync (the file and its size at that moment) and rename (the target
// and the "size" its JSON records), in order, also across processes. fetch
// (some rounds) or pull (some workloads, then SIGTERM) runs with any
// checkpoint setting, file storage, both replication modes. For every
// metadata file renamed into place, the size it records must not exceed
// the largest size at which the binlog data file has been synced so far.
// Hrvoje's ticket 19 (PBS-85), fixed upstream in 2b18690 (fsync after
// every stream write); this property keeps it fixed.

namespace {

struct durability_check {
  std::size_t syncs{0U};
  std::size_t publications{0U};
  std::string problem;
};

durability_check check_durability_order(const std::string &trace) {
  durability_check result;
  // by file name: the storage's files have distinct names, and the paths
  // the two kinds of lines carry are spelled differently (/proc/self/fd
  // resolves links, a rename keeps the path it was given)
  std::map<std::string, long long> synced;
  std::istringstream lines{trace};
  for (std::string line; std::getline(lines, line);) {
    std::vector<std::string> fields;
    std::size_t start{0U};
    for (auto tab{line.find('\t')}; tab != std::string::npos; tab = line.find('\t', start)) {
      fields.push_back(line.substr(start, tab - start));
      start = tab + 1U;
    }
    fields.push_back(line.substr(start));
    if (fields.size() == 3U && fields[0] == "fsync") {
      ++result.syncs;
      auto &size{synced[fs::path{fields[1]}.filename().string()]};
      size = std::max(size, std::stoll(fields[2]));
    } else if (fields.size() == 4U && fields[0] == "rename") {
      const auto target{fs::path{fields[2]}.filename().string()};
      const auto recorded{std::stoll(fields[3])};
      if (!target.ends_with(".json") || target == "metadata.json" || recorded < 0) {
        continue;
      }
      ++result.publications;
      const auto data{target.substr(0U, target.size() - 5U)};
      const auto found{synced.find(data)};
      const auto durable{found == synced.end() ? -1LL : found->second};
      if (durable < recorded && result.problem.empty()) {
        result.problem = target + " was renamed into place recording " +
                         std::to_string(recorded) + " bytes while " + data + " was " +
                         (durable < 0 ? std::string{"never synced"}
                                      : "synced only up to " + std::to_string(durable) +
                                            " bytes");
      }
    }
  }
  return result;
}

// a drawn workload and at least one transaction: an empty one stores
// nothing in GTID mode, so no metadata would be written (Jenkins #46)
std::vector<operation> durability_workload(hegel::TestCase &tc, const server_info &info) {
  auto workload{draw_workload(tc, info, 5U)};
  workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
  return workload;
}

} // namespace

BOOST_AUTO_TEST_CASE(BinlogDataIsDurableBeforeItsMetadataMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        options.encryption.reset();  // the data file size is the stored size
        const bool use_pull{tc.draw("pull", gs::booleans())};
        pbt::note(tc, "binlog_server: " + describe(options) + "; " +
                          (use_pull ? "pull" : "fetch"));
        const auto storage{make_storage(options)};
        const auto trace_path{storage->directory.path() / "fsync-trace.log"};
        const auto rounds{tc.draw("rounds", gs::integers<int>({.min_value = 1, .max_value = 3}))};
        {
          const char *asan_now{std::getenv("ASAN_OPTIONS")};
          const char *preload_now{std::getenv("LD_PRELOAD")};
          const scoped_environment asan{
              "ASAN_OPTIONS",
              std::string{asan_now != nullptr ? asan_now : ""} + ":verify_asan_link_order=0"};
          const scoped_environment trace_log{"PBT_FSYNC_TRACE_LOG", trace_path.string()};
          const scoped_environment preload{
              "LD_PRELOAD", std::string{PBS_FSYNC_TRACE_PATH} +
                                (preload_now != nullptr && *preload_now != '\0'
                                     ? ":" + std::string{preload_now}
                                     : std::string{})};
          if (use_pull) {
            pull_process pull{tc, *storage};
            for (int round{0}; round < rounds; ++round) {
              pbt::note(tc, "workload:");
              apply_all(tc, server.sql, durability_workload(tc, server.info));
              wait_until_pull_caught_up(tc, server.sql, pull);
            }
            pull.stop();
          } else {
            for (int round{0}; round < rounds; ++round) {
              pbt::note(tc, "workload, then fetch:");
              apply_all(tc, server.sql, durability_workload(tc, server.info));
              fetch(tc, *storage);
            }
          }
        }
        const auto checked{check_durability_order(read_file_if_exists(trace_path))};
        pbt::note(tc, "trace: " + std::to_string(checked.syncs) + " fsync call(s), " +
                          std::to_string(checked.publications) +
                          " binlog metadata file(s) renamed into place");
        pbt::require(checked.syncs > 0U && checked.publications > 0U,
                     "the trace library recorded no fsync or no metadata rename (" +
                         std::string{PBS_FSYNC_TRACE_PATH} + " not preloaded?)");
        pbt::require(checked.problem.empty(),
                     "binlog metadata became visible before the data it records was "
                     "synced (a power loss would leave the binlog shorter than its "
                     "metadata): " + checked.problem);
        require_storage_matches_server(tc, server.sql, server.info, *storage);
      },
      {.test_cases = 15U, .slow = true});
}

// ---------------------------------------------------------------------------
// D77: checkpoint_interval with a quiet source (Hrvoje's ticket 94)
// ---------------------------------------------------------------------------

// README "storage.checkpoint_interval": complete transactions are written
// to the storage at least that often. 'pull' (any mode, file or S3
// storage, checkpoint_interval 1s, no checkpoint_size, a source read
// timeout of 10 or 30 s so that no reconnect writes the buffer) follows a
// source that commits, stays quiet for 0 - 3000 ms, commits a burst of
// 1 - 3 transactions and then stays quiet: 4 s (the interval + 3 s) after
// the last commit, with pull still running, the storage holds every
// transaction of the source. storage::write_event() is the only place that
// checks the interval, so a transaction that arrives less than the interval
// after the last checkpoint stays buffered until the next event or the read
// timeout (Hrvoje's ticket 94, PBS-167; in rewrite mode the source's ROTATE
// stays buffered too).
BOOST_AUTO_TEST_CASE(QuietSourceTransactionIsCheckpointedMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        options.checkpoint_size.reset();
        options.checkpoint_interval = "1s";
        options.read_timeout =
            tc.draw("read_timeout", gs::sampled_from<unsigned>({10U, 30U}));
        options.s3 = (tc.draw("s3", gs::integers<int>({.min_value = 0, .max_value = 3})) == 0) &&
                     s3_available();
        const auto quiet_ms{tc.draw(
            "quiet_ms", gs::sampled_from<std::uint64_t>({0U, 300U, 800U, 1500U, 3000U}))};
        const auto burst{tc.draw("burst", gs::integers<int>({.min_value = 1, .max_value = 3}))};
        pbt::note(tc, "binlog_server: " + describe(options) + ", read_timeout " +
                          std::to_string(*options.read_timeout) + " s; source: 1 insert, pull, " +
                          std::to_string(quiet_ms) + " ms quiet, " + std::to_string(burst) +
                          " insert(s), quiet");
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        pull_process pull{tc, *storage};
        wait_ms(2000U);
        pull.require_running();
        wait_ms(quiet_ms);
        for (int i{0}; i < burst; ++i) {
          apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        }
        // checkpoint_interval 1 s + 3 s for pull to receive and write
        wait_ms(4000U);
        pull.require_running();
        pbt::note(tc, "4 s after the source's last commit (pull running):");
        require_storage_matches_server(tc, server.sql, server.info, *storage);
        pull.stop();
      },
      {.test_cases = 20U, .slow = true});
}

// ---------------------------------------------------------------------------
// D78: the listener negotiates only TLSv1.2 / TLSv1.3, whatever the host's
// OpenSSL policy allows (Hrvoje's ticket 77, PBS-153, fixed upstream in
// 25cadfc - a regression guard)
// ---------------------------------------------------------------------------

namespace {

bool read_exactly(int socket_fd, std::string &buffer, std::size_t size) {
  buffer.resize(size);
  std::size_t done{0U};
  while (done < size) {
    const auto received{::recv(socket_fd, buffer.data() + done, size - done, 0)};
    if (received <= 0) {
      return false;
    }
    done += static_cast<std::size_t>(received);
  }
  return true;
}

struct legacy_tls_outcome {
  std::string protocol;  // negotiated; empty: no TLS session
  std::string error;
};

// a raw MySQL client: reads the listener's greeting, sends the SSL request
// (CLIENT_SSL) and starts a TLS handshake that offers exactly 'version'
// (security level 0, so the client itself allows TLSv1 / TLSv1.1 and SHA-1)
legacy_tls_outcome try_listener_tls_version(int version) {
  legacy_tls_outcome outcome;
  const int socket_fd{::socket(AF_INET, SOCK_STREAM, 0)};
  if (socket_fd < 0) {
    throw std::runtime_error{"socket failed"};
  }
  timeval timeout{.tv_sec = 10, .tv_usec = 0};
  ::setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
  ::setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(listener_port());
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  SSL_CTX *context{nullptr};
  SSL *session{nullptr};
  [&]() {
    if (::connect(socket_fd, reinterpret_cast<const sockaddr *>(&address),
                  sizeof address) != 0) {
      outcome.error = "cannot connect to the listener";
      return;
    }
    std::string header;
    std::string greeting;
    if (!read_exactly(socket_fd, header, 4U)) {
      outcome.error = "no greeting";
      return;
    }
    const auto length{static_cast<std::size_t>(static_cast<unsigned char>(header[0])) |
                      (static_cast<std::size_t>(static_cast<unsigned char>(header[1])) << 8U) |
                      (static_cast<std::size_t>(static_cast<unsigned char>(header[2])) << 16U)};
    if (!read_exactly(socket_fd, greeting, length)) {
      outcome.error = "truncated greeting";
      return;
    }
    // protocol version, server version\0, connection id (4), auth data (8),
    // filler (1), capability flags (lower 2 bytes)
    const auto version_end{greeting.find('\0', 1U)};
    if (greeting.empty() || greeting[0] != '\x0a' || version_end == std::string::npos ||
        greeting.size() < version_end + 1U + 4U + 8U + 1U + 2U) {
      outcome.error = "malformed greeting";
      return;
    }
    const auto capabilities_at{version_end + 1U + 4U + 8U + 1U};
    const auto capabilities{
        static_cast<unsigned>(static_cast<unsigned char>(greeting[capabilities_at])) |
        (static_cast<unsigned>(static_cast<unsigned char>(greeting[capabilities_at + 1U])) << 8U)};
    constexpr std::uint32_t client_long_password{0x1U};
    constexpr std::uint32_t client_protocol_41{0x200U};
    constexpr std::uint32_t client_ssl{0x800U};
    constexpr std::uint32_t client_secure_connection{0x8000U};
    constexpr std::uint32_t client_plugin_auth{0x80000U};
    if ((capabilities & client_ssl) == 0U) {
      outcome.error = "the greeting does not offer CLIENT_SSL";
      return;
    }
    const std::uint32_t flags{client_long_password | client_protocol_41 | client_ssl |
                              client_secure_connection | client_plugin_auth};
    const std::uint32_t max_packet{16U * 1024U * 1024U};
    std::string request(4U + 32U, '\0');
    request[0] = '\x20';  // payload length 32
    request[3] = '\x01';  // sequence id
    for (std::size_t i{0U}; i < 4U; ++i) {
      request[4U + i] = static_cast<char>((flags >> (8U * i)) & 0xFFU);
      request[8U + i] = static_cast<char>((max_packet >> (8U * i)) & 0xFFU);
    }
    request[12] = static_cast<char>(255);  // utf8mb4_0900_ai_ci
    if (::send(socket_fd, request.data(), request.size(), MSG_NOSIGNAL) !=
        static_cast<ssize_t>(request.size())) {
      outcome.error = "cannot send the SSL request";
      return;
    }
    context = ::SSL_CTX_new(::TLS_client_method());
    if (context == nullptr) {
      throw std::runtime_error{"SSL_CTX_new failed"};
    }
    ::SSL_CTX_set_security_level(context, 0);
    ::SSL_CTX_set_cipher_list(context, "DEFAULT:@SECLEVEL=0");
    ::SSL_CTX_set_min_proto_version(context, version);
    ::SSL_CTX_set_max_proto_version(context, version);
    ::SSL_CTX_set_verify(context, SSL_VERIFY_NONE, nullptr);
    session = ::SSL_new(context);
    if (session == nullptr) {
      throw std::runtime_error{"SSL_new failed"};
    }
    ::SSL_set_fd(session, socket_fd);
    ::ERR_clear_error();
    if (::SSL_connect(session) == 1) {
      outcome.protocol = ::SSL_get_version(session);
      return;
    }
    const auto code{::ERR_get_error()};
    std::array<char, 256> text{};
    ::ERR_error_string_n(code, text.data(), text.size());
    outcome.error = code == 0U ? std::string{"handshake failed (connection closed)"}
                               : std::string{text.data()};
  }();
  if (session != nullptr) {
    ::SSL_free(session);
  }
  if (context != nullptr) {
    ::SSL_CTX_free(context);
  }
  ::close(socket_fd);
  return outcome;
}

// an OpenSSL configuration like a host's legacy crypto policy: TLSv1 and
// security level 0 allowed by default
fs::path legacy_openssl_conf(const fs::path &directory) {
  const auto path{directory / "openssl-legacy.cnf"};
  std::ofstream out{path};
  out << "openssl_conf = default_conf\n\n[default_conf]\nssl_conf = ssl_sect\n\n"
         "[ssl_sect]\nsystem_default = system_default_sect\n\n"
         "[system_default_sect]\nMinProtocol = TLSv1\nCipherString = DEFAULT:@SECLEVEL=0\n";
  return path;
}

} // namespace

// pull with replication_source.ssl (the test PKI's certificate), started
// with the host's OpenSSL configuration or with a legacy one (OPENSSL_CONF:
// MinProtocol = TLSv1, SECLEVEL 0). 1 - 4 raw clients each offer exactly
// one of TLSv1, TLSv1.1, TLSv1.2, TLSv1.3 after the SSL request: like a
// MySQL server, the listener completes the handshake for TLSv1.2 / TLSv1.3
// only (with the offered version) and refuses the older ones in either
// configuration (before PBS-153 the legacy policy let TLSv1 / TLSv1.1
// through). pull keeps running and a normal dump with ssl-mode required
// still receives exactly the stored events, encrypted.
BOOST_AUTO_TEST_CASE(ListenerRefusesLegacyTlsVersionsMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        const auto dir{tls_dir()};
        options.listener_certificate = std::pair{(dir / "server-cert.pem").string(),
                                                 (dir / "server-key.pem").string()};
        const bool legacy_policy{tc.draw("legacy_openssl_policy", gs::booleans())};
        const std::map<std::string, int> versions{{"TLSv1", TLS1_VERSION},
                                                  {"TLSv1.1", TLS1_1_VERSION},
                                                  {"TLSv1.2", TLS1_2_VERSION},
                                                  {"TLSv1.3", TLS1_3_VERSION}};
        const auto attempts{tc.draw(
            "client_tls_versions",
            gs::vectors(gs::sampled_from<std::string>({"TLSv1", "TLSv1.1", "TLSv1.2", "TLSv1.3"}),
                        {.min_size = 1U, .max_size = 4U}))};
        std::string attempts_text;
        for (const auto &attempt : attempts) {
          attempts_text += (attempts_text.empty() ? "" : ", ") + attempt;
        }
        pbt::note(tc, "binlog_server: " + describe(options) +
                          "; listener: certificate; OpenSSL policy of pull: " +
                          (legacy_policy ? "legacy (MinProtocol TLSv1, SECLEVEL 0)" : "host") +
                          "; clients offer: " + attempts_text);
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 2}});
        fetch(tc, *storage);
        const auto events{stored_events_of(tc, *storage)};
        std::vector<const stored_event *> expected;
        for (const auto &event : events) {
          expected.push_back(&event);
        }
        std::optional<pull_process> pull;
        {
          std::optional<scoped_environment> openssl_conf;
          if (legacy_policy) {
            openssl_conf.emplace("OPENSSL_CONF",
                                 legacy_openssl_conf(storage->directory.path()).string());
          }
          pull.emplace(tc, *storage);
        }
        pull->wait_until_listening();
        std::vector<std::pair<std::string, legacy_tls_outcome>> results;
        for (const auto &attempt : attempts) {
          results.emplace_back(attempt, try_listener_tls_version(versions.at(attempt)));
          const auto &outcome{results.back().second};
          pbt::note(tc, attempt + ": " +
                            (outcome.protocol.empty() ? "refused (" + outcome.error + ")"
                                                      : "negotiated " + outcome.protocol));
        }
        pull->require_running();
        const auto dump{run_dump({.port = listener_port(),
                                  .file = events.front().file,
                                  .position = 4U,
                                  .ssl_mode = SSL_MODE_REQUIRED,
                                  .ssl_ca = (dir / "ca.pem").string()})};
        pbt::note(tc, std::string{"dump with ssl-mode required: "} +
                          (dump.connected ? "connected" : "not connected") +
                          (dump.cipher.empty() ? "" : ", cipher " + dump.cipher) +
                          (dump.error.empty() ? "" : ", " + dump.error));
        pull->require_running();
        const auto log{log_tail(*storage)};
        pull->stop();
        for (const auto &[attempt, outcome] : results) {
          const bool modern{attempt == "TLSv1.2" || attempt == "TLSv1.3"};
          if (modern) {
            if (outcome.protocol != attempt) {
              pbt::note(tc, "binlog_server log:" + log);
            }
            pbt::require(outcome.protocol == attempt,
                         "a client offering only " + attempt +
                             " did not get a TLS session: " + outcome.error);
          } else {
            if (!outcome.protocol.empty()) {
              pbt::note(tc, "binlog_server log:" + log);
            }
            pbt::require(outcome.protocol.empty(),
                         "the listener negotiated " + outcome.protocol +
                             " with a client offering only " + attempt);
          }
        }
        pbt::require(dump.connected && dump.error.empty(),
                     "the dump with ssl-mode required failed: " + dump.error);
        pbt::require(!dump.cipher.empty(), "the dump with ssl-mode required is not encrypted");
        require_same_events(tc, dump, expected, "dump");
      },
      {.test_cases = 15U, .slow = true});
}

// ---------------------------------------------------------------------------
// D79: every rewrite-mode run starts a new binlog (Hrvoje's ticket 89,
// upstream PBS-165)
// ---------------------------------------------------------------------------

namespace {

// name -> content of every stored binlog, in list order
std::vector<std::pair<std::string, std::string>> stored_binlogs_snapshot(
    hegel::TestCase &tc, const pbs_storage &storage) {
  std::vector<std::pair<std::string, std::string>> result;
  const auto listing{list(tc, storage)};
  for (const auto &item : listing.at("result").as_array()) {
    const std::string name{item.at("name").as_string()};
    result.emplace_back(name, storage.plaintext(name));
  }
  return result;
}

std::string snapshot_text(const std::vector<std::pair<std::string, std::string>> &snapshot) {
  std::string result;
  for (const auto &[name, content] : snapshot) {
    result += name + "(" + std::to_string(content.size()) + ") ";
  }
  return result;
}

} // namespace

// README "Resuming previous operation" (upstream PBS-165, cb2e46c /
// aaa11e9): in rewrite mode every run starts a new binlog when it receives
// its first transaction; a binlog with events in it is never appended to
// after a restart (it may already end with a ROTATE: a run killed in the
// middle of a rotation); a run that stops in a controlled way (fetch, pull
// on SIGTERM) closes its binlog with a STOP event; only a last binlog
// without events is continued. A GTID storage (file_size 1K / 4K / 64K) is
// written by 2 - 6 runs, each a fetch, a pull stopped with SIGTERM or a
// pull killed (SIGKILL) at a random point while the workload runs. After
// every run: no stored binlog has an event after a ROTATE or STOP; the
// binlogs of earlier runs are unchanged (the last one of a killed run may
// only lose its unconfirmed tail); a run that stored transactions started
// a new binlog, and a controlled one ended it with STOP. Finally a fetch
// and the storage holds the server's transactions. Hrvoje's ticket 89: a
// fetch after an interrupted rotation appended transactions behind the
// closing ROTATE, which a position-based replica never reads.
BOOST_AUTO_TEST_CASE(RewriteRunNeverAppendsToEarlierBinlogMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc, true)};
        options.rewrite_file_size =
            tc.draw("file_size", gs::sampled_from<std::string>({"1K", "4K", "64K"}));
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        const auto runs{tc.draw("runs", gs::integers<std::size_t>(
                                            {.min_value = 2U, .max_value = 6U}))};
        bool previous_killed{false};
        for (std::size_t run_index{0U}; run_index < runs; ++run_index) {
          const auto before{stored_binlogs_snapshot(tc, *storage)};
          const auto gtids_before{server_executed(server.sql)};
          const auto kind{tc.draw("run", gs::sampled_from<std::string>(
                                             {"fetch", "pull_stop", "pull_kill"}))};
          pbt::note(tc, "run " + std::to_string(run_index + 1U) + " (" + kind +
                            "), stored before: " + snapshot_text(before));
          auto workload{draw_workload(tc, server.info, 4U)};
          workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
          if (kind == "fetch") {
            apply_all(tc, server.sql, workload);
            fetch(tc, *storage);
          } else {
            pull_process pull{tc, *storage};
            apply_all(tc, server.sql, workload);
            if (kind == "pull_stop") {
              wait_until_pull_caught_up(tc, server.sql, pull);
              pull.require_running();
              pull.stop();
            } else {
              // more transactions while pull runs: the kill can land in a
              // rotation (small file_size)
              apply_all(tc, server.sql,
                        {operation{.kind = op_kind::large_row,
                                   .size = tc.draw("row_size", gs::sampled_from<std::size_t>(
                                                                   {600U, 2000U, 5000U}))}});
              const auto delay{tc.draw("delay_ms", gs::sampled_from<std::uint64_t>(
                                                       {0U, 5U, 50U, 300U, 1500U}))};
              wait_ms(delay);
              pull.require_running();
              pbt::note(tc, "kill -9 pull after " + std::to_string(delay) + " ms");
              pull.kill();
            }
          }
          const auto after{stored_binlogs_snapshot(tc, *storage)};
          pbt::note(tc, "  stored after: " + snapshot_text(after));
          // no event after a ROTATE / STOP
          for (const auto &[name, content] : after) {
            if (content.size() <= 4U) {
              continue;
            }
            const auto walked{walk(content, "stored " + name)};
            for (std::size_t i{0U}; i + 1U < walked.types.size(); ++i) {
              const auto type{walked.types[i]};
              pbt::require(type != rotate_event && type != stop_event,
                           name + " has an event (type " +
                               std::to_string(walked.types[i + 1U]) + " at offset " +
                               std::to_string(walked.offsets[i + 1U]) + ") after its " +
                               (type == rotate_event ? "ROTATE" : "STOP") + " event at offset " +
                               std::to_string(walked.offsets[i]));
            }
          }
          // the binlogs of earlier runs are not appended to
          pbt::require(after.size() >= before.size(),
                       "the run removed stored binlogs: before " + snapshot_text(before) +
                           ", after " + snapshot_text(after));
          for (std::size_t i{0U}; i < before.size(); ++i) {
            const auto &[name, old_content]{before[i]};
            pbt::require_equal(after[i].first, name, "stored binlog names keep their order");
            const auto &new_content{after[i].second};
            const bool last{i + 1U == before.size()};
            if (last && old_content.size() <= 4U) {
              continue;  // a last binlog without events is continued
            }
            if (last && previous_killed) {
              // startup recovery may truncate it to its metadata size
              pbt::require(new_content.size() <= old_content.size() &&
                               old_content.compare(0U, new_content.size(), new_content) == 0,
                           "the next run appended to " + name + " (the last binlog of the "
                           "killed run before it): " + std::to_string(old_content.size()) +
                           " -> " + std::to_string(new_content.size()) + " bytes");
            } else {
              pbt::require(new_content == old_content,
                           "the next run changed " + name + " (a binlog of an earlier run): " +
                               std::to_string(old_content.size()) + " -> " +
                               std::to_string(new_content.size()) + " bytes, " +
                               first_difference(old_content, new_content));
            }
          }
          gtids::gtid_set stored_gtids;
          {
            const auto listing{list(tc, *storage)};
            for (const auto &value : listing.at("result").as_array()) {
              stored_gtids += gtids::gtid_set{
                  std::string_view{value.at("added_gtids").as_string()}};
            }
          }
          const bool stored_new{!(stored_gtids - gtids_before).is_empty()};
          if (stored_new && !before.empty() && before.back().second.size() > 4U) {
            pbt::require(after.size() > before.size(),
                         "the run stored transactions but did not start a new binlog "
                         "(README: every run in rewrite mode starts a new binlog file)");
          }
          if (stored_new && kind != "pull_kill") {
            const auto &[name, content]{after.back()};
            const auto walked{walk(content, "stored " + name)};
            pbt::require(!walked.types.empty() && walked.types.back() == stop_event,
                         "the " + kind + " run stopped in a controlled way but its last binlog " +
                             name + " does not end with a STOP event (last event type " +
                             (walked.types.empty() ? std::string{"none"}
                                                   : std::to_string(walked.types.back())) +
                             ")");
          }
          previous_killed = kind == "pull_kill";
        }
        pbt::note(tc, "final fetch");
        fetch(tc, *storage);
        require_storage_matches_server(tc, server.sql, server.info, *storage);
      },
      {.test_cases = 20U, .slow = true});
}

// ---------------------------------------------------------------------------
// D80: rewrite mode stamps its own events with the replicated data's time
// (Hrvoje's ticket 84, upstream PBS-132 / PBS-151)
// ---------------------------------------------------------------------------

// Upstream PBS-132 (2b818b5): in rewrite mode the events the utility
// generates get timestamps derived from the replicated events - the
// FORMAT_DESCRIPTION (also its binlog creation timestamp) and
// PREVIOUS_GTIDS opening a binlog that of the first event of its first
// transaction, the ROTATE closing it (size rotation) and the STOP written at
// a controlled stop the latest timestamp of the events before them - so
// 'list' min / max_timestamp (and search_by_timestamp, mysqlbinlog
// --stop-datetime) reflect only the replicated data. The workload runs with
// SET timestamp 1 - 30 days in the past (rows of 600 - 5000 bytes, file_size
// 1K / 4K / 64K), fetched by 1 - 3 runs (fetch or a pull stopped with
// SIGTERM); every stored binlog must satisfy the rule above and 'list' must
// report exactly the replicated events' range. Hrvoje's ticket 84: the
// generated events carried the fetch time, so `mysqlbinlog --stop-datetime`
// could stop before any transaction and exit 0.
BOOST_AUTO_TEST_CASE(RewriteGeneratedEventsCarryReplicatedTimestampsMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc, true)};
        options.rewrite_file_size =
            tc.draw("file_size", gs::sampled_from<std::string>({"1K", "4K", "64K"}));
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        const auto now{static_cast<std::uint64_t>(std::time(nullptr))};
        const auto runs{tc.draw("runs", gs::integers<std::size_t>(
                                            {.min_value = 1U, .max_value = 3U}))};
        std::uint64_t past{now - 86400U * tc.draw("days_ago", gs::integers<std::uint64_t>(
                                                                  {.min_value = 1U, .max_value = 30U}))};
        for (std::size_t run_index{0U}; run_index < runs; ++run_index) {
          const auto transactions{tc.draw("transactions", gs::integers<std::size_t>(
                                                              {.min_value = 1U, .max_value = 6U}))};
          for (std::size_t t{0U}; t < transactions; ++t) {
            past += tc.draw("step_s", gs::integers<std::uint64_t>({.min_value = 0U, .max_value = 3600U}));
            server.sql.exec("SET timestamp = " + std::to_string(past));
            apply_all(tc, server.sql,
                      {operation{.kind = op_kind::large_row,
                                 .size = tc.draw("row_size", gs::sampled_from<std::size_t>(
                                                                 {600U, 2000U, 5000U}))}});
          }
          server.sql.exec("SET timestamp = DEFAULT");
          const auto kind{tc.draw("run", gs::sampled_from<std::string>({"fetch", "pull_stop"}))};
          pbt::note(tc, "run " + std::to_string(run_index + 1U) + ": " + kind);
          if (kind == "fetch") {
            fetch(tc, *storage);
          } else {
            pull_process pull{tc, *storage};
            wait_until_pull_caught_up(tc, server.sql, pull);
            pull.require_running();
            pull.stop();
          }
        }
        const auto le32_at{[](const std::string &data, std::size_t offset) {
          std::uint32_t value{0U};
          for (std::size_t i{0U}; i < 4U; ++i) {
            value |= static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset + i]))
                     << (8U * i);
          }
          return value;
        }};
        const auto iso_of{[](std::uint32_t value) {
          const auto seconds{static_cast<std::time_t>(value)};
          std::tm parts{};
          ::gmtime_r(&seconds, &parts);
          std::array<char, 32> text{};
          const auto length{
              std::strftime(text.data(), text.size(), "%Y-%m-%dT%H:%M:%S", &parts)};
          return std::string{text.data(), length};
        }};
        const auto listing{list(tc, *storage)};
        bool oracle_checked{false};
        for (const auto &value : listing.at("result").as_array()) {
          const auto &item{value.as_object()};
          const std::string name{item.at("name").as_string()};
          const auto data{storage->plaintext(name)};
          if (data.size() <= 4U) {
            continue;
          }
          const auto walked{walk(data, "stored " + name)};
          std::optional<std::uint32_t> first_replicated;
          std::uint32_t min_replicated{std::numeric_limits<std::uint32_t>::max()};
          std::uint32_t max_replicated{0U};
          std::string stamps;
          for (std::size_t i{0U}; i < walked.types.size(); ++i) {
            const auto type{walked.types[i]};
            const auto stamp{le32_at(data, walked.offsets[i])};
            stamps += std::to_string(type) + "@" + std::to_string(stamp) + " ";
            const bool generated{type == format_description_event ||
                                 type == previous_gtids_event || type == rotate_event ||
                                 type == stop_event};
            if (generated) {
              continue;
            }
            if (!first_replicated) {
              first_replicated = stamp;
            }
            min_replicated = std::min(min_replicated, stamp);
            max_replicated = std::max(max_replicated, stamp);
          }
          if (!first_replicated) {
            continue;  // no transaction (nothing to compare with)
          }
          pbt::note(tc, name + " events (type@timestamp): " + stamps);
          // oracle: SET timestamp reached the binlog
          pbt::require(max_replicated + 3600U < now,
                       "oracle: the replicated events of " + name +
                           " are not in the past (SET timestamp had no effect?)");
          oracle_checked = true;
          for (std::size_t i{0U}; i < walked.types.size(); ++i) {
            const auto type{walked.types[i]};
            const auto stamp{le32_at(data, walked.offsets[i])};
            if (type == format_description_event || type == previous_gtids_event) {
              pbt::require_equal(std::uint64_t{stamp}, std::uint64_t{*first_replicated},
                                 std::string{type == format_description_event
                                                 ? "FORMAT_DESCRIPTION"
                                                 : "PREVIOUS_GTIDS"} +
                                     " of " + name +
                                     ": timestamp = the first replicated event's");
              if (type == format_description_event) {
                // post header: binlog_version (2), server_version (50),
                // create_timestamp (4)
                constexpr std::size_t create_offset{19U + 2U + 50U};
                pbt::require_equal(
                    std::uint64_t{le32_at(data, walked.offsets[i] + create_offset)},
                    std::uint64_t{*first_replicated},
                    "FORMAT_DESCRIPTION of " + name +
                        ": binlog creation timestamp = the first replicated event's");
              }
            } else if (type == rotate_event || type == stop_event) {
              std::uint32_t latest{0U};
              for (std::size_t j{0U}; j < i; ++j) {
                latest = std::max(latest, le32_at(data, walked.offsets[j]));
              }
              pbt::require_equal(std::uint64_t{stamp}, std::uint64_t{latest},
                                 std::string{type == rotate_event ? "ROTATE" : "STOP"} +
                                     " closing " + name +
                                     ": timestamp = the latest of the events before it");
            }
          }
          pbt::require_equal(std::string{item.at("min_timestamp").as_string()},
                             iso_of(min_replicated),
                             "list: min_timestamp of " + name +
                                 " = the earliest replicated event's");
          pbt::require_equal(std::string{item.at("max_timestamp").as_string()},
                             iso_of(max_replicated),
                             "list: max_timestamp of " + name +
                                 " = the latest replicated event's (not the fetch time)");
        }
        pbt::require(oracle_checked, "oracle: no stored binlog holds a transaction");
        require_storage_matches_server(tc, server.sql, server.info, *storage);
      },
      {.test_cases = 20U, .slow = true});
}

// ---------------------------------------------------------------------------
// D81: rewrite.file_size across pull reconnects (rest of PBT-076)
// ---------------------------------------------------------------------------

// README: in rewrite mode the utility "will change to a new binary log file
// when the size of the previous one reaches the specified value". Since
// PBS-165 every run starts a new binlog (D50 passes), but a reconnect
// within one pull - after read_timeout in a quiet period (read_timeout 1 s,
// idle_time 1 s here) or after the source dropped the connection - still
// continues the current binlog (collector_context: a fresh reader context
// and can_continue_current_binlog()). One pull, file_size 1K / 4K, 2 - 8
// batches of 1 - 2 rows of 600 - 5000 bytes, each followed by a reconnect
// (a quiet period of 2.5 s, or the server killing pull's dump thread): no
// transaction but a binlog's first starts at or beyond file_size, and after
// SIGTERM the storage holds the server's transactions.
BOOST_AUTO_TEST_CASE(RewriteFileSizeIsHonouredAcrossPullReconnectsMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc, true)};
        options.rewrite_file_size =
            tc.draw("file_size", gs::sampled_from<std::string>({"1K", "4K"}));
        const std::uint64_t file_size{*options.rewrite_file_size == "1K" ? 1024U : 4096U};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pull_process pull{tc, *storage};
        const auto batches{tc.draw("batches", gs::integers<std::size_t>(
                                                  {.min_value = 2U, .max_value = 8U}))};
        for (std::size_t batch{0U}; batch < batches; ++batch) {
          const auto per_batch{tc.draw("transactions", gs::integers<std::size_t>(
                                                           {.min_value = 1U, .max_value = 2U}))};
          std::vector<operation> workload;
          for (std::size_t t{0U}; t < per_batch; ++t) {
            workload.push_back(operation{
                .kind = op_kind::large_row,
                .size = tc.draw("row_size", gs::sampled_from<std::size_t>({600U, 2000U, 5000U}))});
          }
          pbt::note(tc, "batch " + std::to_string(batch + 1U) + ":");
          apply_all(tc, server.sql, workload);
          wait_until_pull_caught_up(tc, server.sql, pull);
          const auto reconnect{tc.draw("reconnect", gs::sampled_from<std::string>(
                                                        {"quiet", "kill_dump"}))};
          if (reconnect == "quiet") {
            pbt::note(tc, "  quiet 2500 ms (read_timeout: pull reconnects)");
            wait_ms(2500U);
          } else {
            pbt::note(tc, "  the server kills pull's dump thread");
            kill_dump_threads(server.sql);
            wait_ms(300U);
          }
          pull.require_running();
        }
        wait_until_pull_caught_up(tc, server.sql, pull);
        pull.require_running();
        pull.stop();
        std::string sizes;
        std::string late;
        const auto listing{list(tc, *storage)};
        for (const auto &item : listing.at("result").as_array()) {
          const std::string name{item.at("name").as_string()};
          const auto data{storage->plaintext(name)};
          sizes += name + "(" + std::to_string(data.size()) + ") ";
          if (data.size() <= 4U) {
            continue;
          }
          const auto walked{walk(data, "stored " + name)};
          bool first_transaction{true};
          for (std::size_t i{0U}; i < walked.types.size(); ++i) {
            const auto type{walked.types[i]};
            if (type != gtid_event && type != gtid_tagged_event && type != anonymous_gtid_event) {
              continue;
            }
            if (!first_transaction && walked.offsets[i] >= file_size && late.empty()) {
              late = name + ":" + std::to_string(walked.offsets[i]);
            }
            first_transaction = false;
          }
        }
        pbt::note(tc, "stored: " + sizes);
        pbt::require(late.empty(), "a transaction starts at " + late +
                                       ", at or beyond rewrite.file_size " +
                                       std::to_string(file_size) +
                                       " (the binlog was not rotated across a pull reconnect)");
        require_storage_matches_server(tc, server.sql, server.info, *storage);
      },
      {.test_cases = 15U, .slow = true});
}

// ---------------------------------------------------------------------------
// D84: unknown system variables (Hrvoje's ticket 103, PBS-185)
// ---------------------------------------------------------------------------
namespace {

struct listener_query_outcome {
  std::string login_error;
  // per statement: MySQL error number (0 = answered) and message
  std::vector<std::pair<unsigned, std::string>> replies;
};

// logs in to the listener as its replication user and sends the statements
// one after another on the same session
listener_query_outcome send_statements_to_listener(const std::vector<std::string> &statements) {
  listener_query_outcome outcome;
  MYSQL *handle{::mysql_init(nullptr)};
  if (handle == nullptr) {
    throw std::runtime_error{"mysql_init failed"};
  }
  const unsigned timeout{10U};
  ::mysql_options(handle, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
  ::mysql_options(handle, MYSQL_OPT_READ_TIMEOUT, &timeout);
  const bool get_public_key{true};
  ::mysql_options(handle, MYSQL_OPT_GET_SERVER_PUBLIC_KEY, &get_public_key);
  ::mysql_options(handle, MYSQL_DEFAULT_AUTH, "caching_sha2_password");
  if (::mysql_real_connect(handle, "127.0.0.1", "replica", "replica-password", nullptr,
                           listener_port(), nullptr, 0) == nullptr) {
    outcome.login_error = ::mysql_error(handle);
  } else {
    for (const auto &statement : statements) {
      if (::mysql_real_query(handle, statement.data(), statement.size()) != 0) {
        outcome.replies.emplace_back(::mysql_errno(handle), ::mysql_error(handle));
      } else {
        if (MYSQL_RES *result{::mysql_store_result(handle)}; result != nullptr) {
          ::mysql_free_result(result);
        }
        outcome.replies.emplace_back(0U, "answered");
      }
    }
  }
  ::mysql_close(handle);
  return outcome;
}

} // namespace

// A logged-in client of the listener asks for 1 - 3 system variables PBS does
// not know - the ones a semi-synchronous replica asks for when it connects
// (rpl_semi_sync_source_enabled / rpl_semi_sync_master_enabled) or a random
// name - as SELECT @@global.<name> / @@GLOBAL.<name> / @@<name>, followed
// by SELECT @@GLOBAL.SERVER_ID on the same session. Like a MySQL server, the
// listener answers each unknown variable with error 1193
// (ER_UNKNOWN_SYSTEM_VARIABLE), which a semi-sync replica takes as "the
// source has no semi-sync" and continues asynchronously; a syntax error
// (1064) makes it stop with an error. The session stays usable (SERVER_ID is
// answered) and pull keeps running. Hrvoje's ticket 103 (PBS-185).
BOOST_AUTO_TEST_CASE(ListenerAnswersUnknownSystemVariablesLikeMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc)};
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        fetch(tc, *storage);
        pull_process pull{tc, *storage};
        pull.wait_until_listening();

        const auto count{tc.draw("statements",
                                 gs::integers<std::size_t>({.min_value = 1U, .max_value = 3U}))};
        std::vector<std::string> statements;
        for (std::size_t i{0U}; i < count; ++i) {
          const auto index{std::to_string(i)};
          auto name{tc.draw("variable_" + index,
                            gs::sampled_from<std::string>({"rpl_semi_sync_source_enabled",
                                                           "rpl_semi_sync_master_enabled",
                                                           "random"}))};
          if (name == "random") {
            name = "pbt_unknown_" +
                   tc.draw("random_name_" + index,
                           gs::text({.min_size = 1U, .max_size = 12U, .alphabet = "abcdefghijklmnopqrstuvwxyz_"}));
          }
          const auto prefix{tc.draw("prefix_" + index, gs::sampled_from<std::string>(
                                                           {"@@global.", "@@GLOBAL.", "@@"}))};
          statements.push_back("SELECT " + prefix + name);
        }
        statements.emplace_back("SELECT @@GLOBAL.SERVER_ID");
        const auto outcome{send_statements_to_listener(statements)};
        std::string replies;
        for (std::size_t i{0U}; i < outcome.replies.size(); ++i) {
          replies += "\n  " + statements[i] + " -> " +
                     std::to_string(outcome.replies[i].first) + " " + outcome.replies[i].second;
        }
        pbt::note(tc, "binlog_server: " + describe(options) + "; replies:" + replies);
        wait_ms(300U);
        pull.require_running();
        pull.stop();
        pbt::require(outcome.login_error.empty(),
                     "login to the listener failed: " + outcome.login_error);
        pbt::require_equal(outcome.replies.size(), statements.size(),
                           "replies of the listener");
        constexpr unsigned er_unknown_system_variable{1193U};
        for (std::size_t i{0U}; i + 1U < statements.size(); ++i) {
          pbt::require(outcome.replies[i].first == er_unknown_system_variable,
                       "\"" + statements[i] + "\" got " +
                           std::to_string(outcome.replies[i].first) + " (" +
                           outcome.replies[i].second +
                           "); a MySQL server answers an unknown system variable with 1193 "
                           "(ER_UNKNOWN_SYSTEM_VARIABLE), which a semi-sync replica needs "
                           "to fall back to asynchronous replication");
        }
        pbt::require(outcome.replies.back().first == 0U,
                     "SELECT @@GLOBAL.SERVER_ID after the unknown variables was not answered: " +
                         outcome.replies.back().second);
      },
      {.test_cases = 10U, .slow = true});
}

// ---------------------------------------------------------------------------
// D85: readers pass a binlog left empty by a source crash (Hrvoje's ticket
// 107, the reader side of PBT-035 / PBS-72)
// ---------------------------------------------------------------------------

// Position mode. The source is killed after FLUSH BINARY LOGS and before
// its next transaction, so its binlog N holds only FORMAT_DESCRIPTION /
// PREVIOUS_GTIDS and no terminating event; after the restart it writes to
// N+1. pull reconnects at N:4, gets N's preamble and an artificial ROTATE
// to N+1, and keeps N as the binlog magic only (ticket 107). A debug pull
// may first abort on PBT-035's assertion: it is started again, as an
// operator would, since the next start resumes from N+1. Then a
// non-blocking dump from the listener, from the server's first binlog at
// position 4, must end without an error, reach the server's newest binlog
// and send every transaction the server has (ticket 107: the session ends
// with "Failed to fetch preamble block from storage" when it reaches N).
BOOST_AUTO_TEST_CASE(ListenerReadsPastBinlogLeftEmptyByCrashMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        auto server{std::make_unique<server_session>()};
        start_case(tc, *server);
        const auto options{draw_options(tc, false)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        auto workload{draw_workload(tc, server->info, 3U)};
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server->sql, workload);
        pull_process pull{tc, *storage};
        wait_until_pull_caught_up(tc, server->sql, pull);
        const auto delay{tc.draw("crash_after_ms",
                                 gs::sampled_from<std::uint64_t>({200U, 1000U, 3000U}))};
        pbt::note(tc, "FLUSH BINARY LOGS, kill -9 the server " + std::to_string(delay) +
                          " ms later and restart it");
        server->sql.exec("FLUSH BINARY LOGS");
        wait_ms(delay);
        server.reset();
        control_server("crash");
        server = std::make_unique<server_session>();

        // pull reconnects (idle_time); a debug build may abort on PBT-035
        // right then: start it again
        bool restarted{false};
        const auto keep_pull_running{[&]() {
          if (!restarted && pull.has_exited()) {
            pbt::note(tc, "pull exited after the crash (PBT-035), log:" + log_tail(*storage));
            pbt::note(tc, "start pull again");
            restarted = true;
            pull.launch();
          }
        }};
        const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{10}};
        while (std::chrono::steady_clock::now() < deadline) {
          keep_pull_running();
          if (!server->sql
                   .query("SELECT id FROM information_schema.processlist "
                          "WHERE command LIKE 'Binlog Dump%'")
                   .empty()) {
            break;
          }
          wait_ms(200U);
        }
        wait_ms(1000U);
        keep_pull_running();
        pbt::note(tc, "after the restart:");
        apply_all(tc, server->sql,
                  {operation{.kind = op_kind::insert_rows,
                             .count = tc.draw("rows_after", gs::integers<int>(
                                                                {.min_value = 1, .max_value = 3}))}});
        wait_ms(1500U);
        keep_pull_running();
        wait_until_pull_caught_up(tc, server->sql, pull);

        const auto binlogs{server_binlogs(server->sql)};
        std::size_t server_transactions{0U};
        std::string sizes;
        for (const auto &binlog : binlogs) {
          const auto walked{walk(server_file(server->info, binlog.name), "server " + binlog.name)};
          server_transactions += walked.transactions;
          sizes += binlog.name + "(" + std::to_string(walked.transactions) + ") ";
        }
        pbt::note(tc, "server binlogs (transactions): " + sizes);
        pull.wait_until_listening();
        const auto first{binlogs.front().name};
        pbt::note(tc, "dump from the listener: " + first + ":4");
        const auto served{dump_binlog(listener_port(), "replica", "replica-password", first,
                                      4U, true)};
        std::size_t served_transactions{0U};
        std::string last_rotate;
        constexpr std::size_t header_size{19U};
        for (const auto &event : served.events) {
          if (event.size() < header_size) {
            continue;
          }
          const auto type{static_cast<std::uint8_t>(event[4])};
          const auto log_pos{le32(event, 13U)};
          if ((type == gtid_event || type == gtid_tagged_event ||
               type == anonymous_gtid_event) &&
              log_pos != 0U) {
            ++served_transactions;
          }
          if (type == rotate_event && event.size() >= header_size + 8U + 4U) {
            last_rotate = event.substr(header_size + 8U, event.size() - header_size - 8U - 4U);
          }
        }
        pbt::note(tc, "listener sent " + std::to_string(served.events.size()) + " events, " +
                          std::to_string(served_transactions) + " transactions, last ROTATE to '" +
                          last_rotate + "'");
        if (!served.error.empty() || served_transactions != server_transactions) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage));
        }
        pull.stop();
        pbt::require(served.error.empty(),
                     "the dump from the listener ended with an error: " + served.error);
        pbt::require_equal(last_rotate, binlogs.back().name,
                           "the dump reaches the server's newest binlog");
        pbt::require_equal(served_transactions, server_transactions,
                           "transactions sent by the listener vs on the server");
      },
      {.test_cases = 10U, .slow = true});
}

// ---------------------------------------------------------------------------
// D86: a GTID-mode start checks the last binlog's encryption record and key
// (Hrvoje's ticket 109, a regression from PBS-165)
// ---------------------------------------------------------------------------

// GTID (rewrite) mode, encrypted file storage. Before PBS-165 every start
// reopened the last binlog to append to it, so it validated that binlog's
// encryption record (cipher, IV / key / tag lengths) and unwrapped its file
// key with the configured KEK: a damaged record or a wrong keyring was
// refused at start. Since PBS-165 a rewrite-mode start opens a new binlog
// and never reads the last one's record. One fetch stores 1 - 4
// transactions; then one damage is applied: in the last binlog's
// <binlog>.json the data cipher made a CBC or an unknown cipher, the data
// IV or the wrapped file key shortened, or (GCM KEK) the GCM tag changed;
// or (GCM KEK) the keyring's KEK replaced by other bytes under the same id
// and cipher, which an authenticated unwrap detects. After 1 - 3 more
// transactions, fetch must refuse to start (exit code != 0, no crash) and
// write nothing: the storage directory holds the same files afterwards.
// Wrong key bytes of a CTR / CBC / ECB KEK cannot be detected without a
// key check value: that is PBT-075, not drawn here.
BOOST_AUTO_TEST_CASE(GtidStartValidatesLastBinlogEncryptionMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc, true)};
        if (!options.encryption) {
          // the same choices as draw_options, always encrypted
          const auto kek_cipher{tc.draw(
              "forced_kek_cipher", gs::sampled_from<std::string>(
                                       {"AES-128-ECB", "AES-256-CBC", "AES-256-GCM",
                                        "AES-192-CTR", "CAMELLIA-128-CBC"}))};
          const auto key_bytes{kek_cipher.find("-128-") != std::string::npos ? 16U
                               : kek_cipher.find("-192-") != std::string::npos ? 24U
                                                                               : 32U};
          std::string kek_hex;
          static constexpr std::string_view digits{"0123456789abcdef"};
          for (std::size_t i{0U}; i < key_bytes * 2U; ++i) {
            kek_hex += digits[(i * 7U + key_bytes) % 16U];
          }
          options.encryption = pbs_options::encryption_options{
              kek_cipher, kek_hex,
              tc.draw("forced_data_cipher",
                      gs::sampled_from<std::string>({"AES-128-CTR", "AES-256-CTR",
                                                     "ARIA-128-CTR", "CAMELLIA-256-CTR"}))};
        }
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        const auto before{tc.draw("transactions_before",
                                  gs::integers<std::size_t>({.min_value = 1U, .max_value = 4U}))};
        apply_all(tc, server.sql,
                  std::vector<operation>(before,
                                         operation{.kind = op_kind::insert_rows, .count = 1}));
        fetch(tc, *storage);
        const auto names{listed_names(tc, *storage)};
        pbt::require(!names.empty(), "oracle: the storage has a binlog");
        const auto last{names.back()};

        const bool gcm{options.encryption->kek_cipher.ends_with("GCM")};
        std::vector<std::string> damages{"data_cipher_cbc", "data_cipher_unknown",
                                         "data_iv_short", "file_key_short"};
        if (gcm) {
          damages.emplace_back("gcm_tag_changed");
          damages.emplace_back("wrong_kek_bytes");
        }
        const auto damage{tc.draw("damage", gs::sampled_from(damages))};
        const auto metadata_path{storage->vault() / (last + ".json")};
        auto metadata{json::parse(read_file(metadata_path)).as_object()};
        pbt::require(metadata.contains("encryption") && metadata.at("encryption").is_object(),
                     "oracle: " + last + ".json has an encryption record");
        auto &encryption{metadata.at("encryption").as_object()};
        auto &key_envelope{encryption.at("file_key_envelope").as_object()};
        auto &data_envelope{encryption.at("file_data_envelope").as_object()};
        const auto shortened{[](const json::value &value) {
          std::string text{value.as_string()};
          return text.substr(0U, text.size() - 2U);
        }};
        if (damage == "data_cipher_cbc") {
          std::string cipher{data_envelope.at("cipher").as_string()};
          cipher.replace(cipher.size() - 3U, 3U, "CBC");
          data_envelope["cipher"] = cipher;
        } else if (damage == "data_cipher_unknown") {
          data_envelope["cipher"] = "AES-256-XTS-PBT";
        } else if (damage == "data_iv_short") {
          data_envelope["iv_hex"] = shortened(data_envelope.at("iv_hex"));
        } else if (damage == "file_key_short") {
          key_envelope["data_hex"] = shortened(key_envelope.at("data_hex"));
        } else if (damage == "gcm_tag_changed") {
          pbt::require(key_envelope.contains("tag_hex"),
                       "oracle: a GCM-wrapped file key has a tag in " + last + ".json");
          std::string tag{key_envelope.at("tag_hex").as_string()};
          tag[0] = tag[0] == '0' ? '1' : '0';
          key_envelope["tag_hex"] = tag;
        }
        if (damage == "wrong_kek_bytes") {
          std::string other{options.encryption->kek_hex};
          for (auto &digit : other) {
            digit = digit == 'f' ? '0' : 'f';
          }
          std::ofstream{storage->directory.path() / "keyring.json", std::ios::trunc}
              << json::serialize(json::object{
                     {"version", 1},
                     {"keys", json::array{json::object{
                                  {"id", "pbt-kek"},
                                  {"cipher", options.encryption->kek_cipher},
                                  {"data_hex", other}}}}});
          pbt::note(tc, "the keyring's pbt-kek replaced by other bytes (same id and cipher)");
        } else {
          std::ofstream{metadata_path, std::ios::trunc} << json::serialize(metadata);
          pbt::note(tc, "damage in " + last + ".json: " + damage);
        }

        const auto stored_files{[&]() {
          std::set<std::string> result;
          for (const auto &entry : fs::directory_iterator{storage->vault()}) {
            result.insert(entry.path().filename().string());
          }
          return result;
        }};
        const auto stored_before{stored_files()};
        const auto after{tc.draw("transactions_after",
                                 gs::integers<std::size_t>({.min_value = 1U, .max_value = 3U}))};
        pbt::note(tc, std::to_string(before) + " transactions fetched into " + last + ", " +
                          std::to_string(after) + " more on the source");
        apply_all(tc, server.sql,
                  std::vector<operation>(after,
                                         operation{.kind = op_kind::insert_rows, .count = 1}));
        const auto result{fetch_with(storage->config_path)};
        pbt::note(tc, "fetch: " + result.describe());
        pbt::require(!result.signaled, "fetch crashed (" + result.describe() + ")");
        const auto stored_after{stored_files()};
        std::string added;
        for (const auto &name : stored_after) {
          if (!stored_before.contains(name)) {
            added += name + " ";
          }
        }
        if (result.exit_code == 0 || !added.empty()) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage, 15U));
        }
        pbt::require(result.exit_code != 0,
                     "fetch exited 0 although " +
                         (damage == "wrong_kek_bytes" ? std::string{"the keyring's KEK is wrong"}
                                                      : "the encryption record of " + last +
                                                            " is damaged (" + damage + ")") +
                         " (a GTID-mode start must validate the last binlog's record and "
                         "unwrap its key)");
        pbt::require(added.empty(), "the refused fetch wrote new files: " + added);
      },
      {.test_cases = 20U, .slow = true});
}

// ===========================================================================
// D88: a failed first start does not lock an empty storage to its mode
// ===========================================================================

// Hrvoje's ticket 110 (PBS-60): storage_core writes metadata.json with the
// configured replication mode when it opens an empty storage, before it
// connects to the source. A first start that fails before storing anything
// (GTID mode against a gtid_mode OFF source, or nothing listening on the
// source port) leaves a storage without binlogs; a storage without binlogs
// has nothing to protect, so the next fetch with the other replication
// mode (the corrected configuration) succeeds and stores the source's
// binlogs / transactions.
BOOST_AUTO_TEST_CASE(FailedFirstStartDoesNotLockReplicationModeMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        const auto direction{tc.draw("direction", gs::sampled_from<std::string>(
                                                      {"gtid->position", "position->gtid"}))};
        const bool first_gtid{direction == "gtid->position"};
        // the source must suit the second (corrected) mode
        start_case(tc, server, first_gtid ? "OFF" : "ON");
        auto options{draw_options(tc, first_gtid)};
        std::string failure{"nothing listening"};
        if (first_gtid && tc.draw("gtid_mode_off_failure", gs::booleans())) {
          failure = "source gtid_mode OFF";
        }
        if (failure == "nothing listening") {
          // a port that was free a moment ago
          const int probe{::socket(AF_INET, SOCK_STREAM, 0)};
          sockaddr_in address{};
          address.sin_family = AF_INET;
          address.sin_port = 0;
          address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
          socklen_t length{sizeof address};
          // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
          ::bind(probe, reinterpret_cast<sockaddr *>(&address), sizeof address);
          ::getsockname(probe, reinterpret_cast<sockaddr *>(&address), &length);
          // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
          ::close(probe);
          options.mysql_port = ntohs(address.sin_port);
        }
        pbt::note(tc, direction + "; first start: " + describe(options) + "; failure: " +
                          failure);
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload:");
        auto workload{draw_workload(tc, server.info, 4U)};
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);

        // pull retries an unreachable source forever: only fetch there
        const auto operation_name{
            failure == "nothing listening"
                ? std::string{"fetch"}
                : tc.draw("first_operation", gs::sampled_from<std::string>({"fetch", "pull"}))};
        {
          background_run process{{operation_name, storage->config_path}};
          const auto [result, in_time]{process.wait_for(std::chrono::seconds{60})};
          pbt::note(tc, "first " + operation_name + ": " +
                            (in_time ? result.describe() : std::string{"killed after 60 s"}));
          pbt::require(in_time && !result.signaled && result.exit_code != 0,
                       "premise: the first " + operation_name + " (" + failure +
                           ") was expected to fail");
        }
        const auto listing{list(tc, *storage)};
        pbt::require(listing.at("result").as_array().empty(),
                     "premise: the failed first start stored no binlog");
        pbt::note(tc, "storage objects after the failed start: " +
                          storage_objects_text(*storage));

        // the corrected configuration: the other mode, the real source port
        auto second{options};
        second.gtid_mode = !first_gtid;
        second.mysql_port.reset();
        if (second.gtid_mode) {
          second.verify_checksum = true;
          second.rewrite_file_size = tc.draw(
              "rewrite_file_size_after", gs::sampled_from<std::string>({"1G", "16K", "64K"}));
        } else {
          second.rewrite_file_size.reset();
        }
        auto config{json::parse(read_file(storage->config_path)).as_object()};
        config["connection"].as_object()["port"] = unsigned{settings().port};
        {
          auto &replication{config["replication"].as_object()};
          replication["mode"] = second.gtid_mode ? "gtid" : "position";
          replication["verify_checksum"] = second.verify_checksum;
          if (second.rewrite_file_size) {
            replication["rewrite"] = json::object{{"base_file_name", "rw"},
                                                  {"file_size", *second.rewrite_file_size}};
          } else {
            replication.erase("rewrite");
          }
        }
        std::ofstream{storage->config_path, std::ios::trunc} << json::serialize(config);
        storage->options = second;
        pbt::note(tc, "corrected configuration: " + describe(second));

        const auto result{run({"fetch", storage->config_path})};
        if (result.signaled || result.exit_code != 0) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage, 10U));
        }
        pbt::require(!result.signaled && result.exit_code == 0,
                     "fetch with the corrected configuration (" +
                         std::string{second.gtid_mode ? "gtid" : "position"} +
                         " mode) on a storage that holds no binlog was refused (" +
                         result.describe() + "): the failed first start locked its mode");
        require_storage_matches_server(tc, server.sql, server.info, *storage);
      },
      {.test_cases = 12U, .slow = true});
}

// ---------------------------------------------------------------------------
// D91: commands of a logged-in client and the size of pull's log (Hrvoje's
// ticket 93)
// ---------------------------------------------------------------------------
namespace {

struct listener_command_outcome {
  std::string login_error;
  std::size_t answered{0U};
  std::string first_error;
};

// logs in to the listener as its replication user and sends the commands on
// one session: "ping" is COM_PING, anything else a COM_QUERY statement; stops
// at the first command that is not answered
listener_command_outcome send_commands_to_listener(const std::vector<std::string> &commands) {
  listener_command_outcome outcome;
  MYSQL *handle{::mysql_init(nullptr)};
  if (handle == nullptr) {
    throw std::runtime_error{"mysql_init failed"};
  }
  const unsigned timeout{10U};
  ::mysql_options(handle, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
  ::mysql_options(handle, MYSQL_OPT_READ_TIMEOUT, &timeout);
  const bool get_public_key{true};
  ::mysql_options(handle, MYSQL_OPT_GET_SERVER_PUBLIC_KEY, &get_public_key);
  ::mysql_options(handle, MYSQL_DEFAULT_AUTH, "caching_sha2_password");
  if (::mysql_real_connect(handle, "127.0.0.1", "replica", "replica-password", nullptr,
                           listener_port(), nullptr, 0) == nullptr) {
    outcome.login_error = ::mysql_error(handle);
  } else {
    for (const auto &command : commands) {
      int status{0};
      if (command == "ping") {
        status = ::mysql_ping(handle);
      } else {
        status = ::mysql_real_query(handle, command.data(), command.size());
        if (status == 0) {
          if (MYSQL_RES *result{::mysql_store_result(handle)}; result != nullptr) {
            ::mysql_free_result(result);
          }
        }
      }
      if (status != 0) {
        outcome.first_error = command + ": " + std::to_string(::mysql_errno(handle)) + " " +
                              ::mysql_error(handle);
        break;
      }
      ++outcome.answered;
    }
  }
  ::mysql_close(handle);
  return outcome;
}

std::size_t count_lines(const std::string &text) {
  return static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'));
}

} // namespace

// A client logged in to the listener with the replication account sends 200
// - 1000 commands on one session - COM_PING or SELECT @@GLOBAL.SERVER_ID, as
// a monitoring probe or a replica's keepalive would - at the default info
// log level. pull's log must not grow with the number of commands: at most
// 32 + commands / 10 new lines (the session's connect / login / disconnect
// lines and a summary or rate-limited line per ten commands fit; one line
// per command does not). Hrvoje's ticket 93: every query or ping writes two
// info lines (print_client_command() "parsed ... client command" and
// print_generic() "generated ... packet"), without a limit - one connection
// grows the log by about 0.5 MB/s.
BOOST_AUTO_TEST_CASE(ClientCommandsDoNotFloodListenerLogMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        fetch(tc, *storage);
        pull_process pull{tc, *storage};
        pull.wait_until_listening();
        wait_ms(500U);

        const auto count{tc.draw("commands", gs::integers<std::size_t>(
                                                 {.min_value = 200U, .max_value = 1000U}))};
        const auto mix{tc.draw("mix", gs::sampled_from<std::string>(
                                          {"ping", "SELECT @@GLOBAL.SERVER_ID", "alternating"}))};
        std::vector<std::string> commands;
        commands.reserve(count);
        for (std::size_t i{0U}; i < count; ++i) {
          if (mix == "alternating") {
            commands.emplace_back(i % 2U == 0U ? "ping" : "SELECT @@GLOBAL.SERVER_ID");
          } else {
            commands.push_back(mix);
          }
        }
        const auto before{read_file_if_exists(storage->log())};
        const auto started{std::chrono::steady_clock::now()};
        const auto outcome{send_commands_to_listener(commands)};
        const auto elapsed_ms{std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - started)
                                  .count()};
        wait_ms(500U);
        pull.require_running();
        const auto after{read_file_if_exists(storage->log())};
        pull.stop();

        pbt::require(outcome.login_error.empty(),
                     "login to the listener failed: " + outcome.login_error);
        pbt::require(outcome.first_error.empty(),
                     "the listener did not answer command " +
                         std::to_string(outcome.answered + 1U) + ": " + outcome.first_error);
        pbt::require(after.size() >= before.size() && after.starts_with(before),
                     "pull's log was rewritten or truncated while the client ran");
        const auto added{after.substr(before.size())};
        const auto added_lines{count_lines(added)};
        pbt::note(tc, std::to_string(count) + " commands (" + mix + ") in " +
                          std::to_string(elapsed_ms) + " ms: the log grew by " +
                          std::to_string(added_lines) + " lines, " +
                          std::to_string(added.size()) + " bytes; first new lines:\n" +
                          added.substr(0U, 600U));
        const std::size_t allowed{32U + count / 10U};
        pbt::require(added_lines <= allowed,
                     "pull's log grew by " + std::to_string(added_lines) + " lines (" +
                         std::to_string(added.size()) + " bytes) for " + std::to_string(count) +
                         " commands of one logged-in client (" + mix + "); at most " +
                         std::to_string(allowed) +
                         " expected - the info log grows with every client command");
      },
      {.test_cases = 10U, .slow = true});
}

// ===========================================================================
// D95: a zero-byte binlog metadata object on S3
// ===========================================================================

// Hrvoje's ticket 115 (Low): an object of 0 bytes cannot be read from S3
// servers that omit ActualObjectSize from their 416 InvalidRange answer to
// the CRT client's first ranged GET (SeaweedFS - our S3 backend -, Garage,
// VersityGW; AWS and MinIO answer 200 with an empty body). One fetch stores
// 1 - 4 transactions in 1 - 3 binlogs on S3; then one binlog's <binlog>.json
// is replaced by an object of 0 bytes (through the SeaweedFS filer). A
// zero-byte object must read as empty content, so the damage is reported as
// damaged binlog metadata, never as an S3 InvalidRange error:
// - list (querying_only mode, which skips binlogs with invalid metadata)
//   succeeds and lists every other binlog;
// - fetch refuses the damaged storage (exit code != 0, no crash), changes
//   no object, and its error is not an InvalidRange error.
BOOST_AUTO_TEST_CASE(ZeroByteMetadataObjectReadsAsEmptyOnS3MySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        options.s3 = true;
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        const auto binlogs{
            tc.draw("binlogs", gs::integers<std::size_t>({.min_value = 1U, .max_value = 3U}))};
        std::vector<operation> workload;
        for (std::size_t binlog{0U}; binlog < binlogs; ++binlog) {
          if (binlog != 0U) {
            workload.push_back(operation{.kind = op_kind::flush});
          }
          const auto transactions{tc.draw(
              "transactions", gs::integers<std::size_t>({.min_value = 1U, .max_value = 2U}))};
          for (std::size_t i{0U}; i < transactions; ++i) {
            workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
          }
        }
        apply_all(tc, server.sql, workload);
        fetch(tc, *storage);
        const auto names{listed_names(tc, *storage)};
        pbt::require(!names.empty(), "oracle: the storage has a binlog");
        // the draw does not depend on the storage: modulo the listed count
        const auto pick{
            tc.draw("damaged_index", gs::integers<std::size_t>({.min_value = 0U,
                                                                .max_value = 7U}))};
        const auto damaged{names[pick % names.size()]};
        const auto object{damaged + ".json"};

        // replace the object by 0 bytes through the filer (raw PUT, then a
        // multipart upload if the filer kept the old content)
        const auto empty_file{storage->directory.path() / "empty.json"};
        std::ofstream{empty_file, std::ios::trunc}.flush();
        const auto object_is_empty{[&]() {
          try {
            return storage->stored(object).empty();
          } catch (const std::exception &) {
            return false;
          }
        }};
        std::ignore = run_curl("--fail -X PUT --data-binary '@" + empty_file.string() + "' '" +
                               storage->s3->filer + "/" + object + "'");
        if (!object_is_empty()) {
          std::ignore = run_curl("--fail -F 'file=@" + empty_file.string() + ";filename=" +
                                 object + "' '" + storage->s3->filer + "/'");
        }
        if (!object_is_empty()) {
          pbt::infrastructure_error("cannot replace the S3 object " + object +
                                    " by 0 bytes through the SeaweedFS filer: " +
                                    storage_objects_text(*storage));
        }
        const auto objects_before{storage_objects_text(*storage)};
        pbt::note(tc, std::to_string(names.size()) + " binlog(s) " + joined(names) + "; " +
                          object + " replaced by 0 bytes; objects: " + objects_before);

        const auto listed{run({"list", storage->config_path})};
        pbt::note(tc, "list: " + listed.describe());
        pbt::require(!listed.signaled, "list crashed (" + listed.describe() + ")");
        pbt::require(listed.output.find("InvalidRange") == std::string::npos,
                     "list reported an S3 InvalidRange error for the zero-byte object " +
                         object + " (a zero-byte object must read as empty content): " +
                         listed.output.substr(0U, 400U));
        pbt::require(listed.exit_code == 0,
                     "list failed (" + listed.describe() +
                         ") although querying skips a binlog with invalid metadata: " +
                         listed.output.substr(0U, 400U));
        std::vector<std::string> expected;
        for (const auto &name : names) {
          if (name != damaged) {
            expected.push_back(name);
          }
        }
        pbt::require_equal(joined(listed_names(tc, *storage)), joined(expected),
                           "list: every binlog but " + damaged);

        const auto result{fetch_with(storage->config_path)};
        const auto log{log_tail(*storage, 12U)};
        pbt::note(tc, "fetch: " + result.describe() + "; binlog_server log:" + log);
        pbt::require(!result.signaled, "fetch crashed (" + result.describe() + ")");
        pbt::require((result.output + log).find("InvalidRange") == std::string::npos,
                     "fetch reported an S3 InvalidRange error for the zero-byte object " +
                         object +
                         " instead of damaged binlog metadata (a zero-byte object must "
                         "read as empty content)");
        pbt::require(result.exit_code != 0,
                     "fetch exited 0 although the metadata of " + damaged + " is empty");
        pbt::require_equal(storage_objects_text(*storage), objects_before,
                           "objects after the refused fetch");
      },
      {.test_cases = 10U, .slow = true});
}

// ===========================================================================
// D96: a planted symlink at the telemetry report's temporary name
// ===========================================================================

// Hrvoje's ticket 66 (Medium): pull writes each telemetry report to
// "<unix_ts>-<tag>.tmp" in the telemetry directory and renames it to
// "<unix_ts>-<tag>.json" (telemetry.cpp write_report()). The tag is fixed
// for the process and visible in the first report's name, the timestamp is
// the current second, so anyone who can write to the (shared) telemetry
// directory can predict the next names. The temporary file is opened with
// std::ofstream (O_CREAT | O_TRUNC, no O_NOFOLLOW / O_EXCL), so a symlink
// planted there is followed.
//
// pull runs with telemetry on (grace_interval 20s, scrape_interval 10s) in a
// directory of the case. Once the first report exists, every temporary
// name of the next 50 seconds is planted as a symlink to a file outside the
// directory - an existing file (random content, mode 0600) or a missing
// one. After at least one more report attempt the target must be untouched:
// an existing file keeps its content and mode, a missing one is not
// created. pull keeps running either way (README: a telemetry write failure
// is only a warning).
BOOST_AUTO_TEST_CASE(TelemetryWriteDoesNotFollowPlantedSymlinkMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        options.s3 = false;  // telemetry is local whatever the storage
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        apply_all(tc, server.sql, {operation{.kind = op_kind::insert_rows, .count = 1}});
        fetch(tc, *storage);

        const auto telemetry_dir{storage->directory.path() / "telemetry"};
        fs::create_directories(telemetry_dir);
        const auto target_kind{tc.draw(
            "target", gs::sampled_from<std::string>({"existing file", "missing file"}))};
        const auto target{storage->directory.path() / "outside" / "victim.cnf"};
        fs::create_directories(target.parent_path());
        std::string target_content;
        if (target_kind == "existing file") {
          const auto length{tc.draw(
              "target_length", gs::integers<std::size_t>({.min_value = 1U, .max_value = 64U}))};
          target_content = "# victim " + std::string(length, 'v') + "\n";
          std::ofstream{target, std::ios::binary | std::ios::trunc} << target_content;
          fs::permissions(target, fs::perms::owner_read | fs::perms::owner_write,
                          fs::perm_options::replace);
        }
        const auto target_perms_before{target_kind == "existing file"
                                           ? fs::status(target).permissions()
                                           : fs::perms::none};

        {
          auto config{json::parse(read_file(storage->config_path)).as_object()};
          config["telemetry"] = json::object{{"enabled", true},
                                             {"path", telemetry_dir.string()},
                                             {"grace_interval", "20s"},
                                             {"scrape_interval", "10s"},
                                             {"history_keep_interval", "1d"}};
          std::ofstream{storage->config_path, std::ios::trunc} << json::serialize(config);
        }

        pull_process pull{tc, *storage};
        // the first report (grace_interval 20 s): its name gives the tag
        std::string tag;
        const auto first_deadline{std::chrono::steady_clock::now() + std::chrono::seconds{60}};
        while (tag.empty()) {
          pull.require_running();
          std::error_code ec;
          for (const auto &entry : fs::directory_iterator{telemetry_dir, ec}) {
            if (entry.path().extension() == ".json") {
              const auto stem{entry.path().stem().string()};
              const auto dash{stem.find('-')};
              if (dash != std::string::npos && dash + 1U < stem.size()) {
                tag = stem.substr(dash + 1U);
              }
            }
          }
          if (tag.empty()) {
            if (std::chrono::steady_clock::now() >= first_deadline) {
              pbt::note(tc, "binlog_server log:" + log_tail(*storage, 15U));
              pbt::fail("oracle: pull wrote no telemetry report to " + telemetry_dir.string() +
                        " within 60 s (grace_interval 20s)");
            }
            wait_ms(200U);
          }
        }
        const auto reports_logged{[&storage]() {
          const auto log{read_file_if_exists(storage->log())};
          std::size_t count{0U};
          for (const std::string_view text :
               {"telemetry: wrote report", "telemetry: report write failed",
                "telemetry: could not finalize"}) {
            for (auto pos{log.find(text)}; pos != std::string::npos;
                 pos = log.find(text, pos + 1U)) {
              ++count;
            }
          }
          return count;
        }};
        const auto attempts_before{reports_logged()};

        const auto now_seconds{std::chrono::duration_cast<std::chrono::seconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count()};
        std::size_t planted{0U};
        for (std::int64_t second{now_seconds - 1}; second <= now_seconds + 50; ++second) {
          const auto link{telemetry_dir / (std::to_string(second) + "-" + tag + ".tmp")};
          std::error_code ec;
          fs::create_symlink(target, link, ec);
          if (!ec) {
            ++planted;
          }
        }
        pbt::require(planted > 40U, "oracle: could not plant the symlinks in " +
                                        telemetry_dir.string());
        pbt::note(tc, "tag " + tag + "; " + std::to_string(planted) + " symlinks <ts>-" + tag +
                          ".tmp -> " + target.string() + " (" + target_kind + ")");

        // at least one report attempt while the links are in place
        // (scrape_interval 10 s)
        const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{35}};
        while (reports_logged() < attempts_before + 2U &&
               std::chrono::steady_clock::now() < deadline) {
          pull.require_running();
          wait_ms(200U);
        }
        const auto attempts{reports_logged() - attempts_before};
        pull.require_running();
        const auto log{log_tail(*storage, 8U)};
        pull.stop();
        pbt::note(tc, std::to_string(attempts) + " report attempt(s) after planting; log:" + log);
        pbt::require(attempts >= 1U,
                     "oracle: pull made no telemetry report attempt in 35 s after planting "
                     "(scrape_interval 10s)");

        std::error_code ec;
        if (target_kind == "existing file") {
          const auto content{read_file_if_exists(target)};
          const auto perms_after{fs::status(target, ec).permissions()};
          pbt::require(content == target_content,
                       "the telemetry report write followed a planted symlink: " +
                           target.string() + " (outside the telemetry directory) now holds " +
                           std::to_string(content.size()) + " bytes: " + content.substr(0U, 200U));
          pbt::require(perms_after == target_perms_before,
                       "the telemetry report write followed a planted symlink: the mode of " +
                           target.string() + " changed (0600 before)");
        } else {
          pbt::require(!fs::exists(fs::symlink_status(target, ec)),
                       "the telemetry report write followed a planted symlink: it created " +
                           target.string() + " (outside the telemetry directory) with: " +
                           read_file_if_exists(target).substr(0U, 200U));
        }
      },
      {.test_cases = 5U, .slow = true});
}

// ===========================================================================
// D97: another server behind the source's address, within one pull
// ===========================================================================

// Hrvoje's ticket 25 (PBS-141, Medium), its in-run part (his
// pull_reconnect_test of 2026-12-18: "another server on the source's port
// goes unnoticed"). D41 changes the source between fetch runs; here one
// pull keeps running while the server behind the source's address changes.
// pull reaches the source through a TCP proxy. Once pull has caught up, the
// second private server (its own server_uuid and its own binlog.000001,
// reset to an empty server) gets 1 - 6 operations and 1 - 30 inserted rows;
// then the proxy sends new connections to it and closes pull's connection.
// pull reconnects (idle_time 1 s) and runs on for 8 s while the new server
// gets 0 - 3 more operations. pull may stop or keep refusing that server,
// but it must not store its events: afterwards the storage is still a copy
// of the source it was written from (or, as D41 allows for fetch, exactly a
// copy of the new server). The storage records no server_uuid or binlog
// lineage, so a reconnect cannot tell the new server from the old one.
BOOST_AUTO_TEST_CASE(PullReconnectToAnotherServerIsNotFollowedMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        const auto proxy{make_mysql_proxy()};
        options.mysql_port = proxy->port();
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload on the source:");
        auto before{draw_workload(tc, server.info, 6U)};
        before.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, before);
        pull_process pull{tc, *storage};
        wait_until_pull_caught_up(tc, server.sql, pull);
        pull.require_running();

        // the other server: empty, with its own server_uuid and binlogs
        replica_session other;
        const server_info other_reset_info{inspect(other.sql())};
        reset_server(other.sql(), other_reset_info, 1073741824U);
        const server_info other_info{inspect(other.sql())};
        pbt::note(tc, "workload on the other server, before the switch:");
        auto other_workload{draw_workload(tc, other_info, 6U)};
        other_workload.push_back(operation{
            .kind = op_kind::insert_rows,
            .count = tc.draw("rows_on_other", gs::integers<int>({.min_value = 1, .max_value = 30}))});
        apply_all(tc, other.sql(), other_workload);
        pull.require_running();

        pbt::note(tc, "the source's address now leads to the other server; pull's "
                      "connection closed");
        proxy->set_upstream_port(replica_port());
        proxy->drop_connections();
        wait_ms(2000U);
        const auto more{tc.draw("operations_after_switch",
                                gs::integers<std::size_t>({.min_value = 0U, .max_value = 3U}))};
        if (more > 0U) {
          pbt::note(tc, "workload on the other server, after the switch:");
          apply_all(tc, other.sql(), draw_workload(tc, other_info, more));
        }
        wait_ms(6000U);

        std::string outcome;
        if (const auto exited{pull.wait_for_exit(std::chrono::seconds{1})}; exited) {
          outcome = "pull exited on its own (" + exited->describe() + ")";
          if (exited->signaled) {
            pbt::note(tc, "binlog_server log:" + log_tail(*storage, 15U));
          }
          pbt::require(!exited->signaled,
                       "pull crashed after the server behind the source's address changed (" +
                           exited->describe() + ")");
        } else {
          outcome = "pull still running after 8 s, stopped";
          pull.stop();
        }
        pbt::note(tc, outcome);

        try {
          require_storage_matches_server(tc, server.sql, server.info, *storage);
          return;
        } catch (const pbt::property_violation &violation) {
          std::string reason{violation.what()};
          if (constexpr std::string_view prefix{"PROPERTY VIOLATED: "};
              reason.starts_with(prefix)) {
            reason.erase(0U, prefix.size());
          }
          try {
            // exactly a copy of the new server (as D41 allows for fetch)
            require_storage_matches_server(tc, other.sql(), other_info, *storage);
            pbt::note(tc, "the storage is a copy of the new server");
            return;
          } catch (const pbt::property_violation &) {
          }
          pbt::note(tc, "binlog_server log:" + log_tail(*storage, 20U));
          pbt::fail("pull followed another server behind the source's address after a "
                    "reconnect (" + outcome + "): the storage is a copy of neither the "
                    "source it was written from nor the new server: " + reason);
        }
      },
      {.test_cases = 12U, .slow = true});
}

// ===========================================================================
// D98: a short S3 outage while pull collects
// ===========================================================================

// Hrvoje's ticket 98 (PBS-176, Medium). README on pull: "Any
// network-related error (network issues, server down, etc) encountered in
// this mode does not result in immediate termination of the program.
// Instead, another reconnection attempt is made." D12
// (S3OutageWhileCollectingStopsPullMySQL) holds the agreed behaviour for an
// outage that outlasts the AWS SDK's retries (pull exits with a failure
// code). This property covers the short outage of an S3 restart, a
// failover or a network blip: the S3 endpoint (a TCP proxy in front of
// SeaweedFS) is down for 1 - 10 s while pull collects with checkpoint_size
// 1 or checkpoint_interval 1s, and the source commits 1 - 5 rows during the
// outage. The outage is drawn as one of two kinds: "connections closed"
// (the proxy accepts and closes at once, a reset) or "connection refused"
// (the proxy stops listening, as a host whose S3 server process was killed
// or restarted; added after Jenkins #69, where 8 cases of the first kind,
// up to 10 s, all passed). pull must still run 15 s after S3 is back,
// catch up with the transactions committed after the outage, and its
// storage must match the source. Today an upload that fails after the SDK's retries ends pull
// (collector_context catches only easymysql::core_error); Hrvoje saw an
// exit 8 s after the S3 server was killed. If upstream makes pull retry S3
// errors without limit, D12's oracle for a long outage changes with it.
BOOST_AUTO_TEST_CASE(ShortS3OutageDoesNotStopPullMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        const auto proxy{make_s3_proxy()};
        options.s3 = true;
        options.s3_port = proxy->port();
        options.checkpoint_size.reset();
        options.checkpoint_interval.reset();
        if (tc.draw("checkpoint", gs::sampled_from<std::string>({"size 1", "interval 1s"})) ==
            "size 1") {
          options.checkpoint_size = "1";
        } else {
          options.checkpoint_interval = "1s";
        }
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload before the outage:");
        auto before{draw_workload(tc, server.info, 4U)};
        before.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, before);
        pull_process pull{tc, *storage};
        wait_until_pull_caught_up(tc, server.sql, pull);
        pull.require_running();

        const auto outage_ms{tc.draw(
            "outage_ms", gs::integers<std::uint64_t>({.min_value = 1000U, .max_value = 10000U}))};
        const auto rows{
            tc.draw("rows_during_outage", gs::integers<int>({.min_value = 1, .max_value = 5}))};
        const auto outage_kind{tc.draw(
            "outage_kind",
            gs::sampled_from<std::string>({"connections closed", "connection refused"}))};
        pbt::note(tc, "S3 down (" + outage_kind + ") for " + std::to_string(outage_ms) +
                          " ms; " + std::to_string(rows) + " row(s) inserted during the outage");
        const auto outage_start{std::chrono::steady_clock::now()};
        const auto elapsed_ms{[&outage_start]() {
          return static_cast<std::uint64_t>(
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - outage_start)
                  .count());
        }};
        if (outage_kind == "connection refused") {
          proxy->set_refusing(true);
        } else {
          proxy->set_down(true);
        }
        for (int i{0}; i < rows; ++i) {
          apply(server.sql, operation{.kind = op_kind::insert_rows, .count = 1});
          wait_ms(outage_ms / static_cast<std::uint64_t>(rows + 1));
        }
        if (const auto elapsed{elapsed_ms()}; elapsed < outage_ms) {
          wait_ms(outage_ms - elapsed);
        }
        proxy->set_refusing(false);
        proxy->set_down(false);
        const auto down_for{elapsed_ms()};

        // the retries (the SDK's or PBS's own) get through once S3 is back
        if (const auto exited{pull.wait_for_exit(std::chrono::seconds{15})}; exited) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage, 12U));
          pbt::require(!exited->signaled, "pull crashed during a short S3 outage (" +
                                              exited->describe() + ")");
          pbt::fail("pull stopped for good after a short S3 outage (" + outage_kind + ", " +
                    std::to_string(down_for) + " ms; " + exited->describe() +
                    "); README: in pull mode a network error leads to another attempt, "
                    "not to the end of the program");
        }
        pbt::note(tc, "S3 up again; workload after the outage:");
        auto after{draw_workload(tc, server.info, 3U)};
        after.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, after);
        wait_until_pull_caught_up(tc, server.sql, pull);
        pull.stop();
        require_storage_matches_server(tc, server.sql, server.info, *storage);
      },
      {.test_cases = 8U, .slow = true});
}

// ===========================================================================
// D99: an S3-compatible endpoint in a region other than us-east-1
// ===========================================================================

// Hrvoje's ticket 99 (PBS-186, Medium): the README's endpoint form
// http[s]://[<key>:<secret>@]<endpoint>[:<port>]/<bucket>/<path> has no
// place for a region, and PBS signs every request for the SDK default,
// us-east-1, so a server that checks the SigV4 scope against its own
// region (Garage by default, MinIO or Ceph RGW with a configured region)
// rejects every request. The S3 endpoint here is a TCP proxy in front of
// SeaweedFS that emulates a server in region R (drawn): it reads the
// credential scope of every request, answers a request signed for any
// other region itself with 400 AuthorizationHeaderMalformed (as AWS does),
// and forwards requests signed for R. The region is named in each of the
// two forms the ticket suggests: a storage.region setting and a region
// query in the storage URI (?region=R). At least one must work: fetch
// succeeds, every request is signed for R and the storage matches the
// server. A form PBS does not support may be refused (no request sent); a
// form that is ignored ends in the server's AuthorizationHeaderMalformed.
// If upstream picks another form, add it to 'forms'. (Premise: SeaweedFS
// accepts a signature whose scope names another region.)
BOOST_AUTO_TEST_CASE(S3EndpointRegionCanBeConfiguredMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        const auto proxy{make_s3_proxy()};
        options.s3 = true;
        options.s3_port = proxy->port();
        const auto region{tc.draw(
            "region", gs::sampled_from<std::string>(
                          {"eu-west-1", "eu-central-1", "us-west-2", "ap-southeast-2", "garage"}))};
        proxy->require_region(region);
        pbt::note(tc, "binlog_server: " + describe(options) + "; the S3 server's region: " +
                          region);
        const auto storage{make_storage(options)};
        auto workload{draw_workload(tc, server.info, 4U)};
        workload.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, workload);

        const auto base{json::parse(read_file(storage->config_path)).as_object()};
        std::vector<std::pair<std::string, json::object>> forms;
        {
          auto config{base};
          config["storage"].as_object()["region"] = region;
          forms.emplace_back("storage.region", config);
        }
        {
          auto config{base};
          const std::string uri{config.at("storage").as_object().at("uri").as_string()};
          config["storage"].as_object()["uri"] = uri + "?region=" + region;
          forms.emplace_back("a region query in storage.uri", config);
        }
        std::string outcomes;
        for (std::size_t index{0U}; index < forms.size(); ++index) {
          const auto &form_name{forms[index].first};
          const auto path{(storage->directory.path() /
                           ("config-region-" + std::to_string(index) + ".json"))
                              .string()};
          std::ofstream{path, std::ios::trunc} << json::serialize(forms[index].second);
          proxy->clear_signed_regions();
          const auto requests_before{proxy->http_requests()};
          const auto result{fetch_with(path)};
          const auto requests{proxy->http_requests() - requests_before};
          std::string signed_for;
          for (const auto &name : proxy->signed_regions()) {
            signed_for += (signed_for.empty() ? "" : ", ") + name;
          }
          const auto outcome{form_name + ": fetch " + result.describe() + ", " +
                             std::to_string(requests) + " request(s) to S3 signed for {" +
                             signed_for + "}"};
          pbt::note(tc, outcome);
          outcomes += (outcomes.empty() ? "" : "; ") + outcome;
          pbt::require(!result.signaled, "fetch with the region in " + form_name +
                                             " crashed (" + result.describe() + ")");
          if (result.exit_code == 0) {
            pbt::require(requests > 0U, "oracle: fetch with the region in " + form_name +
                                            " succeeded without a request through the proxy");
            pbt::require(signed_for == region,
                         "fetch with the region in " + form_name +
                             " succeeded, but its requests were signed for {" + signed_for +
                             "}, not only " + region);
            require_storage_matches_server(tc, server.sql, server.info, *storage);
            return;
          }
        }
        pbt::note(tc, "binlog_server log:" + log_tail(*storage, 10U));
        pbt::fail("an S3-compatible endpoint in region " + region +
                  " cannot be used: no configuration form names its region, and requests "
                  "are signed for another region (" + outcomes + ")");
      },
      {.test_cases = 6U, .slow = true});
}

// ===========================================================================
// D100: the S3 buffer directory and its files under any umask
// ===========================================================================

// Hrvoje's ticket 65 (Medium): with an S3 backend PBS keeps the binlog it
// is writing in a local buffer file (storage.fs_buffer_directory, default
// a new directory under $TMPDIR) until it is uploaded. s3_storage_backend
// creates the directory with std::filesystem::create_directories and the
// file with std::ofstream, both without an explicit mode, so they take the
// process umask: under umask 022 the buffered binlog data is readable by
// every local user, under 000 / 002 also writable (MySQL creates its
// binlogs 0640 whatever the umask; PBT-070 is the same issue for the file
// backend).
//
// fs_buffer_directory names a directory that does not exist yet (directly
// in the case directory, or one level below a missing parent). pull runs
// under a drawn umask (000, 002, 022 or 027); once it has caught up and
// another row has been inserted, the buffer directories PBS created and
// every file in them must give no access to other users and no write
// access to the group (mode & 0027 == 0). The ticket's second part (an
// existing buffer directory owned by another account must be refused)
// needs a second account and is not covered.
BOOST_AUTO_TEST_CASE(S3BufferIsNotAccessibleToOtherUsersMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        auto options{draw_options(tc)};
        options.s3 = true;
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        const auto mask{tc.draw("umask", gs::sampled_from<int>({0000, 0002, 0022, 0027}))};
        const auto layout{tc.draw(
            "buffer_layout", gs::sampled_from<std::string>({"missing directory",
                                                           "missing parent"}))};
        const auto top{storage->directory.path() / "pbs-buffer"};
        const auto buffer{layout == "missing parent" ? top / "spool" : top};
        {
          auto config{json::parse(read_file(storage->config_path)).as_object()};
          config["storage"].as_object()["fs_buffer_directory"] = buffer.string();
          std::ofstream{storage->config_path, std::ios::trunc} << json::serialize(config);
        }
        const auto octal_mode{[](fs::perms perms) {
          std::ostringstream text;
          text << '0' << std::oct << (static_cast<unsigned>(perms) & 0777U);
          return text.str();
        }};
        const auto mask_text{[mask]() {
          std::ostringstream text;
          text << '0' << std::oct << mask;
          return text.str();
        }()};
        pbt::note(tc, "umask " + mask_text + "; fs_buffer_directory " + buffer.string() + " (" + layout + ")");

        apply(server.sql, operation{.kind = op_kind::insert_rows, .count = 1});
        // pull inherits the umask at fork (in pull_process's constructor)
        const auto previous_mask{::umask(static_cast<mode_t>(mask))};
        std::optional<pull_process> pull;
        try {
          pull.emplace(tc, *storage);
        } catch (...) {
          ::umask(previous_mask);
          throw;
        }
        ::umask(previous_mask);
        wait_until_pull_caught_up(tc, server.sql, *pull);
        apply(server.sql, operation{.kind = op_kind::insert_rows, .count = 1});
        wait_until_pull_caught_up(tc, server.sql, *pull);

        // what PBS created, and the most open mode seen of each entry; the
        // buffer file of the open binlog exists while pull runs
        std::map<std::string, fs::perms> seen;
        const auto scan{[&]() {
          std::error_code ec;
          for (const auto &directory : {top, buffer}) {
            if (fs::is_directory(directory, ec)) {
              seen[directory.string() + "/"] |= fs::status(directory, ec).permissions();
            }
          }
          for (const auto &entry : fs::directory_iterator{buffer, ec}) {
            if (entry.is_regular_file(ec)) {
              seen[entry.path().string()] |= entry.status(ec).permissions();
            }
          }
        }};
        const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{5}};
        std::size_t files{0U};
        do {
          pull->require_running();
          scan();
          files = static_cast<std::size_t>(std::count_if(
              seen.begin(), seen.end(), [](const auto &item) { return item.first.back() != '/'; }));
          wait_ms(100U);
        } while (files == 0U && std::chrono::steady_clock::now() < deadline);
        pull->stop();

        std::string listing;
        for (const auto &[path, perms] : seen) {
          listing += " " + path + " " + octal_mode(perms) + ";";
        }
        pbt::note(tc, std::to_string(files) + " buffer file(s) seen:" + listing);
        pbt::require(fs::is_directory(buffer),
                     "oracle: pull did not create the buffer directory " + buffer.string());
        constexpr auto too_open{fs::perms::group_write | fs::perms::others_all};
        for (const auto &[path, perms] : seen) {
          pbt::require((perms & too_open) == fs::perms::none,
                       "the S3 buffer is accessible to other users: " + path + " has mode " +
                           octal_mode(perms) + " under umask " + mask_text +
                           " (it holds binlog data before the upload; expected no "
                                 "group write and no access for others)");
        }
      },
      {.test_cases = 8U, .slow = true});
}

// ===========================================================================
// D101: pull in GTID mode across a gtid_mode walk of the source
// ===========================================================================

// Hrvoje's ticket 102 (Medium, related PBS-176): the README says that in
// pull mode a network error "does not result in immediate termination of
// the program. Instead, another reconnection attempt is made."
// connection::fetch_binlog_event() treats only CR_SERVER_LOST as a lost
// connection; every other error, including the ER 1236 replies a source
// sends to COM_BINLOG_DUMP_GTID, ends pull with exit code 1. Two of those
// replies clear on their own:
// - the source is below gtid_mode=ON when pull (re)connects (the
//   documented OFF <-> OFF_PERMISSIVE <-> ON_PERMISSIVE <-> ON walk):
//   "The replication sender thread cannot start in AUTO_POSITION mode:
//   this server has GTID_MODE = ON_PERMISSIVE instead of ON.";
// - a dump reaches an anonymous transaction committed at OFF_PERMISSIVE /
//   OFF: "Cannot replicate anonymous transaction when AUTO_POSITION = 1";
//   once the source is ON again and has rotated, a new dump starts in the
//   new binlog and gets past it.
//
// pull runs in GTID mode against a gtid_mode=ON source and catches up. The
// source steps down to a drawn mode (ON_PERMISSIVE, OFF_PERMISSIVE or OFF),
// committing 0 - 2 GTID rows at ON_PERMISSIVE on the way down and 0 - 3
// rows at the lowest mode (anonymous below ON_PERMISSIVE); then its dump
// threads are killed (pull reconnects while the source is below ON) and
// the source stays there for 2 - 6 s before stepping back up to ON. No row
// is committed on the way up (a GTID committed after an anonymous
// transaction would make every later dump start before it), then the
// source rotates and commits 1 - 3 rows. pull must still be running, catch
// up, and hold every GTID transaction of the source: the whole server
// stream when no anonymous transaction was written, otherwise exactly the
// server's gtid_executed (anonymous transactions cannot be stored in GTID
// mode).
BOOST_AUTO_TEST_CASE(GtidModeWalkDoesNotStopPullMySQL) {
  pbt::check(
      [](hegel::TestCase &tc) {
        server_session server;
        start_case(tc, server);
        const auto options{draw_options(tc, true)};
        pbt::note(tc, "binlog_server: " + describe(options));
        const auto storage{make_storage(options)};
        pbt::note(tc, "workload before the walk:");
        auto before{draw_workload(tc, server.info, 4U)};
        before.push_back(operation{.kind = op_kind::insert_rows, .count = 1});
        apply_all(tc, server.sql, before);
        pull_process pull{tc, *storage};
        wait_until_pull_caught_up(tc, server.sql, pull);
        pull.require_running();

        const auto lowest{tc.draw(
            "lowest_gtid_mode",
            gs::sampled_from<std::string>({"ON_PERMISSIVE", "OFF_PERMISSIVE", "OFF"}))};
        const auto rows_on_permissive{tc.draw(
            "rows_at_on_permissive", gs::integers<int>({.min_value = 0, .max_value = 2}))};
        const auto rows_at_lowest{
            tc.draw("rows_at_lowest", gs::integers<int>({.min_value = 0, .max_value = 3}))};
        const auto hold_ms{tc.draw(
            "hold_ms", gs::integers<std::uint64_t>({.min_value = 2000U, .max_value = 6000U}))};
        const bool anonymous{lowest != "ON_PERMISSIVE" && rows_at_lowest > 0};
        const std::string walk{"ON -> " + lowest + " -> ON"};
        pbt::note(tc, "source gtid_mode walk " + walk + ": " +
                          std::to_string(rows_on_permissive) +
                          " row(s) at ON_PERMISSIVE on the way down, " +
                          std::to_string(rows_at_lowest) + " row(s) at " + lowest +
                          (anonymous ? " (anonymous)" : "") + ", held " +
                          std::to_string(hold_ms) + " ms");

        set_gtid_mode(server.sql, server.info, "ON_PERMISSIVE");
        for (int i{0}; i < rows_on_permissive; ++i) {
          apply(server.sql, operation{.kind = op_kind::insert_rows, .count = 1});
        }
        set_gtid_mode(server.sql, server.info, lowest);
        for (int i{0}; i < rows_at_lowest; ++i) {
          apply(server.sql, operation{.kind = op_kind::insert_rows, .count = 1});
        }
        // pull's next connection meets the source below ON
        kill_dump_threads(server.sql);
        wait_ms(hold_ms);
        set_gtid_mode(server.sql, server.info, "ON");
        apply(server.sql, operation{.kind = op_kind::flush});
        const auto rows_after{
            tc.draw("rows_after", gs::integers<int>({.min_value = 1, .max_value = 3}))};
        for (int i{0}; i < rows_after; ++i) {
          apply(server.sql, operation{.kind = op_kind::insert_rows, .count = 1});
        }
        pbt::note(tc, "source back at ON, rotated, " + std::to_string(rows_after) +
                          " row(s) committed");

        if (const auto exited{pull.wait_for_exit(std::chrono::seconds{5})}; exited) {
          pbt::note(tc, "binlog_server log:" + log_tail(*storage, 12U));
          pbt::require(!exited->signaled, "pull crashed during the source's gtid_mode walk " +
                                              walk + " (" + exited->describe() + ")");
          pbt::fail("pull stopped for good after the source's gtid_mode walk " + walk + " (" +
                    exited->describe() +
                    "); README: in pull mode an error leads to another attempt, not to the "
                    "end of the program, and the source is back at gtid_mode=ON");
        }
        wait_until_pull_caught_up(tc, server.sql, pull);
        pull.stop();
        if (!anonymous) {
          require_storage_matches_server(tc, server.sql, server.info, *storage);
          return;
        }
        pbt::require_equal(stored_gtids(tc, *storage), server_executed(server.sql),
                           "stored GTIDs (list) = the server's gtid_executed after the "
                           "anonymous transactions and the rotation");
      },
      {.test_cases = 8U, .slow = true});
}
