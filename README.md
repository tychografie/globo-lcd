# Globo

**Wake up in another country.** Every day the alarm fades in a random curated
radio stream from somewhere else in the world, as if you're on holiday.

Internet radio alarm clock for the **LilyGo T-Display-S3** (ESP32-S3, 8MB
PSRAM) with a MAX98357 I2S amplifier. This is the merge of three earlier
prototypes — [globo-eink](https://github.com/tychografie/globo-eink) (the
alarm concept), the original globo-lcd (the visual identity), and tPod (the
streaming engine). Parts list in [INVENTORY.md](INVENTORY.md).

![Globo's screens](screenshots/overview.jpg)

## What it does

- **Daily alarm**: at your wake time it picks a random station from the
  curated world list and fades it in over 20 seconds. Silent streams are
  detected and skipped automatically so the alarm can never be dead air.
- **Posters**: every station is a poster in one of eight color combinations, on
  a field with a little film grain. The name and the city each pick a random
  face (Roboto Condensed, Big Shoulders Inline, Savate, light to black) and are
  stretched to fill the screen edge to edge. (The original flowing gradient is
  still in the code: `theme`.)
- **WiFi onboarding**: no credentials in code. First boot opens a captive
  portal with a join-QR on screen; every network you ever join is remembered
  in NVS and tried strongest-first on boot. When offline, a background
  watcher keeps scanning and joins a remembered network the moment it
  appears — made for the phone-hotspot dance while travelling.
- **Web remote** at `http://globo.local`, in the colors of whatever poster is on
  the screen. Add it to the Home Screen and it opens like an app. Right: the
  page that puts it on your WiFi.

  ![The web remote and the setup page](screenshots/remote.jpg)

- **iPod-style power UX**: 30s screen timeout with soft backlight fade;
  rendering pauses entirely while the screen is dark, and idles while nothing
  on it moves.

## Hardware

- LilyGo T-Display-S3, non-touch (ESP32-S3R8, 170×320 ST7789, 8-bit parallel)
- MAX98357 I2S Class D amplifier breakout (3W)
- 3525 4Ω 3W speaker
- EC11 / KY-040 rotary encoder
- 14500 Li-Ion cell, 3.7V 1600mAh (XH2.54 plug)
- TP4057 USB-C charging board (1A, with cell protection) between the cell and
  the board's 1.25mm battery connector — its USB-C is the external charge
  port; it carries no data, so flashing happens on the onboard USB-C
- SS12F15 SPDT slide switch as hard power switch, in the plus lead between
  TP4057 OUT and the battery connector. Off still charges the cell via the
  external USB-C; the onboard USB-C always powers the board regardless

### Pin map

The encoder and the amp share the header on the 3V3 side: encoder on 1/2/3
next to the 3V3 pin (the far end from the USB-C), amp on 10/11/12 below it.

| Signal | Pin | Notes |
|---|---|---|
| I2S BCLK / LRC / DOUT | 11 / 12 / 10 | DOUT drives the MAX98357 DIN |
| Encoder A / B / SW | 1 / 2 / 3 | P2 header top; module pull-ups or INPUT_PULLUP. GPIO 3 is a strapping pin, but its JTAG strap is ignored with default efuses |
| Buttons | 0 / 14 | onboard |
| Battery ADC | 4 | internal 100k/100k divider |
| Backlight PWM | 38 | internal (TFT_BL) |
| LCD power enable | 15 | internal |
| MAX98357 SD | tie to VIN | always enabled |

## Controls

Everything runs on the EC11 — the onboard buttons sit behind the enclosure
and are unused. Three gestures, and they mean the same everywhere:

| | On the radio | In a menu |
|---|---|---|
| **Turn** | volume | move |
| **Press** | another country | select |
| **Hold** (0.8 s) | menu | back to the radio |

The menu:

- **Alarm off** / **Alarm 08:00**: press to arm. The radio goes quiet and the
  screen turns black with the wake time on it: turn to set it (5 minutes a
  click, a brisk spin goes by the quarter). Press for the **wake-up volume**,
  which is separate from the volume you listen at (and follows it until you set
  one). Hold, then press, turns the
  alarm off and the radio back on.
- **Browse**: two wheels, radio and soundscape. Turn picks, press goes to the
  other wheel. Both have an OFF.
- **Remote control**: a QR code of the web remote. Turn for the IP address.
- **Battery**: only there while running on the cell.
- **Turn off** and **Forget WiFi** ask first.

Good to know:

- Turning the volume all the way down stops the stream; turning it up again
  brings the same station back, also after the sleep timer.
- A hand on the knob while the alarm fades in carries on from what you hear at
  that moment. All the way down silences it.
- If you hesitate for a few seconds, some screens tell you what the knob does.
- A brand-new Globo shows the three gestures once, right after its first WiFi.
- **Hold the knob at boot**: wipe saved WiFi credentials.

Volume, alarm time, wake-up volume and armed state persist across reboots.

## On the road (phone hotspot)

Globo re-joins remembered networks **whenever they appear**, not just at
boot — so the order of operations no longer matters:

1. Power up Globo. If the hotspot isn't broadcasting yet it simply boots
   offline.
2. Turn on the phone's hotspot and stay on the hotspot settings screen —
   phone hotspots only broadcast while that screen is open or a device is
   already attached.
3. Within ~15 s Globo finds it, joins, and the radio resumes on its own.

The first time on a new hotspot the setup portal appears. Hotspot quirks
the flow accounts for:

- **iPhone**: enable **Maximize Compatibility** — Globo is 2.4 GHz-only and
  never sees a 5 GHz-only hotspot.
- Typed credentials are kept even when that first join fails. (Your phone
  being parked on the Globo-Setup portal pauses its own hotspot, so the
  first attempt tends to fail through no fault of yours.) The moment the
  phone lets go and the hotspot resumes, Globo connects by itself.
- While offline the screen has two tabs. **SEARCH** shows what the watcher is
  doing in real time (landing on it searches immediately), **SETUP** is the QR
  code of the setup page. A wrong password is called a wrong password, on the
  screen and on the phone.

## Build

Requires `arduino-cli` with the `esp32:esp32` core (3.x) and the `TFT_eSPI` and
`ESP32-audioI2S` (schreibfaul1, 3.4.5 or newer) libraries.

Copy `User_Setup.h` from this repo to
`~/Documents/Arduino/libraries/TFT_eSPI/User_Setup.h` (T-Display-S3 8-bit
parallel config).

The T-Display-S3 board definition sets `psram_type=opi` but not
`-DBOARD_HAS_PSRAM`, so PSRAM fails to initialize without an override.

It also hardcodes `cdc_on_boot=1` — unlike the generic `esp32s3` board, this
one defaults USB CDC On Boot to *Enabled*, which is the WiFi-deafening mode
the sketch header warns about. `CDCOnBoot=default` (Disabled) must be pinned
on the FQBN for both compile and upload, or inbound connections — web remote,
mDNS, `/api/ota` — stop answering:

The flags in `link_flags.txt` switch on `tcp_window.c` and `i2s_clock.cpp` (see
[Streaming](#streaming)). Without them the build works, but long-haul stations
get the stock, four times smaller, TCP window, and the soundscape stumbles at
every new station. The path has to be absolute. In the Arduino IDE, put
`compiler.c.elf.extra_flags=` with those flags, all on one line, in a
`platform.local.txt` next to the core's `platform.txt`.

```bash
arduino-cli compile \
  --fqbn "esp32:esp32:lilygo_t_display_s3:CDCOnBoot=default" \
  --build-property "build.defines=-DBOARD_HAS_PSRAM" \
  --build-property "compiler.c.elf.extra_flags=\"@$PWD/globo_lcd/link_flags.txt\"" \
  globo_lcd/

arduino-cli upload \
  --fqbn "esp32:esp32:lilygo_t_display_s3:CDCOnBoot=default" \
  --port /dev/cu.usbmodem1101 \
  globo_lcd/
```

With CDC off the console is UART0, not USB — live telemetry comes from the
UDP heartbeat (port 9909) and `/api/status` instead.

### OTA (flash over WiFi)

Once a build with `/api/ota` is on the device, the enclosure never has to
open again for firmware:

```bash
globo_lcd/tools/ota.sh              # builds + uploads to globo.local
globo_lcd/tools/ota.sh 192.168.1.7  # or by IP if mDNS is being mDNS
```

Audio stops during the write (~30s), then the device reboots into the new
firmware. The 16MB scheme has two 3MB app slots, so a failed or aborted
upload leaves the running firmware untouched — but a build that *boots and
then crashes* still needs the USB cable, so try new firmware over USB when
the change is risky.

## Stations

31 curated stations across 6 continents, merged from all three prototypes.
How to find and test new ones: see `../globo-eink/RADIO_STATIONS.md` and
`../globo-eink/extract_stream.py` (M3U8 → direct stream URL). The S3 has
PSRAM, so HTTPS and AAC streams are fine here (unlike the e-ink build).

## Streaming

What keeps the sound going, also with a station on the other side of the world:

- **The place never falls silent.** The soundscape has a task of its own that
  plays it whenever the radio isn't sounding: between stations, while
  connecting, during an outage, without internet, with the radio off. Only a
  deliberate stop (sleep timer, volume 0, armed alarm) silences it.
- **A bigger TCP window** (`tcp_window.c`). TCP can't go faster than window ÷
  round-trip time, and the core's precompiled lwIP has a 5760-byte window: at
  300 ms (Sydney, Tokyo) that is about 126 kbit/s in practice, less than a 128k
  stream needs. With 22976 bytes it's about 570.
- **A second try when the first packet gets lost.** The core waits 3 s before it
  repeats a lost connect request, which is exactly when the connect times out:
  one lost packet and the station counted as dead. Now it tries again after 1 s.
- **A cushion before the radio enters** (`radio_cushion.h`). While the
  soundscape has the stage to itself, the stream is held back instead of
  decoded to silence, so the radio starts with about 3 s in reserve.
- **The place covers for the radio.** When the buffer does run dry, the radio
  fades out, the soundscape plays on, and the radio fades back in once there's
  a new cushion, a bigger one each time it happens within a minute.
- **Clean station changes** (`i2s_clock.cpp`). The radio fades out before it's
  cut, and the I2S keeps running unless the sample rate really changes. If it
  does, the bed fades out and in around it.
- **Reconnects** for what doesn't recover by itself: same station, same bed,
  same colours. After three in a row it moves on to the next station.
- **A bench for dead stations.** One that failed while another worked is skipped
  for half an hour by shuffle, the alarm and the automatic hop. Picked by name,
  it's always tried.
- **Three tasks on core 1**: a pump (socket → 655 KB buffer), the library's
  decoder and the soundscape, the last two with priority. WiFi, the web server
  and the display are on core 0.

`/api/status` shows how it's doing under `net`: `wnd` (TCP window; 5760 means
the linker flags are missing), `bufMs` (playable audio in the buffer), `holding`
(the radio is waiting for its buffer), `bedAlone` (only the soundscape is
sounding), `rebuf` and `recover` (dry spells and reconnects since boot), `clock`
(how often the sample rate changed, and how often it could stay), and `stack`
and `bedStack` (least free stack the decoder and soundscape tasks have had).

## Audio quality

The hardware noise fixes from `../globo-eink/AUDIO_NOISE_FIX.md` apply
verbatim to this build: decoupling capacitors on the amp's VIN, star
grounding, twisted I2S pairs. In software the amp gets a warm tone curve
(+5dB bass / -4dB treble) because the small speaker can't move air at the
low end.

## Type

The letters are outlines, not bitmaps (`type.cpp`): the original curves, filled at
exactly the size and stretch a screen asks for, with smooth edges. A menu row can
grow while it moves, and a two-letter station can be as wide as the screen
without going jagged. Every piece of text is drawn once and kept.

`typefaces.h` is generated from the variable fonts in `tools/fonts/`, together
with the web fonts for the remote:

```bash
pip install fonttools brotli skia-pathops uharfbuzz
python3 tools/gentype.py && python3 web/embed.py
```

Sources (all OFL): [Roboto Condensed](https://fonts.google.com/specimen/Roboto+Condensed),
[Big Shoulders Inline](https://fonts.google.com/specimen/Big+Shoulders+Inline),
[Savate](https://fonts.google.com/specimen/Savate).

## Web pages

`web/index.html` is the remote, `web/setup.html` the WiFi setup page;
`shared.css` and `shared.js` are what they have in common. After a change:

```bash
python3 web/embed.py    # packs both into web_page.h
```

The icons in the remote are from [Lucide](https://lucide.dev) (ISC license).

## Still on the wishlist (from globo-eink)

- Light sleep between idle and alarm (~50× battery improvement on the e-ink
  build; needs an LCD-era power plan, see `../globo-eink/BATTERY_POWER_PLAN.md`)
- Battery-state power policy (CPU scaling, WiFi power modes)
