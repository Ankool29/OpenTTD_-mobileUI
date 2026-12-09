/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/gpl-2.0>.
 */

/** @file touch_confirm_gui.cpp Confirmation bar for construction made with a finger. */

#include "stdafx.h"
#include "touch_confirm.h"
#include "window_gui.h"
#include "window_func.h"
#include "strings_func.h"
#include "tilehighlight_type.h"
#include "tilehighlight_func.h"
#include "zoom_func.h"
#include "viewport_func.h"
#include "settings_type.h"
#include "gfx_func.h"

#include "table/strings.h"

#include "safeguards.h"

extern TileHighlightData _thd;

/** Widgets of the confirmation bar. */
enum TouchConfirmWidgets : WidgetID {
	WID_TC_CANCEL, ///< Drop the proposed construction.
	WID_TC_INFO, ///< Cost or error message.
	WID_TC_CONFIRM, ///< Execute the proposed construction.
};

static TouchCaptureMode _touch_capture_mode = TouchCaptureMode::Off;

/**
 * Set how construction commands are handled while the touch layer replays a gesture.
 * @param mode The new mode.
 */
void SetTouchCaptureMode(TouchCaptureMode mode)
{
	_touch_capture_mode = mode;
}

/**
 * Should construction commands be captured instead of executed right now?
 * @return True when a touch gesture is being replayed with capture enabled.
 */
bool IsTouchCaptureActive()
{
	if (_touch_capture_mode == TouchCaptureMode::Confirm && !_settings_client.gui.touch_confirm_build) return false;
	return _touch_capture_mode != TouchCaptureMode::Off;
}

static constexpr std::initializer_list<NWidgetPart> _nested_touch_confirm_widgets = {
	NWidget(WWT_PANEL, Colours::Grey),
		NWidget(NWID_HORIZONTAL), SetPIP(0, WidgetDimensions::unscaled.hsep_wide, 0), SetPadding(WidgetDimensions::unscaled.hsep_normal),
			NWidget(WWT_PUSHTXTBTN, Colours::Red, WID_TC_CANCEL), SetMinimalSize(64, 22), SetFill(0, 1), SetStringTip(STR_TOUCH_CONFIRM_CANCEL, STR_TOUCH_CONFIRM_CANCEL_TOOLTIP),
			NWidget(WWT_EMPTY, Colours::Invalid, WID_TC_INFO), SetMinimalSize(110, 22), SetFill(1, 1),
			NWidget(WWT_PUSHTXTBTN, Colours::Green, WID_TC_CONFIRM), SetMinimalSize(64, 22), SetFill(0, 1), SetStringTip(STR_TOUCH_CONFIRM_BUILD, STR_TOUCH_CONFIRM_BUILD_TOOLTIP),
		EndContainer(),
	EndContainer(),
};

/** Non-modal bar holding the captured construction until the player decides. */
struct TouchConfirmWindow : Window {
	std::vector<std::function<bool()>> commands; ///< Captured commands, in posting order.
	Money total_cost = 0; ///< Sum of the estimated costs.
	std::string error; ///< First error message of the estimate, empty when everything can be built.

	TouchConfirmWindow(WindowDesc &desc) : Window(desc)
	{
		this->InitNested(0);
		/* Keep the proposed selection on screen until a decision is made. */
		_thd.freeze = true;
	}

	void Close([[maybe_unused]] int data = 0) override
	{
		_thd.freeze = false;
		/* Let the highlight follow the cursor again. */
		UpdateTileSelection();
		MarkWholeScreenDirty();
		this->Window::Close();
	}

	Point OnInitialPosition(int16_t sm_width, int16_t sm_height, [[maybe_unused]] int window_number) override
	{
		return this->CalculatePosition(sm_width, sm_height);
	}

	Point CalculatePosition(int width, int height) const
	{
		int bottom = _screen.height;
		const Window *statusbar = FindWindowById(WindowClass::Statusbar, 0);
		if (statusbar != nullptr) bottom = statusbar->top;
		Point pt;
		pt.x = std::max(0, (_screen.width - width) / 2);
		pt.y = std::max(0, bottom - height - ScaleGUITrad(4));
		return pt;
	}

	void FindWindowPlacementAndResize(int, int, bool) override
	{
		Point pt = this->CalculatePosition(this->width, this->height);
		this->left = pt.x;
		this->top = pt.y;
		this->SetDirty();
	}

	void Add(CommandCost &&estimate, std::function<bool()> &&execute)
	{
		this->commands.push_back(std::move(execute));
		if (estimate.Succeeded()) {
			this->total_cost += estimate.GetCost();
		} else if (this->error.empty()) {
			EncodedString &message = estimate.GetEncodedMessage();
			this->error = !message.empty() ? message.GetDecodedString() : GetString(estimate.GetErrorMessage());
		}
		this->SetWidgetDisabledState(WID_TC_CONFIRM, !this->error.empty());
		this->SetDirty();
	}

	void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		if (widget != WID_TC_INFO) return;

		std::string text;
		if (!this->error.empty()) {
			text = GetString(STR_TOUCH_CONFIRM_ERROR, this->error);
		} else if (this->total_cost < 0) {
			text = GetString(STR_TOUCH_CONFIRM_INCOME, -this->total_cost);
		} else {
			text = GetString(STR_TOUCH_CONFIRM_COST, this->total_cost);
		}
		DrawStringMultiLine(r, text, TextColour::FromString, {AlignmentH::Centre, AlignmentV::Middle});
	}

	void OnClick([[maybe_unused]] Point pt, WidgetID widget, [[maybe_unused]] int click_count) override
	{
		switch (widget) {
			case WID_TC_CANCEL:
				this->Close();
				break;

			case WID_TC_CONFIRM: {
				std::vector<std::function<bool()>> to_run = std::move(this->commands);
				this->commands.clear();
				this->Close();
				for (auto &command : to_run) command();
				break;
			}
		}
	}
};

static WindowDesc _touch_confirm_desc(
	WindowPosition::Manual, {}, 0, 0,
	WindowClass::TouchConfirm, WindowClass::None,
	{},
	_nested_touch_confirm_widgets
);

/**
 * Hold a construction command posted during a touch gesture.
 * @param estimate Result of the command in estimate-only mode.
 * @param execute Posts the command exactly as it was requested.
 */
void TouchCaptureCommand(CommandCost &&estimate, std::function<bool()> &&execute)
{
	if (_touch_capture_mode == TouchCaptureMode::Discard) return;

	TouchConfirmWindow *w = dynamic_cast<TouchConfirmWindow *>(FindWindowById(WindowClass::TouchConfirm, 0));
	if (w == nullptr) w = new TouchConfirmWindow(_touch_confirm_desc);
	w->Add(std::move(estimate), std::move(execute));
}

/**
 * Is a construction waiting for confirmation?
 * @return True when the confirmation bar is open.
 */
bool IsTouchConfirmPending()
{
	return FindWindowById(WindowClass::TouchConfirm, 0) != nullptr;
}

/** Drop any construction waiting for confirmation. */
void CancelTouchConfirm()
{
	CloseWindowById(WindowClass::TouchConfirm, 0);
}
