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

// Property-based tests of small value types in src/util that the storage
// metadata and the event codecs use (Manish's findings 15 - 18):
//  - util::semantic_version: a parsed version survives MySQL's numeric
//    encoding (major * 10000 + minor * 100 + patch) or is refused;
//  - util::hex_value: every value survives its stream form (operator<< /
//    operator>>, as the metadata files use it), the empty one included;
//    a failed assignment leaves the value unchanged;
//  - util::flag_set: a default-initialized set is empty.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <new>
#include <optional>
#include <sstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#define BOOST_TEST_MODULE UtilPropertyTests
// this include is needed as it provides the 'main()' function
// NOLINTNEXTLINE(misc-include-cleaner)
#include <boost/test/unit_test.hpp>

#include "util/byte_span_fwd.hpp"
#include "util/flag_set.hpp"
#include "util/hex_value.hpp"
#include "util/semantic_version.hpp"

#include "common/pbt_helpers.hpp"

namespace {

namespace gs = hegel::generators;

std::string hex_of(const util::hex_value &value) { return value.to_hex_string(); }

util::hex_value hex_value_of(const std::vector<std::uint8_t> &data) {
  return util::hex_value{util::const_byte_span{
      std::as_bytes(std::span{data.data(), data.size()})}};
}

enum class test_flag : std::uint16_t { first = 1U, second = 2U, third = 4U, fourth = 0x8000U };

} // namespace

// Manish's finding 15: semantic_version accepts components up to 255, but
// get_encoded() is major * 10000 + minor * 100 + patch (MySQL's numeric
// form), so "8.2.100" encodes as 80300 and reads back as 8.3.0 - which can
// cross a protocol threshold. A version must survive the encoding, or be
// refused when it is parsed.
BOOST_AUTO_TEST_CASE(SemanticVersionSurvivesEncoding) {
  pbt::check([](hegel::TestCase &tc) {
    const auto component{gs::one_of<unsigned>({gs::integers<unsigned>({.max_value = 99U}),
                                               gs::integers<unsigned>({.max_value = 255U})})};
    const auto major{tc.draw("major", component)};
    const auto minor{tc.draw("minor", component)};
    const auto patch{tc.draw("patch", component)};
    const auto text{std::to_string(major) + "." + std::to_string(minor) + "." +
                    std::to_string(patch)};
    std::optional<util::semantic_version> parsed;
    try {
      parsed.emplace(text);
    } catch (const std::exception &) {
      return; // refused: fine
    }
    const util::semantic_version decoded{parsed->get_encoded()};
    pbt::require(decoded == *parsed, "server version \"" + text + "\" is accepted but encodes as " +
                                         std::to_string(parsed->get_encoded()) + ", which reads back as " +
                                         decoded.get_string());
  });
}

// Manish's finding 16: binlog metadata stores hex values in their stream
// form; an empty value is written as "" and operator>> cannot read an
// empty word back ("unable to extract ...data_hex"). Every value, the
// empty one included, must read back as itself.
BOOST_AUTO_TEST_CASE(HexValueStreamRoundTrip) {
  pbt::check([](hegel::TestCase &tc) {
    const auto data{tc.draw("data", gs::vectors(gs::integers<std::uint8_t>(), {.max_size = 40U}))};
    const auto value{hex_value_of(data)};
    std::ostringstream output;
    output << value;
    std::istringstream input{output.str()};
    util::hex_value read_back;
    input >> read_back;
    pbt::require(!input.fail(), "hex value \"" + output.str() + "\" (" + std::to_string(data.size()) +
                                    " bytes) cannot be read back from its stream form");
    pbt::require_equal(hex_of(read_back), hex_of(value), "hex value read back");
  });
}

// Manish's finding 17: assigning a malformed hex string throws, but the
// value was already resized and partly overwritten (no strong exception
// guarantee). A failed assignment must leave the value as it was.
BOOST_AUTO_TEST_CASE(FailedHexValueAssignmentKeepsValue) {
  pbt::check([](hegel::TestCase &tc) {
    const auto data{tc.draw("data", gs::vectors(gs::integers<std::uint8_t>(), {.max_size = 20U}))};
    auto value{hex_value_of(data)};
    const auto before{hex_of(value)};
    // an even-length string with a non-hex character somewhere
    auto text{tc.draw("valid_prefix", gs::from_regex("([0-9a-fA-F]{2}){0,12}", true))};
    text += tc.draw("bad", gs::sampled_from<std::string>({"zz", "g0", "0x", " 1", "-1", "0G"}));
    text += tc.draw("valid_suffix", gs::from_regex("([0-9a-fA-F]{2}){0,4}", true));
    bool threw{false};
    try {
      value.assign(std::string_view{text});
    } catch (const std::exception &) {
      threw = true;
    }
    pbt::require(threw, "malformed hex string \"" + text + "\" was accepted");
    pbt::require_equal(hex_of(value), before,
                       "value after the failed assignment of \"" + text + "\"");
  });
}

// Manish's finding 18: flag_set's bits_ has no initializer, so a
// default-initialized flag_set holds whatever the memory held (every
// current use is value-initialized, so the defect is latent). The memory
// is filled with a drawn byte, then a flag_set is default-initialized in
// it: it must be empty.
BOOST_AUTO_TEST_CASE(DefaultFlagSetIsEmpty) {
  pbt::check([](hegel::TestCase &tc) {
    using set_type = util::flag_set<test_flag>;
    const auto filler{tc.draw("memory_byte", gs::integers<std::uint8_t>({.min_value = 1U}))};
    alignas(set_type) std::array<unsigned char, sizeof(set_type)> memory{};
    std::fill(memory.begin(), memory.end(), filler);
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    [[maybe_unused]] auto *const flags{new (memory.data()) set_type};
    // the optimizer must not assume the storage is indeterminate now: it
    // reads the bytes as they are
    __asm__ __volatile__("" : : "r"(memory.data()) : "memory");
    // the storage's bytes, not the object's value: reading an indeterminate
    // bits_ would itself be undefined; a set that initializes its bits
    // leaves the storage zeroed
    const bool zeroed{std::ranges::all_of(memory, [](unsigned char b) { return b == 0U; })};
    pbt::require(zeroed, "default-initializing a flag_set leaves its bits uninitialized (the "
                         "storage still holds the byte " +
                             std::to_string(filler) + ")");
  });
}
