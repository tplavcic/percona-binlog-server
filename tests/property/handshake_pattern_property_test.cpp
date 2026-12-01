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

// Property-based tests of the handshake statement patterns of the listener
// (src/minimysql/handshake_query_patterns.hpp), compiled exactly as
// network_service.cpp compiles them since upstream dd29e75 (PBS-140):
// boost::regex with boost::regex::icase, matched with boost::regex_search.
//  - D73 a heartbeat-period request is recognized with any whitespace before
//    SET, between the words and around '=', in any letter case, and the
//    period is captured as sent;
//  - D73 a pattern matches only at the start of the statement: a statement
//    whose first line is something else is not a handshake statement
//    (Boost.Regex's Perl syntax lets '^' match after every line feed unless
//    no_mod_m is set; std::regex ECMAScript did not);
//  - D73 SET followed by a run of 1,000 - 300,000 whitespace characters or
//    digits is matched without crashing (the std::regex executor recursed
//    once per character and overflowed the stack: Hrvoje's ticket 72).

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#define BOOST_TEST_MODULE HandshakePatternPropertyTests
// this include is needed as it provides the 'main()' function
// NOLINTNEXTLINE(misc-include-cleaner)
#include <boost/test/unit_test.hpp>

#include <boost/regex.hpp>

#include "minimysql/handshake_query_patterns.hpp"

#include "common/pbt_helpers.hpp"

namespace {

namespace gs = hegel::generators;

struct named_pattern {
  std::string_view name;
  std::string_view pattern;
};

const std::vector<named_pattern> &all_patterns() {
  static const std::vector<named_pattern> patterns{
      {"heartbeat_period", minimysql::heartbeat_period_query_pattern},
      {"set_names", minimysql::set_names_query_pattern},
      {"slave_uuid", minimysql::slave_uuid_query_pattern},
      {"replica_uuid", minimysql::replica_uuid_query_pattern}};
  return patterns;
}

// as network_service.cpp compiles every handshake pattern
boost::regex compile(std::string_view pattern) {
  return boost::regex{std::string{pattern}, boost::regex::icase};
}

std::string whitespace(hegel::TestCase &tc, const std::string &label, std::size_t min_size,
                       std::size_t max_size) {
  const auto chars{tc.draw(label, gs::vectors(gs::sampled_from<char>({' ', '\t', '\n', '\r'}),
                                              {.min_size = min_size, .max_size = max_size}))};
  return {chars.begin(), chars.end()};
}

std::string any_case(hegel::TestCase &tc, const std::string &label, std::string_view word) {
  const auto upper{tc.draw(label, gs::vectors(gs::booleans(), {.min_size = word.size(),
                                                              .max_size = word.size()}))};
  std::string result{word};
  for (std::size_t i{0U}; i < result.size(); ++i) {
    if (upper[i] && result[i] >= 'a' && result[i] <= 'z') {
      result[i] = static_cast<char>(result[i] - 'a' + 'A');
    }
  }
  return result;
}

// control characters made visible for the notes
std::string visible(std::string_view text) {
  std::string result;
  for (const char c : text) {
    switch (c) {
    case '\t': result += "\\t"; break;
    case '\n': result += "\\n"; break;
    case '\r': result += "\\r"; break;
    default: result += c;
    }
  }
  return result;
}

} // namespace

// NOLINTBEGIN(clang-analyzer-optin.core.EnumCastOutOfRange)

// D73 (upstream dd29e75, PBS-140): 'SET @master_heartbeat_period = N' /
// '@source_heartbeat_period' is recognized with 0 - 6 whitespace characters
// before SET, 1 - 4 between SET and the variable, 0 - 3 around '=', in any
// letter case, optionally followed by the second assignment a replica sends;
// capture 1 is the period exactly as sent.
BOOST_AUTO_TEST_CASE(HeartbeatPeriodIsCapturedWhateverTheSpacing) {
  pbt::check([](hegel::TestCase &tc) {
    const auto variable{tc.draw("variable", gs::sampled_from<std::string>(
                                                {"@master_heartbeat_period",
                                                 "@source_heartbeat_period"}))};
    const auto digits{tc.draw("period", gs::from_regex("[0-9]{1,20}", true))};
    std::string statement{whitespace(tc, "leading", 0U, 6U) + any_case(tc, "set_case", "set") +
                          whitespace(tc, "after_set", 1U, 4U) +
                          any_case(tc, "variable_case", variable) +
                          whitespace(tc, "before_equals", 0U, 3U) + "=" +
                          whitespace(tc, "after_equals", 0U, 3U) + digits};
    if (tc.draw("second_assignment", gs::booleans())) {
      statement += ", @source_heartbeat_period = " + digits;
    }
    pbt::note(tc, "statement: " + visible(statement));
    boost::smatch match;
    pbt::require(boost::regex_search(statement, match,
                                     compile(minimysql::heartbeat_period_query_pattern)),
                 "heartbeat period request not recognized: " + visible(statement));
    pbt::require_equal(match[1].str(), digits, "captured period");
  });
}

// D73: a handshake pattern matches only at the start of the statement.
// A statement whose first line is something else - another statement, a
// comment, a word - followed by a line feed and a handshake statement is
// not a handshake statement: MySQL would parse (or refuse) the whole text,
// and the listener must answer it with an error, not with OK.
// Boost.Regex's Perl syntax behaves as if the m modifier were on: '^'
// also matches after every embedded line feed unless the pattern is
// compiled with boost::regex::no_mod_m. std::regex (ECMAScript, before
// dd29e75) anchored at the start of the string only.
BOOST_AUTO_TEST_CASE(HandshakePatternsMatchOnlyAtStatementStart) {
  pbt::check([](hegel::TestCase &tc) {
    const auto first_line{tc.draw("first_line", gs::sampled_from<std::string>(
                                                    {"SELECT 1", "DROP TABLE t", "x", ";",
                                                     "-- comment", "/* comment */ DO 1",
                                                     "SHOW MASTER STATUS"}))};
    const auto handshake{tc.draw("handshake", gs::sampled_from<std::string>(
                                                  {"SET @master_heartbeat_period = 1000000000",
                                                   "SET @source_heartbeat_period = 1",
                                                   "SET NAMES utf8mb4",
                                                   "SET @slave_uuid = 'a'",
                                                   "SET @replica_uuid = 'a'"}))};
    const auto separator{tc.draw("separator", gs::sampled_from<std::string>(
                                                  {"\n", "\r\n", " \n\t", "\n\n"}))};
    const std::string statement{first_line + separator + handshake};
    pbt::note(tc, "statement: " + visible(statement));
    for (const auto &[name, pattern] : all_patterns()) {
      boost::smatch match;
      pbt::require(!boost::regex_search(statement, match, compile(pattern)),
                   "handshake pattern " + std::string{name} +
                       " matches a statement that starts with \"" + visible(first_line) +
                       "\": " + visible(statement));
    }
  });
}

// D73 (Hrvoje's ticket 72, PBS-140): SET followed by 1,000 - 300,000
// spaces / tabs / line feeds / carriage returns and then NAMES, or the
// heartbeat request with a run of digits, is matched without crashing:
// boost::regex_search either finds the statement (and captures the whole
// run of digits) or throws boost::regex_error, which network_service.cpp
// treats as "not a handshake statement".
BOOST_AUTO_TEST_CASE(LongStatementsAreMatchedWithoutCrashing) {
  pbt::check(
      [](hegel::TestCase &tc) {
        const auto length{tc.draw("length", gs::sampled_from<std::size_t>(
                                                {1000U, 20000U, 40000U, 100000U, 300000U}))};
        const auto shape{tc.draw("shape", gs::sampled_from<std::string>(
                                              {"SET + whitespace + NAMES", "heartbeat digits",
                                               "leading whitespace + SET NAMES"}))};
        const auto fill{tc.draw("fill", gs::sampled_from<char>({' ', '\t', '\n', '\r'}))};
        std::string statement;
        std::string_view pattern;
        if (shape == "SET + whitespace + NAMES") {
          statement = "SET" + std::string(length, fill) + "NAMES utf8mb4";
          pattern = minimysql::set_names_query_pattern;
        } else if (shape == "heartbeat digits") {
          statement = "SET @master_heartbeat_period=" + std::string(length, '7');
          pattern = minimysql::heartbeat_period_query_pattern;
        } else {
          statement = std::string(length, fill) + "SET NAMES utf8mb4";
          pattern = minimysql::set_names_query_pattern;
        }
        pbt::note(tc, shape + ", " + std::to_string(statement.size()) + " bytes, fill " +
                          visible(std::string(1U, fill)));
        boost::smatch match;
        bool found{false};
        try {
          found = boost::regex_search(statement, match, compile(pattern));
        } catch (const boost::regex_error &error) {
          pbt::note(tc, std::string{"boost::regex_error: "} + error.what());
          return;
        }
        pbt::require(found, "a " + std::to_string(statement.size()) + "-byte statement (" +
                                shape + ") is not recognized");
        if (shape == "heartbeat digits") {
          pbt::require_equal(match[1].str().size(), length, "length of the captured period");
        }
      },
      {.test_cases = 30U});
}

// NOLINTEND(clang-analyzer-optin.core.EnumCastOutOfRange)
