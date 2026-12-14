#include <stdio.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include "i2c_bsp.h"

// A transfer here is a few bytes at 300-400 kHz: well under a millisecond. These used to be 5 s per transfer and 1 s
// per wait, so a bus that stopped answering made every read take seconds: the main loop still came round (so the
// watchdog never fired) but so slowly that taps and button presses fell between its passes.
static const int XFER_TIMEOUT_MS = 50;
static const int WAIT_TIMEOUT_MS = 50;
static const TickType_t LOCK_TIMEOUT = pdMS_TO_TICKS(200);
static const uint8_t FAILS_BEFORE_RESET = 3;
static const TickType_t RESET_GAP = pdMS_TO_TICKS(1000);  // at most one reset a second

I2cMasterBus::I2cMasterBus(int scl_pin, int sda_pin, int i2c_port) {
  port_ = i2c_port;
  lock_ = xSemaphoreCreateMutex();

  i2c_master_bus_config_t i2c_bus_config = {};
  i2c_bus_config.clk_source = I2C_CLK_SRC_DEFAULT;
  i2c_bus_config.i2c_port = (i2c_port_t)i2c_port;
  i2c_bus_config.scl_io_num = (gpio_num_t)scl_pin;
  i2c_bus_config.sda_io_num = (gpio_num_t)sda_pin;
  i2c_bus_config.glitch_ignore_cnt = 7;
  i2c_bus_config.flags.enable_internal_pullup = true;
  ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_config, &user_i2c_handle));
}

I2cMasterBus::~I2cMasterBus() {
}

bool I2cMasterBus::take() {
  return !lock_ || xSemaphoreTake(lock_, LOCK_TIMEOUT) == pdTRUE;
}

int I2cMasterBus::done(int ret) {
  if (ret == ESP_OK) {
    fails_ = 0;
  } else if (++fails_ >= FAILS_BEFORE_RESET) {
    TickType_t now = xTaskGetTickCount();
    if (!resets_ || now - last_reset_ >= RESET_GAP) {
      last_reset_ = now;
      resets_++;
      fails_ = 0;
      esp_err_t r = i2c_master_bus_reset(user_i2c_handle);
      ESP_LOGW("i2c", "bus %d: %d failures in a row (last %s), reset %s (%u so far)", port_, FAILS_BEFORE_RESET,
               esp_err_to_name(ret), r == ESP_OK ? "done" : "failed", (unsigned)resets_);
    }
  }
  if (lock_) xSemaphoreGive(lock_);
  return ret;
}

int I2cMasterBus::i2c_write_buff(i2c_master_dev_handle_t dev_handle, int reg, uint8_t *buf, uint8_t len) {
  if (!take()) return ESP_ERR_TIMEOUT;
  int ret = i2c_master_bus_wait_all_done(user_i2c_handle, WAIT_TIMEOUT_MS);
  if (ret != ESP_OK) return done(ret);
  if (reg == -1) {
    ret = i2c_master_transmit(dev_handle, buf, len, XFER_TIMEOUT_MS);
  } else {
    uint8_t pbuf[257];  // len is a uint8_t
    pbuf[0] = reg;
    for (uint8_t i = 0; i < len; i++) {
      pbuf[i + 1] = buf[i];
    }
    ret = i2c_master_transmit(dev_handle, pbuf, len + 1, XFER_TIMEOUT_MS);
  }
  return done(ret);
}

int I2cMasterBus::i2c_master_write_read_dev(i2c_master_dev_handle_t dev_handle, uint8_t *writeBuf, uint8_t writeLen, uint8_t *readBuf, uint8_t readLen) {
  if (!take()) return ESP_ERR_TIMEOUT;
  int ret = i2c_master_bus_wait_all_done(user_i2c_handle, WAIT_TIMEOUT_MS);
  if (ret != ESP_OK) return done(ret);
  return done(i2c_master_transmit_receive(dev_handle, writeBuf, writeLen, readBuf, readLen, XFER_TIMEOUT_MS));
}

int I2cMasterBus::i2c_read_buff(i2c_master_dev_handle_t dev_handle, int reg, uint8_t *buf, uint8_t len) {
  if (!take()) return ESP_ERR_TIMEOUT;
  int ret = i2c_master_bus_wait_all_done(user_i2c_handle, WAIT_TIMEOUT_MS);
  if (ret != ESP_OK) return done(ret);
  if (reg == -1) {
    ret = i2c_master_receive(dev_handle, buf, len, XFER_TIMEOUT_MS);
  } else {
    uint8_t addr = (uint8_t)reg;
    ret = i2c_master_transmit_receive(dev_handle, &addr, 1, buf, len, XFER_TIMEOUT_MS);
  }
  return done(ret);
}

i2c_master_bus_handle_t I2cMasterBus::Get_I2cBusHandle() {
  return user_i2c_handle;
}
