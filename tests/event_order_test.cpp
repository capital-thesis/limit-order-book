#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "invariants.hpp"
#include "lob/book.hpp"
#include "reference_book.hpp"

using lob::CancelReason;
using lob::Event;
using lob::NewOrder;
using lob::OrderType;
using lob::Price;
using lob::Qty;
using lob::RejectReason;
using lob::Side;
using lob::Tif;
namespace ev = lob::ev;

namespace {

constexpr Price kMin = 90;
constexpr Price kMax = 110;

struct Collect {
  std::vector<Event> events;
  void operator() (const Event& e) { events.push_back(e); }
};

// One call on the book plus the exact events it must emit, in order (CONTRACTS §4, §9).
struct Step {
  enum class Op { Submit, Cancel, Modify };
  Op op = Op::Submit;
  NewOrder order;
  lob::OrderId id = 0;
  Qty total = 0;
  Price price = 0;
  std::vector<Event> expect;
};

struct Case {
  const char* name;
  std::vector<Step> steps;
};

NewOrder lim(Side s, Price p, Qty q, Tif t = Tif::Gtc) {
  NewOrder o;
  o.side = s;
  o.type = OrderType::Limit;
  o.tif = t;
  o.price = p;
  o.qty = q;
  return o;
}

NewOrder mkt(Side s, Qty q) {
  NewOrder o;
  o.side = s;
  o.type = OrderType::Market;
  o.tif = Tif::Ioc;
  o.qty = q;
  return o;
}

Step step_submit(NewOrder o, std::vector<Event> want) {
  Step s;
  s.op = Step::Op::Submit;
  s.order = o;
  s.expect = std::move(want);
  return s;
}

Step step_cancel(lob::OrderId id, std::vector<Event> want) {
  Step s;
  s.op = Step::Op::Cancel;
  s.id = id;
  s.expect = std::move(want);
  return s;
}

Step step_modify(lob::OrderId id, Qty total, Price px, std::vector<Event> want) {
  Step s;
  s.op = Step::Op::Modify;
  s.id = id;
  s.total = total;
  s.price = px;
  s.expect = std::move(want);
  return s;
}

template <class Book>
std::vector<Event> run(Book& b, const Step& s) {
  Collect c;
  switch (s.op) {
  case Step::Op::Submit: b.submit(s.order, c); break;
  case Step::Op::Cancel: b.cancel(s.id, c); break;
  case Step::Op::Modify: b.modify(s.id, s.total, s.price, c); break;
  }
  return c.events;
}

void expect_events(const std::vector<Event>& got, const std::vector<Event>& want,
                   const std::string& who) {
  ASSERT_EQ(got.size(), want.size()) << who;
  for (std::size_t k = 0; k < want.size(); ++k) {
    EXPECT_EQ(got[k], want[k]) << who << ", event " << k;
  }
}

// Runs one case on both books. Each step must emit the expected events on each book,
// and the two books must agree on observable state after every step.
void check_case(const Case& c) {
  lob::ReferenceBook ref(kMin, kMax);
  lob::FastBook fast(kMin, kMax, 64);
  for (std::size_t k = 0; k < c.steps.size(); ++k) {
    const Step& s = c.steps[k];
    const std::string where = std::string(c.name) + ", step " + std::to_string(k);
    const std::vector<Event> from_ref = run(ref, s);
    const std::vector<Event> from_fast = run(fast, s);
    expect_events(from_ref, s.expect, "reference, " + where);
    expect_events(from_fast, s.expect, "fast, " + where);
    testing_support::expect_same_state(ref, fast);
  }
}

// Aggressor orders: trade prices, ack-first ordering, maker Filled after its Trade, IOC and market remainders.
std::vector<Case> aggressor_cases() {
  return {
      {"crossing limit fills at maker price; maker Filled follows its Trade",
       {
           step_submit(lim(Side::Sell, 101, 5), {ev::accepted(1), ev::rested(1, 101, 5)}),
           step_submit(lim(Side::Buy, 103, 5),
                       {ev::accepted(2), ev::trade(1, 2, 101, 5), ev::filled(1), ev::filled(2)}),
       }},
      {"partial fill: taker rests the remainder",
       {
           step_submit(lim(Side::Sell, 100, 3), {ev::accepted(1), ev::rested(1, 100, 3)}),
           step_submit(lim(Side::Buy, 100, 5),
                       {ev::accepted(2), ev::trade(1, 2, 100, 3), ev::filled(1), ev::rested(2, 100, 2)}),
       }},
      {"IOC remainder is cancelled with IocRemainder and never rests",
       {
           step_submit(lim(Side::Sell, 100, 2), {ev::accepted(1), ev::rested(1, 100, 2)}),
           step_submit(lim(Side::Buy, 100, 5, Tif::Ioc),
                       {ev::accepted(2), ev::trade(1, 2, 100, 2), ev::filled(1),
                        ev::cancelled(2, CancelReason::IocRemainder, 3)}),
       }},
      {"market order with no liquidity is rejected without an Accepted",
       {
           step_submit(mkt(Side::Buy, 4), {ev::rejected(1, RejectReason::NoLiquidity)}),
       }},
      {"market partial fill: remainder cancelled with IocRemainder",
       {
           step_submit(lim(Side::Sell, 100, 2), {ev::accepted(1), ev::rested(1, 100, 2)}),
           step_submit(mkt(Side::Buy, 5),
                       {ev::accepted(2), ev::trade(1, 2, 100, 2), ev::filled(1),
                        ev::cancelled(2, CancelReason::IocRemainder, 3)}),
       }},
      {"sweep: maker Filled follows each Trade in FIFO order, then taker Filled",
       {
           step_submit(lim(Side::Sell, 100, 1), {ev::accepted(1), ev::rested(1, 100, 1)}),
           step_submit(lim(Side::Sell, 100, 1), {ev::accepted(2), ev::rested(2, 100, 1)}),
           step_submit(lim(Side::Buy, 100, 2),
                       {ev::accepted(3), ev::trade(1, 3, 100, 1), ev::filled(1),
                        ev::trade(2, 3, 100, 1), ev::filled(2), ev::filled(3)}),
       }},
      {"trade prints at maker price even when the taker's limit is better",
       {
           step_submit(lim(Side::Sell, 99, 2), {ev::accepted(1), ev::rested(1, 99, 2)}),
           step_submit(lim(Side::Buy, 105, 2),
                       {ev::accepted(2), ev::trade(1, 2, 99, 2), ev::filled(1), ev::filled(2)}),
       }},
  };
}

// Reject paths: no Accepted, no state change, and the rejected call still consumes its id.
std::vector<Case> reject_cases() {
  return {
      {"FOK that cannot fill is rejected and the book is untouched",
       {
           step_submit(lim(Side::Sell, 100, 2), {ev::accepted(1), ev::rested(1, 100, 2)}),
           step_submit(lim(Side::Buy, 100, 3, Tif::Fok),
                       {ev::rejected(2, RejectReason::FokUnfillable)}),
           step_submit(lim(Side::Buy, 100, 2, Tif::Fok),
                       {ev::accepted(3), ev::trade(1, 3, 100, 2), ev::filled(1), ev::filled(3)}),
       }},
      {"invalid quantity and out-of-band price are rejected in that order",
       {
           step_submit(lim(Side::Buy, 100, 0), {ev::rejected(1, RejectReason::InvalidQty)}),
           step_submit(lim(Side::Buy, 111, 1), {ev::rejected(2, RejectReason::OutOfBand)}),
       }},
      {"modify rejects leave the order and the book unchanged",
       {
           step_submit(lim(Side::Buy, 100, 5), {ev::accepted(1), ev::rested(1, 100, 5)}),
           step_modify(1, 0, 100, {ev::rejected(1, RejectReason::InvalidQty)}),
           step_modify(1, 5, 111, {ev::rejected(1, RejectReason::OutOfBand)}),
           step_modify(9, 5, 100, {ev::rejected(9, RejectReason::UnknownOrder)}),
           step_submit(lim(Side::Sell, 100, 2, Tif::Ioc),
                       {ev::accepted(2), ev::trade(1, 2, 100, 2), ev::filled(2)}),
           step_modify(1, 2, 100, {ev::rejected(1, RejectReason::QtyNotAboveFilled)}),
           step_cancel(1, {ev::cancelled(1, CancelReason::UserCancel, 3)}),
       }},
  };
}

// Cancel and modify sequences (CONTRACTS §4): Modified first, then any Trade and re-entry events.
std::vector<Case> cancel_modify_cases() {
  return {
      {"cancel reports leaves; a second cancel is UnknownOrder",
       {
           step_submit(lim(Side::Buy, 100, 5), {ev::accepted(1), ev::rested(1, 100, 5)}),
           step_submit(lim(Side::Sell, 100, 2, Tif::Ioc),
                       {ev::accepted(2), ev::trade(1, 2, 100, 2), ev::filled(2)}),
           step_cancel(1, {ev::cancelled(1, CancelReason::UserCancel, 3)}),
           step_cancel(1, {ev::rejected(1, RejectReason::UnknownOrder)}),
       }},
      {"same-price decrease and no-op emit only Modified",
       {
           step_submit(lim(Side::Buy, 100, 5), {ev::accepted(1), ev::rested(1, 100, 5)}),
           step_modify(1, 5, 100, {ev::modified(1, 100, 5, 5)}),
           step_modify(1, 3, 100, {ev::modified(1, 100, 3, 3)}),
       }},
      {"increase loses priority: Modified then Rested",
       {
           step_submit(lim(Side::Buy, 100, 5), {ev::accepted(1), ev::rested(1, 100, 5)}),
           step_submit(lim(Side::Buy, 100, 5), {ev::accepted(2), ev::rested(2, 100, 5)}),
           step_modify(1, 6, 100, {ev::modified(1, 100, 6, 6), ev::rested(1, 100, 6)}),
       }},
      {"modify onto a crossing price: Modified, then Trade, Filled, Rested",
       {
           step_submit(lim(Side::Sell, 101, 2), {ev::accepted(1), ev::rested(1, 101, 2)}),
           step_submit(lim(Side::Buy, 100, 4), {ev::accepted(2), ev::rested(2, 100, 4)}),
           step_modify(2, 4, 101,
                       {ev::modified(2, 101, 4, 4), ev::trade(1, 2, 101, 2), ev::filled(1),
                        ev::rested(2, 101, 2)}),
       }},
      {"modify that fully crosses: Modified, Trade, Filled for both orders",
       {
           step_submit(lim(Side::Sell, 101, 5), {ev::accepted(1), ev::rested(1, 101, 5)}),
           step_submit(lim(Side::Buy, 100, 5), {ev::accepted(2), ev::rested(2, 100, 5)}),
           step_modify(2, 5, 101,
                       {ev::modified(2, 101, 5, 5), ev::trade(1, 2, 101, 5), ev::filled(1),
                        ev::filled(2)}),
       }},
  };
}

}  // namespace

TEST(EventOrder, Aggressor) {
  for (const Case& c : aggressor_cases()) {
    SCOPED_TRACE(c.name);
    check_case(c);
  }
}

TEST(EventOrder, Rejects) {
  for (const Case& c : reject_cases()) {
    SCOPED_TRACE(c.name);
    check_case(c);
  }
}

TEST(EventOrder, CancelModify) {
  for (const Case& c : cancel_modify_cases()) {
    SCOPED_TRACE(c.name);
    check_case(c);
  }
}
