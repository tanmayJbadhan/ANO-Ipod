#pragma once

#include <stdint.h>
#include "Arduino_GFX_Library.h"
#include "Landscape.h"
#include "Input.h"
#include "TouchInput.h"

// White Heron+++ - White Heron++ pipelined: White Heron's soft half-size land with a sharp heron.
//
// The same four lands, story and rules as White Heron (Crane), drawn the
// same way at 228 x 140, then enlarged to the full 456 x 280 screen with an
// edge-keeping filter; the heron, rings, lanterns and all text are drawn on
// top at full size with smooth edges. The heron is redrawn after photographs
// of a grey heron in flight, glides as well as beats her wings, and the
// water is part of the flight: her reflection, a wake of rings when she
// skims it, spray when a wingtip or a dip touches it, a take-off from it,
// and - when the wind is gone - a landing on it rather than a fall.
//
// Controls:  LEFT / RIGHT or wheel  turn        UP / DOWN  climb / dive
//            SELECT  pause                      title: SELECT fly, UP back
namespace CranePPP {

bool enter(LandscapeGFX *gfx, Arduino_GFX *panel); // false if out of memory
void exit();
bool active();
void frame(Input &input, TouchInput &touch, int32_t wheel);
void key(const InputEvent &ev);
void pause();
bool wantsExit();
bool wantsAudioPower();
const uint16_t *frameBuffer(); // 228 x 140 RGB565, for screenshots
void benchAutopilot();         // USB bench command only: a pilot flies (toggles)

} // namespace CranePPP
