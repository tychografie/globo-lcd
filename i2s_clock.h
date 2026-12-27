/*
 * i2s_clock.h: a new station without a hiccup in the bed
 *
 * For every station the library stops the I2S, sets the sample rate and starts
 * it again, also when the rate stays the same. The driver then begins again at
 * its first DMA buffer, so whatever was still queued (up to 190 ms) comes out in
 * the wrong order, and at the wrong speed if the rate did change. That went
 * unnoticed while a station change was silent anyway. Now that the soundscape
 * plays straight through it, it's a stumble at every hop.
 *
 * So i2s_clock.cpp steps in between, again at link time:
 *
 *   same rate    the I2S just keeps running. Most stations are 44.1 kHz.
 *   other rate   stopping() lets the sound end properly, the clock changes, and
 *                starting() may fill the DMA before it runs again.
 *
 * REQUIRES the --wrap flags in link_flags.txt (tools/ota.sh and the README
 * pass them). Without them everything still builds and runs, with the stumble.
 */
#pragma once
#include <stdint.h>
#include "driver/i2s_std.h"

struct I2sClockHooks {
  void (*stopping)(uint32_t oldRate);                           // still running
  void (*starting)(i2s_chan_handle_t channel, uint32_t newRate);  // stopped, new clock set
};
extern I2sClockHooks i2sClockHooks;   // set before the first station

// How often the clock really changed since boot, and how often it could stay.
extern volatile uint32_t i2sClockChanges, i2sClockKept;
