#ifdef BOARD_TOUCH349

#include "Noise.h"
#include <Preferences.h>
#include <esp_heap_caps.h>
#include <math.h>
#include "../../../core/Board.h"
#include "../../../core/Watchdog.h"
#include "../../../core/state.h"
#include "Radio.h"
#include "Settings.h"
#include "Theme.h"
#include "Vfd.h"

using namespace vfd;

// ---------------------------------------------------------------------------------------------------------------------
// The curve
// ---------------------------------------------------------------------------------------------------------------------

static constexpr float F_LO = 30, F_HI = 16000;  // centers of the first and last band
static constexpr float RANGE_DB = 60;            // a band at the bottom of its bar is this much below one at the top

enum Preset : uint8_t { WHITE, PINK, BROWN, CUSTOM };
static const char *const PRESET_EN[] = { "WHITE", "PINK", "BROWN", "CUSTOM" };
static const char *const PRESET_TR[] = { "BEYAZ", "PEMBE", "KAHVE", "ÖZEL" };

static uint8_t curve[NOISE_BANDS];  // 0..100 per band, 0 = that band is silent
static volatile uint32_t curve_gen = 1;
static uint8_t preset = PINK;

static const uint8_t SLEEP_STEPS[] = { 0, 15, 30, 60, 90 };  // minutes, 0 = off
static uint8_t sleep_min = 0;
static uint32_t sleep_end_ms = 0;  // 0 = no countdown

static Preferences prefs;

static float bandHz(int i) { return F_LO * powf(F_HI / F_LO, (float)i / (NOISE_BANDS - 1)); }

static void setPreset(uint8_t p)
{
  preset = p;
  for (int i = 0; i < NOISE_BANDS; i++) {
    // amplitude slope per octave: white 0 dB, pink -3 dB (power halves per octave), brown -6 dB
    float slope = p == WHITE ? 0 : p == PINK ? 10 : 20;
    float db = -slope * log10f(bandHz(i) / F_LO);
    curve[i] = (uint8_t)constrain((int)lroundf(100 * (1 + db / RANGE_DB)), 1, 100);
  }
  curve_gen = curve_gen + 1;
}

// The preset's index into the name tables. Not min<int>(preset, CUSTOM): that binds a reference to converted
// temporaries, and GCC read a wrong index from it (the title showed WHITE whatever the preset).
static int presetIndex() { return preset < CUSTOM ? preset : CUSTOM; }

static void save()
{
  prefs.putBytes("curve", curve, sizeof(curve));
  prefs.putUChar("preset", preset);
  prefs.putUChar("sleep", sleep_min);
}

// ---------------------------------------------------------------------------------------------------------------------
// The sound: 4096-point inverse FFTs of random-phase spectra, sine-windowed and overlapped by half (the squared windows
// add up to one, so the loudness stays even). One complex IFFT gives two frames: its real and imaginary parts are two
// independent noises with the same spectrum. All of this runs in the radio task.
// ---------------------------------------------------------------------------------------------------------------------

static constexpr int N = 4096, HOP = N / 2, LOG2N = 12;
static constexpr float RATE = 48000;
static constexpr float TARGET = 5500;  // output RMS at full volume (beeps peak near 9000)

static float *re = nullptr, *im = nullptr;  // the spectrum, then the two frames
static float *tw_c = nullptr, *tw_s = nullptr;  // e^(+2 pi i k / N), k < N/2
static float *win = nullptr;    // sine window, N
static float *mag = nullptr;    // amplitude per bin, 0..N/2
static float *tail = nullptr;   // second half of the last windowed frame
static float *blk = nullptr;    // the hop being played
static uint16_t *rev = nullptr; // bit reversal
static int blk_pos = HOP;
static bool spare = false;      // im holds a frame not played yet
static uint32_t mag_gen = 0;
static uint32_t rng = 0x12345678;

static volatile float fade = 0, fade_to = 0, fade_step = 0;  // 0..1, per sample
static volatile bool stopping = false;
static float vol_g = 0;

static inline uint32_t xorshift()
{
  rng ^= rng << 13;
  rng ^= rng >> 17;
  rng ^= rng << 5;
  return rng;
}

static bool engineAlloc()
{
  if (re) return true;
  auto get = [](size_t bytes) { return heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); };
  re = (float *)get(N * 4);
  im = (float *)get(N * 4);
  tw_c = (float *)get(N / 2 * 4);
  tw_s = (float *)get(N / 2 * 4);
  win = (float *)get(N * 4);
  mag = (float *)get((N / 2 + 1) * 4);
  tail = (float *)get(HOP * 4);
  blk = (float *)get(HOP * 4);
  rev = (uint16_t *)get(N * 2);
  if (!re || !im || !tw_c || !tw_s || !win || !mag || !tail || !blk || !rev) {
    Serial.println("noise: out of memory");
    re = nullptr;  // (the rest stays allocated; this is not retried)
    return false;
  }
  for (int k = 0; k < N / 2; k++) {
    tw_c[k] = cosf(2 * PI * k / N);
    tw_s[k] = sinf(2 * PI * k / N);
  }
  for (int n = 0; n < N; n++) {
    win[n] = sinf(PI * (n + 0.5f) / N);
    int r = 0;
    for (int b = 0; b < LOG2N; b++) r |= ((n >> b) & 1) << (LOG2N - 1 - b);
    rev[n] = r;
  }
  memset(tail, 0, HOP * 4);
  rng ^= esp_random();
  return true;
}

// In-place inverse complex FFT (no 1/N), radix 2.
static void ifft()
{
  for (int i = 0; i < N; i++) {
    int j = rev[i];
    if (j > i) {
      float t = re[i]; re[i] = re[j]; re[j] = t;
      t = im[i]; im[i] = im[j]; im[j] = t;
    }
  }
  for (int len = 2; len <= N; len <<= 1) {
    int half = len >> 1, step = N / len;
    for (int i = 0; i < N; i += len) {
      for (int k = 0; k < half; k++) {
        float wr = tw_c[k * step], wi = tw_s[k * step];
        int a = i + k, b = a + half;
        float xr = re[b] * wr - im[b] * wi;
        float xi = re[b] * wi + im[b] * wr;
        re[b] = re[a] - xr;
        im[b] = im[a] - xi;
        re[a] += xr;
        im[a] += xi;
      }
    }
  }
}

// Amplitude of every bin from the curve (interpolated along log frequency), scaled so any curve plays at TARGET RMS.
static void buildMag()
{
  uint8_t c[NOISE_BANDS];
  memcpy(c, curve, sizeof(c));
  mag_gen = curve_gen;
  float amp[NOISE_BANDS];
  for (int i = 0; i < NOISE_BANDS; i++) amp[i] = c[i] ? powf(10, (c[i] / 100.0f - 1) * RANGE_DB / 20) : 0;
  float span = logf(F_HI / F_LO), power = 0;
  mag[0] = mag[N / 2] = 0;
  for (int k = 1; k < N / 2; k++) {
    float f = k * RATE / N;
    float m = 0;
    if (f >= 20 && f <= 18000) {
      float b = constrain(logf(f / F_LO) / span * (NOISE_BANDS - 1), 0.0f, (float)(NOISE_BANDS - 1));
      int i = min((int)b, NOISE_BANDS - 2);
      float t = b - i;
      m = amp[i] * (1 - t) + amp[i + 1] * t;
    }
    mag[k] = m;
    power += m * m;
  }
  float scale = power > 0 ? 1 / sqrtf(power) : 0;  // each output part has variance sum(mag^2) (both halves, / 2)
  for (int k = 1; k < N / 2; k++) mag[k] *= scale;
}

static void synth()
{
  if (mag_gen != curve_gen) buildMag();
  re[0] = im[0] = re[N / 2] = im[N / 2] = 0;
  for (int k = 1; k < N / 2; k++) {
    float m = mag[k];
    // two independent random phases for +k and -k, from the twiddle table (k = phase index into a full turn)
    uint32_t r = xorshift();
    int p1 = r & (N - 1), p2 = (r >> 12) & (N - 1);
    float c1 = p1 < N / 2 ? tw_c[p1] : -tw_c[p1 - N / 2], s1 = p1 < N / 2 ? tw_s[p1] : -tw_s[p1 - N / 2];
    float c2 = p2 < N / 2 ? tw_c[p2] : -tw_c[p2 - N / 2], s2 = p2 < N / 2 ? tw_s[p2] : -tw_s[p2 - N / 2];
    re[k] = m * c1;
    im[k] = m * s1;
    re[N - k] = m * c2;
    im[N - k] = m * s2;
  }
  ifft();
}

static void nextHop()
{
  const float *frame;
  if (!spare) {
    synth();
    frame = re;
    spare = true;
  } else {
    frame = im;
    spare = false;
  }
  for (int n = 0; n < HOP; n++) {
    blk[n] = tail[n] + frame[n] * win[n];
    tail[n] = frame[HOP + n] * win[HOP + n];
  }
}

static bool noiseFill(int16_t *stereo, int frames)
{
  float v = Radio_Volume() / 100.0f;
  float target = TARGET * v * v;  // the same square-law feel as the stream and the beeps
  vol_g += (target - vol_g) * 0.1f;
  float f = fade, to = fade_to, st = fade_step;
  for (int n = 0; n < frames; n++) {
    if (blk_pos >= HOP) {
      nextHop();
      blk_pos = 0;
    }
    if (f < to) f = min(to, f + st);
    else if (f > to) f = max(to, f - st);
    int s = (int)(blk[blk_pos++] * vol_g * f);
    stereo[2 * n] = stereo[2 * n + 1] = (int16_t)constrain(s, -32767, 32767);
  }
  fade = f;
  if (stopping && f <= 0) {
    stopping = false;
    return false;
  }
  return true;
}

static void fadeTo(float to, float seconds)
{
  fade_step = 1 / (seconds * RATE);
  fade_to = to;
}

bool Noise_On() { return Radio_Source() == noiseFill && !stopping; }

void Noise_Start()
{
  if (Noise_On() || !engineAlloc()) return;
  if (Radio_On()) Radio_Stop();
  if (Radio_Source() != noiseFill) {  // not still fading out: start from silence
    fade = 0;
    vol_g = 0;
  }
  stopping = false;
  fadeTo(1, 1.5f);
  Radio_SetSource(noiseFill);
  sleep_end_ms = sleep_min ? millis() + sleep_min * 60000UL : 0;
  state.dirty = true;
}

static void stopWithFade(float seconds)
{
  if (!Noise_On()) return;
  fadeTo(0, seconds);
  stopping = true;
  sleep_end_ms = 0;
  state.dirty = true;
}

void Noise_Stop() { stopWithFade(0.4f); }

// ---------------------------------------------------------------------------------------------------------------------
// The page
// ---------------------------------------------------------------------------------------------------------------------

static bool editing = false;
static int last_band = -1, last_level = 0;
static float shimmer[NOISE_BANDS];

static constexpr int BAR_X0 = 16, BAR_Y0 = 32, BAR_Y1 = 144;  // bars area (x1 depends on the mode)
static constexpr int KEY_X = 532, KEY_W = 92, KEY_Y0 = 10, KEY_H = 34, KEY_GAP = 4;  // draw mode keys
static constexpr int SLEEP_X = 420;  // taps right of this, above the bars, change the sleep time

static int barX1() { return editing ? KEY_X - 14 : W - 16; }

static void bandSpan(int i, int &x, int &w)
{
  int x0 = BAR_X0, x1 = barX1();
  float pitch = (float)(x1 - x0) / NOISE_BANDS;
  x = x0 + (int)(i * pitch);
  w = max(2, (int)(pitch * 0.72f));
}

void Noise_Begin()
{
  prefs.begin("noise", false);
  preset = prefs.getUChar("preset", PINK);
  sleep_min = prefs.getUChar("sleep", 0);
  if (prefs.getBytes("curve", curve, sizeof(curve)) != sizeof(curve)) setPreset(preset <= BROWN ? preset : PINK);
  curve_gen = curve_gen + 1;
}

// Kept in RTC memory through a restart nobody asked for (a crash, a watchdog, a stuck main loop): the noise comes back
// on by itself, with what was left of the sleep timer and the screen as dark as it was, so a night is not cut short.
struct Resume {
  uint32_t magic;          // RESUME_MAGIC while the noise plays
  uint32_t sleep_left_ms;  // 0 = no countdown
  uint32_t screen_off;
};
static RTC_NOINIT_ATTR Resume resume;
static const uint32_t RESUME_MAGIC = 0x4E015E01;

static void resumeTick()
{
  static bool checked = false;
  if (!checked) {
    if (!Radio_Ready() || millis() < 3000) return;  // let the boot settle; until then the saved state stays as it was
    checked = true;
    if (resume.magic == RESUME_MAGIC && Watchdog_Unplanned()) {
      uint32_t left = resume.sleep_left_ms;
      bool dark = resume.screen_off == 1;
      Serial.printf("noise: back on after an unplanned restart (sleep %u s left)\n", (unsigned)(left / 1000));
      Noise_Start();
      sleep_end_ms = left ? millis() + left : 0;
      if (dark) board().setDisplayOn(false);
    }
  }
  if (Noise_On()) {
    int32_t left = sleep_end_ms ? (int32_t)(sleep_end_ms - millis()) : 0;
    resume.sleep_left_ms = left > 0 ? left : 0;
    resume.screen_off = board().displayOn() == 0;
    resume.magic = RESUME_MAGIC;
  } else {
    resume.magic = 0;
  }
}

void Noise_Tick()
{
  resumeTick();
  if (sleep_end_ms && Noise_On() && (int32_t)(millis() - sleep_end_ms) >= 0) {
    stopWithFade(30);  // a slow fade, so it does not wake anyone
  }
  static bool was_on = false;
  bool on = Noise_On();
  if (on != was_on) {
    was_on = on;
    state.dirty = true;
  }
}

bool Noise_Editing() { return editing; }

void Noise_Leave()
{
  if (!editing) return;
  editing = false;
  save();
}

static String sleepLabel()
{
  if (!sleep_min) return L("SLEEP OFF", "UYKU YOK");
  if (sleep_end_ms && Noise_On()) {
    int left = max(1, (int)((sleep_end_ms - millis() + 59999) / 60000));
    return String(L("SLEEP ", "UYKU ")) + left + L(" MIN", " DK");
  }
  return String(L("SLEEP ", "UYKU ")) + sleep_min + L(" MIN", " DK");
}

static void drawKey(int i, const char *label, bool lit)
{
  int y = KEY_Y0 + i * (KEY_H + KEY_GAP);
  bool c64 = theme::current() == theme::C64;
  rect(KEY_X, y, KEY_W, KEY_H, lit ? (c64 ? DIM : HALO) : (c64 ? HALO : GHOST));
  frame(KEY_X, y, KEY_W, KEY_H, lit ? LIT : DIM);
  int tw = textWidth(label, 2);
  text(label, KEY_X + (KEY_W - tw) / 2, y + (KEY_H - 14) / 2, 2, lit ? HOT_INK : LIT_INK);
}

void Noise_Draw()
{
  clear();
  bool on = Noise_On();
  bool tr = settings::tr();

  String title = String(L("NOISE: ", "GÜRÜLTÜ: ")) + (tr ? PRESET_TR : PRESET_EN)[presetIndex()];
  text(editing ? L("DRAW THE SOUND", "SESİ ÇİZ") : title.c_str(), BAR_X0, 10, 2, editing ? HOT_INK : LIT_INK);
  if (!editing) {
    String s = sleepLabel();
    text(s.c_str(), W - 16 - textWidth(s.c_str(), 2), 10, 2, sleep_end_ms && on ? HOT_INK : DIM_INK);
  }

  // the bars: unlit column, then the level from the bottom; while playing they shimmer a little
  int h = BAR_Y1 - BAR_Y0;
  for (int i = 0; i < NOISE_BANDS; i++) {
    int x, w;
    bandSpan(i, x, w);
    if (on) shimmer[i] += ((esp_random() & 0xff) / 255.0f - shimmer[i]) * 0.35f;
    float lv = curve[i] / 100.0f * (on && !editing ? 0.9f + 0.1f * shimmer[i] : 1);
    int lh = curve[i] ? max(2, (int)(lv * h)) : 0;
    rect(x, BAR_Y0, w, h, GHOST);
    if (!lh) continue;
    uint16_t c = on || editing ? LIT : DIM;
    if (style().glow && (on || editing)) rect(x - 1, BAR_Y1 - lh - 1, w + 2, lh + 1, HALO);
    rect(x, BAR_Y1 - lh, w, lh, c);
    rect(x, BAR_Y1 - lh, w, 2, on || editing ? HOT : DIM);  // the cap
  }

  // frequency marks under the bars
  static const float MARKS[] = { 50, 200, 1000, 5000, 15000 };
  static const char *const MARK_TXT[] = { "50", "200", "1K", "5K", "15K" };
  float span = logf(F_HI / F_LO);
  for (int m = 0; m < 5; m++) {
    float b = logf(MARKS[m] / F_LO) / span * (NOISE_BANDS - 1);
    int x, w;
    bandSpan((int)b, x, w);
    int tw = textWidth(MARK_TXT[m], 2);
    text(MARK_TXT[m], constrain(x + w / 2 - tw / 2, BAR_X0, barX1() - tw), 150, 2, DIM_INK);
  }

  if (editing) {
    drawKey(0, L("WHITE", "BEYAZ"), preset == WHITE);
    drawKey(1, L("PINK", "PEMBE"), preset == PINK);
    drawKey(2, L("BROWN", "KAHVE"), preset == BROWN);
    drawKey(3, L("DONE", "TAMAM"), false);
  } else if (!on) {
    const char *hint = L("TAP: PLAY   HOLD: DRAW", "DOKUN: ÇAL   BASILI: ÇİZ");
    int tw = textWidth(hint, 2);
    rect(W / 2 - tw / 2 - 8, 80, tw + 16, 24, BG);
    text(hint, W / 2 - tw / 2, 85, 2, LIT_INK);
  }
}

uint32_t Noise_FrameMs() { return Noise_On() || editing ? 80 : 1000; }

// Paints the band under x to the level at y; a fast finger skips bands, so the ones between are filled in a line.
static void paint(int x, int y)
{
  int x0 = BAR_X0, x1 = barX1();
  if (x < x0 - 8 || x > x1 + 8) return;
  int band = constrain((int)((float)(x - x0) / (x1 - x0) * NOISE_BANDS), 0, NOISE_BANDS - 1);
  int level = constrain((BAR_Y1 - y) * 100 / (BAR_Y1 - BAR_Y0), 0, 100);
  if (last_band < 0) {
    curve[band] = level;
  } else {
    int a = last_band, b = band;
    for (int i = min(a, b); i <= max(a, b); i++) {
      float t = a == b ? 1 : (float)(i - a) / (b - a);
      curve[i] = (uint8_t)lroundf(last_level + (level - last_level) * t);
    }
  }
  last_band = band;
  last_level = level;
  preset = CUSTOM;
  curve_gen = curve_gen + 1;
  state.dirty = true;
}

bool Noise_TouchDown(int x, int y)
{
  if (!editing || x >= KEY_X - 10) return false;  // the keys get a normal tap
  last_band = -1;
  paint(x, y);
  return true;
}

void Noise_TouchMove(int x, int y)
{
  if (editing && last_band >= 0) paint(x, y);
}

void Noise_Tap(int x, int y)
{
  if (editing) {
    if (x < KEY_X - 10) return;
    int i = (y - KEY_Y0) / (KEY_H + KEY_GAP);
    if (i >= 0 && i <= 2) {
      setPreset(i);
      Radio_Beep(1046, 30);
    } else if (i == 3) {
      Noise_Leave();
      Radio_Beep(523, 40);
    }
    state.dirty = true;
    return;
  }
  if (y < BAR_Y0 && x > SLEEP_X) {  // the sleep time: off, 15, 30, 60, 90 minutes
    int k = 0;
    for (int i = 0; i < (int)sizeof(SLEEP_STEPS); i++)
      if (SLEEP_STEPS[i] == sleep_min) k = i;
    sleep_min = SLEEP_STEPS[(k + 1) % sizeof(SLEEP_STEPS)];
    sleep_end_ms = sleep_min && Noise_On() ? millis() + sleep_min * 60000UL : 0;
    prefs.putUChar("sleep", sleep_min);
    if (!Noise_On()) Radio_Beep(880, 30);
    state.dirty = true;
    return;
  }
  if (Noise_On()) Noise_Stop();
  else Noise_Start();
}

void Noise_Hold(int, int)
{
  if (editing) return;
  editing = true;
  last_band = -1;
  if (!Noise_On()) Noise_Start();  // hear the curve while drawing it
  Radio_Beep(880, 40);
  state.dirty = true;
}

String Noise_Command(const String &arg)
{
  if (arg == "on") Noise_Start();
  else if (arg == "off") Noise_Stop();
  else if (arg == "toggle") Noise_On() ? Noise_Stop() : Noise_Start();
  else if (arg == "white" || arg == "pink" || arg == "brown") {
    setPreset(arg == "white" ? WHITE : arg == "pink" ? PINK : BROWN);
    save();
  } else if (arg.startsWith("sleep=")) {
    sleep_min = constrain(arg.substring(6).toInt(), 0, 240);
    sleep_end_ms = sleep_min && Noise_On() ? millis() + sleep_min * 60000UL : 0;
    prefs.putUChar("sleep", sleep_min);
  }
  state.dirty = true;
  String json = String("{\"on\":") + (Noise_On() ? "true" : "false") + ",\"preset\":\"" + PRESET_EN[presetIndex()] +
                "\",\"sleep\":" + sleep_min + ",\"curve\":[";
  for (int i = 0; i < NOISE_BANDS; i++) json += String(i ? "," : "") + curve[i];
  return json + "]}";
}

#endif
