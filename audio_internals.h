/*
 * audio_internals.h: the few private parts of ESP32-audioI2S we need
 *
 * The library has no API for "keep playing, but stop consuming the stream",
 * for how much of its buffer is playable, or for bounding a TLS connect. That
 * takes a handful of private members. An explicit template instantiation may
 * legally name private members, so this reaches them without a forked or
 * patched library. Types are spelled out in full: if a library update changes
 * one, this file fails to COMPILE instead of misbehaving on the device.
 * Checked against 3.4.5, 3.4.6 and 3.4.7.
 */
#pragma once
#include "Audio.h"

namespace audio_internals {
template <typename Tag, typename Tag::type Member>
struct Expose { friend typename Tag::type reach(Tag) { return Member; } };

#define EXPOSE_AUDIO_MEMBER(Tag, declaration, member)       \
  struct Tag { typedef declaration; friend type reach(Tag); }; \
  template struct Expose<Tag, &Audio::member>

EXPOSE_AUDIO_MEMBER(InputBuffer,  AudioBuffer (Audio::*type),         InBuff);
EXPOSE_AUDIO_MEMBER(BufferLocked, bool (Audio::*type),                m_f_lockInBuffer);
EXPOSE_AUDIO_MEMBER(ValidSamples, int16_t (Audio::*type),             m_validSamples);
EXPOSE_AUDIO_MEMBER(PlayChunk,    void (Audio::*type)(),              playChunk);
EXPOSE_AUDIO_MEMBER(GainRamp,     void (Audio::*type)(),              gain_ramp);
EXPOSE_AUDIO_MEMBER(I2sChannel,   i2s_chan_handle_t (Audio::*type),   m_i2s_tx_handle);
EXPOSE_AUDIO_MEMBER(SecureClient, NetworkClientSecure (Audio::*type), clientsecure);
#undef EXPOSE_AUDIO_MEMBER
}  // namespace audio_internals

// Bytes in the input buffer that can really be played. The decoder refuses to
// touch the last max-size block while the stream runs, so that part is floor.
inline uint32_t audioBankedBytes(Audio& a) {
  using namespace audio_internals;
  AudioBuffer& in = a.*reach(InputBuffer());
  size_t filled = in.bufferFilled(), floor = in.getMaxBlockSize();
  return filled > floor ? (uint32_t)(filled - floor) : 0;
}

// stopSong() raises this flag, then waits 0.3 to 1 s for the decoder to finish
// its frame before it tears everything down. Whoever keeps the decoder busy
// has to watch it and get out of the way.
inline bool audioStopping(Audio& a) {
  using namespace audio_internals;
  return *(volatile bool*)&(a.*reach(BufferLocked()));
}

// Send a finished chunk to I2S and wait until all of it is in the DMA. For use
// in the audio_process_i2s() hook, in place of the library's own write.
//
// Library 3.4.7 gives that write only 5 ms. A DMA buffer is 256 frames, which
// at 24 kHz takes 10.7 ms to come free, so it regularly times out with nothing
// written, and then the library runs the SAME samples through this sketch's
// hook, the EQ and the volume a second time. Writing it all in one go avoids
// that at any sample rate.
inline void audioWriteAll(Audio& a, const int32_t* buf, int16_t frames) {
  using namespace audio_internals;
  size_t written = 0;
  i2s_channel_write(a.*reach(I2sChannel()), buf, frames * 2 * sizeof(int32_t), &written, 100);
  // The library steps its volume ramp once per write attempt, roughly every
  // 6.5 ms. With one attempt per chunk the knob would turn sluggish: catch up.
  uint32_t rate = a.getSampleRate();
  if (rate < 8000) rate = 44100;
  for (int32_t us = (int32_t)(frames * 1000000LL / rate) - 6500; us > 0; us -= 6500)
    (a.*reach(GainRamp()))();
}

// Push `frames` stereo frames that sit in the library's output buffer through
// its own EQ / volume / mono / I2S stages. Blocks on the I2S DMA, so it paces
// itself. May be called from inside audio_process_raw_samples(): the library
// then calls that hook again for this chunk. On return the output stage is idle
// and `frames` samples are marked valid again, exactly as the hook found it.
// Needs audioWriteAll() in the I2S hook: a partial write would leave the outer
// call writing from the wrong offset.
inline void audioPlayNested(Audio& a, int16_t frames) {
  using namespace audio_internals;
  int16_t& valid = a.*reach(ValidSamples());
  valid = frames;
  (a.*reach(PlayChunk()))();
  valid = frames;
}

// The core's TLS client waits 30 s for a TCP connect and 120 s for a handshake
// by default, with the whole audio task stuck behind it. An alarm clock can't.
inline void audioSetTlsTimeouts(Audio& a, uint32_t connectMs, uint32_t handshakeS) {
  using namespace audio_internals;
  NetworkClientSecure& c = a.*reach(SecureClient());
  c.setConnectionTimeout(connectMs);
  c.setHandshakeTimeout(handshakeS);
}
