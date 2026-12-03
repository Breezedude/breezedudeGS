#include "bd_diag.h"
#include "bd_net.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>
#include <lwip/tcpip.h>
#include <lwip/udp.h>

#include "bd_console.h"
#include "bd_fwupdate.h"
#include "bd_power.h"
#include "bd_state.h"
#include "bd_web.h"
#include "esp_debug_helpers.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "ota_gs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char* TAG = "net";

// Breezedude uploads. The Arduino build used 1.5 s, which modem sleep cannot
// meet: the station only wakes every listen interval, so DNS, connect and the
// response regularly took longer and about every other upload was dropped.
#define HTTPTIMEOUT 8000
#define WIFI_RETRY_FAST_MS 10000
#define WIFI_RETRY_SLOW_MS 60000
#define SCAN_SETTLE_MS 600

// Recovery ladder for a station that stays offline although it has WiFi
// credentials. Field reports: a station on a weak link (-90 dBm) stayed offline
// for hours and came straight back after a power cycle.
//   associated but no address for 30 s -> drop the association, start over
//   offline for 10 min (and every 10 min after) -> restart the WiFi driver
//   offline for 30 min, WiFi worked since boot -> reboot, the remote power cycle
// The reboot needs an address since boot: a station whose router is gone
// reboots once and then stays up.
#define WIFI_NO_IP_TIMEOUT_MS 30000UL
#define WIFI_DRIVER_RESTART_MS (10UL * 60UL * 1000UL)
#define WIFI_REBOOT_AFTER_MS (30UL * 60UL * 1000UL)
// The driver gives up on the AP after this long without a beacon (default 6 s).
// On a weak link with modem sleep, six seconds of missed beacons are routine.
#define WIFI_BEACON_TIMEOUT_S 20
// Below this the link counts as weak: mains powered stations then wake for
// every DTIM beacon instead of every listen interval.
#define WIFI_WEAK_RSSI -80
#define WIFI_GOOD_RSSI -72

static esp_netif_t* s_sta_netif = nullptr;
static esp_netif_t* s_ap_netif = nullptr;
static bool s_ap_active = false;
static volatile bool s_scan_busy = false;
static volatile bool s_scan_requested = false;
static uint32_t s_scan_started_ms = 0;
static uint32_t s_last_attempt_ms = 0;
static int s_connect_errors = 0;
static TaskHandle_t s_net_task = nullptr;
static volatile bool s_blocking_connect = false;
static volatile bool s_last_disconnect_auth_fail = false;
static volatile bool s_last_disconnect_no_ap = false;

static volatile uint8_t s_last_disconnect_reason = 0;
static volatile uint32_t s_assoc_since_ms = 0;  // associated, waiting for an address; 0 = not
static volatile bool s_had_ip_since_boot = false;
static uint32_t s_offline_since_ms = 0;         // 0 = online
static uint32_t s_last_driver_restart_ms = 0;
static uint32_t s_connect_attempts = 0;
static uint32_t s_driver_restarts = 0;
static uint32_t s_offline_max_s = 0;
static bool s_weak_link = false;
static int s_bulk_transfers = 0;

static int ap_client_count();
static void apply_ap_config();
static void apply_sta_config();

// Time since a stamp that may lie a moment after 'now': the stamps are forced
// non-zero with "| 1" and some are set from the event task, so a plain
// subtraction can wrap to 49 days.
static uint32_t ms_since(uint32_t now, uint32_t then) {
  const int32_t diff = (int32_t)(now - then);
  return diff > 0 ? (uint32_t)diff : 0;
}

static wifi_ps_type_t idle_power_save() {
  return (s_weak_link && !settings.batteryPowered) ? WIFI_PS_MIN_MODEM : WIFI_PS_MAX_MODEM;
}

// The one place the power save mode is chosen.
//
// Transfers (bd_net_bulk_transfer) wake for every beacon instead of every
// third: WIFI_PS_MIN_MODEM. They used to switch power save off, and that
// sometimes left the station connected but cut off - nothing arrived, outgoing
// connections timed out, and the access point dropped it after a while for
// not acknowledging (reason 34). Seen on 2026-11-27 with ESP-IDF 5.5.6 on a
// weak link, about once in fifteen switches, lasting until power save came
// back on or up to two minutes. In a power save mode the station fetches what
// the access point holds for it at every beacon, so the two cannot disagree
// about who is listening.
static void apply_power_save() {
  esp_wifi_set_ps(s_bulk_transfers > 0 ? WIFI_PS_MIN_MODEM : idle_power_save());
}

// Settings the driver forgets on esp_wifi_stop().
static void apply_driver_tuning() {
  apply_power_save();
  esp_wifi_set_inactive_time(WIFI_IF_STA, WIFI_BEACON_TIMEOUT_S);
  // Connect scans: stay longer on each channel than the default 120 ms, a weak
  // AP is otherwise missed in most passes and the attempt ends as "no AP found".
  wifi_scan_default_params_t scan = {};
  scan.scan_time.active.min = 120;
  scan.scan_time.active.max = 300;
  scan.scan_time.passive = 300;
  scan.home_chan_dwell_time = 30;
  esp_wifi_set_scan_parameters(&scan);
}

void bd_net_wifi_stats(BdWifiStats* out) {
  if (!out) return;
  out->lastDisconnectReason = s_last_disconnect_reason;
  out->connectAttempts = s_connect_attempts;
  out->driverRestarts = s_driver_restarts;
  out->offlineMaxS = s_offline_max_s;
  out->weakLink = s_weak_link;
}

// --- outbound HTTP queue ----------------------------------------------------
struct ForwardQueueItem {
  String url;
  String payload;
};

static const size_t FORWARD_QUEUE_CAPACITY = 12;
static ForwardQueueItem s_forward_queue[FORWARD_QUEUE_CAPACITY];
static size_t s_forward_head = 0;
static size_t s_forward_count = 0;
static SemaphoreHandle_t s_forward_mutex = nullptr;

static String s_internet_status = "not avaliable";
static uint32_t s_internet_last_check_ms = 0;
static uint32_t s_internet_last_ok_ms = 0;
static bool s_internet_ever_connected = false;
static const uint32_t INTERNET_WATCHDOG_MS = 5UL * 60UL * 1000UL;

bool enqueue_forward_payload(const String& url, const String& payload) {
  if (payload.length() == 0) return false;
  if (!s_forward_mutex) s_forward_mutex = xSemaphoreCreateMutex();

  xSemaphoreTake(s_forward_mutex, portMAX_DELAY);
  // Drop the oldest item when the queue is full to keep the latest telemetry
  // flowing.
  if (s_forward_count >= FORWARD_QUEUE_CAPACITY) {
    s_forward_head = (s_forward_head + 1) % FORWARD_QUEUE_CAPACITY;
    s_forward_count--;
    bd_diag_note_queue_dropped();
  }
  size_t idx = (s_forward_head + s_forward_count) % FORWARD_QUEUE_CAPACITY;
  s_forward_queue[idx].url = url;
  s_forward_queue[idx].payload = payload;
  s_forward_count++;
  xSemaphoreGive(s_forward_mutex);

  if (s_net_task) xTaskNotifyGive(s_net_task);
  return true;
}

void send_wd_to_frontend(weatherData* wt) { enqueue_forward_payload(breezedudeUrl, packWeather(wt)); }

void send_hwinfo_to_frontend(hwInfoData* hi) {
  enqueue_forward_payload(breezedudeHwInfoUrl, packHwInfo(hi));
}

static volatile int s_last_forward_code = 0;
static volatile uint32_t s_last_forward_ms = 0;

int bd_net_last_forward(uint32_t* ageSeconds) {
  if (ageSeconds) *ageSeconds = s_last_forward_ms ? (millis() - s_last_forward_ms) / 1000 : 0;
  return s_last_forward_code;
}

static bool forward_queue_pop(ForwardQueueItem* out) {
  if (!s_forward_mutex) return false;
  bool found = false;
  xSemaphoreTake(s_forward_mutex, portMAX_DELAY);
  if (s_forward_count > 0) {
    *out = s_forward_queue[s_forward_head];
    s_forward_queue[s_forward_head] = ForwardQueueItem{};
    s_forward_head = (s_forward_head + 1) % FORWARD_QUEUE_CAPACITY;
    s_forward_count--;
    found = true;
  }
  xSemaphoreGive(s_forward_mutex);
  return found;
}

static void run_handed_over_call();
static bool handed_over_call_waiting();

static void process_forward_queue() {
  if (!bd_net_sta_connected()) return;

  ForwardQueueItem item;
  for (;;) {
    // A sensor sends its packets in a burst, and the last of them can be the
    // update announcement it then waits 15 s for an answer to: the check for
    // it must not queue up behind the uploads of the packets before it. The
    // uploads continue once the sensor update is over.
    run_handed_over_call();
    if (ota_gs_busy() || !forward_queue_pop(&item)) break;
    HTTPClient http;
    http.setTimeout(HTTPTIMEOUT);
    http.begin(item.url);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("ID", settings.deviceName);

    int code = http.POST(item.payload);
    if (code <= 0) {
      ESP_LOGW(TAG, "forward POST failed: %d", code);
#if CONFIG_HEAP_TASK_TRACKING
      // Test builds: where every task is while the network stands still.
      static uint32_t lastDumpMs = 0;
      if (lastDumpMs == 0 || millis() - lastDumpMs > 60000) {
        lastDumpMs = millis() | 1;
        esp_backtrace_print_all_tasks(32);
      }
#endif
    } else {
      ESP_LOGD(TAG, "forward POST -> %d", code);
    }
    // Into the web console as well, but only when the state changes - a dead
    // uplink would otherwise repeat the line for every packet.
    const bool ok = code >= 200 && code < 300;
    bd_diag_note_upload(code);
    const bool wasOk = s_last_forward_code >= 200 && s_last_forward_code < 300;
    if (!ok && (wasOk || s_last_forward_code == 0)) {
      webconsole_print(code <= 0 ? String("Breezedude upload failed: no response (") + code + ")"
                                 : String("Breezedude upload failed: HTTP ") + code);
    } else if (ok && s_last_forward_code != 0 && !wasOk) {
      webconsole_print("Breezedude upload working again");
    }
    s_last_forward_code = code;
    s_last_forward_ms = millis();
    http.end();
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

String getInternetConnectionStatus() { return s_internet_status; }

static void update_internet_status() {
  // A full HTTP request: keep it rare while the uplink works, frequent only
  // while it fails so the watchdog below still reacts within its window.
  const uint32_t interval_ms = (s_internet_status == "ok")
                                   ? (uint32_t)CONFIG_BDGS_INTERNET_CHECK_S * 1000UL
                                   : 15000UL;
  if (s_internet_last_check_ms != 0 && (millis() - s_internet_last_check_ms) <= interval_ms) return;
  s_internet_last_check_ms = millis();

  if (!bd_net_sta_connected()) {
    s_internet_status = "not avaliable";
    return;
  }

  HTTPClient http;
  // Same modem-sleep latency as the uploads; a short timeout reads as
  // "no internet" and feeds the reboot watchdog below.
  http.setTimeout(5000);
  http.begin("http://fanet.breezedude.de/");
  int code = http.GET();
  http.end();

  if (code > 0) {
    s_internet_status = "ok";
    s_internet_last_ok_ms = millis();
    s_internet_ever_connected = true;
    return;
  }

  s_internet_status = "not avaliable";
  // Watchdog: if WiFi is up but the internet has been gone for >5 min after
  // having worked before, the upstream router likely lost its uplink without
  // dropping WiFi - reboot to recover.
  if (s_internet_ever_connected && (millis() - s_internet_last_ok_ms) > INTERNET_WATCHDOG_MS) {
    ESP_LOGE(TAG, "internet lost >5min while WiFi connected - rebooting");
    webconsole_print("Internet lost for 5 min while WiFi is up - rebooting");
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
  }
}

// --- state ------------------------------------------------------------------
bool bd_net_sta_connected() {
  if (!s_sta_netif) return false;
  esp_netif_ip_info_t ip = {};
  return esp_netif_get_ip_info(s_sta_netif, &ip) == ESP_OK && ip.ip.addr != 0;
}

String bd_net_sta_ip() {
  esp_netif_ip_info_t ip = {};
  if (s_sta_netif) esp_netif_get_ip_info(s_sta_netif, &ip);
  char buf[16];
  snprintf(buf, sizeof(buf), IPSTR, IP2STR(&ip.ip));
  return String(buf);
}

String bd_net_ap_ip() {
  esp_netif_ip_info_t ip = {};
  if (s_ap_netif) esp_netif_get_ip_info(s_ap_netif, &ip);
  char buf[16];
  snprintf(buf, sizeof(buf), IPSTR, IP2STR(&ip.ip));
  return String(buf);
}

bool bd_net_ap_active() { return s_ap_active; }

int8_t bd_net_sta_rssi() {
  wifi_ap_record_t ap = {};
  if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return 0;
  return ap.rssi;
}

void bd_net_request_sta_reconnect() {
  forceReconnectSTA = true;
  s_connect_errors = 0;
  if (s_net_task) xTaskNotifyGive(s_net_task);
}

void bd_net_request_ap_restart() {
  restartAP = true;
  if (s_net_task) xTaskNotifyGive(s_net_task);
}

// --- NTP --------------------------------------------------------------------
// The FLARM/ADS-L windows need the UTC second to some tens of milliseconds.
// NTP over WiFi gets that, but between syncs the clock runs on its own - in
// light sleep on the internal RC oscillator (no 32 kHz crystal on these
// boards), which can be off by tens to hundreds of ppm. Once an hour that
// could add up to more than the 60 ms guard of the windows, so it syncs every
// five minutes and records how far each sync had to move the clock.
//
// A client of our own instead of lwIP's, which takes the server's time without
// the way back: with WiFi modem sleep the access point holds an answer until
// the station next wakes. Switching power save off for the request did not
// help reliably - lwIP waits 0 to 5 s at random before it sends one, so every
// fifth went out after power save was back on and set the clock up to 1.2 s
// wrong - and switching it off has cut the station off the network before.
//
// So: several requests in a row, each with the time it took, and the answer
// with the shortest way counts. Half of its delay is the largest error it can
// have. In modem sleep an answer arrives when the station wakes for a beacon
// (every 100 or 200 ms, by the access point's DTIM period); pause plus delay of
// one request is that rhythm, so the next one is timed to go out shortly before
// the station wakes again.
//
// Between syncs the clock is corrected for its own drift. It drifts while the
// chip is in light sleep, where time is counted on the internal RC oscillator:
// 220-340 ppm slow (Prutting1 outdoors at 0 C), against 0-60 ppm awake. So
// the drift is measured per time slept - a station that stays awake for a
// while (web UI open, sensor update) would otherwise be corrected for sleep it
// did not get. Each sync measures it since the one before, an average of
// these is applied in small steps (net task, every few seconds), and a sync
// only has to remove what is left. Where that is still a lot - the temperature
// changes - the next sync comes sooner.
#define NTP_INTERVAL_MS (5UL * 60UL * 1000UL)
#define NTP_SHORT_INTERVAL_MS (150UL * 1000UL)  // after a large correction
#define NTP_LARGE_CORRECTION_US 40000
#define NTP_RETRY_MS 30000UL          // no usable answer
// Drift estimate: measured over at least this much sleep, a new value weighs
// this much (two syncs of a few ms error each make 300 s noisy), and beyond the
// limit it is not believed.
#define NTP_DRIFT_MIN_SLEEP_US (120LL * 1000000LL)
#define NTP_DRIFT_WEIGHT 0.3f
#define NTP_DRIFT_LIMIT_PPM 2000.0f
#define NTP_REQUESTS 8                // at most, in one go
#define NTP_ANSWER_TIMEOUT_MS 400
#define NTP_GOOD_DELAY_US 30000       // good enough to stop asking
#define NTP_MAX_DELAY_US 200000       // worse than this does not move the clock
// ... unless the clock has run on its own for so long that it is likely to be
// further off than the answer: an answer is wrong by half its delay at most,
// the clock by about 300 ppm of the time since it was set (light sleep).
#define NTP_DRIFT_PPM 300
#define NTP_ADDRESS_MAX_AGE_MS (60UL * 60UL * 1000UL)
#define NTP_EPOCH_OFFSET 2208988800UL  // 1900 to 1970

static bool s_ntp_wanted = false;  // an address was obtained
static bool s_ntp_set = false;     // the clock was set since boot
static uint32_t s_ntp_next_ms = 0;

static int64_t s_ntp_prev_us = 0;       // UTC at the previous sync, us
static int64_t s_ntp_prev_mono_us = 0;  // esp_timer_get_time() then
static int64_t s_ntp_prev_slept_us = 0; // bd_power_slept_us() then
static bool s_ntp_large = false;        // the last sync moved the clock a lot

// Net task only.
static bool s_drift_valid = false;
static float s_drift_ppm = 0;           // of the time slept; positive: the clock runs slow
static int64_t s_drift_applied_us = 0;  // moved since the last sync
static BdNtpStats s_ntp = {};
static portMUX_TYPE s_ntp_mux = portMUX_INITIALIZER_UNLOCKED;

static int64_t ntp_to_us(const uint8_t* p) {
  const uint32_t sec = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
  const uint32_t frac = ((uint32_t)p[4] << 24) | ((uint32_t)p[5] << 16) | ((uint32_t)p[6] << 8) | p[7];
  // The 32 bit seconds start over in 2036; anything before 2020 is after that.
  int64_t unixSec = (int64_t)sec - NTP_EPOCH_OFFSET;
  if (unixSec < 1577836800LL) unixSec += 4294967296LL;
  return unixSec * 1000000LL + (int64_t)(((uint64_t)frac * 1000000ULL) >> 32);
}

// One request. On success *offsetUs is UTC minus esp_timer_get_time() and
// *delayUs the time spent on the network, both ways.
static bool ntp_ask(int sock, const struct sockaddr_in* server, int64_t* offsetUs, int64_t* delayUs) {
  uint8_t packet[48] = {};
  packet[0] = 0x23;  // version 4, client
  // The server returns this field; a random value ties the answer to the request.
  uint32_t token[2] = {esp_random(), esp_random()};
  memcpy(&packet[40], token, sizeof(token));

  const int64_t sent = esp_timer_get_time();
  if (sendto(sock, packet, sizeof(packet), 0, (const struct sockaddr*)server, sizeof(*server)) != (int)sizeof(packet)) {
    return false;
  }
  for (;;) {
    uint8_t answer[68];
    const int n = recv(sock, answer, sizeof(answer), 0);
    const int64_t received = esp_timer_get_time();
    if (n < 0) return false;
    if (n >= 48 && memcmp(&answer[24], token, sizeof(token)) == 0) {
      const uint8_t leap = answer[0] >> 6, mode = answer[0] & 7, stratum = answer[1];
      if (mode != 4 || leap == 3 || stratum == 0 || stratum > 15) return false;
      const int64_t serverIn = ntp_to_us(&answer[32]);
      const int64_t serverOut = ntp_to_us(&answer[40]);
      *delayUs = (received - sent) - (serverOut - serverIn);
      if (*delayUs < 0) *delayUs = 0;
      *offsetUs = (serverIn + serverOut) / 2 - (sent + received) / 2;
      return true;
    }
    // A late answer to the request before.
    if (received - sent > NTP_ANSWER_TIMEOUT_MS * 1000LL) return false;
  }
}

static void ntp_set_clock(int64_t offsetUs, int64_t delayUs, int answers) {
  struct timeval tv = {};
  gettimeofday(&tv, nullptr);
  const int64_t mono = esp_timer_get_time();
  const int64_t shown = (int64_t)tv.tv_sec * 1000000LL + tv.tv_usec;  // the clock just before
  const int64_t utc = mono + offsetUs;
  tv.tv_sec = (time_t)(utc / 1000000LL);
  tv.tv_usec = (suseconds_t)(utc % 1000000LL);
  settimeofday(&tv, nullptr);

  // The drift since the previous sync, without the corrections in between:
  // UTC then plus the timer's progress is what an uncorrected clock would show.
  float drift = 0;
  bool driftMeasured = false;
  const int64_t elapsed = mono - s_ntp_prev_mono_us;
  const int64_t sleptNow = bd_power_slept_us();
  const int64_t slept = sleptNow - s_ntp_prev_slept_us;
  if (s_ntp_prev_us && elapsed > 0) {
    const int64_t off = utc - (s_ntp_prev_us + elapsed);
    drift = (float)off * 1e6f / (float)elapsed;
    driftMeasured = true;
    if (slept >= NTP_DRIFT_MIN_SLEEP_US) {
      const float perSleep = (float)off * 1e6f / (float)slept;
      if (perSleep > -NTP_DRIFT_LIMIT_PPM && perSleep < NTP_DRIFT_LIMIT_PPM) {
        s_drift_ppm = s_drift_valid ? s_drift_ppm + NTP_DRIFT_WEIGHT * (perSleep - s_drift_ppm) : perSleep;
        s_drift_valid = true;
      }
    }
  }
  s_drift_applied_us = 0;

  // What this sync changed: the error left after the drift correction.
  const int64_t correction = utc - shown;
  s_ntp_large = correction > NTP_LARGE_CORRECTION_US || correction < -NTP_LARGE_CORRECTION_US;
  portENTER_CRITICAL(&s_ntp_mux);
  if (s_ntp_prev_us) {
    s_ntp.lastCorrectionMs = (int32_t)(correction / 1000);
    s_ntp.lastIntervalS = (uint32_t)(elapsed / 1000000);
    if (driftMeasured) s_ntp.lastDriftPpm = (int32_t)lroundf(drift);
    const int32_t absMs = s_ntp.lastCorrectionMs < 0 ? -s_ntp.lastCorrectionMs : s_ntp.lastCorrectionMs;
    if (absMs > s_ntp.maxCorrectionMs) s_ntp.maxCorrectionMs = absMs;
    s_ntp.measured++;
  }
  s_ntp.compPpm = s_drift_valid ? (int32_t)lroundf(s_drift_ppm) : 0;
  s_ntp_prev_us = utc;
  s_ntp_prev_mono_us = mono;
  s_ntp_prev_slept_us = sleptNow;
  s_ntp.syncs++;
  s_ntp.lastSync = (uint32_t)tv.tv_sec;
  s_ntp.lastDelayMs = (uint32_t)(delayUs / 1000);
  if (s_ntp.lastDelayMs > s_ntp.maxDelayMs) s_ntp.maxDelayMs = s_ntp.lastDelayMs;
  s_ntp.lastAnswers = (uint32_t)answers;
  portEXIT_CRITICAL(&s_ntp_mux);
  if (!s_ntp_set) ESP_LOGI(TAG, "clock set by %s, delay %u ms", ntpServer, (unsigned)(delayUs / 1000));
  s_ntp_set = true;
}

// Net task. Blocks for a second or two; gives up when another task hands over
// a call (a sensor waits for the answer to its update announcement).
static bool ntp_sync() {
  // The name lookup can take seconds, so the address is kept for an hour or
  // until it does not answer.
  static struct sockaddr_in server = {};
  static uint32_t serverSinceMs = 0;
  if (!server.sin_port || millis() - serverSinceMs >= NTP_ADDRESS_MAX_AGE_MS) {
    struct addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo* found = nullptr;
    if (getaddrinfo(ntpServer, "123", &hints, &found) != 0 || !found) return false;
    server = *(const struct sockaddr_in*)found->ai_addr;
    freeaddrinfo(found);
    serverSinceMs = millis();
  }

  const int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (sock < 0) return false;
  struct timeval timeout = {};
  timeout.tv_usec = NTP_ANSWER_TIMEOUT_MS * 1000;
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  // Only answers from the server asked.
  connect(sock, (const struct sockaddr*)&server, sizeof(server));

  bd_net_bulk_transfer(true);
  int64_t bestOffset = 0, bestDelay = INT64_MAX;
  int answers = 0, missed = 0;
  int64_t pauseUs = 20000;
  int64_t aimUs = 70000;  // how long before the next wake-up to ask
  bool interrupted = false;
  for (int i = 0; i < NTP_REQUESTS && missed < 3; i++) {
    if (handed_over_call_waiting() || ota_gs_busy()) {
      interrupted = true;
      break;
    }
    int64_t offset, delayUs;
    if (ntp_ask(sock, &server, &offset, &delayUs)) {
      ESP_LOGD(TAG, "ntp answer after %u us, pause before %u us", (unsigned)delayUs, (unsigned)pauseUs);
      answers++;
      missed = 0;
      if (delayUs < bestDelay) {
        bestDelay = delayUs;
        bestOffset = offset;
      }
      if (bestDelay <= NTP_GOOD_DELAY_US) break;
      pauseUs += delayUs - aimUs;
      while (pauseUs < 5000) pauseUs += 102400;
      if (pauseUs > 1000000) pauseUs = 20000;
      if (aimUs > 30000) aimUs -= 10000;
      vTaskDelay(pdMS_TO_TICKS((uint32_t)(pauseUs / 1000)));
    } else {
      missed++;
    }
  }
  bd_net_bulk_transfer(false);
  close(sock);

  if (!answers && !interrupted) server.sin_port = 0;  // look the name up again

  // A wrong time is worse than an old one, except when there is none yet or
  // the old one has drifted further than the answer can be wrong.
  int64_t maxDelay = NTP_MAX_DELAY_US;
  if (s_ntp_set) {
    const int64_t driftUs = (esp_timer_get_time() - s_ntp_prev_mono_us) / 1000000LL * NTP_DRIFT_PPM;
    if (2 * driftUs > maxDelay) maxDelay = 2 * driftUs;
  }
  if (!answers || (s_ntp_set && bestDelay > maxDelay)) {
    if (!interrupted) {
      portENTER_CRITICAL(&s_ntp_mux);
      s_ntp.rejected++;
      portEXIT_CRITICAL(&s_ntp_mux);
    }
    return false;
  }
  ntp_set_clock(bestOffset, bestDelay, answers);
  return true;
}

// Net task, while connected.
static void ntp_tick() {
  if (!s_ntp_wanted || ota_gs_busy()) return;
  if ((int32_t)(millis() - s_ntp_next_ms) < 0) return;
  const bool ok = ntp_sync();
  s_ntp_next_ms = millis() + (!ok ? NTP_RETRY_MS : s_ntp_large ? NTP_SHORT_INTERVAL_MS : NTP_INTERVAL_MS);
}

// Net task, every pass, online or not: moves the clock by the drift expected
// for the sleep since the last sync, in steps of a millisecond or more.
static void ntp_compensate() {
  if (!s_ntp_set || !s_drift_valid) return;
  const int64_t due = (int64_t)((float)(bd_power_slept_us() - s_ntp_prev_slept_us) * s_drift_ppm / 1e6f);
  const int64_t step = due - s_drift_applied_us;
  if (step > -1000 && step < 1000) return;
  struct timeval tv = {};
  gettimeofday(&tv, nullptr);
  const int64_t now = (int64_t)tv.tv_sec * 1000000LL + tv.tv_usec + step;
  tv.tv_sec = (time_t)(now / 1000000LL);
  tv.tv_usec = (suseconds_t)(now % 1000000LL);
  settimeofday(&tv, nullptr);
  s_drift_applied_us = due;
}

void bd_net_ntp_stats(BdNtpStats* out) {
  if (!out) return;
  portENTER_CRITICAL(&s_ntp_mux);
  *out = s_ntp;
  portEXIT_CRITICAL(&s_ntp_mux);
  out->intervalS = NTP_INTERVAL_MS / 1000;
}

static void start_ntp() {
  if (s_ntp_wanted) return;
  s_ntp_next_ms = millis();
  s_ntp_wanted = true;
}

// --- scan -------------------------------------------------------------------
// The scan runs in the net task, never in the web server's handler: there it
// cannot collide with the task's own connect attempts. A pending connect
// makes esp_wifi_scan_start() fail or aborts the scan, which is why scanning
// never worked on a station that had no WiFi yet - exactly when it is needed.
#define SCAN_TIMEOUT_MS 15000
#define SCAN_MAX_NETWORKS 20

bool bd_net_scan_busy() { return s_scan_busy || s_scan_requested; }

bool bd_net_scan_start() {
  if (bd_net_scan_busy()) return false;
  s_scan_requested = true;
  if (s_net_task) xTaskNotifyGive(s_net_task);
  return true;
}

static void scan_failed(const char* why) {
  ESP_LOGW(TAG, "scan failed: %s", why);
  bd_ws_broadcast(String("{\"wifi_scan_error\":\"") + why + "\"}");
}

static void run_scan() {
  s_scan_requested = false;
  s_scan_busy = true;
  s_scan_started_ms = millis();

  // Stop a connect attempt in progress; the retry logic resumes after the scan.
  if (!bd_net_sta_connected()) {
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(200));
  }

  wifi_scan_config_t cfg = {};
  cfg.show_hidden = false;
  cfg.scan_type = WIFI_SCAN_TYPE_ACTIVE;
  cfg.scan_time.active.min = 120;
  cfg.scan_time.active.max = 300;

  esp_err_t err = esp_wifi_scan_start(&cfg, false);
  if (err == ESP_ERR_WIFI_STATE) {
    vTaskDelay(pdMS_TO_TICKS(SCAN_SETTLE_MS));
    err = esp_wifi_scan_start(&cfg, false);
  }
  if (err != ESP_OK) {
    s_scan_busy = false;
    scan_failed(esp_err_to_name(err));
  }
}

// Strongest entry per network name; the driver already sorts by signal.
static void publish_scan_results() {
  uint16_t found = 0;
  esp_wifi_scan_get_ap_num(&found);
  if (found > 40) found = 40;

  JsonDocument resp;
  JsonArray arr = resp["wifi_scan"].to<JsonArray>();

  if (found > 0) {
    wifi_ap_record_t* records = (wifi_ap_record_t*)calloc(found, sizeof(wifi_ap_record_t));
    if (records) {
      uint16_t count = found;
      if (esp_wifi_scan_get_ap_records(&count, records) == ESP_OK) {
        for (uint16_t i = 0; i < count && arr.size() < SCAN_MAX_NETWORKS; i++) {
          const char* ssid = (const char*)records[i].ssid;
          if (!*ssid) continue;
          bool seen = false;
          for (uint16_t j = 0; j < i && !seen; j++) {
            seen = strcmp(ssid, (const char*)records[j].ssid) == 0;
          }
          if (seen) continue;
          JsonObject net = arr.add<JsonObject>();
          net["ssid"] = ssid;
          net["rssi"] = records[i].rssi;
          net["open"] = records[i].authmode == WIFI_AUTH_OPEN;
        }
      }
      free(records);
    }
  }
  esp_wifi_clear_ap_list();

  String out;
  serializeJson(resp, out);
  bd_ws_broadcast(out);
  ESP_LOGI(TAG, "scan done, %u networks", (unsigned)arr.size());
}

// --- events -----------------------------------------------------------------
static void on_wifi_event(void*, esp_event_base_t base, int32_t id, void* data) {
  if (base == WIFI_EVENT) {
    switch (id) {
      case WIFI_EVENT_STA_DISCONNECTED: {
        auto* ev = (wifi_event_sta_disconnected_t*)data;
        wifiConnected = false;
        s_last_disconnect_auth_fail = ev->reason == WIFI_REASON_AUTH_FAIL ||
                                      ev->reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
                                      ev->reason == WIFI_REASON_HANDSHAKE_TIMEOUT;
        s_last_disconnect_no_ap = ev->reason == WIFI_REASON_NO_AP_FOUND;
        s_last_disconnect_reason = ev->reason;
        s_assoc_since_ms = 0;
        ESP_LOGI(TAG, "STA disconnected, reason %d", ev->reason);
        if (s_net_task) xTaskNotifyGive(s_net_task);
        break;
      }
      case WIFI_EVENT_STA_CONNECTED:
        s_assoc_since_ms = millis() | 1;
        break;
      case WIFI_EVENT_SCAN_DONE: {
        // The connect logic scans too; only our own scan is reported.
        if (!s_scan_busy) {
          esp_wifi_clear_ap_list();
          break;
        }
        auto* ev = (wifi_event_sta_scan_done_t*)data;
        if (ev->status == 0) {
          publish_scan_results();
        } else {
          esp_wifi_clear_ap_list();
          scan_failed("scan aborted");
        }
        s_scan_busy = false;
        if (s_net_task) xTaskNotifyGive(s_net_task);
        break;
      }
      case WIFI_EVENT_AP_STACONNECTED:
        ESP_LOGI(TAG, "client joined the AP");
        break;
      default:
        break;
    }
    return;
  }

  if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    wifiConnected = true;
    s_connect_errors = 0;
    s_assoc_since_ms = 0;
    s_had_ip_since_boot = true;
    bd_diag_note_wifi_reconnect();
    String ip = bd_net_sta_ip();
    ESP_LOGI(TAG, "STA got IP %s", ip.c_str());
    Serial.println("GS_IP:" + ip);

    String msg = "Connected to WiFi, IP: " + ip;
    webconsole_print(msg);

    JsonDocument doc;
    doc["msg"] = msg;
    doc["sta_status"] = "connected";
    doc["sta_ip"] = ip;
    String out;
    serializeJson(doc, out);
    bd_ws_broadcast(out);

    start_ntp();
    configureTimeZoneFromLocation();
    force_update_check = true;
    if (s_net_task) xTaskNotifyGive(s_net_task);
  }
}

// --- AP / STA configuration -------------------------------------------------
static void apply_ap_config() {
  wifi_config_t cfg = {};
  strncpy((char*)cfg.ap.ssid, settings.ap_ssid, sizeof(cfg.ap.ssid));
  cfg.ap.ssid_len = strlen(settings.ap_ssid);
  strncpy((char*)cfg.ap.password, settings.ap_password, sizeof(cfg.ap.password));
  cfg.ap.channel = 1;
  cfg.ap.max_connection = 4;
  cfg.ap.authmode = strlen(settings.ap_password) >= 8 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
  cfg.ap.beacon_interval = 100;
  esp_wifi_set_config(WIFI_IF_AP, &cfg);
}

static void apply_sta_config() {
  wifi_config_t cfg = {};
  strncpy((char*)cfg.sta.ssid, settings.wifi_ssid, sizeof(cfg.sta.ssid));
  strncpy((char*)cfg.sta.password, settings.wifi_password, sizeof(cfg.sta.password));
  cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
  cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
  // DTIM-based modem sleep: this is what keeps the station reachable while the
  // CPU is in light sleep.
  cfg.sta.listen_interval = CONFIG_BDGS_WIFI_LISTEN_INTERVAL;
  // With several APs of the same name (mesh, repeater) take the strongest, and
  // try each one twice before moving on.
  cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
  cfg.sta.failure_retry_cnt = 2;
  esp_wifi_set_config(WIFI_IF_STA, &cfg);
}

static void set_mode(wifi_mode_t mode) {
  wifi_mode_t current = WIFI_MODE_NULL;
  esp_wifi_get_mode(&current);
  if (current == mode) return;
  ESP_LOGI(TAG, "wifi mode -> %d", mode);
  esp_wifi_set_mode(mode);
}

// --- captive portal DNS -----------------------------------------------------
// Answers every A query with the AP address so phones pop the config page.
// Runs as a receive callback in the lwIP thread: a task of its own would be a
// stack held for a handful of packets right after the AP opens.
static void dns_recv(void*, struct udp_pcb* pcb, struct pbuf* p, const ip_addr_t* addr, u16_t port) {
  const size_t len = p->tot_len;
  uint8_t head[12];
  // header + shortest possible question; responses are not ours to answer
  if (s_ap_active && len >= 12 + 5 && len <= 240 && pbuf_copy_partial(p, head, sizeof(head), 0) == sizeof(head) &&
      (head[2] & 0x80) == 0) {
    // Walk the single question to find where it ends.
    size_t pos = 12;
    while (pos < len) {
      const uint8_t label = pbuf_get_at(p, (u16_t)pos);
      if (label == 0) break;
      pos += label + 1u;
    }
    pos += 5;  // null label + qtype + qclass

    esp_netif_ip_info_t ip = {};
    if (s_ap_netif) esp_netif_get_ip_info(s_ap_netif, &ip);
    struct pbuf* reply = (pos <= len && ip.ip.addr != 0) ? pbuf_alloc(PBUF_TRANSPORT, (u16_t)(pos + 16), PBUF_RAM) : nullptr;
    if (reply) {
      uint8_t* packet = (uint8_t*)reply->payload;
      pbuf_copy_partial(p, packet, (u16_t)pos, 0);
      packet[2] = 0x81;  // response, recursion desired
      packet[3] = 0x80;  // recursion available, no error
      packet[6] = 0x00;
      packet[7] = 0x01;  // one answer
      packet[8] = packet[9] = packet[10] = packet[11] = 0;

      uint8_t* answer = &packet[pos];
      answer[0] = 0xC0;  // pointer to the question's name
      answer[1] = 0x0C;
      answer[2] = 0x00;
      answer[3] = 0x01;  // type A
      answer[4] = 0x00;
      answer[5] = 0x01;  // class IN
      answer[6] = answer[7] = 0x00;
      answer[8] = 0x00;
      answer[9] = 0x3C;  // TTL 60 s
      answer[10] = 0x00;
      answer[11] = 0x04;  // 4 byte address
      memcpy(&answer[12], &ip.ip.addr, 4);

      udp_sendto(pcb, reply, addr, port);
      pbuf_free(reply);
    }
  }
  pbuf_free(p);
}

// lwIP thread.
static void dns_start(void*) {
  struct udp_pcb* pcb = udp_new_ip_type(IPADDR_TYPE_V4);
  if (!pcb || udp_bind(pcb, IP4_ADDR_ANY, 53) != ERR_OK) {
    ESP_LOGE(TAG, "DNS responder could not be set up");
    if (pcb) udp_remove(pcb);
    return;
  }
  udp_recv(pcb, dns_recv, nullptr);
}

// --- blocking connect for serial provisioning -------------------------------
String bd_net_connect_blocking(const char* ssid, const char* pass) {
  const int MAX_ATTEMPTS = 3;
  const uint32_t TIMEOUT_MS = 10000;

  s_blocking_connect = true;
  settings_lock();
  strncpy(settings.wifi_ssid, ssid ? ssid : "", sizeof(settings.wifi_ssid) - 1);
  strncpy(settings.wifi_password, pass ? pass : "", sizeof(settings.wifi_password) - 1);
  settings_unlock();

  set_mode(WIFI_MODE_APSTA);
  apply_sta_config();

  for (int attempt = 1; attempt <= MAX_ATTEMPTS; attempt++) {
    ESP_LOGI(TAG, "WiFi connect attempt %d/%d to SSID %s", attempt, MAX_ATTEMPTS, ssid);
    s_last_disconnect_auth_fail = false;
    s_last_disconnect_no_ap = false;
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_wifi_connect();

    uint32_t start = millis();
    while (millis() - start < TIMEOUT_MS) {
      if (bd_net_sta_connected()) {
        s_blocking_connect = false;
        return String();
      }
      if (s_last_disconnect_no_ap) {
        s_blocking_connect = false;
        return String("ssid_not_found");
      }
      vTaskDelay(pdMS_TO_TICKS(100));
    }

    if (s_last_disconnect_auth_fail && attempt == MAX_ATTEMPTS) {
      s_blocking_connect = false;
      return String("auth_failed");
    }
  }

  s_blocking_connect = false;
  return String("timeout");
}

// --- SoftAP policy ----------------------------------------------------------
// Three modes, picked in the web UI:
//   keepAP     AP always on (mains powered stations).
//   apAutoOff  AP only on demand: opened at boot (not on a deep-sleep wake) and
//              by the user button, closed after CONFIG_BDGS_AP_IDLE_OFF_MIN
//              minutes without a client. Losing the uplink does NOT reopen it -
//              on a solar station a dead router must not turn into a SoftAP that
//              drains the battery for days.
//   neither    AP as fallback whenever the uplink is down (Arduino behaviour).
static bool s_ap_window_open = false;
static uint32_t s_ap_last_client_ms = 0;

static int ap_client_count() {
  if (!s_ap_active) return 0;
  wifi_sta_list_t list = {};
  if (esp_wifi_ap_get_sta_list(&list) != ESP_OK) return 0;
  return list.num;
}

static bool ap_wanted(bool staConnected) {
  if (settings.keepAP) return true;
  if (!settings.apAutoOff) return !staConnected;

  if (!s_ap_window_open) return false;
  if (ap_client_count() > 0) {
    s_ap_last_client_ms = millis();
    return true;
  }
  const uint32_t idle_ms = (uint32_t)CONFIG_BDGS_AP_IDLE_OFF_MIN * 60000UL;
  if (millis() - s_ap_last_client_ms >= idle_ms) {
    s_ap_window_open = false;
    webconsole_print(String("AP off after ") + CONFIG_BDGS_AP_IDLE_OFF_MIN +
                     " min without clients - reboot or press the button to enable it");
    return false;
  }
  return true;
}

void bd_net_ap_activate(const char* reason) {
  s_ap_window_open = true;
  s_ap_last_client_ms = millis();
  if (settings.apAutoOff && !settings.keepAP) {
    webconsole_print(String("AP enabled (") + reason + "), turns off after " +
                     CONFIG_BDGS_AP_IDLE_OFF_MIN + " min without clients");
  }
  if (s_net_task) xTaskNotifyGive(s_net_task);
}

void bd_net_reevaluate() {
  if (s_net_task) xTaskNotifyGive(s_net_task);
}

void bd_net_bulk_transfer(bool active) {
  static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
  // Called from the net, radio and web server tasks.
  bool changed = false;
  portENTER_CRITICAL(&mux);
  if (active) {
    changed = s_bulk_transfers++ == 0;
  } else if (s_bulk_transfers > 0) {
    changed = --s_bulk_transfers == 0;
  }
  portEXIT_CRITICAL(&mux);
  if (!changed) return;
  // No light sleep during a transfer either: the wake-up latency adds to
  // every exchange.
  if (active) bd_power_hold_awake(true);
  apply_power_save();
  if (!active) bd_power_hold_awake(false);
}

// Stop and start the driver: clears whatever state a failed association left
// behind, short of a reboot. The configuration lives in RAM and survives, but
// is applied again to be sure.
static void restart_wifi_driver() {
  s_driver_restarts++;
  s_assoc_since_ms = 0;
  esp_wifi_stop();
  vTaskDelay(pdMS_TO_TICKS(300));
  if (s_ap_active) apply_ap_config();
  apply_sta_config();
  esp_wifi_start();
  apply_driver_tuning();
}

// Returns true when it acted and the normal connect attempt should wait.
static bool recover_offline_sta(uint32_t now) {
  const uint32_t offline_ms = ms_since(now, s_offline_since_ms);
  if (offline_ms / 1000 > s_offline_max_s) s_offline_max_s = offline_ms / 1000;

  // Somebody is on the SoftAP, most likely fixing the WiFi settings: restarting
  // the driver or the station would throw them out.
  if (ap_client_count() > 0) return false;

  const uint32_t assoc = s_assoc_since_ms;
  if (assoc && ms_since(now, assoc) >= WIFI_NO_IP_TIMEOUT_MS) {
    s_assoc_since_ms = 0;
    webconsole_print("WiFi associated but no address after 30 s - reconnecting");
    esp_wifi_disconnect();
    forceReconnectSTA = true;
    return true;
  }

  if (offline_ms >= WIFI_REBOOT_AFTER_MS && s_had_ip_since_boot && !ota_gs_busy()) {
    ESP_LOGE(TAG, "WiFi offline for 30 min - rebooting");
    webconsole_print("WiFi offline for 30 min - rebooting");
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
  }

  const uint32_t since = s_last_driver_restart_ms ? s_last_driver_restart_ms : s_offline_since_ms;
  if (ms_since(now, since) >= WIFI_DRIVER_RESTART_MS) {
    s_last_driver_restart_ms = now | 1;
    webconsole_print("WiFi offline for 10 min - restarting the WiFi driver");
    restart_wifi_driver();
    forceReconnectSTA = true;
    return true;
  }
  return false;
}

// Pick the power save mode from the signal, with hysteresis.
static void track_link_quality() {
  const int rssi = bd_net_sta_rssi();
  if (rssi >= 0) return;
  const bool weak = s_weak_link ? rssi < WIFI_GOOD_RSSI : rssi <= WIFI_WEAK_RSSI;
  if (weak == s_weak_link) return;
  s_weak_link = weak;
  apply_power_save();
  ESP_LOGI(TAG, "WiFi link %s (%d dBm)", weak ? "weak" : "good", rssi);
}

// --- task -------------------------------------------------------------------
static void net_tick() {
  const bool connected = bd_net_sta_connected();
  const bool apWanted = ap_wanted(connected);

  if (restartAP) {
    restartAP = false;
    s_ap_active = false;
    set_mode(WIFI_MODE_STA);
    vTaskDelay(pdMS_TO_TICKS(100));
  }

  if (apWanted) {
    set_mode(WIFI_MODE_APSTA);
    if (!s_ap_active) {
      apply_ap_config();
      s_ap_active = true;
      ESP_LOGI(TAG, "AP started: %s at %s", settings.ap_ssid, bd_net_ap_ip().c_str());
      webconsole_print(String("AP active: ") + settings.ap_ssid + " (" + bd_net_ap_ip() + ")");
    }
  } else if (s_ap_active) {
    s_ap_active = false;
    set_mode(WIFI_MODE_STA);
  }

  if (s_blocking_connect) return;

  if (s_scan_requested && !s_scan_busy) run_scan();
  if (s_scan_busy) {
    if (millis() - s_scan_started_ms < SCAN_TIMEOUT_MS) return;
    esp_wifi_scan_stop();
    s_scan_busy = false;
    scan_failed("timeout");
  }

  if (!connected && !otaUploadInProgress) {
    wifiConnected = false;
    if (strlen(settings.wifi_ssid) == 0) {
      s_offline_since_ms = 0;
      return;
    }

    const uint32_t now = millis();
    if (!s_offline_since_ms) {
      s_offline_since_ms = now | 1;
      s_last_driver_restart_ms = 0;
      if (s_had_ip_since_boot) {
        webconsole_print(String("WiFi connection lost (reason ") + (int)s_last_disconnect_reason + ")");
      }
    }
    if (recover_offline_sta(now)) return;

    // After 3 quick retries back off to one attempt per minute, but never stop:
    // a brief router restart must not require a manual reboot of the station.
    const uint32_t interval = s_connect_errors < 3 ? WIFI_RETRY_FAST_MS : WIFI_RETRY_SLOW_MS;
    if (forceReconnectSTA || s_last_attempt_ms == 0 ||
        (millis() - s_last_attempt_ms) >= interval) {
      s_last_attempt_ms = millis();
      s_connect_attempts++;
      if (s_connect_errors < 3) s_connect_errors++;
      forceReconnectSTA = false;
      ESP_LOGI(TAG, "connecting to SSID %s", settings.wifi_ssid);
      apply_sta_config();
      esp_wifi_connect();
    }
    return;
  }

  if (connected && !otaUploadInProgress) {
    if (!wifiConnected) wifiConnected = true;
    s_offline_since_ms = 0;
    track_link_quality();
    ntp_tick();
    // Both are HTTP requests of seconds; a running sensor update needs the
    // net task for its own calls and gets it first.
    if (!ota_gs_busy()) {
      update_internet_status();
      bd_fwupdate_check(false);
    }
  }
}

// --- calls handed over by other tasks ---------------------------------------
enum : uint8_t { CALL_IDLE, CALL_QUEUED, CALL_RUNNING };
static portMUX_TYPE s_call_mux = portMUX_INITIALIZER_UNLOCKED;
static void (*s_call_fn)(void*) = nullptr;
static void* s_call_arg = nullptr;
static uint8_t s_call_state = CALL_IDLE;
static SemaphoreHandle_t s_call_done = nullptr;     // binary: the call returned
static SemaphoreHandle_t s_call_callers = nullptr;  // one caller at a time

bool bd_net_call(void (*fn)(void*), void* arg, uint32_t startTimeoutMs) {
  if (!s_net_task || !s_call_done || !s_call_callers) return false;
  if (xTaskGetCurrentTaskHandle() == s_net_task) {
    fn(arg);
    return true;
  }
  xSemaphoreTake(s_call_callers, portMAX_DELAY);
  // These calls are waited for with the radio not receiving: wake for every
  // beacon while one is queued or running, the idle setting costs up to a
  // second per exchange. It also speeds up an upload the net task may be in
  // the middle of.
  bd_net_bulk_transfer(true);
  portENTER_CRITICAL(&s_call_mux);
  s_call_fn = fn;
  s_call_arg = arg;
  s_call_state = CALL_QUEUED;
  portEXIT_CRITICAL(&s_call_mux);
  xTaskNotifyGive(s_net_task);

  bool ran = true;
  if (xSemaphoreTake(s_call_done, pdMS_TO_TICKS(startTimeoutMs)) != pdTRUE) {
    // Not answered in time: take it back unless it is running by now.
    portENTER_CRITICAL(&s_call_mux);
    const bool withdrawn = s_call_state == CALL_QUEUED;
    if (withdrawn) s_call_state = CALL_IDLE;
    portEXIT_CRITICAL(&s_call_mux);
    if (withdrawn) {
      ran = false;
    } else {
      xSemaphoreTake(s_call_done, portMAX_DELAY);
    }
  }
  bd_net_bulk_transfer(false);
  xSemaphoreGive(s_call_callers);
  return ran;
}

static bool handed_over_call_waiting() { return s_call_state == CALL_QUEUED; }

// Net task, between its own jobs.
static void run_handed_over_call() {
  portENTER_CRITICAL(&s_call_mux);
  const bool queued = s_call_state == CALL_QUEUED;
  void (*fn)(void*) = s_call_fn;
  void* arg = s_call_arg;
  if (queued) s_call_state = CALL_RUNNING;
  portEXIT_CRITICAL(&s_call_mux);
  if (!queued) return;
  fn(arg);
  portENTER_CRITICAL(&s_call_mux);
  s_call_state = CALL_IDLE;
  portEXIT_CRITICAL(&s_call_mux);
  xSemaphoreGive(s_call_done);
}

static void net_task(void*) {
  // Give the radio and the web server a moment before the first connect attempt
  // so a failing AP cannot delay the UI coming up.
  vTaskDelay(pdMS_TO_TICKS(500));

  uint32_t lastTickMs = 0;
  bool tickNow = true;
  for (;;) {
    run_handed_over_call();
    ntp_compensate();

    // The ceiling only paces the reconnect logic, so it is short while
    // disconnected and relaxed once online.
    const uint32_t ceilingMs = bd_net_sta_connected() ? 5000 : 1000;
    if (tickNow || millis() - lastTickMs >= ceilingMs) {
      lastTickMs = millis();
      net_tick();
      run_handed_over_call();
      process_forward_queue();
      run_handed_over_call();
      // A report (TLS, seconds) would hold up the next call of a running
      // sensor update; it is due again at the next tick.
      if (!ota_gs_busy()) bd_diag_tick();
      run_handed_over_call();
      ota_gs_preload_tick();
      run_handed_over_call();
    }

    // While someone has the web UI open, wake for every beacon and stay out of
    // light sleep, like during a transfer: with the idle setting an answer can
    // take over a second and live data arrives in bursts.
    static bool uiOpen = false;
    const bool uiNow = bd_ws_out_stats().clients > 0;
    if (uiNow != uiOpen) {
      uiOpen = uiNow;
      bd_net_bulk_transfer(uiNow);
    }

    // The OGN uplink: connect, log in, read what the server sends, status
    // beacon. Twice a second while it is on.
    uint32_t waitMs = ceilingMs;
    if (settings.sendAPRS && !otaUploadInProgress) {
      aprs_lock();
      aprs.run(bd_net_sta_connected());
      aprs_unlock();
      waitMs = 500;
    }

    // Work arrives as a notification.
    const uint32_t sinceTickMs = millis() - lastTickMs;
    const uint32_t untilTickMs = sinceTickMs < ceilingMs ? ceilingMs - sinceTickMs : 0;
    tickNow = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(waitMs < untilTickMs ? waitMs : untilTickMs)) > 0;
  }
}

void bd_net_start() {
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  s_sta_netif = esp_netif_create_default_wifi_sta();
  s_ap_netif = esp_netif_create_default_wifi_ap();

  esp_netif_set_hostname(s_sta_netif, settings.deviceName);

  wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&init));
  ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

  ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &on_wifi_event,
                                                      nullptr, nullptr));
  ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &on_wifi_event,
                                                      nullptr, nullptr));

  // A deep-sleep wake is the station's own schedule, not a user asking for the
  // AP; only real boots (power-on, reset, brown-out, software restart) open the
  // on-demand window.
  if (esp_reset_reason() != ESP_RST_DEEPSLEEP) {
    s_ap_window_open = true;
    s_ap_last_client_ms = millis();
  }

  // Start in the mode the policy asks for, so an auto-off station woken from
  // deep sleep never even beacons.
  const bool apAtStart = settings.keepAP || !settings.apAutoOff || s_ap_window_open;
  ESP_ERROR_CHECK(esp_wifi_set_mode(apAtStart ? WIFI_MODE_APSTA : WIFI_MODE_STA));
  if (apAtStart) apply_ap_config();
  apply_sta_config();
  ESP_ERROR_CHECK(esp_wifi_start());
  s_ap_active = apAtStart;

  // Modem sleep with DTIM wake-ups: the AP buffers traffic while the station
  // sleeps, so the web UI and the APRS connection survive light sleep.
  apply_driver_tuning();

  s_call_done = xSemaphoreCreateBinary();
  s_call_callers = xSemaphoreCreateMutex();
  // Runs the HTTP client paths: forward queue, internet check, update check,
  // manifest JSON, web UI download, the firmware OTA itself and the calls
  // other tasks hand over (bd_net_call).
  xTaskCreate(net_task, "net", 9216, nullptr, 4, &s_net_task);
  tcpip_callback(dns_start, nullptr);
}
