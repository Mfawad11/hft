// What a driver (backtest replay, paper loop, live loop) needs from the trading engine. The engine
// is single threaded and never reads a clock; every entry point receives local time.
#pragma once
#include "hft/core/orders.hpp"
#include "hft/md/message.hpp"

namespace hft {

class ITradingEngine : public IExecListener {
 public:
  virtual void on_md(const MdMsg& m, Nanos now) = 0;
  virtual void on_funding(InstrId instr, double rate, Nanos now) = 0;  // longs pay when rate > 0
  virtual void on_timer(Nanos now) = 0;
};

}  // namespace hft
