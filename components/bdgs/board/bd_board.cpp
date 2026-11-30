#include "bd_board.h"

#include <string.h>

#include "Arduino.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_efuse.h"
#include "esp_efuse_table.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_rom_sys.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "soc/soc_caps.h"

static const char* TAG = "board";

// The Kconfig pin map: Heltec V3 on the S3.
#define BD_BOARD_DEFAULT                                                                        \
  {CONFIG_BDGS_BOARD_NAME,    CONFIG_BDGS_PIN_LORA_SCK,  CONFIG_BDGS_PIN_LORA_MISO,             \
   CONFIG_BDGS_PIN_LORA_MOSI, CONFIG_BDGS_PIN_LORA_CS,   CONFIG_BDGS_PIN_LORA_RESET,            \
   CONFIG_BDGS_PIN_LORA_DIO1, CONFIG_BDGS_PIN_LORA_BUSY, -1,                                    \
   CONFIG_BDGS_PIN_LED,       CONFIG_BDGS_PIN_USER_BUTTON, CONFIG_BDGS_PIN_VEXT_CTRL,           \
   CONFIG_BDGS_PIN_ADC_CTRL,  CONFIG_BDGS_PIN_ADC_BATTERY, false, false}

BdBoard g_bd_board = BD_BOARD_DEFAULT;

#if CONFIG_BDGS_DETECT_XIAO
// Seeed XIAO ESP32S3 with the Wio-SX1262 on its board-to-board connector (the
// ESP32S3 kit; the module of the nRF52840 kit is wired differently). Pins from
// Meshtastic's seeed_xiao_s3 and MeshCore's xiao_s3_wio. The button pin is the
// XIAO's user LED at the same time: pressing lights it. No battery measurement.
static const BdBoard kXiaoWio = {"xiao_esp32s3_wio_sx1262", 7, 8, 9, 41, 42, 39, 40, 38, 48, 21, -1, -1, -1,
                                 true, true};

// Reads the version string of an SX126x over the given pins, bit by bit: this
// runs before any driver exists, and nothing has to be taken down again when
// there is no such chip.
static bool sx126x_answers(const BdBoard& b) {
  const gpio_num_t sck = (gpio_num_t)b.loraSck, miso = (gpio_num_t)b.loraMiso, mosi = (gpio_num_t)b.loraMosi,
                   cs = (gpio_num_t)b.loraCs, reset = (gpio_num_t)b.loraReset, busy = (gpio_num_t)b.loraBusy;
  const gpio_num_t outputs[] = {cs, reset, sck, mosi};
  for (gpio_num_t pin : outputs) {
    gpio_set_level(pin, pin == cs || pin == reset);
    pinMode(pin, OUTPUT);
    gpio_set_level(pin, pin == cs || pin == reset);
  }
  pinMode(miso, INPUT);
  pinMode(busy, INPUT_PULLUP);  // without a chip it stays busy

  bool found = false;
  for (int attempt = 0; attempt < 3 && !found; attempt++) {
    gpio_set_level(reset, 0);
    esp_rom_delay_us(1000);
    gpio_set_level(reset, 1);
    esp_rom_delay_us(1000);
    int waited = 0;
    while (gpio_get_level(busy) && waited < 100) {
      esp_rom_delay_us(200);
      waited++;
    }
    if (gpio_get_level(busy)) continue;

    // ReadRegister 0x0320: command, address, one status byte, then the data.
    const uint8_t command[4] = {0x1D, 0x03, 0x20, 0x00};
    char text[7] = {};
    gpio_set_level(cs, 0);
    esp_rom_delay_us(2);
    for (int i = 0; i < 10; i++) {
      const uint8_t out = i < 4 ? command[i] : 0;
      uint8_t in = 0;
      for (int bit = 7; bit >= 0; bit--) {
        gpio_set_level(mosi, (out >> bit) & 1);
        esp_rom_delay_us(1);
        gpio_set_level(sck, 1);
        in = (uint8_t)((in << 1) | gpio_get_level(miso));
        esp_rom_delay_us(1);
        gpio_set_level(sck, 0);
      }
      if (i >= 4) text[i - 4] = (char)in;
    }
    gpio_set_level(cs, 1);
    found = strncmp(text, "SX126", 5) == 0;
  }
  if (!found) {
    const gpio_num_t used[] = {sck, miso, mosi, cs, reset, busy};
    for (gpio_num_t pin : used) gpio_reset_pin(pin);
  }
  return found;
}

// One image for all boards: which one is this?
//
// Trying pins is the last step, not the first: what is an input on one board is
// an output on another (the XIAO has the radio's data output on GPIO8, where
// the Heltec V3 has chip select; GPIO33-37 are its PSRAM, the Heltec's LED and
// battery divider). The chip itself tells most of it, without touching a pin:
// the XIAO has an ESP32-S3R8 with 8 MB of PSRAM and no flash in the package,
// the Heltec V3 an ESP32-S3FN8 with flash and no PSRAM. Only a chip like the
// XIAO's is then asked for the radio; a board of one's own with such a chip
// and Heltec wiring does not answer there and keeps the default pin map.
static bool is_xiao_wio() {
  uint8_t psram = 0, flash = 0;
  esp_efuse_read_field_blob(ESP_EFUSE_PSRAM_CAP, &psram, 2);
  esp_efuse_read_field_blob(ESP_EFUSE_FLASH_CAP, &flash, 3);
  const bool candidate = psram == 1 && flash == 0;
  ESP_LOGI(TAG, "chip package: flash code %u, PSRAM code %u", flash, psram);
  if (!candidate) return false;
  return sx126x_answers(kXiaoWio);
}

static void read_override(char* out, size_t size) {
  strlcpy(out, "auto", size);
  nvs_handle_t nvs;
  if (nvs_open("board", NVS_READONLY, &nvs) != ESP_OK) return;
  size_t len = size;
  if (nvs_get_str(nvs, "choice", out, &len) != ESP_OK) strlcpy(out, "auto", size);
  nvs_close(nvs);
}
#endif

bool bd_board_set_override(const char* choice) {
  if (strcmp(choice, "auto") != 0 && strcmp(choice, "xiao") != 0 && strcmp(choice, "default") != 0) return false;
  nvs_handle_t nvs;
  if (nvs_open("board", NVS_READWRITE, &nvs) != ESP_OK) return false;
  const bool ok = nvs_set_str(nvs, "choice", choice) == ESP_OK && nvs_commit(nvs) == ESP_OK;
  nvs_close(nvs);
  return ok;
}

static void detect_board() {
#if CONFIG_BDGS_DETECT_XIAO
  // Chip select may still be held from deep sleep, see
  // bd_board_hold_for_deep_sleep().
  gpio_deep_sleep_hold_dis();
  gpio_hold_dis((gpio_num_t)kXiaoWio.loraCs);

  char choice[12];
  read_override(choice, sizeof(choice));
  if (strcmp(choice, "auto") != 0) ESP_LOGW(TAG, "board set to \"%s\" by hand", choice);
  const bool xiao = strcmp(choice, "xiao") == 0 || (strcmp(choice, "default") != 0 && is_xiao_wio());
  if (xiao) g_bd_board = kXiaoWio;
#endif
}

void bd_board_hold_for_deep_sleep(void) {
#if CONFIG_BDGS_DETECT_XIAO
  // Pins of the RTC domain keep what they had on the boards so far; the XIAO's
  // chip select is not one of them and would float.
  const gpio_num_t cs = (gpio_num_t)BD_PIN_LORA_CS;
  if (BD_PIN_LORA_CS < 0 || rtc_gpio_is_valid_gpio(cs)) return;
  gpio_set_level(cs, 1);
  gpio_hold_en(cs);
  gpio_deep_sleep_hold_en();
#endif
}
static esp_timer_handle_t s_led_timer = nullptr;

static void led_off_cb(void*) { bd_board_led(false); }

// A software restart leaves the GPIO peripheral as it was. A level interrupt
// still armed on one of these pins then fires as soon as the first driver
// installs the GPIO interrupt service, before anyone registered a handler that
// could switch it off - the station hangs in the interrupt until the watchdog
// restarts it, which again keeps the GPIO state. Only a power cycle helped.
static void disarm_level_interrupts() {
  const int pins[] = {BD_PIN_USER_BUTTON, BD_PIN_LORA_DIO1,
                      // in case the board was set by hand before the restart
                      CONFIG_BDGS_PIN_USER_BUTTON, CONFIG_BDGS_PIN_LORA_DIO1};
  for (int pin : pins) {
    if (pin < 0) continue;
    gpio_intr_disable((gpio_num_t)pin);
    gpio_set_intr_type((gpio_num_t)pin, GPIO_INTR_DISABLE);
    gpio_wakeup_disable((gpio_num_t)pin);
  }
}

void bd_board_init(void) {
  detect_board();
  disarm_level_interrupts();
  if (BD_PIN_LED >= 0) {
    pinMode(BD_PIN_LED, OUTPUT);
    digitalWrite(BD_PIN_LED, 0);
  }
  if (BD_PIN_USER_BUTTON >= 0) {
    pinMode(BD_PIN_USER_BUTTON, INPUT_PULLUP);
  }
  if (BD_PIN_VEXT_CTRL >= 0) {
    // Active low on Heltec boards; unused rail, held off to save power.
    pinMode(BD_PIN_VEXT_CTRL, OUTPUT);
    digitalWrite(BD_PIN_VEXT_CTRL, 1);
  }
  if (BD_PIN_ADC_CTRL >= 0) {
    pinMode(BD_PIN_ADC_CTRL, OUTPUT);
    digitalWrite(BD_PIN_ADC_CTRL, 0);
  }

  if (!s_led_timer) {
    esp_timer_create_args_t args = {};
    args.callback = led_off_cb;
    args.name = "led_off";
    esp_timer_create(&args, &s_led_timer);
  }

  ESP_LOGI(TAG, "board %s ready: uuid %04x, lora cs=%d irq=%d busy=%d", g_bd_board.name, bd_board_uuid(),
           BD_PIN_LORA_CS, BD_PIN_LORA_DIO1, BD_PIN_LORA_BUSY);
}

void bd_board_led(bool on) {
  if (BD_PIN_LED >= 0) digitalWrite(BD_PIN_LED, on ? 1 : 0);
}

void bd_board_led_blink(uint32_t on_ms) {
  if (BD_PIN_LED < 0 || !s_led_timer) return;
  bd_board_led(true);
  esp_timer_stop(s_led_timer);
  esp_timer_start_once(s_led_timer, (uint64_t)on_ms * 1000ULL);
}

bool bd_board_button_pressed(void) {
  if (BD_PIN_USER_BUTTON < 0) return false;
  return digitalRead(BD_PIN_USER_BUTTON) == 0;
}

// --- runtime button ---------------------------------------------------------
static TaskHandle_t s_button_task = nullptr;
static bd_button_cb_t s_button_cb = nullptr;

static volatile bool s_button_event = false;

static void IRAM_ATTR button_isr(void*) {
  // Level triggered like the radio line (GPIO light-sleep wake accepts levels
  // only), so mask it until the press has been handled and released.
  gpio_intr_disable((gpio_num_t)BD_PIN_USER_BUTTON);
  s_button_event = true;
  BaseType_t woken = pdFALSE;
  vTaskNotifyGiveFromISR(s_button_task, &woken);
  portYIELD_FROM_ISR(woken);
}

void bd_board_button_poll(void) {
  if (!s_button_event) return;
  vTaskDelay(pdMS_TO_TICKS(30));  // debounce
  if (bd_board_button_pressed()) {
    if (s_button_cb) s_button_cb();
    while (bd_board_button_pressed()) vTaskDelay(pdMS_TO_TICKS(50));
  }
  vTaskDelay(pdMS_TO_TICKS(30));  // release bounce
  s_button_event = false;
  gpio_intr_enable((gpio_num_t)BD_PIN_USER_BUTTON);
}

void bd_board_button_start(bd_button_cb_t on_press, void* task) {
  if (BD_PIN_USER_BUTTON < 0 || s_button_task || !task) return;
  s_button_cb = on_press;
  s_button_task = (TaskHandle_t)task;

  const gpio_num_t pin = (gpio_num_t)BD_PIN_USER_BUTTON;
  gpio_set_intr_type(pin, GPIO_INTR_LOW_LEVEL);
  esp_err_t err = gpio_isr_handler_add(pin, button_isr, nullptr);
  if (err == ESP_ERR_INVALID_STATE) {
    err = gpio_install_isr_service(0);
    if (err == ESP_OK) err = gpio_isr_handler_add(pin, button_isr, nullptr);
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "registering the button interrupt failed: %s", esp_err_to_name(err));
    return;
  }
  // Also keeps the pin (and its pull-up) out of the sleep-time GPIO isolation.
  gpio_wakeup_enable(pin, GPIO_INTR_LOW_LEVEL);
  esp_sleep_enable_gpio_wakeup();
  gpio_intr_enable(pin);
}

uint16_t bd_board_uuid(void) {
  uint8_t mac[8] = {0};
  if (esp_efuse_mac_get_default(mac) != ESP_OK) return 0;
  // Arduino's ESP.getEfuseMac() returns the MAC with byte 0 in the LSB, and the
  // old firmware masked the low 16 bits of that value.
  return (uint16_t)(mac[0] | ((uint16_t)mac[1] << 8));
}
