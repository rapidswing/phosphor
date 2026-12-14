#include <Arduino.h>
#include <esp_attr.h>
#include "Watchdog.h"

// RTC memory: kept through a software restart, a crash and a watchdog reset; random after power-on.
static RTC_NOINIT_ATTR uint32_t restart_mark;
static const uint32_t STUCK_MARK = 0x57A11ED5;

void Watchdog_Restart(const char *why)
{
  Serial.printf("restarting: %s\n", why);
  restart_mark = STUCK_MARK;
  delay(50);
  ESP.restart();
  for (;;) {
  }
}

void Watchdog_LoopPass()
{
  static uint32_t last_ms = 0;
  static int slow = 0;
  Watchdog_Feed();
  uint32_t now = millis();
  if (last_ms && now - last_ms > SLOW_PASS_MS) {
    Serial.printf("loop: slow pass, %u ms\n", (unsigned)(now - last_ms));
    if (++slow >= SLOW_PASSES) Watchdog_Restart("main loop crawling");
  } else {
    slow = 0;
  }
  last_ms = now;
}

bool Watchdog_Unplanned()
{
  static int cached = -1;
  if (cached < 0) {
    esp_reset_reason_t r = esp_reset_reason();
    bool crash = r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT;
    cached = crash || (r == ESP_RST_SW && restart_mark == STUCK_MARK);
    restart_mark = 0;
  }
  return cached;
}
