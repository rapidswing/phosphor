#pragma once

// Noise generator page, after ChromaDoze: the sound is shaped by a curve of 32 bands across the frequencies (30 Hz on the
// left, 16 kHz on the right), drawn with a finger. The noise is made on the board: random-phase spectra turned into
// sound by an inverse FFT, windowed and overlapped, so it never loops. White, pink and brown presets, and a sleep timer
// that fades it out. It plays through the radio's speaker path (Radio_SetSource); starting the radio or the alarm stops it.
//
// On the page: tap = play / stop, tap SLEEP (top right) = next sleep time, hold = draw mode. In draw mode a finger on the
// bars paints the curve (no page swipes there); the keys on the right pick a preset or end draw mode (DONE).

#include <Arduino.h>

static constexpr int NOISE_BANDS = 32;

void Noise_Begin();  // loads the saved curve, preset and sleep time
void Noise_Tick();   // sleep timer; every loop
void Noise_Draw();
uint32_t Noise_FrameMs();

void Noise_Tap(int x, int y);
void Noise_Hold(int x, int y);
// Draw mode: a finger touching down on the bars (true = painting, the touch makes no tap or swipe), then its moves.
bool Noise_TouchDown(int x, int y);
void Noise_TouchMove(int x, int y);
bool Noise_Editing();
void Noise_Leave();  // the page was left: ends draw mode (keeps the curve)

void Noise_Start();
void Noise_Stop();
bool Noise_On();

// HTTP /cmd name=noise: on | off | toggle | white | pink | brown | sleep=<minutes>. Answers with the state as JSON.
String Noise_Command(const String &arg);
const char *Noise_PresetName();  // "white" | "pink" | "brown" | "custom" (a drawn curve)
int Noise_SleepMin();            // 0 = no sleep timer
