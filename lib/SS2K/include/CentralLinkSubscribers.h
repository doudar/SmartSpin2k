/*
 * Copyright (C) 2020  Anthony Doud & Joel Baranick
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#pragma once

#include <cstddef>
#include <cstdint>

/*
 * Subscriptions from a client on a Bluetooth link the SmartSpin2K opened itself.
 *
 * The SmartSpin2K connects out to sensors (power meter, heart rate). When one of those is a tablet, an app on that
 * tablet reaches the SmartSpin2K's own services over the same link (Android shares one link per device pair). The
 * NimBLE wrapper only records subscriptions for links that came in through advertising, so a client on a link the
 * SmartSpin2K opened could write to the control point but never got a notification or indication back. This table
 * records those subscriptions so the server can send to them as well.
 *
 * Plain fixed-size storage, no locking: the caller guards it (it is filled from the Bluetooth host task and read from the
 * update loop).
 */
template <size_t Capacity>
class CentralLinkSubscribers {
 public:
  static constexpr uint16_t kNone = 0xffff;

  struct Entry {
    uint16_t connHandle = kNone;
    uint16_t attrHandle = 0;
    bool notify         = false;
    bool indicate       = false;
  };

  /** A client switched notifications/indications for [attrHandle] on or off. False when the table is full. */
  bool update(uint16_t connHandle, uint16_t attrHandle, bool notify, bool indicate) {
    Entry* freeSlot = nullptr;
    for (auto& e : entries) {
      if (e.connHandle == connHandle && e.attrHandle == attrHandle) {
        if (!notify && !indicate) {
          e = Entry{};
        } else {
          e.notify   = notify;
          e.indicate = indicate;
        }
        return true;
      }
      if (freeSlot == nullptr && e.connHandle == kNone) freeSlot = &e;
    }
    if (!notify && !indicate) return true;  // nothing to forget
    if (freeSlot == nullptr) return false;
    *freeSlot = Entry{connHandle, attrHandle, notify, indicate};
    return true;
  }

  /** The link went away: forget everything it subscribed to. */
  void removeConnection(uint16_t connHandle) {
    for (auto& e : entries) {
      if (e.connHandle == connHandle) e = Entry{};
    }
  }

  /**
   * The subscribers to [attrHandle], copied out so they can be sent to without holding the caller's lock. A subscriber
   * with notifications on gets a notification; one with only indications gets an indication.
   */
  size_t collect(uint16_t attrHandle, uint16_t* connHandles, bool* useIndication, size_t max) const {
    size_t n = 0;
    for (const auto& e : entries) {
      if (n >= max) break;
      if (e.connHandle == kNone || e.attrHandle != attrHandle) continue;
      connHandles[n]   = e.connHandle;
      useIndication[n] = !e.notify && e.indicate;
      n++;
    }
    return n;
  }

  /** Still subscribed (checked again right before a send: the link may have gone, and its handle been reused). */
  bool contains(uint16_t connHandle, uint16_t attrHandle) const {
    for (const auto& e : entries) {
      if (e.connHandle == connHandle && e.attrHandle == attrHandle) return true;
    }
    return false;
  }

  size_t size() const {
    size_t n = 0;
    for (const auto& e : entries) {
      if (e.connHandle != kNone) n++;
    }
    return n;
  }

 private:
  Entry entries[Capacity];
};
