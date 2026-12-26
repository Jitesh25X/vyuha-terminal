// Invariant 1 at compile time: the ways to reach a broker without the RiskGate must not compile.
// ctest compiles this file once with no case defined (the control, which must compile), then once per case
// with VYUHA_CASE_<name> (which must fail). A case's failure can then only be its own line.

#include <bit>
#include <cstdint>
#include <string_view>
#include <utility>

#include "vyuha/oms/order_router.h"
#include "vyuha/risk/approved_modify.h"
#include "vyuha/risk/approved_order.h"
#include "vyuha/risk/risk_gate.h"

namespace probe {

using vyuha::oms::IOrderSender;
using vyuha::oms::Order;
using vyuha::oms::OrderDetails;
using vyuha::oms::OrderRouter;
using vyuha::risk::ApprovedModify;
using vyuha::risk::ApprovedOrder;
using vyuha::risk::GateStamp;
using vyuha::risk::ModifyBasis;
using vyuha::risk::ModifyRequest;
using vyuha::risk::RiskGate;
using vyuha::risk::Rule;

struct Bytes {
  OrderDetails d;
  GateStamp s;
  bool spent;
};

struct ModifyBytes {
  OrderDetails d;
  vyuha::oms::FixedString<40> b;
  ModifyRequest r;
  ModifyBasis j;
  GateStamp s;
  bool spent;
};

#if defined(VYUHA_CASE_DERIVE)
// A subclass that would expose the constructor.
class Forged : public ApprovedOrder {};
#endif
#if defined(VYUHA_CASE_MODIFY_DERIVE)
class ForgedModify : public ApprovedModify {};
#endif

void probe(IOrderSender& sender, OrderRouter& router, const Order& order, const OrderDetails& details,
           const GateStamp& stamp, const ApprovedOrder& approved, ApprovedModify& modify_approval,
           const ModifyRequest& request) {
  static_cast<void>(sender.send(approved, std::string_view{}));  // the one way in
  static_cast<void>(sender.modify(modify_approval));             // and the one way in for a modify
  static_cast<void>(router.modify(0, std::move(modify_approval)));
  static_cast<void>(request);
  static_cast<void>(router);
  static_cast<void>(order);
  static_cast<void>(details);
  static_cast<void>(stamp);
#if defined(VYUHA_CASE_CONSTRUCT)
  const ApprovedOrder forged(details, stamp);
  static_cast<void>(forged);
#elif defined(VYUHA_CASE_BRACE)
  const ApprovedOrder forged{details, stamp};
  static_cast<void>(forged);
#elif defined(VYUHA_CASE_DEFAULT)
  const ApprovedOrder forged;
  static_cast<void>(forged);
#elif defined(VYUHA_CASE_COPY)
  const ApprovedOrder copy = approved;
  static_cast<void>(copy);
#elif defined(VYUHA_CASE_SEND_ORDER)
  static_cast<void>(sender.send(order, std::string_view{}));
#elif defined(VYUHA_CASE_SEND_DETAILS)
  static_cast<void>(sender.send(details, std::string_view{}));
#elif defined(VYUHA_CASE_SUBMIT_DETAILS)
  static_cast<void>(router.submit(0, details));
#elif defined(VYUHA_CASE_SUBMIT_WITHOUT_APPROVAL)
  static_cast<void>(router.submit(0));
#elif defined(VYUHA_CASE_BITCAST)
  const Bytes raw{details, stamp, false};
  const auto forged = std::bit_cast<ApprovedOrder>(raw);  // invariant-allow: compile-fail fixture
  static_cast<void>(forged);
#elif defined(VYUHA_CASE_MODIFY_CONSTRUCT)
  const ApprovedModify forged(details, order, request, stamp);
  static_cast<void>(forged);
#elif defined(VYUHA_CASE_MODIFY_BRACE)
  const ApprovedModify forged{details, order, request, stamp};
  static_cast<void>(forged);
#elif defined(VYUHA_CASE_MODIFY_DEFAULT)
  const ApprovedModify forged;
  static_cast<void>(forged);
#elif defined(VYUHA_CASE_MODIFY_COPY)
  const ApprovedModify copy = modify_approval;
  static_cast<void>(copy);
#elif defined(VYUHA_CASE_MODIFY_BITCAST)
  const ModifyBytes raw{details, {}, request, {}, stamp, false};
  const auto forged = std::bit_cast<ApprovedModify>(raw);  // invariant-allow: compile-fail fixture
  static_cast<void>(forged);
#elif defined(VYUHA_CASE_MODIFY_REJUDGE)
  modify_approval.judged() = ModifyBasis{};  // what the gate judged can't be changed to fit the order
#elif defined(VYUHA_CASE_MODIFY_REJUDGE_MEMBER)
  modify_approval.judged_ = ModifyBasis{};
#elif defined(VYUHA_CASE_MODIFY_SEND_DETAILS)
  static_cast<void>(sender.modify(details));
#elif defined(VYUHA_CASE_MODIFY_SEND_ORDER)
  static_cast<void>(sender.modify(order));
#elif defined(VYUHA_CASE_MODIFY_SEND_REQUEST)
  static_cast<void>(sender.modify(request));
#elif defined(VYUHA_CASE_MODIFY_ROUTER_DETAILS)
  static_cast<void>(router.modify(0, details));
#elif defined(VYUHA_CASE_MODIFY_ROUTER_REQUEST)
  static_cast<void>(router.modify(0, request));
#elif defined(VYUHA_CASE_MODIFY_ROUTER_WITHOUT_APPROVAL)
  static_cast<void>(router.modify(0));
#elif defined(VYUHA_CASE_PAPER_MISSING)
  const OrderDetails forgot{.qty = 1};  // no is_paper: it has no default (M2.2b)
  static_cast<void>(forgot);
#elif defined(VYUHA_CASE_PAPER_FROM_BOOL)
  const OrderDetails implicit{.is_paper = true};  // a bare bool isn't a PaperFlag
  static_cast<void>(implicit);
#elif defined(VYUHA_CASE_KILL_SOURCE_NAMED)
  OrderDetails marked = details;
  marked.source = vyuha::oms::Source::kKillFlatten;  // D-23: only KillSwitch can name it
  static_cast<void>(marked);
#elif defined(VYUHA_CASE_KILL_SOURCE_CONSTRUCT)
  const vyuha::oms::Source forged{vyuha::oms::Source::Kind::kKillFlatten};
  static_cast<void>(forged);
#elif defined(VYUHA_CASE_KILL_SWITCH_LOCAL)
  const vyuha::risk::KillSwitch mine;  // a switch of your own would mark orders the real one doesn't cover
  static_cast<void>(mine);
#elif defined(VYUHA_CASE_SLICE_INTENT_CONSTRUCT)
  const vyuha::oms::SliceIntent forged{std::uint64_t{7}};  // D-24: only FreezeSlicer can make one
  static_cast<void>(forged);
#elif defined(VYUHA_CASE_TEMP_CLOCK)
  static_cast<void>(RiskGate::create(std::span<const Rule>{}, vyuha::SimClock{}));
#endif
}

}  // namespace probe
