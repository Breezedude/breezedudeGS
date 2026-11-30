// Boot sequence and task set-up.
//
// Replaces setup()/loop(): four tasks that block, so the idle task can drop
// the CPU into light sleep between LoRa packets. Few tasks on purpose: every
// one needs a stack sized for its worst path, and that memory is the heap's.
//
//   radio  (prio 6)  DIO1 interrupt + FLARM/ADS-L window scheduler
//   http   (prio 5)  esp_http_server, owns the websocket sockets
//   net    (prio 4)  WiFi state machine, SNTP, every outbound connection
//                    (HTTP queue, updates, diagnostics, OGN uplink)
//   house  (prio 3)  user button, provisioning handshake of the web
//                    installer, battery, sleep schedule, PM locks
//
// The captive portal DNS answers from the lwIP thread (bd_net.cpp).
#include "bd_app.h"

#include <ArduinoJson.h>
#include <TimeLib.h>

#include "Arduino.h"
#include "bd_auth.h"
#include "bd_diag.h"
#include "bd_board.h"
#include "bd_console.h"
#include "bd_fwupdate.h"
#include "bd_migrate.h"
#include "bd_net.h"
#include "bd_power.h"
#include "bd_radio.h"
#include "bd_state.h"
#include "bd_stats.h"
#include "bd_storage.h"
#include "bd_web.h"
#include "config_gs.h"
#include "driver/uart.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "ota_gs.h"
#include "sdkconfig.h"

static const char* TAG = "app";

// --- boot banner ------------------------------------------------------------
static void log_boot_banner() {
  const esp_app_desc_t* desc = esp_app_get_description();
  esp_chip_info_t chip = {};
  esp_chip_info(&chip);

  ESP_LOGI(TAG, "Breezedude GS %s (%s %s)", desc->version, desc->date, desc->time);
  ESP_LOGI(TAG, "chip %s rev %d, %d core(s), free heap %u", CONFIG_IDF_TARGET, chip.revision,
           chip.cores, (unsigned)ESP.getFreeHeap());

  const esp_partition_t* running = esp_ota_get_running_partition();
  if (running) {
    ESP_LOGI(TAG, "running from %s at 0x%06x (%u KiB slot)", running->label,
             (unsigned)running->address, (unsigned)(running->size / 1024));
  }

  esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  if (cause == ESP_SLEEP_WAKEUP_TIMER) {
    ESP_LOGI(TAG, "woke from scheduled deep sleep");
  }
}

static void init_nvs() {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_LOGW(TAG, "NVS needs erasing: %s", esp_err_to_name(err));
    ESP_ERROR_CHECK(nvs_flash_erase());
    err = nvs_flash_init();
  }
  ESP_ERROR_CHECK(err);
}

// --- serial provisioning ----------------------------------------------------
// Accepts: GS_CONFIG:{"ssid":"...","pass":"...","name":"...","lat":47.0,"lon":11.0,"alt":800}
// Replies: GS_CONFIG:OK, then GS_IP:<ip>        on success
//          GS_CONFIG:OK, then GS_WIFI:FAIL:<r>  on failure
//          GS_CONFIG:ERROR:<reason>             on parse error
// GS_CONFIG:{"board":"xiao"|"default"|"auto"} overrides the board detection and
// restarts the station (bd_board.h).
static void handle_serial_line(const String& line) {
  if (!line.startsWith("GS_CONFIG:")) return;

  String json = line.substring(10);
  JsonDocument doc;
  if (deserializeJson(doc, json)) {
    Serial.println("GS_CONFIG:ERROR:json_parse_failed");
    return;
  }

  if (doc["board"].is<const char*>()) {
    if (!bd_board_set_override(doc["board"])) {
      Serial.println("GS_CONFIG:ERROR:unknown_board");
      return;
    }
    Serial.println("GS_CONFIG:OK");
    Serial.flush();
    delay(200);
    esp_restart();
  }

  bool changed = false;
  bool hasNewSsid = doc["ssid"].is<const char*>();

  settings_lock();
  if (hasNewSsid) {
    strncpy(settings.wifi_ssid, doc["ssid"] | "", sizeof(settings.wifi_ssid) - 1);
    strncpy(settings.wifi_password, doc["pass"] | "", sizeof(settings.wifi_password) - 1);
    changed = true;
  }
  if (doc["name"].is<const char*>()) {
    strncpy(settings.deviceName, doc["name"] | "", sizeof(settings.deviceName) - 1);
    changed = true;
  }
  if (doc["lat"].is<float>()) {
    settings.latitude = doc["lat"].as<float>();
    changed = true;
  }
  if (doc["lon"].is<float>()) {
    settings.longitude = doc["lon"].as<float>();
    changed = true;
  }
  if (doc["alt"].is<int>()) {
    settings.elevation = doc["alt"].as<int>();
    changed = true;
  }

  // After applying all fields, check whether the station is now fully
  // configured. If so, enable data forwarding automatically so no manual
  // web-UI step is needed.
  bool hasWifi = strlen(settings.wifi_ssid) > 0;
  bool hasName = strlen(settings.deviceName) > 0 && strcmp(settings.deviceName, "MyGS") != 0;
  bool hasPos = !(fabsf(settings.latitude - 47.0f) < 0.001f &&
                  fabsf(settings.longitude - 12.0f) < 0.001f);
  if (hasWifi && hasName && hasPos) {
    settings.sendBreezedude = true;
    settings.sendAPRS = true;
    changed = true;
  }
  settings_unlock();

  if (changed) save_preferences();

  // Keep the reply free of interleaved log lines, like the Arduino build did.
  Serial.setDebugOutput(false);
  Serial.println("GS_CONFIG:OK");
  Serial.flush();
  Serial.setDebugOutput(true);

  update_aprs_settings();
  configureTimeZoneFromLocation();

  if (!hasNewSsid) return;

  String err = bd_net_connect_blocking(settings.wifi_ssid, settings.wifi_password);
  Serial.setDebugOutput(false);
  if (err.isEmpty()) {
    String ip = bd_net_sta_ip();
    Serial.println("Connected to WiFi, IP: " + ip);
    Serial.println("GS_IP:" + ip);
  } else {
    Serial.println("GS_WIFI:FAIL:" + err);
    bd_net_request_sta_reconnect();  // keep retrying in the background
  }
  Serial.flush();
  Serial.setDebugOutput(true);
}

// --- housekeeping task ------------------------------------------------------
// Button, serial provisioning and power management in one task: none of them
// is time critical and each alone would need a stack for its own worst path.
// A long provisioning attempt (WiFi test connect) holds the other two back for
// as long as it runs.
static TaskHandle_t s_house_task = nullptr;

static void house_task(void*) {
  static char line[513];
  size_t lineLen = 0;

  // Incoming serial data wakes the chip from light sleep, so the slow poll below
  // still reacts immediately instead of sitting out a full interval.
  uart_set_wakeup_threshold(UART_NUM_0, 3);
  esp_sleep_enable_uart_wakeup(UART_NUM_0);

  for (;;) {
    bd_board_button_poll();

    while (Serial.available()) {
      char c = (char)Serial.read();
      if (c == '\n') {
        line[lineLen] = 0;
        lineLen = 0;
        String text = line;
        text.trim();
        handle_serial_line(text);
      } else if (c != '\r') {
        if (lineLen < sizeof(line) - 1) line[lineLen++] = c;
      }
    }

    bd_power_tick();

    // A button press arrives as a notification. Provisioning happens right
    // after flashing, while the boot grace period keeps the station awake
    // anyway; afterwards a slower poll is enough.
    ulTaskNotifyTake(pdTRUE,
                     pdMS_TO_TICKS(millis() < (uint32_t)CONFIG_BDGS_SLEEP_HOLD_AFTER_BOOT_S * 1000UL
                                       ? 100
                                       : 2000));
  }
}

// --- boot -------------------------------------------------------------------
// The bootloader returns to the previous firmware when a new one is reset
// before it confirmed itself (CONFIG_BDGS_MARK_VALID_AFTER_S). Nothing else
// tells the user: the station just comes back on the old version. The reset
// reason seen here is the one that ended the new firmware - but only on the
// first start after the rollback.
static void report_rolled_back_update() {
  const esp_partition_t* bad = esp_ota_get_last_invalid_partition();
  if (!bad) return;
  esp_app_desc_t desc = {};
  if (esp_ota_get_partition_description(bad, &desc) != ESP_OK) return;
  char line[200];
  snprintf(line, sizeof(line),
           "Firmware %s (%s %s) was rolled back to this version: it was reset within %d s of "
           "starting. Reset reason now: %d",
           desc.version, desc.date, desc.time, CONFIG_BDGS_MARK_VALID_AFTER_S, (int)esp_reset_reason());
  ESP_LOGW(TAG, "%s", line);
  webconsole_print(line);
  bd_diag_note_rollback(desc.version);
}

// Test builds: what each start step takes from the heap.
#if CONFIG_HEAP_TASK_TRACKING
#define HEAP_STEP(name) ESP_LOGI(TAG, "heap after %s: %u", name, (unsigned)esp_get_free_heap_size())
#else
#define HEAP_STEP(name)
#endif

void bd_app_start(void) {
  log_boot_banner();
  init_nvs();
  // Before anything else touches flash: a station updated from the Arduino
  // firmware is moved into this firmware's layout here (reboots in between).
  bd_migrate_layout_if_needed();
  bd_board_init();
  HEAP_STEP("board");

  ESP_LOGI(TAG, "press the user button now to reset the configuration");
  delay(1000);
  if (bd_board_button_pressed()) {
    bd_board_led(true);
    save_preferences();  // writes the defaults
    ESP_LOGW(TAG, "configuration reset to defaults");
    delay(200);
    bd_board_led(false);
  } else {
    load_preferences();
  }

  bd_stats_init();
  bd_diag_begin();
  bd_power_init();
  // On a deep-sleep wake with a depleted battery this goes straight back to
  // sleep instead of bringing up radio and WiFi.
  handleLowBatteryAtStartup();
  HEAP_STEP("prefs, stats, diag, power init");

  bd_storage_mount();
  HEAP_STEP("storage");

  store_lock();
  for (int i = 0; i < MAX_DEVICES; i++) {
    weatherStore[i].timestamp = 0;
    trackingStore[i].timestamp = 0;
  }
  store_unlock();

  setSyncProvider(getNtpTime);
  setSyncInterval(300);
  configureTimeZoneFromLocation();

  bd_net_start();
  HEAP_STEP("net");
  bool web_ok = bd_web_start();
  HEAP_STEP("web");
  report_rolled_back_update();
  bool radio_ok = bd_radio_start();
  HEAP_STEP("radio");
  if (!radio_ok) {
    webconsole_print("No LoRa module detected - running as a WiFi-only station");
  }

  config_gs_begin();
  ota_gs_begin();
  update_aprs_settings();
  HEAP_STEP("config, ota");

  xTaskCreate(house_task, "house", 6144, nullptr, 3, &s_house_task);
  HEAP_STEP("house task");

  // A press opens the on-demand AP window (auto-off mode) - the way back into a
  // sealed station whose WiFi credentials no longer work - and unlocks the web
  // interface for a browser that asked for it (forgotten password).
  bd_board_button_start(
      []() {
        bd_board_led_blink(300);
        bd_auth_button_pressed();
        bd_net_ap_activate("button");
      },
      s_house_task);

  // The image is confirmed later by the housekeeping task, after it has run stably
  // for CONFIG_BDGS_MARK_VALID_AFTER_S - a fresh update that crashes before
  // then is rolled back by the bootloader.
  (void)web_ok;

  ESP_LOGI(TAG, "sleep policy: %s", bd_power_state_text().c_str());

  // Signals the web installer that serial is ready and config can be sent.
  Serial.println("GS_READY");
}
