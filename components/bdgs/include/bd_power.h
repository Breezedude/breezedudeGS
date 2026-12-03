// Power management: dynamic frequency scaling, automatic light sleep, battery
// monitoring and the scheduled deep-sleep window.
//
// Light sleep is what this port is for. It works because every task blocks:
// the radio task on the DIO1 interrupt, the net and housekeeping tasks on a
// notification, the web server on its sockets. The idle task then powers the
// CPU down and the chip wakes on a LoRa packet, a WiFi beacon or the next
// scheduler deadline.
#pragma once

#include <Arduino.h>

void bd_power_init();
// Battery, sleep schedule, PM locks and the rollback confirmation. Called by
// the housekeeping task on every wake-up; does its work every five seconds.
void bd_power_tick();

float getBatteryVoltage();
void configureTimeZoneFromLocation();

// On a deep-sleep wake with a depleted battery, go straight back to sleep
// instead of bringing up radio and WiFi.
void handleLowBatteryAtStartup();

// Holds off light sleep while something latency critical is running (firmware
// upload, LoRa OTA session). Reference counted.
void bd_power_hold_awake(bool hold);

// Keeps the CPU at its full clock. Without a lock the clock follows what the
// drivers ask for: 160 MHz while WiFi is awake, 40 MHz while it sleeps, and
// code then takes four times as long. Not reference counted; one user, the
// sensor update, whose timing against the sensor is a matter of milliseconds.
void bd_power_full_speed(bool on);

// Time spent in light sleep since boot, in microseconds. The clock drifts
// mostly then (it runs on the internal RC oscillator), see bd_net.cpp.
int64_t bd_power_slept_us();

// Human readable reason the station is (not) sleeping, for the web UI.
String bd_power_state_text();
