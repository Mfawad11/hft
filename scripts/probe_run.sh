#!/usr/bin/env bash
# Label generation for H2 and H3b: an always-quoting maker without position or loss limits, and without
# allocator suspensions (which would stop a losing quoter and so break "always quoting").
# NOT a trading configuration; the overrides end up in the run's config.ini.
#   scripts/probe_run.sh FROM TO LATENCY_MS NAME [extra --set options]
set -euo pipefail
from=$1 to=$2 lat=$3 name=$4; shift 4
exec "${BIN:-build-main}/backtest" --config configs/backtest.ini --run-dir "runs/$name" --overwrite \
  --set data.from="$from" --set data.to="$to" \
  --set engine.keep_feature_history=true --set engine.fill_feature_lag_ms="$lat" \
  --set engine.capital=1e9 --set engine.max_position_notional=1e7 --set engine.equity_interval_s=60 \
  --set replay.book_latency_us="${lat}000" --set replay.trade_latency_us="${lat}000" \
  --set sim.order_latency_us="${lat}000" --set sim.ack_latency_us="${lat}000" \
  --set risk.max_position_notional=1e7 --set risk.max_gross_exposure=2e7 --set risk.strategy_max_notional=2e7 \
  --set risk.max_daily_loss=1e8 --set risk.strategy_max_daily_loss=1e8 --set allocator.suspend_t=1e9 "$@"
