// FANET / FLARM / ADS-L receive path.
//
// Ported from the Arduino main.cpp with two structural changes:
//   * the receive loop is a task that blocks on the DIO1 interrupt instead of
//     being polled from loop(), and
//   * the FSK scheduler can state how long it may be left alone
//     (flarm_scheduler_next_delay_ms), which is what makes light sleep useful.
// The radio parameters, timings and decode order are unchanged.
#include "bd_diag.h"
#include "bd_radio.h"

#include <sys/time.h>

#include <new>

#include "Arduino.h"
#include "adsl.h"
#include "bd_board.h"
#include "bd_console.h"
#include "bd_net.h"
#include "bd_night.h"
#include "bd_repeat.h"
#include "bd_state.h"
#include "bd_stats.h"
#include "bd_web.h"
#include "config_gs.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "fanet_sched.h"
#include "flarm.h"
#include "geoid.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "ota_gs.h"
#include "sdkconfig.h"
#include "types.h"

static const char* TAG = "radio";

#define LORA_SYNCWORD 0xF1  // SX1262 equivalent is handled by RadioLib

// RadioLib powers the TCXO (DIO3 on the Heltec V3) from the tcxoVoltage member,
// which since RadioLib 8 defaults to 1.6 V for every SX126x - the LLCC68 boards
// run on a plain crystal and need it off. A wrong value leaves the oscillator
// dead and the next command fails with RADIOLIB_ERR_SPI_CMD_FAILED.
#define RADIO_SX1262_TCXO (g_bd_board.tcxo1V8 ? RadioLibTCXOVoltage_t::Voltage1V8 : RadioLibTCXOVoltage_t::Voltage1V6)
#define RADIO_LLCC68_TCXO RadioLibTCXOVoltage_t::VoltageNone

// FANET: 868.2 MHz, LoRa SF7, 250 kHz, CR 4/5, 12 symbols preamble.
#define FANET_FREQ_HZ 868200000UL
#define FANET_BW_HZ 250000UL

#ifndef OTA_GS_FAST_BW_KHZ
#define OTA_GS_FAST_BW_KHZ 500
#endif
#ifndef OTA_GS_FAST_SF
#define OTA_GS_FAST_SF 7
#endif
#ifndef OTA_GS_FAST_CR
#define OTA_GS_FAST_CR 5
#endif
#ifndef OTA_GS_FAST_SYNCWORD
#define OTA_GS_FAST_SYNCWORD 0x12
#endif
#ifndef OTA_GS_FAST_PREAMBLE
#define OTA_GS_FAST_PREAMBLE 6
#endif

// --- hardware ---------------------------------------------------------------
// Created once the board is known, in memory reserved at link time. A board has
// one transceiver, so the drivers tried one after the other share their memory:
// only the pointer of the last one created is valid.
template <typename T>
struct Storage {
  alignas(T) uint8_t bytes[sizeof(T)];
};
static Storage<EspHal> s_hal_mem;
static Storage<Module> s_module_mem;
static union {
  Storage<SX1276> sx1276;
  Storage<LLCC68> llcc68;
  Storage<SX1262> sx1262;
} s_driver_mem;

static EspHal* s_hal = nullptr;
// Kept by name: bd_radio_packet_rssi() talks to the SX126x through it.
static Module* s_module = nullptr;

static SX1276* radio_sx1276 = nullptr;
static LLCC68* radio_llcc68 = nullptr;
static SX1262* radio_sx1262 = nullptr;

static Module* create_module(bool busyLine) {
  if (!s_hal) {
    s_hal = new (s_hal_mem.bytes)
        EspHal(BD_PIN_LORA_SCK, BD_PIN_LORA_MISO, BD_PIN_LORA_MOSI, SPI2_HOST, SPI_MASTER_FREQ_8M);
  }
  s_module = new (s_module_mem.bytes) Module(s_hal, BD_PIN_LORA_CS, BD_PIN_LORA_DIO1, BD_PIN_LORA_RESET,
                                             busyLine ? (uint32_t)BD_PIN_LORA_BUSY : RADIOLIB_NC);
  return s_module;
}

RadioModuleType lora_module = RADIO_MODULE_NONE;
PhysicalLayer* radio_phy = nullptr;
RadioMode radio_mode = RADIO_MODE_FANET;

RadioIrqFlag receivedFlag;

static TaskHandle_t s_radio_task = nullptr;
static SemaphoreHandle_t s_radio_mutex = nullptr;

// When DIO1 rose, in millis(): the night plan (fanet_sched.h) measures the
// stations' periods with it, so it is taken in the interrupt and not when the
// task gets round to the packet.
static volatile uint32_t s_irq_ms = 0;
// Night mode has put the transceiver to sleep between two windows.
static bool s_rx_asleep = false;

// --- interrupt / light-sleep wake -------------------------------------------
static void IRAM_ATTR dio1_isr(void*) {
  // Level triggered (the only kind that wakes light sleep), so the interrupt has
  // to be masked here and is re-armed once the packet has been read out.
  gpio_intr_disable((gpio_num_t)BD_PIN_LORA_DIO1);
  s_irq_ms = (uint32_t)(esp_timer_get_time() / 1000);
  receivedFlag.setFromIsr();
  if (s_radio_task) {
    vTaskNotifyGiveFromISR(s_radio_task, nullptr);
  }
}

void RadioIrqFlag::arm() {
  rearm_pending_ = false;
  gpio_intr_enable((gpio_num_t)BD_PIN_LORA_DIO1);
  if (gpio_get_level((gpio_num_t)BD_PIN_LORA_DIO1)) {
    if (!flag_) s_irq_ms = millis();
    flag_ = true;
  }
}

RadioIrqFlag::operator bool() {
  if (flag_) return true;
  if (rearm_pending_) arm();
  return flag_;
}

RadioIrqFlag& RadioIrqFlag::operator=(bool value) {
  flag_ = value;
  // Do not re-arm straight away: the caller is about to read the packet out of
  // the radio, which is what drops DIO1 low again.
  if (!value) rearm_pending_ = true;
  return *this;
}

// ESP-IDF isolates every GPIO while in automatic light sleep
// (CONFIG_PM_SLP_DISABLE_GPIO, pulled in by CONFIG_ESP_WIFI_SLP_IRAM_OPT and
// therefore not switchable from sdkconfig). That saves a few hundred microamps
// but floats the transceiver's control lines on every sleep cycle - chip select
// and reset must not move, or the radio stops delivering packets. The pins are
// excluded individually, which is the mechanism IDF documents for exactly this.
static void radio_pins_keep_state_in_sleep() {
  const int pins[] = {BD_PIN_LORA_CS,   BD_PIN_LORA_RESET, BD_PIN_LORA_BUSY, BD_PIN_LORA_SCK,
                      BD_PIN_LORA_MISO, BD_PIN_LORA_MOSI,  BD_PIN_LORA_RXEN};
  for (int pin : pins) {
    if (pin >= 0) gpio_sleep_sel_dis((gpio_num_t)pin);
  }
}

static void irq_pin_setup() {
  gpio_config_t cfg = {};
  cfg.pin_bit_mask = 1ULL << BD_PIN_LORA_DIO1;
  cfg.mode = GPIO_MODE_INPUT;
  cfg.pull_up_en = GPIO_PULLUP_DISABLE;
  cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
  cfg.intr_type = GPIO_INTR_HIGH_LEVEL;
  gpio_config(&cfg);

  // RadioLib's HAL may already have installed the ISR service; try to register
  // first so the normal path does not log an error about that.
  esp_err_t err = gpio_isr_handler_add((gpio_num_t)BD_PIN_LORA_DIO1, dio1_isr, nullptr);
  if (err == ESP_ERR_INVALID_STATE) {
    err = gpio_install_isr_service(0);
    if (err == ESP_OK) {
      err = gpio_isr_handler_add((gpio_num_t)BD_PIN_LORA_DIO1, dio1_isr, nullptr);
    }
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "registering the DIO1 interrupt failed: %s", esp_err_to_name(err));
  }

  // Same pin, two jobs: packet interrupt while awake, wake-up source while
  // asleep. Level triggers are the only ones GPIO light-sleep wake accepts.
  gpio_wakeup_enable((gpio_num_t)BD_PIN_LORA_DIO1, GPIO_INTR_HIGH_LEVEL);
  esp_sleep_enable_gpio_wakeup();
  gpio_intr_enable((gpio_num_t)BD_PIN_LORA_DIO1);
}

// RadioLib's begin() and beginFSK() make DIO1 a plain input again (modSetup()
// calls pinMode()), and pinMode() here also switches the pin's interrupt off.
// After the first change between FANET and FLARM/ADS-L, DIO1 then raised no
// interrupt any more: the radio task still found packets, because RadioIrqFlag
// ::arm() reads the pin level each time the task wakes, but the LoRa OTA waits
// in a loop that only looks at the flag, and missed every answer of the sensor.
// The OTA handshake failed on each ground station with FLARM or ADS-L switched
// on, and light-sleep wake on DIO1 was gone as well.
static void irq_pin_restore() {
  gpio_set_intr_type((gpio_num_t)BD_PIN_LORA_DIO1, GPIO_INTR_HIGH_LEVEL);
  gpio_wakeup_enable((gpio_num_t)BD_PIN_LORA_DIO1, GPIO_INTR_HIGH_LEVEL);
  gpio_intr_enable((gpio_num_t)BD_PIN_LORA_DIO1);
}

// --- radio bring-up ---------------------------------------------------------
// RadioLib 8 takes every setting in integer units (Hz, bit/s). A float in MHz
// still compiles into these setters - as 868 Hz - so all values live here.
static ConfigLoRa_t fanet_lora_config() {
  ConfigLoRa_t c;
  c.frequency = FANET_FREQ_HZ;
  c.bandwidth = FANET_BW_HZ;
  c.spreadingFactor = 7;
  c.codingRate = 5;
  c.syncWord = LORA_SYNCWORD;
  c.power = 10;
  c.preambleLength = 12;
  return c;
}

// Shared GFSK PHY of FLARM and ADS-L, see radio_apply_mode(). The receiver
// bandwidth is double-sided: 117.3 kHz on the SX126x; on the SX127x 250 kHz,
// which RadioLib 8 maps to the register RadioLib 7 set for its 125 kHz
// single-sided value.
static ConfigFSK_t fsk_config(uint32_t freqHz, bool sx127x) {
  ConfigFSK_t c;
  c.frequency = freqHz;
  c.bitRate = 100000;
  c.frequencyDeviation = 50000;
  c.receiverBandwidth = sx127x ? 250000 : 117300;
  c.power = 10;
  c.preambleLength = sx127x ? 1 : 8;
  return c;
}

// Transmit settings of the SX126x, after every begin(). RadioLib's begin() sets
// the power amplifier's current limit to 60 mA and setOutputPower() keeps it,
// while +22 dBm takes about 118 mA: the limit capped the power. 140 mA is what
// the chip itself chooses for its high-power amplifier.
static void apply_sx126x_tx_settings() {
  radio_phy->setOutputPower(22);
  static_cast<SX126x*>(radio_phy)->setCurrentLimit(140.0f);
  static_cast<SX126x*>(radio_phy)->setRegulatorDCDC();
}

bool init_lora_radio() {
  if (!g_bd_board.sx1262Only) {
    radio_sx1276 = new (s_driver_mem.sx1276.bytes) SX1276(create_module(false));
    if (radio_sx1276->begin(fanet_lora_config()) == RADIOLIB_ERR_NONE) {
      radio_phy = (PhysicalLayer*)radio_sx1276;
      lora_module = RADIO_MODULE_SX1276;
      ESP_LOGI(TAG, "radio: LoRa SX1276");
      return true;
    }
    radio_sx1276 = nullptr;

    radio_llcc68 = new (s_driver_mem.llcc68.bytes) LLCC68(create_module(true));
    radio_llcc68->tcxoVoltage = RADIO_LLCC68_TCXO;
    if (radio_llcc68->begin(fanet_lora_config()) == RADIOLIB_ERR_NONE) {
      radio_phy = (PhysicalLayer*)radio_llcc68;
      lora_module = RADIO_MODULE_LLCC68;
      apply_sx126x_tx_settings();
      ESP_LOGI(TAG, "radio: LoRa LLCC68");
      return true;
    }
    radio_llcc68 = nullptr;
  }

  radio_sx1262 = new (s_driver_mem.sx1262.bytes) SX1262(create_module(true));
  radio_sx1262->tcxoVoltage = RADIO_SX1262_TCXO;
  // The half of the antenna switch that is not DIO2; begin() keeps the setting.
  if (BD_PIN_LORA_RXEN >= 0) radio_sx1262->setRfSwitchPins(BD_PIN_LORA_RXEN, RADIOLIB_NC);
  if (radio_sx1262->begin(fanet_lora_config()) == RADIOLIB_ERR_NONE) {
    radio_phy = (PhysicalLayer*)radio_sx1262;
    lora_module = RADIO_MODULE_SX1262;
    apply_sx126x_tx_settings();
    ESP_LOGI(TAG, "radio: LoRa SX1262");
    return true;
  }

  radio_sx1262 = nullptr;
  radio_phy = nullptr;
  lora_module = RADIO_MODULE_NONE;
  return false;
}

void configure_lora_radio(bool fastMode) {
  if (radio_phy == nullptr) {
    return;
  }

  radio_phy->standby();
  radio_phy->setFrequency(FANET_FREQ_HZ);

  // During a sensor update the oscillator keeps running between sending and
  // receiving. From RC standby the chip first starts the TCXO again (5 ms)
  // when it is told to receive, and the sensor's ACK - 6 symbols of preamble,
  // 1.5 ms at 500 kHz - has begun by then: the station only caught the
  // sensor's repeat of it a second later, on every chunk. Normal reception
  // keeps RC standby, it is what lets the chip idle at microamps.
  if (lora_module == RADIO_MODULE_SX1262) radio_sx1262->setStandbyXOSC(fastMode);
  if (lora_module == RADIO_MODULE_LLCC68) radio_llcc68->setStandbyXOSC(fastMode);

  switch (lora_module) {
    case RADIO_MODULE_SX1276:
      radio_sx1276->setBandwidth(fastMode ? RADIOLIB_UNIT_KILO(OTA_GS_FAST_BW_KHZ) : FANET_BW_HZ);
      radio_sx1276->setSpreadingFactor(fastMode ? OTA_GS_FAST_SF : 7);
      radio_sx1276->setCodingRate(fastMode ? OTA_GS_FAST_CR : 5);
      radio_sx1276->setSyncWord(fastMode ? OTA_GS_FAST_SYNCWORD : LORA_SYNCWORD);
      radio_sx1276->setPreambleLength(fastMode ? OTA_GS_FAST_PREAMBLE : 12);
      break;
    case RADIO_MODULE_LLCC68:
      radio_llcc68->setBandwidth(fastMode ? RADIOLIB_UNIT_KILO(OTA_GS_FAST_BW_KHZ) : FANET_BW_HZ);
      radio_llcc68->setSpreadingFactor(fastMode ? OTA_GS_FAST_SF : 7);
      radio_llcc68->setCodingRate(fastMode ? OTA_GS_FAST_CR : 5);
      radio_llcc68->setSyncWord(fastMode ? OTA_GS_FAST_SYNCWORD : LORA_SYNCWORD);
      radio_llcc68->setPreambleLength(fastMode ? OTA_GS_FAST_PREAMBLE : 12);
      break;
    case RADIO_MODULE_SX1262:
      radio_sx1262->setBandwidth(fastMode ? RADIOLIB_UNIT_KILO(OTA_GS_FAST_BW_KHZ) : FANET_BW_HZ);
      radio_sx1262->setSpreadingFactor(fastMode ? OTA_GS_FAST_SF : 7);
      radio_sx1262->setCodingRate(fastMode ? OTA_GS_FAST_CR : 5);
      radio_sx1262->setSyncWord(fastMode ? OTA_GS_FAST_SYNCWORD : LORA_SYNCWORD);
      radio_sx1262->setPreambleLength(fastMode ? OTA_GS_FAST_PREAMBLE : 12);
      break;
    default:
      break;
  }

  receivedFlag = false;
  radio_mode = RADIO_MODE_FANET;
  radio_phy->startReceive();
}

#if CONFIG_BDGS_ENABLE_FSK_RX

// ── FANET / FLARM / ADS-L radio time sharing ─────────────────────────
//
// The board has a single transceiver and the three protocols are mutually
// exclusive: FANET is LoRa, FLARM and ADS-L are 2-GFSK with different sync
// words. Only one can be received at a time.
//
// FLARM does not transmit continuously: in zone 1 (Europe) it uses 868.2 MHz
// between 400-800 ms and 868.4 MHz between 850-1200 ms after each UTC second,
// and the band is silent in between (window boundaries from GXAirCom
// lib/FANETLORA/radio/fmac.h). A stationary station with NTP can therefore aim
// straight at those windows instead of sweeping blindly.
//
// ADS-L senders that follow the OGN tracker (pjalocha esp32-ogn-tracker,
// freqplan.h: channel = slot XOR ogn) use the same two slots on the opposite
// channels: 868.4 MHz in the first, 868.2 MHz in the second. In any slot FLARM
// and ADS-L are therefore on different frequencies, and one receiver can only
// hear one of them:
//
//                 slot 0 (400..800)   slot 1 (850..1200)
//      FLARM         868.2 (LOW)         868.4 (HIGH)
//      ADS-L         868.4 (HIGH)        868.2 (LOW)
//
// With both protocols on, a window stays on one channel (alternating per
// window) and listens for both (FSK_COMBINED_SYNC): FLARM in one slot, ADS-L in
// the other, and an ADS-L sender that ignores the slots all window long.
//
// The guard band is wider than GXAirCom's 30 ms because NTP jitters more than a
// GPS PPS pulse. Light sleep adds its own wake latency (~1 ms at 160 MHz), well
// inside that guard.
#define FLARM_GUARD_MS 60
#define FLARM_LOW_BEGIN_MS (400 - FLARM_GUARD_MS)
#define FLARM_HIGH_BEGIN_MS (850 - FLARM_GUARD_MS)
#define FLARM_WINDOW_END_MS (1200 + FLARM_GUARD_MS)

// Where a window ends, as time into the following second: the first slot of a
// window starts after it.
#define FSK_SLOT_SECOND_BEGIN_MS (FLARM_WINDOW_END_MS - 1000)

// Seconds between the start of one window and the next. Rotating rather than
// fixed so we never keep hitting (or keep missing) the same transmit slot of a
// given aircraft.
static const uint8_t FSK_PERIOD_SPARING[3] = {8, 9, 10};   // ~10 % off FANET, default
static const uint8_t FSK_PERIOD_BALANCED[3] = {3, 4, 5};   // ~23 %
static const uint8_t FSK_PERIOD_PRIORITY[3] = {1, 1, 1};   // ~90 %

// Blind fallback when there is no NTP time, same weighting as above.
static const uint16_t FSK_BLIND_LORA_MS[3] = {18000, 8000, 200};
#define FSK_BLIND_WINDOW_MS 1000

static uint8_t fsk_period_idx = 0;
static uint32_t fsk_anchor_ms = 0;   // millis() of the UTC second the window belongs to
static time_t fsk_anchor_sec = 0;    // that same second, in UTC
static time_t fsk_next_cycle = 0;    // earliest UTC second for the next window
static uint32_t fsk_blind_switch_ms = 0;

uint32_t flarm_rx_frames = 0;
uint32_t flarm_crc_errors = 0;
uint32_t flarm_decode_fail = 0;
uint32_t flarm_decoded = 0;

uint32_t adsl_rx_frames = 0;
uint32_t adsl_crc_errors = 0;
uint32_t adsl_decode_fail = 0;
uint32_t adsl_decoded = 0;

bool flarm_verbose_ws = false;
bool adsl_verbose_ws = false;
uint32_t flarm_switch_us_max = 0;
uint32_t flarm_entry_late_ms_max = 0;

static const uint8_t* fsk_periods() {
  switch (settings.flarmDutyProfile) {
    case 1:
      return FSK_PERIOD_BALANCED;
    case 2:
      return FSK_PERIOD_PRIORITY;
    default:
      return FSK_PERIOD_SPARING;
  }
}

// The FLARM v7 packet only carries the low bits of latitude/longitude, so
// without a configured station position nothing can be reconstructed. ADS-L
// transmits absolute coordinates and has no such requirement.
static bool flarm_position_known() {
  return !(fabsf(settings.latitude - 47.0f) < 0.001f &&
           fabsf(settings.longitude - 12.0f) < 0.001f);
}

// Nobody flies at night: the night mode leaves FLARM and ADS-L off until sunrise.
bool flarm_enabled() {
  return settings.receiveFlarm && radio_phy != nullptr && flarm_position_known() && !bd_night_active();
}

bool adsl_enabled() { return settings.receiveAdsl && radio_phy != nullptr && !bd_night_active(); }

bool fanet_enabled() { return settings.receiveFanet; }

static bool mode_is_flarm(RadioMode m) {
  return m == RADIO_MODE_FLARM_LOW || m == RADIO_MODE_FLARM_HIGH;
}

static bool mode_is_adsl(RadioMode m) {
  return m == RADIO_MODE_ADSL_LOW || m == RADIO_MODE_ADSL_HIGH;
}

// FLARM and ADS-L together: their 48 bit sync words (Manchester on air) differ,
// but both contain the 16 bits 0x96A5 - FLARM at bits 2-17, ADS-L at bits
// 26-41. With that as the sync word one receive window catches both, and the
// rest of each sync word, still in the received bits, tells them apart:
//   FLARM: 30 more sync bits (010101 66 65 96), then 52 bytes
//   ADS-L:  6 more sync bits (101010),         then 48 bytes
// 56 bytes cover the longer of the two. The short sync word also fires on noise
// now and then, about 4.5 ms each; fsk_unmatched counts those.
static const uint8_t FSK_COMBINED_SYNC[2] = {0x96, 0xA5};
static constexpr uint8_t FSK_COMBINED_LEN = 56;
static constexpr uint32_t FSK_COMBINED_FLARM_TAIL = 0x15666596;  // 30 bits
static constexpr uint8_t FSK_COMBINED_ADSL_TAIL = 0x2A;          // 6 bits
uint32_t fsk_unmatched = 0;

enum FskProto : uint8_t { FSK_PROTO_NONE, FSK_PROTO_FLARM, FSK_PROTO_ADSL, FSK_PROTO_COMBINED };
static FskProto s_fsk_proto = FSK_PROTO_NONE;

// Both protocols wanted: every FSK window listens for both. Not in the debug
// modes, which follow one protocol on purpose.
static bool fsk_combined() {
  return flarm_enabled() && adsl_enabled() && !flarm_verbose_ws && !adsl_verbose_ws;
}

bool fsk_combined_active() { return radio_mode != RADIO_MODE_FANET && s_fsk_proto == FSK_PROTO_COMBINED; }

static FskProto fsk_proto_for(RadioMode mode) {
  if (fsk_combined()) return FSK_PROTO_COMBINED;
  return mode_is_adsl(mode) ? FSK_PROTO_ADSL : FSK_PROTO_FLARM;
}

// Applies the sync word and frame length for the GFSK protocol(s) of a window.
// FLARM and ADS-L share the entire modem configuration - 100 kbps, +-50 kHz,
// BT 0.5, Manchester, same channels - and differ only in these two settings.
static void radio_apply_fsk_protocol(RadioMode mode) {
  const FskProto proto = fsk_proto_for(mode);
  static const uint8_t flarmSync[6] = {0xA5, 0xA9, 0x55, 0x66, 0x65, 0x96};

  // Sync word must be set before the packet length: RadioLib derives the
  // preamble detector length from the sync word and preamble length together.
  if (proto == FSK_PROTO_COMBINED) {
    radio_phy->setSyncWord((uint8_t*)FSK_COMBINED_SYNC, sizeof(FSK_COMBINED_SYNC));
  } else if (proto == FSK_PROTO_ADSL) {
    radio_phy->setSyncWord((uint8_t*)ADSL_SYNCWORD, ADSL_SYNCWORD_LEN);
  } else {
    radio_phy->setSyncWord((uint8_t*)flarmSync, sizeof(flarmSync));
  }
  s_fsk_proto = proto;

  const uint8_t rawLen = proto == FSK_PROTO_COMBINED ? FSK_COMBINED_LEN
                       : proto == FSK_PROTO_ADSL     ? ADSL_RAW_LEN
                                                     : FLARM_RAW_LEN;
  switch (lora_module) {
    case RADIO_MODULE_SX1276:
      radio_sx1276->fixedPacketLengthMode(rawLen);
      break;
    case RADIO_MODULE_LLCC68:
      radio_llcc68->fixedPacketLengthMode(rawLen);
      break;
    case RADIO_MODULE_SX1262:
      radio_sx1262->fixedPacketLengthMode(rawLen);
      break;
    default:
      break;
  }
}

static bool radio_apply_mode(RadioMode mode) {
  if (radio_phy == nullptr) return false;

  const bool highChannel = (mode == RADIO_MODE_FLARM_HIGH || mode == RADIO_MODE_ADSL_HIGH);
  const uint32_t freq = highChannel ? FLARM_FREQ_HIGH_HZ : FLARM_FREQ_LOW_HZ;

  // Staying inside FSK only needs a retune plus, when the protocol changes, a
  // new sync word - far cheaper than a full modem reconfiguration.
  if (mode != RADIO_MODE_FANET && radio_mode != RADIO_MODE_FANET) {
    radio_phy->standby();
    if (fsk_proto_for(mode) != s_fsk_proto) {
      radio_apply_fsk_protocol(mode);
    }
    if (radio_phy->setFrequency(freq) != RADIOLIB_ERR_NONE) return false;
    radio_mode = mode;
    receivedFlag = false;
    radio_phy->startReceive();
    return true;
  }

  if (mode == RADIO_MODE_FANET) {
    // Coming back from GFSK the packet type has to be switched, and only
    // begin() does that - the individual setters all refuse on the wrong modem.
    int16_t st = RADIOLIB_ERR_UNKNOWN;
    switch (lora_module) {
      case RADIO_MODULE_SX1276:
        st = radio_sx1276->begin(fanet_lora_config());
        break;
      case RADIO_MODULE_LLCC68:
        st = radio_llcc68->begin(fanet_lora_config());
        break;
      case RADIO_MODULE_SX1262:
        st = radio_sx1262->begin(fanet_lora_config());
        break;
      default:
        return false;
    }
    if (st != RADIOLIB_ERR_NONE) {
      ESP_LOGW(TAG, "LoRa begin failed, code %d", st);
      return false;
    }
    irq_pin_restore();
    if (lora_module != RADIO_MODULE_SX1276) {
      apply_sx126x_tx_settings();
    }
    configure_lora_radio(false);  // resets radio_mode and restarts RX
    return true;
  }

  // Shared GFSK PHY of FLARM (GXAirCom lib/FANETLORA/radio/LoRa.cpp) and ADS-L
  // (EASA spec C.2): 2-GFSK, 100 kbps, +-50 kHz deviation, BT 0.5, 8 bit
  // preamble, 6 byte sync word, Manchester encoded payload, no hardware CRC and
  // no whitening. Sync word and frame length are set per protocol below.
  int16_t state = RADIOLIB_ERR_UNKNOWN;

  switch (lora_module) {
    case RADIO_MODULE_SX1276:
      state = radio_sx1276->beginFSK(fsk_config(freq, true));
      break;
    case RADIO_MODULE_LLCC68:
      state = radio_llcc68->beginFSK(fsk_config(freq, false));
      break;
    case RADIO_MODULE_SX1262:
      state = radio_sx1262->beginFSK(fsk_config(freq, false));
      break;
    default:
      return false;
  }
  if (state != RADIOLIB_ERR_NONE) {
    ESP_LOGW(TAG, "beginFSK failed, code %d", state);
    return false;
  }
  irq_pin_restore();

  if (lora_module != RADIO_MODULE_SX1276) {
    static_cast<SX126x*>(radio_phy)->setRegulatorDCDC();
  }

  radio_phy->setDataShaping(RADIOLIB_SHAPING_0_5);

  // CRC and whitening are module specific and not part of PhysicalLayer. Both
  // payload CRCs are checked in software because the hardware engine cannot see
  // through the Manchester encoding.
  switch (lora_module) {
    case RADIO_MODULE_SX1276:
      radio_sx1276->setCRC(false);
      break;
    case RADIO_MODULE_LLCC68:
      radio_llcc68->setCRC(0);
      radio_llcc68->setWhitening(false);
      break;
    case RADIO_MODULE_SX1262:
      radio_sx1262->setCRC(0);
      radio_sx1262->setWhitening(false);
      break;
    default:
      break;
  }

  radio_apply_fsk_protocol(mode);

  radio_mode = mode;
  receivedFlag = false;
  radio_phy->startReceive();
  return true;
}

static void radio_set_mode(RadioMode mode) {
  if (mode == radio_mode) return;
  uint32_t t0 = (uint32_t)micros();
  if (!radio_apply_mode(mode)) {
    // Leave the radio on FANET rather than in an unknown state.
    if (mode != RADIO_MODE_FANET) radio_apply_mode(RADIO_MODE_FANET);
    return;
  }
  uint32_t dt = (uint32_t)micros() - t0;
  if (dt > flarm_switch_us_max) flarm_switch_us_max = dt;
}

// The channel of the second slot of the current window; equal to the first in
// a combined window, which stays on one channel.
static RadioMode s_window_second = RADIO_MODE_FLARM_HIGH;
// Channel of the next combined window; they alternate.
static bool s_combined_high = false;

// Mode for slot 0 or 1 of a window (see the slot plan above).
static RadioMode slot_mode(bool adslOnly, bool combined, int slot, bool combinedHigh) {
  if (combined) return combinedHigh ? RADIO_MODE_FLARM_HIGH : RADIO_MODE_FLARM_LOW;
  if (adslOnly) return slot == 0 ? RADIO_MODE_ADSL_HIGH : RADIO_MODE_ADSL_LOW;
  return slot == 0 ? RADIO_MODE_FLARM_LOW : RADIO_MODE_FLARM_HIGH;
}

void flarm_scheduler_tick() {
  const bool wantFlarm = flarm_enabled();
  const bool wantAdsl = adsl_enabled();

  // Nothing on FSK to listen for: park on LoRa. That also covers the case where
  // every protocol is switched off - the radio then simply idles on FANET.
  if (!wantFlarm && !wantAdsl) {
    if (radio_mode != RADIO_MODE_FANET) radio_set_mode(RADIO_MODE_FANET);
    return;
  }

  // Debug mode: stay on FSK permanently and just alternate the two channels, so
  // a transmitter under development is heard regardless of whether it respects
  // the time slots. This gives up FANET reception while it is active.
  if (flarm_verbose_ws || adsl_verbose_ws) {
    const bool debugAdsl = adsl_verbose_ws && wantAdsl;
    const RadioMode lowMode = debugAdsl ? RADIO_MODE_ADSL_LOW : RADIO_MODE_FLARM_LOW;
    const RadioMode highMode = debugAdsl ? RADIO_MODE_ADSL_HIGH : RADIO_MODE_FLARM_HIGH;
    uint32_t now = millis();
    if (radio_mode != lowMode && radio_mode != highMode) {
      radio_set_mode(lowMode);
      fsk_blind_switch_ms = now;
    } else if (now - fsk_blind_switch_ms >= 1000) {
      radio_set_mode(radio_mode == lowMode ? highMode : lowMode);
      fsk_blind_switch_ms = now;
    }
    return;
  }

  const bool combined = wantFlarm && wantAdsl;
  const bool adslOnly = wantAdsl && !wantFlarm;

  const uint8_t* periods = fsk_periods();
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  const bool timeValid = tv.tv_sec > 1600000000;  // clock has seen NTP
  const uint32_t msInSec = timeValid ? (uint32_t)(tv.tv_usec / 1000) : 0;

  // Without a clock there is no slot to aim at: sweep the channels blindly.
  const RadioMode blindLow = adslOnly ? RADIO_MODE_ADSL_LOW : RADIO_MODE_FLARM_LOW;
  const RadioMode blindHigh = adslOnly ? RADIO_MODE_ADSL_HIGH : RADIO_MODE_FLARM_HIGH;

  // With FANET switched off there is no budget to divide: the radio stays on FSK
  // permanently and follows the slot plan second by second. No LoRa modem
  // switches happen at all in this mode.
  if (!fanet_enabled()) {
    if (timeValid) {
      // A "slot second" runs from FSK_SLOT_SECOND_BEGIN_MS to the same point of
      // the next second and holds both slots.
      const bool slot0 = msInSec >= FSK_SLOT_SECOND_BEGIN_MS && msInSec < FLARM_HIGH_BEGIN_MS;
      const time_t slotSecond = tv.tv_sec - (msInSec < FSK_SLOT_SECOND_BEGIN_MS ? 1 : 0);
      radio_set_mode(slot_mode(adslOnly, combined, slot0 ? 0 : 1, (slotSecond & 1) != 0));
    } else if (millis() - fsk_blind_switch_ms >= FSK_BLIND_WINDOW_MS ||
               (radio_mode != blindLow && radio_mode != blindHigh)) {
      radio_set_mode(radio_mode == blindLow ? blindHigh : blindLow);
      fsk_blind_switch_ms = millis();
    }
    return;
  }

  if (!timeValid) {
    uint32_t now = millis();
    uint32_t elapsed = now - fsk_blind_switch_ms;
    uint8_t profile = settings.flarmDutyProfile <= 2 ? settings.flarmDutyProfile : 0;
    if (radio_mode == RADIO_MODE_FANET) {
      if (elapsed >= FSK_BLIND_LORA_MS[profile]) {
        radio_set_mode(blindLow);
        fsk_blind_switch_ms = now;
      }
    } else if (elapsed >= FSK_BLIND_WINDOW_MS) {
      radio_set_mode(radio_mode == blindLow ? blindHigh : RADIO_MODE_FANET);
      fsk_blind_switch_ms = now;
    }
    return;
  }

  const uint32_t now = millis();

  if (radio_mode == RADIO_MODE_FANET) {
    if (tv.tv_sec < fsk_next_cycle) return;
    // Only start at the head of the first slot. Entering late would catch a
    // fragment of it, and simply waiting for the next second costs nothing
    // once the cycle is already due.
    if (msInSec < FLARM_LOW_BEGIN_MS || msInSec >= FLARM_HIGH_BEGIN_MS) return;
    fsk_anchor_ms = now - msInSec;
    fsk_anchor_sec = tv.tv_sec;
    {
      uint32_t late = msInSec - FLARM_LOW_BEGIN_MS;
      if (late > flarm_entry_late_ms_max) flarm_entry_late_ms_max = late;
    }
    s_window_second = slot_mode(adslOnly, combined, 1, s_combined_high);
    radio_set_mode(slot_mode(adslOnly, combined, 0, s_combined_high));
    return;
  }

  // Inside a window.
  const uint32_t t = now - fsk_anchor_ms;
  if (t >= FLARM_WINDOW_END_MS) {
    radio_set_mode(RADIO_MODE_FANET);
    // Measured from the window's own second, not from now: a window ends 260 ms
    // into the following second, so using tv.tv_sec here would silently
    // stretch every period by one second.
    fsk_next_cycle = fsk_anchor_sec + periods[fsk_period_idx];
    fsk_period_idx = (fsk_period_idx + 1) % 3;
    s_combined_high = !s_combined_high;
  } else if (t >= FLARM_HIGH_BEGIN_MS && radio_mode != s_window_second) {
    radio_set_mode(s_window_second);
  }
}

// How long the scheduler may be left alone. This is the whole point of the task
// rewrite: when only FANET is active the answer is "until a packet arrives", and
// the CPU can stay in light sleep for seconds at a time.
uint32_t flarm_scheduler_next_delay_ms() {
  if (radio_phy == nullptr) return UINT32_MAX;

  const bool wantFlarm = flarm_enabled();
  const bool wantAdsl = adsl_enabled();
  if (!wantFlarm && !wantAdsl) return UINT32_MAX;

  if (flarm_verbose_ws || adsl_verbose_ws) {
    uint32_t elapsed = millis() - fsk_blind_switch_ms;
    return elapsed >= 1000 ? 1 : (1000 - elapsed);
  }

  struct timeval tv;
  gettimeofday(&tv, nullptr);
  const bool timeValid = tv.tv_sec > 1600000000;
  const uint32_t now = millis();

  auto remaining = [](uint32_t deadline, uint32_t now_ms) -> uint32_t {
    return (int32_t)(deadline - now_ms) > 0 ? (deadline - now_ms) : 1;
  };

  if (!fanet_enabled()) {
    if (timeValid) {
      // The channel changes at the slot boundaries of every second.
      const uint32_t msInSec = (uint32_t)(tv.tv_usec / 1000);
      uint32_t nextBoundary;
      if (msInSec < FSK_SLOT_SECOND_BEGIN_MS) {
        nextBoundary = FSK_SLOT_SECOND_BEGIN_MS - msInSec;
      } else if (msInSec < FLARM_HIGH_BEGIN_MS) {
        nextBoundary = FLARM_HIGH_BEGIN_MS - msInSec;
      } else {
        nextBoundary = 1000 - msInSec + FSK_SLOT_SECOND_BEGIN_MS;
      }
      return nextBoundary > 0 ? nextBoundary : 1;
    }
    return remaining(fsk_blind_switch_ms + FSK_BLIND_WINDOW_MS, now);
  }

  if (!timeValid) {
    uint8_t profile = settings.flarmDutyProfile <= 2 ? settings.flarmDutyProfile : 0;
    uint32_t window = radio_mode == RADIO_MODE_FANET ? FSK_BLIND_LORA_MS[profile]
                                                     : FSK_BLIND_WINDOW_MS;
    return remaining(fsk_blind_switch_ms + window, now);
  }

  if (radio_mode == RADIO_MODE_FANET) {
    const uint32_t msInSec = (uint32_t)(tv.tv_usec / 1000);
    int64_t secondsToGo = (int64_t)fsk_next_cycle - (int64_t)tv.tv_sec;
    if (secondsToGo > 0) {
      // Aim at the start of the first slot in the cycle's second.
      int64_t ms = secondsToGo * 1000 + (int64_t)FLARM_LOW_BEGIN_MS - (int64_t)msInSec;
      if (ms < 1) ms = 1;
      return (uint32_t)(ms > 1000 ? 1000 : ms);  // re-check at least every second
    }
    // Cycle is due: wait for the window to open, or retry next second.
    if (msInSec < FLARM_LOW_BEGIN_MS) return FLARM_LOW_BEGIN_MS - msInSec;
    if (msInSec >= FLARM_HIGH_BEGIN_MS) return (1000 - msInSec) + FLARM_LOW_BEGIN_MS;
    return 1;
  }

  if (now - fsk_anchor_ms < FLARM_HIGH_BEGIN_MS && radio_mode != s_window_second) {
    return remaining(fsk_anchor_ms + FLARM_HIGH_BEGIN_MS, now);
  }
  return remaining(fsk_anchor_ms + FLARM_WINDOW_END_MS, now);
}

// ── FLARM / ADS-L frame debugging ───────────────────────────────────────────
static String flarm_hex(const uint8_t* buf, size_t len) {
  String out;
  out.reserve(len * 3);
  char b[4];
  for (size_t i = 0; i < len; i++) {
    snprintf(b, sizeof(b), "%02X ", buf[i]);
    out += b;
  }
  out.trim();
  return out;
}

// Dumps everything an encoder could get wrong, in the order the receive chain
// checks it: on-air bytes, Manchester result, CRC and the plaintext header.
static void flarm_verbose_dump(const uint8_t* raw, const uint8_t* payload, int rssi) {
  flarm_debug_print(String("FLARM raw(52) rssi=") + rssi + "dBm: " + flarm_hex(raw, FLARM_RAW_LEN));
  flarm_debug_print(String("FLARM manchester-decoded(26): ") +
                    flarm_hex(payload, FLARM_PAYLOAD_LEN));

  uint16_t received = ((uint16_t)payload[24] << 8) | payload[25];
  uint16_t computed = flarm_crc(payload);
  char hdr[192];
  snprintf(hdr, sizeof(hdr),
           "FLARM header: addr=%02X%02X%02X byte3=0x%02X (type=%u addr_type=%u) crc rx=%04X "
           "calc=%04X %s",
           payload[2], payload[1], payload[0], payload[3], payload[3] & 0x0F,
           (payload[3] >> 4) & 0x07, received, computed, (received == computed) ? "OK" : "MISMATCH");
  flarm_debug_print(hdr);
}

static void flarm_process_raw(const uint8_t* raw);
static void adsl_process_raw(const uint8_t* raw);

void handle_flarm() {
  if (radio_phy == nullptr || !receivedFlag) {
    return;
  }
  receivedFlag = false;

  uint8_t raw[FLARM_RAW_LEN];
  int state = radio_phy->readData(raw, FLARM_RAW_LEN);
  radio_phy->startReceive();  // keep listening for the rest of the window
  if (state != RADIOLIB_ERR_NONE) {
    return;
  }
  flarm_process_raw(raw);
}

// `len` bytes starting `bitOffset` bits into `in`, MSB first as the radio
// delivers them; `in` must hold one byte more than that.
static void fsk_shift_bits(const uint8_t* in, uint32_t bitOffset, uint8_t* out, size_t len) {
  const uint32_t byteOff = bitOffset / 8;
  const uint8_t shift = bitOffset % 8;
  for (size_t i = 0; i < len; i++) {
    const uint8_t a = in[byteOff + i];
    const uint8_t b = in[byteOff + i + 1];
    out[i] = shift ? (uint8_t)((a << shift) | (b >> (8 - shift))) : a;
  }
}

// FLARM and ADS-L in one window, see FSK_COMBINED_SYNC.
static void handle_fsk_combined() {
  if (radio_phy == nullptr || !receivedFlag) {
    return;
  }
  receivedFlag = false;

  uint8_t buf[FSK_COMBINED_LEN];
  int state = radio_phy->readData(buf, FSK_COMBINED_LEN);
  radio_phy->startReceive();
  if (state != RADIOLIB_ERR_NONE) {
    return;
  }

  const uint32_t head = ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) |
                        ((uint32_t)buf[2] << 8) | buf[3];
  if ((head >> 2) == FSK_COMBINED_FLARM_TAIL) {
    uint8_t raw[FLARM_RAW_LEN];
    fsk_shift_bits(buf, 30, raw, sizeof(raw));
    flarm_process_raw(raw);
  } else if ((buf[0] >> 2) == FSK_COMBINED_ADSL_TAIL) {
    uint8_t raw[ADSL_RAW_LEN];
    fsk_shift_bits(buf, 6, raw, sizeof(raw));
    adsl_process_raw(raw);
  } else {
    fsk_unmatched++;
  }
}

static void flarm_process_raw(const uint8_t* raw) {
  flarm_rx_frames++;

  uint8_t payload[FLARM_PAYLOAD_LEN];
  flarm_manchester_decode(raw, payload);

  if (flarm_verbose_ws) {
    flarm_verbose_dump(raw, payload, (int)radio_phy->getRSSI());
  }

  // A failing CRC means the radio parameters are right but the frame was noise
  // or a collision; a failing decode points at the key schedule instead. Keeping
  // the two apart is what makes a field problem diagnosable.
  if (!flarm_check_crc(payload)) {
    flarm_crc_errors++;
    bd_stats_fsk_error();
    return;
  }

  // A frame carries the second its slots belong to and goes out 0.4 to 1.2 s
  // after that second began, so ours must not move on before 1.2 s either.
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  const time_t slotSecond = tv.tv_sec - (tv.tv_usec < 300000 ? 1 : 0);

  FlarmTarget target;
  if (!flarm_decode_payload(payload, settings.latitude, settings.longitude, slotSecond, &target)) {
    flarm_decode_fail++;
    bd_stats_fsk_error();
    if (flarm_verbose_ws) {
      flarm_debug_print(String("FLARM decode failed: ") +
                        (flarm_debug_note[0] ? flarm_debug_note
                                             : "no matching timestamp in +/-2 s"));
      int32_t offsetS = 0;
      if (flarm_find_clock_offset(payload, settings.latitude, settings.longitude, slotSecond,
                                  &offsetS)) {
        flarm_debug_print(String("FLARM: would decode with the sender's clock ") +
                          (offsetS >= 0 ? "+" : "") + offsetS + " s off ours");
      }
    }
    return;
  }
  flarm_decoded++;
  bd_stats_rx(BD_STAT_FLARM, NAN, radio_phy->getRSSI());

  if (flarm_verbose_ws) {
    char line[192];
    snprintf(line, sizeof(line),
             "FLARM ok v%u addr=%06X type=%u acft=%u %.5f/%.5f alt=%.0fm spd=%.0fkm/h climb=%.1f "
             "crs=%.0f%s%s",
             target.protoVersion, (unsigned)target.addr, target.addrType, target.aircraftType,
             target.lat, target.lon, target.altitude, target.speed, target.climb, target.course,
             target.noTrack ? " NOTRACK" : "", target.stealth ? " STEALTH" : "");
    flarm_debug_print(line);
  }

  trackingData td;
  td.vid = (uint8_t)(target.addr >> 16);
  td.fanet_id = (uint16_t)(target.addr & 0xFFFF);
  td.devId = FANET2String(td.vid, td.fanet_id);
  td.rssi = (int)radio_phy->getRSSI();
  td.snr = 0;  // GFSK has no SNR figure
  td.timestamp = time(nullptr);
  td.lat = target.lat;
  td.lon = target.lon;
  td.alt = target.altitude - geoid_separation(target.lat, target.lon);  // above sea level
  td.hdop = 0;
  td.aircraftType = flarm_to_fanet_acft(target.aircraftType);
  td.adressType = flarm_origin_prefix(target.addrType);
  td.speed = target.speed;
  td.climb = target.climb;
  td.heading = target.course;
  td.state = target.onGround ? state_Other : state_Flying;
  td.srcProto = TRACK_SRC_FLARM;
  // Both flags mean "do not publish me"; keep them locally for debugging but
  // never forward them.
  td.noTrack = target.noTrack || target.stealth;
  td.onlineTracking = !td.noTrack;
  td.nativeAircraftType = target.aircraftType;

  store_lock();
  int i = storeTrackingData(td);
  bool publish = (millis() - trackingStore[i].last_send) > 800;  // filter forwarded duplicates
  String json;
  if (publish) {
    trackingStore[i].last_send = millis();
    json = packTracking(&trackingStore[i]);
  }
  store_unlock();

  if (publish) {
    bd_ws_broadcast(json);
    if (!td.noTrack && aprs.connected()) {
      aprs_lock();
      aprs.sendTrackingData(&td);
      aprs_unlock();
    }
  }
}

// Dumps an ADS-L frame at every stage an encoder could get wrong.
static void adsl_verbose_dump(const uint8_t* raw, const uint8_t* frame, int rssi) {
  flarm_debug_print(String("ADSL raw(48) rssi=") + rssi + "dBm: " + flarm_hex(raw, ADSL_RAW_LEN));
  flarm_debug_print(String("ADSL manchester-decoded(24): ") + flarm_hex(frame, ADSL_FRAME_LEN));
  // Show both values, not just OK/MISMATCH: when they differ, the difference is
  // what tells a sender author whether the coverage or the algorithm is off.
  uint32_t rxCrc = ((uint32_t)frame[21] << 16) | ((uint32_t)frame[22] << 8) | frame[23];
  uint32_t calcCrc = adsl_crc_expected(frame);
  char hdr[192];
  snprintf(hdr, sizeof(hdr),
           "ADSL header: version=0x%02X (proto=%u sig=%u key=%u) crc rx=%06X calc=%06X %s", frame[0],
           frame[0] & 0x0F, (frame[0] >> 4) & 1, (frame[0] >> 5) & 3, (unsigned)rxCrc,
           (unsigned)calcCrc, adsl_check_crc(frame) ? "OK" : "MISMATCH");
  flarm_debug_print(hdr);
}

void handle_adsl() {
  if (radio_phy == nullptr || !receivedFlag) {
    return;
  }
  receivedFlag = false;

  uint8_t raw[ADSL_RAW_LEN];
  int state = radio_phy->readData(raw, ADSL_RAW_LEN);
  radio_phy->startReceive();  // keep listening for the rest of the window
  if (state != RADIOLIB_ERR_NONE) {
    return;
  }
  adsl_process_raw(raw);
}

static void adsl_process_raw(const uint8_t* raw) {
  adsl_rx_frames++;

  uint8_t frame[ADSL_FRAME_LEN];
  adsl_manchester_decode(raw, frame);

  if (adsl_verbose_ws) {
    adsl_verbose_dump(raw, frame, (int)radio_phy->getRSSI());
  }

  const bool crcOk = adsl_check_crc(frame);
  if (!crcOk) {
    adsl_crc_errors++;
    bd_stats_fsk_error();
    // In debug mode keep going: the payload has enough internal structure
    // (message type, address table, plausible position) to tell a broken CRC
    // apart from a broken payload. Such frames are never stored or forwarded.
    if (!adsl_verbose_ws) return;
  }

  AdslTarget target;
  if (!adsl_decode_frame(frame, &target)) {
    adsl_decode_fail++;
    // A frame whose CRC already failed was counted above.
    if (crcOk) bd_stats_fsk_error();
    if (adsl_verbose_ws) {
      flarm_debug_print(String("ADSL decode failed: ") +
                        (adsl_debug_note[0] ? adsl_debug_note : "unknown reason"));
    }
    return;
  }
  adsl_decoded++;

  trackingData td;
  td.vid = (uint8_t)(target.addr >> 16);
  td.fanet_id = (uint16_t)(target.addr & 0xFFFF);
  td.devId = FANET2String(td.vid, td.fanet_id);
  td.rssi = (int)radio_phy->getRSSI();
  td.snr = 0;  // GFSK has no SNR figure
  td.timestamp = time(nullptr);
  td.lat = target.lat;
  td.lon = target.lon;
  td.alt = target.altitude - geoid_separation(target.lat, target.lon);  // above sea level
  td.hdop = 0;
  td.aircraftType = adsl_to_fanet_acft(target.aircraftCat);
  td.adressType = adsl_origin_prefix(target.addrTable);
  td.speed = target.speed;
  td.climb = target.climb;
  td.heading = target.course;
  // Flight state 1 is explicitly "on ground"; 0 means the sender did not say.
  td.state = (target.flightState == 1) ? state_Other : state_Flying;
  td.srcProto = TRACK_SRC_ADSL;
  // ADS-L has no stealth or no-track flag - privacy is handled by using a
  // random address instead, so there is nothing to filter here.
  td.noTrack = false;
  td.onlineTracking = true;
  td.nativeAircraftType = target.aircraftCat;

  if (adsl_verbose_ws) {
    char line[208];
    snprintf(line, sizeof(line),
             "ADSL %s addr=%06X table=%u cat=%u %.5f/%.5f alt=%.0fm spd=%.0fkm/h climb=%.1f "
             "crs=%.0f%s",
             crcOk ? "ok" : "payload ok but CRC BAD (not stored)", (unsigned)target.addr,
             target.addrTable, target.aircraftCat, target.lat, target.lon, target.altitude,
             target.speed, target.climb, target.course, target.relayed ? " RELAYED" : "");
    flarm_debug_print(line);
  }

  // Only a CRC-verified frame is trustworthy enough to publish.
  if (!crcOk) return;
  bd_stats_rx(BD_STAT_ADSL, NAN, td.rssi);

  store_lock();
  int i = storeTrackingData(td);
  bool publish = (millis() - trackingStore[i].last_send) > 800;
  String json;
  if (publish) {
    trackingStore[i].last_send = millis();
    json = packTracking(&trackingStore[i]);
  }
  store_unlock();

  if (publish) {
    bd_ws_broadcast(json);
    if (aprs.connected()) {
      aprs_lock();
      aprs.sendTrackingData(&td);
      aprs_unlock();
    }
  }
}

#else  // CONFIG_BDGS_ENABLE_FSK_RX

// FLARM and ADS-L are compiled out on flash constrained targets. The rest of the
// firmware keeps calling these, so they stay as no-ops rather than being
// #ifdef'd at every call site.
bool flarm_enabled() { return false; }
bool adsl_enabled() { return false; }
bool fanet_enabled() { return true; }
void flarm_scheduler_tick() {}
uint32_t flarm_scheduler_next_delay_ms() { return UINT32_MAX; }

uint32_t flarm_rx_frames = 0, flarm_crc_errors = 0, flarm_decode_fail = 0, flarm_decoded = 0;
uint32_t adsl_rx_frames = 0, adsl_crc_errors = 0, adsl_decode_fail = 0, adsl_decoded = 0;
uint32_t flarm_switch_us_max = 0, flarm_entry_late_ms_max = 0;
uint32_t fsk_unmatched = 0;
bool fsk_combined_active() { return false; }
bool flarm_verbose_ws = false;
bool adsl_verbose_ws = false;

static bool mode_is_adsl(RadioMode) { return false; }

#endif  // CONFIG_BDGS_ENABLE_FSK_RX

// Ground positions go to OGN at most once a minute per sender.
static bool ground_aprs_due(uint8_t vid, uint16_t addr) {
  static const uint32_t kIntervalMs = 60000;
  struct Slot { uint8_t vid; uint16_t addr; uint32_t lastMs; };
  static Slot slots[16] = {};
  const uint32_t now = millis();
  Slot* oldest = &slots[0];
  for (Slot& s : slots) {
    if (s.lastMs && s.vid == vid && s.addr == addr) {
      if (now - s.lastMs < kIntervalMs) return false;
      s.lastMs = now | 1;
      return true;
    }
    if (!s.lastMs || (oldest->lastMs && (int32_t)(s.lastMs - oldest->lastMs) < 0)) oldest = &s;
  }
  *oldest = {vid, addr, now | 1};
  return true;
}

// RSSI of the last LoRa packet. RadioLib 8 reports RssiPkt on the SX126x, the
// power over the whole packet; up to 7.x it was SignalRssiPkt, the signal after
// despreading, which reads lower for weak packets (down to -127.5 dBm). The
// server picks the ground station that serves an OTA update by this value and
// gates updates below -115 dBm, and stations on both versions run side by side,
// so it stays the value it was. The SX127x reports the despread signal anyway.
static float bd_radio_packet_rssi() {
  Module* mod = (lora_module == RADIO_MODULE_SX1262 || lora_module == RADIO_MODULE_LLCC68) ? s_module : nullptr;
  if (mod) {
    uint8_t status[3] = {0, 0, 0};  // RssiPkt, SnrPkt, SignalRssiPkt
    if (mod->SPIreadStream(RADIOLIB_SX126X_CMD_GET_PACKET_STATUS, status, 3) == RADIOLIB_ERR_NONE) {
      return -0.5f * (float)status[2];
    }
  }
  return radio_phy->getRSSI();
}

void handle_fanet() {
  if (radio_phy == nullptr) {
    return;
  }

#if CONFIG_BDGS_ENABLE_FSK_RX
  if (radio_mode != RADIO_MODE_FANET) {
    if (s_fsk_proto == FSK_PROTO_COMBINED)
      handle_fsk_combined();
    else if (mode_is_adsl(radio_mode))
      handle_adsl();
    else
      handle_flarm();
    return;
  }
#endif

  if (!receivedFlag) return;
  receivedFlag = false;
  const uint32_t t_rx = s_irq_ms;

  int numBytes = radio_phy->getPacketLength();
  if (numBytes <= 0 || numBytes > 255) {
    radio_phy->startReceive();
    return;
  }

  uint8_t byteArr[256];
  int state = radio_phy->readData(byteArr, numBytes);
  radio_phy->startReceive();

  if (state == RADIOLIB_ERR_NONE) {
    fanet_rx_count++;
    bd_stats_rx(BD_STAT_FANET, radio_phy->getSNR(), bd_radio_packet_rssi());
  } else if (state == RADIOLIB_ERR_CRC_MISMATCH) {
    ESP_LOGD(TAG, "FANET CRC error");
    bd_stats_crc_error();
    return;
  } else {
    ESP_LOGD(TAG, "FANET read failed, code %d", state);
    return;
  }

  bd_board_led_blink(20);
  bd_repeat_note(byteArr, (size_t)numBytes, radio_phy->getSNR(), bd_radio_packet_rssi());

  fanet_header* header = (fanet_header*)byteArr;
  bd_diag_note_packet(header->vendor, header->address, header->type, bd_radio_packet_rssi(), radio_phy->getSNR());
  // The night plan learns the stations' rhythms all day, from what is received
  // anyway - so it is ready at sunset.
  const uint32_t sender_id = ((uint32_t)header->vendor << 16) | header->address;
  if (header->type == FANET_PCK_TYPE_WEATHER) {
    sched_note_weather(sender_id, t_rx);
  } else if (header->type == FANET_PCK_TYPE_HW_INFO) {
    sched_note_hwinfo(sender_id, t_rx);
  }
  if (header->type == FANET_PCK_TYPE_WEATHER) {
    weatherData wd;
    if (unpack_weatherdata(byteArr, (size_t)numBytes, &wd, radio_phy->getSNR(),
                           bd_radio_packet_rssi())) {
      store_lock();
      int i = storeWeatherData(wd);
      bool publish = (millis() - weatherStore[i].last_send) > 3000;  // filter duplicates
      String json;
      float lat = 0, lon = 0;
      if (publish) {
        weatherStore[i].last_send = millis() + 2;
        json = packWeather(&weatherStore[i]);
        lat = weatherStore[i].lat;
        lon = weatherStore[i].lon;
      }
      weatherData forwardCopy;
      if (publish) forwardCopy.assign(weatherStore[i]);
      store_unlock();

      if (publish) {
        bd_ws_broadcast(json);

        // check if distance is within 300km
        if (distance(settings.latitude, settings.longitude, lat, lon) < 300) {
          if (wifiConnected && settings.sendBreezedude) {
            send_wd_to_frontend(&forwardCopy);
          }
          if (settings.sendAPRS && aprs.connected()) {
            aprs_lock();
            bool sent = aprs.sendWeatherData(&wd);
            aprs_unlock();
            if (!sent) ESP_LOGW(TAG, "APRS submit weather failed");
          }
        }
      }
    } else {
      bd_stats_decode_fail();
    }
  }

  else if (header->type == FANET_PCK_TYPE_NAME) {
    char name[64];
    size_t nameLen = (size_t)numBytes > 4 ? (size_t)numBytes - 4 : 0;
    if (nameLen > sizeof(name) - 1) nameLen = sizeof(name) - 1;
    memset(name, '\0', sizeof(name));
    memcpy(name, &byteArr[4], nameLen);
    setDeviceName(header->vendor, header->address, name);

    // filter forwarded duplicates (3s window per device)
    static struct {
      uint8_t vid;
      uint16_t fid;
      uint32_t last_send;
    } nameDedup[MAX_DEVICES] = {};
    uint32_t now_ms = millis();
    int slot = -1, free_slot = -1;
    for (int i = 0; i < MAX_DEVICES; i++) {
      if (nameDedup[i].last_send && nameDedup[i].vid == header->vendor &&
          nameDedup[i].fid == header->address) {
        slot = i;
        break;
      }
      if (!nameDedup[i].last_send && free_slot < 0) free_slot = i;
    }
    bool name_is_dup = (slot >= 0) && (now_ms - nameDedup[slot].last_send < 3000);
    if (!name_is_dup) {
      int use = (slot >= 0) ? slot : free_slot;
      if (use >= 0) nameDedup[use] = {(uint8_t)header->vendor, (uint16_t)header->address, now_ms};
      if (settings.sendAPRS && aprs.connected()) {
        aprs_lock();
        aprs.sendNameData(FANET2String(header->vendor, header->address), name,
                          radio_phy->getSNR());
        aprs_unlock();
      }
    }
  }

  else if (header->type == FANET_PCK_TYPE_HW_INFO) {
    hwInfoData hi;
    if (unpack_hwinfo_t0a(byteArr, numBytes, &hi, bd_radio_packet_rssi(), radio_phy->getSNR())) {
      // First, the sensor only listens for 300 ms: everything below may take longer.
      ota_gs_hold(hi);
      store_lock();
      int hi_idx = storeHwInfoData(hi);
      bool publish = (millis() - hwInfoStore[hi_idx].last_send) > 3000;
      if (publish) hwInfoStore[hi_idx].last_send = millis();
      store_unlock();

      if (publish) {
        bd_ws_broadcast(packHwInfo(&hi));
        if (wifiConnected && settings.sendBreezedude) {
          send_hwinfo_to_frontend(&hi);
        }
        ota_gs_note_hwinfo(hi);
        // Only HW_INFO type 2 guarantees the sender remains in RX mode afterwards.
        if (hi.rawAfterBuildDate[0] == 2) {
          ota_gs_try_update(hi);
          config_gs_try_update(hi);
        }
      }
    } else {
      bd_stats_decode_fail();
    }
  }

  else if (header->type == FANET_PCK_TYPE_TRACKING) {
    trackingData td;
    if (unpack_trackingdata(byteArr, &td, bd_radio_packet_rssi(), radio_phy->getSNR())) {
      store_lock();
      int i = storeTrackingData(td);  // sort and get position
      bool publish = (millis() - trackingStore[i].last_send) > 800;
      String json;
      if (publish) {
        trackingStore[i].last_send = millis();
        json = packTracking(&trackingStore[i]);  // complete set including name
      }
      store_unlock();

      if (publish) {
        bd_ws_broadcast(json);
        if (aprs.connected()) {
          aprs_lock();
          aprs.sendTrackingData(&td);
          aprs_unlock();
        }
      }
    } else {
      bd_stats_decode_fail();
    }
  }

  else if (header->type == FANET_PCK_TYPE_GROUND_TRACKING) {
    trackingData td;
    if (unpack_ground_trackingdata(byteArr, &td, bd_radio_packet_rssi(), radio_phy->getSNR())) {
      store_lock();
      int i = storeTrackingData(td);
      bool publish = (millis() - trackingStore[i].last_send) > 800;
      String json;
      if (publish) {
        trackingStore[i].last_send = millis();
        json = packTracking(&trackingStore[i]);
      }
      store_unlock();

      if (publish) bd_ws_broadcast(json);
      // Walking: the pilot after a landing - or after a crash, which the beacon
      // cannot tell apart, so both go to OGN, once a minute as the OGN
      // publishing guide asks for aircraft on the ground (section 9). Vehicles
      // and the other states stay off the feed.
      if (td.state == state_Walking && ground_aprs_due(td.vid, td.fanet_id) && aprs.connected()) {
        aprs_lock();
        aprs.sendGroundTrackingData(&td);
        aprs_unlock();
      }
    } else {
      bd_stats_decode_fail();
    }
  }
}

// Samples the channel RSSI between packets: the noise floor the receiver has to
// beat. Only in FANET (LoRa) mode, and only while no packet is pending - a
// sample taken during a reception would measure that packet instead.
static volatile float s_noise_floor_dbm = NAN;

static void sample_noise_floor() {
  static uint32_t lastSampleMs = 0;
  if (radio_phy == nullptr || radio_mode != RADIO_MODE_FANET || s_rx_asleep || receivedFlag) return;
  if (lastSampleMs != 0 && millis() - lastSampleMs < 10000) return;
  lastSampleMs = millis();

  float rssi = NAN;
  switch (lora_module) {
    case RADIO_MODULE_SX1276:
      rssi = radio_sx1276->getRSSI(false, true);
      break;
    case RADIO_MODULE_LLCC68:
      rssi = radio_llcc68->getRSSI(false);
      break;
    case RADIO_MODULE_SX1262:
      rssi = radio_sx1262->getRSSI(false);
      break;
    default:
      return;
  }
  bd_stats_noise(rssi);
  if (!isfinite(rssi)) return;
  s_noise_floor_dbm = isnan(s_noise_floor_dbm) ? rssi : s_noise_floor_dbm + 0.1f * (rssi - s_noise_floor_dbm);
}

float bd_radio_noise_floor() { return s_noise_floor_dbm; }

// --- task -------------------------------------------------------------------
void bd_radio_lock() {
  if (s_radio_mutex) xSemaphoreTakeRecursive(s_radio_mutex, portMAX_DELAY);
}

void bd_radio_unlock() {
  if (s_radio_mutex) xSemaphoreGiveRecursive(s_radio_mutex);
}

void bd_radio_notify() {
  if (s_radio_task) xTaskNotifyGive(s_radio_task);
}

// Night mode: the transceiver sleeps unless a weather station's packet is due
// or the hourly scan is running. Returns how long that plan holds.
static uint32_t night_radio_plan() {
  const bool night = radio_phy != nullptr && radio_mode == RADIO_MODE_FANET && bd_night_active();
  if (!night) {
    if (s_rx_asleep) {
      radio_phy->startReceive();
      s_rx_asleep = false;
      ESP_LOGI(TAG, "night mode over, receiving continuously");
    }
    return UINT32_MAX;
  }
  const uint32_t now = millis();
  if (sched_rx_wanted(now)) {
    if (s_rx_asleep) {
      radio_phy->startReceive();  // wakes the transceiver
      s_rx_asleep = false;
    }
  } else if (!s_rx_asleep && !receivedFlag) {
    if (lora_module == RADIO_MODULE_SX1262 || lora_module == RADIO_MODULE_LLCC68) {
      // Pending IRQ flags would keep DIO1 high through the sleep.
      radio_phy->clearIrqFlags(0xFFFF);
      static_cast<SX126x*>(radio_phy)->sleep(true);  // warm start, keeps the configuration
    } else {
      radio_phy->sleep();
    }
    s_rx_asleep = true;
  }
  const uint32_t next = sched_next_deadline(now);
  return next == SCHED_NO_DEADLINE ? UINT32_MAX : next;
}

bool bd_radio_night_sleeping() { return s_rx_asleep; }

static void radio_task(void*) {
  for (;;) {
    uint32_t next = flarm_scheduler_next_delay_ms();
    const uint32_t repeatNext = bd_repeat_next_delay_ms();
    if (repeatNext < next) next = repeatNext;
    bd_radio_lock();
    const uint32_t nightNext = night_radio_plan();
    bd_radio_unlock();
    if (nightNext < next) next = nightNext;
    // Without an FSK schedule there is nothing to wake up for except a packet.
    // The ceiling only exists so a settings change is picked up even if the
    // notification was missed.
    TickType_t wait = pdMS_TO_TICKS(next == UINT32_MAX ? 10000 : next);
    if (wait == 0) wait = 1;

    receivedFlag.arm();
    ulTaskNotifyTake(pdTRUE, wait);

    bd_radio_lock();
    handle_fanet();
    bd_repeat_tick();
    flarm_scheduler_tick();
    sample_noise_floor();
    bd_radio_unlock();
  }
}

bool bd_radio_start() {
  s_radio_mutex = xSemaphoreCreateRecursiveMutex();

  if (!init_lora_radio()) {
    ESP_LOGW(TAG, "no radio module found - continuing without LoRa");
    return false;
  }

  int state = radio_phy->startReceive();
  if (state != RADIOLIB_ERR_NONE) {
    ESP_LOGE(TAG, "startReceive failed, code %d", state);
    radio_phy = nullptr;
    return false;
  }

  irq_pin_setup();
  radio_pins_keep_state_in_sleep();

  // Priority above the network stack: a missed FLARM window cannot be caught up,
  // a delayed HTTP response can.
  // The LoRa OTA gateway (ota_gs, config_gs) runs inside this task: backend
  // queries, manifest JSON and the whole sensor transfer. 5 KB overflowed.
  xTaskCreate(radio_task, "radio", 8192, nullptr, 6, &s_radio_task);
  return true;
}
