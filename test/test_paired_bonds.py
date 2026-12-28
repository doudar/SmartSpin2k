"""Run the firmware bond store against persistent in-memory NVS slots."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_tmc_recovery import function

ROOT = Path(__file__).resolve().parents[1]


class TestPairedBonds(unittest.TestCase):
    def test_recency_replacement_and_legacy_slots(self):
        source = (ROOT / "src/PairedSettings.cpp").read_text()
        storage = source[source.index("struct Nvs {"):source.index("const mbedtls_md_info_t* sha()")]
        harness = r"""
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>
using Bytes = std::vector<uint8_t>;
std::map<std::string, Bytes> slots;
int writes = 0;
bool failWrite = false;
using nvs_handle_t = int;
enum { ESP_OK, ESP_ERR_NVS_NOT_FOUND, NVS_ERROR, NVS_READWRITE };
int nvs_open(const char*, int, int* handle) { *handle = 1; return ESP_OK; }
void nvs_close(int) {}
int nvs_get_blob(int, const char* name, void* out, size_t* size) {
  auto it = slots.find(name);
  if (it == slots.end()) return ESP_ERR_NVS_NOT_FOUND;
  if (it->second.size() > *size) return NVS_ERROR;
  *size = it->second.size();
  memcpy(out, it->second.data(), *size);
  return ESP_OK;
}
int nvs_set_blob(int, const char* name, const void* in, size_t size) {
  if (failWrite) return NVS_ERROR;
  const auto* bytes = static_cast<const uint8_t*>(in);
  slots[name] = Bytes(bytes, bytes + size);
  ++writes;
  return ESP_OK;
}
int nvs_commit(int) { return ESP_OK; }
int nvs_erase_key(int, const char* name) { return slots.erase(name) ? ESP_OK : ESP_ERR_NVS_NOT_FOUND; }
void mbedtls_platform_zeroize(void* p, size_t n) { memset(p, 0, n); }
int mbedtls_ct_memcmp(const void* a, const void* b, size_t n) { return memcmp(a, b, n); }
std::vector<std::pair<int, int>> logged;
namespace EventLog {
enum class Event { PairingAdded, PairingRemoved };
bool record(Event event, uint8_t detail = 0) { logged.push_back({int(event), detail}); return true; }
}
@DEFINITIONS@
struct Session { Bond bond; };
struct Peer { Session* secret; };
std::vector<Peer> peers;
void clear(Peer& p) { p.secret = nullptr; }
@CLEAR_PEERS@
Bond companion(uint8_t id) {
  Bond bond;
  bond.id[0] = id;
  bond.key[0] = id + 10;
  return bond;
}
BondResult perform(BondOp op, uint8_t id) {
  Bond bond = companion(id);
  return storeBond(op, bond);
}
int main() {
  constexpr auto ok = BondResult::Ok, unknown = BondResult::Unknown, error = BondResult::StorageError;
  for (int i = 1; i <= 8; ++i) assert(perform(BondOp::Save, i) == ok);
  assert(perform(BondOp::Touch, 1) == ok);
  assert(perform(BondOp::Touch, 1) == ok && writes == 9);
  assert(perform(BondOp::Read, 2) == ok && writes == 9); // Resume challenge alone.
  assert(perform(BondOp::Save, 2) == error && writes == 9);
  auto wrongKey = companion(2);
  ++wrongKey.key[0];
  assert(storeBond(BondOp::Touch, wrongKey) == unknown && writes == 9);

  Session oldest{companion(2)}, newest{companion(1)};
  peers = {{&oldest}, {&newest}, {&oldest}}; // BLE and DirCon can share one saved bond.
  auto before = slots;
  failWrite = true;
  assert(perform(BondOp::Save, 9) == error && slots == before && peers[0].secret);
  failWrite = false;
  assert(logged.size() == 8);  // Eight saves; a failed one is not a pairing.
  assert(perform(BondOp::Save, 9) == ok && slots.size() == 8);
  assert(logged.size() == 10 && logged[8] == std::make_pair(1, 1) && logged[9] == std::make_pair(0, 0));
  assert(!peers[0].secret && peers[1].secret && !peers[2].secret);
  assert(perform(BondOp::Read, 2) == unknown && perform(BondOp::Touch, 2) == unknown);
  for (int id : {1, 3, 4, 5, 6, 7, 8, 9}) assert(perform(BondOp::Read, id) == ok);
  assert(perform(BondOp::Forget, 7) == ok);
  assert(perform(BondOp::Save, 10) == ok && perform(BondOp::Read, 3) == ok);
  assert(perform(BondOp::Save, 11) == ok && perform(BondOp::Read, 3) == unknown);

  // Populate the exact pre-upgrade format, then use the normal reconnect path.
  for (int i = 0; i < 8; ++i) {
    Bond legacy = companion(i + 1);
    assert(nvs_set_blob(1, ("key" + std::to_string(i)).c_str(), &legacy, sizeof(legacy)) == ESP_OK);
  }
  Bond loaded{};
  loaded.id[0] = 1;
  assert(storeBond(BondOp::Read, loaded) == ok && loaded.key[0] == 11);
  assert(storeBond(BondOp::Touch, loaded) == ok);
  assert(slots["key0"].size() == sizeof(StoredBond) && slots["key1"].size() == sizeof(Bond));
  assert(perform(BondOp::Save, 9) == ok && perform(BondOp::Read, 2) == unknown);
  slots["key7"].resize(sizeof(Bond) - 1);
  before = slots;
  assert(perform(BondOp::Save, 10) == error && slots == before);
}
"""
        definitions = (source[source.index("constexpr size_t maxBonds"):source.index("enum class State")]
                       + function(source, "struct Bond {") + ";\n" + storage)
        harness = harness.replace("@DEFINITIONS@", definitions).replace(
            "@CLEAR_PEERS@", function(source, "void clearBondPeers(const uint8_t* id) {"))
        with tempfile.TemporaryDirectory() as temp:
            cpp, exe = Path(temp) / "bonds.cpp", Path(temp) / "bonds.exe"
            cpp.write_text(harness)
            subprocess.run([shutil.which("g++") or "g++", "-std=c++17", str(cpp), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)
