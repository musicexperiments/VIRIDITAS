#pragma once
// Triangle demo: Left and Right are fixed references, the Speaker board moves
// between them. The Speaker ranges Left and Right in turn (DS-TWR, same maths
// as the main firmware), works out how far along the Left -> Right line it is,
// and plays the rolling bassline from the MEAT website (particles/waveform.js),
// with its FILTER set by position: 200 Hz at Left, 3000 Hz at Right.
//
// Distance invariant: only the position along the line counts, not how far
// the Speaker is from the line or how far apart Left and Right are. Every
// tenth slot the Speaker asks Left to range Right and relay the baseline D.
//
//   t    = (dL^2 - dR^2 + D^2) / (2 D^2)   projection onto Left -> Right, 0..1
//   cutoff = 200 * (3000 / 200) ^ t        even steps in brightness, not in Hz
//
// Until D has been measured once, t falls back to dL / (dL + dR).
//
// Each sketch only sets DEMO_ROLE and includes this file. All three boards
// join the Wi-Fi in secrets.h for over-the-air updates (python3 ota.py demo_*).
#include <Arduino.h>
#include <ArduinoOTA.h>
#include <DW3000.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WiFi.h>
#include "range_math.h"
#include "secrets.h"

// Node ids are separate from the main system's 1..8 so the two never cross-talk.
#define ROLE_SPEAKER 21
#define ROLE_LEFT 22
#define ROLE_RIGHT 23
#ifndef DEMO_ROLE
#error "Define DEMO_ROLE as ROLE_SPEAKER, ROLE_LEFT or ROLE_RIGHT before including demo.h"
#endif
static const uint8_t NODE_ID = DEMO_ROLE;
static const char *const HOSTNAME = DEMO_ROLE == ROLE_SPEAKER ? "demo-speaker"
                                  : DEMO_ROLE == ROLE_LEFT    ? "demo-left"
                                                              : "demo-right";

static const float CUTOFF_LEFT = 200.0f, CUTOFF_RIGHT = 3000.0f;  // the website's FILTER range

// Frame: [0] mode, [1] sender, [2] destination, [3] step, [4..] payload.
enum Step : uint8_t {
  POLL = 1,           // [4..5] antenna delay (honoured from the Speaker only)
  RESPONSE = 2,
  FINAL = 3,
  REPORT = 4,         // [4..7] Rb, [8..11] Db, [12..13] responder's antenna delay
  RANGE_REQUEST = 5,  // Speaker -> Left: range Right and send back the result
  RANGE_RESULT = 6,   // Left -> Speaker: [4] ok, [5..8] raw centimeters (float)
};
enum State : uint8_t { IDLE, WAIT_RESPONSE, WAIT_REPORT, WAIT_FINAL, WAIT_RESULT };
static uint8_t state = IDLE, peer = 0;
static uint32_t startedAt = 0;
static uint64_t lastTx = 0, pollTx = 0, responseTx = 0, pollRx = 0;
static uint32_t roundTime = 0, replyTime = 0;

// Same stored value as the main firmware; the Speaker pushes its value in each poll.
static const uint16_t DEFAULT_ANTENNA_DELAY = 16400;
static Preferences settings;
static uint16_t antennaDelay = DEFAULT_ANTENNA_DELAY;
static int32_t pendingAntennaDelay = -1;

// ---------------------------------------------------------------- Wi-Fi / OTA
static uint32_t wifiAttemptAt = 0;
static bool wifiWasConnected = false;

static void connectWifi() {
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(HOSTNAME);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_NAME, WIFI_PASSWORD);
  wifiAttemptAt = millis();
  Serial.printf("Connecting to Wi-Fi %s; ranging runs regardless\n", WIFI_NAME);
}

static void serviceWifi() {
  if (WiFi.status() == WL_CONNECTED) {
    if (!wifiWasConnected) {
      wifiWasConnected = true;
      ArduinoOTA.setHostname(HOSTNAME);
      ArduinoOTA.setPassword(OTA_PASSWORD);
      ArduinoOTA.onStart([]() { DW3000.forceIdle(); Serial.println("OTA,start"); });
      ArduinoOTA.begin();  // also advertises HOSTNAME.local
      Serial.printf("WIFI,connected,ip=%s,host=%s.local\n", WiFi.localIP().toString().c_str(), HOSTNAME);
    }
    ArduinoOTA.handle();
  } else {
    wifiWasConnected = false;
    if (millis() - wifiAttemptAt >= 15000) {
      wifiAttemptAt = millis();
      Serial.printf("WIFI,retry,status=%d\n", WiFi.status());
      WiFi.disconnect();
      WiFi.begin(WIFI_NAME, WIFI_PASSWORD);
    }
  }
}

// ---------------------------------------------------------------- UWB
static void applyAntennaDelay(uint16_t delay) {
  DW3000.setTXAntennaDelay(delay);
  DW3000.write(0x0E, 0x00, delay, 2);
}

static void listenForUwb() {
  DW3000.forceIdle();
  if (pendingAntennaDelay >= 0) {
    antennaDelay = pendingAntennaDelay;
    pendingAntennaDelay = -1;
    applyAntennaDelay(antennaDelay);
    settings.putUShort("antenna_delay", antennaDelay);
    Serial.printf("ANTENNA_DELAY,set=%u\n", antennaDelay);
  }
  DW3000.clearSystemStatus();
  DW3000.standardRX();
  state = IDLE;
}

static void rearmReceiver() {
  DW3000.clearSystemStatus();
  DW3000.standardRX();
}

static bool transmit(uint8_t destination, uint8_t step, const uint8_t *payload = nullptr, uint8_t length = 0) {
  DW3000.forceIdle();
  DW3000.clearSystemStatus();
  DW3000.setMode(1);
  DW3000.write(0x14, 0x01, NODE_ID);
  DW3000.write(0x14, 0x02, destination);
  DW3000.write(0x14, 0x03, step);
  for (uint8_t i = 0; i < length; i += 4) {
    const uint8_t size = min<uint8_t>(4, length - i);
    uint32_t chunk = 0;
    memcpy(&chunk, payload + i, size);
    DW3000.write(0x14, 0x04 + i, chunk, size);
  }
  DW3000.setFrameLength(4 + length);
  DW3000.TXInstantRX();
  const uint32_t start = micros();
  while (DW3000.sentFrameSucc() != 1) {
    if (micros() - start >= 5000) return false;
  }
  lastTx = DW3000.readTXTimestamp();
  return true;
}

static void recordRange(uint8_t a, uint8_t b, bool ok, double cm);

// Initiator side of DS-TWR: the Speaker ranges Left/Right, Left ranges Right.
static void startExchange(uint8_t target) {
  const uint8_t payload[2] = {static_cast<uint8_t>(antennaDelay), static_cast<uint8_t>(antennaDelay >> 8)};
  peer = target;
  if (!transmit(target, POLL, payload, sizeof(payload))) { recordRange(NODE_ID, peer, false, 0); listenForUwb(); return; }
  pollTx = lastTx;
  state = WAIT_RESPONSE;
  startedAt = millis();
}

static void finishExchange() {
  const uint32_t rb = DW3000.read(0x12, 0x04), db = DW3000.read(0x12, 0x08);
  const uint16_t theirDelay = DW3000.read(0x12, 0x0C) & 0xFFFF;
  const double meters = RangeMath::meters(roundTime, replyTime, rb, db);
  // Within a few cm the reading can dip below zero (UWB bias at very short range):
  // that means "on top of it", so keep it as 0 instead of throwing it away.
  const bool ok = theirDelay == antennaDelay && isfinite(meters) && meters >= -0.5 && meters <= 100;
  recordRange(NODE_ID, peer, ok, max(0.0, meters) * 100);
  listenForUwb();
}

#if DEMO_ROLE != ROLE_SPEAKER
// Left relays its Left-Right range to the Speaker; Right never initiates.
static void recordRange(uint8_t, uint8_t, bool ok, double cm) {
  const float value = cm;
  uint8_t payload[5] = {ok};
  memcpy(payload + 1, &value, sizeof(value));
  transmit(ROLE_SPEAKER, RANGE_RESULT, payload, sizeof(payload));
}
#endif

#if DEMO_ROLE == ROLE_SPEAKER
// ---------------------------------------------------------------- Speaker side
#include <ESP_I2S.h>

// MAX98357A wiring, same as firmware/speaker_test.
static const int PIN_BCLK = 26, PIN_LRC = 25, PIN_DIN = 13;
static const int SAMPLE_RATE = 22050, CHUNK = 128;
// Volume in percent of full scale, set from the laptop ("V<0-100>" + newline over
// serial, or + / -) and kept in flash. 10% by default: louder can draw more
// than a laptop USB port supplies.
static volatile uint8_t volumePercent = 10;
static I2SClass i2s;

// Written by the ranging loop (core 1), read by the audio task (core 0).
static volatile float targetCutoff = CUTOFF_LEFT;
static volatile float targetBpm = 130;  // tempo, BPM_LEFT at Left .. BPM_RIGHT at Right
static volatile float targetLevel = 0;  // 0 = silent, 1 = sounding

// Running median of the last N values: drops spikes without averaging them in.
template <int N>
class MedianN {
 public:
  void reset() { count = next = 0; }
  float push(float value) {
    values[next] = value;
    next = (next + 1) % N;
    if (count < N) ++count;
    float sorted[N];
    for (int i = 0; i < count; ++i) sorted[i] = values[i];
    for (int i = 1; i < count; ++i) {
      const float v = sorted[i];
      int j = i;
      while (j && sorted[j - 1] > v) { sorted[j] = sorted[j - 1]; --j; }
      sorted[j] = v;
    }
    return count % 2 ? sorted[count / 2] : (sorted[count / 2 - 1] + sorted[count / 2]) / 2;
  }
 private:
  float values[N] = {};
  int count = 0, next = 0;
};

// Stabilising, in three layers (Left/Right/baseline stay put, only the Speaker moves):
//   1. each Speaker distance: median of the last 9 readings (~0.2 s at ~45 per second)
//   2. the Left <-> Right baseline: median of the last 31 (~3 s); it never moves
//   3. the position t: smoothed with a 0.25 s time constant before it sets the pitch
static const float POSITION_SMOOTHING_S = 0.25f;

struct Reference {
  uint8_t node;
  const char *name;
  MedianN<9> median;
  float cm = NAN;       // median of the last 9 good readings
  uint32_t at = 0;      // millis of the last good reading
  uint32_t failed = 0;
  bool fresh() const { return at && millis() - at < 500; }
};
static Reference refs[2] = {{ROLE_LEFT, "left"}, {ROLE_RIGHT, "right"}};
static uint8_t slot = 0;
static uint32_t lastExchangeAt = 0;
static float position = NAN;  // t, 0 = Left .. 1 = Right

// Left <-> Right. The references are fixed, so the last good value is kept.
static MedianN<31> baselineMedian;
static float baselineCm = NAN;
static uint32_t baselineAt = 0, baselineFailed = 0;

// Sound: the rolling bassline from the MEAT website (particles/waveform.js), played live.
// Kick on every beat, then a filtered saw bass on the three 16ths after it: K B B B.
// Same synthesis as the website: pitch-dropping sine kick, saw through a resonant
// state-variable lowpass whose cutoff falls from FILTER toward 60 Hz on each note,
// plucky amp envelope, tanh saturation. The Speaker's position is the FILTER slider
// and the TEMPO slider: 130 BPM at Left, 170 BPM at Right, gliding as you move.
static const float BPM_LEFT = 130, BPM_RIGHT = 170;  // website TEMPO
static const float TEMPO_GLIDE_S = 0.3f;             // how quickly the tempo follows position
static const float BASS_HZ = 43.65f;   // website KEY: F1
static const float DECAY_MS = 70;      // website LENGTH
static const bool KICK = true;         // website KICK
// Filter resonance, as the filter's damping: the website uses 0.6 (a mild bump);
// lower = more resonant, a whistling peak that follows the cutoff as you move.
// Simulated stable down to 0.1 at 3000 Hz. BASS_GAIN trims the extra level it adds.
static const float RESONANCE_DAMPING = 0.2f;
static const float BASS_GAIN = 0.75f * 0.8f;
static const float TEMPO_HYSTERESIS = 1.5f;  // BPM; position jitter smaller than this leaves the tempo alone
static volatile float audioLoad = 0;         // share of each audio chunk's time spent computing it

// Runs forever on core 0; i2s.write blocks, which paces it to the sample rate.
static void audioTask(void *) {
  int16_t buf[CHUNK * 2];
  const float SR = SAMPLE_RATE;
  // Sequencer: a running count of 16th notes, so the tempo can change at any moment.
  float bpm = BPM_LEFT;
  float sixteenth = 1;  // fraction of the current 16th; starts at 1 so the first sample triggers a kick
  uint8_t step = 3;     // 0 = kick, 1..3 = bass
  uint32_t kickK = UINT32_MAX / 2, noteK = 0;  // samples since the kick / the bass note started
  bool noteOn = false;
  float kickPhase = 0, sawPhase = 0, low = 0, band = 0;
  float cutoff = CUTOFF_LEFT, level = 0;
  // Per-sample glide: ~30 ms for the filter, ~20 ms for volume.
  const float glide = 1.0f - expf(-1.0f / (0.030f * SR));
  const float fade = 1.0f - expf(-1.0f / (0.020f * SR));
  const float tempoGlide = 1.0f - expf(-1.0f / (TEMPO_GLIDE_S * SR));
  const float chunkUs = CHUNK * 1e6f / SR;
  while (true) {
    const uint32_t chunkStart = micros();
    const float b = targetBpm, c = targetCutoff;
    const float l = targetLevel * volumePercent / 100.0f;  // fade covers volume moves too
    for (int j = 0; j < CHUNK; j++) {
      bpm += (b - bpm) * tempoGlide;
      cutoff += (c - cutoff) * glide;
      level += (l - level) * fade;
      const float noteLen = SR * 15 / bpm;  // one 16th, in samples

      sixteenth += bpm / (15 * SR);
      if (sixteenth >= 1) {
        sixteenth -= 1;
        step = (step + 1) & 3;
        if (step == 0) {
          kickK = 0;
          kickPhase = 0;
          noteOn = false;
        } else {
          noteOn = true;
          noteK = 0;
          sawPhase = low = band = 0;  // each note starts fresh, as on the website
        }
      }
      float out = 0;

      // Kick: sine with a fast pitch drop and a short decay.
      if (KICK && kickK < noteLen * 1.2f) {
        const float t = kickK++ / SR;
        kickPhase += 2 * PI * (48 + 110 * expf(-t / 0.028f)) / SR;
        out += sinf(kickPhase) * expf(-t / 0.075f) * min(1.0f, t / 0.001f) * 0.95f;
      }

      // Bass on 16ths 2, 3, 4.
      if (noteOn && noteK >= noteLen) noteOn = false;
      if (noteOn) {
        const float t = noteK / SR;
        sawPhase += BASS_HZ / SR;
        if (sawPhase >= 1) sawPhase -= 1;
        const float saw = 2 * sawPhase - 1;
        const float env = expf(-t / (DECAY_MS / 1000)) * min(1.0f, t / 0.002f);
        const float release = min(1.0f, (noteLen - noteK) / (0.004f * SR));  // tiny fade, no click
        const float fc = 60 + (cutoff - 60) * expf(-t / 0.035f);            // filter envelope
        const float fcoef = 2 * sinf(PI * min(fc, SR / 6) / SR);
        const float high = saw - low - RESONANCE_DAMPING * band;
        band += fcoef * high;
        low += fcoef * band;
        out += low * env * release * BASS_GAIN;
        ++noteK;
      }

      const float y = tanhf(out * 1.3f) * level;  // gentle saturation, like the website's bus
      buf[2 * j] = buf[2 * j + 1] = (int16_t)(y * 32767);
    }
    audioLoad += ((micros() - chunkStart) / chunkUs - audioLoad) * 0.05f;
    i2s.write((uint8_t *)buf, sizeof(buf));
  }
}

static const char *usingRefs = "none";  // which distances set the position, for the laptop

static void updateTone() {
  Reference &l = refs[0], &r = refs[1];
  const bool lf = l.fresh(), rf = r.fresh();
  const float d = baselineCm;
  float t;
  if (lf && rf && l.cm + r.cm >= 1) {
    t = d > 10 ? (l.cm * l.cm - r.cm * r.cm + d * d) / (2 * d * d) : l.cm / (l.cm + r.cm);
    usingRefs = "both";
  } else if (d > 10 && (lf || rf)) {
    // One side dropped out (e.g. right on top of it): go by the other side and the baseline.
    t = lf ? l.cm / d : 1 - r.cm / d;
    usingRefs = lf ? "left" : "right";
  } else {
    targetLevel = 0;  // nothing to go on; fade out instead of guessing
    position = NAN;
    usingRefs = "none";
    return;
  }
  t = constrain(t, 0.0f, 1.0f);
  // Time-based smoothing, so it behaves the same however often this runs.
  static uint32_t smoothedAt = 0;
  const uint32_t now = millis();
  if (isnan(position)) position = t;  // start right where the Speaker is
  else position += (t - position) * (1.0f - expf(-float(now - smoothedAt) / (1000.0f * POSITION_SMOOTHING_S)));
  smoothedAt = now;
  targetCutoff = CUTOFF_LEFT * powf(CUTOFF_RIGHT / CUTOFF_LEFT, position);
  // Whole-BPM steps, and only when position has moved it by TEMPO_HYSTERESIS:
  // a jittery reading would otherwise keep nudging the groove.
  const float wantBpm = BPM_LEFT + (BPM_RIGHT - BPM_LEFT) * position;
  if (fabsf(wantBpm - targetBpm) >= TEMPO_HYSTERESIS) targetBpm = roundf(wantBpm);
  targetLevel = 1;
}

static void recordRange(uint8_t a, uint8_t b, bool ok, double cm) {
  if (a == ROLE_LEFT && b == ROLE_RIGHT) {
    if (ok && cm > 0) { baselineCm = baselineMedian.push(cm); baselineAt = millis(); }
    else ++baselineFailed;
    return;
  }
  for (Reference &ref : refs) {
    if (ref.node != b) continue;
    if (ok) {
      if (!ref.fresh()) ref.median.reset();  // don't mix in readings from before a gap
      ref.cm = ref.median.push(cm);
      ref.at = millis();
    } else {
      ++ref.failed;
    }
  }
  updateTone();
}

// One line per call to the laptop over USB serial: "DEMO {json}". Read by triangle_demo.py.
static void printStatus() {
  Serial.printf("DEMO {\"left_cm\":%.1f,\"left_ok\":%d,\"right_cm\":%.1f,\"right_ok\":%d,"
             "\"baseline_cm\":%.1f,\"baseline_age_ms\":%lu,\"t\":%.3f,\"cutoff\":%.1f,\"bpm\":%.0f,\"audio_load\":%.2f,\"sounding\":%d,\"volume\":%u,\"using\":\"%s\"}\n",
             refs[0].cm, refs[0].fresh(), refs[1].cm, refs[1].fresh(), baselineCm,
             baselineAt ? (unsigned long)(millis() - baselineAt) : 0ul,
             position, (float)targetCutoff, (float)targetBpm, (float)audioLoad, targetLevel > 0, volumePercent, usingRefs);
}

static void setVolume(int percent) {
  volumePercent = constrain(percent, 0, 100);
  settings.putUChar("demo_volume", volumePercent);
}

// Commands from the laptop: "V<0-100>\n" sets the volume; + and - step it by 5.
static void readSerialCommands() {
  static char line[8];
  static uint8_t length = 0;
  while (Serial.available()) {
    const char c = Serial.read();
    if (c == '+') setVolume(volumePercent + 5);
    else if (c == '-') setVolume(volumePercent - 5);
    else if (c == '\n' || c == '\r') {
      line[length] = 0;
      if (length > 1 && (line[0] == 'V' || line[0] == 'v')) setVolume(atoi(line + 1));
      length = 0;
    } else if (length < sizeof(line) - 1) {
      line[length++] = c;
    }
  }
}
#endif

// ---------------------------------------------------------------- Frames
static void handleFrame() {
  const uint8_t sender = DW3000.getSenderID(), step = DW3000.ds_getStage();
  if (DW3000.getDestinationID() != NODE_ID || DW3000.ds_isErrorFrame() || sender == NODE_ID) {
    rearmReceiver();
    return;
  }
  const uint64_t rx = DW3000.readRXTimestamp();
  if (step == RESPONSE && state == WAIT_RESPONSE && sender == peer) {
    if (!RangeMath::interval(rx, pollTx, roundTime) || !transmit(peer, FINAL) ||
        !RangeMath::interval(lastTx, rx, replyTime)) {
      recordRange(NODE_ID, peer, false, 0);
      listenForUwb();
      return;
    }
    state = WAIT_REPORT;
    startedAt = millis();
  } else if (step == REPORT && state == WAIT_REPORT && sender == peer) {
    finishExchange();
#if DEMO_ROLE == ROLE_SPEAKER
  } else if (step == RANGE_RESULT && state == WAIT_RESULT && sender == ROLE_LEFT) {
    const uint32_t word = DW3000.read(0x12, 0x04), cmBits = DW3000.read(0x12, 0x05);
    float cm;
    memcpy(&cm, &cmBits, sizeof(cm));
    recordRange(ROLE_LEFT, ROLE_RIGHT, word & 0xFF, cm);
    listenForUwb();
  } else {
    rearmReceiver();
  }
#else
  } else if (step == RANGE_REQUEST && state == IDLE && sender == ROLE_SPEAKER && NODE_ID == ROLE_LEFT) {
    startExchange(ROLE_RIGHT);
  } else if (step == POLL && state == IDLE && (sender == ROLE_SPEAKER || sender == ROLE_LEFT)) {
    // Only the Speaker sets the shared antenna delay; Left follows it too.
    const uint16_t requested = DW3000.read(0x12, 0x04) & 0xFFFF;
    if (sender == ROLE_SPEAKER && requested != antennaDelay) pendingAntennaDelay = requested;
    if (!transmit(sender, RESPONSE)) { listenForUwb(); return; }
    responseTx = lastTx;
    pollRx = rx;
    peer = sender;
    state = WAIT_FINAL;
    startedAt = millis();
  } else if (step == FINAL && state == WAIT_FINAL && sender == peer) {
    uint32_t rb = 0, db = 0;
    if (!RangeMath::interval(rx, responseTx, rb) || !RangeMath::interval(responseTx, pollRx, db)) {
      listenForUwb();
      return;
    }
    uint8_t payload[10];
    memcpy(payload, &rb, 4);
    memcpy(payload + 4, &db, 4);
    payload[8] = antennaDelay & 0xFF;
    payload[9] = antennaDelay >> 8;
    transmit(peer, REPORT, payload, sizeof(payload));
    listenForUwb();
  } else {
    rearmReceiver();
  }
#endif
}

// ---------------------------------------------------------------- setup / loop
void setup() {
  Serial.setTxBufferSize(1024);  // status lines go out without stalling ranging
  Serial.begin(115200);
  settings.begin("uwb");
  antennaDelay = settings.getUShort("antenna_delay", DEFAULT_ANTENNA_DELAY);
#if DEMO_ROLE == ROLE_SPEAKER
  volumePercent = min<uint8_t>(100, settings.getUChar("demo_volume", 10));
#endif
#if DEMO_ROLE == ROLE_SPEAKER
  i2s.setPins(PIN_BCLK, PIN_LRC, PIN_DIN);
  if (!i2s.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO))
    Serial.println("SPEAKER,error,i2s_begin_failed");
  else
    xTaskCreatePinnedToCore(audioTask, "audio", 4096, nullptr, 5, nullptr, 0);
#endif
  connectWifi();
  DW3000.begin();
  DW3000.hardReset();
  delay(200);
  if (!DW3000.checkSPI()) {
    Serial.println("ERROR,SPI");
    while (true) delay(1000);
  }
  while (!DW3000.checkForIDLE()) delay(10);
  DW3000.softReset();
  delay(200);
  while (!DW3000.checkForIDLE()) delay(10);
  DW3000.init();
  DW3000.setupGPIO();
  DW3000.configureAsTX();
  DW3000.setSenderID(NODE_ID);
  applyAntennaDelay(antennaDelay);
  listenForUwb();
  Serial.printf("Ready: %s (node %u), antenna delay %u\n", HOSTNAME, NODE_ID, antennaDelay);
}

void loop() {
  if (state == IDLE) serviceWifi();
#if DEMO_ROLE == ROLE_SPEAKER
  if (state == IDLE) {
    readSerialCommands();
    updateTone();  // fades out if a reference goes quiet
    static uint32_t printedAt = 0;
    if (millis() - printedAt >= 50) {  // 20 lines a second to the laptop
      printedAt = millis();
      printStatus();
    }
    // Slots every 5 ms: Left, Right, Left, Right, ... and every 10th the baseline.
    if (millis() - lastExchangeAt >= 5) {
      lastExchangeAt = millis();
      slot = (slot + 1) % 10;
      if (slot == 9) {
        if (!refs[0].fresh() || !refs[1].fresh()) return;  // both must be up to relay
        peer = ROLE_LEFT;
        if (!transmit(ROLE_LEFT, RANGE_REQUEST)) { listenForUwb(); return; }
        state = WAIT_RESULT;
        startedAt = millis();
      } else {
        startExchange(refs[slot & 1].node);
      }
      return;
    }
  }
#endif
  // A relayed baseline takes a whole exchange of its own, so allow it longer.
  if (state != IDLE && millis() - startedAt > (state == WAIT_RESULT ? 40u : 20u)) {
#if DEMO_ROLE == ROLE_SPEAKER
    recordRange(state == WAIT_RESULT ? ROLE_LEFT : NODE_ID, state == WAIT_RESULT ? ROLE_RIGHT : peer, false, 0);
#endif  // Left just drops a timed-out baseline; the Speaker times out on its own.
    listenForUwb();
    return;
  }
  const int status = DW3000.receivedFrameSucc();
  if (!status) return;
  if (status != 1) { rearmReceiver(); return; }
  handleFrame();
}
