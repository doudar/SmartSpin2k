/*
 * Copyright (C) 2020  Anthony Doud & Joel Baranick
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "EventLog.h"
#include "SS2KLog.h"

#include <algorithm>
#include <ctime>
#include <esp_timer.h>
#include <mutex>
#include <nvs.h>

#define EVENT_LOG_TAG "EventLog"

namespace {
// Each entry is one u64, the smallest unit NVS writes (32 bytes of flash).
//   bits 0-31   UTC seconds if bit 32 is set, otherwise seconds since boot
//   bits 33-36  event, bits 37-43 detail, bits 44-63 sequence number
constexpr char nvsNamespace[]    = "ss2k-events";
constexpr unsigned ringSize      = 16;
constexpr uint32_t sequenceMask  = 0xFFFFF;
constexpr uint8_t maximumDetail  = 127;
constexpr time_t earliestUtc     = 1767225600;  // 2026-01-01. Anything earlier means the clock is not set.
constexpr uint8_t bootFailures   = 4;           // Unlock failures written singly after each boot.
constexpr int64_t failureSpacing = 3600LL * 1000000;

// Unlock failures have their own ring so they cannot push out other events.
struct Ring {
  char prefix;
  unsigned next;
} events{'e', 0}, failures{'f', 0};

std::mutex mutex;
bool loaded             = false;
uint32_t sequence       = 0;
uint8_t changedSettings = 0;
uint8_t heldFailures    = 0;
uint8_t writtenFailures = 0;
int64_t lastFailure     = 0;

struct Nvs {
  nvs_handle_t handle{};
  ~Nvs() {
    if (handle) nvs_close(handle);
  }
  bool open() { return nvs_open(nvsNamespace, NVS_READWRITE, &handle) == ESP_OK; }
};

struct Key {
  char text[4];
  Key(char prefix, unsigned slot) : text{prefix, char('0' + slot / 10), char('0' + slot % 10), '\0'} {}
};

// Sequence numbers wrap, so compare them by distance.
bool newer(uint32_t a, uint32_t b) { return a != b && ((a - b) & sequenceMask) <= sequenceMask / 2; }

bool load(Nvs& db) {
  if (loaded) return true;
  uint32_t newest = 0;
  bool any        = false;
  for (Ring* ring : {&events, &failures}) {
    uint32_t newestInRing = 0;
    bool anyInRing        = false;
    ring->next            = 0;
    for (unsigned slot = 0; slot < ringSize; ++slot) {
      uint64_t entry = 0;
      const auto err = nvs_get_u64(db.handle, Key(ring->prefix, slot).text, &entry);
      if (err == ESP_ERR_NVS_NOT_FOUND) continue;
      if (err != ESP_OK) return false;
      const uint32_t number = entry >> 44;
      if (!anyInRing || newer(number, newestInRing)) {
        newestInRing = number;
        ring->next   = (slot + 1) % ringSize;
      }
      anyInRing = true;
    }
    if (anyInRing && (!any || newer(newestInRing, newest))) newest = newestInRing;
    any |= anyInRing;
  }
  sequence = newest;
  loaded   = true;
  return true;
}

bool write(EventLog::Event event, uint8_t detail) {
  Nvs db;
  if (!db.open() || !load(db)) {
    SS2K_LOGE(EVENT_LOG_TAG, "Event storage unavailable");
    return false;
  }
  const time_t utc      = time(nullptr);
  const bool synced     = utc >= earliestUtc;
  const uint32_t number = (sequence + 1) & sequenceMask;
  uint64_t entry        = synced ? static_cast<uint32_t>(utc) : static_cast<uint32_t>(esp_timer_get_time() / 1000000);
  entry |= uint64_t(synced) << 32 | uint64_t(event) << 33 | uint64_t(std::min(detail, maximumDetail)) << 37 | uint64_t(number) << 44;
  Ring& ring = event == EventLog::Event::UnlockFailed ? failures : events;
  if (nvs_set_u64(db.handle, Key(ring.prefix, ring.next).text, entry) != ESP_OK || nvs_commit(db.handle) != ESP_OK) {
    SS2K_LOGE(EVENT_LOG_TAG, "Event %u was not saved", static_cast<unsigned>(event));
    return false;
  }
  sequence  = number;
  ring.next = (ring.next + 1) % ringSize;
  return true;
}

void writeFailures() {
  // A failed write counts against the limit too, so full storage is not retried in a loop.
  lastFailure = esp_timer_get_time();
  if (writtenFailures < bootFailures) ++writtenFailures;
  if (write(EventLog::Event::UnlockFailed, heldFailures)) heldFailures = 0;
}

bool failureAllowed() { return writtenFailures < bootFailures || esp_timer_get_time() - lastFailure >= failureSpacing; }
}  // namespace

bool EventLog::record(Event event, uint8_t detail) {
  std::lock_guard<std::mutex> lock(mutex);
  return write(event, detail);
}

void EventLog::unlockFailed() {
  std::lock_guard<std::mutex> lock(mutex);
  if (heldFailures < maximumDetail) ++heldFailures;
  if (failureAllowed()) writeFailures();
}

void EventLog::settingChanged(Setting setting) {
  std::lock_guard<std::mutex> lock(mutex);
  changedSettings |= setting;
}

void EventLog::flush(bool rebooting) {
  std::lock_guard<std::mutex> lock(mutex);
  if (changedSettings && write(Event::SettingsChanged, changedSettings)) changedSettings = 0;
  if (rebooting && heldFailures) writeFailures();
}

void EventLog::tick() {
  std::lock_guard<std::mutex> lock(mutex);
  if (heldFailures && failureAllowed()) writeFailures();
}

bool EventLog::reset() {
  std::lock_guard<std::mutex> lock(mutex);
  {
    Nvs db;
    if (!db.open() || nvs_erase_all(db.handle) != ESP_OK || nvs_commit(db.handle) != ESP_OK) return false;
  }
  loaded          = false;
  changedSettings = heldFailures = 0;
  return write(Event::FactoryReset, 0);
}
