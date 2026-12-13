/*
 * market_notifier.cc
 *
 * C++ port of https://github.com/spartacus1988/Gold_and_crypto_notifyer (main.py)
 *
 * Structure mirrors the original file section by section:
 *   1. bot state      (was bot_state.json -> now NVS)
 *   2. data loading   (Yahoo Finance chart API over HTTPS)
 *   3. indicators     (EMA, RSI, MACD, ATR, ADX, Bollinger)
 *   4. signal         (play_signal -> Application::Alert, trades only)
 *   5. bot logic      (stop-loss / take-profit / time exit / signal exit)
 *   6. analysis       (score + verdict)
 *   7. monitor loop   (main() -> FreeRTOS task + self.market.monitor tool)
 */

#include "market_notifier.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <cJSON.h>
#include <esp_log.h>
#include <time.h>
#include <nvs.h>

#include "application.h"
#include "assets/lang_config.h"
#include "board.h"

#define TAG "MarketNotifier"

// Defined in my_board.cc: reports which DNS-over-HTTPS address was served for
// `host` right before its TLS handshake failed, so the cache can stop using
// it. Kept as a plain extern because the DoH cache lives with the board's DNS
// hook, not with the market code.
extern void DohNoteConnectFailure(const char* host);
extern bool DohHostIsUsable(const char* host);

namespace {

// A cycle called from self.market.analyze and one called by the monitor task
// can overlap in time; the NVS bot state must never be read-modify-written by
// two cycles at once, so every cycle takes this lock.
std::mutex g_cycle_mutex;

// A monitor trade has to be spoken by the assistant, but the assistant can
// only talk through an open conversation, and a running conversation must not
// be interrupted by an injected wake word (the server drops the session when
// it sees a listen.detect mid-dialogue). The wake is therefore parked as a
// flag and fired with Application::WakeWordInvoke("event") once the device is
// idle again, see MaybeWakeAssistant(). The word `event` is deliberately not
// a trade signal: the assistant used to read `buy` / `sell` as human speech
// and started asking what to buy or sell. It only tells the assistant to call
// the self.market.event tool, which returns g_last_event (timestamped
// description of the trade) and g_last_report (the full report of the cycle
// it happened in) and clears them, so every event is spoken exactly once.
std::mutex g_event_mutex;
bool g_wake_pending = false;
std::string g_last_event;   // human readable description of the last trade
std::string g_last_report;  // full JSON report of the cycle with that trade

// ---------- Settings (from the "НАСТРОЙКИ" block of main.py) ----------
struct AssetConfig {
    const char* key;      // name used by the tool argument
    // Yahoo symbols tried in order until one answers with usable candles,
    // nullptr-terminated. More than one entry only where Yahoo has been
    // known to re-symbolise a listing (see the trump row below).
    const char* tickers[4];
    const char* name;     // human readable name
    const char* range;    // Yahoo range
    const char* interval; // Yahoo interval
    int decimals;
};

// The original script used range=5d/interval=1m for gold. On the device that
// is ~7200 bars and a multi-megabyte cJSON tree, so gold is requested with
// 5 minute candles over the same 5 day window (~1440 bars).
// The crypto rows reuse the bitcoin request (1 day of 1 minute bars, ~1440):
// they trade around the clock, so a day window is a full session for them.
//
// Yahoo has re-symbolised the Official Trump listing at least once: the
// symbol has appeared as TRUMP-USD, OFFICIAL-TRUMP-USD and TRUMP35336-USD
// over time, and a stale one answers "no data" or 404s. All three are tried
// in order so the asset keeps working whichever symbol Yahoo currently uses.
const AssetConfig kAssets[] = {
    {"gold",  {"GC=F"},        "Золото (фьючерс)", "5d", "5m", 2},
    {"btc",   {"BTC-USD"},     "Bitcoin",          "1d", "1m", 2},
    {"eth",   {"ETH-USD"},     "Ethereum",         "1d", "1m", 2},
    {"ltc",   {"LTC-USD"},     "Litecoin",         "1d", "1m", 2},
    {"doge",  {"DOGE-USD"},    "Dogecoin",         "1d", "1m", 5},
    {"trump", {"TRUMP-USD", "OFFICIAL-TRUMP-USD", "TRUMP35336-USD"},
               "Official Trump", "1d", "1m", 4},
    // US stock: 1 day of 1 minute bars like the crypto rows. Outside market
    // hours the last candle simply stays put and the bot scores the close.
    {"nvda",  {"NVDA"},        "NVIDIA",           "1d", "1m", 2},
    {"ant",   {"ANT"},         "Anthropic",        "1d", "1m", 2},
};
constexpr size_t kAssetCount = sizeof(kAssets) / sizeof(kAssets[0]);

constexpr int    kRsiPeriod   = 14;
constexpr int    kAtrPeriod   = 14;
constexpr int    kAdxPeriod   = 14;
constexpr int    kBbPeriod    = 20;
constexpr double kBbMult      = 2.0;
constexpr int    kVolAvgPeriod = 20;
constexpr int    kEmaFast     = 9;
constexpr int    kEmaSlow     = 21;
constexpr int    kMacdFast    = 12;
constexpr int    kMacdSlow    = 26;
constexpr int    kMacdSignal  = 9;
constexpr const char* kRsiMode = "reversion";  // "reversion" | "trend"

// ---------- Bot (from the "БОТ" block of main.py) ----------
constexpr double kInitialBalance   = 100.0;
constexpr double kStopLossPct      = 2.0;
constexpr double kTakeProfitPct    = 5.0;
constexpr int    kMaxHoldTimeMin   = 60;

struct BotState {
    double usd          = kInitialBalance;
    double asset        = 0.0;
    double entry        = 0.0;
    double entry_time   = 0.0;
    int    buy_score    = 0;   // score of the cycle that opened the position
};

// ---------- 1. Bot state ----------

std::string StateNamespace(const AssetConfig& cfg) {
    return std::string("mkt_") + cfg.key;
}

BotState LoadState(const AssetConfig& cfg) {
    BotState state;

    nvs_handle_t handle;
    if (nvs_open(StateNamespace(cfg).c_str(), NVS_READONLY, &handle) != ESP_OK) {
        return state;  // first run: defaults from BotState
    }

    char buf[256] = {0};
    size_t len = sizeof(buf);
    if (nvs_get_str(handle, "state", buf, &len) == ESP_OK) {
        cJSON* root = cJSON_Parse(buf);
        if (root != nullptr) {
            cJSON* item;
            if ((item = cJSON_GetObjectItem(root, "usd")) && cJSON_IsNumber(item)) state.usd = item->valuedouble;
            if ((item = cJSON_GetObjectItem(root, "asset")) && cJSON_IsNumber(item)) state.asset = item->valuedouble;
            if ((item = cJSON_GetObjectItem(root, "entry")) && cJSON_IsNumber(item)) state.entry = item->valuedouble;
            if ((item = cJSON_GetObjectItem(root, "entry_time")) && cJSON_IsNumber(item)) state.entry_time = item->valuedouble;
            if ((item = cJSON_GetObjectItem(root, "buy_score")) && cJSON_IsNumber(item)) state.buy_score = (int)item->valuedouble;
            cJSON_Delete(root);
        }
    }
    nvs_close(handle);
    return state;
}

void SaveState(const AssetConfig& cfg, const BotState& state) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "usd", state.usd);
    cJSON_AddNumberToObject(root, "asset", state.asset);
    cJSON_AddNumberToObject(root, "entry", state.entry);
    cJSON_AddNumberToObject(root, "entry_time", state.entry_time);
    cJSON_AddNumberToObject(root, "buy_score", state.buy_score);
    char* json_str = cJSON_PrintUnformatted(root);
    std::string payload(json_str);
    cJSON_free(json_str);
    cJSON_Delete(root);

    nvs_handle_t handle;
    if (nvs_open(StateNamespace(cfg).c_str(), NVS_READWRITE, &handle) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open NVS for bot state");
        return;
    }
    nvs_set_str(handle, "state", payload.c_str());
    nvs_commit(handle);
    nvs_close(handle);
}

// ---------- 1b. Trade history (closed round trips) ----------

// Only a CLOSED round trip is ever recorded: the stored "last buy" is the
// buy that preceded the latest sell, so while the bot holds an open
// position the current entry never shows up as the last buy (that is what
// the self.market.trade_history tool documents and returns).
constexpr int kHistoryLimit = 10;

// The asset whose last kHistoryLimit closed deals are kept in NVS. Chosen
// with the `history_asset` argument of self.market.monitor (voice: "запусти
// монитор и сохраняй историю по биткойну") and kept until another asset is
// named. Lives in its own namespace so it costs one entry and survives
// monitor restarts and reboots.
std::string HistoryAssetKey() {
    nvs_handle_t handle;
    if (nvs_open("mkt_hist", NVS_READONLY, &handle) != ESP_OK) {
        return "";
    }
    char buf[16] = {0};
    size_t len = sizeof(buf);
    esp_err_t err = nvs_get_str(handle, "asset", buf, &len);
    nvs_close(handle);
    return err == ESP_OK ? std::string(buf) : std::string("");
}

void SetHistoryAssetKey(const std::string& key) {
    nvs_handle_t handle;
    if (nvs_open("mkt_hist", NVS_READWRITE, &handle) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open NVS for the history asset");
        return;
    }
    nvs_set_str(handle, "asset", key.c_str());
    nvs_commit(handle);
    nvs_close(handle);
}

// Drops a key from a namespace. Used when the history moves to another
// asset: only the designated asset ever rewrites its "trades" ring buffer,
// so without this erase the old buffer would sit in flash forever (the
// partition is 16 KB, one buffer costs ~45 of its 504 entries).
void EraseNvsKey(const std::string& ns, const char* key) {
    nvs_handle_t handle;
    if (nvs_open(ns.c_str(), NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    nvs_erase_key(handle, key);
    nvs_commit(handle);
    nvs_close(handle);
}

// Human readable stamp for a stored trade time; empty until the boot time
// sync has set the RTC (before that the year reads 1970).
std::string FormatTradeTime(double unix_time) {
    time_t t = (time_t)unix_time;
    struct tm tm_val;
    localtime_r(&t, &tm_val);
    if (tm_val.tm_year + 1900 < 2020) {
        return "";
    }
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm_val);
    return buf;
}

std::string ReadNvsString(const std::string& ns, const char* key) {
    nvs_handle_t handle;
    if (nvs_open(ns.c_str(), NVS_READONLY, &handle) != ESP_OK) {
        return "";
    }
    size_t len = 0;
    if (nvs_get_str(handle, key, nullptr, &len) != ESP_OK || len == 0 || len > 4000) {
        nvs_close(handle);
        return "";
    }
    std::string value;
    value.resize(len);
    if (nvs_get_str(handle, key, value.data(), &len) != ESP_OK) {
        nvs_close(handle);
        return "";
    }
    nvs_close(handle);
    while (!value.empty() && value.back() == '\0') {
        value.pop_back();
    }
    return value;
}

bool WriteNvsString(const std::string& ns, const char* key, const std::string& value) {
    nvs_handle_t handle;
    if (nvs_open(ns.c_str(), NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_set_str(handle, key, value.c_str());
    if (err == ESP_OK) {
        nvs_commit(handle);
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS write %s/%s failed: %s", ns.c_str(), key, esp_err_to_name(err));
    }
    return err == ESP_OK;
}

// One record of a closed round trip, shared by the per-asset "last_trade"
// (always written) and the "trades" ring buffer (the designated asset only).
cJSON* MakeTradeRecord(double buy_time, double buy_price, double deposit,
                       double sell_time, double sell_price,
                       double pnl_usd, double pnl_pct,
                       int buy_score, int sell_score) {
    cJSON* rec = cJSON_CreateObject();
    cJSON_AddNumberToObject(rec, "bt", buy_time);
    cJSON_AddNumberToObject(rec, "bp", buy_price);
    cJSON_AddNumberToObject(rec, "dep", deposit);
    cJSON_AddNumberToObject(rec, "st", sell_time);
    cJSON_AddNumberToObject(rec, "sp", sell_price);
    cJSON_AddNumberToObject(rec, "pnl", pnl_usd);
    cJSON_AddNumberToObject(rec, "pct", pnl_pct);
    cJSON_AddNumberToObject(rec, "bs", buy_score);
    cJSON_AddNumberToObject(rec, "ss", sell_score);
    return rec;
}

// Called from RunCycle right after the bot closes a position. The deposit
// is the cash that went into the buy (amount * entry price, the bot is
// all-in), the profit is what the sale brought back. "last_trade" is
// overwritten (fresh data replaces old); for the designated history asset
// the same record is appended to a ring buffer of the newest
// kHistoryLimit deals, dropping the oldest.
void RecordClosedTrade(const AssetConfig& cfg, double buy_time, double buy_price,
                       double deposit, double sell_time, double sell_price,
                       double pnl_usd, double pnl_pct,
                       int buy_score, int sell_score) {
    const std::string ns = StateNamespace(cfg);
    const bool keep_history = (cfg.key == HistoryAssetKey());

    cJSON* rec = MakeTradeRecord(buy_time, buy_price, deposit,
                                 sell_time, sell_price, pnl_usd, pnl_pct,
                                 buy_score, sell_score);
    char* rec_str = cJSON_PrintUnformatted(rec);
    std::string last_trade(rec_str);
    cJSON_free(rec_str);

    if (!WriteNvsString(ns, "last_trade", last_trade)) {
        ESP_LOGE(TAG, "Failed to save the last trade for %s", cfg.key);
    }

    if (!keep_history) {
        cJSON_Delete(rec);
        return;
    }

    cJSON* array = cJSON_Parse(ReadNvsString(ns, "trades").c_str());
    if (!cJSON_IsArray(array)) {
        array = cJSON_CreateArray();
    }
    cJSON_AddItemToArray(array, rec);  // ownership moves to the array
    while (cJSON_GetArraySize(array) > kHistoryLimit) {
        cJSON_DeleteItemFromArray(array, 0);  // ring buffer: drop the oldest
    }
    const int history_count = cJSON_GetArraySize(array);
    char* arr_str = cJSON_PrintUnformatted(array);
    std::string payload(arr_str);
    cJSON_free(arr_str);
    cJSON_Delete(array);
    if (!WriteNvsString(ns, "trades", payload)) {
        ESP_LOGE(TAG, "Failed to save the trade history for %s", cfg.key);
    } else {
        ESP_LOGI(TAG, "Recorded a closed deal for %s (%d/10 in history)",
                 cfg.key, history_count);
    }
}

// ---------- 2. Data loading ----------

// Yahoo serves the identical chart API from two hostnames that resolve to
// different edge IPs. On some networks only one of them answers: DNS is fine
// for both, but the TCP handshake to the other one is silently dropped and
// esp-tls gives up after its connect timeout. Since the whole fetch dies on
// the very first Open(), a failed open is retried on the second host instead
// of being reported as an outage right away.
const char* kYahooHosts[] = {
    "query1.finance.yahoo.com",
    "query2.finance.yahoo.com",
};
constexpr size_t kYahooHostCount = sizeof(kYahooHosts) / sizeof(kYahooHosts[0]);

// Downloads candles for the first Yahoo symbol of `cfg` that answers with
// usable data, writing that symbol to `ticker_used` so the report can name
// the listing the data actually came from.
bool FetchOhlcv(const AssetConfig& cfg,
                std::vector<double>& highs,
                std::vector<double>& lows,
                std::vector<double>& closes,
                std::vector<double>& volumes,
                std::string& ticker_used,
                std::string& error) {
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        error = "network is not available";
        return false;
    }

    std::string last_error;

    // Outer loop: the candidate symbols of one asset. A symbol Yahoo no
    // longer knows (404, empty chart, unusable candles) just moves the fetch
    // to the next one; only a rate limit aborts right away.
    for (size_t t = 0; cfg.tickers[t] != nullptr; ++t) {
        const char* ticker = cfg.tickers[t];
        std::string body;
        bool have_body = false;

        for (size_t attempt = 0; attempt < kYahooHostCount; ++attempt) {
            const char* host = kYahooHosts[attempt];

            // A host whose whole address pool is already known not to answer TLS
            // would only burn the connect timeout; the fallback host gets a chance
            // instead and the pool is refreshed in the background anyway.
            if (!DohHostIsUsable(host)) {
                ESP_LOGW(TAG, "Skipping %s: every address it resolves to is marked bad", host);
                continue;
            }

            const std::string url = std::string("https://") + host + "/v8/finance/chart/" +
                                    ticker + "?interval=" + cfg.interval + "&range=" + cfg.range;

            auto http = network->CreateHttp(0);
            // NOTE: with this client the timeout is a per-read wait, not a whole-body
            // budget, so 30 s of silence between two chunks is already generous.
            http->SetTimeout(30000);
            http->SetHeader("User-Agent", "Mozilla/5.0");

            if (!http->Open("GET", url)) {
                // The address the DNS hook served for this host is the one
                // esp-tls tried and gave up on; telling the DoH cache about it
                // stops it from being offered again for the next half hour.
                DohNoteConnectFailure(host);
                ESP_LOGW(TAG, "Open failed on %s, %s", host,
                         attempt + 1 < kYahooHostCount ? "trying the fallback host"
                                                       : "no hosts left");
                continue;
            }

            int status_code = http->GetStatusCode();
            if (status_code == 429) {
                http->Close();
                error = "Yahoo Finance rate limit (HTTP 429), try again later";
                return false;
            }
            if (status_code != 200) {
                http->Close();
                last_error = "Yahoo Finance replied with HTTP " + std::to_string(status_code) +
                             " for ticker " + ticker;
                ESP_LOGW(TAG, "%s on %s, %s", last_error.c_str(), host,
                         attempt + 1 < kYahooHostCount ? "trying the fallback host"
                                                       : "no hosts left");
                continue;
            }

            // Read the body in chunks instead of ReadAll().
            //
            // Http::ReadAll() waits for eof_ without ever draining body_chunks_,
            // while the receive path blocks itself once 8 kB are buffered there
            // (MAX_BODY_CHUNKS_SIZE in http_client.cc) and is only released by a
            // Read() or a Close(). Any response larger than 8 kB therefore
            // deadlocks and ReadAll() times out and returns an empty string, which
            // then looks like a JSON parse error. Both Yahoo payloads are way
            // above that limit (BTC ~35 kB, gold ~80 kB), so streaming them is
            // mandatory.
            char buffer[1536];
            bool read_failed = false;
            while (true) {
                int bytes_read = http->Read(buffer, sizeof(buffer));
                if (bytes_read < 0) {
                    last_error = "connection to Yahoo Finance was reset while downloading";
                    read_failed = true;
                    break;
                }
                if (bytes_read == 0) {
                    break;  // end of body
                }
                body.append(buffer, static_cast<size_t>(bytes_read));
            }
            http->Close();
            if (read_failed) {
                ESP_LOGW(TAG, "%s (%s, %s)", last_error.c_str(), ticker, host);
                body.clear();
                continue;
            }

            ESP_LOGI(TAG, "Downloaded %u bytes from %s for %s",
                     static_cast<unsigned>(body.size()), host, ticker);
            have_body = true;
            break;  // complete body received, no need for the fallback host
        }

        if (!have_body) {
            // Every host failed for this symbol: remember why, try the next one.
            continue;
        }

        cJSON* root = cJSON_Parse(body.c_str());
        if (root == nullptr) {
            last_error = "failed to parse the Yahoo Finance response for ticker " + std::string(ticker);
            continue;
        }

        cJSON* results = cJSON_GetObjectItem(cJSON_GetObjectItem(root, "chart"), "result");
        cJSON* first = cJSON_GetArrayItem(results, 0);
        if (first == nullptr) {
            cJSON_Delete(root);
            last_error = "no data returned for ticker " + std::string(ticker);
            ESP_LOGW(TAG, "%s, trying the next symbol", last_error.c_str());
            continue;
        }

        cJSON* quote = cJSON_GetArrayItem(cJSON_GetObjectItem(cJSON_GetObjectItem(first, "indicators"), "quote"), 0);
        cJSON* h_arr = quote ? cJSON_GetObjectItem(quote, "high") : nullptr;
        cJSON* l_arr = quote ? cJSON_GetObjectItem(quote, "low") : nullptr;
        cJSON* c_arr = quote ? cJSON_GetObjectItem(quote, "close") : nullptr;
        cJSON* v_arr = quote ? cJSON_GetObjectItem(quote, "volume") : nullptr;

        if (h_arr == nullptr || l_arr == nullptr || c_arr == nullptr || v_arr == nullptr) {
            cJSON_Delete(root);
            last_error = "incomplete candle data for ticker " + std::string(ticker);
            continue;
        }

        int n = cJSON_GetArraySize(h_arr);
        for (int i = 0; i < n; i++) {
            cJSON* h = cJSON_GetArrayItem(h_arr, i);
            cJSON* l = cJSON_GetArrayItem(l_arr, i);
            cJSON* c = cJSON_GetArrayItem(c_arr, i);
            cJSON* v = cJSON_GetArrayItem(v_arr, i);

            double volume = (v != nullptr && cJSON_IsNumber(v)) ? v->valuedouble : 0.0;
            if (h == nullptr || l == nullptr || c == nullptr) continue;
            if (!cJSON_IsNumber(h) || !cJSON_IsNumber(l) || !cJSON_IsNumber(c)) continue;

            highs.push_back(h->valuedouble);
            lows.push_back(l->valuedouble);
            closes.push_back(c->valuedouble);
            volumes.push_back(volume);
        }
        cJSON_Delete(root);

        if (closes.empty()) {
            last_error = "no usable candles for ticker " + std::string(ticker);
            continue;
        }

        ticker_used = ticker;
        return true;
    }

    // Nothing answered: either every open failed, or every symbol came back
    // empty; report whichever of the two actually happened.
    error = last_error.empty() ? "failed to open a connection to Yahoo Finance" : last_error;
    return false;
}

// ---------- 3. Indicators ----------

std::vector<double> EmaSeries(const std::vector<double>& values, int period) {
    std::vector<double> out;
    if ((int)values.size() < period) return out;

    double k = 2.0 / (period + 1);
    double seed = 0.0;
    for (int i = 0; i < period; i++) seed += values[i];
    seed /= period;
    out.push_back(seed);

    for (size_t i = period; i < values.size(); i++) {
        out.push_back(values[i] * k + out.back() * (1.0 - k));
    }
    return out;
}

std::optional<double> Rsi(const std::vector<double>& values, int period) {
    if ((int)values.size() < period + 1) return std::nullopt;

    std::vector<double> gains, losses;
    gains.reserve(values.size() - 1);
    losses.reserve(values.size() - 1);
    for (size_t i = 1; i < values.size(); i++) {
        double diff = values[i] - values[i - 1];
        gains.push_back(std::max(diff, 0.0));
        losses.push_back(std::max(-diff, 0.0));
    }

    double avg_gain = 0.0, avg_loss = 0.0;
    for (int i = 0; i < period; i++) {
        avg_gain += gains[i];
        avg_loss += losses[i];
    }
    avg_gain /= period;
    avg_loss /= period;

    for (size_t i = period; i < gains.size(); i++) {
        avg_gain = (avg_gain * (period - 1) + gains[i]) / period;
        avg_loss = (avg_loss * (period - 1) + losses[i]) / period;
    }

    if (avg_loss == 0.0 && avg_gain == 0.0) return 50.0;
    if (avg_loss == 0.0) return 100.0;
    double rs = avg_gain / avg_loss;
    return 100.0 - 100.0 / (1.0 + rs);
}

struct MacdValue {
    bool valid = false;
    double macd = 0.0;
    double signal = 0.0;
    double hist = 0.0;
    double hist_prev = 0.0;
};

MacdValue Macd(const std::vector<double>& values, int fast, int slow, int signal) {
    MacdValue result;
    if ((int)values.size() < slow + signal) return result;

    auto ema_fast = EmaSeries(values, fast);
    auto ema_slow = EmaSeries(values, slow);

    size_t offset = slow - fast;
    std::vector<double> line;
    line.reserve(ema_slow.size());
    for (size_t i = 0; i < ema_slow.size(); i++) {
        line.push_back(ema_fast[i + offset] - ema_slow[i]);
    }

    auto signal_line = EmaSeries(line, signal);
    if (signal_line.empty()) return result;

    result.macd = line.back();
    result.signal = signal_line.back();
    result.hist = result.macd - result.signal;
    result.hist_prev = signal_line.size() > 1
        ? line[line.size() - 2] - signal_line[signal_line.size() - 2]
        : result.hist;
    result.valid = true;
    return result;
}

std::optional<double> Atr(const std::vector<double>& highs,
                          const std::vector<double>& lows,
                          const std::vector<double>& closes,
                          int period) {
    size_t n = std::min({highs.size(), lows.size(), closes.size()});
    if (n < (size_t)period + 1) return std::nullopt;

    std::vector<double> trs;
    trs.reserve(n - 1);
    for (size_t i = 1; i < n; i++) {
        trs.push_back(std::max({highs[i] - lows[i],
                                std::fabs(highs[i] - closes[i - 1]),
                                std::fabs(lows[i] - closes[i - 1])}));
    }
    if ((int)trs.size() < period) return std::nullopt;

    double a = 0.0;
    for (int i = 0; i < period; i++) a += trs[i];
    a /= period;
    for (size_t i = period; i < trs.size(); i++) {
        a = (a * (period - 1) + trs[i]) / period;
    }
    return a;
}

struct AdxValue {
    bool valid = false;
    double adx = 0.0;
    double plus_di = 0.0;
    double minus_di = 0.0;
};

AdxValue Adx(const std::vector<double>& highs,
             const std::vector<double>& lows,
             const std::vector<double>& closes,
             int period) {
    AdxValue result;
    size_t n = std::min({highs.size(), lows.size(), closes.size()});
    if (n < (size_t)period * 2) return result;

    std::vector<double> trs, plus_dms, minus_dms;
    trs.reserve(n - 1);
    plus_dms.reserve(n - 1);
    minus_dms.reserve(n - 1);
    for (size_t i = 1; i < n; i++) {
        trs.push_back(std::max({highs[i] - lows[i],
                                std::fabs(highs[i] - closes[i - 1]),
                                std::fabs(lows[i] - closes[i - 1])}));
        double up_move = highs[i] - highs[i - 1];
        double down_move = lows[i - 1] - lows[i];
        plus_dms.push_back((up_move > down_move && up_move > 0) ? up_move : 0.0);
        minus_dms.push_back((down_move > up_move && down_move > 0) ? down_move : 0.0);
    }

    auto smoothed = [period](const std::vector<double>& source) {
        std::vector<double> out;
        double sum = 0.0;
        for (int i = 0; i < period; i++) sum += source[i];
        out.push_back(sum);
        for (size_t i = period; i < source.size(); i++) {
            out.push_back(out.back() - (out.back() / period) + source[i]);
        }
        return out;
    };

    auto smoothed_tr = smoothed(trs);
    auto smoothed_plus = smoothed(plus_dms);
    auto smoothed_minus = smoothed(minus_dms);

    std::vector<double> plus_di, minus_di, dx;
    for (size_t i = 0; i < smoothed_tr.size(); i++) {
        double t = smoothed_tr[i];
        double p = t != 0.0 ? 100.0 * smoothed_plus[i] / t : 0.0;
        double m = t != 0.0 ? 100.0 * smoothed_minus[i] / t : 0.0;
        plus_di.push_back(p);
        minus_di.push_back(m);
        dx.push_back((p + m) != 0.0 ? 100.0 * std::fabs(p - m) / (p + m) : 0.0);
    }

    if ((int)dx.size() < period) return result;

    double adx_val = 0.0;
    for (int i = 0; i < period; i++) adx_val += dx[i];
    adx_val /= period;
    for (size_t i = period; i < dx.size(); i++) {
        adx_val = (adx_val * (period - 1) + dx[i]) / period;
    }

    result.valid = true;
    result.adx = adx_val;
    result.plus_di = plus_di.back();
    result.minus_di = minus_di.back();
    return result;
}

struct BollingerValue {
    bool valid = false;
    double upper = 0.0;
    double mid = 0.0;
    double lower = 0.0;
};

BollingerValue Bollinger(const std::vector<double>& values, int period, double mult) {
    BollingerValue result;
    if ((int)values.size() < period) return result;

    double sma = 0.0;
    for (int i = 0; i < period; i++) sma += values[values.size() - period + i];
    sma /= period;

    double variance = 0.0;
    for (int i = 0; i < period; i++) {
        double x = values[values.size() - period + i];
        variance += (x - sma) * (x - sma);
    }
    variance /= period;
    double std_dev = std::sqrt(variance);

    result.valid = true;
    result.upper = sma + std_dev * mult;
    result.mid = sma;
    result.lower = sma - std_dev * mult;
    return result;
}

// ---------- 4. Signal ----------

// Prefixes the event with the wall-clock time it happened so the assistant
// can tell it is the latest one. Before the RTC has been set by the boot
// time sync the year reads 1970 - no stamp is printed rather than a wrong
// one.
std::string StampEvent(const char* message) {
    time_t now = time(nullptr);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    if (tm_now.tm_year + 1900 < 2020) {
        return message;
    }
    char stamp[32];
    strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm_now);
    return std::string(stamp) + " - " + message;
}

// The Python script plays a beep on *every* iteration, scaled by |score|
// (play_signal). That was fine for a console script, but the device now runs
// the same loop unattended every minute, so a beep per iteration would be
// constant noise. Per the requested behaviour the board stays silent unless
// the trading bot actually opens or closes a position: BUY, STRONG_BUY,
// STOP_LOSS, TAKE_PROFIT, SELL and TIME_EXIT announce themselves, while HOLD
// and WAIT announce nothing at all.
//
// What happens on a real trade:
//  - the popup and the beep stay exactly as they were, in both paths;
//  - the trade is recorded as the last event (timestamped) for the
//    self.market.event tool, from the monitor and from a manual
//    self.market.analyze alike, so that tool always answers with the
//    genuinely latest one;
//  - a cycle from the background monitor additionally arms a wake: once the
//    device is idle it is woken with the single word `event` and the
//    assistant, per the tool descriptions, calls self.market.event and reads
//    what it returns aloud - exactly like it reads the result of a manual
//    self.market.analyze call. The signal used to be "buy" / "sell", but the
//    assistant read those as human speech and started asking what to buy.
// @return true when a real trade was announced (HOLD and WAIT return false).
bool NotifyTrade(const AssetConfig* cfg, const char* action, int score,
                 double price, double pnl_pct, double pnl_usd, double hold_min,
                 const BotState& state, bool announce) {
    const bool is_entry = strcmp(action, "BUY") == 0 || strcmp(action, "STRONG_BUY") == 0;
    const bool is_exit  = strcmp(action, "STOP_LOSS") == 0 || strcmp(action, "TAKE_PROFIT") == 0 ||
                          strcmp(action, "SELL") == 0 || strcmp(action, "TIME_EXIT") == 0;
    if (!is_entry && !is_exit) {
        return false;  // HOLD or WAIT: no sound, no display update
    }

    char message[160];
    if (is_entry) {
        snprintf(message, sizeof(message),
                 "%s: position opened, %.8f at $%.*f (score %+d)",
                 cfg->name, state.asset, cfg->decimals, price, score);
    } else if (strcmp(action, "STOP_LOSS") == 0) {
        snprintf(message, sizeof(message),
                 "Stop loss: %.2f%%, result %+.2f USD", pnl_pct, pnl_usd);
    } else if (strcmp(action, "TAKE_PROFIT") == 0) {
        snprintf(message, sizeof(message),
                 "Take profit: +%.2f%%, result %+.2f USD", pnl_pct, pnl_usd);
    } else if (strcmp(action, "SELL") == 0) {
        snprintf(message, sizeof(message),
                 "Sold on signal (score %+d), result %+.2f USD", score, pnl_usd);
    } else {
        snprintf(message, sizeof(message),
                 "Exit by time after %.0f min, result %+.2f USD", hold_min, pnl_usd);
    }

    auto& app = Application::GetInstance();
    if (is_entry) {
        app.Alert("Market", message, "happy", Lang::Sounds::OGG_SUCCESS);
    } else {
        app.Alert("Market", message, "angry", Lang::Sounds::OGG_EXCLAMATION);
    }

    // Every trade updates the event record - a manual self.market.analyze
    // overwrites it just like a monitor cycle does, so the assistant never
    // hears an event older than the latest one. Only a monitor cycle arms
    // the wake: a manual call already hands its report to the assistant
    // right away.
    {
        std::lock_guard<std::mutex> lock(g_event_mutex);
        g_last_event = StampEvent(message);
        if (announce) {
            g_wake_pending = true;
        }
    }
    return true;
}

// Hands the parked wake to the assistant, but only while the device is
// idle: injecting a wake word into a running conversation would be dropped
// or would close the server session. Runs once a second from the monitor
// sleep loop, after every asset round and when the monitor stops, so an
// event that arrived while the device was busy goes out at the next idle
// window. The flag is taken under the lock and only armed again if the
// device turned out to be busy, so one trade can never schedule two wakes.
void MaybeWakeAssistant() {
    {
        std::lock_guard<std::mutex> lock(g_event_mutex);
        if (!g_wake_pending) {
            return;
        }
        g_wake_pending = false;
    }

    Application::GetInstance().Schedule([]() {
        auto& app = Application::GetInstance();
        if (app.GetDeviceState() != kDeviceStateIdle) {
            // The device picked up a conversation since the check: keep the
            // wake armed and retry on the next call instead of cutting in.
            std::lock_guard<std::mutex> lock(g_event_mutex);
            g_wake_pending = true;
            return;
        }
        ESP_LOGI(TAG, "Asking the assistant to read the last market event");
        app.WakeWordInvoke("event");
    });
}

// ---------- 5. Bot logic ----------

// The Python bot uses time.time() (wall clock). The device has real
// wall-clock time after the boot-time OTA check syncs it (see ota.cc,
// settimeofday), so the same source is used here; entry times stored in NVS
// remain valid across reboots.
// pnl_pct, pnl_usd and hold_min are reported through out parameters so that
// NotifyTrade() can announce them after the state has already been closed.
const char* BotAction(double price, int score, BotState& state,
                      double& pnl_pct, double& pnl_usd, double& hold_time_min) {
    const double now = (double)time(nullptr);
    const char* action = "WAIT";

    pnl_pct = 0.0;
    pnl_usd = 0.0;
    hold_time_min = 0.0;

    if (state.asset > 0.0 && state.entry > 0.0) {
        // We are in a position.
        pnl_pct = ((price - state.entry) / state.entry) * 100.0;
        hold_time_min = (now - state.entry_time) / 60.0;
        pnl_usd = (price - state.entry) * state.asset;

        if (pnl_pct <= -kStopLossPct) {
            action = "STOP_LOSS";
            ESP_LOGW(TAG, "STOP LOSS! Drawdown %.2f%% (PnL: %+.2f USD)", pnl_pct, pnl_usd);
        } else if (pnl_pct >= kTakeProfitPct) {
            action = "TAKE_PROFIT";
            ESP_LOGW(TAG, "TAKE PROFIT! Profit %.2f%% (PnL: %+.2f USD)", pnl_pct, pnl_usd);
        } else if (score <= -2) {
            action = "SELL";
            ESP_LOGW(TAG, "SELL ON SIGNAL (Score: %d, PnL: %+.2f USD)", score, pnl_usd);
        } else if (hold_time_min > kMaxHoldTimeMin && pnl_pct < 1.0) {
            action = "TIME_EXIT";
            ESP_LOGW(TAG, "TIME EXIT (held %.0f min, PnL: %+.2f USD)", hold_time_min, pnl_usd);
        } else {
            action = "HOLD";
        }

        if (strcmp(action, "STOP_LOSS") == 0 || strcmp(action, "TAKE_PROFIT") == 0 ||
            strcmp(action, "SELL") == 0 || strcmp(action, "TIME_EXIT") == 0) {
            state.usd = state.asset * price;
            state.asset = 0.0;
            state.entry = 0.0;
            state.entry_time = 0.0;
            state.buy_score = 0;  // the buy score travels into the trade record
        }
    } else {
        // We are in cash and looking for an entry.
        if (score >= 4) {
            action = "STRONG_BUY";
        } else if (score >= 2) {
            action = "BUY";
        } else {
            action = "WAIT";
        }

        if (strcmp(action, "STRONG_BUY") == 0 || strcmp(action, "BUY") == 0) {
            state.asset = state.usd / price;
            state.usd = 0.0;
            state.entry = price;
            state.entry_time = now;
            state.buy_score = score;  // remembered for the closed-trade record
        }
    }

    return action;
}

std::string BotMessage(const char* action, int score, double price, const BotState& state) {
    char buf[96];
    double equity = state.usd + state.asset * price;

    if (strcmp(action, "STRONG_BUY") == 0) {
        snprintf(buf, sizeof(buf), "STRONG BUY (Score: %+d)", score);
        return buf;
    }
    if (strcmp(action, "BUY") == 0) {
        snprintf(buf, sizeof(buf), "BUY (Score: %+d)", score);
        return buf;
    }
    if (strcmp(action, "SELL") == 0) {
        snprintf(buf, sizeof(buf), "SELL ON SIGNAL (Score: %+d)", score);
        return buf;
    }
    if (strcmp(action, "STOP_LOSS") == 0) return "STOP LOSS";
    if (strcmp(action, "TAKE_PROFIT") == 0) return "TAKE PROFIT";
    if (strcmp(action, "TIME_EXIT") == 0) return "EXIT BY TIME";
    if (strcmp(action, "HOLD") == 0) {
        snprintf(buf, sizeof(buf), "HOLDING THE POSITION, equity $%.2f", equity);
        return buf;
    }
    snprintf(buf, sizeof(buf), "WAITING FOR A SIGNAL, cash $%.2f", state.usd);
    return buf;
}

// ---------- 6. Analysis ----------

const char* RsiTag(double r) {
    if (r < 30.0) return "oversold, a bounce is expected";
    if (r > 70.0) return "overbought, correction risk";
    if (r > 50.0) return "bullish sentiment";
    return "bearish sentiment";
}

const char* AdxTag(double v) {
    if (v < 20.0) return "FLAT";
    if (v < 25.0) return "trend forming";
    return "STRONG TREND";
}

const char* AtrTag(double pct) {
    if (pct < 0.15) return "low";
    if (pct < 0.3) return "moderate";
    return "high";
}

const char* Verdict(int score) {
    if (score >= 4) return "STRONG BULLISH SIGNAL";
    if (score >= 2) return "moderately bullish";
    if (score == 1) return "weakly bullish";
    if (score == 0) return "neutral";
    if (score == -1) return "weakly bearish";
    if (score >= -3) return "moderately bearish";
    return "STRONG BEARISH SIGNAL";
}

std::string ErrorJson(const std::string& message) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "error", message.c_str());
    char* json_str = cJSON_PrintUnformatted(root);
    std::string result(json_str);
    cJSON_free(json_str);
    cJSON_Delete(root);
    return result;
}

}  // namespace

namespace {

// One full iteration of the Python loop: download candles, score them, let the
// trading bot act on that score, persist the new state, announce a real trade
// and build the report. Both self.market.analyze and the monitor task run this
// same function, so the two paths can never drift apart. `announce` tells
// NotifyTrade() whether this cycle came from the background monitor (the
// assistant must be woken to speak the event) or from a tool call (it
// already has the report and only the event record is updated).
bool RunCycle(const AssetConfig* cfg, bool announce,
              std::string& report, std::string& error) {
    // The tool and the monitor task can overlap in time; the NVS state is a
    // read-modify-write and must not be interleaved.
    std::lock_guard<std::mutex> cycle_lock(g_cycle_mutex);

    std::vector<double> highs, lows, closes, volumes;
    std::string fetch_error, ticker_used;
    if (!FetchOhlcv(*cfg, highs, lows, closes, volumes, ticker_used, fetch_error)) {
        ESP_LOGE(TAG, "Fetch failed: %s", fetch_error.c_str());
        error = fetch_error;
        return false;
    }

    // The Python script quits the cycle when there are not enough candles for
    // MACD (MACD_SLOW + MACD_SIGNAL bars).
    if (closes.size() < (size_t)(kMacdSlow + kMacdSignal)) {
        ESP_LOGW(TAG, "Only %d candles for %s, not enough for the analysis",
                 (int)closes.size(), ticker_used.c_str());
        error = "not enough candles for ticker " + ticker_used;
        return false;
    }

    BotState state = LoadState(*cfg);

    const double price = closes.back();
    const int dec = cfg->decimals;

    auto rsi_value = Rsi(closes, kRsiPeriod);
    auto macd_value = Macd(closes, kMacdFast, kMacdSlow, kMacdSignal);
    auto ema_fast = EmaSeries(closes, kEmaFast);
    auto ema_slow = EmaSeries(closes, kEmaSlow);
    auto atr_value = Atr(highs, lows, closes, kAtrPeriod);
    auto adx_value = Adx(highs, lows, closes, kAdxPeriod);
    auto bb_value = Bollinger(closes, kBbPeriod, kBbMult);

    // Yahoo often sends 0 volume for the tail bars (the still-forming minute,
    // or the empty minutes after a session closes), so walk back to the newest
    // bar that actually traded: that bar is the "current" volume. The previous
    // one is picked the same way - the raw series regularly contains a
    // 0-volume minute right before the last traded one. Both bars are already
    // in the response - nothing to store in NVS and no extra request to make.
    int last = (int)volumes.size() - 1;
    while (last > 0 && !(volumes[last] > 0.0)) --last;
    double current_vol = volumes[last];
    int prev_idx = last - 1;
    while (prev_idx >= 0 && !(volumes[prev_idx] > 0.0)) --prev_idx;
    double prev_vol = prev_idx >= 0 ? volumes[prev_idx] : 0.0;

    // Average over the last kVolAvgPeriod bars that carry data; zero-volume
    // bars are skipped so empty minutes do not drag the baseline down.
    double avg_vol = 0.0;
    int avg_count = 0;
    for (int i = last; i >= 0 && avg_count < kVolAvgPeriod; --i) {
        if (volumes[i] > 0.0) {
            avg_vol += volumes[i];
            ++avg_count;
        }
    }
    if (avg_count > 0) {
        avg_vol /= avg_count;
    }

    // Relative volume against the previous bar; if that bar traded nothing,
    // fall back to the 20-bar average as the baseline.
    double rel_vol = 0.0;
    if (prev_vol > 0.0) {
        rel_vol = current_vol / prev_vol;
    } else if (avg_vol > 0.0) {
        rel_vol = current_vol / avg_vol;
    }

    // ---------- Score, exactly as in the "ГЛОБАЛЬНЫЙ ПОДСЧЕТ ОЧКОВ" block ----------
    int score = 0;
    if (rsi_value.has_value()) {
        double r = rsi_value.value();
        if (strcmp(kRsiMode, "reversion") == 0) {
            score += r < 30.0 ? 1 : (r > 70.0 ? -1 : 0);
        } else {
            score += r > 50.0 ? 1 : -1;
        }
    }
    if (macd_value.valid) {
        score += macd_value.macd > macd_value.signal ? 1 : -1;
    }
    if (!ema_fast.empty() && !ema_slow.empty()) {
        score += ema_fast.back() > ema_slow.back() ? 1 : -1;
    }
    if (adx_value.valid && adx_value.adx > 20.0) {
        score += adx_value.plus_di > adx_value.minus_di ? 1 : -1;
    }
    if (bb_value.valid) {
        if (price > bb_value.upper) score -= 1;  // overheated, expect a pullback
        else if (price < bb_value.lower) score += 1;  // oversold, expect a rally
    }
    // Volume confirms the score: a surge strengthens the signal in the score's
    // own direction - it adds to a positive score and deepens a negative one:
    //   current >= 2x previous bar or 2x 20-bar average -> +/-2
    //   current >  previous bar or    20-bar average    -> +/-1
    // A neutral score has no direction to confirm, so it stays neutral.
    if (score != 0) {
        int vol_boost = 0;
        bool double_vs_prev = prev_vol > 0.0 && current_vol >= prev_vol * 2.0;
        bool double_vs_avg = avg_vol > 0.0 && current_vol >= avg_vol * 2.0;
        if (double_vs_prev || double_vs_avg) {
            vol_boost = 2;
        } else if ((prev_vol > 0.0 && current_vol > prev_vol) ||
                   (avg_vol > 0.0 && current_vol > avg_vol)) {
            vol_boost = 1;
        }
        score += score > 0 ? vol_boost : -vol_boost;
    }

    const char* verdict = Verdict(score);

    // ---------- Run the trading bot and persist the new state ----------
    // Capture the open position before BotAction zeroes it on a close: the
    // deposit is the all-in cash that bought it (amount * entry price) and
    // buy_score is the score of the cycle that opened it.
    const double open_entry = state.entry;
    const double open_entry_time = state.entry_time;
    const double open_deposit = state.asset * state.entry;
    const int open_buy_score = state.buy_score;
    double pnl_pct = 0.0, pnl_usd = 0.0, hold_time_min = 0.0;
    const char* action = BotAction(price, score, state, pnl_pct, pnl_usd, hold_time_min);
    SaveState(*cfg, state);

    // A closing action ends a round trip: record its buy and sell (profit,
    // deposit and the score of both cycles) as the asset's newest trade.
    if (open_deposit > 0.0 &&
        (strcmp(action, "STOP_LOSS") == 0 || strcmp(action, "TAKE_PROFIT") == 0 ||
         strcmp(action, "SELL") == 0 || strcmp(action, "TIME_EXIT") == 0)) {
        RecordClosedTrade(*cfg, open_entry_time, open_entry, open_deposit,
                          (double)time(nullptr), price, pnl_usd, pnl_pct,
                          open_buy_score, score);
    }

    // ---------- Build the MCP payload ----------
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "asset", cfg->key);
    cJSON_AddStringToObject(root, "name", cfg->name);
    cJSON_AddStringToObject(root, "ticker", ticker_used.c_str());
    cJSON_AddNumberToObject(root, "price", price);
    cJSON_AddNumberToObject(root, "bars", (double)closes.size());

    cJSON* indicators = cJSON_CreateObject();

    if (rsi_value.has_value()) {
        cJSON* rsi_json = cJSON_CreateObject();
        cJSON_AddNumberToObject(rsi_json, "value", rsi_value.value());
        cJSON_AddStringToObject(rsi_json, "tag", RsiTag(rsi_value.value()));
        cJSON_AddItemToObject(indicators, "rsi", rsi_json);
    }

    if (macd_value.valid) {
        cJSON* macd_json = cJSON_CreateObject();
        cJSON_AddNumberToObject(macd_json, "macd", macd_value.macd);
        cJSON_AddNumberToObject(macd_json, "signal", macd_value.signal);
        cJSON_AddNumberToObject(macd_json, "hist", macd_value.hist);
        cJSON_AddNumberToObject(macd_json, "hist_prev", macd_value.hist_prev);
        cJSON_AddStringToObject(macd_json, "direction",
                                macd_value.macd > macd_value.signal ? "BULLISH" : "BEARISH");
        bool growing = (macd_value.macd > macd_value.signal && macd_value.hist > macd_value.hist_prev) ||
                       (macd_value.macd < macd_value.signal && macd_value.hist < macd_value.hist_prev);
        cJSON_AddStringToObject(macd_json, "tag", growing ? "momentum growing" : "momentum weakening");
        cJSON_AddItemToObject(indicators, "macd", macd_json);
    }

    if (!ema_fast.empty() && !ema_slow.empty()) {
        cJSON* ema_json = cJSON_CreateObject();
        cJSON_AddNumberToObject(ema_json, "fast", ema_fast.back());
        cJSON_AddNumberToObject(ema_json, "slow", ema_slow.back());
        double diff = ema_fast.back() - ema_slow.back();
        const char* tag;
        if (diff > 0) {
            tag = price > ema_fast.back() ? "uptrend" : "correction";
        } else {
            tag = price < ema_fast.back() ? "downtrend" : "bounce";
        }
        cJSON_AddStringToObject(ema_json, "tag", tag);
        cJSON_AddItemToObject(indicators, "ema", ema_json);
    }

    if (atr_value.has_value()) {
        cJSON* atr_json = cJSON_CreateObject();
        double atr_pct = atr_value.value() / price * 100.0;
        cJSON_AddNumberToObject(atr_json, "value", atr_value.value());
        cJSON_AddNumberToObject(atr_json, "percent", atr_pct);
        cJSON_AddStringToObject(atr_json, "tag", AtrTag(atr_pct));
        cJSON_AddItemToObject(indicators, "atr", atr_json);
    }

    if (adx_value.valid) {
        cJSON* adx_json = cJSON_CreateObject();
        cJSON_AddNumberToObject(adx_json, "value", adx_value.adx);
        cJSON_AddNumberToObject(adx_json, "plus_di", adx_value.plus_di);
        cJSON_AddNumberToObject(adx_json, "minus_di", adx_value.minus_di);
        cJSON_AddStringToObject(adx_json, "tag", AdxTag(adx_value.adx));
        cJSON_AddStringToObject(adx_json, "direction",
                                adx_value.plus_di > adx_value.minus_di ? "BULLS (+DI)" : "BEARS (-DI)");
        cJSON_AddItemToObject(indicators, "adx", adx_json);
    }

    if (bb_value.valid) {
        cJSON* bb_json = cJSON_CreateObject();
        cJSON_AddNumberToObject(bb_json, "lower", bb_value.lower);
        cJSON_AddNumberToObject(bb_json, "mid", bb_value.mid);
        cJSON_AddNumberToObject(bb_json, "upper", bb_value.upper);
        const char* tag = "inside the channel";
        if (price > bb_value.upper) tag = "breakout above the upper band";
        else if (price < bb_value.lower) tag = "breakdown below the lower band";
        cJSON_AddStringToObject(bb_json, "tag", tag);
        cJSON_AddItemToObject(indicators, "bollinger", bb_json);
    }

    if (avg_vol > 0.0) {
        cJSON* vol_json = cJSON_CreateObject();
        cJSON_AddNumberToObject(vol_json, "current", current_vol);
        cJSON_AddNumberToObject(vol_json, "previous", prev_vol);
        cJSON_AddNumberToObject(vol_json, "average", avg_vol);
        cJSON_AddNumberToObject(vol_json, "relative", rel_vol);
        cJSON_AddStringToObject(vol_json, "tag",
                                current_vol > avg_vol * 1.5 ? "SPIKE" : "normal");
        cJSON_AddItemToObject(indicators, "volume", vol_json);
    }

    cJSON_AddItemToObject(root, "indicators", indicators);
    cJSON_AddNumberToObject(root, "score", score);
    cJSON_AddStringToObject(root, "verdict", verdict);

    cJSON* bot = cJSON_CreateObject();
    cJSON_AddStringToObject(bot, "action", action);
    cJSON_AddStringToObject(bot, "message", BotMessage(action, score, price, state).c_str());
    cJSON_AddNumberToObject(bot, "usd", state.usd);
    cJSON_AddNumberToObject(bot, "asset_amount", state.asset);
    cJSON_AddNumberToObject(bot, "entry_price", state.entry);
    cJSON_AddNumberToObject(bot, "equity", state.usd + state.asset * price);
    cJSON_AddBoolToObject(bot, "in_position", state.asset > 0.0);
    cJSON_AddItemToObject(root, "bot", bot);

    char* json_str = cJSON_PrintUnformatted(root);
    std::string result(json_str);
    cJSON_free(json_str);
    cJSON_Delete(root);

    ESP_LOGI(TAG, "%s (%s) price %.*f, score %+d, action %s",
             cfg->name, ticker_used.c_str(), dec, price, score, action);

    const bool traded =
        NotifyTrade(cfg, action, score, price, pnl_pct, pnl_usd, hold_time_min,
                    state, announce);

    if (traded) {
        // Keep the report of the trade itself for the self.market.event
        // tool: with several assets monitored in parallel the last *cycle*
        // may belong to another asset, but this report always matches the
        // last_event recorded just above.
        std::lock_guard<std::mutex> lock(g_event_mutex);
        g_last_report = result;
    }

    report = std::move(result);
    return true;
}

}  // namespace

// ---------- 7. Monitor loop (the Python main()) ----------

bool MarketNotifier::ResolveAsset(const std::string& asset,
                                  size_t& index, std::string& error) const {
    std::string key = asset;
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) {
        return (char)tolower(c);
    });

    for (size_t i = 0; i < kAssetCount; i++) {
        if (key == kAssets[i].key) {
            index = i;
            return true;
        }
    }

    // Build the list from the table so the hint can never drift out of sync
    // with the assets that actually exist.
    std::string keys;
    for (size_t i = 0; i < kAssetCount; i++) {
        if (i > 0) keys += ", ";
        keys += kAssets[i].key;
    }
    error = "unknown asset '" + asset + "', use one of: " + keys;
    return false;
}

std::string MarketNotifier::Analyze(const std::string& asset) {
    size_t index = 0;
    std::string error;
    if (!ResolveAsset(asset, index, error)) {
        return ErrorJson(error);
    }

    std::string report, cycle_error;
    if (!RunCycle(&kAssets[index], false, report, cycle_error)) {
        return ErrorJson(cycle_error);
    }
    return report;
}

// Turns one stored trade record into the payload shape the assistant reads
// aloud: readable datetimes next to the raw numbers, profit always relative
// to the deposit that went into the buy.
static void AddTradeFields(cJSON* root, cJSON* rec) {
    double bt = 0, bp = 0, dep = 0, st = 0, sp = 0, pnl = 0, pct = 0;
    double bs = 0, ss = 0;
    bool has_bs = false, has_ss = false;
    cJSON* item;
    if ((item = cJSON_GetObjectItem(rec, "bt")) && cJSON_IsNumber(item)) bt = item->valuedouble;
    if ((item = cJSON_GetObjectItem(rec, "bp")) && cJSON_IsNumber(item)) bp = item->valuedouble;
    if ((item = cJSON_GetObjectItem(rec, "dep")) && cJSON_IsNumber(item)) dep = item->valuedouble;
    if ((item = cJSON_GetObjectItem(rec, "st")) && cJSON_IsNumber(item)) st = item->valuedouble;
    if ((item = cJSON_GetObjectItem(rec, "sp")) && cJSON_IsNumber(item)) sp = item->valuedouble;
    if ((item = cJSON_GetObjectItem(rec, "pnl")) && cJSON_IsNumber(item)) pnl = item->valuedouble;
    if ((item = cJSON_GetObjectItem(rec, "pct")) && cJSON_IsNumber(item)) pct = item->valuedouble;
    if ((item = cJSON_GetObjectItem(rec, "bs")) && cJSON_IsNumber(item)) { bs = item->valuedouble; has_bs = true; }
    if ((item = cJSON_GetObjectItem(rec, "ss")) && cJSON_IsNumber(item)) { ss = item->valuedouble; has_ss = true; }

    cJSON* buy = cJSON_CreateObject();
    cJSON_AddNumberToObject(buy, "time", bt);
    std::string stamp = FormatTradeTime(bt);
    if (!stamp.empty()) cJSON_AddStringToObject(buy, "datetime", stamp.c_str());
    cJSON_AddNumberToObject(buy, "price", bp);
    if (has_bs) cJSON_AddNumberToObject(buy, "score", bs);
    cJSON_AddItemToObject(root, "last_buy", buy);

    cJSON* sell = cJSON_CreateObject();
    cJSON_AddNumberToObject(sell, "time", st);
    stamp = FormatTradeTime(st);
    if (!stamp.empty()) cJSON_AddStringToObject(sell, "datetime", stamp.c_str());
    cJSON_AddNumberToObject(sell, "price", sp);
    if (has_ss) cJSON_AddNumberToObject(sell, "score", ss);
    cJSON_AddItemToObject(root, "last_sell", sell);

    cJSON_AddNumberToObject(root, "deposit", dep);
    cJSON_AddNumberToObject(root, "profit_usd", pnl);
    cJSON_AddNumberToObject(root, "profit_pct", pct);
}

std::string MarketNotifier::TradeHistory(const std::string& asset) {
    size_t index = 0;
    std::string error;
    if (!ResolveAsset(asset, index, error)) {
        return ErrorJson(error);
    }
    const AssetConfig* cfg = &kAssets[index];
    const std::string ns = StateNamespace(*cfg);
    BotState state = LoadState(*cfg);

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "asset", cfg->key);
    cJSON_AddStringToObject(root, "name", cfg->name);
    // Only closed round trips are stored, so last_buy/last_sell always
    // describe the deal that ended with the latest sell - even while a new
    // position is already open.
    cJSON_AddBoolToObject(root, "in_position", state.asset > 0.0 && state.entry > 0.0);

    cJSON* rec = cJSON_Parse(ReadNvsString(ns, "last_trade").c_str());
    const bool found = cJSON_IsObject(rec);
    cJSON_AddBoolToObject(root, "found", found);
    if (found) {
        AddTradeFields(root, rec);
        cJSON_Delete(rec);
    }

    // The ring buffer of the last kHistoryLimit closed deals exists only for
    // the asset designated at monitor start.
    if (HistoryAssetKey() == cfg->key) {
        cJSON* array = cJSON_Parse(ReadNvsString(ns, "trades").c_str());
        if (cJSON_IsArray(array)) {
            cJSON* history = cJSON_AddArrayToObject(root, "history");
            cJSON* item;
            cJSON_ArrayForEach(item, array) {
                cJSON* entry = cJSON_CreateObject();
                double bt = 0, bp = 0, dep = 0, st = 0, sp = 0, pnl = 0, pct = 0;
                double bs = 0, ss = 0;
                bool has_bs = false, has_ss = false;
                cJSON* field;
                if ((field = cJSON_GetObjectItem(item, "bt")) && cJSON_IsNumber(field)) bt = field->valuedouble;
                if ((field = cJSON_GetObjectItem(item, "bp")) && cJSON_IsNumber(field)) bp = field->valuedouble;
                if ((field = cJSON_GetObjectItem(item, "dep")) && cJSON_IsNumber(field)) dep = field->valuedouble;
                if ((field = cJSON_GetObjectItem(item, "st")) && cJSON_IsNumber(field)) st = field->valuedouble;
                if ((field = cJSON_GetObjectItem(item, "sp")) && cJSON_IsNumber(field)) sp = field->valuedouble;
                if ((field = cJSON_GetObjectItem(item, "pnl")) && cJSON_IsNumber(field)) pnl = field->valuedouble;
                if ((field = cJSON_GetObjectItem(item, "pct")) && cJSON_IsNumber(field)) pct = field->valuedouble;
                if ((field = cJSON_GetObjectItem(item, "bs")) && cJSON_IsNumber(field)) { bs = field->valuedouble; has_bs = true; }
                if ((field = cJSON_GetObjectItem(item, "ss")) && cJSON_IsNumber(field)) { ss = field->valuedouble; has_ss = true; }

                cJSON* buy = cJSON_CreateObject();
                std::string stamp = FormatTradeTime(bt);
                if (!stamp.empty()) cJSON_AddStringToObject(buy, "datetime", stamp.c_str());
                cJSON_AddNumberToObject(buy, "price", bp);
                if (has_bs) cJSON_AddNumberToObject(buy, "score", bs);
                cJSON_AddItemToObject(entry, "buy", buy);

                cJSON* sell = cJSON_CreateObject();
                stamp = FormatTradeTime(st);
                if (!stamp.empty()) cJSON_AddStringToObject(sell, "datetime", stamp.c_str());
                cJSON_AddNumberToObject(sell, "price", sp);
                if (has_ss) cJSON_AddNumberToObject(sell, "score", ss);
                cJSON_AddItemToObject(entry, "sell", sell);

                cJSON_AddNumberToObject(entry, "deposit", dep);
                cJSON_AddNumberToObject(entry, "profit_usd", pnl);
                cJSON_AddNumberToObject(entry, "profit_pct", pct);
                cJSON_AddItemToArray(history, entry);
            }
            cJSON_Delete(array);
        }
    }

    char* json_str = cJSON_PrintUnformatted(root);
    std::string result(json_str);
    cJSON_free(json_str);
    cJSON_Delete(root);
    return result;
}

// Serialises the monitor state into the tool payload. `reports`, when given,
// are the fresh first-cycle reports of a start call and travel as a "reports"
// array; a status call passes nullptr and gets only the monitor state - the
// last trade belongs to the self.market.event tool, which hands it out once
// and then clears it.
static std::string MonitorJson(bool running,
                               const std::vector<size_t>& indices,
                               int interval_sec, const std::string& error,
                               const std::vector<std::string>* reports) {
    cJSON* root = cJSON_CreateObject();

    cJSON* monitor = cJSON_CreateObject();
    cJSON_AddBoolToObject(monitor, "running", running);
    if (!indices.empty()) {
        cJSON* assets = cJSON_AddArrayToObject(monitor, "assets");
        for (size_t index : indices) {
            cJSON_AddItemToArray(assets, cJSON_CreateString(kAssets[index].key));
        }
        if (indices.size() == 1) {
            // Singular alias so a single-asset monitor still reads naturally.
            cJSON_AddStringToObject(monitor, "asset", kAssets[indices[0]].key);
        }
        cJSON_AddNumberToObject(monitor, "interval_sec", interval_sec);
    }
    // The asset whose trade history is being kept in NVS (chosen with the
    // `history_asset` argument of a start call); empty when none is set.
    std::string history_asset = HistoryAssetKey();
    if (!history_asset.empty()) {
        cJSON_AddStringToObject(monitor, "history_asset", history_asset.c_str());
    }
    cJSON_AddItemToObject(root, "monitor", monitor);

    if (reports != nullptr) {
        cJSON* array = cJSON_AddArrayToObject(root, "reports");
        for (const auto& text : *reports) {
            cJSON* parsed = cJSON_Parse(text.c_str());
            cJSON_AddItemToArray(array,
                                 parsed != nullptr ? parsed : cJSON_CreateString(text.c_str()));
        }
    }

    if (!error.empty()) {
        cJSON_AddStringToObject(root, "error", error.c_str());
    }

    char* json_str = cJSON_PrintUnformatted(root);
    std::string result(json_str);
    cJSON_free(json_str);
    cJSON_Delete(root);
    return result;
}

std::string MarketNotifier::MonitorStatus() {
    std::vector<size_t> indices;
    int interval_sec = monitor_interval_sec_;
    if (monitor_running_) {
        std::lock_guard<std::mutex> lock(monitor_cfg_mutex_);
        indices = monitor_assets_;
        interval_sec = monitor_interval_sec_;
    }
    return MonitorJson(monitor_running_, indices, interval_sec, "", nullptr);
}

// One-shot reader behind the self.market.event tool: the timestamped
// description of the last trade plus the full report of the cycle it
// happened in. Both are cleared as soon as they are read (and so is a wake
// armed for them), which is what keeps the assistant from repeating the same
// event in every later conversation - the next trade simply records a new
// one.
std::string MarketNotifier::LastEvent() {
    std::lock_guard<std::mutex> lock(g_event_mutex);

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "found", !g_last_event.empty());
    if (!g_last_event.empty()) {
        cJSON_AddStringToObject(root, "last_event", g_last_event.c_str());
        if (!g_last_report.empty()) {
            cJSON* report = cJSON_Parse(g_last_report.c_str());
            if (report != nullptr) {
                cJSON_AddItemToObject(root, "last_report", report);
            }
        }
        g_last_event.clear();
        g_last_report.clear();
    }
    // The assistant is hearing about the event right now, so a wake armed
    // for it would only produce a second, empty reading.
    g_wake_pending = false;

    char* json_str = cJSON_PrintUnformatted(root);
    std::string result(json_str);
    cJSON_free(json_str);
    cJSON_Delete(root);
    return result;
}

std::string MarketNotifier::StartMonitor(const std::string& asset, int interval_sec,
                                         const std::string& history_asset) {
    // The optional history asset is resolved first so an unknown name fails
    // the whole call instead of silently starting without history saving.
    if (!history_asset.empty()) {
        size_t hist_index = 0;
        std::string hist_error;
        if (!ResolveAsset(history_asset, hist_index, hist_error)) {
            return ErrorJson(hist_error);
        }
        // Moving the history to another asset frees the old ring buffer
        // right away - only the designated asset ever rewrites it, so a
        // stale one would never be overwritten (same asset: keep appending).
        const std::string old_key = HistoryAssetKey();
        const std::string new_key = kAssets[hist_index].key;
        if (!old_key.empty() && old_key != new_key) {
            for (size_t i = 0; i < kAssetCount; i++) {
                if (old_key == kAssets[i].key) {
                    EraseNvsKey(StateNamespace(kAssets[i]), "trades");
                    ESP_LOGI(TAG, "Cleared the old trade history of %s", old_key.c_str());
                    break;
                }
            }
        }
        SetHistoryAssetKey(new_key);
        ESP_LOGI(TAG, "Trade history will be kept for %s (last %d closed deals)",
                 new_key.c_str(), kHistoryLimit);
    }

    // "all" (the tool default) monitors every asset at once; anything else
    // must be a single known asset.
    std::vector<size_t> indices;
    std::string key = asset;
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) {
        return (char)tolower(c);
    });
    if (key == "all") {
        for (size_t i = 0; i < kAssetCount; i++) {
            indices.push_back(i);
        }
    } else {
        size_t index = 0;
        std::string error;
        if (!ResolveAsset(asset, index, error)) {
            return ErrorJson(error);
        }
        indices.push_back(index);
    }

    // Keep the request sane; the original script used a fixed 60 s.
    if (interval_sec < 10) interval_sec = 10;
    if (interval_sec > 3600) interval_sec = 3600;

    // Restart cleanly if a monitor was already running.
    StopMonitor();

    // The first cycle of every asset runs synchronously so the tool call
    // returns full reports, exactly like the Python loop which starts with
    // analyze(). A failed first cycle does not keep the monitor from starting;
    // it is reported in `error` and retried on the next round.
    std::vector<std::string> reports;
    std::string first_error;
    for (size_t index : indices) {
        std::string report, cycle_error;
        if (RunCycle(&kAssets[index], true, report, cycle_error)) {
            reports.push_back(std::move(report));
        } else {
            ESP_LOGW(TAG, "Monitor first cycle for %s failed: %s",
                     kAssets[index].key, cycle_error.c_str());
            if (first_error.empty()) {
                first_error = cycle_error;
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(monitor_cfg_mutex_);
        monitor_assets_ = indices;
        monitor_interval_sec_ = interval_sec;
    }
    monitor_task_alive_ = true;
    monitor_running_ = true;
    if (xTaskCreate(MonitorTaskEntry, "mkt_monitor", 8192, this, 3,
                    &monitor_task_handle_) != pdPASS) {
        monitor_running_ = false;
        monitor_task_alive_ = false;
        monitor_task_handle_ = nullptr;
        std::lock_guard<std::mutex> lock(monitor_cfg_mutex_);
        monitor_assets_.clear();
        return ErrorJson("failed to create the monitor task");
    }

    ESP_LOGI(TAG, "Monitor started for %u asset(s) every %d s",
             (unsigned)indices.size(), interval_sec);
    return MonitorJson(true, indices, interval_sec, first_error, &reports);
}

std::string MarketNotifier::StopMonitor() {
    if (!monitor_running_) {
        return MonitorStatus();
    }

    monitor_running_ = false;
    // The task sleeps in one second slices, so it notices the flag quickly.
    for (int i = 0; i < 15 && monitor_task_alive_; i++) {
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (monitor_task_alive_) {
        ESP_LOGE(TAG, "Monitor task did not stop in time, killing it");
        if (monitor_task_handle_ != nullptr) {
            vTaskDelete(monitor_task_handle_);
        }
        monitor_task_alive_ = false;
    }
    monitor_task_handle_ = nullptr;
    {
        std::lock_guard<std::mutex> lock(monitor_cfg_mutex_);
        monitor_assets_.clear();
    }

    ESP_LOGI(TAG, "Monitor stopped");
    // A wake armed right before the stop still deserves to be fired.
    MaybeWakeAssistant();
    return MonitorStatus();
}

void MarketNotifier::MonitorTaskEntry(void* arg) {
    auto* self = static_cast<MarketNotifier*>(arg);
    self->MonitorTaskLoop();
    self->monitor_task_alive_ = false;
    vTaskDelete(nullptr);
}

void MarketNotifier::MonitorTaskLoop() {
    while (monitor_running_) {
        // The configuration is copied once per round; it only ever changes
        // while the task is stopped.
        std::vector<size_t> indices;
        int interval_sec = 60;
        {
            std::lock_guard<std::mutex> lock(monitor_cfg_mutex_);
            indices = monitor_assets_;
            interval_sec = monitor_interval_sec_;
        }
        if (indices.empty()) {
            break;
        }

        // Sleep first: StartMonitor() already did the first rounds, and the
        // period matches the Python time.sleep(INTERVAL). Every second the
        // parked wake gets a chance to be fired, so an event that arrived
        // while the device was busy still goes out at the next idle window.
        for (int slept = 0; monitor_running_ && slept < interval_sec; slept++) {
            MaybeWakeAssistant();
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        if (!monitor_running_) {
            break;
        }

        // One full round: every monitored asset, back to back. The assets
        // share one interval and one task, so a slow fetch only delays the
        // other assets by the length of that fetch.
        for (size_t index : indices) {
            if (!monitor_running_) {
                break;
            }
            std::string report, error;
            if (!RunCycle(&kAssets[index], true, report, error)) {
                // Mirrors the Python loop, which logs the error and keeps going.
                ESP_LOGE(TAG, "Monitor cycle for %s failed: %s",
                         kAssets[index].key, error.c_str());
            }
            MaybeWakeAssistant();
        }
    }
}

MarketNotifier::~MarketNotifier() {
    StopMonitor();
}
