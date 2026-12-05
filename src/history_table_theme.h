#pragma once

#include <windows.h>
#include <commctrl.h>
#include <oleacc.h>

#include <algorithm>

namespace dps
{
namespace history_table_theme_detail
{
// Only paint the native controls; leave the ListView/USER32 geometry, hit
// testing, scrollbar tracking, accessibility, and keyboard input untouched.
constexpr UINT_PTR list_subclass = 0x48545342;
constexpr UINT_PTR header_subclass = 0x48544844;

inline COLORREF shade(COLORREF color, unsigned white)
{
	const auto mix = [white](unsigned value) { return value + (255 - value) * white / 100; };
	return RGB(mix(GetRValue(color)), mix(GetGValue(color)), mix(GetBValue(color)));
}

inline void fill(HDC dc, const RECT &rect, COLORREF color)
{
	SetDCBrushColor(dc, color);
	FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

inline void paint_arrow(HDC dc, const RECT &rect, bool vertical, bool second, COLORREF color)
{
	const LONG half = (std::min)(rect.right - rect.left, rect.bottom - rect.top) / 4;
	if (half < 2) return;
	const LONG x = (rect.left + rect.right) / 2, y = (rect.top + rect.bottom) / 2;
	const LONG direction = second ? 1 : -1;
	POINT arrow[3];
	if (vertical)
	{
		arrow[0] = {x - half, y - direction * half / 2};
		arrow[1] = {x, y + direction * half};
		arrow[2] = {x + half, y - direction * half / 2};
	}
	else
	{
		arrow[0] = {x - direction * half / 2, y - half};
		arrow[1] = {x + direction * half, y};
		arrow[2] = {x - direction * half / 2, y + half};
	}
	SelectObject(dc, GetStockObject(DC_PEN));
	SetDCPenColor(dc, color);
	Polyline(dc, arrow, 3);
}

inline void paint_bar(HWND list, HDC dc, const RECT &window, bool vertical, COLORREF background)
{
	SCROLLBARINFO info{};
	info.cbSize = sizeof(info);
	if (!GetScrollBarInfo(list, vertical ? OBJID_VSCROLL : OBJID_HSCROLL, &info) ||
		(info.rgstate[0] & (STATE_SYSTEM_OFFSCREEN | STATE_SYSTEM_INVISIBLE))) return;
	RECT track = info.rcScrollBar;
	OffsetRect(&track, -window.left, -window.top);
	if (IsRectEmpty(&track)) return;
	const LONG length = vertical ? track.bottom - track.top : track.right - track.left;
	const LONG button = std::clamp(static_cast<LONG>(info.dxyLineButton), 0L, length / 2);
	const auto part = [track, vertical](LONG start, LONG end) {
		RECT box = track;
		if (vertical) { box.top += start; box.bottom = track.top + end; }
		else { box.left += start; box.right = track.left + end; }
		return box;
	};
	POINT mouse{};
	const bool has_mouse = GetCursorPos(&mouse) != FALSE;
	mouse.x -= window.left;
	mouse.y -= window.top;
	const bool available = !(info.rgstate[0] & STATE_SYSTEM_UNAVAILABLE) && IsWindowEnabled(list);
	fill(dc, track, background);
	for (unsigned edge = 0; edge < 2; ++edge)
	{
		RECT box = edge == 0 ? part(0, button) : part(length - button, length);
		const DWORD state = info.rgstate[edge == 0 ? 1 : 5];
		const bool enabled = available && !(state & STATE_SYSTEM_UNAVAILABLE);
		if (enabled && ((state & STATE_SYSTEM_PRESSED) || (has_mouse && PtInRect(&box, mouse))))
			fill(dc, box, shade(background, state & STATE_SYSTEM_PRESSED ? 23 : 12));
		paint_arrow(dc, box, vertical, edge != 0, shade(background, enabled ? 73 : 29));
	}
	const LONG top = std::clamp(static_cast<LONG>(info.xyThumbTop), button, length - button);
	const LONG bottom = std::clamp(static_cast<LONG>(info.xyThumbBottom), top, length - button);
	const DWORD state = info.rgstate[3];
	if (top == bottom || (state & (STATE_SYSTEM_OFFSCREEN | STATE_SYSTEM_INVISIBLE))) return;
	RECT thumb = part(top, bottom);
	const bool hot = has_mouse && PtInRect(&thumb, mouse);
	const LONG inset = (std::min)(track.right - track.left, track.bottom - track.top) / 5;
	InflateRect(&thumb, vertical ? -inset : -1, vertical ? -1 : -inset);
	if (IsRectEmpty(&thumb)) return;
	const auto color = shade(background, !available ? 18 : (state & STATE_SYSTEM_PRESSED) ? 58 : hot ? 47 : 34);
	SetDCBrushColor(dc, color);
	SelectObject(dc, GetStockObject(DC_BRUSH));
	SelectObject(dc, GetStockObject(NULL_PEN));
	const int radius = (std::max)(3, static_cast<int>(inset * 2));
	RoundRect(dc, thumb.left, thumb.top, thumb.right, thumb.bottom, radius, radius);
}

inline bool paint_frame(HWND list, HDC dc, COLORREF background)
{
	RECT window{}, client{};
	if (!GetWindowRect(list, &window) || !GetClientRect(list, &client) || IsRectEmpty(&window)) return false;
	MapWindowPoints(list, HWND_DESKTOP, reinterpret_cast<POINT *>(&client), 2);
	OffsetRect(&client, -window.left, -window.top);
	const int saved = SaveDC(dc);
	if (!saved) return false;
	const RECT bounds{0, 0, window.right - window.left, window.bottom - window.top};
	IntersectClipRect(dc, bounds.left, bounds.top, bounds.right, bounds.bottom);
	ExcludeClipRect(dc, client.left, client.top, client.right, client.bottom);
	// Includes the corner where both native bars meet. No assumptions about
	// scrollbar width, preferred side, or current monitor DPI.
	fill(dc, bounds, background);
	if (GetWindowLongPtrW(list, GWL_STYLE) & WS_BORDER)
	{
		SetDCBrushColor(dc, shade(background, 13));
		FrameRect(dc, &bounds, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
	}
	const auto style = GetWindowLongPtrW(list, GWL_STYLE);
	if (style & WS_VSCROLL) paint_bar(list, dc, window, true, background);
	if (style & WS_HSCROLL) paint_bar(list, dc, window, false, background);
	RestoreDC(dc, saved);
	return true;
}

inline bool paint_frame(HWND list, COLORREF background)
{
	if (!IsWindowVisible(list)) return false;
	const HDC dc = GetWindowDC(list);
	if (!dc) return false;
	const bool painted = paint_frame(list, dc, background);
	ReleaseDC(list, dc);
	return painted;
}

inline void paint_unused_header(HWND header, HDC dc, COLORREF background)
{
	RECT empty{};
	if (!GetClientRect(header, &empty)) return;
	// Use actual item rectangles to handle horizontal scrolling, column
	// resizing/reordering, hidden zero-width columns, and real DPI sizing.
	for (int i = 0, count = Header_GetItemCount(header); i < count; ++i)
	{
		RECT item{};
		if (Header_GetItemRect(header, i, &item)) empty.left = (std::max)(empty.left, item.right);
	}
	if (IsRectEmpty(&empty)) return;
	const int saved = SaveDC(dc);
	if (!saved) return;
	fill(dc, empty, background);
	RestoreDC(dc, saved);
}

inline LRESULT CALLBACK header_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR id, DWORD_PTR data)
{
	if (message == WM_NCDESTROY) RemoveWindowSubclass(hwnd, header_proc, id);
	const auto result = DefSubclassProc(hwnd, message, wparam, lparam);
	const auto background = static_cast<COLORREF>(data);
	if (message == WM_PRINTCLIENT || (message == WM_PRINT && (lparam & PRF_CLIENT)))
	{
		if (wparam) paint_unused_header(hwnd, reinterpret_cast<HDC>(wparam), background);
	}
	else if (message == WM_PAINT && IsWindowVisible(hwnd))
	{
		// The native Header may paint its synthetic trailing item even when
		// the ListView's real items are already handled by NM_CUSTOMDRAW.
		if (const HDC dc = GetDC(hwnd))
		{
			paint_unused_header(hwnd, dc, background);
			ReleaseDC(hwnd, dc);
		}
	}
	return result;
}

inline LRESULT CALLBACK list_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR id, DWORD_PTR data)
{
	const auto background = static_cast<COLORREF>(data);
	if (message == WM_NCDESTROY) RemoveWindowSubclass(hwnd, list_proc, id);
	if (message == WM_NCPAINT && paint_frame(hwnd, background)) return 0;
	if (message == WM_NCMOUSEMOVE && (wparam == HTHSCROLL || wparam == HTVSCROLL))
	{
		TRACKMOUSEEVENT track{sizeof(track), TME_NONCLIENT | TME_LEAVE, hwnd, 0};
		TrackMouseEvent(&track);
	}
	const auto result = DefSubclassProc(hwnd, message, wparam, lparam);
	switch (message)
	{
	case WM_PRINT:
		if (wparam && (lparam & PRF_NONCLIENT)) paint_frame(hwnd, reinterpret_cast<HDC>(wparam), background);
		break;
	case WM_NCMOUSEMOVE:
	case WM_NCLBUTTONDOWN:
	case WM_NCLBUTTONUP:
	case WM_NCMOUSELEAVE:
	case WM_CAPTURECHANGED:
	case WM_HSCROLL:
	case WM_VSCROLL:
	case WM_MOUSEWHEEL:
	case WM_MOUSEHWHEEL:
	case WM_PAINT:
		// Native tracking and scrolling can draw their own parts between
		// frame paints; redraw the current geometry after default handling.
		paint_frame(hwnd, background);
		break;
	}
	return result;
}
}

// Keep the app's header-item custom draw and body colors. In light/high
// contrast remove both hooks so native Windows rendering remains in charge.
inline void apply_history_table_theme(HWND list, bool dark, COLORREF header_background)
{
	using namespace history_table_theme_detail;
	if (!list) return;
	const HWND header = ListView_GetHeader(list);
	if (dark)
	{
		SetWindowSubclass(list, list_proc, list_subclass, header_background);
		if (header) SetWindowSubclass(header, header_proc, header_subclass, header_background);
	}
	else
	{
		RemoveWindowSubclass(list, list_proc, list_subclass);
		if (header) RemoveWindowSubclass(header, header_proc, header_subclass);
	}
	RedrawWindow(list, nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
}
}
