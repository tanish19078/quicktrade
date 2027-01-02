# QuickTrade

Fast, minimal C++20 perpetual-futures trading engine, survival-first risk state machine, deterministic simulator/backtester, Hyperliquid L1 REST/WebSocket adapter, and one-click local web control terminal.

## Architecture

Strategies emit `IntentV1` values only — never orders. Every order crosses a fixed-point, HMAC-authenticated safety boundary before reaching any execution venue:

```
MarketTicks -> Strategy -> RiskEngine -> HMAC-SHA256 OrderCommandV1 -> OrderManager -> OrderExecutor
                                                                                         ├── sim::ExchangeSimulator     (offline sim / backtest)
                                                                                         └── venue::HyperliquidExecutor (optional live perps)
```

### Core Guarantees (`quicktrade_core`, zero network dependencies)
- **Fixed-point arithmetic (`int64_t` / `__int128`)**: micro-USDC (`1e-6`) money/prices and nano-base (`1e-9`) quantities with fast 64-bit `core::notional()` and exact `__int128` fallback — zero floating-point drift on PnL, sizing, or equity.
- **Single equity formula**: `equity = balance + total_unrealized_pnl + isolated_position_margin`.
- **Survival-first portfolio risk core**: `StateMachine` (`STARTING -> RECONCILING -> LIVE <-> BLIND -> FLATTENING -> HALTED`), equal-dollar `RiskEngine`-owned dynamic sizing (`quantity_nano: 0`) with fee/slippage-aware headroom `SizingPolicy` (`round_trip_cost_bps`) and linear drawdown throttling (`drawdown_throttle_start_bps` -> `drawdown_min_scale_bps`), aggregate mark-to-stop **Portfolio Open Heat** cap (`max_portfolio_open_risk_bps`), concurrent position cap (`max_open_positions`), consecutive-loss cooldown (`loss_streak_trigger` / `loss_streak_cooldown_s`), reusable fixed-point `TrailingStopTracker`, total-exposure `LeverageCap`, single-position-per-asset guard, dual-bucket `RateLimiter` (`normal` vs `reserved`), `KillSwitch`, zero-heap SHA-NI key-cached HMAC signing (`sign_in_place`), and crash-recoverable SQLite WAL `Journal` (`reconstruct_state`, HWM / UTC daily-baseline / loss-streak / trailing-stop persistence, and `OrderManager::reconcile_unresolved`).
- **Unified perp simulator & walk-forward backtester**: `ExchangeSimulator` and `SimRunner` model multi-asset interleaved portfolios (`--assets BTC,ETH,SOL`), periodic perpetual funding accrual (`funding_rate_ppm` / `funding_interval_s`), conservative stop-loss / take-profit brackets, monotonic fee-covered breakeven promotion (`1.2R`) + monotonic trailing stops (`1.2R`), Welford per-trade Sharpe/Sortino metrics, chronological `K`-fold walk-forward validation (`--walk-forward K`), multi-strategy ranking (`--compare-all`), and adversarial fault injection (`429`, partial fills, dropped/duplicated/stale snapshots, fill latency).

## Repository Structure

```
quicktrade/
├── engine/                 # quicktrade_core (zero network deps: headers, src, built-in strategies)
│   ├── include/quicktrade/
│   ├── src/
│   └── strategies/
├── adapters/               # Optional I/O & UI layers strictly isolated from quicktrade_core
│   ├── hyperliquid/        # quicktrade_hyperliquid (Keccak-256, MsgPack, EIP-712, HTTP/2, TLS WS)
│   └── control/            # quicktrade_control (loopback HTTP/1.1 + Bloomberg-style web terminal in web/)
├── apps/
│   ├── agent/              # quicktrade_agent CLI (--sim, --bench, --serve, --live-hl, --hl-*-check)
│   └── backtest/           # quicktrade_backtest historical CSV backtester
├── config/
│   ├── runtime.yaml        # Risk limits, rules, log/journal paths, strategy registry
│   ├── .env.example        # Environment variable template (never commit real keys)
│   └── strategies/         # YAML params for adaptive, momentum, range_mr, donchian, ma_cross
├── scripts/                # One-click browser launchers (start.ps1 / start.sh)
├── tests/                  # Unit, invariant, drill, Hyperliquid, WS, and control-plane tests
├── AGENTS.md               # Engineering invariants & contributor rules
└── CMakeLists.txt
```

## Built-in Strategies

All strategies run over an O(1) prefix-sum mirrored `PriceRing` with exact `__int128` rolling variance and integer ER/volatility gates:

| Strategy (`--strategy`) | Regime / Style | Key Mechanics | Params |
|---|---|---|---|
| `adaptive` *(default)* | Kaufman ER router | Routes `ER >= 0.16` -> `momentum`, `ER <= 0.11` -> `range_mr`, flat in chop (`0.11 < ER < 0.16`) | [config/strategies/adaptive.yaml](config/strategies/adaptive.yaml) |
| `momentum` | Trend breakout | Fast/slow MA + breakout confirm, `15x` tick-ATR stop, `3.0R` TP, `min_tp_bps` fee hurdle | [config/strategies/momentum.yaml](config/strategies/momentum.yaml) |
| `range_mr` | Mean reversion | `2.2σ` Bollinger fade, volatility-scaled `1.5σ` outer-band stop, ER trend veto | [config/strategies/range_mr.yaml](config/strategies/range_mr.yaml) |
| `donchian` (`donchian_breakout`) | Channel breakout | 200-tick Donchian channel, 50%-width stop, `3.0R` TP, ER chop filter | [config/strategies/donchian.yaml](config/strategies/donchian.yaml) |
| `ma_cross` | Crossover baseline | 30/120 SMA cross with ER filter and `3.0R` TP | [config/strategies/ma_cross.yaml](config/strategies/ma_cross.yaml) |

## Benchmarks

Measured on Windows MSYS2 UCRT64 (Intel i7-12650HX, GCC 15.2) Release `-O3 -march=native` + LTO. `--bench` divides by **processed** ticks: several 100k seed-7 runs trip the kill switch before tick 100,000, so throughput is never inflated by dividing halt-shortened wall time by 100,000. Full RiskEngine + HMAC + SQLite WAL + ExchangeSimulator pipeline; **132/132 CTest passing**.

| Benchmark | Measured |
|---|---|
| `PriceRing` push + SMA50 + SMA200 + ATR100 | **2.6–2.9 ns / tick** |
| `ULID(x5) + HMAC-SHA256 sign + verify` (SHA-NI) | **0.68–0.72 µs / order** |
| 100k ticks (`ma_cross`, LIVE, 100000 processed) | **2.2 ms (44.9 M ticks/s, 22.3 ns/tick)** |
| 100k ticks (`donchian_breakout`, HALTED at 96517) | **3.5 ms (27.9 M ticks/s, 35.9 ns/tick)** |
| 100k ticks (`momentum`, HALTED at 94028) | **4.0 ms (23.6 M ticks/s, 42.3 ns/tick)** |
| 100k ticks (`range_mr`, HALTED at 26602) | **1.7 ms (15.5 M ticks/s, 64.5 ns/tick)** |
| 100k ticks (`adaptive`, HALTED at 24971) | **2.8 ms (8.9 M ticks/s, 112.8 ns/tick)** |

A separate 2M-tick LIVE soak (kill limits raised so runs cannot halt) measures the steady hot path at **16.6 ns/tick (`ma_cross`)** to **38.0 ns/tick (`adaptive`)** single-asset, and **33.8 ns/tick (`momentum`)** to **47.6 ns/tick (`adaptive`)** on interleaved 3-asset (`BTC,ETH,SOL`) streams; a 200k-tick `--compare-all --walk-forward 4` sweep (25 full + fold runs including CSV parse) completes in **73 ms** across all CPU cores.

## Build & Test

Requires **CMake >= 3.22** and a **C++20** compiler (`quicktrade_core` needs no HTTP/TLS libraries). When `libcurl` and `OpenSSL` are installed, `quicktrade_hyperliquid` is built and linked into `quicktrade_agent` automatically.

```bash
cmake -B build -S . -G Ninja -DCMAKE_BUILD_TYPE=Release -DQUICKTRADE_WERROR=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

| CMake Option | Default | Effect |
|---|---|---|
| `QUICKTRADE_WERROR` | `OFF` | Treat compiler warnings as errors (`-Werror`) |
| `QUICKTRADE_NATIVE_ARCH` | `ON` | Enable `-O3 -march=native -fno-math-errno` in Release |
| `QUICKTRADE_LTO` | `ON` | Enable target-scoped LTO on core/adapters/apps in Release |
| `QUICKTRADE_ENABLE_HYPERLIQUID` | `ON` | Build `quicktrade_hyperliquid` when `CURL` + `OpenSSL` are found |
| `QUICKTRADE_ENABLE_CONTROL` | `ON` | Build zero-dep loopback HTTP control plane & one-click web UI (`--serve`) |

Convenience shortcuts via [Makefile](Makefile) (`make test`, `make bench`, `make serve`, `make sim`, `make backtest`, `make paper-hl`, `make hl-info`, `make hl-ws`) and [Dockerfile](Dockerfile) (`docker build -t quicktrade .`) are also included.

## QuickTrade Bloomberg-Style Web Terminal (`--serve`)

Launch the zero-bundler, loopback-only (`127.0.0.1:8080`, CSRF & DNS-rebinding guarded) QuickTrade Terminal combining:
- **Public Hyperliquid Mainnet Market Plane (Browser-Direct, Zero Keys):** Multi-sector live perp monitor (`MON`), high-DPI candlesticks with `MA/BOLL/RSI` + live QuickTrade Entry/Stop/Breakeven overlays (`GP`), clickable live Mainnet L2 orderbook depth + tape (`BOOK`, click any price row to fill `TRADE`), funding history (`FUND`), 24H movers (`MOST`), sector heatmap (`IMAP`), expression screener (`EQS`), security specs (`DES`), public wallet inspector (`PORT`), live return correlation & realized vol matrix (`CORR`), watchlist (`W`), and live price alerts (`ALRT`) across 7 layouts (`1`, `2`, `1+2`, `4`, `TOP`, `6`, `FREE`), link groups (`A/B/C`), and `<GO>` command autocomplete.
- **Native C++20 Survival & Execution Plane (Loopback `127.0.0.1`):** Zero-key live **Paper Mainnet** trading (`PAPER MAINNET` / `--paper-hl`) streaming real Hyperliquid Mainnet WebSocket prices + 1m candle warmup straight through `RiskEngine` + `ExchangeSimulator`, risk-gated manual bracket order ticket with live C++20 `RiskEngine` pre-trade preview & single-position close (`TRADE`), survival risk cockpit with `StateMachine` stepper, 70% kill-switch trip meters, Portfolio Open Heat, and drawdown throttle (`RISK`), strategy/session launcher with Mainnet execution double-lock (`STRAT`), 4-thread parallel walk-forward backtest lab over **real Hyperliquid Mainnet candles** or synthetic regimes with CSV/JSON export (`BT`), read-only SQLite WAL crash-recovery inspector with CSV/JSON export (`WAL`), live equity & drawdown curve (`PERF`), 50k-tick throughput benchmark (`BENCH`), fixed-point sizing/1.2R breakeven calculator (`CALC`), Mainnet migration readiness checklist (`MCHK`), conditional `ETag`/`304` zero-idle telemetry polling, and instant **Emergency KILL & FLATTEN**.

```powershell
# Windows (PowerShell): builds if needed, launches server, and opens browser
.\scripts\start.ps1
```
```bash
# Linux / macOS: builds if needed, launches server, and opens browser
./scripts/start.sh

# Or directly from the binary (auto-discovers adapters/control/web or override via --web-dir):
./build/apps/agent/quicktrade_agent --serve --port 8080
```

## Offline Modes

```bash
# Hot-path microbenchmarks + 100k-tick end-to-end throughput per strategy
./build/apps/agent/quicktrade_agent --bench

# Synthetic simulator session (single-asset or multi-asset portfolio)
./build/apps/agent/quicktrade_agent --sim --ticks 3000 --seed 7 --strategy adaptive
./build/apps/agent/quicktrade_agent --sim --assets BTC,ETH,SOL --ticks 1200 --seed 7 --strategy adaptive

# Generate deterministic CSV OR fetch real historical candles from Hyperliquid (read-only, no key)
./build/apps/backtest/quicktrade_backtest --gen-sample 10000 data/sample_btc.csv
./build/apps/agent/quicktrade_agent --mainnet --hl-fetch-candles BTC,ETH,SOL 5m 168 data/hl_5m_7d.csv

# Compare & rank all 5 strategies with 4-fold walk-forward OOS validation + perp funding accrual
./build/apps/backtest/quicktrade_backtest \
  --compare-all --walk-forward 4 --funding-ppm 13 \
  --data data/hl_5m_7d.csv

# Single-strategy historical backtest through the full risk + executor stack
./build/apps/backtest/quicktrade_backtest \
  --strategy adaptive \
  --params config/strategies/adaptive.yaml \
  --data data/sample_btc.csv

# Release-gate drills & adapter test suites
./build/tests/test_kill_switch_drill
./build/tests/test_simulator_drill
./build/tests/test_strategy_sim
./build/tests/test_hyperliquid
./build/tests/test_hyperliquid_ws
./build/tests/test_control_server
```

## Hyperliquid Perps Live Adapter (Testnet-First)

`quicktrade_hyperliquid` implements `exec::OrderExecutor` directly against Hyperliquid's L1 Exchange API:
- **Zero-trust cryptography**: pure C++20 Ethereum Keccak-256 (`0x01` domain pad), deterministic MessagePack serialization matching `hyperliquid-python-sdk` key order, EIP-712 Phantom Agent signing (`chainId=1337`, `source="b"` testnet / `"a"` mainnet), RFC 6979 + EIP-2 low-S secp256k1 signatures, and `OPENSSL_cleanse` key zeroing on destruction.
- **Persistent HTTP/2 + 3-channel RFC 6455 TLS WebSocket**: `CurlHttpTransport` reuses TLS/HTTP2 sessions for `/info` & `/exchange`, while `HyperliquidWsFeed` streams real-time `allMids` ticks, live `userFills`, and `orderUpdates` (`OrderUpdateV1`) directly into `core::EventBus::wait_and_drain()` over `OpenSSL::SSL` (with 25s heartbeats, `isSnapshot` filtering, `tid` deduplication, exponential-backoff reconnect, and instant `LIVE -> BLIND` protection on drop).
- **Exact wire precision, atomic brackets, live trailing stops & crash recovery**: resolves asset IDs and `szDecimals` dynamically from `/info` `meta`, enforces `<= 5` significant figures & `<= 6 - szDecimals` decimals in pure integer math, truncates sizes down to never exceed risk limits, submits entry + SL + TP atomically via `grouping="normalTpsl"`, atomically amends live on-exchange stops via L1 `modify` (`amend_stop_loss` with `frontendOpenOrders` reconciliation and `positionTpsl` fallback), sweeps orphan resting orders during `RECONCILING` when flat, recovers HWM / daily baseline / loss-streak / trailing watermarks from SQLite WAL on restart, and fetches real historical OHLCV candles via read-only `candleSnapshot` (`--hl-fetch-candles`).
- **Hard mainnet guard**: defaults to **Testnet** (`https://api.hyperliquid-testnet.xyz` / `wss://api.hyperliquid-testnet.xyz/ws`) and refuses **Mainnet** unless BOTH `--mainnet` AND `--i-understand-mainnet` (or `QUICKTRADE_ALLOW_MAINNET=1`) are supplied.

```bash
# 1. Read-only Hyperliquid Mainnet/Testnet REST, WebSocket & Zero-Key Paper Mainnet (no key required)
./build/apps/agent/quicktrade_agent --hl-info-check --mainnet
./build/apps/agent/quicktrade_agent --hl-ws-check --mainnet --assets BTC,ETH,SOL
./build/apps/agent/quicktrade_agent --paper-hl --assets BTC,ETH,SOL --strategy adaptive

# 2. Testnet dry-run: live multi-asset WebSocket feed + account reconcile + full EIP-712 signing, zero POST /exchange
export HYPERLIQUID_PRIVATE_KEY="0x..."
./build/apps/agent/quicktrade_agent --live-hl --dry-run --assets BTC,ETH,SOL --strategy adaptive

# 3. Live Hyperliquid Testnet session (WebSocket default; pass --rest-only for REST polling fallback)
./build/apps/agent/quicktrade_agent --live-hl --assets BTC,ETH,SOL --strategy adaptive

# 4. Mainnet (blocked unless explicitly opted in with both flags)
./build/apps/agent/quicktrade_agent --live-hl --mainnet --i-understand-mainnet --assets BTC,ETH,SOL
```

### CLI Flags (`quicktrade_agent`)

| Flag | Default | Description |
|---|---|---|
| `--config PATH` | `config/runtime.yaml` | Risk limits, rules, log/journal paths, and strategy list |
| `--sim` | *(default mode)* | Run offline synthetic simulator session |
| `--bench` | `false` | Run microbenchmarks + 100k-tick throughput across all strategies |
| `--serve` | `false` | Start local loopback HTTP control plane & one-click web UI |
| `--port N` / `--bind IP` | `8080` / `127.0.0.1` | Listen port and bind address for `--serve` |
| `--hl-info-check` | `false` | Read-only Hyperliquid REST `/info` (`meta` + `allMids`) smoke check |
| `--hl-ws-check` | `false` | Read-only Hyperliquid WebSocket `allMids` streaming smoke check |
| `--hl-fetch-candles COINS INT H OUT` | — | Fetch real historical Hyperliquid OHLCV candles to backtest CSV (no key) |
| `--ws-seconds N` | `6` | Duration in seconds for `--hl-ws-check` |
| `--paper-hl` | `false` | Zero-key live paper trading on real Hyperliquid WS feeds (Mainnet default) |
| `--testnet-feed` | `false` | Use Hyperliquid Testnet public feed in `--paper-hl` mode |
| `--no-warmup` | `false` | Skip initial 1m historical candle warmup in `--paper-hl` mode |
| `--live-hl` | `false` | Run live Hyperliquid Perps session (defaults to Testnet + WebSocket) |
| `--rest-only` | `false` | Use REST polling instead of WebSocket in `--live-hl` mode |
| `--dry-run` | `false` | Run full live reconcile + EIP-712 signing without sending `POST /exchange` |
| `--mainnet` | `false` | Target `https://api.hyperliquid.xyz` (requires `--i-understand-mainnet`) |
| `--i-understand-mainnet` | `false` | Explicit safety opt-in paired with `--mainnet` |
| `--asset` / `--assets COINS` | `BTC` | Comma-separated perp symbol(s) for `--sim`, `--paper-hl`, `--live-hl`, or `--hl-ws-check` (e.g. `BTC,ETH,SOL`) |
| `--poll-ms N` | `2000` | REST poll interval in ms for `--rest-only` (clamped `>= 250`) |
| `--max-polls N` | `0` | Exit after `N` ticks/polls (`0` = run until `SIGINT`/`SIGTERM` or kill-switch trip) |
| `--strategy NAME` | config default | Override strategy (`adaptive`, `momentum`, `range_mr`, `donchian`, `ma_cross`) |
| `--params PATH` | config default | Override strategy YAML params file |
| `--journal PATH` | `:memory:` / config | SQLite WAL journal path |
| `--journal-report PATH` | — | Audit a SQLite WAL journal (HWM, UTC daily baseline, trades, loss streak, trailing stops) |
| `--ticks N` / `--seed S` | `2000` / `42` | Synthetic tick count and RNG seed for `--sim` |
| `--gen-sample N OUT.csv` | — | Write deterministic synthetic CSV ticks |

### Environment Variables

Copy [config/.env.example](config/.env.example) to `.env` (gitignored; never commit keys):

| Variable | Required | Description |
|---|---|---|
| `HYPERLIQUID_PRIVATE_KEY` | For `--live-hl` | 32-byte hex key (`0x...` or 64 hex chars) of wallet or delegated API agent wallet |
| `HYPERLIQUID_ACCOUNT_ADDRESS` | Optional | Master account `0x...` address when signing via a delegated Hyperliquid API agent wallet |
| `HYPERLIQUID_VAULT_ADDRESS` | Optional | Subaccount or vault `0x...` address (included in L1 `action_hash` and `vaultAddress`) |
| `QUICKTRADE_ALLOW_MAINNET` | Optional | Set to `1` as env alternative to `--i-understand-mainnet` (still requires `--mainnet`) |
| `QUICKTRADE_HMAC_SECRET` | Optional | Override internal `RiskEngine <-> OrderManager` session HMAC secret |

## Adding Another Venue Adapter

1. Implement the 3-method `quicktrade::exec::OrderExecutor` interface (`place`, `cancel_all`, `close`) in [engine/include/quicktrade/exec/order_executor.h](engine/include/quicktrade/exec/order_executor.h).
2. Add your adapter under `adapters/<venue>/` as an optional CMake static library layered on top of `quicktrade_core` (following `adapters/hyperliquid/`).
3. Parse and format wire decimals strictly with `core::parse_*` / `core::format_*` in [engine/include/quicktrade/core/decimal.h](engine/include/quicktrade/core/decimal.h).
