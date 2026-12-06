// Copyright (c) 2026 Sachu James. SPDX-License-Identifier: Apache-2.0.
//
// libFuzzer target for the CSV parser. Not part of the normal build;
// compile it directly with Clang, for example:
//
//   clang++ -std=c++20 -O1 -g -fsanitize=fuzzer,address,undefined \
//     -I include fuzz/csv_parser_fuzz.cpp \
//     src/market_data/csv_parser.cpp src/event/event.cpp -o csv_parser_fuzz
//
// Seed it with examples/sample_session.csv and small hand-written
// records (valid and malformed) so the corpus starts near the format.

#include "tickdots/market_data/csv_parser.hpp"

#include <cstddef>
#include <cstdint>
#include <sstream>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  static const tickdots::CsvParser parser{"FUZZ"};
  std::istringstream input{std::string{reinterpret_cast<const char*>(data), size}};
  const tickdots::StreamResult result = parser.parseStream(input);
  // Keep the result observable so the parse cannot be optimized away.
  if (result.events.size() == static_cast<std::size_t>(-1)) {
    return 1;
  }
  return 0;
}
