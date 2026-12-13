#ifndef MARKET_NOTIFIER_H
#define MARKET_NOTIFIER_H

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

/**
 * @brief Device-side port of the Python bot from
 *        https://github.com/spartacus1988/Gold_and_crypto_notifyer (main.py).
 *
 * The original script ran an endless loop (`main()`): fetch OHLCV candles from
 * Yahoo Finance, compute technical indicators, reduce them to a score in
 * [-6, +6], let a small risk-managed trading bot act on that score, beep and
 * sleep `INTERVAL` seconds. On the device that loop is split in two halves:
 *
 *  - Analyze() runs exactly one iteration and is exposed to the LLM as the
 *    `self.market.analyze` MCP tool;
 *  - StartMonitor() spawns a FreeRTOS task repeating the same iteration every
 *    `interval_sec` seconds - for one asset or, by default, for all of them at
 *    once, which is the device-side equivalent of
 *    `while True: analyze(); time.sleep(INTERVAL)`. It is controlled by the
 *    `self.market.monitor` MCP tool and is not restored after a reboot.
 *
 * Differences forced by running on an ESP32:
 *  - bot_state.json  -> NVS (one namespace per asset). The state is still
 *    durable, it just lives in flash instead of next to the script;
 *  - winsound/vibrate -> Application::Alert(), the board has a speaker;
 *  - gold candles are requested at 5m instead of 1m, so that the 5 day
 *    window of the original script fits into ~1440 bars (~100 kB of JSON)
 *    instead of ~7200 bars;
 *  - play_signal() beeps on every iteration, which would be constant noise
 *    once the monitor runs unattended. The board stays silent unless the bot
 *    actually opens or closes a position: the beep and the popup stay as
 *    before, and a trade made by the background monitor additionally wakes
 *    the assistant with the single word "event". The assistant is instructed
 *    to call the self.market.event tool on that wake, which returns the
 *    timestamped last_event (action and PnL) and the full last_report of the
 *    trade's cycle - and clears them, so the same event is never read twice.
 */
class MarketNotifier {
public:
    MarketNotifier() = default;
    ~MarketNotifier();

    MarketNotifier(const MarketNotifier&) = delete;
    MarketNotifier& operator=(const MarketNotifier&) = delete;

    /**
     * @brief Fetch fresh candles, compute indicators, run the trading bot
     *        for one cycle and persist its state.
     *
     * @param asset One of "gold", "btc", "eth", "ltc", "doge", "trump",
     *              "nvda" or "ant" (case-insensitive).
     * @return The MCP tool payload as a JSON string. On failure it is an
     *         object with a single "error" key.
     */
    std::string Analyze(const std::string& asset);

    /**
     * @brief Start the background monitor for one asset or for all of them.
     *
     * The first cycle of every monitored asset runs synchronously so the
     * caller immediately gets full reports back; every following round runs
     * in the background task, which walks all monitored assets in turn.
     *
     * @param asset "all" (the default) monitors every asset, otherwise one of
     *              "gold", "btc", "eth", "ltc", "doge", "trump", "nvda",
     *              "ant"
     *              (case-insensitive).
     * @param interval_sec polling period, clamped to [10, 3600] seconds.
     * @param history_asset when non-empty, the asset whose last 10 closed
     *              deals are kept in NVS (a ring buffer: fresh deals replace
     *              the oldest). Read back with TradeHistory(). The choice is
     *              persisted until another asset is named; empty leaves it
     *              unchanged. Must be a single known asset key.
     * @return JSON with the monitor state plus one first-cycle report per
     *         asset under "reports".
     */
    std::string StartMonitor(const std::string& asset, int interval_sec,
                             const std::string& history_asset = "");

    /** @brief Stop the background monitor. Safe to call when it is stopped. */
    std::string StopMonitor();

    /** @brief JSON describing whether the monitor runs and with what settings. */
    std::string MonitorStatus();

    /**
     * @brief Reader for the self.market.trade_history MCP tool.
     *
     * Only CLOSED round trips are stored, so `last_buy`/`last_sell` are the
     * buy that preceded the latest sell - while the bot holds an open
     * position the current entry is deliberately not reported as the last
     * buy.
     *
     * @param asset one of "gold", "btc", "eth", "ltc", "doge", "trump",
     *              "nvda", "ant" (case-insensitive).
     * @return JSON with `found`; when found: `last_buy` and `last_sell`
     *         (datetime, price and the score of the cycle that bought /
     *         sold), `deposit` (cash that went into the last buy),
     *         `profit_usd` / `profit_pct` (profit or loss in dollars
     *         and in percent of that deposit), `in_position`, and - for the
     *         asset designated with `history_asset` at monitor start -
     *         `history`: up to 10 closed deals, oldest first.
     */
    std::string TradeHistory(const std::string& asset);

    /**
     * @brief One-shot reader for the self.market.event MCP tool.
     *
     * @return JSON with `found`; while an unread event exists it also has
     *         `last_event` (timestamped description of the trade) and
     *         `last_report` (the full report of the cycle it happened in).
     *         Both are cleared on read, so an event is handed out exactly
     *         once and can never be repeated in a later conversation.
     */
    std::string LastEvent();

private:
    static void MonitorTaskEntry(void* arg);
    void MonitorTaskLoop();
    bool ResolveAsset(const std::string& asset, size_t& index, std::string& error) const;

    std::atomic<bool> monitor_running_{false};
    std::atomic<bool> monitor_task_alive_{false};
    TaskHandle_t monitor_task_handle_ = nullptr;
    // Guards the two fields below: StartMonitor()/StopMonitor() write them
    // while the task is stopped, MonitorStatus() and the task read them.
    std::mutex monitor_cfg_mutex_;
    std::vector<size_t> monitor_assets_;  // indices into the kAssets table
    int monitor_interval_sec_ = 60;
};

#endif // MARKET_NOTIFIER_H
