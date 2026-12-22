# SmartSpin2k settings over BLE and DirCon

The settings service UUID is `77776277-7877-7774-4466-896665500000`. The custom characteristic UUID is `77776277-7877-7774-4466-896665500001`. DirCon advertises the same service over mDNS.

Subscribe to notifications on the custom characteristic, then send the public capability query `01 36`. Bit 1 selects the paired settings protocol. Pairing, reconnect, fragmentation and record constants are maintained in the [SS2kProtocol library](https://github.com/doudar/SS2kProtocol), pinned by commit in `platformio.ini`. The settings examples below show the **plaintext inside an authenticated record**. Standard trainer services continue to operate independently.

On first connection, the companion selects a fresh P-256 key and asks the rider to release both shifters and then hold them together for two seconds. The device accepts one pairing candidate at a time for up to one minute. A competing request cancels both candidates. The shared secret is derived independently at each endpoint. Holding both shifters during boot performs the factory reset. Holding them after the app prompts performs pairing.

The firmware remembers eight companions in NVS. Each completed pairing or authenticated reconnect over BLE or DirCon makes that companion the most recent. When all slots are full, a successful new pairing replaces the least recently connected companion and closes its settings sessions. Pairings saved by older firmware start in slot order until they reconnect.

On reconnection, each transport proves possession of the stored root key. Fresh random challenges derive independent per-direction AES-128-CCM traffic keys. An authenticated record adds 13 bytes and uses the ESP32 AES accelerator. The firmware accepts only the public capability query and handshake frames outside the encrypted channel. BLE sends replies as notifications. DirCon returns a synchronous reply in the write response when it fits, and sends asynchronous or fragmented replies as notifications on the originating socket. Unsolicited changes use inner status `81`. Responses use `80` or `ff`.

This button-only commissioning method establishes physical presence. An active intermediary able to intercept and replace the initial public keys can relay this first exchange. Pair the device on a trusted local connection.

The primary BLE advertisement includes the current Wi-Fi IPv4 address in manufacturer-specific data.
The device name and SmartSpin2k service UUID remain in the scan response. The payload is:

| Offset | Size | Meaning |
|--------|------|---------|
| 0 | 2 | Reserved development company identifier `0xFFFF`, little-endian |
| 2 | 2 | ASCII payload marker `SS` |
| 4 | 1 | Payload format version (`0x01`) |
| 5 | 4 | IPv4 address octets in network/display order |

An example follows to read/write 26.3kph to simulatedSpeed:

simulatedSpeed is a float and first needs to be converted to int by *10 for transmission, so convert 26.3kph to 263 (multiply by 10)
Decimal 263 == hexadecimal 0107 but the data needs to be converted to LSO, MSO to match the rest of the BLE spec so 263 == 0x07, 0x01 (LSO,MSO)

So,

If client wants to write (0x02) int value 263 (0x07 0x01) to simulatedSpeed(0x06):

Client Writes:
0x02, 0x06, 0x07, 0x01
(operator, variable, LSO, MSO)

Authenticated reply:
0x80, 0x06, 0x07, 0x01 
(success),(simulatedSpeed),(LSO),(MSO)

Example to read (0x01) from simulatedSpeed (0x06)

Client Writes:
0x01, 0x06
Authenticated reply:
0x80, 0x06, 0x07, 0x01 
(success),(simulatedSpeed),(0x07),(0x01)

Pay special attention to the float values. Since they have to be transmitted as an int, some are converted *100, others are converted *10.
Refer to BLE_Server.cpp for which conversions to use.

True values are >00. False are 00.

Values in first byte:

Written:
  uint8_t read        = 0x01;  // value to request read operation
  uint8_t write       = 0x02;  // Value to request write operation
  
Response status:
  uint8_t error       = 0xff;  // value server error/unable
  uint8_t success     = 0x80;  // value for success

The generated SS2kProtocol definitions describe each command.
//custom characteristic codes
| Variable                 |uint8_t| type| Notes                                             |
|--------------------------|:-----:|-----|---------------------------------------------------|
|(retired)                 |0x01   |     |Retired; returns error. Do not reuse.              |
|BLE_incline               |0x02   |float|incline from app                                   |
|BLE_simulatedWatts        |0x03   |int  |simulated or read watts                            |
|BLE_simulatedHr           |0x04   |int  |simulated or read HR                               |
|BLE_simulatedCad          |0x05   |float|simulated or read cadence                          |
|BLE_simulatedSpeed        |0x06   |float|Calculated speed                                   |
|BLE_deviceName            |0x07   |     |Not Implemented                                    |
|BLE_shiftStep             |0x08   |int  |Stepper steps per shifter button press             |
|BLE_stepperPower          |0x09   |int  |Stepper power in ma                                |
|BLE_stealthChop           |0x0A   |bool |Stepper stealthChop on/off                         |
|BLE_inclineMultiplier     |0x0B   |float|- multiplied by incline to get steps per % gradient|
|BLE_powerCorrectionFactor |0x0C   |float|.5 - 2.0 to calibrate power output                 |
|BLE_simulateHr            |0x0D   |bool |                                                   |
|BLE_simulateWatts         |0x0E   |bool |                                                   |    
|BLE_simulateCad           |0x0F   |bool |                                                   |
|BLE_FTMSMode               |0x10   |bool |                                                   |
|(retired)                 |0x11   |     |Retired; returns error. Do not reuse.              |
|BLE_ssid                  |0x12   |     |Not Implemented                                    |
|BLE_password              |0x13   |str  |Write-only WiFi password; reads and write responses return success with no value; an empty write keeps the stored password|
|BLE_foundDevices          |0x14   |     |Not Implemented                                    |
|BLE_connectedPowerMeter   |0x15   |     |Not Implemented                                    |
|BLE_connectedHeartMonitor |0x16   |     |Not Implemented                                    |
|BLE_shifterPosition       |0x17   |int  |That changes when a shift is preformed.            |
|BLE_saveToLittlefs          |0x18   |bool |01 written will save to spiffs.                    |
|BLE_targetPosition        |0x19   |int36|Position (in steps) the motor is maintaining.      |
|BLE_externalControl       |0x1A   |bool |01 disables internal calculation of targetPosition.|
|BLE_syncMode              |0x1B   |bool |01 stops motor movement for external calibration   |
|BLE_powerTableData        |0x27   |row  |Read/write a power-table row; first upload row queues homing|
|BLE_UDPLogging            |0x2E   |bool |Enable/disable UDP log streaming                   |
|BLE_hardwareVersion       |0x2F   |str  |Read-only detected hardware revision                |
|BLE_BLELogging            |0x30   |bool/str|Write: enable/disable BLE log streaming. Read: returns last log message|
|BLE_allSettings           |0x31   |JSON |Read-only chunked snapshot of all user settings         |
|BLE_gearTeeth             |0x34   |array|Packed front/rear tooth pairs; metadata/indexed reads |
|BLE_gearPreset            |0x35   |uint16|0 = tooth profile/Unlimited, 1 = Mixed Terrain 1x24 |
|BLE_capabilities          |0x36   |bytes|Read-only capability report, version + uint32 LE bits|
|Forget peer |0x37 |action|Revokes the requesting companion on every transport|
|Firmware stream |0x38 |bytes|Authenticated begin, chunk, finish and abort commands|
|BLE_roomTemperatureF |0x39 |uint16 LE|Room temperature in whole °F, 32–110 inclusive, default 72. Read, write and notify. Save with 0x18.|

*syncMode will disable the movement of the stepper motor by forcing stepperPosition = targetPosition prior to the motor control. While this mode is enabled, it allows the client to set parameters like incline and shifterPosition without moving the motor from it's current position. Once the parameters are set, this mode should be turned back off and SS2K will resume normal operation.

The first power-table row write (`02 27 <row> <little-endian int16 positions...>`) immediately queues low-stop homing, or FTMS reference homing for a connected bike reporting real resistance. The usual cadence check still applies. Startup homing preserves the active table and pending save, so BLE can continue receiving rows during homing. Full homing retains its existing table-reset behavior. Saving keeps the ten-second transfer delay and retries on failure. Further rows while the save is pending do not restart homing.


This characteristic also notifies when a shift is preformed or the button is pressed. 

The firmware dispatches settings in `src/BLE_Custom_Characteristic.cpp`.

Hardware-version example:

- Client writes: `0x01, 0x2F`
- An ESP32-S3 board indicates: `0x80, 0x2F`, followed by the ASCII bytes for `Revision Three (ESP32-S3)`.
- Writes to `0x2F` return `cc_error` because the detected hardware revision is read-only.

All-settings snapshot (BLE or DirCon):

- Subscribe before sending the encrypted read `01 31`.
- The server serializes `userConfig->returnJSON()` once and sends ordered chunks to the authenticated requesting session. The first DirCon chunk normally arrives in the write response. Further chunks arrive as notifications.
- Every snapshot chunk begins with this seven-byte header:

| Offset | Size | Meaning |
|--------|------|---------|
| 0 | 1 | `cc_success` (`0x80`) |
| 1 | 1 | `BLE_allSettings` (`0x31`) |
| 2 | 1 | Snapshot framing version (`0x01`) |
| 3 | 2 | Zero-based chunk number, little-endian |
| 5 | 2 | Total chunk count, little-endian |
| 7 | remainder | UTF-8 JSON bytes |

The client validates that it received chunks `0` through `chunk count - 1`, concatenates the bytes after each header, and parses the result as JSON. If the connection closes or a chunk is missing, discard the partial snapshot and issue the read command again. Unknown JSON properties should be ignored so newly added settings remain backward compatible. The snapshot never contains the stored WiFi password: `"password"` is always an empty string (kept for older clients) and the boolean `passwordSet` is true when a non-default password is stored. `firmwareUpdateURL` and `autoUpdate` are no longer present.

BLE writes are queued on the maintenance task. Wait for the authenticated custom reply before sending the next request. Disconnecting invalidates the session and its queued work.

## Virtual gearing settings (firmware API)

Gear profiles are persisted on both targets and used for ratio-based stepper
shifting. Shift Amount sets the motor distance for the median positive ratio gap.
See [VirtualGearing.md](VirtualGearing.md). The experimental rider-weight ID 0x33
is retired and returns an unsupported/error response; it must not be reused.
IDs 0x01 (firmware update URL) and 0x11 (auto-update) are retired the same way.

### Gear tooth pairs (`0x34`)

Store each pair as `front * 100 + rear` in an unsigned LE16 (`5332` = 53x32).
Supply zero pairs for Unlimited (default), or 2–26 unique pairs. Both tooth
counts must be 1–99 and their rounded ratio must be 500–6000 in thousandths.
Firmware sorts by ratio, breaking ties by packed pair. Distinct pairs with equal
ratios remain separate gears with the same motor offset. The complete profile
is validated before replacement; invalid or truncated writes leave it unchanged.
Writing a tooth array also sets `gearPreset` to 0. While preset 1 is selected,
both metadata and indexed tooth reads return `FF 34` because it has no tooth pairs.

- Unlimited: write `02 34 00`; success/metadata response `80 34 00`. Indexed reads
  return `FF 34`. JSON stores `gearTeeth: []`; fixed Shift Amount spacing applies.
- Write: `02 34 <count u8> <pair0 LE16> ... <pairN LE16>`.
- Success: `80 34 <count>`. Failure: `FF 34`.
- Metadata read: `01 34`; response: `80 34 <count>`.
- Indexed read: `01 34 <zero-based index>`; response:
  `80 34 <count> <index> <pair LE16>`. Out-of-range indexes return `FF 34`.
- Changed-value notification: `80 34 <count>`, including edits that keep the
  count or ratios unchanged. Refresh indexed reads or the all-settings snapshot.
- A 26-gear write uses 55 bytes before encryption. Secure fragmentation supports the BLE minimum MTU of 23.
- Example: `02 34 02 C7 14 D4 14` submits 53x19 and 53x32; success `80 34 02`.
  After sorting, reading index 0 with `01 34 00` returns `80 34 02 00 D4 14`.

After updating over BLE/DirCon, send the existing save command `02 18` to persist
it. Persistence and config
snapshots include `gearPreset` and `gearTeeth`; arbitrary ratio-only test profiles
are not supported.
In local simulation/inclination modes, `BLE_shifterPosition` uses **1-based**
gear numbers for bounded profiles and an unbounded signed shift count for
Unlimited (startup and successful homing select gear 8). Bounded profiles start
at one-third of their gear count, rounded down with a minimum of 1. Indexed pair
reads use **0-based** indexes. Bounded gear 1 is the zero shift offset; travel
limits still apply. No companion-app changes are included here.

### Named gear preset (`0x35`)

- Read: `01 35`; response `80 35 <preset LE16>`.
- Select Mixed Terrain 1x24: `02 35 01 00`; response `80 35 01 00`.
- Select Unlimited: `02 35 00 00`; response `80 35 00 00`. To select a bounded
  tooth profile instead, write its pairs through 0x34.
- Unknown preset IDs or invalid lengths return `FF 35` without changing the profile.
- Every profile change notifies `81 35 <preset LE16>`; tooth profiles also notify
  0x34 metadata. Reading value 0 alone does not distinguish Unlimited from a
  bounded tooth profile: read 0x34 as well.

Preset 1 persists as `gearPreset: 1` and `gearTeeth: []`. Its exact 24 ratios are
built into firmware; it reports one rear gear axis, starts at gear 8, and uses
the same median-gap Shift Amount mapping as tooth profiles. Save with `02 18`.

## Capability report (`0x36`)

Read-only report of optional firmware behaviours.

- Client writes: `0x01, 0x36`
- Device answers: `0x80, 0x36, <version>, <capability bits>` (7 bytes). The version is `0x01`; the bits are an unsigned 32-bit little-endian field.
- Writes return `0xFF, 0x36`.

| Bit | Meaning |
|-----|---------|
| 0 | The device keeps the stored WiFi password private |
| 1 | Paired settings and authenticated firmware streaming |
| 2 | The authenticated DirCon updater can send one complete encrypted record carrying up to 2,048 image bytes after its successful BEGIN |
| 3 | The authenticated BLE updater can have up to four single-value, write-without-response chunks awaiting encrypted offset acknowledgments |
| 4 | Room temperature is configurable through 0x39 and included in the settings snapshot as `roomTemperatureF` |

The app checks the associated capability for each transport. BLE also requires the characteristic to advertise write without response. Fragmented BLE writes and older peers use the existing stop-and-wait transfer. The receiver acknowledges each chunk after accepting its bytes and checks the entire image before selecting the new boot partition.

Later capabilities take the next bits; bits are never reused. Clients must ignore unknown bits and any extra trailing bytes, and must treat an error response (older firmware) as "no capabilities".
