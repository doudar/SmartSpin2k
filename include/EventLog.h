/*
 * Copyright (C) 2020  Anthony Doud & Joel Baranick
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#pragma once

#include <cstdint>

// A short history of pairing, access and settings changes, kept in NVS across
// power cycles. Flash is written only when an event happens.
namespace EventLog {
// Stored values. scripts/read_event_log.py names them; never renumber.
enum class Event : uint8_t {
  FactoryReset      = 1,
  PairingAdded      = 2,
  PairingRemoved    = 3,  // detail: 0 = Forget, 1 = replaced by a newer pairing
  UnlockFailed      = 4,  // detail: number of failures covered, at most 127
  SettingsChanged   = 5,  // detail: Setting bits
  FirmwareInstalled = 6,
};
enum Setting : uint8_t { WiFi = 1, PowerMeter = 2, HeartMonitor = 4, UdpLogging = 8 };

bool record(Event event, uint8_t detail = 0);
void unlockFailed();           // Rate limited: unpaired clients can trigger it at will.
void settingChanged(Setting);  // Held in RAM until flush(), so one save is one entry.
void flush(bool rebooting = false);  // Writes held setting changes, and held unlock failures before a reboot.
void tick();                   // Writes held unlock failures once the rate limit allows.
bool reset();                  // Erases the history and records the factory reset.
}  // namespace EventLog
