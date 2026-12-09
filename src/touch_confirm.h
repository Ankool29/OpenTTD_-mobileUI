/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/gpl-2.0>.
 */

/**
 * @file touch_confirm.h "Aim, then confirm" for construction made with a finger.
 *
 * While the touch layer replays a finger gesture on a viewport with a
 * construction tool active, construction commands posted by the local player
 * are captured instead of executed. The tile selection stays visible and a
 * bar shows the estimated cost with Cancel / Build buttons. Build replays the
 * captured commands unchanged; Cancel drops them.
 */

#ifndef TOUCH_CONFIRM_H
#define TOUCH_CONFIRM_H

#include "command_type.h"
#include <functional>

/** What to do with construction commands posted while the touch layer handles a gesture. */
enum class TouchCaptureMode : uint8_t {
	Off, ///< Execute normally.
	Confirm, ///< Hold them and ask the player for confirmation.
	Discard, ///< Drop them silently (gesture cancelled by a second finger).
};

void SetTouchCaptureMode(TouchCaptureMode mode);
bool IsTouchCaptureActive();
void TouchCaptureCommand(CommandCost &&estimate, std::function<bool()> &&execute);

bool IsTouchConfirmPending();
void CancelTouchConfirm();

#endif /* TOUCH_CONFIRM_H */
