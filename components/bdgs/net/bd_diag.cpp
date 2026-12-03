// Every ten minutes the station reports its state; the first report goes out
// about a minute after the start, once WiFi and the clock are there. One POST,
// 5 s timeout, no retry. Counters are cumulative since the start, the server
// forms the differences. The station list holds what was heard since the last
// report. No SSID, password, IP or other personal data goes into the report.
//
// The answer to a report can carry settings from the device portal (see
// apply_remote_config below), and with the packet history switched on the
// station also uploads every received packet once a minute - time, sender and
// reception, never the content.
//
// Only these requests carry the device key, so only they go over HTTPS,
// with the certificate checked against Let's Encrypt's roots: ISRG Root X1 and,
// as the chain leads there through a cross-signature valid until 2032, also
// ISRG Root X2. A failed HTTPS request skips the report; there is no fallback
// to HTTP. All other requests of the station stay on HTTP.
#include "bd_diag.h"
#include "bd_board.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <math.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "Arduino.h"
#include "bd_console.h"
#include "bd_net.h"
#include "bd_power.h"
#include "bd_radio.h"
#include "bd_repeat.h"
#include "bd_state.h"
#include "bd_web.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "helper.h"
#include "nvs.h"
#include "ota_gs.h"

static const char* TAG = "diag";

static constexpr uint32_t kIntervalS = 600;
static constexpr uint32_t kFirstReportMs = 60 * 1000;
static constexpr uint32_t kRssiSampleMs = 60 * 1000;
static constexpr int kTimeoutMs = 5000;
static constexpr uint32_t kRetryMs = 60000;
static constexpr uint32_t kTlsMinBlock = 18 * 1024;
static constexpr uint32_t kTlsMinFree = 32 * 1024;
static constexpr int kMaxStations = 64;
static const char* kNvsNamespace = "gs_diag";
// Packet history: one upload a minute, of packets that are final (a repeated
// copy can still come in for a minute after the original).
static constexpr uint32_t kPacketIntervalMs = 60 * 1000;
static constexpr uint32_t kPacketFinalMs = 60 * 1000;
static constexpr size_t kPacketBatch = 120;

extern const char isrg_roots_pem[] asm("_binary_isrg_roots_pem_start");

struct StationHeard {
  uint8_t vid;
  uint16_t addr;
  uint16_t packets;
  float rssiSum;
  float snrSum;
};

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static StationHeard s_stations[kMaxStations];
static int s_station_count = 0;
static uint32_t s_weather_rx = 0, s_hwinfo_rx = 0, s_tracking_rx = 0;
static uint32_t s_uploads_ok = 0, s_uploads_failed = 0, s_queue_dropped = 0;
// Why uploads failed: no connection (name lookup, TCP, TLS), sending broke
// off, no answer in time, or an answer that was not a 2xx.
static uint32_t s_upload_no_connect = 0, s_upload_send = 0, s_upload_no_answer = 0, s_upload_status = 0;
static uint32_t s_reconnects = 0;
static bool s_connected_once = false;

static char s_id[13] = {};
static char s_key[65] = {};
static uint32_t s_next_report_ms = kFirstReportMs;
static uint32_t s_last_rssi_sample_ms = 0;
static int32_t s_rssi_sum = 0;
static int s_rssi_min = 0;
static int s_rssi_count = 0;
static bool s_body_logged = false;

static volatile int s_claim_fd = -1;
static uint32_t s_last_ts = 0;
static int s_last_code = 0;
static bool s_accepted = false;
static bool s_rejected = false;

// Settings from the device portal: the revision applied last (kept in NVS) and
// what came of the latest one, both sent back with the next report.
static uint32_t s_cfg_rev = 0;
static char s_cfg_result[96] = "";
static uint32_t s_packets_after = 0;  // packet history: last seq the server took
static uint32_t s_next_packets_ms = kFirstReportMs;

static void to_hex(const uint8_t* data, size_t len, char* out, bool upper) {
  for (size_t i = 0; i < len; i++) snprintf(out + 2 * i, 3, upper ? "%02X" : "%02x", data[i]);
}

void bd_diag_begin() {
  uint8_t mac[6] = {};
  esp_efuse_mac_get_default(mac);
  to_hex(mac, sizeof(mac), s_id, true);

  nvs_handle_t nvs;
  if (nvs_open(kNvsNamespace, NVS_READWRITE, &nvs) != ESP_OK) {
    ESP_LOGE(TAG, "NVS not available, no reports");
    return;
  }
  size_t len = sizeof(s_key);
  if (nvs_get_str(nvs, "key", s_key, &len) != ESP_OK || strlen(s_key) != 64) {
    // Created once, never changed: the server knows the station by it.
    uint8_t raw[32];
    esp_fill_random(raw, sizeof(raw));
    to_hex(raw, sizeof(raw), s_key, false);
    nvs_set_str(nvs, "key", s_key);
    nvs_commit(nvs);
    ESP_LOGW(TAG, "new device key created");
  }
  uint8_t accepted = 0;
  nvs_get_u8(nvs, "accepted", &accepted);
  s_accepted = accepted;
  nvs_get_u32(nvs, "cfg_rev", &s_cfg_rev);
  nvs_close(nvs);
}

String bd_diag_station_id() { return String(s_id); }

void bd_diag_note_packet(uint8_t vid, uint16_t addr, uint8_t type, float rssi, float snr) {
  portENTER_CRITICAL(&s_mux);
  if (type == FANET_PCK_TYPE_WEATHER) s_weather_rx++;
  if (type == FANET_PCK_TYPE_HW_INFO) s_hwinfo_rx++;
  if (type == FANET_PCK_TYPE_TRACKING || type == FANET_PCK_TYPE_GROUND_TRACKING) s_tracking_rx++;
  // Only packets whose address is their sender's, the same set as the packet
  // history. An ACK carries the address of the station it answers: another
  // ground station's hourly OTA "no update" ACK to a wind station would list
  // that wind station as heard, with the other ground station's RSSI and SNR.
  if (!bd_repeat_type_tracked(type)) {
    portEXIT_CRITICAL(&s_mux);
    return;
  }
  StationHeard* s = nullptr;
  for (int i = 0; i < s_station_count && !s; i++) {
    if (s_stations[i].vid == vid && s_stations[i].addr == addr) s = &s_stations[i];
  }
  if (!s && s_station_count < kMaxStations) {
    s = &s_stations[s_station_count++];
    *s = {vid, addr, 0, 0, 0};
  }
  if (s) {
    s->packets++;
    s->rssiSum += rssi;
    s->snrSum += snr;
  }
  portEXIT_CRITICAL(&s_mux);
}

void bd_diag_note_upload(int code) {
  portENTER_CRITICAL(&s_mux);
  if (code >= 200 && code < 300) {
    s_uploads_ok++;
  } else {
    s_uploads_failed++;
    if (code > 0) s_upload_status++;
    else if (code == HTTPC_ERROR_READ_TIMEOUT) s_upload_no_answer++;
    else if (code == HTTPC_ERROR_SEND_PAYLOAD_FAILED) s_upload_send++;
    else s_upload_no_connect++;
  }
  portEXIT_CRITICAL(&s_mux);
}

void bd_diag_note_queue_dropped() {
  portENTER_CRITICAL(&s_mux);
  s_queue_dropped++;
  portEXIT_CRITICAL(&s_mux);
}

void bd_diag_note_wifi_reconnect() {
  portENTER_CRITICAL(&s_mux);
  if (s_connected_once) s_reconnects++;
  s_connected_once = true;
  portEXIT_CRITICAL(&s_mux);
}

static char s_rolled_back[32] = "";

void bd_diag_note_rollback(const char* version) {
  strncpy(s_rolled_back, version ? version : "", sizeof(s_rolled_back) - 1);
}

void bd_diag_request_claim(int sockfd) { s_claim_fd = sockfd; }

BdDiagState bd_diag_state() {
  return {!settings.disableDiagnostics, s_last_ts, s_last_code, s_accepted, s_rejected};
}

static const char* radio_name() {
  switch (lora_module) {
    case RADIO_MODULE_SX1276: return "SX1276";
    case RADIO_MODULE_LLCC68: return "LLCC68";
    case RADIO_MODULE_SX1262: return "SX1262";
    default: return nullptr;
  }
}

static const char* reset_reason_id() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "poweron";
    case ESP_RST_EXT: return "external";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "int_wdt";
    case ESP_RST_TASK_WDT: return "task_wdt";
    case ESP_RST_WDT: return "wdt";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    case ESP_RST_BROWNOUT: return "brownout";
    default: return "unknown";
  }
}

// __DATE__ is "Nov  3 2026".
static String build_date_iso() {
  static const char* months = "JanFebMarAprMayJunJulAugSepOctNovDec";
  const char* date = __DATE__;
  char mon[4] = {date[0], date[1], date[2], 0};
  const char* at = strstr(months, mon);
  const int month = at ? (int)(at - months) / 3 + 1 : 0;
  char out[24];
  snprintf(out, sizeof(out), "%.4s-%02d-%02d", date + 7, month % 100, atoi(date + 4) % 100);
  return String(out);
}

static String build_report() {
  JsonDocument doc;
  settings_lock();
  doc["name"] = settings.deviceName;
  doc["branch"] = settings.updateBranch;
  doc["location"]["lat"] = settings.latitude;
  doc["location"]["lon"] = settings.longitude;
  doc["location"]["alt"] = settings.elevation;
  const bool battery = settings.batteryPowered;
  JsonObject features = doc["features"].to<JsonObject>();
  features["fanet"] = settings.receiveFanet;
  features["flarm"] = settings.receiveFlarm;
  features["adsl"] = settings.receiveAdsl;
  features["aprs"] = settings.sendAPRS;
  features["breezedude"] = settings.sendBreezedude;
  features["lora_ota"] = (bool)BREEZEDUDE_GS_ENABLE_LORA_OTA;
  features["sleep_schedule"] = settings.sleepScheduleEnabled;
  features["night_saving"] = settings.nightSaving;
  features["packet_log"] = settings.packetLog;
  // What the device portal may change, as it is now on the station.
  JsonObject current = doc["settings"].to<JsonObject>();
  current["packetLog"] = settings.packetLog;
  current["nightSaving"] = settings.nightSaving;
  current["receiveFlarm"] = settings.receiveFlarm;
  current["receiveAdsl"] = settings.receiveAdsl;
  current["flarmDutyProfile"] = settings.flarmDutyProfile;
  current["autoUpdate"] = settings.autoUpdate;
  current["updateBranch"] = settings.updateBranch;
  doc["remote_config"] = !settings.disableRemoteConfig;
  settings_unlock();
  doc["config_rev"] = s_cfg_rev;
  if (s_cfg_result[0]) doc["config_result"] = s_cfg_result;

  doc["fw"] = fw_version;
  doc["fw_build"] = build_date_iso();
  doc["board"] = g_bd_board.name;
  doc["radio"] = radio_name();
  doc["uptime_s"] = (uint32_t)(millis() / 1000);
  doc["reset_reason"] = reset_reason_id();
  {
    BdNtpStats ntp;
    bd_net_ntp_stats(&ntp);
    if (ntp.measured) {
      JsonObject n = doc["ntp"].to<JsonObject>();
      n["correction_ms"] = ntp.lastCorrectionMs;
      n["delay_ms"] = ntp.lastDelayMs;
      n["delay_max_ms"] = ntp.maxDelayMs;
      n["answers"] = ntp.lastAnswers;
      n["rejected"] = ntp.rejected;
      n["drift_ppm"] = ntp.lastDriftPpm;
      n["max_ms"] = ntp.maxCorrectionMs;
      n["interval_s"] = ntp.lastIntervalS;
      n["comp_ppm"] = ntp.compPpm;
    }
  }
  if (s_rolled_back[0]) doc["rolled_back"] = s_rolled_back;
  doc["interval_s"] = kIntervalS;

  JsonObject net = doc["net"].to<JsonObject>();
  net["type"] = "wifi";
  if (s_rssi_count) {
    net["rssi_avg"] = (int)lroundf((float)s_rssi_sum / s_rssi_count);
    net["rssi_min"] = s_rssi_min;
  } else {
    net["rssi_avg"] = nullptr;
    net["rssi_min"] = nullptr;
  }
  wifi_ap_record_t ap = {};
  if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) net["channel"] = ap.primary;
  net["reconnects"] = s_reconnects;
  BdWifiStats wifi = {};
  bd_net_wifi_stats(&wifi);
  net["disc_reason"] = wifi.lastDisconnectReason;
  net["connect_attempts"] = wifi.connectAttempts;
  net["driver_restarts"] = wifi.driverRestarts;
  net["offline_max_s"] = wifi.offlineMaxS;
  net["weak_link"] = wifi.weakLink;

  doc["heap"]["free"] = (uint32_t)esp_get_free_heap_size();
  doc["heap"]["min_free"] = (uint32_t)esp_get_minimum_free_heap_size();

  doc["battery"]["powered"] = battery;
  const float volts = battery ? getBatteryVoltage() : NAN;
  if (!isnan(volts)) {
    doc["battery"]["mv"] = (int)lroundf(volts * 1000.0f);
  } else {
    doc["battery"]["mv"] = nullptr;
  }
  doc["battery"]["perc"] = nullptr;

  JsonObject counters = doc["counters"].to<JsonObject>();
  JsonArray stations = doc["stations"].to<JsonArray>();
  portENTER_CRITICAL(&s_mux);
  const uint32_t weather = s_weather_rx, hwinfo = s_hwinfo_rx, tracking = s_tracking_rx;
  const uint32_t ok = s_uploads_ok, failed = s_uploads_failed, dropped = s_queue_dropped;
  const uint32_t noConnect = s_upload_no_connect, sendFailed = s_upload_send;
  const uint32_t noAnswer = s_upload_no_answer, badStatus = s_upload_status;
  const int count = s_station_count;
  StationHeard heard[kMaxStations];
  memcpy(heard, s_stations, sizeof(StationHeard) * count);
  portEXIT_CRITICAL(&s_mux);
  counters["fanet_rx"] = fanet_rx_count;
  counters["weather_rx"] = weather;
  counters["hwinfo_rx"] = hwinfo;
  counters["tracking_rx"] = tracking;
  counters["flarm_rx"] = flarm_decoded;
  counters["adsl_rx"] = adsl_decoded;
  if (settings.receiveFlarm && settings.receiveAdsl) counters["fsk_unmatched"] = fsk_unmatched;
  counters["uploads_ok"] = ok;
  counters["uploads_failed"] = failed;
  if (failed) {
    JsonObject why = counters["upload_errors"].to<JsonObject>();
    why["no_connect"] = noConnect;
    why["send"] = sendFailed;
    why["no_answer"] = noAnswer;
    why["status"] = badStatus;
  }
  counters["queue_dropped"] = dropped;
  for (int i = 0; i < count; i++) {
    JsonObject s = stations.add<JsonObject>();
    char id[7];
    snprintf(id, sizeof(id), "%02X%04X", heard[i].vid, heard[i].addr);
    s["id"] = id;
    s["packets"] = heard[i].packets;
    s["rssi"] = (int)lroundf(heard[i].rssiSum / heard[i].packets);
    s["snr"] = roundf(heard[i].snrSum / heard[i].packets * 10.0f) / 10.0f;
  }

  String out;
  serializeJson(doc, out);
  return out;
}

// Why the last request got no HTTP answer, for the web console.
static char s_fail_reason[160] = "";

// One POST, no retry. Returns the HTTP status, negative without an answer.
static int post_json(const char* url, const String& body, char* response, size_t responseSize) {
  // The device key never goes out over plain HTTP.
  if (strncmp(url, "https://", 8) != 0) return -1;
  // TLS needs its 16 kB receive buffer in one piece and the certificate chain
  // on top: what was there before the attempt tells a memory failure apart.
  const uint32_t heapFree = (uint32_t)esp_get_free_heap_size();
  const uint32_t heapBlock = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  // A handshake took up to 24 kB (measured), the 16 kB receive buffer in one
  // piece. Short of that it would fail, or abort the station on an allocation
  // further down; better to try again a minute later.
  if (heapBlock < kTlsMinBlock || heapFree < kTlsMinFree) {
    snprintf(s_fail_reason, sizeof(s_fail_reason),
             "skipped, not enough memory for TLS: %u kB free, %u kB in one piece",
             (unsigned)(heapFree / 1024), (unsigned)(heapBlock / 1024));
    return -1;
  }
  esp_http_client_config_t cfg = {};
  cfg.url = url;
  cfg.method = HTTP_METHOD_POST;
  cfg.timeout_ms = kTimeoutMs;
  cfg.cert_pem = isrg_roots_pem;
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  if (!client) return -1;
  esp_http_client_set_header(client, "Content-Type", "application/json");
  settings_lock();
  esp_http_client_set_header(client, "ID", settings.deviceName);
  settings_unlock();
  esp_http_client_set_header(client, "X-GS-ID", s_id);
  esp_http_client_set_header(client, "X-GS-Key", s_key);

  int status = -1;
  const char* step = "connect";
  const esp_err_t openErr = esp_http_client_open(client, body.length());
  if (openErr == ESP_OK) {
    step = "send";
    if (esp_http_client_write(client, body.c_str(), body.length()) == (int)body.length()) {
      step = "answer";
      if (esp_http_client_fetch_headers(client) >= 0) {
        status = esp_http_client_get_status_code(client);
        if (response && responseSize) {
          const int n = esp_http_client_read(client, response, responseSize - 1);
          response[n > 0 ? n : 0] = 0;
        }
      }
    }
  }
  if (status < 0) {
    int tlsCode = 0, tlsFlags = 0;
    const esp_err_t tlsErr = esp_http_client_get_and_clear_last_tls_error(client, &tlsCode, &tlsFlags);
    snprintf(s_fail_reason, sizeof(s_fail_reason),
             "%s failed: %s, TLS %s (0x%x, flags 0x%x), memory %u kB free, %u kB in one piece",
             step, esp_err_to_name(openErr), esp_err_to_name(tlsErr), tlsCode, tlsFlags,
             (unsigned)(heapFree / 1024), (unsigned)(heapBlock / 1024));
  }
  esp_http_client_cleanup(client);
  return status;
}

static void set_accepted(bool accepted) {
  s_accepted = accepted;
  nvs_handle_t nvs;
  if (nvs_open(kNvsNamespace, NVS_READWRITE, &nvs) == ESP_OK) {
    nvs_set_u8(nvs, "accepted", accepted ? 1 : 0);
    nvs_commit(nvs);
    nvs_close(nvs);
  }
}

static void note_result(int code) {
  // Into the web console when it starts failing, when the reason changes and
  // when it works again - not for every retry.
  static char s_reported[sizeof(s_fail_reason)] = "";
  if (code < 0) {
    if (strcmp(s_reported, s_fail_reason) != 0) {
      webconsole_print(String("Breezedude diagnostics: no answer, ") + s_fail_reason);
      strlcpy(s_reported, s_fail_reason, sizeof(s_reported));
    }
  } else if (s_reported[0]) {
    webconsole_print(String("Breezedude diagnostics: report delivered again (HTTP ") + code + ")");
    s_reported[0] = 0;
  }
  s_last_code = code;
  s_last_ts = (uint32_t)time(nullptr);
  if (code == 401) {
    if (!s_rejected) webconsole_print("Breezedude diagnostics: the server rejects this station's device key");
    s_rejected = true;
  } else if (code > 0) {
    s_rejected = false;
  }
  if (code == 204 && !s_accepted) set_accepted(true);
}

// Settings the device portal may change: harmless ones only. WiFi, access
// point, password, name and position never - a wrong value there could lock
// the owner out or put false data into OGN.
static bool apply_remote_setting(const char* key, JsonVariantConst value, bool* branchChanged) {
  if (strcmp(key, "packetLog") == 0 && value.is<bool>()) {
    settings.packetLog = value.as<bool>();
  } else if (strcmp(key, "nightSaving") == 0 && value.is<bool>()) {
    settings.nightSaving = value.as<bool>();
  } else if (strcmp(key, "receiveFlarm") == 0 && value.is<bool>()) {
    // Same rule as on the station: FLARM needs the real position.
    settings.receiveFlarm =
        value.as<bool>() && hasRequiredSetupValues(settings.deviceName, settings.latitude, settings.longitude);
  } else if (strcmp(key, "receiveAdsl") == 0 && value.is<bool>()) {
    settings.receiveAdsl = value.as<bool>();
  } else if (strcmp(key, "flarmDutyProfile") == 0 && value.is<int>() && value.as<int>() >= 0 &&
             value.as<int>() <= 2) {
    settings.flarmDutyProfile = (uint8_t)value.as<int>();
  } else if (strcmp(key, "autoUpdate") == 0 && value.is<bool>()) {
    settings.autoUpdate = value.as<bool>();
  } else if (strcmp(key, "updateBranch") == 0 && value.is<const char*>() &&
             update_branch_allowed(value.as<const char*>())) {
    *branchChanged = strcmp(settings.updateBranch, value.as<const char*>()) != 0;
    strncpy(settings.updateBranch, value.as<const char*>(), sizeof(settings.updateBranch));
    settings.updateBranch[sizeof(settings.updateBranch) - 1] = '\0';
  } else {
    return false;
  }
  return true;
}

// {"config":{"rev":7,"set":{"packetLog":true,...}}} in the answer to a report
// or a packet upload. Only a newer revision is applied; the result goes back
// with the next report, so the portal shows whether it arrived.
static void apply_remote_config(const char* answer) {
  JsonDocument doc;
  if (deserializeJson(doc, answer) != DeserializationError::Ok) return;
  JsonObjectConst cfg = doc["config"];
  if (cfg.isNull()) return;
  const uint32_t rev = cfg["rev"] | 0u;
  if (rev <= s_cfg_rev) return;
  if (settings.disableRemoteConfig) {
    snprintf(s_cfg_result, sizeof(s_cfg_result), "refused: switched off on the station");
    return;
  }

  String changed, ignored;
  bool branchChanged = false;
  settings_lock();
  for (JsonPairConst kv : cfg["set"].as<JsonObjectConst>()) {
    String& list = apply_remote_setting(kv.key().c_str(), kv.value(), &branchChanged) ? changed : ignored;
    if (list.length()) list += ", ";
    list += kv.key().c_str();
  }
  settings_unlock();
  save_preferences();
  bd_radio_notify();
  if (branchChanged) onUpdateBranchChanged();

  s_cfg_rev = rev;
  nvs_handle_t nvs;
  if (nvs_open(kNvsNamespace, NVS_READWRITE, &nvs) == ESP_OK) {
    nvs_set_u32(nvs, "cfg_rev", rev);
    nvs_commit(nvs);
    nvs_close(nvs);
  }
  snprintf(s_cfg_result, sizeof(s_cfg_result), ignored.length() ? "ok, ignored: %s" : "ok", ignored.c_str());
  webconsole_print("Device portal changed the settings: " + (changed.length() ? changed : String("nothing")) +
                   (ignored.length() ? " (ignored: " + ignored + ")" : String("")));
}

static void send_report() {
  const String body = build_report();
  if (!s_body_logged) {
    s_body_logged = true;
    ESP_LOGI(TAG, "report body: %s", body.c_str());
  }
  static char answer[1024];
  answer[0] = 0;
  const int code = post_json(GS_DIAG_URL, body, answer, sizeof(answer));
  ESP_LOGI(TAG, "report -> %d", code);
  note_result(code == 200 ? 204 : code);
  // Without an answer try again in a minute rather than in ten; the stations
  // heard and the counters stay for that attempt.
  if (code < 0) {
    s_next_report_ms = millis() + kRetryMs;
    return;
  }
  if (code == 200) apply_remote_config(answer);
  portENTER_CRITICAL(&s_mux);
  s_station_count = 0;
  portEXIT_CRITICAL(&s_mux);
}

// Packet history: everything final since the last upload, as compact arrays
// [epoch ms, seq, sender, type, kind, rssi, snr x10, rssi copy, snr copy x10,
// repeater delay ms]. A failed upload is repeated with the same packets a
// minute later; what drops out of the ring meanwhile is lost.
static void send_packets() {
  static BdPacketRecord records[kPacketBatch];
  const size_t n = bd_repeat_records_after(s_packets_after, kPacketFinalMs, records, kPacketBatch);
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  const uint64_t nowMs = (uint64_t)tv.tv_sec * 1000ULL + tv.tv_usec / 1000;

  JsonDocument doc;
  JsonArray events = doc["events"].to<JsonArray>();
  for (size_t i = 0; i < n; i++) {
    const BdPacketRecord& r = records[i];
    // Without a forward bit the packet is the sender's own transmission; its
    // reception is filed as the copy's in the timeline, here it is the direct one.
    const bool plain = r.kind == 3;
    JsonArray e = events.add<JsonArray>();
    e.add(nowMs - r.ageMs);
    e.add(r.seq);
    e.add(((uint32_t)r.vid << 16) | r.addr);
    e.add(r.type);
    e.add(r.kind);
    if (r.kind == 2) {
      e.add(nullptr);
      e.add(nullptr);
    } else {
      e.add(plain ? r.rssiCopy : r.rssiDirect);
      e.add(plain ? r.snrCopy : r.snrDirect);
    }
    if (r.kind == 0 || r.kind == 2) {
      e.add(r.rssiCopy);
      e.add(r.snrCopy);
    } else {
      e.add(nullptr);
      e.add(nullptr);
    }
    if (r.kind == 0) {
      e.add(r.delayMs);
    } else {
      e.add(nullptr);
    }
  }
  String body;
  serializeJson(doc, body);
  static char answer[1024];
  answer[0] = 0;
  const int code = post_json(GS_PACKETS_URL, body, answer, sizeof(answer));
  ESP_LOGD(TAG, "packets (%u) -> %d", (unsigned)n, code);
  if (code == 401) note_result(401);
  if (code >= 200 && code < 300 && n) s_packets_after = records[n - 1].seq;
  if (code == 200) apply_remote_config(answer);
}

static void handle_claim(int fd) {
  JsonDocument resp;
  JsonObject claim = resp["diag_claim"].to<JsonObject>();
  if (settings.disableDiagnostics || !s_accepted) {
    claim["error"] = "The server does not know this station yet - wait for the first report.";
  } else if (!bd_net_sta_connected()) {
    claim["error"] = "No WiFi connection";
  } else {
    uint8_t raw[16];
    esp_fill_random(raw, sizeof(raw));
    char code[33];
    to_hex(raw, sizeof(raw), code, false);
    char answer[96] = {};
    const int status = post_json(GS_CLAIM_URL, String("{\"code\":\"") + code + "\"}", answer, sizeof(answer));
    if (status == 401) note_result(401);
    if (status == 201) {
      JsonDocument parsed;
      deserializeJson(parsed, answer);
      claim["url"] = String(GS_PORTAL_CLAIM_URL) + "?gs=" + s_id + "&code=" + code;
      claim["expires_in_s"] = parsed["expires_in_s"] | 900;
    } else if (status == 404) {
      // The server lost the station (deleted by an admin): the next report registers it again.
      set_accepted(false);
      claim["error"] = "The server does not know this station yet - wait for the next report.";
    } else if (status == 401) {
      claim["error"] = "The server rejects this station's device key.";
    } else {
      claim["error"] = status > 0 ? String("Server answered HTTP ") + status : String("No answer from the server");
    }
  }
  String out;
  serializeJson(resp, out);
  bd_ws_send(fd, out);
}

void bd_diag_tick() {
  if (!s_id[0] || !s_key[0]) return;
  const uint32_t now = millis();
  const bool connected = bd_net_sta_connected();

  if (connected && now - s_last_rssi_sample_ms >= kRssiSampleMs) {
    s_last_rssi_sample_ms = now;
    const int rssi = bd_net_sta_rssi();
    if (rssi < 0) {
      if (!s_rssi_count || rssi < s_rssi_min) s_rssi_min = rssi;
      s_rssi_sum += rssi;
      s_rssi_count++;
    }
  }

  const int claim_fd = s_claim_fd;
  if (claim_fd >= 0) {
    s_claim_fd = -1;
    handle_claim(claim_fd);
  }

  // The packet history rides on the same conditions as the report: switched on,
  // accepted by the server, WiFi and clock there.
  if (settings.packetLog && !settings.disableDiagnostics && s_accepted && !s_rejected && connected &&
      time(nullptr) >= 1700000000 && !ota_gs_busy() && (int32_t)(now - s_next_packets_ms) >= 0) {
    s_next_packets_ms = now + kPacketIntervalMs;
    send_packets();
  }

  if ((int32_t)(now - s_next_report_ms) < 0) return;
  // Without WiFi or clock nothing is sent, and the radio's sensor updates go
  // first; the report then waits for the next net task pass.
  if (settings.disableDiagnostics) {
    s_next_report_ms = now + kIntervalS * 1000UL;
    portENTER_CRITICAL(&s_mux);
    s_station_count = 0;
    portEXIT_CRITICAL(&s_mux);
    return;
  }
  if (!connected || time(nullptr) < 1700000000 || ota_gs_busy()) return;

  s_next_report_ms = now + kIntervalS * 1000UL;
  send_report();
  s_rssi_sum = 0;
  s_rssi_count = 0;
}
