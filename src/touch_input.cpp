/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/gpl-2.0>.
 */

/** @file touch_input.cpp Finger gestures for touch screens. */

#include "stdafx.h"
#include "touch_input.h"
#include "touch_confirm.h"
#include "gfx_func.h"
#include "window_gui.h"
#include "window_func.h"
#include "viewport_func.h"
#include "tilehighlight_type.h"
#include "map_func.h"
#include "gui.h"
#include "openttd.h"
#include "progress.h"
#include "zoom_func.h"
#include "settings_type.h"
#include "widgets/smallmap_widget.h"
#include "core/math_func.hpp"
#include "console_func.h"
#include "core/string_consumer.hpp"

#include <chrono>
#include <deque>
#include <cmath>

#include "safeguards.h"

extern TileHighlightData _thd;

using TouchClock = std::chrono::steady_clock;

/** How long a finger must stay still to make a long press. */
static constexpr auto LONG_PRESS_TIME = std::chrono::milliseconds(450);
/** How long a finger must stay still on the map, with a construction tool, before drawing starts anyway. */
static constexpr auto TOOL_HOLD_TIME = std::chrono::milliseconds(150);
/** Distance ratio between two fingers that makes one zoom step. */
static constexpr float PINCH_STEP = 1.35f;

/** What the first finger landed on. */
enum class TouchTarget : uint8_t {
	None, ///< Nothing (outside every window, or a modal progress is running).
	Map, ///< A viewport without construction tool.
	MapTool, ///< A viewport while a construction/selection tool is active.
	Ui, ///< Any other part of a window.
	UiList, ///< A widget with an attached scrollbar (lists).
	UiBody, ///< A part of a window that does nothing when dragged (background, frames, labels): dragging moves the window.
};

/** What the gesture currently does. */
enum class TouchState : uint8_t {
	Idle, ///< No finger.
	Undecided, ///< One finger is down, nothing sent to the game yet.
	MapPan, ///< One finger drags the map.
	ListScroll, ///< One finger scrolls a list.
	WindowMove, ///< One finger moves a window.
	MouseDrag, ///< The left mouse button is held down for the finger (window drag, slider, scrollbar).
	ToolDrag, ///< The left mouse button is held down on the map with a tool (drawing).
	TwoFingers, ///< Pan and pinch zoom.
	Ignore, ///< Gesture finished or cancelled; wait until every finger is lifted.
};

/** A finger on the screen. */
struct TouchFinger {
	uint64_t id = 0; ///< SDL finger identifier.
	Point start{}; ///< Where it touched the screen.
	Point last{}; ///< Last processed position.
};

static TouchFinger _fingers[2]; ///< The first two fingers; more are ignored.
static int _finger_count = 0; ///< How many of #_fingers are in use.
static TouchState _state = TouchState::Idle;
static TouchTarget _target = TouchTarget::None;
static TouchClock::time_point _down_time;

static WindowClass _target_class = WindowClass::Invalid; ///< Window touched by the gesture.
static WindowNumber _target_number{};
static WidgetID _list_widget = INVALID_WIDGET; ///< List scrolled by #TouchState::ListScroll.
static int _list_accumulated = 0; ///< Pixels not yet turned into list rows.

static float _pinch_reference = 0.0f; ///< Distance between the fingers at the last zoom step.

/** Smallest movement that turns a tap into a drag. */
static int TouchSlop()
{
	return std::max(ScaleGUITrad(5), 14);
}

static int Distance(Point a, Point b)
{
	return std::max(std::abs(a.x - b.x), std::abs(a.y - b.y));
}

static float FingerSpread()
{
	float dx = static_cast<float>(_fingers[0].last.x - _fingers[1].last.x);
	float dy = static_cast<float>(_fingers[0].last.y - _fingers[1].last.y);
	return std::sqrt(dx * dx + dy * dy);
}

static Point Midpoint()
{
	return { (_fingers[0].last.x + _fingers[1].last.x) / 2, (_fingers[0].last.y + _fingers[1].last.y) / 2 };
}

static Window *TargetWindow()
{
	if (_target_class == WindowClass::Invalid) return nullptr;
	return FindWindowById(_target_class, _target_number);
}

/** Is a construction or selection tool waiting for a click on the map? */
static bool IsToolActive()
{
	return (_thd.place_mode & HT_DRAG_MASK) != HT_NONE || (_thd.place_mode & HT_VEHICLE) != 0;
}

/* Helpers that drive the regular mouse handling of the game. */

static void SendMove(Point pt)
{
	_cursor.in_window = true;
	_cursor.fix_at = false;
	_cursor.UpdateCursorPosition(pt.x, pt.y);
	HandleMouseEvents();
}

static void SendLeftDown()
{
	_input_pressed.Set(ControlInput::Left);
	HandleMouseEvents();
}

static void SendLeftUp()
{
	_input_pressed.Reset(ControlInput::Left);
	_input_clicked.Reset(ControlInput::Left);
	HandleMouseEvents();
}

static void SendRightClick()
{
	_input_pressed.Set(ControlInput::Right);
	_input_clicked.Set(ControlInput::Right);
	HandleMouseEvents();
	_input_pressed.Reset(ControlInput::Right);
	HandleMouseEvents();
}

/**
 * Press, and possibly release, the left button with construction commands captured.
 * @param release Also release the button.
 */
static void SendToolPress(bool release)
{
	SetTouchCaptureMode(TouchCaptureMode::Confirm);
	SendLeftDown();
	if (release) SendLeftUp();
	SetTouchCaptureMode(TouchCaptureMode::Off);
}

static void SendToolRelease()
{
	SetTouchCaptureMode(TouchCaptureMode::Confirm);
	SendLeftUp();
	SetTouchCaptureMode(TouchCaptureMode::Off);
}

/** Abort a drawing in progress without building anything. */
static void AbortToolDrag()
{
	SetTouchCaptureMode(TouchCaptureMode::Discard);
	SendLeftUp();
	SetTouchCaptureMode(TouchCaptureMode::Off);
}

/** Release whatever the first finger holds, as if the gesture never happened (as far as possible). */
static void AbortFirstFinger()
{
	switch (_state) {
		case TouchState::ToolDrag: AbortToolDrag(); break;
		case TouchState::MouseDrag: SendLeftUp(); break;
		default: break;
	}
}

/**
 * Scroll the view of a window (viewport or small map) so that the content follows the finger.
 * @param w The window.
 * @param dx Finger movement.
 * @param dy Finger movement.
 */
static void PanWindow(Window *w, int dx, int dy)
{
	if (w == nullptr || (dx == 0 && dy == 0)) return;
	if (w->viewport != nullptr) {
		if (w->flags.Test(WindowFlag::DisableVpScroll)) return;
		w->viewport->CancelFollow(*w);
	}
	w->OnScroll({-dx, -dy});
	_cursor.fix_at = false;
}

/**
 * Move a window with a finger. Unlike dragging the title bar, the window may go partly
 * off screen, so the bottom of a window taller than the screen can be reached.
 * @param w The window.
 * @param dx Finger movement.
 * @param dy Finger movement.
 */
static void MoveWindowWithFinger(Window *w, int dx, int dy)
{
	if (w == nullptr || (dx == 0 && dy == 0)) return;
	const int keep = std::max<int>(GetTouchTargetSize(), ScaleGUITrad(24));
	int nx = Clamp(w->left + dx, keep - w->width, _screen.width - keep);
	int ny = Clamp(w->top + dy, keep - w->height, _screen.height - keep);

	w->SetDirty();
	if (w->viewport != nullptr) {
		w->viewport->left += nx - w->left;
		w->viewport->top += ny - w->top;
	}
	w->left = nx;
	w->top = ny;
	w->SetDirty();
}

/** Can this window be panned and zoomed with fingers? */
static bool IsPannable(const Window *w)
{
	return w != nullptr && (w->viewport != nullptr || w->window_class == WindowClass::SmallMap);
}

/**
 * Scroll the list touched by the gesture.
 * @param dy Finger movement in pixels.
 */
static void ScrollList(int dy)
{
	Window *w = TargetWindow();
	if (w == nullptr) return;
	NWidgetCore *nwid = w->GetWidget<NWidgetCore>(_list_widget);
	if (nwid == nullptr || nwid->GetScrollbarIndex() == INVALID_WIDGET) return;
	Scrollbar *sb = w->GetScrollbar(nwid->GetScrollbarIndex());
	if (sb == nullptr) return;

	int row = std::max<int>(nwid->resize_y, 1);
	if (row <= 1) row = std::max(ScaleGUITrad(12), 1);
	_list_accumulated += dy;
	int rows = _list_accumulated / row;
	if (rows == 0) return;
	_list_accumulated -= rows * row;
	if (sb->UpdatePosition(-rows)) {
		w->OnScrollbarScroll(nwid->GetScrollbarIndex());
		w->SetDirty();
	}
}

/**
 * Work out what is below the first finger.
 * @param pt Screen position.
 */
static void ClassifyTarget(Point pt)
{
	_target = TouchTarget::None;
	_target_class = WindowClass::Invalid;
	_list_widget = INVALID_WIDGET;

	Window *w = FindWindowFromPt(pt.x, pt.y);
	if (w == nullptr) return;
	_target_class = w->window_class;
	_target_number = w->window_number;

	if (IsPtInWindowViewport(w, pt.x, pt.y) != nullptr) {
		if (_game_mode == GameMode::Menu || HasModalProgress()) {
			_target = TouchTarget::Ui; // Title screen: let a tap reach the window, no map interaction.
		} else {
			_target = IsToolActive() ? TouchTarget::MapTool : TouchTarget::Map;
		}
		return;
	}

	_target = TouchTarget::Ui;
	if (w->nested_root == nullptr) return;
	NWidgetCore *nwid = w->nested_root->GetWidgetFromPos(pt.x - w->left, pt.y - w->top);

	/* The small map follows the finger like the main map. */
	if (w->window_class == WindowClass::SmallMap && nwid != nullptr && nwid->GetIndex() == WID_SM_MAP) {
		_target = TouchTarget::Map;
		return;
	}

	/* Inert parts of a window: dragging them moves the window. */
	bool movable = w->window_class != WindowClass::MainToolbar && w->window_class != WindowClass::Statusbar && w->window_class != WindowClass::MainWindow;
	if (movable && (nwid == nullptr || ((nwid->type == WWT_PANEL || nwid->type == WWT_FRAME || nwid->type == WWT_LABEL || nwid->type == WWT_TEXT) && nwid->GetScrollbarIndex() == INVALID_WIDGET))) {
		_target = TouchTarget::UiBody;
	}
	if (nwid != nullptr && nwid->GetScrollbarIndex() != INVALID_WIDGET && nwid->GetIndex() >= 0) {
		const Scrollbar *sb = w->GetScrollbar(nwid->GetScrollbarIndex());
		/* Only lists that actually scroll vertically. */
		if (sb != nullptr && nwid->resize_y > 0 && sb->GetCount() > sb->GetCapacity()) {
			_target = TouchTarget::UiList;
			_list_widget = nwid->GetIndex();
			_list_accumulated = 0;
		}
	}
}

/** The first finger moved far enough: start the drag that fits the target. */
static void StartDrag(Point pt)
{
	const TouchFinger &f = _fingers[0];
	switch (_target) {
		case TouchTarget::Map:
			_state = TouchState::MapPan;
			PanWindow(TargetWindow(), pt.x - f.start.x, pt.y - f.start.y);
			break;

		case TouchTarget::UiList:
			_state = TouchState::ListScroll;
			ScrollList(pt.y - f.start.y);
			break;

		case TouchTarget::UiBody:
			_state = TouchState::WindowMove;
			MoveWindowWithFinger(TargetWindow(), pt.x - f.start.x, pt.y - f.start.y);
			break;

		case TouchTarget::MapTool:
			/* Start drawing from where the finger first touched, then follow it. */
			CancelTouchConfirm();
			_state = TouchState::ToolDrag;
			SendMove(f.start);
			SendToolPress(false);
			SendMove(pt);
			break;

		case TouchTarget::Ui:
			_state = TouchState::MouseDrag;
			SendMove(f.start);
			SendLeftDown();
			SendMove(pt);
			break;

		case TouchTarget::None:
			_state = TouchState::Ignore;
			break;
	}
}

/** The first finger was lifted without moving: a tap. */
static void Tap(Point pt)
{
	switch (_target) {
		case TouchTarget::MapTool:
			CancelTouchConfirm();
			SendMove(pt);
			SendToolPress(true);
			break;

		case TouchTarget::Map:
		case TouchTarget::Ui:
		case TouchTarget::UiList:
		case TouchTarget::UiBody:
			SendMove(pt);
			SendLeftDown();
			SendLeftUp();
			break;

		case TouchTarget::None:
			break;
	}
}

/** The first finger stayed still long enough: a long press. */
static void LongPress()
{
	const Point pt = _fingers[0].start;
	switch (_target) {
		case TouchTarget::Map: {
			/* Show what is on this tile. */
			_state = TouchState::Ignore;
			Window *w = TargetWindow();
			if (w == nullptr) return;
			Viewport *vp = IsPtInWindowViewport(w, pt.x, pt.y);
			if (vp == nullptr) return;
			Point tile = TranslateXYToTileCoord(*vp, pt.x, pt.y);
			if (tile.x != -1) ShowLandInfo(TileVirtXY(tile.x, tile.y));
			break;
		}

		case TouchTarget::Ui:
		case TouchTarget::UiList:
		case TouchTarget::UiBody:
			/* Right click shows the help tooltip of buttons. */
			_state = TouchState::Ignore;
			SendMove(pt);
			SendRightClick();
			break;

		default:
			break;
	}
}

/** A second finger arrived: switch to pan and zoom, cancelling the first finger's action. */
static void StartTwoFingers()
{
	AbortFirstFinger();

	Point mid = Midpoint();
	Window *w = FindWindowFromPt(mid.x, mid.y);
	if (!IsPannable(w) || _game_mode == GameMode::Menu) {
		_state = TouchState::Ignore;
		return;
	}
	_target_class = w->window_class;
	_target_number = w->window_number;
	_pinch_reference = FingerSpread();
	_state = TouchState::TwoFingers;
}

static void MoveTwoFingers(Point old_mid)
{
	Window *w = TargetWindow();
	if (w == nullptr) {
		_state = TouchState::Ignore;
		return;
	}

	Point mid = Midpoint();
	PanWindow(w, mid.x - old_mid.x, mid.y - old_mid.y);

	float spread = FingerSpread();
	if (_pinch_reference < 1.0f) {
		_pinch_reference = spread;
		return;
	}
	if (w->viewport == nullptr) return;

	bool zoom_in = spread > _pinch_reference * PINCH_STEP;
	bool zoom_out = spread * PINCH_STEP < _pinch_reference;
	if (!zoom_in && !zoom_out) return;

	/* Zoom around the point between the fingers. */
	_cursor.UpdateCursorPosition(mid.x, mid.y);
	if (IsPtInWindowViewport(w, mid.x, mid.y) != nullptr) ZoomInOrOutToCursorWindow(zoom_in, w);
	_pinch_reference = spread;
}

static int FindFinger(uint64_t id)
{
	for (int i = 0; i < _finger_count; i++) {
		if (_fingers[i].id == id) return i;
	}
	return -1;
}

/**
 * A finger touched the screen.
 * @param finger Identifier of the finger.
 * @param x Screen position.
 * @param y Screen position.
 */
void TouchFingerDown(uint64_t finger, int x, int y)
{
	Point pt{x, y};
	if (_finger_count >= 2) return;

	if (_finger_count == 0) {
		_fingers[0] = {finger, pt, pt};
		_finger_count = 1;
		_down_time = TouchClock::now();
		ClassifyTarget(pt);
		_state = _target == TouchTarget::None ? TouchState::Ignore : TouchState::Undecided;
		/* Show where the finger is (hover highlight, tile selection) without clicking. */
		if (_state == TouchState::Undecided && _target != TouchTarget::MapTool) SendMove(pt);
		return;
	}

	_fingers[1] = {finger, pt, pt};
	_finger_count = 2;
	if (_state != TouchState::Ignore) StartTwoFingers();
}

/**
 * A finger moved.
 * @param finger Identifier of the finger.
 * @param x Screen position.
 * @param y Screen position.
 */
void TouchFingerMove(uint64_t finger, int x, int y)
{
	int index = FindFinger(finger);
	if (index < 0) return;
	Point pt{x, y};

	if (_state == TouchState::TwoFingers) {
		Point old_mid = Midpoint();
		_fingers[index].last = pt;
		MoveTwoFingers(old_mid);
		return;
	}

	TouchFinger &f = _fingers[index];
	Point previous = f.last;
	f.last = pt;
	if (index != 0) return;

	switch (_state) {
		case TouchState::Undecided:
			if (Distance(pt, f.start) >= TouchSlop()) StartDrag(pt);
			break;

		case TouchState::MapPan:
			PanWindow(TargetWindow(), pt.x - previous.x, pt.y - previous.y);
			break;

		case TouchState::ListScroll:
			ScrollList(pt.y - previous.y);
			break;

		case TouchState::WindowMove:
			MoveWindowWithFinger(TargetWindow(), pt.x - previous.x, pt.y - previous.y);
			break;

		case TouchState::MouseDrag:
		case TouchState::ToolDrag:
			SendMove(pt);
			break;

		default:
			break;
	}
}

/**
 * A finger left the screen.
 * @param finger Identifier of the finger.
 * @param x Screen position.
 * @param y Screen position.
 */
void TouchFingerUp(uint64_t finger, int x, int y)
{
	int index = FindFinger(finger);
	if (index < 0) return;
	Point pt{x, y};

	if (index == 0 && _finger_count == 1) {
		switch (_state) {
			case TouchState::Undecided:
				Tap(_fingers[0].start);
				break;

			case TouchState::MouseDrag:
				SendMove(pt);
				SendLeftUp();
				break;

			case TouchState::ToolDrag:
				SendMove(pt);
				SendToolRelease();
				break;

			default:
				break;
		}
	} else if (_state != TouchState::Idle) {
		/* One of two fingers lifted: the gesture is over until both are up. */
		_state = TouchState::Ignore;
	}

	/* Forget this finger. */
	if (index == 0 && _finger_count == 2) _fingers[0] = _fingers[1];
	_finger_count--;
	if (_finger_count == 0) {
		_state = TouchState::Idle;
		_target_class = WindowClass::Invalid;
	}
}

/** Forget every finger, releasing any button held on their behalf. */
void TouchCancelAll()
{
	AbortFirstFinger();
	_finger_count = 0;
	_state = TouchState::Idle;
	_target_class = WindowClass::Invalid;
}

static std::deque<std::string> _touch_test_queue; ///< Console lines replayed one per frame, for testing gestures.
static int _touch_test_wait = 0; ///< Frames to wait before the next queued line.

/**
 * Queue a console line to run on a later frame (testing aid: lets the screen redraw between simulated fingers).
 * @param line The console line, or "wait <frames>".
 */
void TouchQueueTestLine(std::string_view line)
{
	_touch_test_queue.emplace_back(line);
}

static void RunTouchTestQueue()
{
	if (_touch_test_wait > 0) {
		_touch_test_wait--;
		return;
	}
	if (_touch_test_queue.empty()) return;
	std::string line = std::move(_touch_test_queue.front());
	_touch_test_queue.pop_front();
	if (line.starts_with("wait ")) {
		_touch_test_wait = ParseInteger<int>(std::string_view(line).substr(5)).value_or(0);
		return;
	}
	IConsoleCmdExec(line);
}

/** Time based gestures; call regularly. */
void TouchTick()
{
	RunTouchTestQueue();
	if (_state != TouchState::Undecided || _finger_count != 1) return;

	auto held = TouchClock::now() - _down_time;
	if (_target == TouchTarget::MapTool) {
		if (held >= TOOL_HOLD_TIME) {
			/* A finger resting on the map with a tool: start drawing right away. */
			CancelTouchConfirm();
			_state = TouchState::ToolDrag;
			SendMove(_fingers[0].start);
			SendToolPress(false);
		}
		return;
	}
	if (held >= LONG_PRESS_TIME) LongPress();
}

/**
 * Minimum size of anything meant to be touched (buttons, list entries), in screen pixels.
 * @return The size, 0 when touch sizing is off.
 */
uint GetTouchTargetSize()
{
	uint size = _settings_client.gui.touch_target_size;
	return size == 0 ? 0 : ScaleGUITrad(size);
}

/**
 * Is a finger currently handled by the touch layer?
 * @return True while at least one finger is down.
 */
bool TouchIsActive()
{
	return _finger_count > 0;
}
