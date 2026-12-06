// Copyright (c) 2026 Sachu James. SPDX-License-Identifier: Apache-2.0.
//
// Large-session verification: sessions far beyond the differential
// suite's few thousand events. A shadow ledger maintained from the
// event stream and the fills alone tracks what should be resting, and
// the production book is checked against it: order counts, per-level
// membership and quantities, best prices, no crossed book, and a
// quantity-conservation identity over the whole session.

#include "tests/support/event_generator.hpp"
#include "tests/support/reference_model.hpp"
#include "tickdots/book/order_book.hpp"
#include "tickdots/matching/matching_engine.hpp"

#include <cstdint>
#include <cstdlib>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace tickdots::test {
namespace {

using tickdots::Event;
using tickdots::EventType;
using tickdots::Fill;
using tickdots::MatchingEngine;
using tickdots::OrderBook;
using tickdots::OrderId;
using tickdots::Price;
using tickdots::Side;

struct ShadowOrder {
  Side side;
  std::int64_t price = 0;
  std::int64_t quantity = 0;
};

// Independent accounting over one session. Quantities are int64_t
// throughout; session sizes here keep every sum far from overflow.
struct ShadowLedger {
  std::unordered_map<std::uint64_t, ShadowOrder> live;
  std::int64_t addedQuantity = 0; // sum of new-order quantities
  std::int64_t modifyDelta = 0;   // signed sum of modify quantity changes
  std::int64_t cancelledQuantity = 0;
  std::int64_t filledQuantity = 0; // sum of fill quantities

  void applyFills(const std::vector<Fill>& fills) {
    for (const Fill& fill : fills) {
      filledQuantity += fill.quantity.lots();
      const auto it = live.find(fill.restingId.value());
      if (it != live.end()) {
        it->second.quantity -= fill.quantity.lots();
        if (it->second.quantity == 0) {
          live.erase(it);
        }
      }
    }
  }

  // Applies one event and the fills it produced to the ledger. The
  // caller passes fills before the event itself is applied here, so a
  // resting victim is still present when its fill is booked.
  void apply(const Event& event, const std::vector<Fill>& fills, bool applied) {
    if (!applied) {
      return;
    }
    if (event.type == EventType::NewOrder) {
      addedQuantity += event.quantity.lots();
      applyFills(fills);
      std::int64_t aggressorFilled = 0;
      for (const Fill& fill : fills) {
        aggressorFilled += fill.quantity.lots();
      }
      const std::int64_t residual = event.quantity.lots() - aggressorFilled;
      if (residual > 0) {
        live[event.orderId.value()] = ShadowOrder{event.side, event.price.ticks(), residual};
      }
      return;
    }
    if (event.type == EventType::CancelOrder) {
      const auto it = live.find(event.orderId.value());
      if (it != live.end()) {
        cancelledQuantity += it->second.quantity;
        live.erase(it);
      }
      return;
    }
    // Modify: zero fields mean unchanged. A price change or a quantity
    // increase replaces the order (it may cross and fill); a decrease
    // at the same price adjusts it in place.
    const auto it = live.find(event.orderId.value());
    if (it == live.end()) {
      return;
    }
    const ShadowOrder old = it->second;
    const std::int64_t newPrice = event.price.ticks() != 0 ? event.price.ticks() : old.price;
    const std::int64_t newQuantity =
        event.quantity.lots() != 0 ? event.quantity.lots() : old.quantity;
    modifyDelta += newQuantity - old.quantity;
    if (newPrice == old.price && newQuantity <= old.quantity) {
      it->second.quantity = newQuantity;
      return;
    }
    live.erase(it);
    applyFills(fills);
    std::int64_t aggressorFilled = 0;
    for (const Fill& fill : fills) {
      aggressorFilled += fill.quantity.lots();
    }
    const std::int64_t residual = newQuantity - aggressorFilled;
    if (residual > 0) {
      live[event.orderId.value()] = ShadowOrder{old.side, newPrice, residual};
    }
  }

  [[nodiscard]] std::int64_t restingQuantity() const {
    std::int64_t total = 0;
    for (const auto& entry : live) {
      total += entry.second.quantity;
    }
    return total;
  }
};

// Checks one price level against the ledger, adding its quantity to
// the running total. Returns a description of the first problem.
std::string checkLevel(const OrderBook& book,
                       const ShadowLedger& ledger,
                       Side side,
                       Price price,
                       std::int64_t& bookQuantity) {
  const auto ids = book.ordersAtLevel(side, price);
  if (ids.empty()) {
    return "empty price level present";
  }
  for (const OrderId id : ids) {
    const auto found = book.find(id);
    if (!found.has_value()) {
      return "level id missing from lookup";
    }
    if (found->side != side || found->price != price) {
      return "order filed under the wrong level";
    }
    if (found->quantity.lots() <= 0) {
      return "non-positive resting quantity";
    }
    const auto shadow = ledger.live.find(id.value());
    if (shadow == ledger.live.end()) {
      return "book order missing from shadow ledger";
    }
    if (shadow->second.price != price.ticks() ||
        shadow->second.quantity != found->quantity.lots() || shadow->second.side != side) {
      return "shadow ledger disagrees with book order";
    }
    bookQuantity += found->quantity.lots();
  }
  return "";
}

// Full observable-state comparison of the production book against the
// ledger. Returns a description of the first problem, or empty.
std::string checkBook(const OrderBook& book, const ShadowLedger& ledger) {
  if (book.orderCount() != ledger.live.size()) {
    return "orderCount differs from shadow ledger";
  }
  std::int64_t bookQuantity = 0;
  for (const Side side : {Side::Bid, Side::Ask}) {
    for (const Price price : book.priceLevels(side)) {
      const std::string problem = checkLevel(book, ledger, side, price, bookQuantity);
      if (!problem.empty()) {
        return problem;
      }
    }
  }
  if (bookQuantity != ledger.restingQuantity()) {
    return "resting quantity differs from shadow ledger";
  }
  const auto bestBid = book.bestBid();
  const auto bestAsk = book.bestAsk();
  if (bestBid.has_value() && bestAsk.has_value() && bestBid->ticks() >= bestAsk->ticks()) {
    return "resting book is crossed";
  }
  return "";
}

std::uint64_t fnvStep(std::uint64_t hash, std::int64_t value) {
  auto bits = static_cast<std::uint64_t>(value);
  for (int i = 0; i < 8; ++i) {
    hash ^= bits & 0xffU;
    hash *= 1099511628211ULL;
    bits >>= 8;
  }
  return hash;
}

// Runs one session end to end. Periodically and at the end, checks the
// book against the ledger; returns the session digest (fills and final
// book) so repeat runs can be compared.
std::uint64_t runSession(const GeneratorConfig& config, std::string& failure) {
  OrderBook book;
  MatchingEngine engine(book);
  ShadowLedger ledger;
  const std::vector<Event> events = EventGenerator(config).generate();
  std::uint64_t digest = 1469598103934665603ULL;
  for (std::size_t i = 0; i < events.size(); ++i) {
    const Event& event = events[i];
    const bool applied = engine.onEvent(event);
    const std::vector<Fill> fills = engine.fills();
    for (const Fill& fill : fills) {
      digest = fnvStep(digest, static_cast<std::int64_t>(fill.aggressorId.value()));
      digest = fnvStep(digest, static_cast<std::int64_t>(fill.restingId.value()));
      digest = fnvStep(digest, fill.price.ticks());
      digest = fnvStep(digest, fill.quantity.lots());
      digest = fnvStep(digest, static_cast<std::int64_t>(fill.sequence.value()));
    }
    ledger.apply(event, fills, applied);
    if ((i + 1) % 5000 == 0 || i + 1 == events.size()) {
      failure = checkBook(book, ledger);
      if (!failure.empty()) {
        failure += " after event " + std::to_string(i + 1);
        return digest;
      }
    }
  }
  // Conservation: what entered, minus what was cancelled and what was
  // matched away (each fill consumes quantity from both sides of the
  // ledger's flow), is what still rests.
  const std::int64_t expected = ledger.addedQuantity + ledger.modifyDelta -
                                ledger.cancelledQuantity - 2 * ledger.filledQuantity;
  if (expected != ledger.restingQuantity()) {
    failure = "quantity conservation identity does not hold";
    return digest;
  }
  for (const Side side : {Side::Bid, Side::Ask}) {
    for (const Price price : book.priceLevels(side)) {
      digest = fnvStep(digest, price.ticks());
      for (const OrderId id : book.ordersAtLevel(side, price)) {
        digest = fnvStep(digest, static_cast<std::int64_t>(id.value()));
        const auto found = book.find(id);
        digest = fnvStep(digest, found.has_value() ? found->quantity.lots() : -1);
      }
    }
  }
  return digest;
}

GeneratorConfig sessionConfig(std::uint64_t seed, std::size_t events) {
  GeneratorConfig config;
  config.seed = seed;
  config.eventCount = events;
  config.minPrice = 80;
  config.maxPrice = 120;
  config.minQuantity = 1;
  config.maxQuantity = 50;
  config.newWeight = 55;
  config.cancelWeight = 20;
  config.modifyWeight = 25;
  return config;
}

TEST(LargeSessions, InvariantsAndConservation100k) {
  std::string failure;
  runSession(sessionConfig(1901, 100000), failure);
  EXPECT_TRUE(failure.empty()) << failure;
}

TEST(LargeSessions, RepeatRunsProduceIdenticalDigests) {
  std::string firstFailure;
  std::string secondFailure;
  const std::uint64_t first = runSession(sessionConfig(4242, 25000), firstFailure);
  const std::uint64_t second = runSession(sessionConfig(4242, 25000), secondFailure);
  ASSERT_TRUE(firstFailure.empty()) << firstFailure;
  ASSERT_TRUE(secondFailure.empty()) << secondFailure;
  EXPECT_EQ(first, second);
}

// Compares the production book with the reference book after one event.
std::string compareWithReference(const OrderBook& prod, const ReferenceBook& ref) {
  if (prod.orderCount() != ref.orderCount()) {
    return "orderCount differs";
  }
  if (prod.bestBid() != ref.bestBid() || prod.bestAsk() != ref.bestAsk()) {
    return "best prices differ";
  }
  for (const Side side : {Side::Bid, Side::Ask}) {
    const auto prodLevels = prod.priceLevels(side);
    const auto refLevels = ref.priceLevels(side);
    if (prodLevels != refLevels) {
      return "price levels differ";
    }
    for (const Price price : prodLevels) {
      const auto prodIds = prod.ordersAtLevel(side, price);
      const auto refIds = ref.ordersAtLevel(side, price);
      if (prodIds != refIds) {
        return "level membership differs";
      }
      for (const OrderId id : prodIds) {
        const auto p = prod.find(id);
        const auto r = ref.find(id);
        if (!p.has_value() || !r.has_value() || p->side != r->side || p->price != r->price ||
            p->quantity != r->quantity || p->arrivalSeq != r->arrivalSeq) {
          return "order fields differ";
        }
      }
    }
  }
  return "";
}

bool fillsMatch(const Fill& a, const Fill& b) {
  return a.aggressorId == b.aggressorId && a.restingId == b.restingId && a.price == b.price &&
         a.quantity == b.quantity && a.side == b.side && a.timestamp == b.timestamp &&
         a.sequence == b.sequence;
}

// Runs one 25,000-event session against the reference book, checking
// after every event. Returns a description of the first divergence.
std::string runDifferential25k(std::uint64_t seed) {
  OrderBook book;
  MatchingEngine engine(book);
  ReferenceBook ref;
  const std::vector<Event> events = EventGenerator(sessionConfig(seed, 25000)).generate();
  for (std::size_t i = 0; i < events.size(); ++i) {
    const bool applied = engine.onEvent(events[i]);
    const auto refResult = ref.apply(events[i]);
    if (applied != refResult.applied) {
      return "applied differs at event " + std::to_string(i);
    }
    const std::vector<Fill> fills = engine.fills();
    if (fills.size() != refResult.fills.size()) {
      return "fill count differs at event " + std::to_string(i);
    }
    for (std::size_t f = 0; f < fills.size(); ++f) {
      if (!fillsMatch(fills[f], refResult.fills[f])) {
        return "fill " + std::to_string(f) + " differs at event " + std::to_string(i);
      }
    }
    const std::string problem = compareWithReference(book, ref);
    if (!problem.empty()) {
      return problem + " at event " + std::to_string(i);
    }
  }
  return "";
}

// Differential runs at 25,000 events per seed, checked after every
// event. Gated: the reference book is quadratic at this size.
TEST(LargeSessions, DifferentialAgainstReference25k) {
  if (std::getenv("TICKDOTS_EXTENDED") == nullptr) {
    GTEST_SKIP() << "Set TICKDOTS_EXTENDED=1 to run the 25k differential profile.";
  }
  for (const std::uint64_t seed : {1901ULL, 777ULL}) {
    EXPECT_TRUE(runDifferential25k(seed).empty()) << "seed " << seed;
  }
}

} // namespace
} // namespace tickdots::test
