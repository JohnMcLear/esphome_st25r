#pragma once

#include "esphome/core/component.h"
#include "esphome/components/i2c/i2c.h"
#include "esphome/components/st25r/st25r.h"

namespace esphome {
namespace st25r_i2c {

class ST25RI2c : public st25r::ST25R, public i2c::I2CDevice {
 public:
  void setup() override;
  void dump_config() override;

 protected:
  uint8_t read_register(uint8_t reg) override;
  void write_register(uint8_t reg, uint8_t value) override;
  void write_command(uint8_t command) override;
  void write_fifo(const uint8_t *data, size_t len) override;
  void read_fifo(uint8_t *data, size_t len) override;
  // write_fifo() caps a write at 64 bytes, so chain outgoing ISO-DEP frames
  // at 64 whatever the card's FSC allows.
  uint16_t isodep_max_tx_frame_() const override { return 64; }
};

}  // namespace st25r_i2c
}  // namespace esphome
