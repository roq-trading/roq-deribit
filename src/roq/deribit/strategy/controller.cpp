/* Copyright (c) 2017-2027, Hans Erik Thrane */

#include "roq/deribit/strategy/controller.hpp"

#include <cassert>

#include "roq/logging.hpp"

#include "roq/clock.hpp"

#include "roq/utils/common.hpp"

#include "roq/io/sys/scheduler.hpp"

#include "roq/deribit/gateway/controller.hpp"

using namespace std::literals;

namespace roq {
namespace deribit {
namespace strategy {

// === CONSTANTS ===

namespace {
auto const YIELD_FREQUENCY = 100ms;
size_t const DISPATCH_THIS_MANY_BEFORE_CHECKING_CLOCK = 1000;

auto const WAIT_THIS_LONG_BEFORE_NEXT_STATE_CHANGE = 3s;

// XXX FIXME TODO from flags
auto const ACCOUNT = "A1"sv;
auto const EXCHANGE = "deribit"sv;
auto const SYMBOL = "BTC-PERPETUAL"sv;
auto const QUANTITY = 1.0;
auto const PRICE = 100000.0;
}  // namespace

// === HELPERS ===

namespace {
auto create_dispatcher(auto &handler, auto &settings, auto &config, auto &context) {
  auto helper = [](auto &dispatcher, auto &settings, auto &config, auto &context) {
    return gateway::Controller::create(dispatcher, settings, config, context);
  };
  return std::make_unique<server::Strategy>(handler, settings, config, context, helper);
}
}  // namespace

// === IMPLEMENTATION ===

Controller::Controller(gateway::Settings const &settings, gateway::Config const &config, io::Context &context)
    : terminate_{context.create_signal(*this, io::sys::Signal::Type::TERMINATE)}, interrupt_{context.create_signal(*this, io::sys::Signal::Type::INTERRUPT)},
      dispatcher_{create_dispatcher(*this, settings, config, context)} {
}

void Controller::dispatch() {
  (*dispatcher_).start();
  std::chrono::nanoseconds next_yield_ = {};
  auto ok = true;
  while (ok) {
    TraceInfo trace_info;
    refresh(trace_info);
    if (next_yield_ < trace_info.origin_create_time && YIELD_FREQUENCY.count() > 0) {
      next_yield_ = trace_info.origin_create_time + YIELD_FREQUENCY;
      io::sys::Scheduler::yield();
    }
    for (size_t i = 0; ok && i < DISPATCH_THIS_MANY_BEFORE_CHECKING_CLOCK; ++i) {
      ok = (*dispatcher_).dispatch();
    }
  }
}

void Controller::operator()(TraceInfo const &trace_info, State state) {
  assert(state_ != state);
  state_ = state;
  log::info("state={}"sv, state_);
  next_update_ = trace_info.origin_create_time + WAIT_THIS_LONG_BEFORE_NEXT_STATE_CHANGE;
}

void Controller::refresh(TraceInfo const &trace_info) {
  if (trace_info.origin_create_time < next_update_) {
    return;
  }
  switch (state_) {
    using enum State;
    case UNDEFINED:
      // wait for the Ready event
      break;
    case READY:
      (*this)(trace_info, State::CREATE_ORDER);
      break;
    case CREATE_ORDER:
      (*this)(trace_info, State::WAITING_CREATE);
      create_order();
      break;
    case WAITING_CREATE:
      log::warn("Request has timed out"sv);
      (*this)(trace_info, State::DONE);
      break;
    case WORKING:
      (*this)(trace_info, State::CANCEL_ORDER);
      break;
    case CANCEL_ORDER:
      (*this)(trace_info, State::WAITING_CANCEL);
      cancel_order();
      break;
    case WAITING_CANCEL:
      log::warn("Request has timed out"sv);
      (*this)(trace_info, State::DONE);
      break;
    case DONE:
      (*dispatcher_).stop();
      break;
  }
}

void Controller::create_order() {
  assert(order_id_ == 0);
  order_id_ = ++max_order_id_;
  auto create_order = CreateOrder{
      .account = ACCOUNT,  // settings_.account,
      .order_id = order_id_,
      .exchange = EXCHANGE,  // settings_.exchange,
      .symbol = SYMBOL,      // settings_.symbol,
      .side = Side::SELL,
      .position_effect = {},
      .margin_mode = {},
      .quantity_type = {},
      .max_show_quantity = NaN,
      .order_type = OrderType::LIMIT,
      .time_in_force = TimeInForce::GTC,
      .execution_instructions = {},
      .execution_destination = {},
      .request_template = {},
      .quantity = QUANTITY,  // settings_.quantity,
      .price = PRICE,        // settings_.price,
      .stop_price = NaN,
      .leverage = NaN,
      .routing_id = {},
      .strategy_id = {},
      .release_time_utc = {},
  };
  log::warn("create_order={}"sv, create_order);
  try {
    (*dispatcher_).send(create_order, SOURCE_SELF);
  } catch (NotReady const &e) {
    log::fatal("{}"sv, e);
  }
}

void Controller::cancel_order() {
  assert(order_id_ != 0);
  auto cancel_order = CancelOrder{
      .account = ACCOUNT,  // settings_.account,
      .order_id = order_id_,
      .request_template = {},
      .routing_id = {},
      .version = {},
      .conditional_on_version = {},
      .release_time_utc = {},
  };
  try {
    (*dispatcher_).send(cancel_order, SOURCE_SELF);
  } catch (NotReady const &e) {
    log::fatal("{}"sv, e);
  }
}

// server::Handler2

void Controller::operator()(Trace<HandshakeAck> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(Trace<Control> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(
    Trace<DownloadBegin> const &event, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
  auto &[trace_info, download_begin] = event;
  log::warn("download_begin={}"sv, download_begin);
}

void Controller::operator()(
    Trace<DownloadEnd> const &event, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
  auto &[trace_info, download_end] = event;
  log::warn("download_end={}"sv, download_end);
  auto max_order_id = download_end.max_order_id;
  if (max_order_id_ < max_order_id) {
    max_order_id_ = max_order_id;
    log::info("max_order_id={}"sv, max_order_id_);
  }
}

void Controller::operator()(Trace<Ready> const &event, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
  auto &[trace_info, ready] = event;
  log::warn("ready={}"sv, ready);
  assert(state_ == State::UNDEFINED);
  (*this)(trace_info, State::READY);
}

void Controller::operator()(
    Trace<GatewaySettings> const &event, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
  auto &[trace_info, gateway_settings] = event;
  log::warn("gateway_settings={}"sv, gateway_settings);
}

void Controller::operator()(Trace<StreamStatus> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(Trace<GatewayStatus> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(Trace<ExternalLatency> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(
    Trace<RateLimitsUpdate> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(
    Trace<RateLimitTrigger> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(Trace<ReferenceData> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(Trace<MarketStatus> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(
    Trace<MarketSegmentStatus> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(Trace<TopOfBook> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(
    Trace<MarketByPriceUpdate> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(
    Trace<MarketByOrderUpdate> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(Trace<TradeSummary> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(
    Trace<StatisticsUpdate> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(
    Trace<TimeSeriesUpdate> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(
    Trace<CancelAllOrdersAck> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(Trace<OrderAck> const &event, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
  auto &[trace_info, order_ack] = event;
  log::warn("order_ack={}"sv, order_ack);
  // waiting?
  if (!utils::has_request_maybe_completed(order_ack.request_status)) {
    return;
  }
  // failed?
  if (utils::has_request_failed(order_ack.request_status)) {
    log::warn("Request has failed: status={}"sv, order_ack.request_status);
    (*this)(trace_info, State::DONE);
    return;
  }
  // success?
  switch (order_ack.request_type) {
    using enum RequestType;
    case UNDEFINED:
      log::fatal("Unexpected"sv);
      break;
    case CREATE_ORDER:
      (*this)(trace_info, State::WORKING);
      break;
    case MODIFY_ORDER:
      log::fatal("Unexpected"sv);
      break;
    case CANCEL_ORDER:
      (*this)(trace_info, State::DONE);
      break;
  }
}

void Controller::operator()(
    Trace<OrderUpdate> const &event, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
  auto &[trace_info, order_update] = event;
  log::warn("order_update={}"sv, order_update);
}

void Controller::operator()(Trace<TradeUpdate> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(Trace<PositionUpdate> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

void Controller::operator()(Trace<FundsUpdate> const &, [[maybe_unused]] uint64_t opaque, [[maybe_unused]] bool is_last, [[maybe_unused]] uint8_t user_id) {
}

// io::sys::Signal::Handler

void Controller::operator()(Trace<io::sys::Signal::Event> const &event) {
  auto &[trace_info, signal] = event;
  log::warn("*** SIGNAL: {} ***"sv, signal.type);
  (*dispatcher_).stop();
}

}  // namespace strategy
}  // namespace deribit
}  // namespace roq
