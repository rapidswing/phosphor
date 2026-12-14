#ifndef I2C_BSP_H
#define I2C_BSP_H

#include <driver/i2c_master.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

// One I2C master bus. Every transfer is short and has a short timeout, and the bus is reset (nine clocks to free a
// device holding SDA low, and the controller's state machine) after a few failures in a row, so a glitch costs a few
// failed reads instead of seconds per read for ever after. A lock serializes the tasks that share the bus (the main
// loop, the radio task, the motion task), so a reset never cuts into a transfer of another task.
class I2cMasterBus {
private:
  i2c_master_bus_handle_t user_i2c_handle = NULL;
  SemaphoreHandle_t lock_ = NULL;
  int port_ = 0;
  uint8_t fails_ = 0;           // failed transfers in a row
  TickType_t last_reset_ = 0;
  uint32_t resets_ = 0;
  bool take();
  int done(int ret);            // gives the lock back; counts failures and resets the bus when it seems stuck
public:
  I2cMasterBus(int scl_pin, int sda_pin, int i2c_port);
  ~I2cMasterBus();

  int i2c_write_buff(i2c_master_dev_handle_t dev_handle, int reg, uint8_t *buf, uint8_t len);
  int i2c_master_write_read_dev(i2c_master_dev_handle_t dev_handle, uint8_t *writeBuf, uint8_t writeLen, uint8_t *readBuf, uint8_t readLen);
  int i2c_read_buff(i2c_master_dev_handle_t dev_handle, int reg, uint8_t *buf, uint8_t len);
  i2c_master_bus_handle_t Get_I2cBusHandle();
  uint32_t Resets() const { return resets_; }
};

#endif