"""Host RTOS and pulse queue shared by the stepper tests and saved-table rides."""

from pathlib import Path
import shutil


ROOT = Path(__file__).resolve().parents[2]
LIB = ROOT/"lib/SS2KStepper"

RTOS = r'''
#pragma once
#include <cstdint>
#include <cassert>
using TickType_t = uint32_t;
using TaskHandle_t = void*;
struct StaticSemaphore_t { bool locked = false; };
using SemaphoreHandle_t = StaticSemaphore_t*;
inline uint32_t nowMs = 0, taskStack = 0;
constexpr int portMAX_DELAY = -1, configMAX_PRIORITIES = 25, pdPASS = 1;
#define pdMS_TO_TICKS(ms) (ms)
inline SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t* s) { return s; }
inline void xSemaphoreTake(SemaphoreHandle_t s, int) { assert(!s->locked); s->locked = true; }
inline void xSemaphoreGive(SemaphoreHandle_t s) { assert(s->locked); s->locked = false; }
inline uint32_t xTaskGetTickCount() { return nowMs; }
inline int uxTaskGetStackHighWaterMark(TaskHandle_t) { return 1000; }
inline int xTaskCreate(void(*)(void*), const char*, uint32_t bytes, void*, int, TaskHandle_t* task) { taskStack = bytes; *task = (void*)1; return pdPASS; }
void vTaskDelay(uint32_t);
'''

QUEUE = r'''
#pragma once
#include <algorithm>
#include <deque>
#include <cstdint>
#include <cassert>
#include "freertos/FreeRTOS.h"
namespace ss2k_motor {
inline bool physicalEnabled = false;
class PulseQueue {
 public:
  static constexpr unsigned capacity = 32;
  struct Pulse { uint16_t ticks; uint8_t steps; bool forward; bool toggle; };
  std::deque<Pulse> pending;
  int32_t pos = 0;
  bool running = false, tailForward = true, physicalForward = true;
  uint32_t elapsed = 0;
  uint8_t emitted = 0;
  uint64_t pulses = 0;
  bool begin(uint8_t) { return true; }
  void release() {}
  bool push(uint16_t ticks, uint8_t steps, bool forward, bool toggle = false) {
    assert(ticks > 0);
    if (pending.size() == capacity) return false;
    pending.push_back({ticks, steps, forward, toggle}); tailForward = forward;
    return true;
  }
  bool start() { running = !pending.empty(); return running; }
  int32_t stop() { pending.clear(); elapsed = emitted = 0; running = false; tailForward = physicalForward; return pos; }
  int32_t position() { return pos; }
  void rebase(int32_t value) { assert(pending.empty()); pos = value; }
  bool busy() { return running || !pending.empty(); }
  bool direction() const { return tailForward; }
  void directionPin(uint8_t, bool) {}
  uint32_t queuedTicks() {
    uint32_t ticks = 0;
    for (auto p : pending) ticks += p.ticks * (p.steps ? p.steps : 1);
    return ticks;
  }
  void consume(uint32_t ticks) {
    while (running && ticks) {
      auto& p = pending.front();
      if (p.toggle) { physicalForward = !physicalForward; p.toggle = false; assert(!p.steps && p.ticks >= 3200); }
      uint32_t used = std::min(ticks, uint32_t(p.ticks - elapsed));
      ticks -= used; elapsed += used;
      if (elapsed != p.ticks) continue;
      elapsed = 0;
      if (p.steps) {
        assert(physicalEnabled && physicalForward == p.forward);
        ++pulses; pos += p.forward ? 1 : -1;
        // As in PulseQueue::queuedTicks(), the active batch counts in full until it completes.
        if (++emitted < p.steps) continue;
        emitted = 0;
      }
      pending.pop_front();
      if (pending.empty()) running = false;
    }
  }
};
}
'''


def prepare(folder):
    """Use the same planner and logical units for both sides of a controller comparison."""
    (folder/"freertos").mkdir(parents=True, exist_ok=True)
    (folder/"freertos/FreeRTOS.h").write_text(RTOS, encoding="utf-8")
    for name in ("task.h", "semphr.h"):
        (folder/"freertos"/name).write_text('#include "FreeRTOS.h"\n', encoding="utf-8")
    (folder/"PulseQueue.h").write_text(QUEUE, encoding="utf-8")
    # Only the host harness can service the task and consume the virtual queue.
    header = (LIB/"SS2KStepper.h").read_text(encoding="utf-8")
    (folder/"SS2KStepper.h").write_text(header.replace(" private:", " public:"), encoding="utf-8")
    shutil.copy(ROOT/"include/LogicalStepper.h", folder)
    shutil.copy(LIB/"StepperPlan.h", folder)
    return Path(shutil.copy(LIB/"SS2KStepper.cpp", folder))
