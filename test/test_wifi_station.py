"""Exercise production WiFi startup and retry with fake Arduino WiFi peripherals."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

FAKES = r'''
#pragma once
#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>
#define CONFIG_ESP_WIFI_SOFTAP_SUPPORT 1
#define DEVICE_NAME "SmartSpin2k"
#define SS2K_LOG(tag, ...) do { (void)tag; ++logs; } while (0)
inline int logs = 0;
inline uint32_t now = 0;
inline uint32_t millis() { return now; }
inline void configTime(long, int, const char*) {}
inline void refreshBLEAdvertisementIp() {}
struct Text { const char* c_str() const { return ""; } };
struct IPAddress {
  uint32_t value = 0;
  bool operator==(const IPAddress& o) const { return value == o.value; }
  bool operator!=(const IPAddress& o) const { return value != o.value; }
  Text toString() const { return {}; }
};
enum { WIFI_OFF, WIFI_STA, WL_CONNECTED, WL_DISCONNECTED, WIFI_POWER_19_5dBm, WIFI_STORAGE_FLASH, ESP_OK };
inline int esp_wifi_set_storage(int) { return ESP_OK; }
inline int esp_wifi_restore() { return ESP_OK; }
struct FakeWiFi {
  int currentMode = -1, begins = 0, reconnects = 0;
  std::string ssid, password;
  void persistent(bool) {}
  bool mode(int m) { currentMode = m; return true; }
  void setHostname(const char*) {}
  void setAutoReconnect(bool) {}
  void setSleep(bool) {}
  void setTxPower(int) {}
  void begin(const char* s, const char* p) { ++begins; ssid = s; password = p; }
  void reconnect() { ++reconnects; }
  int status() { return WL_DISCONNECTED; }
  IPAddress localIP() { return {}; }
};
inline FakeWiFi WiFi;
struct FakeMdns { bool begin(const char*) { return true; } void end() {} };
inline FakeMdns MDNS;
struct DirConManager { static bool start() { return true; } static void stop() {} };
struct Config {
  std::string ssid, password;
  const char* getSsid() { return ssid.c_str(); }
  const char* getPassword() { return password.c_str(); }
  const char* getDeviceName() { return DEVICE_NAME; }
};
inline Config config;
inline Config* userConfig = &config;
'''

PROGRAM = r'''
#include "WifiStation.cpp"
void boot(const char* ssid, const char* password) {
  WiFi = FakeWiFi();
  logs = 0;
  config.ssid = ssid;
  config.password = password;
  startWifi();
  // Long enough to pass every retry and backoff interval.
  for (int i = 0; i < 20; ++i) { now += 15000; updateWifi(); }
}
int main() {
  // A saved network with an empty password never starts the radio or retries, and says why.
  boot("cafe", "");
  assert(WiFi.currentMode == WIFI_OFF && WiFi.begins == 0 && WiFi.reconnects == 0 && logs == 1);

  // A saved network with a password connects and keeps retrying.
  boot("home", "test-password");
  assert(WiFi.currentMode == WIFI_STA && WiFi.begins == 1 && WiFi.reconnects > 0);
  assert(WiFi.ssid == "home" && WiFi.password == "test-password");

  // Units with no network configured stay off without the log line.
  for (const char* ssid : {"", DEVICE_NAME}) {
    boot(ssid, "");
    assert(WiFi.currentMode == WIFI_OFF && WiFi.begins == 0 && WiFi.reconnects == 0 && logs == 0);
  }
}
'''


class TestWifiStation(unittest.TestCase):
    def test_empty_password_keeps_wifi_off(self):
        compiler = shutil.which("g++")
        self.assertIsNotNone(compiler, "g++ is required")
        with tempfile.TemporaryDirectory(prefix="ss2k-wifi-station-") as directory:
            temp = Path(directory)
            # Copied so quoted includes resolve to the fakes rather than the firmware headers.
            shutil.copy(ROOT / "src/WifiStation.cpp", temp)
            shutil.copy(ROOT / "include/WifiStation.h", temp)
            (temp / "fakes.h").write_text(FAKES, encoding="utf-8")
            for name in ("Main.h", "DirConManager.h", "ESPmDNS.h", "WiFi.h", "esp_netif.h", "esp_wifi.h"):
                (temp / name).write_text('#include "fakes.h"\n', encoding="utf-8")
            (temp / "test.cpp").write_text(PROGRAM, encoding="utf-8")
            exe = temp / "test.exe"
            subprocess.run([compiler, "-std=c++17", "-I" + str(temp), str(temp / "test.cpp"), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
