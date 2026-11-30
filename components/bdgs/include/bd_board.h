// Pin map and properties of the board, plus the handful of GPIO helpers the
// firmware needs. Keeping this in one place is what makes the S3 and C6 targets
// differ by configuration only, and lets one S3 image run on several boards.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "sdkconfig.h"

// Pins are GPIO numbers, -1 = not on this board.
typedef struct {
  const char* name;  // in the diagnostic reports and the web UI
  int8_t loraSck;
  int8_t loraMiso;
  int8_t loraMosi;
  int8_t loraCs;
  int8_t loraReset;
  int8_t loraDio1;   // IRQ; DIO0 on the SX1276. Light-sleep wake source
  int8_t loraBusy;   // DIO1 on the SX1276
  int8_t loraRxEn;   // antenna switch: high while receiving (the other half is DIO2)
  int8_t led;        // active high
  int8_t button;     // active low
  int8_t vextCtrl;   // active low
  int8_t adcCtrl;    // battery divider enable
  int8_t adcBattery;
  bool sx1262Only;   // the radio is known, no other type is tried
  bool tcxo1V8;      // TCXO supply 1.8 V instead of 1.6 V
} BdBoard;

// The board this runs on. Starts as the Kconfig pin map; bd_board_init() finds
// out which one it is, so nothing may touch a pin before. In internal RAM and
// not const on purpose: interrupt handlers read it while the flash cache is off.
extern BdBoard g_bd_board;

#define BD_PIN_LORA_SCK (g_bd_board.loraSck)
#define BD_PIN_LORA_MISO (g_bd_board.loraMiso)
#define BD_PIN_LORA_MOSI (g_bd_board.loraMosi)
#define BD_PIN_LORA_CS (g_bd_board.loraCs)
#define BD_PIN_LORA_RESET (g_bd_board.loraReset)
#define BD_PIN_LORA_DIO1 (g_bd_board.loraDio1)
#define BD_PIN_LORA_BUSY (g_bd_board.loraBusy)
#define BD_PIN_LORA_RXEN (g_bd_board.loraRxEn)
#define BD_PIN_LED (g_bd_board.led)
#define BD_PIN_USER_BUTTON (g_bd_board.button)
#define BD_PIN_VEXT_CTRL (g_bd_board.vextCtrl)
#define BD_PIN_ADC_CTRL (g_bd_board.adcCtrl)
#define BD_PIN_ADC_BATTERY (g_bd_board.adcBattery)

#ifdef __cplusplus
extern "C" {
#endif

void bd_board_init(void);

// Which board to assume at the next start: "auto" (default), "xiao" or
// "default" (the Kconfig pin map). False for anything else.
bool bd_board_set_override(const char* choice);

// Right before deep sleep: the radio's chip select has to stay high, or the
// transceiver wakes up and draws its standby current all night.
void bd_board_hold_for_deep_sleep(void);
void bd_board_led(bool on);
void bd_board_led_blink(uint32_t on_ms);
bool bd_board_button_pressed(void);

// The user button at runtime. A press wakes the station from light sleep and
// notifies `task` (a TaskHandle_t), which then calls bd_board_button_poll();
// that debounces, calls `on_press` and waits for the release. The boot-time
// "hold to reset the configuration" check is separate and runs before this is
// started.
typedef void (*bd_button_cb_t)(void);
void bd_board_button_start(bd_button_cb_t on_press, void* task);
// In the task given above, after every wake-up. Returns at once when the
// button was not pressed.
void bd_board_button_poll(void);

// 16 bit station id derived from the efuse MAC, same value the Arduino build
// used for the FANET address and the AP SSID suffix.
uint16_t bd_board_uuid(void);

#ifdef __cplusplus
}
#endif
