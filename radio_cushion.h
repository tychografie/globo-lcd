/*
 * radio_cushion.h: when should the radio wait for its buffer?
 *
 * The library owns a 655 KB input buffer but starts playing the moment it
 * holds one maximum-size block, which is also the level where decoding stops
 * again. So playback begins with nothing in reserve and every early hiccup is
 * audible. When it does run dry the library plays each frame as it lands:
 * machine-gun stutter, and the soundscape stops along with it.
 *
 * This class decides when to stop eating. While it says "hold", the decoder
 * is parked, the soundscape carries on alone and the network keeps filling the
 * buffer (holdRadio() in the sketch does that part). Two occasions:
 *
 *   START     a new station waits until a few seconds are banked. The
 *             bed-first choreography already keeps the radio silent for 4 s,
 *             so this costs nothing: that audio used to be decoded and thrown
 *             away, now it becomes the cushion.
 *   REBUFFER  the buffer is nearly dry: fade the radio out, let the place play
 *             on, fade back in with a real cushion. Each repeat within a
 *             minute asks for a bigger one.
 *
 * "Banked" always means bytes ABOVE that decoder floor (3200 bytes in library
 * 3.4.5/3.4.6, 18000 in 3.4.7: ask it, don't assume). What lies below the
 * floor is not playable, however full the buffer looks.
 *
 * Pure logic, no Arduino or library calls: time and fill level come in as
 * arguments, so it can be simulated on a desktop. Everything runs in the
 * decoder task except arm(), which is only called while the decoder is idle;
 * the volatile fields are for other tasks to read.
 */
#pragma once
#include <stdint.h>

class RadioCushion {
 public:
  enum Action { PLAY, FADE_OUT, HOLD };

  static constexpr uint32_t START_BED_MS    = 3000;   // banked before entering
  static constexpr uint32_t START_BARE_MS   = 1500;   // no bed = audible wait
  static constexpr uint32_t START_WAIT_MS   = 3000;   // ...but don't insist
  static constexpr uint32_t REBUF_MS        = 3000;
  static constexpr uint32_t REBUF_STEP_MS   = 2000;   // more after each repeat
  static constexpr uint32_t REBUF_MAX_MS    = 9000;
  static constexpr uint32_t REBUF_WAIT_MS   = 10000;
  static constexpr uint32_t MIN_RELEASE_MS  = 700;    // never re-enter on fumes
  static constexpr uint32_t REPEAT_MS       = 60000;  // "again" = within this
  static constexpr uint32_t DEAD_MS         = 3000;   // no byte for this long
  // At zero the decoder stops by itself and nothing calls us anymore, so act
  // before that: 1/5 s of audio, and never less than a big frame.
  static constexpr uint32_t LOW_MIN_BYTES   = 1200;

  volatile uint32_t rebuffers = 0;       // since boot
  volatile bool     dead      = false;   // holding, and nothing is arriving

  // A new connection is about to open: its first frame waits.
  void arm() {
    state_ = ARMED;
    dead = false;
  }

  // How many radio milliseconds are banked?
  static uint32_t bankedMs(uint32_t banked, uint32_t bytesPerSec) {
    return (uint32_t)((uint64_t)banked * 1000 / clampRate(bytesPerSec));
  }

  // Called with every decoded radio frame.
  Action onFrame(uint32_t banked, uint32_t bytesPerSec, uint32_t now, bool hasBed) {
    switch (state_) {
      case ARMED:
        targetMs_ = hasBed ? START_BED_MS : START_BARE_MS;
        waitMs_   = START_WAIT_MS;
        begin(banked, now);
        return HOLD;
      case PLAYING:
        if (banked >= lowWater(bytesPerSec)) return PLAY;
        rebuffers = rebuffers + 1;
        step_ = (everDry_ && now - lastDryMs_ < REPEAT_MS) ? step_ + 1 : 0;
        everDry_   = true;
        lastDryMs_ = now;
        targetMs_  = REBUF_MS + step_ * REBUF_STEP_MS;
        if (targetMs_ > REBUF_MAX_MS) targetMs_ = REBUF_MAX_MS;
        waitMs_ = REBUF_WAIT_MS;
        state_  = FADED;             // this frame plays out as a fade...
        return FADE_OUT;
      default:                       // ...and the next one waits
        begin(banked, now);
        return HOLD;
    }
  }

  // Called every few ms while holding. gateLeftMs = how long the bed still has
  // the stage to itself. Returns false once the radio may (re-)enter.
  bool keepHolding(uint32_t banked, uint32_t bytesPerSec, uint32_t now, int32_t gateLeftMs) {
    if (banked != lastBanked_) {     // nobody reads while we hold: any change
      lastBanked_ = banked;          // is new data arriving
      lastInMs_ = now;
      dead = false;
    } else if (now - lastInMs_ >= DEAD_MS && banked < FULL_ENOUGH) {
      dead = true;                   // loop() reconnects; the bed plays on
    }
    if (gateLeftMs > 0) return true;
    uint32_t ms = bankedMs(banked, bytesPerSec);
    if (ms >= targetMs_ ||
        (now - holdStartMs_ >= waitMs_ && ms >= MIN_RELEASE_MS)) {
      state_ = PLAYING;
      dead = false;
      return false;
    }
    return true;
  }

 private:
  enum State : uint8_t { PLAYING, ARMED, FADED, HOLDING };
  // A buffer that stopped growing because it is full is not a dead stream.
  static constexpr uint32_t FULL_ENOUGH = 400000;

  static uint32_t clampRate(uint32_t bps) {      // bogus headers: stay sane
    return bps < 4000 ? 4000 : bps > 48000 ? 48000 : bps;
  }
  static uint32_t lowWater(uint32_t bps) {
    uint32_t w = clampRate(bps) / 5;
    return w < LOW_MIN_BYTES ? LOW_MIN_BYTES : w;
  }
  void begin(uint32_t banked, uint32_t now) {
    state_ = HOLDING;
    holdStartMs_ = lastInMs_ = now;
    lastBanked_ = banked;
    dead = false;
  }

  volatile State state_ = ARMED;
  bool     everDry_ = false;
  uint32_t step_ = 0, lastDryMs_ = 0;
  uint32_t targetMs_ = 0, waitMs_ = 0;
  uint32_t holdStartMs_ = 0, lastInMs_ = 0, lastBanked_ = 0;
};
