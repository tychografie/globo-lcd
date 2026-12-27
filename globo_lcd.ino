/*
 * GLOBO LCD — wake up in another country
 *
 * Every day the alarm fades in a random curated radio stream from somewhere
 * else in the world, as if you're on holiday. Flowing metaball gradient with
 * stretched variable-width typography; each station hop rerolls the identity.
 *
 * Merge of three projects (see INVENTORY.md):
 *   globo-lcd   → visual identity (gradient, palettes, stretched type)
 *   tPod        → engine (audio task, WiFi portal + QR, encoder ISR, battery,
 *                 screen timeout/backlight fade)
 *   globo-eink  → concept (alarm, 20s fade-in, stream validation/auto-retry)
 *
 * Hardware:
 *   LilyGo T-Display-S3 (ESP32-S3R8, 170x320 ST7789, 8MB PSRAM)
 *   MAX98357 I2S 3W amp + 3525 4ohm 3W speaker  — soldered on the P1 header
 *   EC11 / KY-040 rotary encoder                — on the P2 header (top, by 3V)
 *   JST 1.25mm 3.7V 1200mAh LiPo, extra USB-C wired to the onboard USB pads
 *
 * Build (arduino-cli): esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,
 *   PartitionScheme=app3M_fat9M_16MB + build.defines=-DBOARD_HAS_PSRAM
 *   + the linker flags in link_flags.txt (faster long-haul streaming, see README;
 *   without them it builds and runs, just slower)
 *   ⚠ CDCOnBoot MUST stay OFF (default). With the console on USB-Serial-JTAG
 *   ("cdc"), a plugged-but-idle USB port degrades WiFi RX so badly that all
 *   inbound connections (web remote, mDNS) go deaf while outbound streaming
 *   still works — hours were lost to this. Console is UART0; live telemetry
 *   comes from the UDP heartbeat (port 9909) and /api/status instead.
 *
 * Web remote: http://globo.local — volume, stations, EQ, alarm, sleep timer.
 *
 * Controls — EC11 only (the onboard buttons are behind the enclosure):
 *   turn                      volume
 *   press                     somewhere else: a random station
 *   hold (0.8s)               menu, and back out of it: Alarm / Browse / Remote
 *                             control / Battery / Turn off / Forget WiFi / Back
 *                             turn = move, press = select
 *   hold encoder at boot      wipe saved WiFi credentials
 */

#include <TFT_eSPI.h>
#include <SPI.h>
#include <FS.h>
using fs::FS;          // TFT_eSPI defines FS_NO_GLOBALS on S3, undo it
#include <WiFi.h>
#include <DNSServer.h>   // captive redirect for the offline setup hub
#include <WebServer.h>
#include <ESPmDNS.h>
#include <WiFiUdp.h>
#include <Preferences.h>
#include <vector>
#include <algorithm>
#include <time.h>
#include <qrcode.h>    // Espressif's esp_qrcode API (in core)
#include <FFat.h>      // 9MB fat partition holds the soundscape loops
#include <Update.h>    // OTA firmware writes (/api/ota)
#include "Audio.h"     // ESP32-audioI2S by schreibfaul1 (3.4.5 or newer)
#include <atomic>
#include "audio_internals.h"  // library internals the stream cushion needs
#include "radio_cushion.h"    // when the radio waits for its buffer
#include "i2s_clock.h"        // a new station without a hiccup in the bed
#include <esp_sleep.h>
#include <esp_wifi.h>
#include "driver/rtc_io.h"

#include "type.h"              // letters as outlines: sharp at any size and stretch
#include "typefaces.h"         // Roboto Condensed, Big Shoulders Inline, Savate

// ── Pins ─────────────────────────────────────────────────
// Audio sits on the 10/11/12 side of the header; the encoder gets the top of
// the P2 header next to 3V — physically the far end from the USB-C connector.
#define PIN_POWER_ON  15
#define PIN_BACKLIGHT 38   // TFT_BL — PWM dim/off for screen timeout
#define I2S_BCLK      11   // MAX98357 BCLK
#define I2S_LRC       12   // MAX98357 LRC/WS
#define I2S_DOUT      10   // MAX98357 DIN
#define PIN_ENC_A     1    // EC11 S1 — quadrature A
#define PIN_ENC_B     2    // EC11 S2 — quadrature B
#define PIN_ENC_SW    3    // EC11 KEY (strapping pin, but JTAG strap is
                           // ignored with default efuses — safe as input)
#define PIN_BAT_ADC   4    // VBAT/2 via the board's 100k/100k divider

#define BAT_FULL_MV  4200
#define BAT_EMPTY_MV 3300

#define SCREEN_TIMEOUT_MS 30000
#define BACKLIGHT_BRIGHT  255
#define BACKLIGHT_NIGHT   50    // an armed Globo, left alone next to the bed
#define BACKLIGHT_OFF     0

// ── Display ──────────────────────────────────────────────
TFT_eSPI tft = TFT_eSPI();
TFT_eSprite spr = TFT_eSprite(&tft);          // full-screen canvas

// Running text comes in four sizes, the poster type in any (see Typography).
struct TextStyle { const Typeface* face; float px; };         // px per em
const TextStyle UI_BIG   = {&RobotoBlack,  35.25f};
const TextStyle UI_ROW   = {&RobotoBlack,  23.5f};
const TextStyle UI_LABEL = {&RobotoBlack,  16.5f};
const TextStyle UI_BODY  = {&RobotoMedium, 18.0f};

// Declared up here so the .ino auto-prototypes compile.
struct DisplayType {
  char            text[24] = "";
  const Typeface* face = nullptr;
  int             w = 0, h = 0;
  uint8_t*        cov = nullptr;
};
struct TextMap;
typedef void (*BrowseEntry)(int i, const char*& name, const char*& place);

#define SW 320
#define SH 170
#define HALF_W (SW / 2)
#define HALF_H (SH / 2)

// QR plumbing (shared by the setup portal and the network/remote card).
static int g_qrX0 = 0, g_qrY0 = 0, g_qrScale = 4;
static int g_qrMargin = 8;        // white quiet zone around the code

// ── Audio ────────────────────────────────────────────────
Audio audio;

// ── Web remote ───────────────────────────────────────────
// A control surface served by the device itself: http://globo.local. All
// handlers run in loop() context (core 1) — the exact same context as the
// encoder path — so they can safely reuse changeVolume()/requestStation()
// and the g_connectRequest plumbing without new locking.
WebServer server(80);
// UDP heartbeat telemetry: opening USB serial resets the S3, so the only way
// to watch a long-running device is to have it broadcast its own vitals.
// Listen with:  nc -ul 9909   (or any UDP listener on the LAN)
WiFiUDP telem;
volatile uint32_t g_webHits = 0;   // requests actually served

// Now-playing title from the stream's ICY metadata. Written by the audio
// callback (audio task), read by the web status handler (loop task) — a spin
// mux guards the copy both ways.
static portMUX_TYPE titleMux = portMUX_INITIALIZER_UNLOCKED;
static char g_streamTitle[128] = "";

// Framebuffer screenshot (/api/screen): the UI task copies the sprite into a
// PSRAM snapshot right after a push (no tearing), the handler streams it as
// raw byte-swapped RGB565. Converted to PNG on the client side.
static uint16_t*      g_shotBuf     = nullptr;
volatile bool         g_shotRequest = false;
volatile bool         g_shotReady   = false;

// Sleep timer (web-only feature): stop the stream after N minutes, with a
// gentle 15s fade so it never cuts out mid-note.
uint32_t sleepAtMs        = 0;   // 0 = no timer
bool     sleepFading      = false;
uint32_t sleepFadeStartMs = 0;
#define SLEEP_FADE_MS 15000

// ── WiFi ─────────────────────────────────────────────────
// No creds in code: first boot (or a wipe) raises the offline hub — an open
// AP with our own captive setup page, and a join-QR on the LCD's SETUP tab.
const char* WIFI_AP_NAME = "Globo-Setup";

// Runtime WiFi watcher — the travel fix. Boot-time ensureWiFi() is a one-shot,
// but on the road the network appears AFTER boot: a phone hotspot only
// broadcasts while its settings screen is open (or a client is attached), so
// "power up Globo, then fumble the hotspot on" used to mean permanent offline
// until a restart. The watcher runs from loop(): whenever the link is down it
// rescans for remembered networks every WW_SCAN_EVERY_MS and joins the
// strongest one that shows up — flip the hotspot on and Globo walks in by
// itself, no reboot, no portal. States: ONLINE (link up, idle) → WAIT
// (countdown to next scan) → SCANNING (async scan in flight) → JOINING
// (WiFi.begin issued, waiting on the handshake) → back to WAIT or ONLINE.
enum WifiWatch { WW_ONLINE, WW_WAIT, WW_SCANNING, WW_JOINING };
static WifiWatch wwState = WW_ONLINE;
static uint32_t  wwNextMs = 0;          // WW_WAIT: when the next scan fires
static uint32_t  wwJoinT0 = 0;          // WW_JOINING: when the attempt started
static String    wwSsid;                // network the current attempt targets
// How the last join ended. The setup page and the hub both tell it like it is.
enum JoinResult { JOIN_NONE, JOIN_BUSY, JOIN_OK, JOIN_PASSWORD, JOIN_MISSING, JOIN_FAILED };
static volatile JoinResult wwJoin = JOIN_NONE;
static char      wwJoinName[33] = "";   // ...and which network that was about (scanMux)
static bool      wwJoinPicked = false;  // somebody chose it just now, by hand
static volatile uint8_t wwReason = 0;   // the driver's own word for the last refusal
static uint32_t  hubLeaveAtMs = 0;      // online, but a phone still wants to read that
static int       g_savedNetCount = 0;   // cached — NVS is too slow per frame
#define WW_SCAN_EVERY_MS   12000
#define WW_JOIN_TIMEOUT_MS 12000
#define WW_DROP_GRACE_MS    8000  // core autoReconnect gets first shot at a drop

// Services that normally start in setup() right after a successful connect.
// When the first connect happens mid-session (watcher), they start then.
static bool g_webUp = false, g_ntpUp = false;

// ── Offline hub: soft-AP + captive setup page + search, all at once ──
// While offline the device runs WIFI_AP_STA: the Globo-Setup AP serves a
// poster-styled setup page (our own web server + DNS hijack — WiFiManager is
// gone) WHILE the watcher keeps scanning for remembered networks. The LCD
// shows a two-tab hub (SEARCH | SETUP); menu and radio are online-only.
static DNSServer g_dns;
static volatile bool g_hubUp = false;
static int  hubTab  = 1;               // 0 = SEARCH, 1 = SETUP (set on hub start)

// Last scan results, cached for the setup page — written by the watcher on
// scan completion (loop task), read by /api/scan (web task). Mux-guarded.
struct ScanHit { char ssid[33]; int8_t rssi; bool known, open; };
static ScanHit g_scanHits[15];
static volatile int g_scanHitCount = 0;
static volatile bool g_scanAsked = false;  // the setup page wants a fresh look
static portMUX_TYPE scanMux = portMUX_INITIALIZER_UNLOCKED;

// Saved-network names for the hub's SEARCH ticker (UI task reads these; NVS
// is too slow to query per frame).
static char g_savedSsids[8][33];

// A credential fresh from the setup page jumps the watcher's queue.
static String wwForceSsid, wwForcePsk;
static volatile bool wwForcePending = false;
void startWifiHub();
void stopWifiHub();

// Explicit prototypes: the .ino auto-prototype misses these (each is used
// before its definition — the retry hook in onShortPress, the web bring-up
// in the watcher's onWifiRegained).
void wifiWatcherRetryNow();
void webSetup();
void recoverStream(const char* why);

// ── Time ─────────────────────────────────────────────────
const char* TZ_INFO    = "CET-1CEST,M3.5.0,M10.5.0/3";  // Europe/Amsterdam
const char* NTP_SERVER = "pool.ntp.org";

// ── Stations ─────────────────────────────────────────────
// Union of the tPod and globo-lcd lists, deduped. Curation rules in
// ../globo-eink/RADIO_STATIONS.md still apply, but the S3 has PSRAM so
// HTTPS and AAC streams are fine here. Plain http is still the better pick when
// a station offers both: no TLS handshake to sit through on every hop, and no
// TLS buffers and decryption for as long as it plays.
struct Station {
  const char* name;
  const char* country;
  const char* city;
  const char* url;
};

const Station STATIONS[] = {
  {"SUBASIO",   "Italia",      "ASSISI",       "http://icy.unitedradio.it/Subasio.mp3"},
  // Radio Globo Roma cut (newradio.it injects geo-targeted preroll ads);
  // its replacement Tele Radio Stereo cut too (Tycho). Roma lives on via TRE.
  {"WWOZ",      "USA",         "NEW ORLEANS",  "http://wwoz-sc.streamguys1.com:80/wwoz-hi.mp3"},
  {"WFMU",      "USA",         "JERSEY CITY",  "http://stream0.wfmu.org/freeform-128k.mp3"},
  // dublab_b = 128k (the _a is 192k with ~12% delivery headroom from LA — lags)
  {"DUBLAB",    "USA",         "LOS ANGELES",  "http://dublab.out.airtime.pro:8000/dublab_b"},
  {"NTS",       "UK",          "LONDON",       "http://stream-relay-geo.ntslive.net/stream"},
  {"CLASSIC",   "UK",          "LONDON",       "http://media-the.musicradio.com:80/ClassicFMMP3"},
  {"FIP",       "France",      "PARIS",        "http://icecast.radiofrance.fr/fip-midfi.mp3"},
  // NOVA cut: inline geo-targeted ads (Tycho). FIP + CULTURE carry Paris.
  {"JAZZ",      "Suisse",      "BERN",         "http://stream.srg-ssr.ch/m/rsj/mp3_128"},
  {"SEVILLANAS","Espana",      "SEVILLA",      "http://radio.wesped.com:8000/stream"},
  // Relaxed talk radios (Tycho's ask) — all verified ≥30% delivery headroom:
  {"CULTURE",   "France",      "PARIS",        "https://icecast.radiofrance.fr/franceculture-midfi.mp3"},
  {"TRE",       "Italia",      "ROMA",         "https://icestreaming.rai.it/3.mp3"},
  {"WORLD",     "UK",          "LONDON",       "http://stream.live.vc.bbcmedia.co.uk/bbc_world_service"},
  {"RN",        "Australia",   "SYDNEY",       "https://live-radio01.mediahubaustralia.com/2RNW/mp3/"},
  {"SHONAN",    "Japan",       "ZUSHI",        "http://shonanbeachfm.out.airtime.pro:8000/shonanbeachfm_a"},
  {"BYLGJAN",   "Iceland",     "REYKJAVIK",    "http://icecast.365net.is:8000/orbbylgjan.aac"},
  {"TBILISI",   "Georgia",     "TBILISI",      "http://iis.ge:8000/radiotbilisi.mp3"},
  {"MOSAIQUE",  "Tunisia",     "TUNIS",        "https://radio.mosaiquefm.net/mosalive"},
  {"MEDINA",    "Morocco",     "MARRAKECH",    "http://cast5.my-control-panel.com/proxy/marrakec/stream"},
  {"DAKAR",     "Senegal",     "DAKAR",        "http://listen.senemultimedia.net:8090/stream"},
  {"AMALIA",    "Portugal",    "LISBOA",       "http://centova.radios.pt:9496/stream"},
  {"2X4",       "Argentina",   "BUENOS AIRES", "https://media.radios.ar:9270/"},
  {"BATUTA",    "Brasil",      "SAO PAULO",    "http://radioims.out.airtime.pro:8000/radioims_a"},
  {"OKAPI",     "Congo",       "KINSHASA",     "http://rs1.radiostreamer.com:8000/;"},
  {"AKABOOZI",  "Uganda",      "KAMPALA",      "http://162.244.80.52:8732/stream"},
  {"AL BAL",    "Lebanon",     "BEIRUT",       "http://albal-lbnet2.radioca.st/stream"},
  {"TOKYO",     "Japan",       "TOKYO",        "http://freefm80.radioca.st/"},
  {"UNAM",      "Mexico",      "MEXICO DF",    "https://tv.radiohosting.online:9484/stream"},
  {"UNIDAS",    "Guatemala",   "GUATEMALA",    "http://stream.zenolive.com/z96sq8tndseuv"},
  {"SALSA",     "Puerto Rico", "SAN JUAN",     "http://cast4.my-control-panel.com/proxy/elpozosalsa/;"},
  {"BOLEROS",   "Peru",        "LIMA",         "https://stream.zeno.fm/5t45zksv7mruv"},
  {"PICHINCHA", "Ecuador",     "QUITO",        "https://icecast.radiopichincha.com/radiopichincha"},
  // 3RRR cut: laggy long-haul + "weird talking radio" (Tycho). RN keeps AU.
};
const int STATION_COUNT = sizeof(STATIONS) / sizeof(STATIONS[0]);
int currentStation = 0;   // randomized in setup() — shuffle on every boot

// ── Browse (split-screen combo picker) ───────────────────
// Left column = radio (OFF + stations), right = soundscape (NONE + catalog).
// Tap toggles the active column, rotate flicks through it, hold exits.
int      browseCol = 0;                   // 0 = radio column, 1 = scape column
int      browseRadio = 1;                 // 0 = OFF, else 1 + station index
int      browseBed = 0;                   // 0 = NONE, else bed index
uint32_t browseConnectAtMs = 0;           // debounced radio connect while browsing

// ── Ambience mix (radio + place) ─────────────────────────
// A soundscape bed mixed UNDER the live radio — "listening to a radio in
// that country". Beds are pre-mixed on the Mac (soundscapes/mix_presets.py),
// stored as headerless IMA-ADPCM mono @16kHz on FFat, streamed into a ring
// by the audio task and added to the decoded stream inside the lib's
// audio_process_raw_samples() hook (pre-volume, pre-EQ: the bed follows the
// volume knob and the tone preset). The same hook runs the slow auto-gain
// that levels out wildly different station loudness.
// THE soundscape catalog — one list, two uses: layered under the radio, or
// standalone (radio off → a tiny silent MP3 keeps the pipeline running and
// the bed plays through the same mixer at full level). Every station change
// rolls a random one (sometimes none). No fixed setting by design.
struct MixPreset { const char* name; const char* place; const char* file; float level; };
const MixPreset MIXES[] = {
  {"SAILING", "OPEN SEA",     "/mix_waves.ima",   0.45f},
  {"SEASIDE", "GULL COAST",   "/mix_seaside.ima", 0.45f},
  {"RAINY",   "SLOW MORNING", "/mix_rainy.ima",   0.40f},
  {"THUNDER", "FAR AWAY",     "/mix_thunder.ima", 0.45f},
  {"WIND",    "OPEN MOOR",    "/mix_wind.ima",    0.42f},
  {"JUNGLE",  "CANOPY",       "/mix_jungle.ima",  0.42f},
  {"GARDEN",  "MARCH GARDEN", "/mix_garden.ima",  0.42f},
  {"CITY",    "KATHMANDU",    "/mix_city.ima",    0.45f},
  {"BARISTA", "CORNER CAFE",  "/mix_barista.ima", 0.40f},
  {"STREET",  "MARKET DAY",   "/mix_street.ima",  0.40f},
  {"TRAIN",   "SLEEPER CAR",  "/mix_train.ima",   0.42f},
};
const int MIX_COUNT = sizeof(MIXES) / sizeof(MIXES[0]);
volatile int mixAutoSel = 0;              // the bed rolled for this station (0 = none)
// Solo level: 0.85 drove the 3W amp hard enough that a sustained loud bed
// (surf) browned out the flaky USB supply and dropped the whole board off
// the bus. 0.55 is still clearly foreground and leaves power headroom.
#define BED_SOLO_LEVEL 0.55f              // bed level when the radio is off

// Radio-off = pure soundscape: no stream, no decoder, just the bed task.
bool          radioOff = false;
volatile bool g_placeRequest = false;     // audio task: stop the radio, the place stays
// While a bed is rolled, the radio fades in AFTER the place establishes
// itself: the place alone first, then a 2.5s ease-in (Tycho's choreography).
// The stream isn't muted meanwhile but held back, so those seconds end up in
// the buffer instead of being decoded to silence (see holdRadio).
volatile uint32_t g_radioGateMs = 0;      // when the fade-in starts (0 = open)

// activeMixIdx() / rollMixCombo() live next to the mixer code below — putting
// function definitions this early breaks the .ino auto-prototype ordering.

#define AMB_RING 16384                    // 1s of 16kHz PCM, power of two
static int16_t* ambRing = nullptr;        // PSRAM
// Total-sample counters (mask to ring). One writer each: the bed task owns
// ambWr and ambSkip; ambRd belongs to whoever is mixing (see outMux). A bed
// switch doesn't reset them, it asks the reader to skip to where the new bed
// begins.
static std::atomic<uint32_t> ambWr{0}, ambRd{0}, ambSkip{0};
static volatile bool ambReady = false;    // a readable bed file is open
static File     ambFile;
static int      ambOpenFor = 0;           // which mixSel the file belongs to
// IMA-ADPCM decoder state (continuous stream, resets at file start)
static int32_t  imaPred = 0;
static int      imaIdx  = 0;

// Stream health. The pump task fills the library's input buffer, the library's
// decoder task empties it; RadioCushion decides when the decoder has to wait.
extern "C" { extern volatile uint32_t g_tcpStreamWnd; }   // tcp_window.c
static RadioCushion cushion;
static volatile bool     g_holding      = false;  // decoder parked, bed plays on
static volatile bool     g_streamWanted = true;   // false after a deliberate stop (sleep timer...)
static volatile uint32_t g_lastFrameMs  = 0;      // last decoded frame (0 = none yet)
static uint32_t          g_recoveries   = 0;      // reconnects by checkStream(), since boot

// The speaker has two players: the decoder task (radio + bed, while a station
// is sounding) and the bed task (the bed alone, whenever it isn't). Whoever
// holds outMux is mixing. g_placeOn is the master switch: on from the first
// station or soundscape, off after a deliberate stop.
static SemaphoreHandle_t outMux         = nullptr;
static volatile bool     g_placeOn      = false;
static volatile bool     g_bedAlone     = false;  // the bed task has the speaker
static volatile uint32_t g_lastOutMs    = 0;      // the decoder last fed the speaker
static TaskHandle_t      bedTaskHandle  = nullptr;
static volatile bool     g_reclocking   = false;  // the I2S is changing sample rate
enum : uint8_t { EXIT_NONE, EXIT_FADE, EXIT_GONE };
static volatile uint8_t  g_radioExit    = EXIT_NONE;   // the current radio is leaving

// AGC: normalize very different station levels. Slow envelope → slow gain.
static float agcEnv = 0.0f, agcGain = 1.0f;
volatile bool g_agcReset = false;         // set on any source change
bool agcOn = true;                        // persisted ("agc")

// FFat cannot serve a bed read and an upload write at once — uploads with an
// active reader produced 0-byte files. The upload handler raises this flag;
// ambService pauses (and scape playback is stopped) for the duration.
volatile bool g_uploadActive = false;

// ── State ────────────────────────────────────────────────
Preferences prefs;

enum UiMode {
  MODE_RADIO,        // gradient + station typography
  MODE_MENU,         // settings: spin through big stretched menu words
  MODE_BROWSE,       // split screen: radio column × soundscape column
  MODE_INFO_NET,     // SSID / IP / signal card
  MODE_INFO_BAT,     // voltage / charge card
  MODE_WIFI_RESET,   // No/Yes confirmation, then wipe + restart
  MODE_OFF_CONFIRM,  // "Turn off?" No/Yes before deep sleep
  MODE_WIFI_HUB,     // offline: SEARCH | SETUP tabs (watcher + captive AP)
};
UiMode uiMode = MODE_RADIO;
bool g_splashPreview = false;   // dev: uiTask renders the boot splash instead
// Which mode the previous frame rendered — screens use this to snap their
// entrance state instead of animating from wherever they last were.
UiMode g_lastRenderMode = MODE_RADIO;

// iPod-style menu. Index meaning is fixed (see menuSelect); the toggle item's
// label is rendered dynamically from alarmArmed.
enum { MI_TOGGLE_ALARM, MI_BROWSE, MI_NETWORK, MI_BATTERY, MI_TURN_OFF, MI_WIFI_RESET, MI_BACK };
const char* MENU_ITEMS[] = {"Alarm", "Browse", "Network", "Battery", "Turn off", "Forget WiFi", "Back"};
#define MENU_COUNT 7
int  menuIdx = 0;
bool powerOffYes = false;      // selection on the turn-off confirm screen
bool armedEditVol   = false;   // on the armed clock, tap toggles time ⇄ wake volume
bool wifiResetYes = false;          // selection on the confirm screen
uint32_t uiLastInputMs = 0;         // last touch: motion, hints
bool g_showTips = false;            // the one-time "turn, press, hold" card
uint32_t g_tipsAtMs = 0;

int  volumeLevel = 12;             // 0..21 (mirrors audio.setVolume)
int  alarmHour   = 8;
int  alarmMinute = 0;
bool alarmArmed  = false;

// ── Tone / EQ ────────────────────────────────────────────
// audio.setTone() is a 3-band parametric EQ: low-shelf @500Hz, peaking @1800Hz
// (the presence/voice band), high-shelf @6000Hz, each ±12dB. The library
// pre-attenuates the whole signal by the largest *boost* to avoid clipping, so
// a cut is "free" loudness but a boost costs it. These presets lean on cuts and
// a modest 1800Hz presence bump — the tiny speaker can't reproduce deep bass, so
// a big low-shelf boost would only throw away level for rumble you never hear.
// This little driver has a harsh, peaky midrange/treble ("shouts at the top"),
// so every usable preset CUTS the high shelf — boosting 1800/6000Hz on it is
// physically painful. Warmth (low shelf) is cheap and pleasant; the top gets
// tamed, not lifted. Flat is kept only as a bright reference.
// The tone is DUSK, full stop — Tycho auditioned two generations of presets
// (Warm/Balanced/Voice/Flat, then five Mellow variants) and landed here:
// warm low shelf, recessed mids, maximum tamed top. No picker anymore.
#define TONE_LOW   6.0f
#define TONE_PEAK -4.0f
#define TONE_HIGH -10.0f
bool loudnessComp = true;   // Fletcher-Munson: lift warmth when quiet

// Loading: true from connect-request until the decoder reports a bitrate.
volatile bool g_loading        = true;
volatile bool g_connectRequest = false;   // audio task picks this up
volatile bool g_streamEof      = false;   // set from the audio callback
uint32_t connectStartMs = 0;
int      retryAttempts  = 0;
#define STREAM_VALIDATE_MS 8000    // silent for 8s → try the next station
#define MAX_RETRY_ATTEMPTS 8
// connecttohost() told us outright the host is dead (DNS/TCP/TLS/HTTP error).
// No need to sit out the validate window — hop on after a short dwell.
volatile bool g_connectFailed = false;
#define CONNECT_FAIL_DWELL_MS 1200

// Alarm fade-in (globo-eink): 20s from silence to the saved volume.
bool     alarmFading  = false;
uint32_t fadeStartMs  = 0;
#define FADE_DURATION_MS 20000

// Arming the alarm silences the radio: fade the current stream out (3s), stop
// it, and wait quietly until the alarm time — then start a fresh station and
// fade in. alarmSilenced = armed & waiting (stream stopped).
bool     alarmSilenced  = false;
bool     alarmFadeOut   = false;   // ramping volume down before the stop
uint32_t fadeOutStartMs = 0;
// The volume the alarm fades up to. A setting of its own: you may fall asleep to
// a whisper, and a whisper won't wake you.
int      alarmWakeVol   = 12;
bool     wakeVolSet     = false;   // until someone picks one, it follows the radio
#define WAKE_VOL_MIN 3             // an alarm you can turn off by accident isn't one
#define FADE_OUT_MS 3000
volatile bool g_stopRequest = false;   // audio task: stop the current stream
bool     alarmPending   = false;   // woke from deep sleep for the alarm — don't re-sleep

// iPod menu labels: the toggle item shows its state, everything else is static.
// The alarm item states its state quietly (Braun, not shouting): armed shows
// the actual wake time, disarmed reads "Alarm off". Tap still toggles.
// Battery (tPod): EMA-smoothed VBAT, polled ~1Hz. (Lives above menuLabel —
// the label prints the percentage.)
static int   g_batPct = -1;
static float g_batMvEma = 0.0f;
static bool  g_batCharging = false;   // inferred from the trend, see updateBattery

const char* menuLabel(int idx) {
  static char buf[16];
  if (idx == MI_TOGGLE_ALARM) {
    if (alarmArmed) snprintf(buf, sizeof(buf), "Alarm %02d:%02d", alarmHour, alarmMinute);
    else            snprintf(buf, sizeof(buf), "Alarm off");
    return buf;
  }
  if (idx == MI_NETWORK) {  // says what it IS; the address appears on arrival
    if (WiFi.status() == WL_CONNECTED) return "Remote control";
    return (wwState == WW_SCANNING || wwState == WW_JOINING) ? "Searching" : "Offline";
  }
  if (idx == MI_BATTERY && batteryPresent()) {
    static char bat[16];
    snprintf(bat, sizeof(bat), g_batCharging ? "Charging %d%%" : "Battery %d%%", g_batPct);
    return bat;
  }
  return MENU_ITEMS[idx];
}

uint32_t lastAlarmChange   = 0;   // 10s guard against trigger-while-adjusting
uint32_t volOverlayUntil   = 0;   // transient volume overlay
uint32_t lastFrame = 0, lastSecond = 0, lastHeartbeat = 0;
uint32_t g_frameCount = 0, g_renderMsAcc = 0;   // render diagnostics

// Screen timeout / backlight fade (tPod)
bool     screenAwake    = true;
uint32_t lastActivityMs = 0;
static int      g_blTarget  = BACKLIGHT_BRIGHT;
static int      g_blCurrent = 0;
static uint32_t g_blLastMs  = 0;
static const uint32_t BL_FADE_UP_MS   = 220;   // wake must feel instant; the
                                               // slow part belongs to sleep
static const uint32_t BL_FADE_DOWN_MS = 700;


// ── Themes ───────────────────────────────────────────────
// Two visual templates for the now-playing identity. FLOW is the original
// drifting metaball gradient. POSTER is typography-first: a flat curated
// color field (film grain kept — it reads as print), edge-to-edge type in
// paired ink colors, like a type-foundry specimen poster. Each station hop
// rerolls the poster combo just like it rerolls the gradient palette.
// System screens (menu/info/alarm) always stay on the FLOW gradient.
// POSTER is the theme — Tycho's verdict. The FLOW gradient code stays in the
// tree (splash/menu could revive it) but there is no picker, no pref.
enum Theme { THEME_FLOW = 0, THEME_POSTER = 1 };
const int theme = THEME_POSTER;

struct PosterCombo {
  const char* name;
  uint8_t bg[3], ink[3], ink2[3];   // field, station name, city
};
const PosterCombo POSTER_COMBOS[] = {
  {"Electric", { 35,  80, 255}, { 12,  12,  16}, {246, 244, 238}},  // cobalt / black / white
  {"Acid",     {185, 228,  48}, { 15,  15,  20}, { 35,  80, 255}},  // acid green / black / blue
  {"Blush",    {255, 203, 208}, {232,  72,  22}, {180,  45,  15}},  // pale pink / orange-red
  {"Signal",   {228,  30,  25}, { 12,  10,  12}, {250, 245, 235}},  // red / black / white
  {"Noir",     { 10,  10,  13}, {248, 246, 240}, {135, 135, 140}},  // black / white / grey
  {"Ultra",    {  9,   9,  11}, {255, 122,  30}, {216,  62, 200}},  // black / orange / magenta
  {"Cream",    {243, 236, 218}, { 28,  38,  95}, {210,  60,  35}},  // cream / navy / red
  {"Butter",   { 28,  48, 165}, {255, 210,  60}, {242, 240, 232}},  // cobalt / butter / white
};
#define POSTER_NIGHT 4             // Noir: what an armed Globo wears
#define POSTER_COMBO_COUNT (int)(sizeof(POSTER_COMBOS) / sizeof(POSTER_COMBOS[0]))
int posterIdx = 0;

// Frame-wide ink palette, set at the top of renderFrame: every screen (menu,
// sound, info cards, overlays) draws with these so the whole UI follows the
// theme. FLOW = white/grey on gradient; POSTER = the combo's paired inks.
uint16_t g_inkPri = TFT_WHITE;   // primary ink (titles, selected, values)
uint16_t g_inkSec = TFT_WHITE;   // secondary ink (city line)
uint16_t g_inkText = TFT_WHITE;  // small print: the more legible of the two
static bool g_glowing = false;   // the identity is fading out or back in

// WCAG contrast between a field and an ink: 3 will do for a headline, small
// print wants 4.5.
static float fieldContrast(const uint8_t* a, const uint8_t* b) {
  auto light = [](const uint8_t* c) {
    auto lin = [](float v) { v /= 255; return v <= 0.04f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f); };
    return 0.2126f * lin(c[0]) + 0.7152f * lin(c[1]) + 0.0722f * lin(c[2]) + 0.05f;
  };
  float x = light(a), y = light(b);
  return x > y ? x / y : y / x;
}

// ── Color palettes ───────────────────────────────────────
const uint8_t palettes[][5][3] = {
  // 0 Sunrise
  {{255,160,60}, {255,90,130}, {255,210,50}, {255,190,140}, {180,120,220}},
  // 1 Ocean
  {{30,210,190}, {70,140,255}, {160,100,230}, {100,240,180}, {255,130,120}},
  // 2 Forest
  {{80,200,100}, {255,220,70}, {230,110,140}, {170,230,60}, {240,170,50}},
  // 3 Berry
  {{240,80,180}, {150,70,220}, {255,170,60}, {255,140,180}, {230,70,100}},
  // 4 Sky
  {{100,170,255}, {255,140,180}, {190,150,240}, {80,220,230}, {255,180,140}},
};
#define NUM_PALETTES 5

// ── Blobs ────────────────────────────────────────────────
#define NUM_BLOBS 5
struct Blob {
  float x, y, vx, vy;
  float baseRad, phase;
  uint8_t r, g, b;
};
Blob blobs[NUM_BLOBS];

// Color state is float so colors can ease forever (lava lamp): each blob
// always drifts toward its target, and every few seconds one blob quietly
// picks a fresh target. Station changes just retarget all five at once.
float curR[NUM_BLOBS], curG[NUM_BLOBS], curB[NUM_BLOBS];
uint8_t tgtR[NUM_BLOBS], tgtG[NUM_BLOBS], tgtB[NUM_BLOBS];
uint32_t nextRetargetMs = 0;

void initBlobs(int pal) {
  for (int i = 0; i < NUM_BLOBS; i++) {
    blobs[i].x = (SW / NUM_BLOBS) * i + random(SW / NUM_BLOBS);
    blobs[i].y = random(SH);
    blobs[i].vx = (random(100) - 50) / 40.0;
    blobs[i].vy = (random(100) - 50) / 40.0;
    blobs[i].baseRad = random(130, 210);
    blobs[i].phase = i * 1.257;
    blobs[i].r = palettes[pal][i][0];
    blobs[i].g = palettes[pal][i][1];
    blobs[i].b = palettes[pal][i][2];
    curR[i] = blobs[i].r; curG[i] = blobs[i].g; curB[i] = blobs[i].b;
    tgtR[i] = blobs[i].r; tgtG[i] = blobs[i].g; tgtB[i] = blobs[i].b;
  }
}

void shuffleGradient() {
  // Poster theme rerolls its color combo on every station hop, same gesture
  // as the gradient palette reroll (never the same combo twice in a row).
  if (POSTER_COMBO_COUNT > 1) {
    int next;
    do { next = random(POSTER_COMBO_COUNT); } while (next == posterIdx);
    posterIdx = next;
  }

  int pal = random(NUM_PALETTES);

  // Shuffle which blob gets which color from the palette
  int order[5] = {0,1,2,3,4};
  for (int i = 4; i > 0; i--) { int j = random(i+1); int t = order[i]; order[i] = order[j]; order[j] = t; }

  for (int i = 0; i < NUM_BLOBS; i++) {
    tgtR[i] = palettes[pal][order[i]][0];
    tgtG[i] = palettes[pal][order[i]][1];
    tgtB[i] = palettes[pal][order[i]][2];

    blobs[i].x = random(SW);
    blobs[i].y = random(SH);
    blobs[i].vx = (random(100) - 50) / 40.0;
    blobs[i].vy = (random(100) - 50) / 40.0;
    blobs[i].baseRad = random(130, 210);
  }
}

// dt is in "design frames" (55ms units) so blob speed stays the same however
// fast the renderer actually runs — at ~9fps each step just covers more
// ground instead of the whole animation crawling at half speed.
void updateBlobs(float dt) {
  for (int i = 0; i < NUM_BLOBS; i++) {
    blobs[i].x += blobs[i].vx * dt;
    blobs[i].y += blobs[i].vy * dt;
    if (blobs[i].x < -80)     blobs[i].vx =  abs(blobs[i].vx);
    if (blobs[i].x > SW + 80) blobs[i].vx = -abs(blobs[i].vx);
    if (blobs[i].y < -60)     blobs[i].vy =  abs(blobs[i].vy);
    if (blobs[i].y > SH + 60) blobs[i].vy = -abs(blobs[i].vy);
    blobs[i].vx += dt * (random(100) - 50) / 1500.0;
    blobs[i].vy += dt * (random(100) - 50) / 1500.0;
    blobs[i].vx = constrain(blobs[i].vx, -2.5f, 2.5f);
    blobs[i].vy = constrain(blobs[i].vy, -2.0f, 2.0f);
    // Sizes wander slowly too
    blobs[i].baseRad += dt * (random(100) - 50) * 0.01f;
    blobs[i].baseRad = constrain(blobs[i].baseRad, 130.0f, 225.0f);
  }

  // Lava lamp: colors ease toward their targets forever (~2.5s to settle
  // after a station change, imperceptibly smooth in between)...
  float k = 1.0f - powf(0.95f, dt);
  for (int i = 0; i < NUM_BLOBS; i++) {
    curR[i] += (tgtR[i] - curR[i]) * k;
    curG[i] += (tgtG[i] - curG[i]) * k;
    curB[i] += (tgtB[i] - curB[i]) * k;
    blobs[i].r = (uint8_t)(curR[i] + 0.5f);
    blobs[i].g = (uint8_t)(curG[i] + 0.5f);
    blobs[i].b = (uint8_t)(curB[i] + 0.5f);
  }
  // ...and every few seconds one blob quietly picks a fresh color so the
  // gradient never sits still between stations.
  if (millis() > nextRetargetMs) {
    nextRetargetMs = millis() + 1500 + random(2500);   // recolour often so it visibly flows
    int i = random(NUM_BLOBS);
    int pal = random(NUM_PALETTES);
    int ci = random(5);
    tgtR[i] = palettes[pal][ci][0];
    tgtG[i] = palettes[pal][ci][1];
    tgtB[i] = palettes[pal][ci][2];
  }
}

// ── Film grain ───────────────────────────────────────────
static inline int grain(int x, int y) {
  uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u;
  h = (h ^ (h >> 13)) * 1274126177u;
  return (int)((h >> 25) & 0x0F) - 8;
}

// TFT_eSprite stores 16-bit pixels byte-swapped for the push; writing the
// framebuffer directly (instead of drawPixel, which bounds-checks and swaps
// per call) roughly halves the render time, so all hot paths do this.
static inline uint16_t swap16(uint16_t c) { return (uint16_t)((c >> 8) | (c << 8)); }

// ── Gradient rendering ───────────────────────────────────
// Two-pass: the 5-blob field (divisions, ^4 falloff) is evaluated on a coarse
// grid — one sample per 4x4 pixel block — then bilinearly reconstructed at
// 2x2-block resolution and written out with per-pixel film grain. The blobs
// are 130-225px soft metaballs, so a 4px field sample is visually identical
// to the old per-2x2 evaluation, at ~1/4 the blob math. Grain comes from a
// precomputed 64x64 tile (same hash, table lookup instead of 3 muls/pixel)
// and the ±grain clamp is a LUT instead of three constrain() branches.
#define GRID_X (HALF_W / 2 + 1)   // 81  coarse samples per row
#define GRID_Y (HALF_H / 2 + 2)   // 44  coarse rows (covers odd HALF_H)
static uint8_t gridR[GRID_Y * GRID_X], gridG[GRID_Y * GRID_X], gridB[GRID_Y * GRID_X];

// Shared by the gradient and poster background renderers.
static uint8_t grainT[64 * 64];
static uint8_t clampT[272];        // index = value + 8, clamped to 0..255
static void ensureRenderLuts() {
  static bool ready = false;
  if (ready) return;
  ready = true;
  for (int y = 0; y < 64; y++)
    for (int x = 0; x < 64; x++)
      grainT[y * 64 + x] = (uint8_t)(grain(x, y) + 8);     // 0..15
  for (int i = 0; i < 272; i++)
    clampT[i] = (uint8_t)constrain(i - 8, 0, 255);
}

// POSTER background: a flat curated color field with the same film grain —
// riso-print flat, no vignette, no motion. It only changes with the color, so
// it's mixed once and copied from then on.
void renderPosterBg() {
  static uint16_t* field = nullptr;
  static int fieldOf = -1;
  uint16_t* fb = (uint16_t*)spr.getPointer();
  if (field && fieldOf == posterIdx) { memcpy(fb, field, SW * SH * 2); return; }
  ensureRenderLuts();
  const PosterCombo& c = POSTER_COMBOS[posterIdx];
  for (int y = 0; y < SH; y++) {
    const uint8_t* gt = grainT + (y & 63) * 64;
    uint16_t* row = fb + y * SW;
    for (int x = 0; x < SW; x++) {
      int n = gt[x & 63];
      row[x] = swap16(((clampT[c.bg[0] + n] & 0xF8) << 8) |
                      ((clampT[c.bg[1] + n] & 0xFC) << 3) |
                       (clampT[c.bg[2] + n] >> 3));
    }
  }
  if (!field) field = (uint16_t*)heap_caps_malloc(SW * SH * 2, MALLOC_CAP_SPIRAM);
  if (field) { memcpy(field, fb, SW * SH * 2); fieldOf = posterIdx; }
}

void renderGradient() {
  ensureRenderLuts();
  uint16_t* fb = (uint16_t*)spr.getPointer();
  int bx[NUM_BLOBS], by[NUM_BLOBS];
  uint32_t brs[NUM_BLOBS];

  for (int i = 0; i < NUM_BLOBS; i++) {
    bx[i] = (int)blobs[i].x;
    by[i] = (int)blobs[i].y;
    // Time-based so the breathing rate doesn't depend on render fps
    float breathe = 1.0f + 0.18f * sinf(millis() * 0.0011f + blobs[i].phase);
    float r = blobs[i].baseRad * breathe;
    brs[i] = (uint32_t)(r * r);
  }

  const int vcx = SW / 2, vcy = SH / 2;
  const uint32_t vmaxD2 = (uint32_t)(vcx * vcx + vcy * vcy);
  const uint32_t vigScale = vmaxD2 > 0 ? ((45u << 16) / vmaxD2) : 0;

  // Pass 1: blob field + vignette on the coarse grid.
  for (int gy = 0; gy < GRID_Y; gy++) {
    int fy = gy * 4; if (fy > SH - 1) fy = SH - 1;
    uint8_t* gr = gridR + gy * GRID_X;
    uint8_t* gg = gridG + gy * GRID_X;
    uint8_t* gb = gridB + gy * GRID_X;
    for (int gx = 0; gx < GRID_X; gx++) {
      int fx = gx * 4; if (fx > SW - 1) fx = SW - 1;

      uint32_t rAcc = 0, gAcc = 0, bAcc = 0, wAcc = 0;
      for (int i = 0; i < NUM_BLOBS; i++) {
        int dx = fx - bx[i];
        int dy = fy - by[i];
        uint32_t d2 = (uint32_t)(dx * dx + dy * dy);
        uint32_t rs = brs[i];
        uint32_t denom = d2 + rs;
        if (denom == 0) denom = 1;
        uint32_t w = (rs << 8) / denom;
        w = (w * w) >> 8;
        w = (w * w) >> 8;  // ^4 for lava lamp sharpness
        if (w == 0) w = 1; // floor: far pixels average the blob colors
                           // instead of underflowing to black waves
        rAcc += blobs[i].r * w;
        gAcc += blobs[i].g * w;
        bAcc += blobs[i].b * w;
        wAcc += w;
      }
      if (wAcc == 0) wAcc = 1;
      int baseR = (int)(rAcc / wAcc);
      int baseG = (int)(gAcc / wAcc);
      int baseB = (int)(bAcc / wAcc);

      // Vignette
      int vdx = fx - vcx, vdy = fy - vcy;
      uint32_t vd2 = (uint32_t)(vdx * vdx + vdy * vdy);
      int dark = (int)((vd2 * vigScale) >> 16);
      gr[gx] = (uint8_t)(baseR * (256 - dark) >> 8);
      gg[gx] = (uint8_t)(baseG * (256 - dark) >> 8);
      gb[gx] = (uint8_t)(baseB * (256 - dark) >> 8);
    }
  }

  // Pass 2: bilinear reconstruction per 2x2 block + per-pixel grain.
  for (int hy = 0; hy < HALF_H; hy++) {
    int fy = hy * 2;
    int gy = hy >> 1;
    bool oy = hy & 1;
    const uint8_t* r0R = gridR + gy * GRID_X; const uint8_t* r1R = r0R + GRID_X;
    const uint8_t* r0G = gridG + gy * GRID_X; const uint8_t* r1G = r0G + GRID_X;
    const uint8_t* r0B = gridB + gy * GRID_X; const uint8_t* r1B = r0B + GRID_X;
    const uint8_t* gt0 = grainT + ((fy    ) & 63) * 64;
    const uint8_t* gt1 = grainT + ((fy + 1) & 63) * 64;

    for (int hx = 0; hx < HALF_W; hx++) {
      int fx = hx * 2;
      int gx = hx >> 1;
      int baseR, baseG, baseB;
      if (!oy) {
        if (!(hx & 1)) { baseR = r0R[gx];                    baseG = r0G[gx];                    baseB = r0B[gx]; }
        else           { baseR = (r0R[gx] + r0R[gx+1]) >> 1; baseG = (r0G[gx] + r0G[gx+1]) >> 1; baseB = (r0B[gx] + r0B[gx+1]) >> 1; }
      } else {
        if (!(hx & 1)) { baseR = (r0R[gx] + r1R[gx]) >> 1;   baseG = (r0G[gx] + r1G[gx]) >> 1;   baseB = (r0B[gx] + r1B[gx]) >> 1; }
        else           { baseR = (r0R[gx] + r0R[gx+1] + r1R[gx] + r1R[gx+1]) >> 2;
                         baseG = (r0G[gx] + r0G[gx+1] + r1G[gx] + r1G[gx+1]) >> 2;
                         baseB = (r0B[gx] + r0B[gx+1] + r1B[gx] + r1B[gx+1]) >> 2; }
      }

      uint16_t* row0 = fb + fy * SW + fx;
      uint16_t* row1 = row0 + SW;
      int n;
      n = gt0[ fx      & 63];
      row0[0] = swap16(((clampT[baseR + n] & 0xF8) << 8) | ((clampT[baseG + n] & 0xFC) << 3) | (clampT[baseB + n] >> 3));
      n = gt0[(fx + 1) & 63];
      row0[1] = swap16(((clampT[baseR + n] & 0xF8) << 8) | ((clampT[baseG + n] & 0xFC) << 3) | (clampT[baseB + n] >> 3));
      n = gt1[ fx      & 63];
      row1[0] = swap16(((clampT[baseR + n] & 0xF8) << 8) | ((clampT[baseG + n] & 0xFC) << 3) | (clampT[baseB + n] >> 3));
      n = gt1[(fx + 1) & 63];
      row1[1] = swap16(((clampT[baseR + n] & 0xF8) << 8) | ((clampT[baseG + n] & 0xFC) << 3) | (clampT[baseB + n] >> 3));
    }
  }
}

// ── Typography ───────────────────────────────────────────
// Everything on screen is drawn from outlines (type.h) into coverage maps:
// 0..255 per pixel, how much of it the letters cover. Making one takes a few
// milliseconds and happens once; laying ink through it is what every frame does.
//
//   drawText()     running text at its natural width: menus, captions
//   drawDisplay()  the poster voice: stretched to fill a box exactly

static inline void inkOver(uint16_t& px, int r, int g, int b, int a) {
  uint16_t c = swap16(px);
  int br = (c >> 8) & 0xF8, bg = (c >> 3) & 0xFC, bb = (c << 3) & 0xF8;
  br += (r - br) * a / 255;
  bg += (g - bg) * a / 255;
  bb += (b - bb) * a / 255;
  px = swap16((uint16_t)(((br & 0xF8) << 8) | ((bg & 0xFC) << 3) | (bb >> 3)));
}

// A fractional y slides the map between pixel rows, so slow motion glides
// instead of ticking from line to line.
void layCoverage(const uint8_t* cov, int w, int h, int x, float y, uint16_t color, uint8_t alpha) {
  uint16_t* fb = (uint16_t*)spr.getPointer();
  if (!cov || !fb || !alpha) return;
  const int r = (color >> 8) & 0xF8, g = (color >> 3) & 0xFC, b = (color << 3) & 0xF8;
  int top = (int)floorf(y);
  int part = (int)((y - top) * 256);          // share that moves on to the next row
  if (part < 8) part = 0; else if (part > 248) { part = 0; top++; }
  for (int row = 0; row < h + (part ? 1 : 0); row++) {
    int py = top + row;
    if (py < 0 || py >= SH) continue;
    const uint8_t* here  = row < h ? cov + (size_t)row * w : nullptr;
    const uint8_t* above = part && row ? cov + (size_t)(row - 1) * w : nullptr;
    uint16_t* out = fb + py * SW + x;
    for (int i = x < 0 ? -x : 0; i < w && x + i < SW; i++) {
      int a = here ? here[i] : 0;
      if (part) a = (a * (256 - part) + (above ? above[i] : 0) * part) >> 8;
      if (!a) continue;
      if (alpha < 255) a = a * alpha / 255;
      inkOver(out[i], r, g, b, a);
    }
  }
}

// The most recently used pieces of text, so a menu only rasterizes what's new.
#define TEXT_CACHE 64
struct TextMap {
  char            text[48] = "";
  const Typeface* face = nullptr;
  int16_t         size4 = 0;                  // px per em, in quarters
  int16_t         w = 0, h = 0, base = 0;     // map size; row of the baseline
  uint8_t*        cov = nullptr;
  uint32_t        usedAt = 0;
};
static TextMap textCache[TEXT_CACHE];

static TextMap* textMap(const char* s, const Typeface* face, float px) {
  static uint32_t clock = 0;
  int size4 = (int)lroundf(px * 4);
  TextMap* oldest = &textCache[0];
  for (TextMap& t : textCache) {
    if (t.cov && t.face == face && t.size4 == size4 && !strcmp(t.text, s)) {
      t.usedAt = ++clock;
      return &t;
    }
    if (t.usedAt < oldest->usedAt) oldest = &t;
  }
  TextMap& t = *oldest;
  px = size4 / 4.0f;
  t.w    = (int)ceilf(typeMeasure(*face, s).advance * px) + 4;
  t.base = (int)ceilf(px);
  t.h    = t.base + (int)ceilf(px * 0.3f);
  heap_caps_free(t.cov);
  t.cov = (uint8_t*)heap_caps_calloc(t.w, t.h, MALLOC_CAP_SPIRAM);
  t.usedAt = ++clock;
  if (!t.cov) return nullptr;
  strncpy(t.text, s, sizeof(t.text) - 1);
  t.text[sizeof(t.text) - 1] = '\0';
  t.face = face;
  t.size4 = size4;
  typeDraw(*face, t.text, 2, t.base, px, px, t.cov, t.w, t.h);
  return &t;
}

int textWidth(const char* s, const TextStyle& st) {
  return (int)lroundf(typeMeasure(*st.face, s).advance * st.px);
}

// Shorten to fit, on a whole character, with an ellipsis. Network names can be
// anything their owner thought was funny.
String fitText(const char* s, const TextStyle& st, int maxW) {
  String out = s;
  if (out.length() < sizeof(TextMap::text) && textWidth(s, st) <= maxW) return out;
  int n = min((int)out.length(), (int)sizeof(TextMap::text) - 5);
  for (; n > 0; n--) {
    if ((s[n] & 0xC0) == 0x80) continue;      // don't cut a character in half
    out = String(s).substring(0, n) + "\u2026";
    if (textWidth(out.c_str(), st) <= maxW) break;
  }
  return out;
}

// y is the middle of the capitals. align: -1 starts at x, 0 centres, 1 ends there.
void drawText(const char* s, const TextStyle& st, float x, float y,
              uint8_t alpha, uint16_t color, int align) {
  if (!s[0] || alpha < 3) return;
  TextMap* t = textMap(s, st.face, st.px);
  if (!t) return;
  float left = align < 0 ? x : align > 0 ? x - (t->w - 4) : x - (t->w - 4) / 2.0f;
  float cap = (float)st.face->cap / st.face->upem * st.px;
  layCoverage(t->cov, t->w, t->h, (int)lroundf(left) - 2, y + cap / 2 - t->base, color, alpha);
}

// "joining Home" and three dots that breathe in turn. The words stay put: with
// "." then ".." then "..." the whole centred line used to shuffle sideways.
void drawBusy(const char* s, const TextStyle& st, float cx, float y, uint8_t alpha, uint16_t color) {
  int dot = textWidth(".", st);
  float x = cx - (textWidth(s, st) + 3 * dot) / 2.0f;
  drawText(s, st, x, y, alpha, color, -1);
  x += textWidth(s, st);
  for (int i = 0; i < 3; i++) {
    float wave = 0.5f + 0.5f * sinf(millis() * 0.0048f - i * 1.1f);
    drawText(".", st, x + i * dot, y, (uint8_t)(alpha * (0.25f + 0.75f * wave)), color, -1);
  }
}

// Type stretched to fill w x h, ink edge to ink edge: short words come out wide,
// long ones condensed. Each slot keeps its last map, so give every line on a
// screen its own.
void drawDisplay(DisplayType& d, const char* s, const Typeface* face, int x, float y,
                 int w, int h, uint16_t color, uint8_t alpha) {
  if (w <= 0 || h <= 0 || !s[0]) return;
  const int air = 8;                          // a 6 is a hair wider than its zero
  if (!d.cov || d.face != face || d.w != w || d.h != h || strcmp(d.text, s)) {
    heap_caps_free(d.cov);
    d.cov = (uint8_t*)heap_caps_calloc(w + 2 * air, h + 2 * air, MALLOC_CAP_SPIRAM);
    if (!d.cov) return;
    strncpy(d.text, s, sizeof(d.text) - 1);
    d.text[sizeof(d.text) - 1] = '\0';
    d.face = face; d.w = w; d.h = h;
    // Numbers get the box of the same number in zeros. Fitted to their own ink
    // a 71 is narrower than a 66, and the figures would swell and shrink under
    // the knob with every step.
    char box[sizeof(d.text)];
    bool number = true;
    for (int i = 0; i < (int)sizeof(box); i++) {
      box[i] = isdigit((unsigned char)d.text[i]) ? '0' : d.text[i];
      if (!d.text[i]) break;
      number &= box[i] == '0' || box[i] == ':' || box[i] == '%';
    }
    TypeExtent e = typeMeasure(*face, number ? box : d.text);
    if (e.x1 <= e.x0 || e.y1 <= e.y0) return;
    float sx = w / (e.x1 - e.x0), sy = h / (e.y1 - e.y0);
    typeDraw(*face, d.text, air - e.x0 * sx, air + e.y1 * sy, sx, sy, d.cov, w + 2 * air, h + 2 * air);
  }
  layCoverage(d.cov, w + 2 * air, h + 2 * air, x - air, y - air, color, alpha);
}

// ── The identity ─────────────────────────────────────────
// What's playing is what's on screen: the soundscape when the radio is off,
// else the station. Every new one rolls its own faces and proportions.
const char* activeName() {
  if (!radioOff) return STATIONS[currentStation].name;
  return mixAutoSel > 0 ? MIXES[mixAutoSel - 1].name : "QUIET";
}
const char* activeCity() {
  if (!radioOff) return STATIONS[currentStation].city;
  return mixAutoSel > 0 ? MIXES[mixAutoSel - 1].place : "";
}
int activeKey() { return radioOff ? 2000 + mixAutoSel : currentStation; }

static const Typeface* const DISPLAY_FACES[] = {
  &RobotoBlack, &RobotoMedium, &RobotoLight, &ShouldersBlack, &ShouldersLight,
  &SavateBlack, &SavateLight,
};

// The inline faces have a groove engraved in every stroke. It needs room: in a
// small or crowded line it fills up into grey.
static const Typeface* rollFace(const char* text, int w, int h) {
  int letters = max(1, (int)strlen(text));
  bool roomy = h >= 56 && w / letters >= 30;
  for (;;) {
    const Typeface* f = DISPLAY_FACES[random(7)];
    bool inlined = f == &ShouldersBlack || f == &ShouldersLight;
    bool light   = f == &RobotoLight || f == &SavateLight;
    if (inlined && !roomy) continue;
    if (light && h < 38) continue;
    return f;
  }
}

void drawStationIdentity(uint16_t inkName, uint16_t inkCity, uint8_t alpha) {
  static int shownKey = -1, pad, gap, nameH, cityH;
  static const Typeface *nameFace, *cityFace;
  static DisplayType name, city;
  int key = activeKey();
  if (key != shownKey) {
    shownKey = key;
    pad = theme == THEME_POSTER ? random(10, 18) : random(24, 44);   // posters are crammed
    gap = random(6, 11);
    int h = SH - 2 * pad;
    bool alone = !activeCity()[0];                                   // QUIET is nowhere
    nameH = alone ? h : (h - gap) * random(52, 70) / 100;
    cityH = h - gap - nameH;
    nameFace = rollFace(activeName(), SW - 2 * pad, nameH);
    do cityFace = rollFace(activeCity(), SW - 2 * pad, cityH); while (cityFace == nameFace);
  }
  drawDisplay(name, activeName(), nameFace, pad, pad, SW - 2 * pad, nameH, inkName, alpha);
  drawDisplay(city, activeCity(), cityFace, pad, pad + nameH + gap, SW - 2 * pad, cityH, inkCity, alpha);
}

// ── Motion ───────────────────────────────────────────────
static float g_dt = 33;                       // ms since the previous frame

// Ease toward a target, at the same pace whatever the frame rate.
static float glide(float from, float to, float tauMs) {
  float v = from + (to - from) * (1.0f - expf(-g_dt / tauMs));
  return fabsf(to - v) < 0.004f ? to : v;
}
static float smooth(float t) {
  t = constrain(t, 0.0f, 1.0f);
  return t * t * (3 - 2 * t);
}

// Turning past the end of something: it gives a little and springs back. That
// says "this is the end" where doing nothing says "I'm broken".
static volatile float g_nudge = 0;            // px, set by the knob, decays here
static float nudged() {
  float n = g_nudge;
  g_nudge = fabsf(n) < 0.3f ? 0 : n * expf(-g_dt / 70.0f);
  return n;
}

// One screen melts into the next. The sprite still holds the last frame when a
// new one starts, so that's the picture we come from, even halfway a dissolve.
static uint16_t* dissolveFrom = nullptr;
static uint32_t  dissolveT0 = 0, dissolveMs = 0;

static void dissolveStart(uint32_t ms) {
  if (!dissolveFrom) dissolveFrom = (uint16_t*)heap_caps_malloc(SW * SH * 2, MALLOC_CAP_SPIRAM);
  if (!dissolveFrom) return;                  // then it's a cut, like before
  memcpy(dissolveFrom, spr.getPointer(), SW * SH * 2);
  dissolveT0 = millis();
  dissolveMs = ms;
}

static void dissolveApply() {
  if (!dissolveMs) return;
  uint32_t age = millis() - dissolveT0;
  if (age >= dissolveMs) { dissolveMs = 0; return; }
  uint32_t k = (uint32_t)(smooth((float)age / dissolveMs) * 32);
  uint16_t* fb = (uint16_t*)spr.getPointer();
  for (int i = 0; i < SW * SH; i++) {
    if (fb[i] == dissolveFrom[i]) continue;
    // Both colours spread out over 32 bits: three channels in one multiply.
    uint32_t a = swap16(dissolveFrom[i]), b = swap16(fb[i]);
    a = (a | a << 16) & 0x07E0F81F;
    b = (b | b << 16) & 0x07E0F81F;
    a = (a * (32 - k) + b * k) >> 5 & 0x07E0F81F;
    fb[i] = swap16((uint16_t)(a | a >> 16));
  }
}

// Help for whoever hesitates: it fades in after a few seconds without input and
// is gone at the first touch. The screens themselves stay free of narration.
static void drawHint(const char* s, float cx, float y) {
  float t = ((float)(int32_t)(millis() - uiLastInputMs) - 2500) / 500;
  if (t > 0) drawText(s, UI_BODY, cx, y, (uint8_t)(smooth(t) * 215), g_inkText, 0);
}

// ── Small UI bits ────────────────────────────────────────
void drawBatteryIcon(int right, int cy, int pct) {
  const int w = 24, h = 12, x = right - w - 3, y = cy - h / 2;
  spr.drawSmoothRoundRect(x, y, 4, 3, w - 1, h - 1, g_inkPri, spr.readPixel(x + w / 2, cy));
  spr.fillRect(right - 2, cy - 2, 2, 4, g_inkPri);
  if (pct < 0) return;                        // there, but not measured yet
  int fill = max(2, ((w - 6) * pct + 50) / 100);
  spr.fillRect(x + 3, y + 3, fill, h - 6, g_inkPri);
  // The number does the talking — icon fill alone was too quiet a warning.
  char b[8]; snprintf(b, sizeof(b), "%d%%", pct);
  drawText(b, UI_LABEL, x - 6, cy, 255, g_inkPri, 1);
}

// ── Loading edge glow ────────────────────────────────────
// "Something is happening" the console way: while a stream is tuning, a
// luminous comet sweeps around the screen border, additively brightening
// the gradient underneath — no chrome, works on every palette. Intensity
// eases in and out so it never pops; it just dissolves when audio is live.
static float loadVis = 0.0f;
static bool  g_edgeDark = false;   // light poster fields glow dark, not white

static inline void edgeBrighten(int x, int y, float a) {
  uint16_t* fb = (uint16_t*)spr.getPointer();
  uint16_t c = swap16(fb[y * SW + x]);
  int r = ((c >> 11) & 0x1F) << 3;
  int g = ((c >>  5) & 0x3F) << 2;
  int b = ( c        & 0x1F) << 3;
  if (g_edgeDark) {
    r -= (int)(r * a);
    g -= (int)(g * a);
    b -= (int)(b * a);
  } else {
    r += (int)((255 - r) * a);
    g += (int)((255 - g) * a);
    b += (int)((255 - b) * a);
  }
  fb[y * SW + x] = swap16(spr.color565(r, g, b));
}

void drawLoadingEdge() {
  loadVis += ((g_loading ? 1.0f : 0.0f) - loadVis) * 0.15f;
  if (loadVis < 0.03f) return;

  const int per   = 2 * (SW + SH);   // perimeter in px
  const int tail  = 260;             // comet tail length (long: reads smooth at ~9fps)
  const int depth = 3;               // how far the glow bleeds inward
  // 0.7 px/ms -> one lap in ~1.4s, integer math so it never drifts
  int head = (int)((millis() * 7UL / 10UL) % (uint32_t)per);

  for (int i = 0; i < tail; i++) {
    int p = head - i;
    if (p < 0) p += per;
    float t = 1.0f - (float)i / tail;
    float a = t * t * loadVis;       // quadratic falloff toward the tail

    // Map perimeter position to (x, y) plus the inward direction, clockwise
    // from the top-left corner.
    int x, y, dx, dy;
    if (p < SW)               { x = p;                     y = 0;                      dx = 0;  dy = 1; }
    else if (p < SW + SH)     { x = SW - 1;                y = p - SW;                 dx = -1; dy = 0; }
    else if (p < 2 * SW + SH) { x = SW - 1 - (p - SW - SH); y = SH - 1;                dx = 0;  dy = -1; }
    else                      { x = 0;                     y = SH - 1 - (p - 2 * SW - SH); dx = 1; dy = 0; }

    for (int d = 0; d < depth; d++) {
      edgeBrighten(x + dx * d, y + dy * d, a * (1.0f - (float)d / depth));
    }
  }
}

// ── Info cards ───────────────────────────────────────────
// MEASURED on Tycho's board (2026-07-18): with USB plugged the VBAT divider
// reads the USB rail — 4.86V — with OR without a cell attached. On USB the
// board cannot even tell IF a battery is inserted, let alone its charge
// (a "remembered %" was tried and lied the moment the JST was pulled). So
// the rule is honest and simple: battery info exists ONLY while actually
// running on the cell; on USB the battery UI disappears entirely.
bool onUsbPower()     { return g_batMvEma >= 4500.0f; }
bool batteryPresent() { return g_batMvEma > 2500.0f && g_batMvEma < 4400.0f; }
bool menuVisible(int idx) { return idx != MI_BATTERY || batteryPresent(); }

// Step the selection to the next visible item; clamps at the ends (no wrap),
// where the list gives a little (g_nudge).
void menuStep(int delta) {
  int dir = delta > 0 ? 1 : -1;
  for (int s = 0; s < abs(delta); s++) {
    int i = menuIdx;
    do i += dir; while (i >= 0 && i < MENU_COUNT && !menuVisible(i));
    if (i < 0 || i >= MENU_COUNT) { g_nudge = -14.0f * dir; return; }
    menuIdx = i;
  }
}

// The iPod wheel: rows ride past the middle on `at` (a row number, fractions
// included), and a row grows from list size to full size as it arrives. Growing,
// not swapping: the letters are outlines, every size in between exists.
static float wheelRow(float d, float rowH, float* y, uint8_t* alpha, float* px) {
  float away = fabsf(d);
  float sel  = smooth(1.0f - away / 0.8f);
  *y     = SH / 2.0f + d * rowH;
  *px    = lroundf((UI_ROW.px + (UI_BIG.px - UI_ROW.px) * sel) / 0.75f) * 0.75f;
  float a = away <= 1.0f ? 255.0f - 75.0f * away : 180.0f * (1.75f - away) / 0.75f;
  *alpha = (uint8_t)constrain(a, 0.0f, 255.0f);
  return sel;
}

void drawMenu() {
  static float at = 0;
  // Row positions in visible-row space (the battery item can be hidden).
  int rowOf[MENU_COUNT], rows = 0, selRow = 0;
  for (int i = 0; i < MENU_COUNT; i++) {
    rowOf[i] = rows;
    if (i == menuIdx) selRow = rows;
    if (menuVisible(i)) rows++;
  }
  at = g_lastRenderMode == MODE_MENU ? glide(at, selRow, 75) : selRow;   // no slide on entry
  float give = nudged();

  for (int i = 0; i < MENU_COUNT; i++) {
    if (!menuVisible(i)) continue;
    float d = rowOf[i] - at, y, px;
    uint8_t alpha;
    if (fabsf(d) > 1.75f) continue;
    float sel = wheelRow(d, 42, &y, &alpha, &px);
    TextStyle st = {&RobotoBlack, px};
    // The network row says what it IS from afar ("Remote control") and where to
    // GO once you arrive: settled in the middle it reads as the address.
    if (i == MI_NETWORK && WiFi.status() == WL_CONNECTED) {
      float there = smooth((sel - 0.5f) * 2);
      drawText(menuLabel(i),  st, SW / 2, y + give, (uint8_t)(alpha * (1 - there)), g_inkPri, 0);
      drawText("globo.local", st, SW / 2, y + give, (uint8_t)(alpha * there), g_inkPri, 0);
    } else {
      drawText(menuLabel(i), st, SW / 2, y + give, alpha, g_inkPri, 0);
    }
  }
  // Battery lives in ONE place: top-right of the menu, icon + percentage. The
  // 3% graceful shutdown in loop() still protects the cell.
  if (batteryPresent()) drawBatteryIcon(SW - 12, 16, g_batPct);
}

// Pressing "globo.local" in the menu lands here: a scannable QR of the web
// remote — point the phone, get the controls. globo.local is THE address; the
// raw IP hides behind a knob turn for when mDNS lets you down. The QR stays
// dark-on-white whatever the poster (scanners need contrast + quiet zone).
bool g_netShowIp = false;

static void drawQr(const char* text) {        // sets g_qrX0
  esp_qrcode_config_t cfg{};
  cfg.display_func = qrDisplayCb;
  cfg.max_qrcode_version = 3;
  cfg.qrcode_ecc_level = ESP_QRCODE_ECC_LOW;
  esp_qrcode_generate(&cfg, text);
}

void drawNetworkCard() {
  if (WiFi.status() != WL_CONNECTED) {        // the hub takes over in a moment
    drawBusy("Looking for WiFi", UI_ROW, SW / 2, SH / 2, 255, g_inkPri);
    return;
  }
  String addr = g_netShowIp ? WiFi.localIP().toString() : String("globo.local");
  drawQr(("http://" + addr).c_str());
  // Just the address and the code — no label, no narration (Tycho).
  float cx = (g_qrX0 - g_qrMargin) / 2.0f;
  drawText(addr.c_str(), UI_ROW, cx, SH / 2, 255, g_inkPri, 0);
  drawHint(g_netShowIp ? "turn: name" : "turn: IP address", cx, SH / 2 + 28);
  drawHint("press: back", cx, SH / 2 + 50);
}

// ── The offline hub screen: SEARCH | SETUP ───────────────
// Two tabs on distinct poster fields (renderFrame swaps the combo). SEARCH
// shows the hunt — status line plus the remembered networks fading past one
// by one (empty when nothing is saved, by design). SETUP is the join-QR for
// the Globo-Setup AP with its captive setup page. Tap or turn flips the tab;
// hold reaches TURN OFF (the only other place you can go while offline).
void drawTabs(const char* left, const char* right, float at, float xL, float xR, float y) {
  float wL = textWidth(left, UI_LABEL), wR = textWidth(right, UI_LABEL);
  drawText(left,  UI_LABEL, xL, y, (uint8_t)(255 - 110 * at), g_inkPri, 0);
  drawText(right, UI_LABEL, xR, y, (uint8_t)(145 + 110 * at), g_inkPri, 0);
  float w = wL + (wR - wL) * at, x = xL + (xR - xL) * at - w / 2;   // the marker slides over
  spr.fillSmoothRoundRect((int)lroundf(x), (int)y + 11, (int)lroundf(w), 3, 1, g_inkPri);
}

void drawWifiHub() {
  static float tab = 0;
  tab = g_lastRenderMode == MODE_WIFI_HUB ? glide(tab, hubTab, 70) : hubTab;
  float half = textWidth("SEARCH", UI_LABEL) / 2.0f, wR = textWidth("SETUP", UI_LABEL);
  drawTabs("SEARCH", "SETUP", tab, 16 + half, 16 + 2 * half + 20 + wR / 2, 20);

  // What the watcher is up to, in one line. A wrong password has to be said out
  // loud: it used to look exactly like "still searching", for ever.
  static DisplayType top, bottom;
  bool busy = wwState == WW_JOINING;
  char who[33];
  portENTER_CRITICAL(&scanMux);
  memcpy(who, wwJoinName, sizeof(who));
  portEXIT_CRITICAL(&scanMux);
  if (hubTab == 1) {
    // SETUP: the ask IS the poster — "SCAN / ME IN" in stretched display
    // type beside the QR; the AP name (or live join feedback) underneath.
    drawQr(("WIFI:T:nopass;S:" + String(WIFI_AP_NAME) + ";;").c_str());
    int w = g_qrX0 - g_qrMargin - 32;         // left column
    float cx = 16 + w / 2.0f;
    drawDisplay(top,    "SCAN",  &RobotoBlack, 16, 46, w, 40, g_inkPri, 255);
    drawDisplay(bottom, "ME IN", &RobotoBlack, 16, 94, w, 40, g_inkPri, 255);
    if (busy)                            drawBusy("joining", UI_BODY, cx, 152, 255, g_inkText);
    else if (wwJoin == JOIN_PASSWORD)    drawText("wrong password", UI_BODY, cx, 152, 255, g_inkText, 0);
    else drawText(WiFi.softAPgetStationNum() > 0 ? "look at your phone" : WIFI_AP_NAME,
                  UI_BODY, cx, 152, 255, g_inkText, 0);
    return;
  }
  // SEARCH: "LOOKING / FOR WIFI" edge to edge, the hunt itself as a soft
  // line underneath — joining status or the remembered names ticking past.
  // Nothing saved → nothing to look for → the field stays empty (by design).
  int n = min(g_savedNetCount, 8);
  if (n <= 0) return;
  drawDisplay(top,    "LOOKING",  &RobotoBlack, 16, 46, SW - 32, 40, g_inkPri, 255);
  drawDisplay(bottom, "FOR WIFI", &RobotoBlack, 16, 94, SW - 32, 40, g_inkPri, 255);
  if (busy) {
    drawBusy(fitText((String("joining ") + who).c_str(), UI_BODY, SW - 60).c_str(), UI_BODY, SW / 2, 152, 255, g_inkText);
  } else if (wwJoin == JOIN_PASSWORD) {
    drawText(fitText((String("wrong password for ") + who).c_str(), UI_BODY, SW - 32).c_str(),
             UI_BODY, SW / 2, 152, 255, g_inkText, 0);
  } else {
    const uint32_t per = 1600;
    uint32_t t = millis() % (per * n);
    char nm[33];
    portENTER_CRITICAL(&scanMux);
    memcpy(nm, g_savedSsids[t / per], sizeof(nm));
    portEXIT_CRITICAL(&scanMux);
    nm[32] = '\0';
    float breath = sinf((t % per) / (float)per * (float)PI);
    drawText(fitText(nm, UI_BODY, SW - 32).c_str(), UI_BODY, SW / 2, 152,
             (uint8_t)(60 + breath * 195), g_inkText, 0);
  }
}

void drawBatteryCard() {
  // Only reachable while running on the cell (the menu row hides on USB).
  static DisplayType number;
  char b[24]; snprintf(b, sizeof(b), "%d%%", max(0, g_batPct));
  drawDisplay(number, b, &RobotoBlack, 60, 30, SW - 120, 78, g_inkPri, 255);
  snprintf(b, sizeof(b), "%s \u00B7 %.2f V", g_batCharging ? "charging" : "on battery", g_batMvEma / 1000.0f);
  drawText(b, UI_BODY, SW / 2, 134, 255, g_inkText, 0);
}

// Themed No/Yes confirmation — destructive actions get a deliberate pause.
// One friendly question set as TWO stretched display lines (the same type as
// a station name): the decision IS the identity of this screen. No subtitle,
// no control narration (Tycho) — just the question and No/Yes; the selected
// answer carries full ink at display size, the other recedes.
void drawConfirmScreen(const char* line1, const char* line2, bool yesSelected) {
  static DisplayType top, bottom;
  static float yes = 0;
  yes = g_lastRenderMode == uiMode ? glide(yes, yesSelected, 60) : yesSelected;
  drawDisplay(top,    line1, &RobotoBlack, 16, 16, SW - 32, 50, g_inkPri, 255);
  drawDisplay(bottom, line2, &RobotoBlack, 16, 74, SW - 32, 50, g_inkPri, 255);
  for (int i = 0; i < 2; i++) {
    float sel = smooth(i ? yes : 1 - yes);
    TextStyle st = {&RobotoBlack, lroundf((UI_ROW.px + (UI_BIG.px - UI_ROW.px) * sel) / 0.75f) * 0.75f};
    drawText(i ? "Yes" : "No", st, SW / 2 + (i ? 64 : -64), 148, (uint8_t)(150 + 105 * sel), g_inkPri, 0);
  }
}

// ── Browse ───────────────────────────────────────────────
// Two wheels side by side: radio left, soundscape right. The active one shows
// its neighbours and carries full ink; the other recedes. Both have an OFF
// entry, so any combination — including silence — is composable by hand.
static void drawBrowseColumn(float& at, int sel, int count, float active, float cx,
                             BrowseEntry entry) {
  // Both wheels go round: the short way from the last one to the first.
  float d = sel - at;
  if (d >  count / 2.0f) at += count;
  if (d < -count / 2.0f) at -= count;
  at = glide(at, sel, 70);
  int mid = (int)lroundf(at);
  for (int k = mid - 2; k <= mid + 2; k++) {
    float off = k - at, away = fabsf(off);
    if (away > 1.6f) continue;
    const char *name, *place;
    entry(((k % count) + count) % count, name, place);
    // Around the selected one there's room for its city; the rest closes up.
    float y = 88 + off * 40 + (off > 0 ? 1 : -1) * smooth(away) * (off > 0 ? 12 : 0);
    float a = away <= 1 ? 1 - 0.55f * away : 0.45f * (1.6f - away) / 0.6f;
    a *= away < 0.5f ? 0.5f + 0.5f * active : active;      // the resting wheel shows one
    drawText(name, UI_ROW, cx, y, (uint8_t)(255 * a), g_inkPri, 0);
    float near = smooth(1 - away * 2.5f) * (0.5f + 0.5f * active);
    drawText(place, UI_BODY, cx, y + 23, (uint8_t)(255 * near), g_inkText, 0);
  }
}

void drawBrowse() {
  static float atL = 0, atR = 0, col = 0;
  if (g_lastRenderMode != MODE_BROWSE) { atL = browseRadio; atR = browseBed; col = browseCol; }
  col = glide(col, browseCol, 70);
  const float cxL = SW / 4 + 2, cxR = SW - cxL;
  drawTabs("RADIO", "SOUNDSCAPE", col, cxL, cxR, 18);
  drawBrowseColumn(atL, browseRadio, STATION_COUNT + 1, 1 - col, cxL,
                   [](int i, const char*& name, const char*& place) {
    name  = i ? STATIONS[i - 1].name : "OFF";
    place = i ? STATIONS[i - 1].city : "no radio";
  });
  drawBrowseColumn(atR, browseBed, MIX_COUNT + 1, col, cxR,
                   [](int i, const char*& name, const char*& place) {
    name  = i ? MIXES[i - 1].name  : "OFF";
    place = i ? MIXES[i - 1].place : "no soundscape";
  });
  drawHint(browseCol ? "press: radio" : "press: soundscape", browseCol ? cxL : cxR, 134);
  drawHint("hold: done", browseCol ? cxL : cxR, 154);
}

// ── Armed ────────────────────────────────────────────────
// Surprise mode: only the alarm time, turn to set it. The station is a secret
// picked at trigger. The line underneath keeps it from being read as a clock,
// and answers what everyone works out in bed anyway.
void drawArmed() {
  static DisplayType number;
  char big[8], line[40];
  if (armedEditVol) {
    snprintf(big, sizeof(big), "%d", alarmWakeVol * 100 / 21);
    snprintf(line, sizeof(line), "wake-up volume");
    drawDisplay(number, big, &RobotoBlack, 70, 34 + nudged(), SW - 140, 78, g_inkPri, 255);
  } else {
    snprintf(big, sizeof(big), "%02d:%02d", alarmHour, alarmMinute);
    long s = secondsUntilAlarm();
    int m = (int)((s + 59) / 60);
    if (s < 0)       snprintf(line, sizeof(line), "alarm");       // no clock yet
    else if (m < 60) snprintf(line, sizeof(line), "wakes you in %d min", m);
    else             snprintf(line, sizeof(line), "wakes you in %d h %02d", m / 60, m % 60);
    drawDisplay(number, big, &RobotoBlack, 20, 34, SW - 40, 78, g_inkPri, 255);
  }
  drawText(line, UI_BODY, SW / 2, 138, 255, g_inkText, 0);
}

// Once, on a Globo that has just found its first WiFi: the whole manual.
void drawTips() {
  static const char* const TIP[3][2] = {
    {"TURN", "volume"}, {"PRESS", "another country"}, {"HOLD", "menu"}};
  for (int i = 0; i < 3; i++) {
    drawText(TIP[i][0], UI_ROW,  122, 43 + i * 42, 255, g_inkPri, 1);
    drawText(TIP[i][1], UI_BODY, 138, 43 + i * 42, 255, g_inkText, -1);
  }
}

// Per-stage render profiling, printed with the [ui] heartbeat line
uint32_t g_gradMs = 0, g_textMs = 0, g_pushMs = 0;

static bool volumeShown() { return (int32_t)(volOverlayUntil - millis()) > 0; }

// ── Main render ──────────────────────────────────────────
void renderFrame() {
  uint32_t t0 = millis();
  static uint32_t lastMs = 0;
  g_dt = (float)min((uint32_t)50, t0 - lastMs);   // after a rest, begin at the beginning
  lastMs = t0;

  // Some screens own their palette. The hub: SETUP wears Electric (the blue of
  // the phone's setup page), SEARCH wears Acid — one glance tells the tabs apart
  // (Butter vs Electric were both blue — Tycho couldn't tell them apart). An
  // armed Globo stands next to a bed: black, whatever the last station wore.
  bool armed = uiMode == MODE_RADIO && alarmArmed;
  if (uiMode == MODE_WIFI_HUB) posterIdx = hubTab ? 0 : 1;
  if (armed)                   posterIdx = POSTER_NIGHT;

  // Anything that makes this a different picture, not the same one moving.
  bool volume = uiMode == MODE_RADIO && !armed && volumeShown();
  uint32_t scene = uiMode * 8 + (armed ? 1 + armedEditVol : volume ? 3 : g_showTips ? 4 : 0);
  scene = scene * 31 + posterIdx;
  scene = scene * 4099 + (uiMode == MODE_RADIO && !armed && !volume ? activeKey() : 0);
  static uint32_t shownScene = 0;
  if (scene != shownScene) {
    dissolveStart(volume ? 90 : 240);         // the knob answers at once
    shownScene = scene;
  }

  const PosterCombo& pc = POSTER_COMBOS[posterIdx];
  g_edgeDark = false;
  if (theme == THEME_POSTER) {
    renderPosterBg();
    g_inkPri = spr.color565(pc.ink[0], pc.ink[1], pc.ink[2]);
    g_inkSec = spr.color565(pc.ink2[0], pc.ink2[1], pc.ink2[2]);
    // Small print gets whichever of the two inks reads best on this field: black
    // on cobalt is a fine headline, but a poor caption.
    g_inkText = fieldContrast(pc.bg, pc.ink2) > fieldContrast(pc.bg, pc.ink) ? g_inkSec : g_inkPri;
    g_edgeDark = (pc.bg[0] * 3 + pc.bg[1] * 6 + pc.bg[2]) / 10 > 140;   // light field
  } else {
    renderGradient();
    g_inkPri = g_inkSec = g_inkText = TFT_WHITE;
  }
  g_gradMs += millis() - t0;
  t0 = millis();

  switch (uiMode) {
    case MODE_MENU:        drawMenu(); break;
    case MODE_INFO_NET:    drawNetworkCard(); break;
    case MODE_INFO_BAT:    drawBatteryCard(); break;
    case MODE_WIFI_RESET:  drawConfirmScreen("FORGET ALL", "WIFI?", wifiResetYes); break;
    case MODE_OFF_CONFIRM: drawConfirmScreen("TIME TO", "SLEEP?", powerOffYes); break;
    case MODE_WIFI_HUB:    drawWifiHub(); break;
    case MODE_BROWSE:      drawBrowse(); break;
    default:
      if (armed) drawArmed();
      else if (volume) {
        // No "VOLUME" label — the big stretched percentage speaks for itself.
        static DisplayType number;
        char buf[8];
        snprintf(buf, sizeof(buf), "%d", volumeLevel * 100 / 21);
        drawDisplay(number, buf, &RobotoBlack, 70, 40 + nudged(), SW - 140, 90, g_inkPri, 255);
      }
      else if (g_showTips) drawTips();
      else {
        // Silent (turned all the way down, or the sleep timer ran out)? Then the
        // poster is out like a light: still there, no longer shouting.
        static float glow = 1;
        glow = glide(glow, soundOn() || g_loading || g_streamWanted ? 1.0f : 0.35f, 260);
        g_glowing = glow != 1.0f && glow != 0.35f;
        drawStationIdentity(g_inkPri, g_inkSec, (uint8_t)(glow * 255));
      }
  }

  drawLoadingEdge();   // handles its own fade in/out, safe to call always
  dissolveApply();
  g_textMs += millis() - t0;
  g_lastRenderMode = uiMode;

  t0 = millis();
  spr.pushSprite(0, 0);
  g_pushMs += millis() - t0;

  // Screenshot request: copy the exact frame that just went to the panel.
  if (g_shotRequest) {
    if (!g_shotBuf) g_shotBuf = (uint16_t*)heap_caps_malloc(SW * SH * 2, MALLOC_CAP_SPIRAM);
    if (g_shotBuf) memcpy(g_shotBuf, spr.getPointer(), SW * SH * 2);
    g_shotRequest = false;
    g_shotReady = g_shotBuf != nullptr;
  }
}

// Does anything on screen move right now? If not there's no point in drawing it
// thirty times a second: a poster that just hangs there costs next to nothing,
// which leaves the core to WiFi and the battery to the music.
bool screenLively() {
  return theme == THEME_FLOW ||        // a gradient never hangs still
         millis() - uiLastInputMs < 1500 || (millis() - uiLastInputMs > 2400 && millis() - uiLastInputMs < 3200) ||
         g_loading || loadVis >= 0.03f || dissolveMs || g_nudge != 0 || g_glowing || volumeShown() ||
         uiMode == MODE_WIFI_HUB || g_splashPreview || g_shotRequest;
}

// ── Battery ──────────────────────────────────────────────
// No fuel gauge on this board — the divider on VBAT is all there is, so the
// percentage is a voltage estimate. A 1S LiPo discharges NON-linearly (long
// 3.7-3.9V plateau); the old linear map read ~55% for a half-full cell. This
// piecewise curve tracks a typical cell much closer. While charging the
// charger lifts the rail toward 4.2-4.35V, so the estimate runs optimistic —
// physics, not fixable without a gauge chip.
void updateBattery() {
  // The S3 ADC is noisy enough that one conversion visibly moves the estimate,
  // and the envelope below would happily latch onto a single high outlier.
  // Median of 7 costs microseconds and makes that impossible.
  int s[7];
  for (int i = 0; i < 7; i++) s[i] = analogReadMilliVolts(PIN_BAT_ADC);
  for (int i = 1; i < 7; i++)
    for (int j = i; j > 0 && s[j - 1] > s[j]; j--) { int t = s[j]; s[j] = s[j - 1]; s[j - 1] = t; }
  int pinMv = s[3];
  int raw = pinMv * 2;   // undo the 100k/100k divider
  // USB just unplugged: the EMA is parked at the 4.86V rail. Snap straight
  // to the cell instead of decaying through the whole curve — the decay
  // briefly read as a "100%..50% battery" and poisoned the learning.
  if (g_batMvEma >= 4500.0f && raw < 4400) g_batMvEma = (float)raw;
  if (g_batMvEma == 0.0f) g_batMvEma = (float)raw;
  // Asymmetric on purpose. Load only ever pulls a cell DOWN: measured 131mV of
  // sag on this 14500 the instant radio and WiFi come up after a reboot, which
  // the curve turns into 19 points of "empty" that were never gone. What maps
  // to state of charge is the RESTING voltage, so track the top of the ripple —
  // climb fast toward a higher reading, give way slowly to a lower one. A real
  // discharge still falls (~100s constant); it just stops chasing every TX
  // burst and every loud passage down the curve.
  else if (raw > g_batMvEma) g_batMvEma += ((float)raw - g_batMvEma) * 0.25f;
  else                       g_batMvEma += ((float)raw - g_batMvEma) * 0.01f;

  // ---- charging, inferred ----
  // Nothing wires charge status in: the TP4057's CHRG pin is unconnected and
  // the enclosure is shut. The cell gives it away anyway. This thing is always
  // playing, so it always draws current, and a loaded cell can only fall.
  // Measured over 4 minutes on Tycho's 14500: discharging -1.8mV/s, a full
  // cell sitting on the charger -0.07mV/s, actively charging +1.5mV/s. Over a
  // minute that is -108mV, -4mV and +90mV — three states nowhere near each
  // other, so a slow trend is all it takes.
  // Enter on a genuine rise (nothing but a charger lifts a loaded cell), leave
  // on a genuine fall, and hold in between — that way the flat top-off phase
  // keeps reading as charging instead of flickering off.
  static float    trendRef = 0.0f;
  static uint32_t trendMs  = 0;
  uint32_t nowMs = millis();
  // Sit out the first two minutes. The cell climbs ~100mV right after a reboot
  // as the boot surge passes, and to a trend detector that is indistinguishable
  // from a charger — it produced exactly that false positive in testing.
  if (nowMs < 120000) { trendRef = g_batMvEma; trendMs = nowMs; }
  else if (nowMs - trendMs >= 60000) {
    float d = g_batMvEma - trendRef;
    // A rise can only be a charger. But FLAT counts too, and that turns out to
    // matter more: boot onto an already-full cell and there is no rise left to
    // catch — which is exactly how the first version sat through six minutes of
    // a plugged-in charger insisting nothing was happening. Under load this
    // cell falls 1.8mV/s, so -108mV over the window. Holding within a few mV
    // while the radio is playing means something is propping it up, and the
    // only candidate is the charger.
    if      (d >=   8.0f)                     g_batCharging = true;
    else if (d >   -3.0f && soundOn())         g_batCharging = true;
    else if (d <= -15.0f)                     g_batCharging = false;
    trendRef = g_batMvEma;
    trendMs  = nowMs;
  }

  int mv = (int)g_batMvEma;
  if (mv >= 4500) { g_batPct = -1; return; }   // USB rail — the cell is invisible
  static const int   CURVE_MV[]  = {3300, 3400, 3500, 3600, 3700, 3800, 3900, 4000, 4100, 4200};
  static const int   CURVE_PCT[] = {   0,    5,   10,   18,   30,   45,   60,   78,   90,  100};
  static const int   CURVE_N = 10;
  int pct;
  if (mv <= CURVE_MV[0]) pct = 0;
  else if (mv >= CURVE_MV[CURVE_N - 1]) pct = 100;
  else { pct = 0;
    for (int i = 1; i < CURVE_N; i++) {
      if (mv < CURVE_MV[i]) {
        pct = CURVE_PCT[i - 1] + (CURVE_PCT[i] - CURVE_PCT[i - 1]) *
              (mv - CURVE_MV[i - 1]) / (CURVE_MV[i] - CURVE_MV[i - 1]);
        break;
      }
    }
  }
  // A ±1 deadband that then SNAPS to the new estimate is what made the number
  // leap: measured on a charging cell, 4129mV → 4130mV moved the display 91 →
  // 93 in one tick, because the deadband holds until the estimate is 2 points
  // away and then jumps the whole gap at once. It can never move by 1.
  // Keep the deadband — it is what kills the WiFi-sag flicker — but walk one
  // point per second toward the estimate instead of teleporting to it. A cell
  // charges over hours, so 1%/s is far quicker than anything real.
  // Climbing is rate-limited while charging. The charger holds the terminal
  // voltage up, so the curve reads far more charge than the cell actually
  // holds — measured 19% to 92% in three minutes, which no 1600mAh cell can do
  // at 1A. Now that charging is known, cap the climb at what is physically
  // possible: ~1 point per 45s is a full charge in about ninety minutes. You
  // still see progress, it just cannot run away and then crash back down the
  // moment you unplug. Falling is never limited — that direction is honest.
  static uint8_t climbTick = 0;
  if (g_batPct < 0) { g_batPct = pct; climbTick = 0; }   // first read, or back from USB
  else if (pct >= g_batPct + 2) {
    if (!g_batCharging || ++climbTick >= 45) { g_batPct++; climbTick = 0; }
  }
  else if (pct <= g_batPct - 2) { g_batPct--; climbTick = 0; }
}

// ── Screen timeout / backlight (tPod) ────────────────────
void stepBacklight() {
  if (g_blCurrent == g_blTarget) { g_blLastMs = millis(); return; }
  uint32_t now = millis();
  uint32_t dt  = now - g_blLastMs;
  if (dt < 4) return;
  g_blLastMs = now;
  bool goingUp = g_blCurrent < g_blTarget;
  uint32_t dur = goingUp ? BL_FADE_UP_MS : BL_FADE_DOWN_MS;
  int step = (int)((255UL * dt) / dur);
  if (step < 1) step = 1;
  if (goingUp) g_blCurrent = min(g_blCurrent + step, g_blTarget);
  else         g_blCurrent = max(g_blCurrent - step, g_blTarget);

  // At zero, drop out of PWM and drive the pin hard LOW — the panel stayed
  // visibly lit while LEDC claimed duty 0, so trust plain GPIO instead.
  static bool blPwm = true;
  if (g_blCurrent == 0) {
    if (blPwm) { ledcDetach(PIN_BACKLIGHT); blPwm = false; }
    pinMode(PIN_BACKLIGHT, OUTPUT);
    digitalWrite(PIN_BACKLIGHT, LOW);
  } else {
    if (!blPwm) { ledcAttach(PIN_BACKLIGHT, 2000, 8); blPwm = true; }
    ledcWrite(PIN_BACKLIGHT, (uint32_t)g_blCurrent);
  }
}

void wakeScreen() {
  screenAwake = true;
  g_blTarget = BACKLIGHT_BRIGHT;
  lastActivityMs = millis();
}

void updateScreenTimeout() {
  // No going dark while offline: getting WiFi IS the job then, and a sleeping
  // screen made the wake press read as "setup skipped" (Tycho). A screen that
  // is ALREADY dark stays dark (a 3am mesh hiccup must not light the bedroom);
  // the countdown just never starts. Critical-battery shutdown still protects.
  if (WiFi.status() != WL_CONNECTED) { lastActivityMs = millis(); return; }
  // The idle countdown only starts once the first station has finished loading:
  // hold the screen lit through the whole startup/connect so a slow boot never
  // goes dark before you hear anything.
  static bool firstLoadDone = false;
  if (!firstLoadDone) {
    if (g_loading) { lastActivityMs = millis(); return; }  // still booting → stay awake
    firstLoadDone = true;                                  // first station is live
  }
  // Next to the bed it steps back as soon as you let go of the knob.
  if (screenAwake)
    g_blTarget = alarmArmed && uiMode == MODE_RADIO && millis() - lastActivityMs > 6000
                   ? BACKLIGHT_NIGHT : BACKLIGHT_BRIGHT;
  if (screenAwake && millis() - lastActivityMs > SCREEN_TIMEOUT_MS) {
    screenAwake = false;
    g_blTarget = BACKLIGHT_OFF;   // blackout is fine; stay in whatever mode we're in
    // Deep sleep only when armed and idle on the main screen — never in the menu
    // or demo (those just black out and keep running). The RTC wakes for alarm.
    // If the alarm is within ~6 min, stay awake (dark) instead — a deep sleep
    // that short would just wake-loop, and this way checkAlarm fires cleanly.
    if (alarmArmed && !alarmPending && uiMode == MODE_RADIO) {
      long s = secondsUntilAlarm();
      if (s > 360) enterDeepSleep();   // never returns
    }
  }
  // Backlight stepping happens in the UI task, which never freezes.
}

// ── Stations / volume ────────────────────────────────────
void requestStation(int idx) {
  currentStation = idx;
  radioOff = false;                   // any station request turns the radio on
  shuffleGradient();
  portENTER_CRITICAL(&titleMux);      // old song title would be a lie now
  g_streamTitle[0] = '\0';
  portEXIT_CRITICAL(&titleMux);
  g_loading = true;
  g_agcReset = true;         // fresh source, fresh normalization
  rollMixCombo();            // every station is a new radio×soundscape combo
  // Bed-first choreography, EVERY start and switch: the place fades up
  // instantly (local file), the radio joins 4s later with a 2.5s ease —
  // like walking towards it.
  g_radioGateMs = mixAutoSel > 0 ? millis() + 4000 : 0;
  connectStartMs = millis();
  g_placeRequest = false;    // last one wins
  g_stopRequest  = false;
  g_connectRequest = true;   // the audio task does the actual connect
  Serial.printf("[station] -> %d/%d %s (%s, %s)\n", idx + 1, STATION_COUNT,
                STATIONS[idx].name, STATIONS[idx].country, STATIONS[idx].city);
}

// Radio off: the soundscape becomes the whole show, at solo level.
void requestRadioOff() {
  radioOff = true;
  shuffleGradient();                  // still a fresh identity
  portENTER_CRITICAL(&titleMux);
  g_streamTitle[0] = '\0';
  portEXIT_CRITICAL(&titleMux);
  g_loading = false;                  // local file — no loading choreography
  g_agcReset = true;
  g_radioGateMs = 0;
  connectStartMs = millis();
  g_connectRequest = false;           // last one wins
  g_stopRequest    = false;
  g_placeRequest = true;              // the audio task stops the radio
  Serial.printf("[radio] off — soundscape %s\n",
                mixAutoSel > 0 ? MIXES[mixAutoSel - 1].name : "none");
}

// Silence: no radio, no place, and nobody revives them by themselves.
void requestStop() {
  g_connectRequest = false;           // last one wins
  g_placeRequest   = false;
  g_streamWanted = false;
  g_loading = false;                  // or it'd be called a failed start, and hop
  g_stopRequest = true;               // the audio task does the rest
}

// ── The bench ────────────────────────────────────────────
// A station that didn't work sits out for half an hour, so a shuffle (or the
// alarm!) doesn't walk into the same dead server twice. Whether it was really
// the station only shows once ANOTHER one works: with the internet down they
// all fail, and nobody gets the blame. RAM only, and only for our own picks:
// asked for by name, a station always gets its chance.
#define BENCH_MS 1800000UL
static uint32_t stFailedMs[STATION_COUNT];    // failed at (0 = fine), no verdict yet
static uint32_t stBenchedMs[STATION_COUNT];   // sits out since (0 = plays)

static void stationFailed(int i) { stFailedMs[i] = millis() | 1; }

static void stationWorks(int i) {
  uint32_t now = millis();
  for (int k = 0; k < STATION_COUNT; k++) {
    if (k == i || !stFailedMs[k]) continue;
    if (now - stFailedMs[k] < 180000) stBenchedMs[k] = now | 1;
    stFailedMs[k] = 0;
  }
  stFailedMs[i] = stBenchedMs[i] = 0;
}

static bool sitsOut(int i) {
  if (stBenchedMs[i] && millis() - stBenchedMs[i] > BENCH_MS) stBenchedMs[i] = 0;
  return stBenchedMs[i] || stFailedMs[i];
}

// Another station than this one: the next in the list, or any.
int pickStation(bool shuffle) {
  int fit[STATION_COUNT], n = 0;
  for (int k = 1; k < STATION_COUNT; k++) {
    int i = (currentStation + k) % STATION_COUNT;
    if (!sitsOut(i)) fit[n++] = i;
  }
  if (!n) return (currentStation + 1 + (shuffle ? esp_random() % (STATION_COUNT - 1) : 0)) % STATION_COUNT;
  return fit[shuffle ? esp_random() % n : 0];
}

void shuffleStation() {
  if (STATION_COUNT <= 1) { requestStation(currentStation); return; }
  int next = pickStation(true);
  retryAttempts = 0;
  requestStation(next);
}

uint32_t volBackAtMs = 0;   // the sleep timer's fade is over: normal volume again
uint32_t volSaveAtMs = 0;   // debounced NVS write, 2s after the last detent
uint32_t alarmSaveAtMs = 0; // debounced NVS write of the alarm time

// Push the active preset to the decoder, with optional loudness compensation.
// Our ears lose presence/treble as level drops (Fletcher-Munson), so when the
// volume is low we add up to +4dB @1800Hz and +3dB @6000Hz on top of the
// preset, tapering to nothing by ~2/3 volume. Clamped to the library's ±12dB.
void applyTone() {
  float low = TONE_LOW, peak = TONE_PEAK, high = TONE_HIGH;
  if (loudnessComp && volumeLevel > 0) {
    float t = 1.0f - constrain((float)volumeLevel / 14.0f, 0.0f, 1.0f);   // 1 quiet → 0 loud
    low  += 4.0f * t;    // add warmth when quiet — NOT treble; this speaker is
    peak -= 1.0f * t;    // already harsh up top, so soften the shouty mid instead
  }
  audio.setTone(constrain(low, -12.0f, 12.0f), constrain(peak, -12.0f, 12.0f),
                constrain(high, -12.0f, 12.0f));
}

// Stopped on purpose (sleep timer, stop button), and nobody has asked for sound
// since.
bool resting() {
  return !g_streamWanted && !g_placeOn && !g_loading &&
         !g_connectRequest && !g_placeRequest && !alarmArmed;
}

// Pick up where we left off: the same station, or the soundscape alone.
void resumeListening() {
  if (radioOff) requestRadioOff();
  else          requestStation(currentStation);
}

void changeVolume(int delta) {
  bool waking = alarmFading;
  if (waking) {
    // A hand on the knob halfway the wake-up fade: go on from what can be heard
    // now. It used to leap to full volume, at someone who was still half asleep.
    volumeLevel = alarmLevelNow();
    alarmFading = false;
  }
  if (sleepFading) { sleepAtMs = 0; sleepFading = false; }  // knob during the
  // sleep fade = "I'm still listening" — cancel the timer, restore level
  int prev = volumeLevel;
  volumeLevel = constrain(volumeLevel + delta, 0, 21);
  if (delta && volumeLevel == prev) g_nudge = delta > 0 ? -9.0f : 9.0f;   // that's all there is
  audio.setVolume((uint8_t)volumeLevel);
  if (loudnessComp) applyTone();   // tone tracks level while comp is on
  volSaveAtMs = millis() + 2000;
  volOverlayUntil = millis() + 1500;

  // All the way down stops the stream (and that's how you silence an alarm).
  // Turning up brings it back, also after the sleep timer has stopped it.
  if (volumeLevel == 0) { if (prev != 0 || waking) requestStop(); }
  else if (delta > 0 && !waking && (prev == 0 || resting())) resumeListening();
  Serial.printf("[vol] %d/21\n", volumeLevel);
}

// ── Alarm (globo-eink concept) ───────────────────────────
void saveAlarm() {
  prefs.putInt("alarmH", alarmHour);
  prefs.putInt("alarmM", alarmMinute);
  if (wakeVolSet) prefs.putInt("wakeVol", alarmWakeVol);
}

// How far the wake-up fade has come (volume steps).
int alarmLevelNow() {
  uint32_t el = min(millis() - fadeStartMs, (uint32_t)FADE_DURATION_MS);
  return alarmWakeVol * el / FADE_DURATION_MS;
}

void changeWakeVolume(int delta) {
  int v = constrain(alarmWakeVol + delta, WAKE_VOL_MIN, 21);
  if (delta && v == alarmWakeVol) g_nudge = delta > 0 ? -9.0f : 9.0f;
  alarmWakeVol = v;
  wakeVolSet   = true;
  alarmSaveAtMs = millis() + 1500;
}

// Wake as loud as the radio plays, unless told otherwise (and never in silence).
int wakeVolFromRadio() { return volumeLevel > 0 ? max(volumeLevel, WAKE_VOL_MIN) : 12; }

// Arm = fade the stream out, then stop it and wait silently for the alarm time.
void armAlarm() {
  if (!wakeVolSet) alarmWakeVol = wakeVolFromRadio();
  alarmArmed     = true;
  alarmSilenced  = true;    // guards reconnect straight away; stream stops after fade
  alarmFadeOut   = true;
  alarmFading    = false;
  armedEditVol   = false;
  g_loading      = false;   // not loading — keep the edge glow off while waiting
  fadeOutStartMs = lastAlarmChange = millis();
  prefs.putBool("armed", true);
  Serial.println("[alarm] armed — fading out, stream stops until alarm time");
}

// Disarm = if we were waiting, resume the radio at the normal volume.
void disarmAlarm() {
  bool wasWaiting = alarmSilenced || alarmFadeOut;
  alarmArmed    = false;
  alarmSilenced = false;
  alarmFadeOut  = false;
  alarmFading   = false;
  armedEditVol  = false;
  g_stopRequest = false;
  prefs.putBool("armed", false);
  if (wasWaiting) {
    audio.setVolume((uint8_t)volumeLevel);
    if (volumeLevel > 0) resumeListening();
    Serial.println("[alarm] disarmed — resuming radio");
  }
}

// Five minutes a click; a brisk spin goes by the quarter, so 8:00 to 23:00 isn't
// ten turns of the knob.
void adjustAlarm(int detents) {
  static uint32_t last = 0;
  uint32_t gap = millis() - last;
  last = millis();
  int step  = gap < 50 ? 15 : 5;
  int total = alarmHour * 60 + alarmMinute + detents * step;
  if (step == 15) total = (total + (detents > 0 ? 0 : 14)) / 15 * 15;   // onto the quarters
  total = ((total % 1440) + 1440) % 1440;
  alarmHour = total / 60;
  alarmMinute = total % 60;
  lastAlarmChange = millis();
}

// ── Deep sleep (battery) ─────────────────────────────────
// Seconds from now until the alarm, minus a 5-minute margin so RTC drift over
// the night can't make us wake late. Returns -1 if we have no real time yet.
long secondsUntilAlarm() {   // raw seconds to the next alarm time, -1 if no clock yet
  time_t now = time(nullptr);
  if (now < 1000000000) return -1;
  struct tm t; localtime_r(&now, &t);
  long nowS = t.tm_hour * 3600L + t.tm_min * 60 + t.tm_sec;
  long almS = alarmHour * 3600L + alarmMinute * 60;
  long d = almS - nowS;
  if (d <= 0) d += 86400;   // it's tomorrow
  return d;
}

// Sound and picture go out together, instead of being cut off. (stepBacklight()
// runs in the UI task; it takes it from here.)
void fadeAway() {
  bool audible = soundOn() && !alarmSilenced;
  screenAwake = false;
  g_blTarget = BACKLIGHT_OFF;
  for (int i = 15; i >= 0; i--) {
    if (audible) audio.setVolume((uint8_t)(volumeLevel * i / 16));
    delay(50);
  }
  for (int i = 0; i < 40 && g_blCurrent > 0; i++) delay(10);
}

// Blank the panel and drop into deep sleep. Wakes on the encoder button, and —
// when armed — on a timer a few minutes before the alarm. NVS holds all state.
void enterDeepSleep() {
  Serial.println("[sleep] entering deep sleep");
  prefs.putInt("volume", volumeLevel);
  if (alarmArmed) saveAlarm();   // a last turn of the knob may still be waiting
  fadeAway();
  g_placeOn = false;
  audio.stopSong();

  ledcWrite(PIN_BACKLIGHT, 0);
  pinMode(PIN_BACKLIGHT, OUTPUT);
  digitalWrite(PIN_BACKLIGHT, LOW);
  tft.writecommand(0x28);   // display off
  tft.writecommand(0x10);   // sleep in

  // Wake on the encoder button (active-low), holding its pull-up through sleep.
  esp_sleep_enable_ext1_wakeup(1ULL << PIN_ENC_SW, ESP_EXT1_WAKEUP_ANY_LOW);
  rtc_gpio_pullup_en((gpio_num_t)PIN_ENC_SW);
  rtc_gpio_pulldown_dis((gpio_num_t)PIN_ENC_SW);

  // ...and on the alarm timer if armed.
  if (alarmArmed) {
    long s = secondsUntilAlarm();
    if (s > 0) {
      long wake = s - 300;   // wake 5 min early, then poll to the exact minute
      if (wake < 1) wake = 1;
      esp_sleep_enable_timer_wakeup((uint64_t)wake * 1000000ULL);
      Serial.printf("[sleep] alarm wake in %lds (alarm in %lds)\n", wake, s);
    }
  }
  Serial.flush();
  esp_deep_sleep_start();   // never returns
}

// ── Mode plumbing ────────────────────────────────────────
void enterMode(UiMode m) {
  uiMode = m;
  uiLastInputMs = millis();
}

void exitToRadio() {
  // Offline there is no radio to exit to — every back-out lands on the hub.
  enterMode(WiFi.status() == WL_CONNECTED ? MODE_RADIO : MODE_WIFI_HUB);
}

void doWifiReset() {
  Serial.println("[wifi] reset requested from menu — wiping and restarting");
  fadeAway();
  wipeSavedNetworks();
  prefs.remove("tips");          // whoever sets it up next starts at the beginning
  WiFi.disconnect(true, true);   // also erase the core's stored credentials
  delay(200);
  ESP.restart();
}

void menuSelect() {
  switch (menuIdx) {
    // Straight to what it did: the alarm time, ready to be turned, or the radio
    // coming back. In the menu nothing told you where to set the time.
    case MI_TOGGLE_ALARM: if (alarmArmed) disarmAlarm(); else armAlarm();
                          enterMode(MODE_RADIO); break;
    case MI_BROWSE:       browseCol = 0;
                          browseRadio = radioOff ? 0 : currentStation + 1;
                          browseBed = mixAutoSel;
                          enterMode(MODE_BROWSE); break;
    case MI_NETWORK:      enterMode(MODE_INFO_NET); break;
    case MI_BATTERY:      enterMode(MODE_INFO_BAT); break;
    case MI_TURN_OFF:     powerOffYes = false; enterMode(MODE_OFF_CONFIRM); break;
    case MI_WIFI_RESET:   wifiResetYes = false; enterMode(MODE_WIFI_RESET); break;
    case MI_BACK:         exitToRadio(); break;
    default:              exitToRadio(); break;
  }
}


void checkAlarm() {
  if (!alarmArmed || !alarmSilenced) return;   // only fires while armed & waiting
  if (millis() - lastAlarmChange < 10000) return;   // just toggled — hold off

  time_t now = time(nullptr);
  if (now < 1000000000) return;   // no NTP time yet
  struct tm t;
  localtime_r(&now, &t);

  int nowMin = t.tm_hour * 60 + t.tm_min;
  int almMin = alarmHour * 60 + alarmMinute;
  int diff   = (nowMin - almMin + 1440) % 1440;   // minutes since the alarm time
  // On the minute (+1 grace for RTC drift), and only a moment that came after the
  // last change: arm it at 8:00:30 for 8:00 and you mean tomorrow. Once a day used
  // to be the rule here, which silently skipped the alarm for an afternoon nap.
  uint32_t since = (uint32_t)(diff * 60 + t.tm_sec) * 1000;
  if (diff <= 1 && (!lastAlarmChange || millis() - lastAlarmChange > since)) {
    Serial.printf("[alarm] triggered at %02d:%02d — good morning\n", t.tm_hour, t.tm_min);
    alarmPending  = false;
    alarmSilenced = false;
    alarmFadeOut  = false;
    armedEditVol  = false;
    alarmArmed    = false;                                 // it's going off — clear armed
    prefs.putBool("armed", false);
    if (uiMode != MODE_WIFI_HUB) enterMode(MODE_RADIO);
    wakeScreen();
    volumeLevel = alarmWakeVol;                            // where the fade ends up
    applyTone();
    audio.setVolume(0);
    alarmFading = true;
    fadeStartMs = millis();
    shuffleStation();   // a new country every morning
  }
}

void updateFade() {
  // Arming: fade the stream OUT, then stop it and stay silent.
  if (alarmFadeOut) {
    uint32_t el = millis() - fadeOutStartMs;
    if (el >= FADE_OUT_MS) {
      audio.setVolume(0);
      requestStop();             // audio task stops the stream → silence
      alarmFadeOut = false;
      Serial.println("[alarm] stream stopped — waiting for alarm time");
    } else {
      audio.setVolume((uint8_t)((uint32_t)volumeLevel * (FADE_OUT_MS - el) / FADE_OUT_MS));
    }
    return;
  }
  // Alarm firing: fade IN up to the wake volume.
  if (!alarmFading) return;
  if (millis() - fadeStartMs >= FADE_DURATION_MS) alarmFading = false;
  audio.setVolume((uint8_t)(alarmFading ? alarmLevelNow() : alarmWakeVol));
}

// If a stream never produces audio (or dies), march on to the next station
// so the alarm can't end up silent (globo-eink's validation logic).
void validateStream() {
  if (alarmSilenced) { g_streamEof = false; g_loading = false; return; }  // armed & waiting: silent, no load glow
  // Live = a frame of THIS connection was decoded. The bitrate alone can come
  // from a header, long before (or without) any audio.
  if (g_loading && !g_connectRequest && audio.isRunning() && g_lastFrameMs) {
    g_loading = false;
    retryAttempts = 0;
    stationWorks(currentStation);
    Serial.println("[audio] stream is live");
  }
  // Two failure paths converge on "hop to the next station": an explicit
  // connect error (fast — after a short dwell so identities don't strobe)
  // and the silent-stream timeout (slow — stream connected but never plays).
  bool failedFast = g_loading && g_connectFailed &&
                    millis() - connectStartMs > CONNECT_FAIL_DWELL_MS;
  bool failedSlow = g_loading && millis() - connectStartMs > STREAM_VALIDATE_MS;
  if (failedFast || failedSlow) {
    g_connectFailed = false;
    if (WiFi.status() != WL_CONNECTED) {
      g_loading = false;   // offline: the place plays on, no hop-looping
      Serial.println("[audio] no WiFi — radio idle");
    } else if (retryAttempts < MAX_RETRY_ATTEMPTS) {
      retryAttempts++;
      Serial.printf("[audio] %s — retry %d/%d\n",
                    failedFast ? "connect failed" : "silent too long",
                    retryAttempts, MAX_RETRY_ATTEMPTS);
      stationFailed(currentStation);
      requestStation(pickStation(false));
    } else {
      g_loading = false;   // give up until the user picks a station
      memset(stFailedMs, 0, sizeof(stFailedMs));   // all of them? that's us
      Serial.println("[audio] giving up after max retries");
    }
  }
  if (g_streamEof) {
    g_streamEof = false;
    if (!radioOff && g_streamWanted && !g_loading && !g_connectRequest) recoverStream("ended");
  }
}

// Reconnect to the same station without touching its identity: the palette, the
// title and the bed all stay, because a recovery is not a new place.
void resumeStream() {
  g_loading = true;
  g_radioGateMs = 0;                  // no second entrance theatre
  connectStartMs = millis();
  g_connectRequest = true;
}

// Something's wrong with the running stream. Never more than one attempt per
// 10 s, and a station that needs it over and over makes way for the next.
void recoverStream(const char* why) {
  static uint32_t lastMs = 0;
  static int streak = 0, streakStation = -1;
  uint32_t now = millis();
  if (lastMs && now - lastMs < 10000) return;   // checkStream() asks again
  streak = (streakStation == currentStation && now - lastMs < 60000) ? streak + 1 : 1;
  streakStation = currentStation;
  lastMs = now;
  g_recoveries++;
  retryAttempts = 0;
  if (streak > 3) {
    streak = 0;
    Serial.printf("[audio] stream %s, again — next station\n", why);
    stationFailed(currentStation);
    requestStation(pickStation(false));
  } else {
    Serial.printf("[audio] stream %s — reconnecting\n", why);
    resumeStream();
  }
}

// Once a second: is the radio that should be playing really playing? Short
// droughts are the cushion's business (the bed bridges them); this is for what
// doesn't come back by itself.
void checkStream() {
  static uint32_t downSinceMs = 0, dryFromMs = 0, dryMark = 0;
  uint32_t now = millis();
  if (!g_streamWanted || radioOff || alarmSilenced || volumeLevel == 0 ||
      g_loading || g_connectRequest || WiFi.status() != WL_CONNECTED) {
    downSinceMs = 0;
    return;
  }
  if (!audio.isRunning()) {
    // The library stopped by itself, e.g. after a reconnect of its own failed.
    if (retryAttempts < MAX_RETRY_ATTEMPTS) { recoverStream("stopped by itself"); return; }
    // Or validateStream() ran out of stations. The internet may just be out:
    // try again every minute instead of staying silent until somebody touches
    // the knob.
    if (!downSinceMs) downSinceMs = now;
    if (now - downSinceMs > 60000) {
      downSinceMs = 0;
      Serial.println("[audio] radio is down — trying again");
      shuffleStation();
    }
    return;
  }
  downSinceMs = 0;
  if (cushion.dead) { recoverStream("went quiet"); return; }
  if (!g_holding && (int32_t)(now - g_lastFrameMs) > 6000) {
    recoverStream("stopped decoding");
    return;
  }
  // Four dry spells in two minutes: this server or route is too slow today, a
  // fresh connection often lands on a better one. At most every two minutes,
  // and never a reason to leave the station.
  if (now - dryFromMs > 120000) { dryFromMs = now; dryMark = cushion.rebuffers; }
  if (cushion.rebuffers - dryMark >= 4) {
    dryFromMs = now;
    dryMark = cushion.rebuffers;
    g_recoveries++;
    Serial.println("[audio] stream keeps running dry — reconnecting");
    resumeStream();
  }
}

// ── Encoder (tPod ISR) ───────────────────────────────────
// EC11/KY-040 emits 4 quadrature transitions per detent. Buxton state machine
// in IRAM; the portMUX guards the detent counter against torn reads.
static volatile int32_t encDelta = 0;
static volatile uint8_t encState = 0;
static portMUX_TYPE encMux = portMUX_INITIALIZER_UNLOCKED;

static const int8_t QENC_TABLE[16] = {
   0, -1, +1,  0,
  +1,  0,  0, -1,
  -1,  0,  0, +1,
   0, +1, -1,  0,
};

static volatile uint32_t encIsrCount = 0;   // diagnostics: ISR storm detector

static void IRAM_ATTR encISR() {
  encIsrCount++;
  uint8_t newState = (digitalRead(PIN_ENC_A) << 1) | digitalRead(PIN_ENC_B);
  int8_t step = QENC_TABLE[(encState << 2) | newState];
  encState = newState;
  static int8_t subStep = 0;
  subStep += step;
  portENTER_CRITICAL_ISR(&encMux);
  if (subStep >= 4)       { encDelta++; subStep = 0; }
  else if (subStep <= -4) { encDelta--; subStep = 0; }
  portEXIT_CRITICAL_ISR(&encMux);
}

static uint32_t encSwPressMs = 0;
static uint32_t encSwStableLowMs = 0;
static bool     encLongFired = false;
static bool     encPressWasAwake = false;
static uint32_t encLastRotateMs = 0;
#define LONG_PRESS_MS 800    // hold opens/closes the menu, fires on threshold.
// 2s felt broken ("is it dead?") — 0.8s is the classic iPod/Nokia hold: long
// enough that no deliberate click ever trips it, short enough to feel alive.
#define ENC_ROTATE_GUARD_MS 200   // ignore switch dips while/just after turning
#define PRESS_MIN_LOW_MS 60       // GPIO3 must hold LOW this long to count as a click

// Two answers side by side, on a wheel that turns up and down: there's no "right"
// way to turn. So one gesture flips once, however many clicks it takes; it used to
// flip at every click, and two of them brought you back to where you were.
static bool newGesture() {
  static uint32_t last = 0;
  bool fresh = millis() - last > 220;
  last = millis();
  return fresh;
}

// All input goes through the EC11: rotate, short press, long press.
void onRotate(int d) {
  switch (uiMode) {
    case MODE_RADIO:
      // Clockwise (up) should increase; the encoder reports that as -d here, so
      // flip it for volume/time. The menu keeps the raw direction (feels right).
      if (alarmArmed) {
        if (armedEditVol) changeWakeVolume(-d);
        else { adjustAlarm(-d); alarmSaveAtMs = millis() + 1500; } // set alarm time
      } else changeVolume(-d);
      break;
    case MODE_MENU:        menuStep(d); break;
    case MODE_WIFI_RESET:  if (newGesture()) wifiResetYes = !wifiResetYes; break;
    case MODE_OFF_CONFIRM: if (newGesture()) powerOffYes = !powerOffYes; break;
    case MODE_INFO_NET:    if (newGesture()) g_netShowIp = !g_netShowIp; break;
    case MODE_WIFI_HUB:    if (newGesture()) hubTab ^= 1; break;
    case MODE_BROWSE:
      if (browseCol == 0) {
        const int n = STATION_COUNT + 1;
        browseRadio = ((browseRadio + d) % n + n) % n;
        browseConnectAtMs = millis() + 700;   // debounced radio switch
      } else {
        const int n = MIX_COUNT + 1;
        browseBed = ((browseBed + d) % n + n) % n;
        mixAutoSel = browseBed;               // bed applies live (hook fades)
      }
      break;
    default: break;   // info cards ignore rotation
  }
}

void onShortPress() {
  switch (uiMode) {
    case MODE_RADIO:      if (alarmArmed) armedEditVol = !armedEditVol;  // time ⇄ wake vol
                          else shuffleStation();
                          break;
    case MODE_MENU:       menuSelect(); break;
    case MODE_BROWSE:     browseCol = 1 - browseCol; break;              // switch column
    case MODE_INFO_NET:
    case MODE_INFO_BAT:   enterMode(MODE_MENU); break;
    case MODE_WIFI_RESET:
      if (wifiResetYes) doWifiReset();   // does not return
      enterMode(MODE_MENU);
      break;
    case MODE_OFF_CONFIRM:
      if (powerOffYes) enterDeepSleep(); // does not return
      enterMode(WiFi.status() == WL_CONNECTED ? MODE_MENU : MODE_WIFI_HUB);
      break;
    case MODE_WIFI_HUB:
      // Tap flips the tab; landing on SEARCH also skips the scan countdown.
      hubTab ^= 1;
      if (hubTab == 0) wifiWatcherRetryNow();
      break;
  }
}

// Every touch ends up here: the picture wakes, moves, and drops its hints.
static void touched() {
  wakeScreen();
  uiLastInputMs = millis();
  if (g_showTips) { g_showTips = false; prefs.putBool("tips", true); }   // got it
}

void onLongPress() {
  if (uiMode == MODE_WIFI_HUB) {       // offline: hold reaches TURN OFF only
    powerOffYes = false;
    enterMode(MODE_OFF_CONFIRM);
    return;
  }
  if (uiMode == MODE_RADIO) { menuIdx = 0; enterMode(MODE_MENU); }
  else exitToRadio();
}

void handleEncoder() {
  portENTER_CRITICAL(&encMux);
  int32_t d = encDelta;
  encDelta = 0;
  portEXIT_CRITICAL(&encMux);
  uint32_t now = millis();
  if (d != 0) {
    encLastRotateMs = now;
    // In the dark the first click only lights the screen, or you'd be turning
    // something you can't see. Except for the volume: that one you can hear.
    bool act = screenAwake || (uiMode == MODE_RADIO && !alarmArmed);
    touched();
    if (act) onRotate((int)d);
  }

  bool sw = digitalRead(PIN_ENC_SW);   // LOW = pressed (INPUT_PULLUP)
  // A cheap EC11 dips its shared-ground switch line while turning, read as
  // phantom clicks that shuffled the station. Two defences: (1) swallow the
  // switch for a guard window after any detent; (2) require GPIO3 to stay LOW
  // for PRESS_MIN_LOW_MS before it counts, rejecting brief electrical spikes.
  if (now - encLastRotateMs < ENC_ROTATE_GUARD_MS) {
    encSwStableLowMs = 0;
    encSwPressMs = 0;
    encLongFired = false;
    return;
  }
  if (sw == LOW) {
    if (encSwStableLowMs == 0) encSwStableLowMs = now;
    if (!encSwPressMs && now - encSwStableLowMs >= PRESS_MIN_LOW_MS) {
      encSwPressMs = now;               // sustained LOW: a genuine press
      encLongFired = false;
      encPressWasAwake = screenAwake;
    }
    if (encSwPressMs && !encLongFired && now - encSwPressMs > LONG_PRESS_MS) {
      encLongFired = true;
      touched();
      onLongPress();
    }
  } else {                             // released (HIGH)
    if (encSwPressMs && !encLongFired) {
      touched();                       // a press while asleep only wakes
      if (encPressWasAwake) onShortPress();
    }
    encSwStableLowMs = 0;
    encSwPressMs = 0;
    encLongFired = false;
  }
}

// ── UI task (core 0) ─────────────────────────────────────
// Rendering lives on core 0 so it can never be starved by the audio task:
// connecttohost() (TLS handshake included) blocks the priority-5 audio task
// on core 1 for seconds, which froze the whole UI exactly when the loading
// animation mattered. WiFi tasks on core 0 preempt briefly but only cost
// the odd frame. Only this task touches tft/spr/masks after setup().
void uiTask(void*) {
  Serial.println("[uiTask] started");
  uint32_t drawnMs = 0;
  for (;;) {
    stepBacklight();
    bool visible = screenAwake || g_blCurrent > 0;
    // Thirty frames a second while something moves; a still poster only gets a
    // look now and then, to pick up what changed without a hand on the knob.
    if (visible && millis() - drawnMs >= (uint32_t)(screenLively() ? 33 : 250)) {
      uint32_t t0 = millis();
      if (theme == THEME_FLOW) {
        static uint32_t lastBlobMs = 0;
        float blobDt = lastBlobMs ? (t0 - lastBlobMs) / 55.0f : 1.0f;
        lastBlobMs = t0;
        // While loading, race the gradient blobs so it's obvious the radio is
        // busy — eased in/out so the speed-up flows rather than snaps.
        static float loadFlow = 2.5f;
        loadFlow += ((g_loading ? 6.0f : 2.5f) - loadFlow) * 0.08f;
        updateBlobs(constrain(blobDt * loadFlow, 0.5f, 12.0f));
      }
      if (g_splashPreview) drawSplashFrame("preview");
      else                 renderFrame();
      g_renderMsAcc += millis() - t0;
      g_frameCount++;
      drawnMs = t0;
    }
    vTaskDelay(pdMS_TO_TICKS(visible ? 5 : 30));
  }
}

// ── Ambience mixer + AGC ─────────────────────────────────
// Two tasks meet here. The ring's producer (ambService) runs in the bed task,
// the consumer (the lib's raw-samples hook) in the library's own decoder task.
// Hence the one-writer-per-counter rule for ambWr / ambRd / ambSkip.
static const int16_t IMA_STEPS[89] = {
  7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,
  88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,449,494,
  544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,2066,2272,
  2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,
  10442,11487,12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767};
static const int8_t IMA_IDX_ADJ[8] = {-1,-1,-1,-1,2,4,6,8};

static inline int16_t imaDecodeNibble(uint8_t nib) {
  int32_t step = IMA_STEPS[imaIdx];
  int32_t diff = step >> 3;
  if (nib & 1) diff += step >> 2;
  if (nib & 2) diff += step >> 1;
  if (nib & 4) diff += step;
  if (nib & 8) imaPred -= diff; else imaPred += diff;
  imaPred = constrain(imaPred, -32768, 32767);
  imaIdx  = constrain(imaIdx + IMA_IDX_ADJ[nib & 7], 0, 88);
  return (int16_t)imaPred;
}

// Is there meant to be sound right now? (Not: is there a radio.)
bool soundOn() { return audio.isRunning() || (radioOff && g_placeOn); }

// The bed that should actually play right now (0 = none).
int activeMixIdx() { return mixAutoSel; }

// Every station change rolls a fresh radio×soundscape combo — ALWAYS with a
// bed (Tycho: the pairing IS the product; pure radio lives in Browse's OFF).
void rollMixCombo() {
  int prev = mixAutoSel;
  int next;
  do { next = 1 + (int)(esp_random() % MIX_COUNT); } while (next == prev && MIX_COUNT > 1);
  mixAutoSel = next;
  Serial.printf("[mix] random roll: %s\n", MIXES[mixAutoSel - 1].name);
}

// Keep the ambience ring topped up from FFat; seek(0) = gapless bed loop.
void ambService() {
  int want = activeMixIdx();
  uint32_t wr = ambWr.load(std::memory_order_relaxed);
  if (want != ambOpenFor) {
    if (ambFile) ambFile.close();
    imaPred = 0; imaIdx = 0;
    ambSkip.store(wr, std::memory_order_release);   // drop what's left of the old bed
    ambOpenFor = want;
    if (want > 0) {
      ambFile = FFat.open(MIXES[want - 1].file, FILE_READ);
      if (!ambFile) Serial.printf("[mix] %s missing — upload beds\n", MIXES[want - 1].file);
    }
    ambReady = want > 0 && ambFile && ambRing;
  }
  if (want <= 0 || !ambFile || !ambRing || g_uploadActive) return;
  uint8_t chunk[256];
  int emptyReads = 0;
  while (AMB_RING - (wr - ambRd.load(std::memory_order_acquire)) >= 2 * sizeof(chunk) + 4) {
    int n = ambFile.read(chunk, sizeof(chunk));
    if (n <= 0) {
      // Empty/corrupt bed (e.g. a failed upload): bail out instead of
      // spinning forever in here.
      if (ambFile.size() == 0 || ++emptyReads > 2) {
        Serial.printf("[mix] bed unreadable (%u bytes) — disabled\n", (unsigned)ambFile.size());
        ambFile.close();
        ambReady = false;
        return;
      }
      ambFile.seek(0); imaPred = 0; imaIdx = 0; continue;
    }
    emptyReads = 0;
    for (int i = 0; i < n; i++) {
      ambRing[wr++ & (AMB_RING - 1)] = imaDecodeNibble(chunk[i] & 0x0F);
      ambRing[wr++ & (AMB_RING - 1)] = imaDecodeNibble(chunk[i] >> 4);
    }
    ambWr.store(wr, std::memory_order_release);     // samples first, then the count
  }
}

// Library hook: every decoded frame passes through here BEFORE volume/EQ.
// 1) slow AGC levels out station loudness differences; 2) the ambience bed
// is resampled 16k → stream rate and added, so radio plays "in" a place.
// ⚠ SAMPLE SCALE: m_outBuff goes to I2S as 32-BIT frames — samples here are
// full int32 scale (int16 << 16), NOT 16-bit. A 16-bit clamp here silences
// the device at -66dB (hard-won lesson).
#define PCM_FS        2147000000.0f          // ~int32 full scale, clamp ceiling
#define AGC_TARGET    (5000.0f * 65536.0f)   // mean-abs target (≈ -16dB-ish)
// Gate low enough that genuinely quiet stations (Kampala!) still get lifted,
// but true dead air stays untouched. Max gain 3.5x reaches the whisperers.
#define AGC_GATE      (180.0f  * 65536.0f)   // below this: hold gain (silence)
#define BED_SCALE     65536.0f               // bed PCM int16 → 32-bit scale

// ── Top-of-knob loudness boost ───────────────────────────
// The knob is 0..21 and the screen shows volumeLevel*100/21, so the top three
// detents read 90 / 95 / 100. These make that top punch above its label: 90 is
// secretly 91, 95 is secretly 100, 100 is secretly 110. By 21/21 the library
// sits at unity, so the extra can only be digital gain — and this hook is
// pre-volume, so it rides the knob and the tone preset like everything else.
// Factors are simply secret/shown: 91/90, 100/95, 110/100.
// Only the detents that still HAVE headroom get lifted. At 21/21 the library
// sits at unity — there is nothing left to give, and asking for 110% there
// does not make it louder, it just reshapes the peaks. A knee that bends per
// sample is a waveshaper, not a limiter: it manufactures harmonics, and at
// full volume that is exactly what it sounded like. 19 and 20 are still
// attenuated by the library, so their lift lands in real headroom and stays
// clean. Max volume is now bit-exact untouched again.
#define VOL_BOOST_FROM 19                    // first boosted detent (shows 90)
static const float VOL_BOOST[] = {1.011f, 1.053f, 1.000f};

static void volBoostApply(int32_t* buf, int16_t frames) {
  int idx = volumeLevel - VOL_BOOST_FROM;
  if (idx < 0) return;                       // below 90%: untouched, bit-exact
  if (idx > 2) idx = 2;
  const float g = VOL_BOOST[idx];
  if (g <= 1.0f) return;                     // full volume: hands off entirely
  for (int i = 0; i < 2 * frames; i++)
    buf[i] = (int32_t)constrain((float)buf[i] * g, -PCM_FS, PCM_FS);
}

// The bed: resampled 16k → stream rate and added on top of whatever is in buf.
// Only with outMux in hand.
static float ambPos = 0, ambLevel = 0;

static void mixBed(int32_t* buf, int16_t frames, uint32_t rate) {
  int am = activeMixIdx();
  float target = (am > 0 && ambRing) ? (radioOff ? BED_SOLO_LEVEL : MIXES[am - 1].level) : 0.0f;
  if (target <= 0.001f && ambLevel <= 0.001f) return;
  float lk = 1.0f / (rate * (ambLevel < target ? 0.7f : 1.5f));   // ease, s
  float leave = 1.0f / (rate * 0.1f);                         // old bed: gone in ~40 ms
  float step = 16000.0f / rate;
  uint32_t rd   = ambRd.load(std::memory_order_relaxed);
  uint32_t skip = ambSkip.load(std::memory_order_acquire);    // new bed starts here
  uint32_t wr   = ambWr.load(std::memory_order_acquire);
  bool leaving = (int32_t)(skip - rd) > 0;                    // still in the old bed
  for (int i = 0; i < frames; i++) {
    if (leaving) {
      ambLevel -= leave;
      if (ambLevel <= 0 || (int32_t)(skip - rd) <= 2) {       // silent: jump
        ambLevel = 0; ambPos = 0; rd = skip; leaving = false;
      }
    } else if (wr - rd > 2) {
      ambLevel += (target - ambLevel) * lk;                   // per-frame ease
    } else {
      ambLevel = 0;                                           // not read yet: ease in after
    }
    float s = 0;
    if (wr - rd > 2) {
      int16_t a = ambRing[rd & (AMB_RING - 1)];
      int16_t b = ambRing[(rd + 1) & (AMB_RING - 1)];
      s = (a + (b - a) * ambPos) * ambLevel * BED_SCALE;
      ambPos += step;
      while (ambPos >= 1.0f) { ambPos -= 1.0f; rd++; }
    }
    buf[i * 2]     = (int32_t)constrain((float)buf[i * 2]     + s, -PCM_FS, PCM_FS);
    buf[i * 2 + 1] = (int32_t)constrain((float)buf[i * 2 + 1] + s, -PCM_FS, PCM_FS);
  }
  ambRd.store(rd, std::memory_order_release);
}

// The radio's entrance: 0 → 1, squared so it eases in. At 1 it's out of the way
// and the samples pass untouched.
static float radioFade = 1.0f, radioFadeStep = 0.0f;

static void radioFadeIn(int32_t* buf, int16_t frames) {
  for (int i = 0; i < frames && radioFade < 1.0f; i++) {
    float g = radioFade * radioFade;
    buf[i * 2]     = (int32_t)(buf[i * 2]     * g);
    buf[i * 2 + 1] = (int32_t)(buf[i * 2 + 1] * g);
    radioFade += radioFadeStep;
  }
}

static void fadeOut(int32_t* buf, int16_t frames) {           // over this one frame
  for (int i = 0; i < frames; i++) {
    float g = (float)(frames - 1 - i) / frames;
    buf[i * 2]     = (int32_t)(buf[i * 2]     * g);
    buf[i * 2 + 1] = (int32_t)(buf[i * 2 + 1] * g);
  }
}

static void radioEnter(uint32_t fadeMs, uint32_t rate) {
  radioFade     = 0.0f;
  radioFadeStep = 1000.0f / (fadeMs * (float)rate);
}

// Park the decoder on this radio frame until enough of the stream is banked.
// It keeps the frame and lets go of the speaker; the bed task takes over while
// the pump task fills the buffer nobody empties. Returns false if the station
// is being closed. Runs INSIDE the library's hook, so this is the decoder task,
// with a 3.5 KB stack: nothing heavy in here, and no Serial.printf.
static bool holdRadio(uint32_t rate, uint32_t bytesPerSec) {
  const bool bed = ambReady;
  uint32_t gate = g_radioGateMs;
  g_holding = true;
  xSemaphoreGive(outMux);
  while (!audioStopping(audio) &&
         cushion.keepHolding(audioBankedBytes(audio), bytesPerSec, millis(),
                             bed && g_radioGateMs ? (int32_t)(g_radioGateMs - millis()) : 0))
    vTaskDelay(5);
  xSemaphoreTake(outMux, portMAX_DELAY);
  g_lastFrameMs = millis() | 1;          // we waited on purpose: that's no stall
  g_holding  = false;
  g_bedAlone = false;
  if (audioStopping(audio)) return false;
  if (g_radioGateMs == gate) g_radioGateMs = 0;                  // entrance made
  radioEnter(!bed ? 150 : gate ? 2500 : 400, rate);              // theatre only at the start
  return true;
}

// The hook proper: the decoder has a frame of radio.
void audio_process_raw_samples(int32_t* buf, int16_t frames) {
  if (frames <= 0) return;
  uint32_t rate = audio.getSampleRate();
  if (rate < 8000) rate = 44100;

  xSemaphoreTake(outMux, portMAX_DELAY);   // waits for one bed chunk at most
  const bool comingBack = g_bedAlone;      // the bed had to step in for us
  g_bedAlone = false;
  if (!g_lastFrameMs) g_radioExit = EXIT_NONE;   // first of a new station: it's staying
  const bool hangingUp = g_radioExit == EXIT_FADE;   // the pump waits for this frame
  uint32_t nowMs = millis();
  g_lastOutMs   = nowMs;
  g_lastFrameMs = nowMs | 1;             // never 0: that means "nothing yet"

  // ---- stream cushion: play on, fade out, or wait for more buffer ----
  uint32_t bytesPerSec = audio.getBitRate() / 8;
  if (!bytesPerSec) bytesPerSec = 16000;                      // no header, first frame
  RadioCushion::Action act = cushion.onFrame(audioBankedBytes(audio), bytesPerSec, nowMs, ambReady);
  bool gone = g_radioExit == EXIT_GONE;
  if (act == RadioCushion::HOLD) gone |= !holdRadio(rate, bytesPerSec);
  else if (comingBack) radioEnter(150, rate);

  // ---- AGC ---- (before the fades: it should learn the station's level, not
  // the fade's, or every entrance ends in an overshoot)
  if (g_agcReset) { g_agcReset = false; agcEnv = 0; agcGain = 1.0f; }
  if (agcOn) {
    float acc = 0;
    for (int i = 0; i < frames; i++) acc += fabsf((float)buf[i * 2]);
    float blockAbs = acc / frames;
    float aTau = blockAbs > agcEnv ? 2.0f : 6.0f;            // s, attack/release
    float k = (float)frames / (rate * aTau);
    agcEnv += (blockAbs - agcEnv) * min(k, 1.0f);
    if (agcEnv > AGC_GATE) {
      float want = constrain(AGC_TARGET / agcEnv, 0.4f, 3.5f);
      float slew = (float)frames / rate * 0.35f;              // ~3dB/s max
      agcGain += constrain(want - agcGain, -slew, slew);
    }
    for (int i = 0; i < 2 * frames; i++) {
      float v = (float)buf[i] * agcGain;
      buf[i] = (int32_t)constrain(v, -PCM_FS, PCM_FS);
    }
  }

  radioFadeIn(buf, frames);
  if (gone) {
    memset(buf, 0, frames * 2 * sizeof(int32_t));
  } else if (hangingUp) {
    fadeOut(buf, frames);
    g_radioExit = EXIT_GONE;
  } else if (act == RadioCushion::FADE_OUT) {
    fadeOut(buf, frames);
  }
  if (g_placeOn || !(gone || hangingUp)) {
    mixBed(buf, frames, rate);
  } else if (ambLevel > 0) {                 // a deliberate stop: the place goes too
    mixBed(buf, frames, rate);
    fadeOut(buf, frames);
    ambLevel = 0;                            // and eases in again next time
  }

  // Last stage: radio + bed together, so the knob lifts the whole mix.
  volBoostApply(buf, frames);
  g_lastOutMs = millis();
  xSemaphoreGive(outMux);
}

// After EQ and volume, right before the DMA: write it all in one go ourselves
// (audioWriteAll explains why) and tell the library there's nothing left to do.
void audio_process_i2s(int32_t* buf, int16_t frames, bool* continueI2S) {
  audioWriteAll(audio, buf, frames);
  g_lastOutMs = millis();
  *continueI2S = false;
}

// ── Bed task (core 1) ────────────────────────────────────
// The place never goes silent. The radio's frames carry the bed along (above),
// but there aren't any while a station connects, buffers, reconnects or is
// down, or with the radio off. Then this task plays the bed by itself, through
// the same volume and tone. It also keeps the bed ring filled from flash.
#define BED_CHUNK     256                    // frames, one DMA buffer
#define DMA_CHUNKS    32                     // so the DMA holds 8192 frames
#define BED_STEPS_IN  6400                   // frames since the radio's last write

static int32_t bedChunk[BED_CHUNK * 2];      // for whoever holds outMux

static bool bedsTurn(uint32_t rate) {
  if (!g_placeOn) return false;
  if (g_holding) return true;                // the decoder asked us to
  // The decoder left the DMA full when it last wrote. Step in before that runs
  // out, but not sooner: a frame that is merely late must not get bed in between.
  return millis() - g_lastOutMs > BED_STEPS_IN * 1000UL / rate;
}

static void renderBed(uint32_t rate) {
  memset(bedChunk, 0, sizeof(bedChunk));
  mixBed(bedChunk, BED_CHUNK, rate);
  volBoostApply(bedChunk, BED_CHUNK);
  audioShapeOwn(audio, bedChunk, BED_CHUNK);
}

static void slopeBed(bool up) {              // in or out over this one chunk
  for (int i = 0; i < BED_CHUNK; i++) {
    float g = (float)(up ? i : BED_CHUNK - 1 - i) / BED_CHUNK;
    bedChunk[i * 2] = bedChunk[i * 2 + 1] = (int32_t)(bedChunk[i * 2] * g);
  }
}

// A station with another sample rate: the I2S has to stop for a moment, while
// the bed is playing. In the decoder task, before that station's first frame
// (see i2s_clock.h). End the bed properly and let the DMA play it out...
static void clockStopping(uint32_t oldRate) {
  g_reclocking = true;
  xSemaphoreTake(outMux, portMAX_DELAY);     // given back in clockStarting()
  if (!g_bedAlone) return;
  renderBed(oldRate);
  slopeBed(false);
  audioWriteOwn(audio, bedChunk, BED_CHUNK);
  uint32_t t0 = millis(), dryMs = (DMA_CHUNKS + 1) * BED_CHUNK * 1000UL / oldRate + 2;
  // If the station is being closed already, somebody is waiting for us in
  // stopSong(), and 3.4.5 and 3.4.6 don't wait longer than 300 ms.
  while (millis() - t0 < dryMs && !(millis() - t0 > 200 && audioStopping(audio))) vTaskDelay(2);
}

// ...and start again with the DMA already full, or there'd be 190 ms of nothing
// before the first new sample comes around.
static void clockStarting(i2s_chan_handle_t channel, uint32_t newRate) {
  for (int i = 0; g_bedAlone && i < DMA_CHUNKS; i++) {
    renderBed(newRate);
    if (i == 0) slopeBed(true);
    size_t loaded = 0;
    if (i2s_channel_preload_data(channel, bedChunk, sizeof(bedChunk), &loaded) != ESP_OK ||
        loaded < sizeof(bedChunk)) break;
  }
  g_lastOutMs = millis();
  xSemaphoreGive(outMux);
  g_reclocking = false;
}

void bedTask(void*) {
  for (;;) {
    ambService();
    uint32_t rate = audio.getSampleRate();   // what the I2S runs at now
    if (rate < 8000) rate = 44100;
    bool ending = !g_placeOn && !audio.isRunning() && ambLevel > 0;   // just stopped
    if (!ending && !bedsTurn(rate)) { vTaskDelay(10); continue; }
    xSemaphoreTake(outMux, portMAX_DELAY);
    if (ending) {
      if (ambLevel > 0) {                    // the hook may have done it by now
        renderBed(rate);
        slopeBed(false);
        audioWriteOwn(audio, bedChunk, BED_CHUNK);
      }
      ambLevel = 0;                          // next time it eases in again
      g_bedAlone = false;
    } else if (bedsTurn(rate)) {             // or did the decoder just get back?
      g_bedAlone = true;
      renderBed(rate);
      audioWriteOwn(audio, bedChunk, BED_CHUNK);
    }
    xSemaphoreGive(outMux);
    vTaskDelay(1);
  }
}

// ── Audio pump task (core 1, away from WiFi) ─────────────
// audio.loop() only moves bytes: socket → 655KB input buffer. The decoding is
// done by a second task the library starts itself (priority 2, also on core 1,
// see setAudioTaskCore in setup()). All connecttohost() calls happen here so
// they never race audio.loop(). stopSong() waits for the decoder to let go of
// its frame; a parked one (holdRadio) notices that within a frame.
volatile uint32_t audioTaskTicks = 0;

// Hang up on the current station, but let the decoder fade it out over one
// frame first: a cut in the middle of a wave is a click.
static void radioStop() {
  while (g_reclocking) vTaskDelay(2);   // a fifth of a second; let the bed's fade finish
  if (audio.isRunning() && g_lastFrameMs && !g_holding) {
    g_radioExit = EXIT_FADE;
    for (int i = 0; i < 60 && g_radioExit == EXIT_FADE; i++) vTaskDelay(2);
  }
  audio.stopSong();
  g_radioExit = EXIT_NONE;
}

void audioTask(void*) {
  Serial.println("[audioTask] started");
  for (;;) {
    if (g_stopRequest) {
      g_stopRequest = false;
      g_streamWanted = false;     // on purpose: nobody should revive this one
      g_placeOn = false;
      radioStop();
    }
    if (g_connectRequest) {
      g_connectFailed = false;
      g_placeOn = true;           // the bed covers until the new station sounds
      radioStop();
      if (!g_connectRequest) continue;   // changed their mind meanwhile
      g_streamWanted = true;
      g_lastFrameMs  = 0;
      cushion.arm();              // the first frame waits for its cushion
      // Cleared only now: until here the OLD stream still looks alive, and
      // validateStream() would take it for the new one. The index is read
      // after, so a request that came in meanwhile is served right away.
      g_connectRequest = false;
      if (!audio.connecttohost(STATIONS[currentStation].url)) {
        g_connectFailed = true;   // loop() hops to the next station quickly
      }
    }
    if (g_placeRequest) {
      g_placeRequest = false;
      g_connectFailed = false;
      g_streamWanted = false;
      g_placeOn = true;
      radioStop();
    }
    // WiFi gone while the bed covers for the radio: leave the library alone.
    // There's nothing to read, and after 10 s it would only try to reconnect
    // and fail. loop() reconnects once there's a link.
    if (!(g_holding && WiFi.status() != WL_CONNECTED)) audio.loop();
    if (g_lastFrameMs) audioLowerFloor(audio);   // it's playing: use all of the buffer
    audioTaskTicks++;
    // vTaskDelay(1) so the priority-1 Arduino loopTask on this core still
    // gets time to poll inputs and render.
    vTaskDelay(1);
  }
}

static const char* audioEventName(Audio::event_t e) {
  switch (e) {
    case Audio::evt_info:        return "info";
    case Audio::evt_eof:         return "eof";
    case Audio::evt_name:        return "station";
    case Audio::evt_streamtitle: return "title";
    case Audio::evt_bitrate:     return "bitrate";
    case Audio::evt_lasthost:    return "lasthost";
    default:                     return "?";
  }
}

void registerAudioCallbacks() {
  Audio::audio_info_callback = [](Audio::msg_t i) {
    if (i.e == Audio::evt_eof) g_streamEof = true;
    if (i.e == Audio::evt_streamtitle) {
      const char* t = i.msg ? i.msg : (i.s ? i.s : "");
      portENTER_CRITICAL(&titleMux);
      strncpy(g_streamTitle, t, sizeof(g_streamTitle) - 1);
      g_streamTitle[sizeof(g_streamTitle) - 1] = '\0';
      portEXIT_CRITICAL(&titleMux);
    }
    Serial.printf("[%s] %s\n", audioEventName(i.e), i.msg ? i.msg : (i.s ? i.s : ""));
  };
}

// ── WiFi portal + QR + saved-networks store (tPod) ───────
// Card and code drawn together: only the generated handle knows the real
// module count (version 1 = 21, 2 = 25, 3 = 29). Sizing the card from the
// version-3 maximum left short URLs hugging the top-left of an oversized
// card. Right-anchored, vertically centred; sets g_qrX0 for the caller's
// text column.
static void qrDisplayCb(esp_qrcode_handle_t handle) {
  int n = esp_qrcode_get_size(handle);
  g_qrScale = (SH - 2 * g_qrMargin - 12) / n;
  int qrPx = n * g_qrScale;
  g_qrX0 = SW - qrPx - 21;
  g_qrY0 = (SH - qrPx) / 2;
  spr.fillSmoothRoundRect(g_qrX0 - g_qrMargin, g_qrY0 - g_qrMargin,
                          qrPx + 2 * g_qrMargin, qrPx + 2 * g_qrMargin, 7, TFT_WHITE);
  for (int y = 0; y < n; y++) {
    for (int x = 0; x < n; x++) {
      if (esp_qrcode_get_module(handle, x, y)) {
        spr.fillRect(g_qrX0 + x * g_qrScale, g_qrY0 + y * g_qrScale,
                     g_qrScale, g_qrScale, TFT_BLACK);
      }
    }
  }
}

// (First-run setup now lives on the hub screen — drawWifiHub's SETUP tab.)

// We keep every (ssid, psk) the user has ever joined, not just the last one.
// Namespace kept from tPod so networks saved on that build survive the merge.
static Preferences wifiPrefs;
static const char* WIFI_NS = "tpod-wifi";
static const char* WIFI_KEY_COUNT = "n";

struct WifiCred { String ssid; String psk; };

static String wifiSsidKey(int i) { return String("s") + i; }
static String wifiPskKey (int i) { return String("p") + i; }

std::vector<WifiCred> loadSavedNetworks() {
  std::vector<WifiCred> out;
  wifiPrefs.begin(WIFI_NS, true);
  int n = wifiPrefs.getInt(WIFI_KEY_COUNT, 0);
  for (int i = 0; i < n; i++) {
    String ssid = wifiPrefs.getString(wifiSsidKey(i).c_str(), "");
    String psk  = wifiPrefs.getString(wifiPskKey(i).c_str(),  "");
    if (ssid.length()) out.push_back({ssid, psk});
  }
  wifiPrefs.end();
  g_savedNetCount = (int)out.size();   // keep the UI's cached count honest
  portENTER_CRITICAL(&scanMux);        // + names for the hub's SEARCH ticker
  for (int i = 0; i < 8; i++) {
    if (i < (int)out.size()) {
      strncpy(g_savedSsids[i], out[i].ssid.c_str(), 32);
      g_savedSsids[i][32] = '\0';
    } else g_savedSsids[i][0] = '\0';
  }
  portEXIT_CRITICAL(&scanMux);
  return out;
}

void rememberNetwork(const String& ssid, const String& psk) {
  if (!ssid.length()) return;
  auto creds = loadSavedNetworks();
  for (auto& c : creds) {
    if (c.ssid == ssid) {
      if (c.psk == psk) return;   // already stored
      c.psk = psk;                // updated password — rewrite the list
      wifiPrefs.begin(WIFI_NS, false);
      for (size_t i = 0; i < creds.size(); i++) {
        wifiPrefs.putString(wifiSsidKey(i).c_str(), creds[i].ssid);
        wifiPrefs.putString(wifiPskKey(i).c_str(),  creds[i].psk);
      }
      wifiPrefs.putInt(WIFI_KEY_COUNT, (int)creds.size());
      wifiPrefs.end();
      return;
    }
  }
  creds.push_back({ssid, psk});
  wifiPrefs.begin(WIFI_NS, false);
  int idx = (int)creds.size() - 1;
  wifiPrefs.putString(wifiSsidKey(idx).c_str(), ssid);
  wifiPrefs.putString(wifiPskKey(idx).c_str(),  psk);
  wifiPrefs.putInt(WIFI_KEY_COUNT, (int)creds.size());
  wifiPrefs.end();
  loadSavedNetworks();                 // refreshes the names the hub shows
  Serial.printf("[wifi] remembered SSID='%s' (total=%u)\n",
                ssid.c_str(), (unsigned)creds.size());
}

void wipeSavedNetworks() {
  wifiPrefs.begin(WIFI_NS, false);
  wifiPrefs.clear();
  wifiPrefs.end();
  g_savedNetCount = 0;
  Serial.println("[wifi] cleared saved networks store");
}

// Animated boot splash: wire globe + GLOBO, optional status line, and a live
// gradient so it never looks frozen while WiFi connects.
// A real spinning globe: orthographic wireframe sphere, Earth-like 20° axial
// tilt, meridians sweeping as it rotates (~5.5s/rev), latitude arcs steady.
// Theme-aware: gradient + white in FLOW, flat field + ink in POSTER. The
// wordmark and globe fade up over the first 700ms — nothing pops.
static uint32_t g_splashStartMs = 0;

void drawSplashFrame(const char* status) {
  if (!g_splashStartMs) g_splashStartMs = millis();
  const PosterCombo& c = POSTER_COMBOS[posterIdx];
  uint16_t ink = TFT_WHITE, small = TFT_WHITE;
  if (theme == THEME_POSTER) {
    renderPosterBg();
    ink   = spr.color565(c.ink[0], c.ink[1], c.ink[2]);
    small = fieldContrast(c.bg, c.ink2) > fieldContrast(c.bg, c.ink)
              ? spr.color565(c.ink2[0], c.ink2[1], c.ink2[2]) : ink;
  } else renderGradient();
  uint32_t age = millis() - g_splashStartMs;
  uint8_t  in  = age >= 700 ? 255 : (uint8_t)(age * 255 / 700);

  const float gx = SW / 2.0f, gy = 58.0f, r = 32.0f;
  const float tilt = 20.0f * (float)M_PI / 180.0f;
  const float ct = cosf(tilt), st = sinf(tilt);
  float th = millis() * 0.00115f;                       // spin: ~5.5s per rev

  // Project (λ latitude-longitude on unit sphere) → screen; z' decides front.
  auto project = [&](float lon, float lat, float& px, float& py, bool& front) {
    float cl = cosf(lat);
    float x = cl * sinf(lon + th);
    float z = cl * cosf(lon + th);
    float y = sinf(lat);
    float y2 = y * ct - z * st;                         // axial tilt
    float z2 = y * st + z * ct;
    px = gx + r * x;
    py = gy - r * y2;
    front = z2 > 0.02f;
  };
  auto arc = [&](float lon0, float lat0, float lon1, float lat1) {
    float ax, ay, bx, by; bool af, bf;
    project(lon0, lat0, ax, ay, af);
    project(lon1, lat1, bx, by, bf);
    if (af && bf) spr.drawWideLine(ax, ay, bx, by, 1.4f, ink);
  };

  // 8 half-meridians (full sphere coverage) sweep past; 3 parallels hold form.
  for (int m = 0; m < 8; m++) {
    float lon = m * (float)M_PI / 4.0f;
    for (int s = 0; s < 20; s++) {
      float a = -(float)M_PI / 2 + (float)M_PI * s / 20.0f;
      float b = -(float)M_PI / 2 + (float)M_PI * (s + 1) / 20.0f;
      arc(lon, a, lon, b);
    }
  }
  for (int p = -1; p <= 1; p++) {
    float lat = p * (float)M_PI / 4.0f;
    for (int s = 0; s < 28; s++) {
      float a = 2 * (float)M_PI * s / 28.0f;
      float b = 2 * (float)M_PI * (s + 1) / 28.0f;
      arc(a, lat, b, lat);
    }
  }
  // The limb on top, a pixel and a half wide. (The library's smooth circle can only
  // blend into a color you name, and this one lies on grain or a gradient.)
  uint16_t* fb = (uint16_t*)spr.getPointer();
  const int lr = (ink >> 8) & 0xF8, lg = (ink >> 3) & 0xFC, lb = (ink << 3) & 0xF8;
  for (int y = (int)(gy - r) - 2; y <= (int)(gy + r) + 2; y++)
    for (int x = (int)(gx - r) - 2; x <= (int)(gx + r) + 2; x++) {
      float off = fabsf(sqrtf((x - gx) * (x - gx) + (y - gy) * (y - gy)) - r);
      if (off < 1.25f) inkOver(fb[y * SW + x], lr, lg, lb, (int)(255 * min(1.0f, 1.25f - off)));
    }

  drawText("GLOBO", UI_BIG, SW / 2, 116, in, ink, 0);
  drawBusy(status, UI_BODY, SW / 2, 146, in, small);

  // Screenshot support during splash (renderFrame's copy isn't running yet).
  if (g_shotRequest) {
    if (!g_shotBuf) g_shotBuf = (uint16_t*)heap_caps_malloc(SW * SH * 2, MALLOC_CAP_SPIRAM);
    if (g_shotBuf) memcpy(g_shotBuf, spr.getPointer(), SW * SH * 2);
    g_shotRequest = false;
    g_shotReady = g_shotBuf != nullptr;
  }
  spr.pushSprite(0, 0);
}

void splashTick(const char* label) {
  updateBlobs(1.6f);
  drawSplashFrame(label);
  stepBacklight();               // there's no UI task yet to fade it in
}

static bool tryConnect(const String& ssid, const String& psk, uint32_t timeoutMs) {
  Serial.printf("[wifi] trying SSID='%s'\n", ssid.c_str());
  WiFi.begin(ssid.c_str(), psk.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < timeoutMs) {
    splashTick("connecting");
    delay(10);
  }
  if (WiFi.status() == WL_CONNECTED) return true;
  WiFi.disconnect(false, false);
  return false;
}

// Boot connect: try remembered networks strongest-first (scan-based — the
// mesh lies to fast-reconnect). No blocking portal anymore: if nothing is
// reachable, setup() raises the hub — soft-AP + captive setup page + the
// watcher searching, all at once (AP_STA) — and the LCD shows SEARCH | SETUP.
// The radio UI stays locked out until a link exists.
void ensureWiFi() {
  // Hold the encoder button at boot >1.2s to wipe saved creds.
  uint32_t holdStart = millis();
  bool wipe = false;
  while (digitalRead(PIN_ENC_SW) == LOW && millis() - holdStart < 1500) {
    if (millis() - holdStart > 1200) { wipe = true; break; }
    delay(50);
  }
  if (wipe) {
    Serial.println("[wifi] encoder held at boot — wiping saved credentials");
    WiFi.disconnect(true, true);   // also erases the core's stored creds
    wipeSavedNetworks();
  }

  // Why a network turned us away. "Wrong password" is worth telling apart from
  // everything else: it's the one thing the person at the setup page can fix.
  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) {
    wwReason = info.wifi_sta_disconnected.reason;
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);

  // Try every remembered network, strongest-first based on a scan.
  WiFi.mode(WIFI_STA);
  // The default joins the FIRST access point that answers to the name, which in
  // a mesh is often not the nearest. Look at all channels, take the strongest.
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  auto saved = loadSavedNetworks();
  if (!saved.empty()) {
    Serial.printf("[wifi] %u remembered network(s); scanning...\n", (unsigned)saved.size());
    // async (splash animates), no hidden, active scan, 150ms/channel instead of
    // the 300ms default — roughly halves the scan, still finds every real AP.
    WiFi.scanNetworks(true, false, false, 150);
    int found;
    while ((found = WiFi.scanComplete()) == WIFI_SCAN_RUNNING) { splashTick("searching"); delay(10); }
    if (found < 0) found = 0;
    std::vector<std::pair<int32_t, int>> ranked;   // (rssi, index into saved)
    for (size_t i = 0; i < saved.size(); i++) {
      int32_t best = INT32_MIN;
      for (int j = 0; j < found; j++) {
        if (WiFi.SSID(j) == saved[i].ssid && WiFi.RSSI(j) > best) best = WiFi.RSSI(j);
      }
      ranked.push_back({best, (int)i});
    }
    std::sort(ranked.begin(), ranked.end(),
              [](const std::pair<int32_t,int>& a, const std::pair<int32_t,int>& b){
                return a.first > b.first;
              });
    WiFi.scanDelete();

    for (auto& r : ranked) {
      if (r.first == INT32_MIN) break;   // remaining ones aren't visible
      const auto& c = saved[r.second];
      if (tryConnect(c.ssid, c.psk, 10000)) {
        Serial.printf("[wifi] connected to '%s', ip=%s rssi=%d mac=%s bssid=%s\n",
                      c.ssid.c_str(), WiFi.localIP().toString().c_str(), WiFi.RSSI(),
                      WiFi.macAddress().c_str(), WiFi.BSSIDstr().c_str());
        return;
      }
    }
    Serial.println("[wifi] no remembered network reachable");
  }

  // Offline. The watcher arms here; setup() raises the hub right after.
  wwState  = WW_WAIT;
  wwNextMs = millis() + 3000;
}

// ── Runtime WiFi watcher (see the state block up top) ────
// Serviced every loop() pass; all waiting is non-blocking so the UI, encoder
// and web remote never notice a scan in flight.
void wifiWatcherRetryNow() {           // the hub's click-to-search
  if (wwState == WW_WAIT) wwNextMs = millis();
}

// Three tasks look at this name, so it lives in a plain buffer behind a lock.
static void joining(const String& ssid, bool picked) {
  portENTER_CRITICAL(&scanMux);
  strncpy(wwJoinName, ssid.c_str(), sizeof(wwJoinName) - 1);
  portEXIT_CRITICAL(&scanMux);
  wwJoinPicked = picked;
  wwReason = 0;
  wwJoin   = JOIN_BUSY;
}

// First successful link of the session may happen here rather than in setup():
// bring up whatever a boot-time connect would have brought up, then resume the
// stream on the SAME station — a reconnect is recovery, not a new identity.
static void onWifiRegained() {
  Serial.printf("[wifi] online: '%s' ip=%s rssi=%d\n", WiFi.SSID().c_str(),
                WiFi.localIP().toString().c_str(), WiFi.RSSI());
  // AP + captive DNS down, pure STA. Unless a phone is still on the setup page:
  // it gets a moment to read that it worked, before its network disappears.
  if (g_hubUp && WiFi.softAPgetStationNum() > 0) hubLeaveAtMs = millis() + 8000;
  else stopWifiHub();
  wwState = WW_ONLINE;
  wwJoin  = JOIN_OK;
  wwForcePending = false;
  // Straight from the setup page: someone is holding this knob for the first time.
  if (wwJoinPicked && !alarmArmed && !prefs.getBool("tips", false)) {
    g_showTips = true;
    g_tipsAtMs = millis();
  }
  rememberNetwork(WiFi.SSID(), WiFi.psk());
  WiFi.setSleep(WIFI_PS_NONE);         // streaming hates modem-sleep (setup())
  if (!g_ntpUp) { configTzTime(TZ_INFO, NTP_SERVER); g_ntpUp = true; }
  if (!g_webUp) {
    webSetup();
    g_webUp = true;
    WiFi.setSleep(WIFI_PS_NONE);       // mDNS init can re-enable PS
  }
  // The hub (or the old network card) graduates to the radio — listening
  // resumes below.
  if (uiMode == MODE_WIFI_HUB || uiMode == MODE_INFO_NET) enterMode(MODE_RADIO);
  // The radio went idle when the link died (validateStream's "no WiFi"
  // branch). If it should be playing, pick the stream back up. A stream
  // that's still nominally running recovers on its own (checkStream), so only
  // the idle case needs a push here. Unless it was stopped on purpose: a sleep
  // timer that ran out must not be undone by a WiFi blip at 3am.
  if (!radioOff && !alarmSilenced && !alarmFadeOut && volumeLevel > 0 &&
      g_streamWanted && !audio.isRunning() && !g_loading) {
    Serial.println("[wifi] resuming the stream");
    retryAttempts = 0;
    resumeStream();
  }
}

void serviceWifiWatcher() {
  uint32_t now = millis();
  if (WiFi.status() == WL_CONNECTED) {
    if (wwState != WW_ONLINE) onWifiRegained();
    if (hubLeaveAtMs && now >= hubLeaveAtMs) { hubLeaveAtMs = 0; stopWifiHub(); }
    return;
  }
  hubLeaveAtMs = 0;
  switch (wwState) {
    case WW_ONLINE:   // the link just dropped
      Serial.println("[wifi] connection lost — watcher armed");
      wwJoin = JOIN_NONE;
      wwState = WW_WAIT;
      wwNextMs = now + WW_DROP_GRACE_MS;
      break;
    case WW_WAIT:
      // A credential fresh from the setup page jumps the queue — join it right
      // now, even with the phone still attached to the AP (a normal router
      // accepts; a paused hotspot fails and falls back into the cycle).
      if (wwForcePending) {
        wwForcePending = false;
        // One we know by heart, picked without retyping its password?
        if (!wwForcePsk.length())
          for (auto& c : loadSavedNetworks()) if (c.ssid == wwForceSsid) wwForcePsk = c.psk;
        Serial.printf("[wifi] watcher: joining '%s' (from setup page)\n", wwForceSsid.c_str());
        joining(wwForceSsid, true);
        WiFi.begin(wwForceSsid.c_str(), wwForcePsk.c_str());
        wwSsid   = wwForceSsid;
        wwJoinT0 = now;
        wwState  = WW_JOINING;
        break;
      }
      if ((int32_t)(now - wwNextMs) < 0) break;
      // While a phone sits on the setup AP the radio belongs to the portal —
      // a scan would hiccup it. The hunt resumes the moment it lets go, which
      // is exactly when a just-configured hotspot comes back on air.
      // Except when the page has nothing to show yet, or asks for a fresh look.
      if (g_hubUp && WiFi.softAPgetStationNum() > 0 && g_scanHitCount > 0 && !g_scanAsked) {
        wwNextMs = now + 1000; break;
      }
      g_scanAsked = false;
      // With the hub up we scan even with nothing saved — the setup page's
      // network list feeds from these results.
      if (g_savedNetCount <= 0 && !g_hubUp) { wwNextMs = now + WW_SCAN_EVERY_MS; break; }
      // Same fast async scan as boot. disconnect() first: the core may still
      // be quietly re-associating, and a scan under that fails or lies.
      WiFi.disconnect(false, false);
      WiFi.scanNetworks(true, false, false, 150);
      wwState = WW_SCANNING;
      break;
    case WW_SCANNING: {
      int found = WiFi.scanComplete();
      if (found == WIFI_SCAN_RUNNING) break;
      String bestSsid, bestPsk;
      int32_t bestRssi = INT32_MIN;
      if (found > 0) {
        auto saved = loadSavedNetworks();
        // Cache what's on the air for the setup page (/api/scan): dedup by
        // SSID keeping the strongest, mark the remembered ones.
        ScanHit tmp[15];
        int keep = 0;
        for (int j = 0; j < found && keep < 15; j++) {
          String s = WiFi.SSID(j);
          if (!s.length()) continue;
          bool dup = false;
          for (int k = 0; k < keep; k++)
            if (s.equals(tmp[k].ssid)) {
              if (WiFi.RSSI(j) > tmp[k].rssi) tmp[k].rssi = (int8_t)WiFi.RSSI(j);
              dup = true; break;
            }
          if (dup) continue;
          strncpy(tmp[keep].ssid, s.c_str(), 32);
          tmp[keep].ssid[32] = '\0';
          tmp[keep].rssi  = (int8_t)constrain(WiFi.RSSI(j), -127, 0);
          tmp[keep].known = false;
          tmp[keep].open  = WiFi.encryptionType(j) == WIFI_AUTH_OPEN;
          for (auto& c : saved)
            if (c.ssid == s) { tmp[keep].known = true; break; }
          keep++;
        }
        portENTER_CRITICAL(&scanMux);
        memcpy((void*)g_scanHits, tmp, sizeof(tmp));
        g_scanHitCount = keep;
        portEXIT_CRITICAL(&scanMux);
        for (auto& c : saved)
          for (int j = 0; j < found; j++)
            if (WiFi.SSID(j) == c.ssid && WiFi.RSSI(j) > bestRssi) {
              bestRssi = WiFi.RSSI(j);
              bestSsid = c.ssid;
              bestPsk  = c.psk;
            }
      }
      WiFi.scanDelete();
      if (bestSsid.length()) {
        Serial.printf("[wifi] watcher: '%s' in range (%ddBm) — joining\n",
                      bestSsid.c_str(), (int)bestRssi);
        if (!wwForcePending) joining(bestSsid, false);
        WiFi.begin(bestSsid.c_str(), bestPsk.c_str());
        wwSsid   = bestSsid;
        wwJoinT0 = now;
        wwState  = WW_JOINING;
      } else {
        wwState  = WW_WAIT;
        wwNextMs = now + WW_SCAN_EVERY_MS;
      }
      break;
    }
    case WW_JOINING: {
      // Someone at the setup page beats whatever we were trying by ourselves.
      if (wwForcePending) {
        WiFi.disconnect(false, false);
        wwState = WW_WAIT;
        break;
      }
      // A refused handshake won't get better by waiting out the clock. (Give it a
      // few seconds, though: a sleepy router can fumble the first one.)
      bool refused = wwReason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
                     wwReason == WIFI_REASON_HANDSHAKE_TIMEOUT ||
                     wwReason == WIFI_REASON_AUTH_FAIL || wwReason == WIFI_REASON_MIC_FAILURE;
      if (now - wwJoinT0 < (refused ? 5000 : WW_JOIN_TIMEOUT_MS)) break;
      Serial.printf("[wifi] watcher: joining '%s' failed (reason %d)\n", wwSsid.c_str(), (int)wwReason);
      wwJoin = refused ? JOIN_PASSWORD
             : wwReason == WIFI_REASON_NO_AP_FOUND ? JOIN_MISSING : JOIN_FAILED;
      // Keep what was typed: a hotspot that's asleep or out of range right now is
      // joined when it shows up. Only a refused password must not take the place
      // of one that worked before.
      if (wwJoinPicked) {
        bool had = false;
        for (auto& c : loadSavedNetworks()) had |= c.ssid == wwForceSsid;
        if (!refused || !had) rememberNetwork(wwForceSsid, wwForcePsk);
      }
      WiFi.disconnect(false, false);
      wwState  = WW_WAIT;
      // Retry sooner than a full period — hotspots often accept on the second
      // knock (the first one only woke them up).
      wwNextMs = now + WW_SCAN_EVERY_MS / 2;
      break;
    }
  }
}

// ── The offline hub itself: AP + captive DNS + setup page ─
// AP_STA is the whole point: the Globo-Setup network stays joinable WHILE
// the watcher scans and joins — configuring and searching are not modes to
// choose between. The setup page is served by the same WebServer as the
// remote ("/" flips by state); DNS hijack makes every hostname land there,
// which is what pops the phone's captive-portal sheet.
void startWifiHub() {
  if (g_hubUp) return;
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(WIFI_AP_NAME);
  g_dns.start(53, "*", WiFi.softAPIP());
  if (!g_webUp) { webSetup(); g_webUp = true; }
  hubTab = g_savedNetCount > 0 ? 0 : 1;   // travellers land on SEARCH, virgins on SETUP
  g_hubUp = true;
  Serial.printf("[wifi] hub up: AP=%s ip=%s\n",
                WIFI_AP_NAME, WiFi.softAPIP().toString().c_str());
}

void stopWifiHub() {
  if (!g_hubUp) return;
  g_dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  g_hubUp = false;
  Serial.println("[wifi] hub down");
}

// ── Web remote: http://globo.local ───────────────────────
// JSON API + a single-page control app (web_page.h). Handlers run in loop()
// context — the same context as the encoder handlers — so device functions
// are reused directly. Anything that changes state also wakes the screen, so
// the device visibly reacts when you drive it from the phone.
#include "web_page.h"

// Minimal JSON string escape: quotes, backslashes, control chars.
String jsonEscape(const char* s) {
  String out;
  out.reserve(strlen(s) + 8);
  for (const char* p = s; *p; p++) {
    char c = *p;
    if (c == '"' || c == '\\') { out += '\\'; out += c; }
    else if ((uint8_t)c < 0x20) { out += ' '; }
    else out += c;
  }
  return out;
}

// Telemetry follows whoever talks to us: every JSON request records its
// client as the heartbeat target (stored as a raw u32 so the cross-task
// write is atomic). No more hardcoded home-Mac IP — dead on the road.
volatile uint32_t g_telemTarget = 0;

void webSendJson(const String& body) {
  g_webHits++;
  g_telemTarget = (uint32_t)server.client().remoteIP();
  server.sendHeader("Cache-Control", "no-store");
  // Keep-alive on a one-client-at-a-time server is how it goes deaf: an idle
  // kept-alive client (curl, a Bonjour prober, a phone) parks in the single
  // slot and orphaned sockets pile up until lwIP is out. Close after every
  // response — reconnect cost on a LAN is nothing.
  server.sendHeader("Connection", "close");
  server.send(200, "application/json", body);
  server.client().stop();
}

void handleApiStatus() {
  char title[sizeof(g_streamTitle)];
  portENTER_CRITICAL(&titleMux);
  memcpy(title, g_streamTitle, sizeof(title));
  portEXIT_CRITICAL(&titleMux);

  const Station& st = STATIONS[currentStation];
  bool usb = onUsbPower();
  int sleepRemain = 0;
  if (sleepAtMs) {
    long ms = (long)(sleepAtMs - millis());
    sleepRemain = ms > 0 ? (int)((ms + 59999) / 60000) : 0;
  }
  String j; j.reserve(512);
  j += "{\"ok\":true,\"playing\":"; j += soundOn() ? "true" : "false";
  j += ",\"loading\":"; j += g_loading ? "true" : "false";
  j += ",\"stopped\":"; j += resting() || volumeLevel == 0 ? "true" : "false";
  j += ",\"station\":{\"i\":"; j += currentStation;
  j += ",\"name\":\""; j += jsonEscape(st.name);
  j += "\",\"country\":\""; j += jsonEscape(st.country);
  j += "\",\"city\":\""; j += jsonEscape(st.city);
  j += "\"},\"title\":\""; j += jsonEscape(title);
  j += "\",\"volume\":"; j += volumeLevel;
  j += ",\"volumeMax\":21";
  const PosterCombo& sc = POSTER_COMBOS[posterIdx];   // web mirrors the combo
  j += ",\"combo\":{\"bg\":[";  j += sc.bg[0];  j += ','; j += sc.bg[1];  j += ','; j += sc.bg[2];
  j += "],\"ink\":[";           j += sc.ink[0]; j += ','; j += sc.ink[1]; j += ','; j += sc.ink[2];
  j += "],\"ink2\":[";          j += sc.ink2[0];j += ','; j += sc.ink2[1];j += ','; j += sc.ink2[2];
  j += "]}";
  j += ",\"eqName\":\""; j += "Dusk";
  j += "\",\"loudness\":"; j += loudnessComp ? "true" : "false";
  j += ",\"theme\":"; j += theme;
  j += ",\"themeName\":\"Poster";
  j += "\",\"radioOff\":"; j += radioOff ? "true" : "false";
  j += ",\"scapeName\":\""; j += radioOff && mixAutoSel > 0 ? MIXES[mixAutoSel - 1].name : "";
  j += "\",\"mix\":"; j += mixAutoSel;
  j += ",\"mixName\":\"";
  j += mixAutoSel > 0 ? MIXES[mixAutoSel - 1].name : "none";
  j += "\",\"agc\":"; j += agcOn ? "true" : "false";
  j += ",\"vu\":"; j += (int)audio.getVUlevel();   // post-hook loudness proof
  j += ",\"alarm\":{\"h\":"; j += alarmHour;
  j += ",\"m\":"; j += alarmMinute;
  j += ",\"armed\":"; j += alarmArmed ? "true" : "false";
  j += ",\"vol\":"; j += alarmWakeVol;
  long until = alarmArmed ? secondsUntilAlarm() : -1;      // -1: off, or no clock yet
  j += ",\"inMin\":"; j += until < 0 ? -1L : (until + 59) / 60;
  j += "},\"sleep\":{\"active\":"; j += sleepAtMs ? "true" : "false";
  j += ",\"remainMin\":"; j += sleepRemain;
  j += "},\"battery\":{\"pct\":"; j += g_batPct;
  j += ",\"usb\":"; j += usb ? "true" : "false";
  j += ",\"mv\":"; j += (int)g_batMvEma;          // diagnosis: raw rail/cell EMA
  j += ",\"charging\":"; j += g_batCharging ? "true" : "false";
  // Stream health: TCP window (22976 = tcp_window.c active, 5760 = the linker
  // flags are missing), playable buffer, dry spells / reconnects since boot,
  // and the decoder task's least free stack ever.
  uint32_t bps = audio.getBitRate() / 8;
  j += "},\"net\":{\"wnd\":"; j += g_tcpStreamWnd;
  j += ",\"bufMs\":"; j += bps ? RadioCushion::bankedMs(audioBankedBytes(audio), bps) : 0;
  j += ",\"holding\":"; j += g_holding ? "true" : "false";
  j += ",\"bedAlone\":"; j += g_bedAlone ? "true" : "false";
  j += ",\"rebuf\":"; j += (uint32_t)cushion.rebuffers;
  j += ",\"recover\":"; j += g_recoveries;
  j += ",\"clock\":["; j += i2sClockChanges; j += ','; j += i2sClockKept; j += "]";
  j += ",\"stack\":"; j += audio.getHighWatermark();
  j += ",\"bedStack\":"; j += bedTaskHandle ? uxTaskGetStackHighWaterMark(bedTaskHandle) : 0;
  j += "},\"rssi\":"; j += WiFi.RSSI();
  j += "}";
  webSendJson(j);
}

void handleApiStations() {
  // The list is constant — build once, reuse forever.
  static String cached;
  if (cached.length() == 0) {
    cached.reserve(STATION_COUNT * 64);
    cached = "{\"ok\":true,\"stations\":[";
    for (int i = 0; i < STATION_COUNT; i++) {
      if (i) cached += ',';
      cached += "{\"name\":\"";    cached += jsonEscape(STATIONS[i].name);
      cached += "\",\"country\":\""; cached += jsonEscape(STATIONS[i].country);
      cached += "\",\"city\":\"";  cached += jsonEscape(STATIONS[i].city);
      cached += "\"}";
    }
    cached += "]}";
  }
  webSendJson(cached);
}

void handleApiVolume() {
  if (!server.hasArg("v")) { webSendJson("{\"ok\":false}"); return; }
  int v = constrain(server.arg("v").toInt(), 0L, 21L);
  wakeScreen();
  if (alarmArmed) {                // nothing's playing: this is how loud it wakes you
    changeWakeVolume(v - alarmWakeVol);
    webSendJson(String("{\"ok\":true,\"wakeVolume\":") + alarmWakeVol + "}");
    return;
  }
  int from = alarmFading ? alarmLevelNow() : volumeLevel;
  changeVolume(v - from);          // reuses stop-at-0/restart, tone, overlay, save
  webSendJson(String("{\"ok\":true,\"volume\":") + volumeLevel + "}");
}

// Pause and play, from the phone. Stopping is what the sleep timer does; playing
// goes on with the same station.
void handleApiPlay() {
  if (alarmArmed) { webSendJson("{\"ok\":false,\"reason\":\"alarm armed\"}"); return; }
  wakeScreen();
  if (server.arg("on").toInt() == 0) {
    sleepAtMs = 0;
    sleepFading = alarmFading = false;
    requestStop();
  } else {
    if (volumeLevel == 0) changeVolume(8);     // from muted: something you can hear
    else if (resting())   resumeListening();
  }
  webSendJson("{\"ok\":true}");
}

void handleApiStation() {
  if (alarmSilenced) { webSendJson("{\"ok\":false,\"reason\":\"alarm armed\"}"); return; }
  wakeScreen();
  if (server.hasArg("shuffle")) {
    retryAttempts = 0;
    shuffleStation();
  } else if (server.hasArg("i")) {
    int i = server.arg("i").toInt();
    if (i < 0 || i >= STATION_COUNT) { webSendJson("{\"ok\":false}"); return; }
    retryAttempts = 0;
    requestStation(i);
  } else { webSendJson("{\"ok\":false}"); return; }
  webSendJson(String("{\"ok\":true,\"station\":") + currentStation + "}");
}

void handleApiAlarm() {
  wakeScreen();
  if (server.hasArg("h")) alarmHour   = constrain((int)server.arg("h").toInt(), 0, 23);
  if (server.hasArg("m")) alarmMinute = constrain((int)server.arg("m").toInt(), 0, 59);
  saveAlarm();
  lastAlarmChange = millis();
  if (server.hasArg("armed")) {
    bool want = server.arg("armed").toInt() != 0;
    if (want && !alarmArmed)      armAlarm();
    else if (!want && alarmArmed) disarmAlarm();
  }
  webSendJson(String("{\"ok\":true,\"h\":") + alarmHour + ",\"m\":" + alarmMinute +
              ",\"armed\":" + (alarmArmed ? "true" : "false") + "}");
}

void handleApiSleep() {
  int m = server.hasArg("min") ? (int)server.arg("min").toInt() : -1;
  if (m == 0) {                       // cancel
    if (sleepFading) audio.setVolume((uint8_t)volumeLevel);   // undo the fade
    sleepAtMs = 0;
    sleepFading = false;
  } else if (m > 0 && m <= 480) {
    sleepAtMs = millis() + (uint32_t)m * 60000UL;
    sleepFading = false;
    Serial.printf("[sleep-timer] set: %d min\n", m);
  }
  webSendJson(String("{\"ok\":true,\"active\":") + (sleepAtMs ? "true" : "false") + "}");
}

// The web server gets its own task (core 0, above the UI task) instead of
// riding loop(): serviced from the flat-out loop() task the accept path
// starved and inbound connections timed out — audio (device-initiated
// sockets) never had the problem. Handlers now run cross-core from the
// encoder path; the shared state they touch is ints/volatile bools consumed
// by the audio/loop tasks (the same handshake pattern loop() already uses),
// and NVS writes are internally mutexed — tolerated by design.
void webTask(void*) {
  for (;;) {
    server.handleClient();
    vTaskDelay(pdMS_TO_TICKS(2));
  }
}

// The pages live in flash gzipped, a third of the size. The browser asks "still
// this one?" with the tag it was given, and mostly the answer is a bare yes.
void sendPage(const uint8_t* body, size_t len, const char* type, const char* tag) {
  server.sendHeader("ETag", tag);
  server.sendHeader("Cache-Control", "no-cache");
  server.sendHeader("Connection", "close");
  if (server.header("If-None-Match") == tag) server.send(304);
  else {
    if (body[0] == 0x1F) server.sendHeader("Content-Encoding", "gzip");
    server.send_P(200, type, (PGM_P)body, len);
  }
  server.client().stop();
}

void webSetup() {
  // While the hub is up "/" IS the setup page — a phone that joins the AP and
  // browses anywhere should land on WiFi setup, not on a remote that can't
  // control anything yet.
  static const char* wanted[] = {"If-None-Match"};
  server.collectHeaders(wanted, 1);
  server.on("/",         []() { g_hubUp ? sendPage(SETUP_GZ, sizeof(SETUP_GZ), "text/html", SETUP_TAG)
                                        : sendPage(INDEX_GZ, sizeof(INDEX_GZ), "text/html", INDEX_TAG); });
  server.on("/setup",    []() { sendPage(SETUP_GZ, sizeof(SETUP_GZ), "text/html", SETUP_TAG); });
  server.on("/icon.png", []() { sendPage(ICON_PNG, sizeof(ICON_PNG), "image/png", ICON_TAG); });
  server.on("/api/scan", []() {
    ScanHit hits[15];
    portENTER_CRITICAL(&scanMux);
    int n = g_scanHitCount;
    memcpy(hits, (const void*)g_scanHits, sizeof(hits));
    portEXIT_CRITICAL(&scanMux);
    if (server.hasArg("again")) { g_scanAsked = true; wifiWatcherRetryNow(); }
    String j = "{\"ok\":true,\"hits\":[";
    for (int i = 0; i < n; i++) {
      if (i) j += ',';
      j += "{\"ssid\":\""; j += jsonEscape(hits[i].ssid);
      j += "\",\"rssi\":"; j += (int)hits[i].rssi;
      j += ",\"known\":"; j += hits[i].known ? "true" : "false";
      j += ",\"open\":";  j += hits[i].open  ? "true" : "false"; j += "}";
    }
    j += "]}";
    webSendJson(j);
  });
  server.on("/api/wifisave", []() {
    String s = server.arg("s"), p = server.arg("p");
    if (!s.length()) { webSendJson("{\"ok\":false}"); return; }
    Serial.printf("[wifi] setup page: creds for '%s'\n", s.c_str());
    // Already online (globo.local/setup): one for later, joined when it's needed.
    if (WiFi.status() == WL_CONNECTED) {
      rememberNetwork(s, p);
      webSendJson("{\"ok\":true,\"saved\":true}");
      return;
    }
    // The watcher joins it on its next pass; it's remembered once it has worked.
    wwForceSsid = s;
    wwForcePsk  = p;
    wwJoin = JOIN_BUSY;
    wwForcePending = true;
    webSendJson("{\"ok\":true}");
  });
  // How's it going? The setup page asks until there's a verdict.
  server.on("/api/join", []() {
    static const char* const WORD[] = {"none", "busy", "ok", "password", "missing", "failed"};
    webSendJson(String("{\"ok\":true,\"state\":\"") + WORD[wwJoin] + "\"}");
  });
  server.on("/api/status",   handleApiStatus);
  server.on("/api/stations", handleApiStations);
  server.on("/api/volume",   handleApiVolume);
  server.on("/api/station",  handleApiStation);
  server.on("/api/play",     handleApiPlay);
  // Soundscape layer: set the bed directly (0 = none). radio=0|1 turns the
  // radio itself off/on — off plays the bed solo.
  server.on("/api/bed",      []() {
    wakeScreen();
    if (server.hasArg("i")) {
      mixAutoSel = constrain((int)server.arg("i").toInt(), 0, MIX_COUNT);
      // Stopped before (sleep timer...)? A solo bed always sounds when asked for.
      if (radioOff && mixAutoSel > 0 && !g_placeOn) g_placeRequest = true;
    }
    if (server.hasArg("radio")) {
      bool on = server.arg("radio").toInt() != 0;
      if (!on && !radioOff)     requestRadioOff();
      else if (on && radioOff) { retryAttempts = 0; requestStation(currentStation);
                                 mixAutoSel = constrain((int)server.arg("i").toInt(), 0, MIX_COUNT);
                                 g_radioGateMs = mixAutoSel > 0 ? millis() + 4000 : 0; }
    }
    webSendJson(String("{\"ok\":true,\"bed\":") + mixAutoSel +
                ",\"radioOff\":" + (radioOff ? "true" : "false") + "}");
  });
  server.on("/api/mix",      []() {   // agc toggle + a dev reroll knob
    if (server.hasArg("agc")) {
      agcOn = server.arg("agc").toInt() != 0;
      prefs.putBool("agc", agcOn);
      g_agcReset = true;
    }
    if (server.hasArg("roll")) rollMixCombo();
    webSendJson(String("{\"ok\":true,\"bed\":") + mixAutoSel +
                ",\"agc\":" + (agcOn ? "true" : "false") + "}");
  });
  server.on("/api/beds",     []() {
    static String cached;
    if (cached.length() == 0) {
      cached = "{\"ok\":true,\"beds\":[";
      for (int i = 0; i < MIX_COUNT; i++) {
        if (i) cached += ',';
        cached += "{\"name\":\""; cached += MIXES[i].name;
        cached += "\",\"place\":\""; cached += MIXES[i].place;
        cached += "\"}";
      }
      cached += "]}";
    }
    webSendJson(cached);
  });
  // Loop upload: curl -F "file=@waves.mp3" http://globo.local/api/upload
  static File upFile;
  server.on("/api/upload", HTTP_POST,
    []() { webSendJson("{\"ok\":true}"); },
    []() {
      HTTPUpload& up = server.upload();
      if (up.status == UPLOAD_FILE_START) {
        g_uploadActive = true;                    // pause the bed reader
        delay(30);                                // let in-flight reads finish
        String fn = up.filename;
        if (!fn.startsWith("/")) fn = "/" + fn;
        upFile = FFat.open(fn, FILE_WRITE);
        Serial.printf("[ffat] upload start: %s\n", fn.c_str());
      } else if (up.status == UPLOAD_FILE_WRITE && upFile) {
        upFile.write(up.buf, up.currentSize);
      } else if (up.status == UPLOAD_FILE_END) {
        if (upFile) upFile.close();
        g_uploadActive = false;
        Serial.printf("[ffat] upload done: %u bytes\n", (unsigned)up.totalSize);
      } else if (up.status == UPLOAD_FILE_ABORTED) {
        if (upFile) upFile.close();
        g_uploadActive = false;
      }
    });
  server.on("/api/fs", []() {
    if (server.hasArg("del")) {
      String fn = server.arg("del");
      if (!fn.startsWith("/")) fn = "/" + fn;
      FFat.remove(fn);
    }
    // Maintenance hatch: a brownout mid-write can corrupt the FAT root
    // directory — mount still succeeds, direct opens work, but enumeration
    // comes back empty and the orphaned clusters eat the volume. format=1
    // rebuilds the FS from scratch (caller re-uploads after; make sure the
    // device is in QUIET first so nothing is reading a bed).
    if (server.hasArg("format")) {
      g_uploadActive = true;               // pause the bed reader
      delay(50);
      FFat.end();
      bool fmtOk = FFat.format();
      bool mntOk = FFat.begin(true);
      g_uploadActive = false;
      webSendJson(String("{\"ok\":") + (fmtOk && mntOk ? "true" : "false") +
                  ",\"formatted\":true,\"free\":" + String(FFat.freeBytes()) + "}");
      return;
    }
    String j = "{\"ok\":true,\"free\":" + String(FFat.freeBytes()) +
               ",\"used\":" + String(FFat.usedBytes()) + ",\"files\":[";
    File root = FFat.open("/");
    bool first = true;
    if (root && root.isDirectory()) {
      root.rewindDirectory();
      for (File f = root.openNextFile(); f; f = root.openNextFile()) {
        if (!first) j += ',';
        first = false;
        j += "{\"name\":\""; j += jsonEscape(f.name());
        j += "\",\"size\":"; j += (int)f.size(); j += "}";
      }
    }
    j += "]";
    if (!root) j += ",\"err\":\"root open failed\"";
    else if (!root.isDirectory()) j += ",\"err\":\"root is not a dir\"";
    j += "}";
    webSendJson(j);
  });
  server.on("/api/alarm",    handleApiAlarm);
  server.on("/api/sleep",    handleApiSleep);
  server.on("/api/reboot",   []() {   // maintenance hatch (also used to
    webSendJson("{\"ok\":true}");     // verify SW-reset RF health)
    delay(200);
    ESP.restart();
  });
  // Firmware OTA — no need to crack the enclosure open. tools/ota.sh does
  // the whole dance, or by hand:
  //   arduino-cli compile ... --export-binaries
  //   curl -F "file=@build/.../globo_lcd.ino.bin" http://globo.local/api/ota
  // The app3M_fat9M_16MB scheme has two 3MB app slots; a failed or aborted
  // upload leaves the running slot untouched.
  server.on("/api/ota", HTTP_POST,
    []() {
      if (Update.hasError()) {
        webSendJson(String("{\"ok\":false,\"err\":\"") +
                    jsonEscape(Update.errorString()) + "\"}");
        return;
      }
      webSendJson("{\"ok\":true,\"rebooting\":true}");
      delay(300);
      ESP.restart();
    },
    []() {
      HTTPUpload& up = server.upload();
      if (up.status == UPLOAD_FILE_START) {
        // Flash erase/write stalls the cache on both cores, so a live
        // stream would stutter itself to death: stop audio outright and
        // park the bed reader for the duration.
        g_uploadActive = true;
        requestStop();
        delay(150);                     // let the audio task drain the stop
        Serial.printf("[ota] start: %s\n", up.filename.c_str());
        if (!Update.begin(UPDATE_SIZE_UNKNOWN)) Update.printError(Serial);
      } else if (up.status == UPLOAD_FILE_WRITE) {
        if (!Update.hasError() &&
            Update.write(up.buf, up.currentSize) != up.currentSize)
          Update.printError(Serial);
      } else if (up.status == UPLOAD_FILE_END) {
        if (Update.end(true)) Serial.printf("[ota] done: %u bytes\n",
                                            (unsigned)up.totalSize);
        else Update.printError(Serial);
        g_uploadActive = false;
      } else if (up.status == UPLOAD_FILE_ABORTED) {
        Update.abort();
        g_uploadActive = false;
      }
    });
  server.on("/api/mode", []() {       // dev hatch: jump to any screen so a
    if (server.hasArg("m")) {         // framebuffer shot can capture it
      int m = server.arg("m").toInt();
      wakeScreen();
      g_splashPreview = m == 98;      // 98 = boot splash preview
      if (!g_splashPreview) {
        menuIdx = 0;
        powerOffYes = wifiResetYes = false;
        browseCol = 0;
        browseRadio = radioOff ? 0 : currentStation + 1;
        browseBed = mixAutoSel;
        enterMode((UiMode)constrain(m, 0, (int)MODE_WIFI_HUB));
      }
    }
    webSendJson(String("{\"ok\":true,\"mode\":") + (int)uiMode + "}");
  });
  server.on("/api/screen", []() {     // raw framebuffer: 320x170 RGB565,
    wakeScreen();                     // byte-swapped (panel byte order)
    g_shotReady = false;
    g_shotRequest = true;
    uint32_t t0 = millis();
    while (!g_shotReady && millis() - t0 < 1500) delay(10);   // ≤ ~2 frames
    if (!g_shotReady) { webSendJson("{\"ok\":false}"); return; }
    server.sendHeader("Connection", "close");
    server.setContentLength(SW * SH * 2);
    server.send(200, "application/octet-stream", "");
    server.client().write((const uint8_t*)g_shotBuf, SW * SH * 2);
    server.client().stop();
  });
  server.onNotFound([]() {
    // Hub captive catch: the DNS hijack points every hostname here, and the
    // 302 to our own IP is what pops the phone's captive-portal sheet.
    if (g_hubUp) {
      server.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/", true);
      server.sendHeader("Connection", "close");
      server.send(302, "text/plain", "");
      server.client().stop();
      return;
    }
    server.sendHeader("Connection", "close");
    server.send(404, "application/json", "{\"ok\":false}");
    server.client().stop();
  });
  server.begin();
  if (MDNS.begin("globo")) {
    MDNS.addService("http", "tcp", 80);
    Serial.println("[web] http://globo.local up");
  } else {
    Serial.printf("[web] mDNS failed; http://%s\n", WiFi.localIP().toString().c_str());
  }
  xTaskCreatePinnedToCore(webTask, "web", 8192, NULL, 3, NULL, 0);
}

// ── Setup ────────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT
  Serial.setTxTimeoutMs(0);   // don't block if no host is reading the CDC
#endif
  Serial.printf("\n[boot] GLOBO starting... (reset reason %d)\n", (int)esp_reset_reason());
  Serial.printf("[boot] PSRAM: %u free, heap: %u free\n",
                (unsigned)ESP.getFreePsram(), (unsigned)ESP.getFreeHeap());

  // A timer wake means we're a few minutes before the alarm — stay up so
  // checkAlarm() can fire on the exact minute instead of sleeping again.
  esp_sleep_wakeup_cause_t wakeCause = esp_sleep_get_wakeup_cause();
  if (wakeCause == ESP_SLEEP_WAKEUP_TIMER) {
    alarmPending = true;
    Serial.println("[boot] woke from deep sleep for the alarm");
  } else if (wakeCause == ESP_SLEEP_WAKEUP_EXT1) {
    Serial.println("[boot] woke from deep sleep (button)");
  }

  pinMode(PIN_POWER_ON, OUTPUT);
  digitalWrite(PIN_POWER_ON, HIGH);

  pinMode(PIN_ENC_A,  INPUT_PULLUP);
  pinMode(PIN_ENC_B,  INPUT_PULLUP);
  pinMode(PIN_ENC_SW, INPUT_PULLUP);
  encState = (digitalRead(PIN_ENC_A) << 1) | digitalRead(PIN_ENC_B);
  attachInterrupt(digitalPinToInterrupt(PIN_ENC_A), encISR, CHANGE);
  attachInterrupt(digitalPinToInterrupt(PIN_ENC_B), encISR, CHANGE);

  // Backlight PWM MUST be set up after tft.init() — TFT_eSPI's init does its
  // own pinMode+digitalWrite on TFT_BL which would clobber the LEDC channel.
  // Explicit ledcAttach/ledcWrite (not analogWrite) so the channel is
  // definitely bound to the pin. It starts dark and the splash fades it in.
  // Or not at all: five minutes before the alarm is no time to light the room.
  tft.init();
  ledcAttach(PIN_BACKLIGHT, 2000, 8);
  ledcWrite(PIN_BACKLIGHT, 0);
  tft.setRotation(1);   // landscape 320x170
  tft.fillScreen(TFT_BLACK);
  screenAwake = !alarmPending;
  g_blCurrent = 0;
  g_blTarget  = screenAwake ? BACKLIGHT_BRIGHT : BACKLIGHT_OFF;
  g_blLastMs  = millis();
  lastActivityMs = millis();

  spr.setColorDepth(16);
  spr.createSprite(SW, SH);
  spr.setTextWrap(false);

  prefs.begin("globo", false);
  volumeLevel = prefs.getInt("volume", 12);
  alarmHour   = prefs.getInt("alarmH", 8);
  alarmMinute = prefs.getInt("alarmM", 0);
  alarmArmed  = prefs.getBool("armed", false);
  wakeVolSet   = prefs.isKey("wakeVol");
  alarmWakeVol = wakeVolSet ? constrain(prefs.getInt("wakeVol", 12), WAKE_VOL_MIN, 21) : wakeVolFromRadio();
  loudnessComp = prefs.getBool("loud", true);
  rollMixCombo();   // first radio×soundscape combo of the day
  agcOn        = prefs.getBool("agc", true);
  Serial.printf("[prefs] vol=%d/21 alarm=%02d:%02d %s\n",
                volumeLevel, alarmHour, alarmMinute, alarmArmed ? "armed" : "off");

  randomSeed(esp_random());
  initBlobs(0);

  // Animated branded splash — a brief intro, then kept alive inside ensureWiFi()
  // so a slow WiFi connect never looks like a frozen "GLOBO". First thing after
  // the panel: a new board formats its storage next, and that takes a while.
  for (uint32_t s0 = millis(); millis() - s0 < 700; ) { splashTick("starting"); delay(10); }

  // Ambience mixer ring buffer (see audio_process_raw_samples).
  ambRing = (int16_t*)heap_caps_malloc(AMB_RING * sizeof(int16_t), MALLOC_CAP_SPIRAM);

  // Soundscape storage: the 9MB fat partition. Format on first mount.
  if (FFat.begin(true)) {
    Serial.printf("[ffat] mounted: %u KB free of %u KB\n",
                  (unsigned)(FFat.freeBytes() / 1024), (unsigned)(FFat.totalBytes() / 1024));
  } else {
    Serial.println("[ffat] mount FAILED — soundscapes unavailable");
  }

  analogReadResolution(12);
  for (int i = 0; i < 5; i++) updateBattery();   // burn off EMA warm-up
  Serial.printf("[bat] vbat=%.0fmV pct=%d\n", g_batMvEma, g_batPct);

  ensureWiFi();

  // Audio streaming hates WiFi modem-sleep: the default WIFI_PS_MIN_MODEM
  // adds 100-200ms packet latency cycles that drain the stream buffer on
  // marginal links. Costs ~80mA extra; worth it.
  WiFi.setSleep(WIFI_PS_NONE);

  bool online = WiFi.status() == WL_CONNECTED;
  if (online) {
    configTzTime(TZ_INFO, NTP_SERVER);
    g_ntpUp = true;
    webSetup();   // http://globo.local — web remote + JSON API
    g_webUp = true;
    WiFi.setSleep(WIFI_PS_NONE);   // re-assert: mDNS/service init can re-enable PS
  }
  // (offline: ensureWiFi armed the watcher; NTP/web start on first connect)

  // I2S to the MAX98357 (a single mono speaker). forceMono sums L+R so nothing
  // panned hard to one side is lost. Tone is a selectable 3-band EQ tuned for
  // the small driver (Dusk curve, see applyTone), applied here from the saved
  // preset + loudness compensation. The library self-allocates ~655KB of PSRAM
  // stream buffer — plenty of headroom for AAC to ride out WiFi hiccups.
  registerAudioCallbacks();
  outMux = xSemaphoreCreateMutex();       // before anything can play
  i2sClockHooks = {clockStopping, clockStarting};
  // Decoding happens in a task of the library's own, by default on core 0:
  // WiFi's core, below WiFi, the TCP stack and our web server. Core 1 instead.
  // Before setPinout(), which starts it.
  audio.setAudioTaskCore(1);
  audioSetTlsTimeouts(audio, 5000, 8);    // default: 30 s connect, 120 s handshake
  audio.setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);
  audio.forceMono(true);
  audio.setVolume((uint8_t)volumeLevel);
  applyTone();

  // Shuffle: a random country every power-on. The actual connect happens on
  // the audio task so a slow host can't freeze setup().
  currentStation = (int)(esp_random() % (uint32_t)STATION_COUNT);
  shuffleGradient();
  if (alarmArmed) {
    // Armed across a reboot: stay silent (stopped) until the alarm time.
    alarmSilenced = true;
    g_loading = false;
    Serial.println("[alarm] armed at boot — silent until alarm time");
  } else if (volumeLevel > 0 && online) {
    g_loading = true;
    connectStartMs = millis();
    g_connectRequest = true;
  } else if (!online) {
    g_loading = false;
    // Offline is a WiFi problem, not a listening mode: raise the hub (AP +
    // captive setup page + watcher) and show its SEARCH | SETUP tabs.
    startWifiHub();
    enterMode(MODE_WIFI_HUB);
    Serial.println("[boot] offline — hub up, watcher searching");
  } else {
    g_loading = false;   // muted at boot → stay stopped until turned up
    g_streamWanted = false;
    Serial.println("[boot] volume 0 — radio stopped until turned up");
  }
  Serial.printf("[shuffle] boot station %d/%d %s\n",
                currentStation + 1, STATION_COUNT, STATIONS[currentStation].name);

  // The pump on core 1, away from the WiFi stack on core 0, at the Arduino
  // loop's own priority: the decoder (priority 2, same core) goes first, and
  // while the library busy-waits for a slow server's reply (up to 5 s) the two
  // share the core, so the knob keeps working. Rendering on core 0 so audio
  // can't starve the UI (see uiTask).
  xTaskCreatePinnedToCore(bedTask,   "bed",   6144, NULL, 2, &bedTaskHandle, 1);
  xTaskCreatePinnedToCore(audioTask, "audio", 8192, NULL, 1, NULL, 1);
  xTaskCreatePinnedToCore(uiTask,    "ui",    8192, NULL, 1, NULL, 0);
}

// ── Main loop ────────────────────────────────────────────
void loop() {
  uint32_t now = millis();

  handleEncoder();
  updateScreenTimeout();
  updateFade();
  validateStream();
  serviceWifiWatcher();   // travel: rejoin remembered networks as they appear

  // WiFi down (2.5s debounce so a sub-second blip doesn't yank the screen) →
  // the hub owns the UI: AP + captive page come up and menu/radio become
  // unreachable until the link is back. TURN OFF stays reachable via hold.
  static uint32_t offSinceMs = 0;
  if (WiFi.status() != WL_CONNECTED) {
    if (!offSinceMs) offSinceMs = now;
    if (now - offSinceMs > 2500) {
      if (!g_hubUp) startWifiHub();
      if (uiMode != MODE_WIFI_HUB && uiMode != MODE_OFF_CONFIRM) enterMode(MODE_WIFI_HUB);
    }
  } else offSinceMs = 0;
  if (g_hubUp) g_dns.processNextRequest();

  // Sleep timer: at T-0 begin a 15s fade, then stop the stream and restore
  // the volume so the next play (knob or alarm) starts at the set level.
  if (sleepAtMs) {
    if (!sleepFading && (int32_t)(now - sleepAtMs) >= 0) {
      sleepFading = true;
      sleepFadeStartMs = now;
      Serial.println("[sleep-timer] fading out");
    }
    if (sleepFading) {
      uint32_t el = now - sleepFadeStartMs;
      if (el >= SLEEP_FADE_MS) {
        sleepAtMs = 0;
        sleepFading = false;
        requestStop();
        volBackAtMs = now + 300;   // not before it's silent, or there'd be a blip
        Serial.println("[sleep-timer] done — stream stopped");
      } else {
        audio.setVolume((uint8_t)((uint32_t)volumeLevel * (SLEEP_FADE_MS - el) / SLEEP_FADE_MS));
      }
    }
  }

  // Browse: the radio column applies once the knob rests. Hand-picked combos
  // skip the random reroll AND the bed-first gate — you're at the controls.
  if (browseConnectAtMs && now >= browseConnectAtMs) {
    browseConnectAtMs = 0;
    retryAttempts = 0;
    if (browseRadio == 0) {
      if (!radioOff) requestRadioOff();
    } else {
      requestStation(browseRadio - 1);
      mixAutoSel = browseBed;     // keep the hand-picked bed (undo the roll)
      g_radioGateMs = browseBed > 0 ? millis() + 4000 : 0;   // choreography always
    }
  }

  if (g_showTips && now - g_tipsAtMs > 20000) g_showTips = false;   // nobody there: next boot

  // No auto-return timeout: menu/demo/info screens are left only by a button
  // (short press = back/select, 3s hold = exit). The screen may still black out.

  if (volBackAtMs && now >= volBackAtMs) {
    volBackAtMs = 0;
    audio.setVolume((uint8_t)volumeLevel);
  }
  if (volSaveAtMs && now >= volSaveAtMs) {
    volSaveAtMs = 0;
    prefs.putInt("volume", volumeLevel);
  }


  if (alarmSaveAtMs && now >= alarmSaveAtMs) {
    alarmSaveAtMs = 0;
    saveAlarm();
  }

  if (now - lastSecond >= 1000) {
    lastSecond = now;
    updateBattery();
    checkAlarm();

    checkStream();   // reconnects what doesn't recover by itself

    // A LiPo that's really empty shouldn't die mid-song (and shouldn't be
    // over-discharged): 10 consecutive seconds under ~3% on battery power →
    // deliberate shutdown into deep sleep. Waking is one button press away.
    static int lowBatSecs = 0;
    bool critical = batteryPresent() && g_batPct <= 3 && g_batMvEma < 3400.0f;
    lowBatSecs = critical ? lowBatSecs + 1 : 0;
    if (lowBatSecs >= 10) {
      Serial.println("[bat] critically low — sleeping to protect the cell");
      enterDeepSleep();   // never returns
    }
  }

  if (now - lastHeartbeat >= 3000) {
    lastHeartbeat = now;
    // WiFi power save silently creeping back on breaks inbound connections
    // (the web remote goes deaf). Detect and re-disable, loudly.
    wifi_ps_type_t ps = WIFI_PS_NONE;
    esp_wifi_get_ps(&ps);
    if (ps != WIFI_PS_NONE) {
      esp_wifi_set_ps(WIFI_PS_NONE);
      Serial.println("[wifi] power-save crept back on — re-disabled");
    }
    Serial.printf("[hb] ticks=%u run=%d hold=%d alone=%d rebuf=%u recover=%u wnd=%u kbps=%u heap=%u psram=%u ps=%d web=%u\n",
                  (unsigned)audioTaskTicks, (int)audio.isRunning(), (int)g_holding, (int)g_bedAlone,
                  (unsigned)cushion.rebuffers, (unsigned)g_recoveries, (unsigned)g_tcpStreamWnd,
                  (unsigned)audio.getBitRate(), (unsigned)ESP.getFreeHeap(),
                  (unsigned)ESP.getFreePsram(), (int)ps, (unsigned)g_webHits);
    if (WiFi.status() == WL_CONNECTED) {
      // Unicast the vitals to the last web client (the mesh drops
      // client-to-client broadcast, so unicast is the reliable path; the
      // remote's 2.5s status poll keeps the target fresh). Before anyone
      // has talked to us: broadcast, which at least works on hotspots.
      IPAddress dst = g_telemTarget ? IPAddress(g_telemTarget) : WiFi.broadcastIP();
      telem.beginPacket(dst, 9909);
      telem.printf("[hb] up=%lus run=%d kbps=%u buf=%u rebuf=%u recover=%u heap=%u ps=%d web=%u rssi=%d ip=%s",
                   millis() / 1000, (int)audio.isRunning(),
                   (unsigned)audio.getBitRate(), (unsigned)audio.inBufferFilled(),
                   (unsigned)cushion.rebuffers, (unsigned)g_recoveries,
                   (unsigned)ESP.getFreeHeap(),
                   (int)ps, (unsigned)g_webHits, WiFi.RSSI(),
                   WiFi.localIP().toString().c_str());
      telem.endPacket();
    }
    uint32_t fc = g_frameCount ? g_frameCount : 1;
    Serial.printf("[ui] fps=%.1f avgRender=%ums (grad=%u text=%u push=%u) awake=%d bl=%d mode=%d encIsr=%u loading=%d\n",
                  g_frameCount / 3.0f,
                  g_frameCount ? (unsigned)(g_renderMsAcc / g_frameCount) : 0,
                  (unsigned)(g_gradMs / fc), (unsigned)(g_textMs / fc),
                  (unsigned)(g_pushMs / fc),
                  (int)screenAwake, g_blCurrent, (int)uiMode,
                  (unsigned)encIsrCount, (int)g_loading);
    g_frameCount = 0;
    g_renderMsAcc = 0;
    g_gradMs = g_textMs = g_pushMs = 0;
    encIsrCount = 0;
  }

  // Rendering happens in uiTask on core 0 — nothing to do here. The 1ms
  // yield keeps the idle task fed (watchdog, lwIP timers) — encoder rotation
  // is ISR-driven, so nothing is lost.
  delay(1);
}
