#!/usr/bin/env python3
"""Print the trainer's event log from a USB dump of its NVS partition.

ESP32:    esptool --chip esp32 read-flash 0x9000 0x5000 nvs.bin
ESP32-S3: esptool --chip esp32s3 read-flash 0x9000 0x10000 nvs.bin
Then:     python scripts/read_event_log.py nvs.bin

The dump also holds pairing keys. Keep it private and delete it afterwards.
"""
import argparse
from datetime import datetime, timezone
from pathlib import Path
import struct
import sys

PAGE = 4096
ENTRY = 32
NAMESPACE = "ss2k-events"
U8, U64 = 0x01, 0x08
WRITTEN = 0b10
LIVE_PAGES = (0xFFFFFFFE, 0xFFFFFFFC, 0xFFFFFFF8)  # active, full, freeing
EVENTS = {1: "factory reset", 2: "pairing added", 3: "pairing removed", 4: "unlock failed", 5: "settings changed", 6: "firmware installed"}
SETTINGS = ("WiFi", "power meter", "heart monitor", "UDP logging")


def items(dump):
    """Yield (namespace index, type, key, data) for every live single-entry NVS item."""
    for base in range(0, len(dump) - PAGE + 1, PAGE):
        page = dump[base:base + PAGE]
        if struct.unpack_from("<I", page)[0] not in LIVE_PAGES:
            continue
        index = 0
        while index < 126:
            state = page[32 + index // 4] >> (index % 4 * 2) & 3
            entry = page[64 + index * ENTRY:64 + (index + 1) * ENTRY]
            if state != WRITTEN:
                index += 1
                continue
            namespace, kind, span = entry[0], entry[1], entry[2]
            yield namespace, kind, entry[8:24].split(b"\0")[0].decode("ascii", "replace"), entry[24:32]
            index += max(span, 1)  # Skip the data of strings and blobs.


def read_events(dump):
    """Return decoded events, oldest first."""
    found = list(items(dump))
    owners = [data[0] for namespace, kind, key, data in found if namespace == 0 and kind == U8 and key == NAMESPACE]
    events = {}
    for namespace, kind, key, data in found:
        if namespace in owners and kind == U64:
            value = struct.unpack("<Q", data)[0]
            events[value >> 44] = {
                "sequence": value >> 44,
                "event": value >> 33 & 15,
                "detail": value >> 37 & 127,
                "utc": bool(value >> 32 & 1),
                "time": value & 0xFFFFFFFF,
            }
    ordered = [events[number] for number in sorted(events)]
    # Sequence numbers wrap at 2^20. A gap of half the range marks the wrap.
    for i in range(1, len(ordered)):
        if ordered[i]["sequence"] - ordered[i - 1]["sequence"] > 0x7FFFF:
            return ordered[i:] + ordered[:i]
    return ordered


def describe(event):
    when = (datetime.fromtimestamp(event["time"], timezone.utc).strftime("%Y-%m-%d %H:%M:%S UTC") if event["utc"]
            else f"{event['time']} s after boot")
    name = EVENTS.get(event["event"], f"unknown event {event['event']}")
    detail = event["detail"]
    if event["event"] == 3:
        name += " (replaced by a newer pairing)" if detail else " (Forget)"
    elif event["event"] == 4:
        name += f" ({detail}{' or more' if detail == 127 else ''})"
    elif event["event"] == 5:
        name += ": " + ", ".join(text for bit, text in enumerate(SETTINGS) if detail >> bit & 1)
    return f"{event['sequence']:>7}  {when:<24}  {name}"


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("dump", type=Path, help="binary dump of the NVS partition")
    dump = parser.parse_args().dump.read_bytes()
    if not dump or len(dump) % PAGE:
        sys.exit("Not an NVS partition dump: the size must be a multiple of 4096 bytes.")
    events = read_events(dump)
    if not events:
        sys.exit("No events found.")
    print("\n".join(describe(event) for event in events))


if __name__ == "__main__":
    main()
