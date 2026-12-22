"""Exercise production power-table collection and fitting with fresh 1 Hz reports."""

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

from test_tmc_recovery import function

ROOT = Path(__file__).resolve().parents[1]

ARDUINO = r'''
#pragma once
#include <cstdint>
#include <string>
using String = std::string;
extern uint32_t clockMs;
inline unsigned long millis() { return clockMs; }
'''

HARNESS = r'''
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <random>
#include <string>
#include <vector>
#include "Power_Table.h"
uint32_t clockMs = 1000;
std::vector<std::string> logs;
void captureLog(const char*, const char* format, ...) __attribute__((format(printf, 2, 3)));
void captureLog(const char*, const char* format, ...) {
  char message[512];
  va_list args; va_start(args, format);
  const int length=vsnprintf(message, sizeof(message), format, args);
  va_end(args);
  assert(length>=0 && length<static_cast<int>(sizeof(message)));
  logs.emplace_back(message);
}
#define SS2K_LOG(...) captureLog(__VA_ARGS__)
RuntimeParameters runtime; RuntimeParameters* rtConfig = &runtime;
userParameters config; userParameters* userConfig = &config;
struct Motor {
  int current = 15000, target = 15000;
  int getCurrentPosition() { return current; }
  int getTargetPosition() { return target; }
} motor;
Motor* ss2k = &motor;
namespace rtc {
#define RTC_NOINIT_ATTR
constexpr char MAIN_LOG_TAG[]="Main";
enum Reset { ESP_RST_POWERON, ESP_RST_BROWNOUT, ESP_RST_PWR_GLITCH, ESP_RST_UNKNOWN, ESP_RST_SW, ESP_RST_PANIC, ESP_RST_TASK_WDT } reason;
Reset esp_reset_reason() { return reason; }
uint64_t timeUs;
uint64_t esp_rtc_get_time_us() { return timeUs; }
uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t* bytes, uint32_t length) {
  crc=~crc;
  while(length--) {
    crc^=*bytes++;
    for(int bit=0;bit<8;++bit) crc=(crc>>1)^((crc&1)?0xedb88320u:0);
  }
  return ~crc;
}
struct { bool resetDefaultsFlag=false; } device;
auto* ss2k=&device;
PowerTable* powerTable;
/* RTC_PRODUCTION */
}
uint16_t notified = 0;
struct BLE_ss2kCustomCharacteristic { static void notify(int, int row) { notified |= 1u << row; } };
int commits = 0;
bool PowerTable::_manageSaveState(bool, bool) { ++commits; return true; }
void PowerTable::toLog() {}
/* PRODUCTION */
ptIndex index(int row, int col) { ptIndex i; i.cadIndex=row; i.wattIndex=col; return i; }
void seed(PowerTable& table, int row, int col, int position, int weight=20) {
  auto& cell=table.ptData.tableRow[row].tableEntry[col];
  cell=TableEntry{}; cell.targetPosition=position; cell.readings=weight;
}
void observe(PowerTable& table, int watts, int cad, float position) {
  PowerBuffer b; b.powerEntry[0].readings=1; b.powerEntry[0].watts=watts;
  b.powerEntry[0].cad=cad; b.powerEntry[0].targetPosition=position;
  table.newEntry(b);
}
void monotonic(const PTData& table) {
  for(int row=0;row<POWERTABLE_CAD_SIZE;++row) {
    int previous=INT16_MIN;
    for(const auto& cell:table.tableRow[row].tableEntry) {
      if(cell.readings<2)continue;
      assert(cell.targetPosition>=previous); previous=cell.targetPosition;
    }
  }
  for(int col=0;col<POWERTABLE_WATT_SIZE;++col) {
    int previous=INT16_MAX;
    for(int row=0;row<POWERTABLE_CAD_SIZE;++row) {
      const auto& cell=table.tableRow[row].tableEntry[col];
      if(cell.readings<2)continue;
      assert(cell.targetPosition<=previous); previous=cell.targetPosition;
    }
  }
}
int main(int argc, char** argv) {
  std::string scenario=argv[1]; PowerTable table; PowerBuffer buffer;
  if(scenario=="thermal_learning" || scenario=="thermal_lookup" || scenario=="room_temperature")
    table.flywheel.source=PowerSource::Meter;
  auto feed=[&](bool publish=true, int watts=210, int cadence=80, bool allowed=true) {
    clockMs+=1000;
    if(publish) rtConfig->watts.setValue(std::lround(watts * table.flywheel.powerFactor()));
    table.processPowerValue(buffer,cadence,rtConfig->watts,allowed);
  };
  if(scenario=="thermal_learning") {
    // Equivalent observed loads at 72 F and after an hour at 200 W map
    // to the same 210 W reference bin. These inputs are independent fixtures.
    auto collect = [&](int live) {
      for(int i=0;i<POWER_SAMPLES+2;++i) {
        clockMs+=1000;
        rtConfig->watts.setValue(live,PowerSource::Meter);
        table.processPowerValue(buffer,80,rtConfig->watts);
      }
    };
    collect(229);
    auto& cell=table.ptData.tableRow[4].tableEntry[7];
    assert(cell.targetPosition==1500 && cell.readings>0);
    const int before=cell.readings;
    for(int i=0;i<=3600;++i) {
      clockMs+=1000;
      table.flywheel.update(clockMs,clockMs,200);
    }
    assert(std::abs(table.flywheel.discCelsius()-51.6135f)<0.005f);
    collect(203);
    assert(cell.targetPosition==1500 && cell.readings>before);
    assert(rtConfig->watts.getValue()==203);
  } else if(scenario=="thermal_lookup") {
    for(int row=0;row<POWERTABLE_CAD_SIZE;++row) {
      const int cadence=MINIMUM_TABLE_CAD+row*POWERTABLE_CAD_INCREMENT;
      for(int col=0;col<=12;++col) seed(table,row,col,col*POWERTABLE_WATT_INCREMENT*80/cadence);
    }
    const int position=table.ptHelpers.lookup(210,80,table.ptData);
    int reference=0;
    for(int live:{229,203}) {
      assert(table.lookup(live,80)==position);
      assert(std::abs(table.lookupWatts(80,position,&reference)-live)<=1 && reference==210);
      double rawSlope=0, liveSlope=0;
      assert(table.ptHelpers.lookupErgSlope(210,80,rawSlope,table.ptData));
      assert(table.lookupErgSlope(live,80,liveSlope));
      assert(std::abs(liveSlope*live/210-rawSlope)<0.03);
      assert(table.lookupWatts(0,position)==0 && table.lookup(-1,80)==RETURN_ERROR);
      if(live==229) {
        for(int i=0;i<=3600;++i) table.flywheel.update(i*1000u,i*1000u,200);
      }
    }
    // The same stored row must be temperature-independent for bike-reported power.
    table.flywheel.source=PowerSource::Bike;
    assert(table.referenceWatts(210)==210 && table.lookup(210,80)==position);
    assert(table.lookupWatts(80,position)==210);
    double rawSlope=0, liveSlope=0;
    assert(table.ptHelpers.lookupErgSlope(210,80,rawSlope,table.ptData));
    assert(table.lookupErgSlope(210,80,liveSlope) && liveSlope==rawSlope);
    table.flywheel.source=PowerSource::Table;
    assert(std::abs(table.lookupWatts(80,position)-203)<=1);
  } else if(scenario=="source_switch") {
    for(int i=0;i<POWER_SAMPLES+1;++i) feed();
    assert(buffer.getReadings()==POWER_SAMPLES-1);
    // Serial feedback can change the source after ERG has snapshotted it.
    clockMs+=1000;
    rtConfig->watts.setValue(210,PowerSource::Bike);
    table.processPowerValue(buffer,80,rtConfig->watts);
    assert(!buffer.stable && !buffer.getReadings() && !commits);
    table.flywheel.source=PowerSource::Bike;
    for(int i=0;i<POWER_SAMPLES+2;++i) {
      clockMs+=1000;
      rtConfig->watts.setValue(210,PowerSource::Bike);
      table.processPowerValue(buffer,80,rtConfig->watts);
    }
    auto& cell=table.ptData.tableRow[4].tableEntry[7];
    assert(commits==1 && cell.targetPosition==1500 && cell.learnedFrom==PowerSource::Bike);
    table.flywheel.source=PowerSource::Meter;
    ++table.positionEpoch;
    observe(table,210,80,1600);
    assert(cell.targetPosition==1600 && cell.readings==2 && cell.learnedFrom==PowerSource::Meter);
    observe(table,210,80,1630);
    assert(cell.targetPosition==1610 && cell.readings==3);
  } else if(scenario=="thermal_gap") {
    FlywheelTemperature model;
    const uint32_t start=UINT32_MAX-1000;
    model.update(start,start,200);
    for(unsigned t=100;t<=3000;t+=100) model.update(start+t,start,200);
    assert(std::abs(model.discCelsius()-22.51954f)<0.001f);
    const float hot=model.discCelsius();
    model.update(start+4000,start,200);
    assert(model.discCelsius()<hot);
    model.update(start+86400000,start,200);
    assert(std::abs(model.discCelsius()-22.2222f)<0.001f);
  } else if(scenario=="thermal_reboot") {
    rtc::powerTable=&table;
    auto& model=table.flywheel;
    model.source=PowerSource::Meter;
    for(clockMs=0;clockMs<=600000;clockMs+=1000) model.update(clockMs,clockMs,250);
    // Save between reports. The live model must remain untouched and the
    // retained copy must include the final second of power.
    const float warm=model.discCelsius();
    rtc::timeUs=9876543210123ULL;
    rtc::retained.inhibitLedOnBoot=1;
    rtc::saveFlywheelHeat();
    assert(rtc::retained.inhibitLedOnBoot==1);
    const auto saved=rtc::retained;
    rtc::retained.inhibitLedOnBoot=0;
    assert(model.discCelsius()==warm);
    auto continuous=model;
    continuous.update(clockMs,clockMs,0);
    const uint32_t stoppedAt=clockMs;
    for(auto reset:{rtc::ESP_RST_SW,rtc::ESP_RST_PANIC,rtc::ESP_RST_TASK_WDT}) {
      rtc::reason=reset;
      for(uint32_t rest:{0u,5000u,300000u,1800000u}) {
        model={};
        clockMs=350;
        rtc::timeUs=saved.heat.rtcUs+rest*1000ULL;
        rtc::restoreFlywheelHeat();
        assert(rtc::retained.inhibitLedOnBoot==0);
        auto expected=continuous;
        expected.update(stoppedAt+rest,stoppedAt,0);
        assert(!model.active() && std::abs(model.discCelsius()-expected.discCelsius())<0.001f);
        // Rebase millis(), discard the old power hold, and keep both modes
        // across a second reboot followed by a new ride.
        model.update(clockMs+2000,clockMs+2000,0);
        clockMs+=2000;
        rtc::timeUs+=2000000;
        rtc::saveFlywheelHeat();
        model={};
        clockMs=42;
        rtc::timeUs+=60000000;
        rtc::restoreFlywheelHeat();
        expected.update(stoppedAt+rest+62000,stoppedAt,0);
        assert(std::abs(model.discCelsius()-expected.discCelsius())<0.001f);
        model.update(clockMs,clockMs,200);
        model.update(clockMs+1000,clockMs+1000,200);
        expected.update(stoppedAt+rest+62000,stoppedAt+rest+62000,200);
        expected.update(stoppedAt+rest+63000,stoppedAt+rest+63000,200);
        assert(std::abs(model.discCelsius()-expected.discCelsius())<0.001f);
        rtc::retained=saved;
        rtc::retained.inhibitLedOnBoot=0;
      }
    }
    auto reject=[&]() {
      model={};
      rtc::restoreFlywheelHeat();
      assert(!rtc::retained.flywheelFormat && model.discCelsius()==FlywheelTemperature{}.discCelsius());
      rtc::retained=saved;
    };
    rtc::timeUs=saved.heat.rtcUs+1000000;
    for(auto reset:{rtc::ESP_RST_POWERON,rtc::ESP_RST_BROWNOUT,rtc::ESP_RST_PWR_GLITCH,rtc::ESP_RST_UNKNOWN}) {
      rtc::reason=reset;
      reject();
    }
    rtc::reason=rtc::ESP_RST_SW;
    rtc::device.resetDefaultsFlag=true; reject(); rtc::device.resetDefaultsFlag=false;
    rtc::retained.flywheelFormat^=1; reject();
    rtc::retained.heat.fastRise+=1; reject();
    rtc::retained.heat.slowRise=NAN;
    rtc::retained.crc=rtc::flywheelCrc(); reject();
    rtc::timeUs=saved.heat.rtcUs-1; reject();
    rtc::timeUs=saved.heat.rtcUs+14400000000ULL; reject();
  } else if(scenario=="room_temperature") {
    assert(table.referenceWatts(210)<210);
    assert(userConfig->setRoomTemperatureF(110));
    assert(table.referenceWatts(210)==210);
    for(unsigned t=0;t<=600000;t+=1000) table.flywheel.update(t,t,200);
    const float warm=table.flywheel.discCelsius(userConfig->getRoomTemperatureF());
    assert(table.referenceWatts(210)>210);
    assert(userConfig->setRoomTemperatureF(65));
    assert(std::abs(warm-table.flywheel.discCelsius(userConfig->getRoomTemperatureF())-25)<0.001f);
  } else if(scenario.rfind("gate_",0)==0) {
    const bool pending=scenario.find("_pending_")!=std::string::npos;
    const bool rejected=scenario.find("_reject")!=std::string::npos;
    const bool extreme=scenario.find("_extreme")!=std::string::npos;
    const int direction=scenario.find("_negative")!=std::string::npos?-1:1;
    if(extreme)motor.current=motor.target=direction>0?INT32_MIN:INT32_MAX;
    for(int i=0;i<POWER_SAMPLES+1;++i)feed();
    assert(buffer.getReadings()==POWER_SAMPLES-1 && commits==0 && logs.empty());
    const int64_t actual=extreme?static_cast<int64_t>(UINT32_MAX):POWER_SAMPLE_POSITION_SPAN+(rejected?1:0);
    const int endpoint=extreme?(direction>0?INT32_MAX:INT32_MIN):motor.current+direction*static_cast<int>(actual);
    if(pending)motor.target=endpoint;
    else motor.current=motor.target=endpoint;
    feed();
    if(rejected) {
      assert(buffer.getReadings()==0 && commits==0);
      // Pending travel stops acquisition; a span violation begins a new window immediately.
      assert(buffer.stable==!pending);
      const std::string expected=std::string("Collection reset: ")+(pending?"pending travel":"position span")+
        " exceeds "+std::to_string(POWER_SAMPLE_POSITION_SPAN)+" steps (actual="+std::to_string(actual)+"), samples="+
        std::to_string(POWER_SAMPLES-1)+", positionSpan="+std::to_string(pending?0:actual)+", cadenceSpan=0";
      assert(logs.size()==1 && logs[0]==expected);
      puts(logs[0].c_str());
      // Polling a discarded window must not repeat the diagnostic or reuse its samples.
      for(int i=0;i<3;++i)table.processPowerValue(buffer,80,rtConfig->watts);
      assert(logs.size()==1 && buffer.getReadings()==0 && commits==0);
      if(extreme)return 0;
      motor.target=motor.current;
      for(int i=0;i<POWER_SAMPLES+2;++i)feed();
      assert(commits==1);
    } else {
      assert(commits==1 && buffer.getReadings()==0 && buffer.stable);
      for(const auto& message:logs)assert(message.find("Collection reset:")==std::string::npos);
    }
  } else if(scenario=="duplicates") {
    feed(); feed(); feed(); assert(buffer.getReadings()==1);
    for(int i=0;i<20;++i) {clockMs+=10;rtConfig->watts.setTarget(300);table.processPowerValue(buffer,80,rtConfig->watts);}
    assert(buffer.getReadings()==1 && commits==0);
    for(int i=0;i<POWER_SAMPLES-1;++i)feed();
    assert(commits==1 && buffer.getReadings()==0);
  } else if(scenario=="fresh_equal" || scenario=="wrap") {
    if(scenario=="wrap")clockMs=UINT32_MAX-3000;
    for(int i=0;i<POWER_SAMPLES+2;++i)feed();
    assert(commits==1); assert(table.ptData.tableRow[4].tableEntry[7].targetPosition==1500);
    for(int i=0;i<POWER_SAMPLES;++i)feed(); assert(commits==2);
  } else if(scenario=="motion" || scenario=="pending_motion" || scenario=="cadence" || scenario=="power_spike" || scenario=="gap" || scenario=="stop" ||
            scenario=="blocked" || scenario=="epoch" || scenario=="simulated") {
    for(int i=0;i<POWER_SAMPLES+1;++i)feed(); assert(buffer.getReadings()==POWER_SAMPLES-1);
    if(scenario=="motion")motor.current=motor.target=15000+POWER_SAMPLE_POSITION_SPAN+1;
    if(scenario=="pending_motion")motor.target=15000+POWER_SAMPLE_POSITION_SPAN+1;
    if(scenario=="gap")clockMs+=3000;
    if(scenario=="epoch")++table.positionEpoch;
    if(scenario=="simulated")rtConfig->watts.setSimulate(true);
    feed(scenario!="gap",scenario=="power_spike"?300:210,scenario=="stop"?0:scenario=="cadence"?80+POWER_SAMPLE_CADENCE_SPAN+1:80,scenario!="blocked");
    assert(buffer.getReadings()==0 && commits==0);
    rtConfig->watts.setSimulate(false);motor.current=motor.target=16000;
    for(int i=0;i<POWER_SAMPLES+2;++i)feed();
    assert(commits==1 && table.ptData.tableRow[4].tableEntry[7].targetPosition==1600);
  } else if(scenario=="ftms") {
    // A discrepancy awaiting stationary confirmation must not block learning.
    table.ftmsCalibration.source=1; table.ftmsCalibration.maximum=30000;
    for(int i=0;i<FtmsCalibration::COUNT;++i)
      table.ftmsCalibration.position[i]=table.ftmsCalibration.level2[i]*150;
    FtmsCalibration::DriftGuard guard;
    for(int i=0;i<8;++i) {
      assert(guard.correction(table.ftmsCalibration,clockMs,clockMs,48,motor.current,true)==0);
      feed();
    }
    assert(commits>0 && table.positionEpoch==0);
  } else if(scenario=="poll_700ms") {
    clockMs=0;
    for(int t=0;t<=14000;t+=100) {
      clockMs=t;
      if(t%1000==0)rtConfig->watts.setValue(210);
      if(t%700==0)table.processPowerValue(buffer,80,rtConfig->watts);
    }
    assert(commits==13/POWER_SAMPLES && buffer.getReadings()==13%POWER_SAMPLES);
  } else if(scenario=="cumulative_small_moves") {
    // Each move stays inside the span, but three of them (1.2x the span) reset the partial window.
    const int move=POWER_SAMPLE_POSITION_SPAN*2/5;
    for(int i=0;i<4;++i) {motor.current+=move;motor.target=motor.current;feed();}
    assert(commits==0 && buffer.getReadings()==0);
    for(int i=0;i<POWER_SAMPLES+1;++i)feed();assert(commits==1);
  } else if(scenario=="small_moves") {
    for(int i=0;i<POWER_SAMPLES+2;++i) {motor.current+=10; motor.target=motor.current+20;feed();}
    assert(commits==1); assert(table.ptData.tableRow[4].tableEntry[7].targetPosition==1500+(POWER_SAMPLES+5)/2);
  } else if(scenario=="burst") {
    for(int i=0;i<3;++i)feed();assert(buffer.getReadings()==1);
    for(int i=0;i<5;++i){clockMs+=100;rtConfig->watts.setValue(210);table.processPowerValue(buffer,80,rtConfig->watts);}
    assert(buffer.getReadings()==1 && commits==0);
  } else if(scenario=="up" || scenario=="down" || scenario=="fraction") {
    seed(table,4,8,1500);
    float value=scenario=="up"?1510:scenario=="down"?1490:1500.6f;
    for(int i=0;i<100;++i)table.ptHelpers.enterData(table.ptData,index(4,8),value);
    assert(table.ptData.tableRow[4].tableEntry[8].targetPosition==std::lround(value));
  } else if(scenario=="interior" || scenario=="edge" || scenario=="power_neighbor") {
    int row=scenario=="edge"?1:4; seed(table,row,8,1500);
    int nr=scenario=="power_neighbor"?row:row-1, nc=scenario=="power_neighbor"?9:8; seed(table,nr,nc,1500);
    auto mask=table.ptHelpers.enterData(table.ptData,index(row,8),1600);
    assert(table.ptData.tableRow[row].tableEntry[8].targetPosition>1500);
    assert(table.ptData.tableRow[nr].tableEntry[nc].targetPosition>1500);
    assert(mask & (1u<<nr));
    for(int i=0;i<50;++i)table.ptHelpers.enterData(table.ptData,index(row,8),1600);
    assert(table.ptData.tableRow[row].tableEntry[8].targetPosition>=1599);
    assert(table.ptData.tableRow[nr].tableEntry[nc].readings==20);monotonic(table.ptData);
  } else if(scenario=="outlier") {
    seed(table,4,8,1500);table.ptHelpers.enterData(table.ptData,index(4,8),1600);
    assert(table.ptData.tableRow[4].tableEntry[8].targetPosition==1520);
    for(int i=0;i<20;++i)table.ptHelpers.enterData(table.ptData,index(4,8),1500);
    assert(table.ptData.tableRow[4].tableEntry[8].targetPosition==1500);
  } else if(scenario=="grid" || scenario=="grid_cadence") {
    seed(table,4,6,1400);seed(table,4,8,2000);
    int cad=scenario=="grid"?80:82;
    float pos=200.0f*80/cad*10-400;
    observe(table,200,cad,pos);
    assert(table.ptData.tableRow[4].tableEntry[7].targetPosition==1700);
  } else if(scenario=="bootstrap" || scenario=="bootstrap_exact" || scenario=="anchor_epoch") {
    observe(table,200,80,1600);assert(table.ptHelpers.getTotalReadings(table.ptData)==0);
    if(scenario=="anchor_epoch") {++table.positionEpoch;observe(table,260,80,2200);assert(table.ptHelpers.getTotalReadings(table.ptData)==0);return 0;}
    observe(table,scenario=="bootstrap"?260:270,80,scenario=="bootstrap"?2200:2300);
    assert(table.ptData.tableRow[4].tableEntry[7].targetPosition==1700);
    assert(table.ptData.tableRow[4].tableEntry[9].targetPosition==2300);
  } else if(scenario=="import") {
    seed(table,4,8,1500);table.ptHelpers.enterData(table.ptData,index(4,8),1502);
    seed(table,4,8,1500);table.ptHelpers.enterData(table.ptData,index(4,8),1500);
    assert(table.ptData.tableRow[4].tableEntry[8].learningPosition==1500);
    table.ptData.tableRow[4].tableEntry[8].targetPosition=1400;
    table.ptHelpers.enterData(table.ptData,index(4,8),1400);
    assert(table.ptData.tableRow[4].tableEntry[8].targetPosition==1400);
  } else if(scenario=="random_surface") {
    std::mt19937 random(42);
    for(int i=0;i<1500;++i) {
      int row=random()%10,col=random()%30;
      table.ptHelpers.enterData(table.ptData,index(row,col),static_cast<int>(random()%3000)-1000);
      monotonic(table.ptData);
    }
  } else if(scenario=="notify_neighbors") {
    seed(table,4,7,1500);seed(table,3,7,1500);
    observe(table,210,80,1600);assert((notified & (1u<<3)) && (notified & (1u<<4)));
  } else { assert(false); }
}
'''


class TestPowerTableLearning(unittest.TestCase):
    GATE_SCENARIOS = tuple(
        f"gate_{gate}_{outcome}{direction}"
        for gate in ("pending", "span")
        for outcome in ("boundary", "reject", "reject_extreme")
        for direction in ("", "_negative")
    )

    def run_scenarios(self, scenarios, position_span=None):
        source = (ROOT / "src/Power_Table.cpp").read_text(encoding="utf-8")
        main = (ROOT / "src/Main.cpp").read_text(encoding="utf-8")
        rtc = main[main.index("constexpr uint16_t FLYWHEEL_FORMAT"):main.index("#ifdef SERIAL_CUSTOM_CHARACTERISTIC")]
        production = "\n".join(function(source, signature) for signature in (
            "void PowerBuffer::set(", "void PowerBuffer::clearSamples(", "void PowerBuffer::reset(",
            "int PowerBuffer::getReadings(", "void PowerTable::processPowerValue(", "void PowerTable::newEntry("))
        compiler = shutil.which("g++")
        self.assertIsNotNone(compiler, "g++ is required for integration regressions")
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            (folder / "Arduino.h").write_text(ARDUINO, encoding="utf-8")
            headers = ROOT / "include"
            if position_span is not None:
                # Build against a genuinely changed settings header, with the same
                # configuration visible to collection and the compiled table helpers.
                headers = folder / "include"
                shutil.copytree(ROOT / "include", headers)
                settings = headers / "settings.h"
                configured, count = re.subn(r"(?m)^(#define\s+POWER_SAMPLE_POSITION_SPAN\s+)\d+\b",
                                            lambda match: match[1] + str(position_span),
                                            settings.read_text(encoding="utf-8"))
                self.assertEqual(count, 1)
                settings.write_text(configured, encoding="utf-8")
            cpp = folder / "learning.cpp"
            exe = folder / "learning.exe"
            cpp.write_text(HARNESS.replace("/* PRODUCTION */", production).replace("/* RTC_PRODUCTION */", rtc), encoding="utf-8")
            subprocess.run([compiler, "-std=c++17", "-Werror=format", "-DPLATFORMIO_ENV_NATIVE", "-I"+str(folder),
                            "-I"+str(headers), "-I"+str(ROOT / "lib/SS2K/include"),
                            "-I"+str(ROOT / "lib/ArduinoCompat/include"), str(cpp),
                            str(ROOT / "src/PowerTable_Helpers.cpp"), "-o", str(exe)], check=True)
            for scenario in scenarios:
                with self.subTest(scenario=scenario, position_span=position_span):
                    subprocess.run([str(exe), scenario], check=True)

    def test_collection_and_adaptation(self):
        self.run_scenarios(("duplicates", "fresh_equal", "wrap", "motion", "pending_motion", "cadence", "power_spike",
                             "gap", "stop", "blocked", "ftms", "epoch", "simulated", "poll_700ms", "small_moves", "cumulative_small_moves", "burst", "up", "down", "fraction",
                             "interior", "edge", "power_neighbor", "outlier", "grid", "grid_cadence", "bootstrap", "bootstrap_exact",
                             "anchor_epoch", "import", "random_surface", "notify_neighbors",
                             "thermal_learning", "thermal_lookup", "thermal_gap", "thermal_reboot", "room_temperature", "source_switch") + self.GATE_SCENARIOS)

    def test_configured_position_gate_diagnostics(self):
        self.run_scenarios(self.GATE_SCENARIOS, position_span=137)
