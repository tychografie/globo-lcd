// See i2s_clock.h. Only the library's decoder task gets here once it's running
// (and setup() before that), so plain statics will do.
#include "i2s_clock.h"

I2sClockHooks i2sClockHooks = {nullptr, nullptr};
volatile uint32_t i2sClockChanges = 0, i2sClockKept = 0;

static bool     stopAsked = false;   // the library thinks the channel is stopped
static uint32_t rateNow   = 0;       // 0 = what the library starts with, 48 kHz
static bool     slotGiven = false;
static i2s_std_slot_config_t slotNow, slotAsked;

// Field by field: the struct has padding, and that's not always the same.
static bool sameSlot(const i2s_std_slot_config_t& a, const i2s_std_slot_config_t& b) {
  return a.data_bit_width == b.data_bit_width && a.slot_bit_width == b.slot_bit_width &&
         a.slot_mode == b.slot_mode && a.slot_mask == b.slot_mask && a.ws_width == b.ws_width &&
         a.ws_pol == b.ws_pol && a.bit_shift == b.bit_shift && a.left_align == b.left_align &&
         a.big_endian == b.big_endian && a.bit_order_lsb == b.bit_order_lsb;
}

extern "C" {
// Weak: in a build without the --wrap flags these don't exist (and nothing
// calls the wrappers), but the link must still go through.
esp_err_t __real_i2s_channel_disable(i2s_chan_handle_t ch) __attribute__((weak));
esp_err_t __real_i2s_channel_enable(i2s_chan_handle_t ch) __attribute__((weak));
esp_err_t __real_i2s_channel_reconfig_std_slot(i2s_chan_handle_t ch, const i2s_std_slot_config_t* cfg) __attribute__((weak));
esp_err_t __real_i2s_channel_reconfig_std_clock(i2s_chan_handle_t ch, const i2s_std_clk_config_t* cfg) __attribute__((weak));

// The library's order is always: disable, slot, clock, enable. Whether there's
// any need to stop only shows at the clock, so that's where it all happens.
esp_err_t __wrap_i2s_channel_disable(i2s_chan_handle_t) {
  stopAsked = true;
  return ESP_OK;
}

esp_err_t __wrap_i2s_channel_reconfig_std_slot(i2s_chan_handle_t ch, const i2s_std_slot_config_t* cfg) {
  if (!stopAsked) return __real_i2s_channel_reconfig_std_slot(ch, cfg);
  slotAsked = *cfg;
  slotGiven = true;
  return ESP_OK;
}

esp_err_t __wrap_i2s_channel_reconfig_std_clock(i2s_chan_handle_t ch, const i2s_std_clk_config_t* cfg) {
  if (!stopAsked) return __real_i2s_channel_reconfig_std_clock(ch, cfg);
  if (cfg->sample_rate_hz == rateNow && sameSlot(slotAsked, slotNow)) {
    i2sClockKept = i2sClockKept + 1;
    return ESP_OK;
  }
  if (i2sClockHooks.stopping) i2sClockHooks.stopping(rateNow ? rateNow : 48000);
  __real_i2s_channel_disable(ch);
  if (slotGiven) __real_i2s_channel_reconfig_std_slot(ch, &slotAsked);
  esp_err_t err = __real_i2s_channel_reconfig_std_clock(ch, cfg);
  if (i2sClockHooks.starting) i2sClockHooks.starting(ch, cfg->sample_rate_hz);
  __real_i2s_channel_enable(ch);
  slotNow = slotAsked;
  rateNow = err == ESP_OK ? cfg->sample_rate_hz : 0;
  i2sClockChanges = i2sClockChanges + 1;
  return err;
}

esp_err_t __wrap_i2s_channel_enable(i2s_chan_handle_t ch) {
  if (!stopAsked) return __real_i2s_channel_enable(ch);
  stopAsked = false;                  // never stopped, or already running again
  return ESP_OK;
}
}  // extern "C"
