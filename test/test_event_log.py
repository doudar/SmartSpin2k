"""Run the production event log against in-memory NVS and decode the result with the dump reader."""
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from read_event_log import describe, read_events  # noqa: E402

FAKES = r'''
#pragma once
#include <cstdint>
#include <cstddef>
#include <ctime>
#include <map>
#include <string>
#define SS2K_LOGE(tag, ...) ((void)tag)
enum { ESP_OK, ESP_ERR_NVS_NOT_FOUND, NVS_ERROR, NVS_READWRITE };
using nvs_handle_t = int;
inline std::map<std::string, uint64_t> flash;
inline int writes = 0, erases = 0;
inline bool failRead = false, failWrite = false;
inline int nvs_open(const char* name, int, int* handle) { *handle = 1; return std::string(name) == "ss2k-events" ? ESP_OK : NVS_ERROR; }
inline void nvs_close(int) {}
inline int nvs_get_u64(int, const char* key, uint64_t* out) {
  if (failRead) return NVS_ERROR;
  auto it = flash.find(key);
  if (it == flash.end()) return ESP_ERR_NVS_NOT_FOUND;
  *out = it->second;
  return ESP_OK;
}
inline int nvs_set_u64(int, const char* key, uint64_t value) {
  if (failWrite) return NVS_ERROR;
  flash[key] = value;
  ++writes;
  return ESP_OK;
}
inline int nvs_erase_all(int) { flash.clear(); ++erases; return ESP_OK; }
inline int nvs_commit(int) { return ESP_OK; }
inline int64_t uptime = 0;
inline int64_t esp_timer_get_time() { return uptime; }
inline time_t clockTime = 0;
inline time_t fakeTime(time_t*) { return clockTime; }
#define time(p) fakeTime(p)
'''

PROGRAM = r'''
#include "EventLog.cpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
using namespace EventLog;
constexpr int64_t second = 1000000;
void reboot() {
  loaded = false;
  sequence = 0;
  events.next = failures.next = 0;
  changedSettings = heldFailures = writtenFailures = 0;
  lastFailure = uptime = 0;
}
uint64_t newest() {
  uint64_t best = 0;
  for (auto& item : flash) if (!best || item.second >> 44 > best >> 44) best = item.second;
  return best;
}
unsigned detail(uint64_t e) { return e >> 37 & 127; }
void clean() { flash.clear(); reboot(); writes = 0; }
void dump() { for (auto& item : flash) printf("%s %llu\n", item.first.c_str(), (unsigned long long)item.second); }

int main(int argc, char** argv) {
  // Nothing is written until something happens.
  flush(); tick(); flush(true);
  assert(writes == 0);

  // Wrap around, across a reboot after every event: always the latest 16, in order.
  for (unsigned i = 1; i <= 40; ++i) {
    assert(record(Event::PairingAdded));
    reboot();
    unsigned kept = 0;
    for (auto& item : flash) { assert(item.second >> 44 > (i > 16 ? i - 16 : 0) && item.second >> 44 <= i); ++kept; }
    assert(kept == (i < 16 ? i : 16) && writes == int(i));
  }

  // A flood of failed unlocks costs four writes, then one an hour, and leaves other events alone.
  const auto before = flash;
  writes = 0;
  for (int i = 0; i < 10000; ++i) { uptime += second / 10; unlockFailed(); tick(); }
  assert(writes == 4 && detail(newest()) == 1);
  uptime += 3600 * second; tick(); tick();
  assert(writes == 5 && detail(newest()) == 127);
  uptime += 3600 * second; tick();
  assert(writes == 5);  // Nothing held, nothing written.
  unlockFailed();
  assert(writes == 6 && detail(newest()) == 1);
  unlockFailed();
  assert(writes == 6);
  flush();
  assert(writes == 6);
  flush(true);  // A reboot must not lose the held failure.
  assert(writes == 7);
  for (auto& item : before) assert(flash[item.first] == item.second);
  for (int boot = 0; boot < 20; ++boot) { reboot(); unlockFailed(); }
  assert(flash.size() == 32);
  for (auto& item : before) assert(flash[item.first] == item.second);

  // Full storage must not turn a flood into a retry loop, and the count is kept.
  clean();
  failWrite = true;
  for (int i = 0; i < 50; ++i) unlockFailed();
  assert(heldFailures == 50 && writtenFailures == 4 && writes == 0);
  assert(!record(Event::PairingAdded));
  failWrite = false;
  uptime += 3600 * second; tick();
  assert(writes == 1 && detail(newest()) == 50 && newest() >> 44 == 1);

  // Unreadable storage must not restart numbering or overwrite an entry.
  reboot();
  const auto intact = flash;
  failRead = true;
  assert(!record(Event::PairingAdded) && flash == intact);
  failRead = false;
  assert(record(Event::PairingAdded) && newest() >> 44 == 2);

  // Sequence wrap keeps overwriting the oldest entry.
  clean();
  loaded = true; sequence = 0xFFFFF - 10;
  for (int i = 0; i < 20; ++i) { assert(record(Event::PairingAdded)); reboot(); }
  assert(flash.size() == 16);
  for (auto& item : flash) assert(((item.second >> 44) - (0xFFFFF - 5)) % 0x100000 < 16);
  if (argc > 1 && !strcmp(argv[1], "wrap")) { dump(); return 0; }

  // Factory reset leaves exactly one entry.
  clean();
  record(Event::PairingAdded); settingChanged(WiFi); unlockFailed();
  assert(reset() && flash.size() == 1 && newest() >> 44 == 1);
  flush(true);
  assert(flash.size() == 1);

  // One save is one entry, however many settings it changed.
  uptime = 90 * second;
  settingChanged(WiFi); settingChanged(WiFi); settingChanged(HeartMonitor);
  flush(); flush();
  clockTime = 1798135200;  // 2026-12-24 18:00:00 UTC
  record(Event::PairingRemoved, 1);
  unlockFailed();
  record(Event::FirmwareInstalled);
  dump();
}
'''


def nvs_dump(lines):
    """Lay entries out as ESP-IDF does, with an erased item, a multi-entry blob and another namespace."""
    page = bytearray(b"\xff" * 4096)
    struct.pack_into("<I", page, 0, 0xFFFFFFFE)
    index = 0

    def put(namespace, kind, key, data, state=0b10, payload=b""):
        nonlocal index
        span = 1 + len(payload) // 32
        entry = struct.pack("<BBBBI16s8s", namespace, kind, span, 0xFF, 0, key.encode(), data)
        for chunk in range(span):
            page[64 + index * 32:96 + index * 32] = (entry + payload)[chunk * 32:chunk * 32 + 32]
            page[32 + index // 4] &= ~((state ^ 3) << (index % 4 * 2)) & 0xFF
            index += 1

    put(0, 1, "ss2k-pairs", bytes([1]) + b"\xff" * 7)
    put(0, 1, "ss2k-events", bytes([2]) + b"\xff" * 7)
    # A blob whose data looks like one of our entries must be skipped.
    decoy = struct.pack("<BBBBI16sQ", 2, 8, 1, 0xFF, 0, b"e00", 999 << 44)
    put(1, 0x42, "key0", struct.pack("<HHI", 32, 0xFFFF, 0), payload=decoy)
    put(1, 8, "e01", struct.pack("<Q", 998 << 44))
    put(2, 8, "e00", struct.pack("<Q", 997 << 44), state=0)
    for line in lines:
        key, value = line.split()
        put(2, 8, key, struct.pack("<Q", int(value)))
    return bytes(page) + b"\xff" * 4096


class TestEventLog(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("g++")
        assert compiler, "g++ is required"
        cls.directory = tempfile.TemporaryDirectory(prefix="ss2k-event-log-")
        cls.addClassCleanup(cls.directory.cleanup)
        temp = Path(cls.directory.name)
        # Copied so quoted includes resolve to the fakes rather than the firmware headers.
        shutil.copy(ROOT / "src/EventLog.cpp", temp)
        shutil.copy(ROOT / "include/EventLog.h", temp)
        for name in ("SS2KLog.h", "esp_timer.h", "nvs.h"):
            (temp / name).write_text('#include "fakes.h"\n', encoding="utf-8")
        (temp / "fakes.h").write_text(FAKES, encoding="utf-8")
        (temp / "test.cpp").write_text(PROGRAM, encoding="utf-8")
        cls.exe = temp / "test.exe"
        subprocess.run([compiler, "-std=c++17", "-Wall", "-Werror", "-I" + str(temp), str(temp / "test.cpp"), "-o", str(cls.exe)], check=True)

    def entries(self, *arguments):
        output = subprocess.run([str(self.exe), *arguments], check=True, capture_output=True, text=True).stdout
        return read_events(nvs_dump(output.splitlines()))

    def test_retention_limits_and_decoding(self):
        self.assertEqual([describe(event).split(None, 1)[1] for event in self.entries()], [
            "0 s after boot            factory reset",
            "90 s after boot           settings changed: WiFi, heart monitor",
            "2026-12-24 18:00:00 UTC   pairing removed (replaced by a newer pairing)",
            "2026-12-24 18:00:00 UTC   unlock failed (1)",
            "2026-12-24 18:00:00 UTC   firmware installed",
        ])

    def test_reader_orders_entries_across_the_sequence_wrap(self):
        numbers = [event["sequence"] for event in self.entries("wrap")]
        self.assertEqual(numbers, [(0xFFFFF - 5 + i) % 0x100000 for i in range(16)])


if __name__ == "__main__":
    unittest.main()
