/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/gpl-2.0>.
 */

/**
 * @file touch_input.h Finger gestures for touch screens.
 *
 * The video driver feeds raw finger events in screen pixels; this layer turns
 * them into what a player expects on a phone:
 * - map, no tool: drag pans, tap clicks, long press shows the land information;
 * - map, construction tool: tap places, drag draws, the result waits for confirmation;
 * - windows: tap clicks, drag on a list scrolls it, drag elsewhere drags
 *   (captions, sliders, scrollbars), long press is a right click (help tooltip);
 * - two fingers anywhere on the map: pan and pinch zoom; a second finger also
 *   cancels whatever the first one was drawing.
 */

#ifndef TOUCH_INPUT_H
#define TOUCH_INPUT_H

#include <cstdint>
#include <string_view>

void TouchFingerDown(uint64_t finger, int x, int y);
void TouchFingerMove(uint64_t finger, int x, int y);
void TouchFingerUp(uint64_t finger, int x, int y);
void TouchCancelAll();
void TouchTick();
bool TouchIsActive();
bool TouchWasLastInput();
void TouchNotifyMouse();
void TouchQueueTestLine(std::string_view line);
uint GetTouchTargetSize();
uint GetTouchRowHeight(uint height);

#endif /* TOUCH_INPUT_H */
