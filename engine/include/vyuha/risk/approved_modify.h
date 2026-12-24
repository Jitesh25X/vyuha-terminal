#pragma once

#include <cstdint>
#include <optional>

#include "vyuha/core/price.h"
#include "vyuha/oms/oms.h"
#include "vyuha/risk/gate_stamp.h"

namespace vyuha::risk {

class RiskGate;

// What a modify asks for: the order's new qty and/or price and/or trigger. Zero or empty leaves a value as it
// is (as oms::EventDetails::modified_* does). It is only a request: nothing may send one to a broker.
// NOLINTBEGIN(readability-redundant-member-init): see oms::OrderDetails
struct ModifyRequest {
  std::int32_t qty{0};  // the new total quantity; 0: unchanged
  std::optional<Price> price{};
  std::optional<Price> trigger{};
  bool operator==(const ModifyRequest&) const = default;
};
// NOLINTEND(readability-redundant-member-init)

// Proof that a modify passed the RiskGate (invariant 1, D-59), built exactly like ApprovedOrder: only
// RiskGate can make one, order senders' modify takes nothing else, it can't be copied, and moving one empties
// the source (spent()). The move is user-provided on purpose: that makes the type not trivially copyable, so
// std::bit_cast can't make one from bytes.
//
// It holds the order as it would be after the modify, exactly what the gate evaluated, and the identity of
// the order it is for: its client_order_id and the broker_order_id the OMS had when the gate ran (empty if
// the order hadn't been acked yet). OrderRouter::modify checks it against the order it is handed.
//
// Don't add a constructor, a friend, a factory or a cast. tests/compile_fail.cc checks that the ways around
// this don't compile, and scripts/check-invariants.sh checks for the rest.
class ApprovedModify final {
 public:
  ApprovedModify() = delete;
  ApprovedModify(const ApprovedModify&) = delete;
  ApprovedModify& operator=(const ApprovedModify&) = delete;
  ApprovedModify(ApprovedModify&& other) noexcept
      : after_(other.after_),
        broker_order_id_(other.broker_order_id_),
        request_(other.request_),
        stamp_(other.stamp_),
        spent_(other.spent_) {
    other.spend();
  }
  ApprovedModify& operator=(ApprovedModify&& other) noexcept {
    if (this != &other) {
      after_ = other.after_;
      broker_order_id_ = other.broker_order_id_;
      request_ = other.request_;
      stamp_ = other.stamp_;
      spent_ = other.spent_;
      other.spend();
    }
    return *this;
  }
  ~ApprovedModify() = default;

  // The order after the modify: what the gate evaluated. Its id and client_order_id name the order.
  [[nodiscard]] const oms::OrderDetails& order() const noexcept { return after_; }
  [[nodiscard]] const oms::FixedString<40>& broker_order_id() const noexcept { return broker_order_id_; }
  // What changes. The sender applies these and nothing else.
  [[nodiscard]] const ModifyRequest& request() const noexcept { return request_; }
  [[nodiscard]] const GateStamp& stamp() const noexcept { return stamp_; }
  // Moved from: it approves nothing.
  [[nodiscard]] bool spent() const noexcept { return spent_; }

 private:
  friend class RiskGate;
  ApprovedModify(const oms::OrderDetails& after, const oms::FixedString<40>& broker_order_id,
                 const ModifyRequest& request, const GateStamp& stamp) noexcept
      : after_(after), broker_order_id_(broker_order_id), request_(request), stamp_(stamp) {}
  // Blanked except the paper flag (which has no default), so a spent approval carries nothing sendable even
  // to a sender that forgets to check spent().
  void spend() noexcept {
    after_ = oms::OrderDetails{.is_paper = after_.is_paper};
    broker_order_id_ = {};
    request_ = {};
    stamp_ = {};
    spent_ = true;
  }

  oms::OrderDetails after_;
  oms::FixedString<40> broker_order_id_;
  ModifyRequest request_;
  GateStamp stamp_;
  bool spent_{false};
};

}  // namespace vyuha::risk
