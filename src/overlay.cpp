#include "overlay.h"
#include "animation.h"
#include "history_window.h"

#include <objbase.h> // IStream (required before gdiplus.h)
#include <gdiplus.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "resource.h"

using namespace Gdiplus;

namespace dps
{
namespace
{

constexpr DWORD WINDOW_STYLE = WS_POPUP;
constexpr DWORD WINDOW_EX_STYLE = WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;

// Layout, in logical pixels.
constexpr int DEFAULT_WIDTH = 500;
constexpr int MARGIN = 4;
constexpr int ROW_HEIGHT = 30;
constexpr int LIST_BOTTOM_PADDING = 12;
constexpr int BAR_H = 4;
constexpr int BAR_LABEL_H = 18;
constexpr int BAR_GAP = 2;
constexpr float TEXT_SIZE = 15.0f;
constexpr float DAMAGE_PERCENT_SIZE = TEXT_SIZE - 2.0f;
constexpr UINT FAST_FRAME_MS = 33;
constexpr UINT AMBIENT_FRAME_MS = 50;
constexpr UINT IDLE_FRAME_MS = 100;
constexpr double ROW_MOVE_SECONDS = 0.22;
constexpr double NUMBER_SECONDS = 0.18;
// Keep the visual pace proportional when the result's visible lifetime changes.
constexpr double DEFENSE_FLASH_SECONDS = DEFENSE_RESULT_SECONDS * 0.5;
constexpr double DEFENSE_FLASH_HOLD_SECONDS = DEFENSE_FLASH_SECONDS * 0.36;
constexpr double DEFENSE_GLINT_SECONDS = 1.4;
constexpr double BUTTON_PRESS_SECONDS = 0.18;
constexpr double DPS_TREND_SAMPLE_SECONDS = 1.0;
constexpr double DPS_COLOR_SECONDS = 0.35;
constexpr double DPS_STABLE_CHANGE = 0.01;
constexpr double DPS_FULL_RISE_CHANGE = 0.10;
constexpr double DPS_FULL_FALL_CHANGE = 0.20;
constexpr double Q_IMPACT_SECONDS = 0.20;
constexpr double Q_RIPPLE_SECONDS = 0.55;
constexpr double Q_BEAT_SECONDS = 0.45; // leaves 100 ms of overlap between ripples
constexpr double GLINT_PERIOD_SECONDS = 3.0;
constexpr double GLINT_SWEEP_SECONDS = 0.65;
constexpr int LIQUID_FRAMES = 40;
constexpr double LIQUID_SCROLL_PX_PER_SECOND = 32.0;
constexpr auto TEXT_STYLE = FontStyleBold;
constexpr float MESSAGE_INSET = 4.0f;
const Color WHITE_TEXT(255, 245, 248, 250);
const Color OUTLINE_COLOR(255, 14, 16, 20);
const Color ERROR_TEXT(255, 255, 92, 92); // bright, fully opaque so errors stand out
// The damage bar and the number drawn on it share the player's rank colour; the
// number mixes this much white in so it stays clearly lighter than its own fill.
constexpr float DAMAGE_TEXT_LIGHTEN = 0.55f;
// Healing splits into two greens so the green total stays readable on top of its
// own green bar (worst for the top healer, whose bar is widest): the label is
// lighter than the bar fill.
const Color HEAL_TEXT_GREEN(255, 168, 240, 185);
const Color HEAL_BAR_GREEN(255, 88, 176, 104);
// One grey shared by a player who has stopped attacking (stale) and a death line,
// so "stopped" and "died" read as one muted family instead of two close greys.
const Color STALE_GRAY(255, 136, 142, 148);
const Color Q_INDICATOR_VIOLET(255, 205, 105, 255);
const Color CONTROL_ON_GREEN(255, 95, 204, 138);
const Color PANEL_BACKGROUND(200, 16, 18, 22);
const Color SPLITTER_COLOR(200, 136, 142, 148);

// list column widths include the role icon and text padding
constexpr int RANK_W = 26;
constexpr int RANK_ICON_SIZE = 24;
constexpr int WEAPON_ICON = 18;	 // each equipped-weapon icon, drawn at the name column's left edge
constexpr int WEAPON_GAP = 2;	 // gap between the two weapon icons
constexpr int ICON_NAME_GAP = 2; // gap between the icons and the name text
constexpr int DPS_W = 84;		 // keep the /s suffix at the normal font size for typical values
constexpr int RANK_X = MARGIN;
constexpr int NAME_X = RANK_X + RANK_W;
constexpr int COLUMN_GAP = 4;
constexpr int SPLITTER_WIDTH = 2;
constexpr int SPLITTER_HIT_HALF_WIDTH = 10;
constexpr int BAR_W = 178; // Minimum contribution width also defines the number-cell proportions.
constexpr int NAME_ICON_W = 2 * WEAPON_ICON + WEAPON_GAP + ICON_NAME_GAP;
constexpr int FIXED_ROW_W = NAME_X + NAME_ICON_W + 2 * COLUMN_GAP + BAR_W + DPS_W + MARGIN;
constexpr int DAMAGE_PERCENT_W = 40;	// minimum percentage cell; amounts share the remaining width
constexpr float BAR_LABEL_INSET = 3.0f; // leave room for each value's outline

// Screenshot, reset, history and unlocked sorting sit on the left; DoT, capture mode, lock and close on the right.
constexpr int BUTTON = 20;
constexpr float CONTROL_GLYPH_SIZE = 12.0f;
constexpr float CONTROL_STROKE = 2.0f;
constexpr int BUTTON_GAP = 4;
constexpr int BUTTON_EDGE = MARGIN;
constexpr int BUTTON_ROW_TOP = BUTTON_EDGE;

enum class ControlButton
{
	SCREENSHOT,
	RESET,
	HISTORY,
	SORT,
	DOT,
	MODE,
	PIN,
	CLOSE,
	CYCLE,
	COUNT
};
// Header content below the button row.
constexpr int NAME_Y = 30;	   // target name and combat timer
constexpr int NAME_ROW_H = 22; // target name/timer row height
// Target-cycle button sits to the left of the target name; its slot is always
// reserved so the name never shifts when the button appears or disappears.
constexpr int CYCLE_BUTTON = BUTTON;		  // same size as the other control buttons
constexpr int CYCLE_GAP = 6;				  // gap between the cycle button and the target name
constexpr int DEATH_ROW_H = 20;				  // death-marker row (rank labels) height
constexpr int DEATH_ROW_GAP = 2;			  // gap between the death row and the HP bar
constexpr int DEATH_SKULL = 16;				  // death skull icon, centred in the death row
constexpr int DEATH_SKULL_GAP = 3;			  // gap between the rank digits and the skull
constexpr int HP_BAR_Y = NAME_Y + NAME_ROW_H; // 52: death-row top (also the no-row HP bar position)
constexpr int HP_BAR_H = 22;
// Embedded animation tiles keep their source size when the HP bar changes width.
constexpr int HP_TEXTURE_W = DEFAULT_WIDTH - MARGIN - DPS_W - COLUMN_GAP - MARGIN;
// The death row is always reserved once combat is shown, so the HP bar and the
// list below it never shift when the first marker appears.
constexpr int HP_BAR_Y_WITH_DEATH = HP_BAR_Y + DEATH_ROW_H + DEATH_ROW_GAP; // 74
constexpr int HEADER_HEIGHT = HP_BAR_Y_WITH_DEATH + HP_BAR_H + 4;			// 100: header with the reserved death row
constexpr float HP_PERCENT_GAP = 6.0f;
constexpr int DEFAULT_HEIGHT = 340;
constexpr int RESIZE_EDGE = MARGIN;
constexpr int MIN_ZOOM = 50;
constexpr int MAX_ZOOM = 150;
constexpr int DEFAULT_ZOOM = 100;
constexpr int ZOOM_CONTROL_W = 128;
constexpr int ZOOM_LABEL_W = 44;

int physical_extent(int logical, int zoom)
{
	const auto pixels = (static_cast<long long>(logical) * zoom + 99) / 100;

	if (pixels > std::numeric_limits<int>::max())
	{
		throw std::runtime_error("Overlay dimensions exceed Windows coordinates");
	}

	return static_cast<int>(pixels);
}

int logical_extent(int physical, int zoom)
{
	return static_cast<int>(std::min(static_cast<long long>(physical) * 100 / zoom, static_cast<long long>(std::numeric_limits<int>::max())));
}

RECT physical_rect(const RECT &logical, int zoom)
{
	return RECT{static_cast<LONG>(static_cast<long long>(logical.left) * zoom / 100), static_cast<LONG>(static_cast<long long>(logical.top) * zoom / 100), physical_extent(logical.right, zoom), physical_extent(logical.bottom, zoom)};
}

POINT logical_point(POINT physical, int zoom)
{
	return POINT{static_cast<LONG>(std::floor(static_cast<double>(physical.x) * 100 / zoom)), static_cast<LONG>(std::floor(static_cast<double>(physical.y) * 100 / zoom))};
}

struct Layout
{
	int width;
	int contribution_width = BAR_W;

	int dps_x() const
	{
		return width - MARGIN - DPS_W;
	}

	int bar_x() const
	{
		return dps_x() - COLUMN_GAP - contribution_width;
	}

	int name_width() const
	{
		return bar_x() - COLUMN_GAP - NAME_X;
	}

	int hp_right() const
	{
		return bar_x() + contribution_width;
	}
};

HCURSOR window_resize_cursor(LRESULT edge)
{
	int cursor = 0;

	switch (edge)
	{
		case HTLEFT:
		case HTRIGHT:
			cursor = 32644; // IDC_SIZEWE
			break;
		case HTTOP:
		case HTBOTTOM:
			cursor = 32645; // IDC_SIZENS
			break;
		case HTTOPLEFT:
		case HTBOTTOMRIGHT:
			cursor = 32642; // IDC_SIZENWSE
			break;
		case HTTOPRIGHT:
		case HTBOTTOMLEFT:
			cursor = 32643; // IDC_SIZENESW
			break;
		default:
			return nullptr;
	}

	return LoadCursorW(nullptr, MAKEINTRESOURCEW(cursor));
}

bool splitter_hit_test(const RECT &rect, POINT point)
{
	const LONG center = rect.left + (rect.right - rect.left) / 2;
	const RECT hit{center - SPLITTER_HIT_HALF_WIDTH, rect.top, center + SPLITTER_HIT_HALF_WIDTH, rect.bottom};

	return PtInRect(&hit, point) != FALSE;
}

LRESULT resize_hit_test(POINT point, int width, int height, int edge = RESIZE_EDGE)
{
	const bool left = point.x < edge;
	const bool right = point.x >= width - edge;
	const bool top = point.y < edge;
	const bool bottom = point.y >= height - edge;

	if (top)
	{
		return left ? HTTOPLEFT : (right ? HTTOPRIGHT : HTTOP);
	}

	if (bottom)
	{
		return left ? HTBOTTOMLEFT : (right ? HTBOTTOMRIGHT : HTBOTTOM);
	}

	return left ? HTLEFT : (right ? HTRIGHT : HTCLIENT);
}

// Rounded-corner radii: a medium rounding — neither square nor a pill. The small
// controls and bars share one radius; the large unlocked backdrop gets a bigger one.
constexpr float CORNER_RADIUS = 5.0f;
constexpr float BAR_CORNER_RADIUS = BAR_H * 0.5f;
constexpr float PANEL_CORNER_RADIUS = 10.0f;

void draw_text_label(Graphics &g, const wchar_t *text, const FontFamily *family, float size, Color color, const RectF &layout, const StringFormat *format)
{
	const Font font(family, size, TEXT_STYLE, UnitPixel);
	const SolidBrush fill(color);
	const SolidBrush outline(OUTLINE_COLOR);
	constexpr float OUTLINE_OFFSETS[][2] = {{-1.0f, 0.0f}, {1.0f, 0.0f}, {0.0f, -1.0f}, {0.0f, 1.0f}};

	// Use the same text layout for both passes to preserve wrapping and font fallback.
	for (const auto &[dx, dy] : OUTLINE_OFFSETS)
	{
		RectF shifted = layout;
		shifted.X += dx;
		shifted.Y += dy;
		g.DrawString(text, -1, &font, shifted, format, &outline);
	}

	g.DrawString(text, -1, &font, layout, format, &fill);
}

float fit_bold_text(Graphics &g, const wchar_t *text, const FontFamily *family, float width)
{
	const Font font(family, TEXT_SIZE, TEXT_STYLE, UnitPixel);
	RectF bounds;
	g.MeasureString(text, -1, &font, PointF{}, &bounds);

	return TEXT_SIZE * std::min(1.0f, width / std::max(1.0f, bounds.Width));
}

// GDI+ StringAlignmentCenter centres the font's full line box, including the
// descent that digit-only labels never use, so a number reads high by half the
// descent — about 0.1x the font size for the embedded font. Return the downward
// shift that centres the glyph ink instead of the line box.
float center_nudge(float size)
{
	constexpr float RATIO = 0.1f;
	return size * RATIO;
}

// A rounded-rectangle path. `radius` is clamped to at most half the shorter side
// so a very small or very narrow shape degrades to a pill instead of breaking.
void rounded_rect(GraphicsPath &path, const RectF &rect, float radius)
{
	const float r = std::min(radius, std::min(rect.Width, rect.Height) * 0.5f);
	const float d = r * 2.0f;

	path.Reset();
	path.AddArc(rect.X, rect.Y, d, d, 180.0f, 90.0f);						   // top-left
	path.AddArc(rect.GetRight() - d, rect.Y, d, d, 270.0f, 90.0f);			   // top-right
	path.AddArc(rect.GetRight() - d, rect.GetBottom() - d, d, d, 0.0f, 90.0f); // bottom-right
	path.AddArc(rect.X, rect.GetBottom() - d, d, d, 90.0f, 90.0f);			   // bottom-left
	path.CloseFigure();
}

void fill_rounded(Graphics &g, const Color &color, const RectF &rect, float radius)
{
	GraphicsPath path;
	rounded_rect(path, rect, radius);
	const SolidBrush brush(color);
	g.FillPath(&brush, &path);
}

// One bar drawn as a rounded shape: a dark track, a proportional fill clipped to
// the rounded outline (so its leading edge stays straight), and a dark outline.
void draw_rounded_bar(Graphics &g, const RectF &bar, float radius, float fraction, const Color &fill_color)
{
	GraphicsPath shape;
	rounded_rect(shape, bar, radius);

	const SolidBrush track(Color(140, 20, 22, 26));
	g.FillPath(&track, &shape);

	if (fraction > 0.0f)
	{
		const GraphicsState state = g.Save();
		g.SetClip(&shape);
		const SolidBrush fill(fill_color);
		g.FillRectangle(&fill, bar.X, bar.Y, bar.Width * fraction, bar.Height);
		g.Restore(state);
	}

	Pen border(OUTLINE_COLOR, 1.0f);
	g.DrawPath(&border, &shape);
}

std::wstring format_timer(double elapsed)
{
	const auto seconds = static_cast<std::uint64_t>(std::max(0.0, elapsed));

	return std::format(L"{:02}m {:02}s", seconds / 60, seconds % 60);
}

PointF q_center(const RectF &hp_bar)
{
	return PointF(hp_bar.GetRight() + HP_PERCENT_GAP + 6.0f, hp_bar.Y + hp_bar.Height * 0.5f);
}

void draw_q_indicator(Graphics &g, const RectF &hp_bar, double age)
{
	const float t = static_cast<float>(std::clamp(age / Q_IMPACT_SECONDS, 0.0, 1.0));
	// Start large, push toward the viewer, then settle into the normal indicator.
	const float pulse = t < 0.25f ? 1.0f + 0.3f * (t / 0.25f) : (1.0f - t) / 0.75f;
	const float diameter = 12.0f + 12.0f * pulse;
	const PointF center = q_center(hp_bar);
	const RectF circle(center.X - diameter * 0.5f, center.Y - diameter * 0.5f, diameter, diameter);
	const SolidBrush fill(Color(255, static_cast<BYTE>(205.0f + 45.0f * (1.0f - t)), static_cast<BYTE>(105.0f + 95.0f * (1.0f - t)), 255));
	const Pen border(OUTLINE_COLOR, 1.0f);

	g.FillEllipse(&fill, circle);
	g.DrawEllipse(&border, circle);
}

void draw_q_ripple(Graphics &g, const RectF &hp_bar, int width, int height, double age)
{
	if (age < 0.0 || age >= Q_RIPPLE_SECONDS)
	{
		return;
	}

	const PointF center = q_center(hp_bar);
	// Leave room for the outer stroke even in a short, header-only window.
	const float edge = std::min({center.X - MARGIN, width - MARGIN - center.X, center.Y - 2.0f, static_cast<float>(height) - 2.0f - center.Y});
	const float max_diameter = std::min(130.0f, edge * 2.0f - 6.0f);

	if (max_diameter <= 24.0f)
	{
		return;
	}

	for (int ring = 0; ring < 3; ++ring)
	{
		const double delay = ring * 0.065;

		if (age < delay)
		{
			continue;
		}

		const float t = static_cast<float>((age - delay) / (Q_RIPPLE_SECONDS - delay));
		const float fade = (1.0f - t) * (1.0f - t);
		const float diameter = 24.0f + (max_diameter - 24.0f) * (1.0f - fade);
		const RectF circle(center.X - diameter * 0.5f, center.Y - diameter * 0.5f, diameter, diameter);
		const Pen halo(Color(static_cast<BYTE>(28.0f * fade), 205, 150, 255), 5.0f);
		const Pen contour(Color(static_cast<BYTE>(150.0f * fade), 235, 210, 255), 1.6f);
		g.DrawEllipse(&halo, circle);
		g.DrawEllipse(&contour, circle);
	}
}

void draw_target_line(Graphics &g, const wchar_t *target, double elapsed, const FontFamily *family, int width)
{
	const float content_width = static_cast<float>(width - 2 * MARGIN);
	constexpr float TIMER_GAP = 8.0f;
	const std::wstring timer = format_timer(elapsed);
	Color timer_color = WHITE_TEXT;

	if (elapsed > 15 * 60)
	{
		timer_color = Color(255, 230, 112, 110);
	} else if (elapsed > 10 * 60)
	{
		timer_color = Color(255, 234, 166, 102);
	}

	const Font timer_font(family, TEXT_SIZE, TEXT_STYLE, UnitPixel);
	RectF timer_bounds;
	g.MeasureString(timer.c_str(), -1, &timer_font, PointF{}, &timer_bounds);

	StringFormat target_format(StringFormatFlagsNoWrap);
	target_format.SetTrimming(StringTrimmingEllipsisCharacter);
	target_format.SetLineAlignment(StringAlignmentCenter);
	const float name_x = MARGIN + CYCLE_BUTTON + CYCLE_GAP;
	const float target_width = content_width - (CYCLE_BUTTON + CYCLE_GAP) - std::ceil(timer_bounds.Width) - TIMER_GAP;
	draw_text_label(g, target, family, TEXT_SIZE, Color(255, 240, 242, 245), RectF(name_x, NAME_Y + center_nudge(TEXT_SIZE), target_width, HP_BAR_Y - NAME_Y), &target_format);

	StringFormat timer_format(StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
	timer_format.SetAlignment(StringAlignmentFar);
	timer_format.SetLineAlignment(StringAlignmentCenter);
	draw_text_label(g, timer.c_str(), family, TEXT_SIZE, timer_color, RectF(MARGIN, NAME_Y + center_nudge(TEXT_SIZE), content_width, HP_BAR_Y - NAME_Y), &timer_format);
}

// Shared edge spacing keeps rendering and both windows' hit rectangles aligned.
RECT close_rect(int width)
{
	const int right = width - BUTTON_EDGE;

	return RECT{right - BUTTON, BUTTON_ROW_TOP, right, BUTTON_ROW_TOP + BUTTON};
}

RECT pin_rect(int width)
{
	const int right = close_rect(width).left - BUTTON_GAP;

	return RECT{right - BUTTON, BUTTON_ROW_TOP, right, BUTTON_ROW_TOP + BUTTON};
}

RECT mode_rect(int width)
{
	const int right = pin_rect(width).left - BUTTON_GAP;

	return RECT{right - BUTTON, BUTTON_ROW_TOP, right, BUTTON_ROW_TOP + BUTTON};
}

RECT dot_rect(int width)
{
	const int right = mode_rect(width).left - BUTTON_GAP;

	return RECT{right - BUTTON, BUTTON_ROW_TOP, right, BUTTON_ROW_TOP + BUTTON};
}

RECT zoom_rect(int width)
{
	const int right = dot_rect(width).left - BUTTON_GAP;

	return RECT{right - ZOOM_CONTROL_W, BUTTON_ROW_TOP, right, BUTTON_ROW_TOP + BUTTON};
}

RECT zoom_track_rect(int width)
{
	RECT rect = zoom_rect(width);
	rect.left += ZOOM_LABEL_W;
	// Leave room for the thumb at both ends without reducing the hit height.
	const int thumb_radius = 5;
	rect.left += thumb_radius;
	rect.right -= thumb_radius;

	return rect;
}

void draw_zoom(Graphics &g, const FontFamily *family, int width, int zoom)
{
	const RECT rect = zoom_rect(width);
	const RECT track = zoom_track_rect(width);
	const auto label = std::to_wstring(zoom) + L'%';
	StringFormat format(StringFormatFlagsNoWrap);
	format.SetLineAlignment(StringAlignmentCenter);
	const float size = DAMAGE_PERCENT_SIZE;
	draw_text_label(g, label.c_str(), family, size, WHITE_TEXT, RectF(static_cast<float>(rect.left), rect.top + center_nudge(size), ZOOM_LABEL_W, BUTTON), &format);
	const float left = static_cast<float>(track.left);
	const float y = (track.top + track.bottom) * 0.5f;
	const float thumb_x = left + static_cast<float>(track.right - track.left) * (zoom - MIN_ZOOM) / (MAX_ZOOM - MIN_ZOOM);
	const Pen rail(Color(255, 92, 102, 116), 2.0f);
	const Pen filled(Color(255, 125, 194, 232), 2.0f);
	g.DrawLine(&rail, left, y, static_cast<float>(track.right), y);
	g.DrawLine(&filled, left, y, thumb_x, y);
	const SolidBrush thumb(WHITE_TEXT);
	const Pen outline(OUTLINE_COLOR, 1.0f);
	g.FillEllipse(&thumb, thumb_x - 4.0f, y - 4.0f, 8.0f, 8.0f);
	g.DrawEllipse(&outline, thumb_x - 4.0f, y - 4.0f, 8.0f, 8.0f);
}

RECT screenshot_rect()
{
	return RECT{BUTTON_EDGE, BUTTON_ROW_TOP, BUTTON_EDGE + BUTTON, BUTTON_ROW_TOP + BUTTON};
}

RECT reset_rect()
{
	const int left = screenshot_rect().right + BUTTON_GAP;

	return RECT{left, BUTTON_ROW_TOP, left + BUTTON, BUTTON_ROW_TOP + BUTTON};
}

RECT history_rect()
{
	const int left = reset_rect().right + BUTTON_GAP;
	return RECT{left, BUTTON_ROW_TOP, left + BUTTON, BUTTON_ROW_TOP + BUTTON};
}

constexpr RECT sort_rect()
{
	const int left = BUTTON_EDGE + 3 * (BUTTON + BUTTON_GAP);
	return RECT{left, BUTTON_ROW_TOP, left + BUTTON, BUTTON_ROW_TOP + BUTTON};
}

// Keep two countdown digits and the zoom slider clear of the unlocked
// controls even if a narrow custom font reduces the measured nickname width.
constexpr int MIN_TOOLBAR_W = sort_rect().right + 2 * BUTTON_GAP + 2 * static_cast<int>(TEXT_SIZE) +
	ZOOM_CONTROL_W + 4 * (BUTTON + BUTTON_GAP) + BUTTON_EDGE;

// The target-cycle button, left of the target name and vertically centred in the
// name row. Fixed position so its locked-mode popup never needs repositioning.
RECT cycle_rect()
{
	const int top = NAME_Y + (NAME_ROW_H - CYCLE_BUTTON) / 2;

	return RECT{MARGIN, top, MARGIN + CYCLE_BUTTON, top + CYCLE_BUTTON};
}

std::wstring grouped(std::uint64_t value)
{
	std::wstring text = std::to_wstring(value);

	for (int i = static_cast<int>(text.size()) - 3; i > 0; i -= 3)
	{
		text.insert(static_cast<std::size_t>(i), 1, L' ');
	}

	return text;
}

void draw_hp_bar(Graphics &g, const CombatSummary &summary, const FontFamily *family, float bar_y, const Layout &layout)
{
	const RectF bar(MARGIN, bar_y, static_cast<float>(layout.hp_right() - MARGIN), HP_BAR_H);

	const bool has_fraction = summary.has_target_hp && summary.target_max_hp > 0;
	const double fraction = has_fraction
								? std::min(1.0, static_cast<double>(summary.target_hp) / static_cast<double>(summary.target_max_hp))
								: 0.0;

	// Rounded bar: dark track, HP fill clipped to the rounded outline, dark border.
	draw_rounded_bar(g, bar, CORNER_RADIUS, static_cast<float>(fraction), Color(255, 171, 65, 75));

	StringFormat format(StringFormatFlagsNoWrap);
	format.SetLineAlignment(StringAlignmentCenter);

	const std::wstring percent = has_fraction ? std::to_wstring(std::llround(fraction * 100.0)) + L"%" : L"—";
	format.SetAlignment(StringAlignmentFar);
	// Right-align the percent to the content edge, like the DPS column and the
	// combat timer, while leaving the shortened HP bar's right edge clear.
	const float percent_left = bar.GetRight() + HP_PERCENT_GAP;
	const RectF percent_layout(percent_left, bar.Y + center_nudge(TEXT_SIZE), layout.width - MARGIN - percent_left, bar.Height);
	draw_text_label(g, percent.c_str(), family, TEXT_SIZE, WHITE_TEXT, percent_layout, &format);
}

// Keep the slash centred independently of the two values. Draw last above the
// damage-share outlines and death-marker lines that cross the HP bar.
void draw_hp_values(Graphics &g, const CombatSummary &summary, const FontFamily *family, float bar_y, const Layout &layout)
{
	const RectF bar(MARGIN, bar_y, static_cast<float>(layout.hp_right() - MARGIN), HP_BAR_H);

	if (!summary.has_target_hp && !summary.target_max_hp)
	{
		return;
	}

	const std::wstring current = summary.has_target_hp ? grouped(summary.target_hp) : L"—";
	std::wstring maximum = summary.target_max_hp ? grouped(summary.target_max_hp) : L"—";

	if (summary.target_max_hp && !summary.target_max_hp_exact)
	{
		maximum += L'+';
	}

	StringFormat format(StringFormat::GenericTypographic());
	format.SetFormatFlags(format.GetFormatFlags() | StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);
	format.SetLineAlignment(StringAlignmentCenter);
	const Font font(family, TEXT_SIZE, TEXT_STYLE, UnitPixel);
	RectF current_bounds, maximum_bounds, separator_bounds;
	g.MeasureString(current.c_str(), -1, &font, PointF{}, &format, &current_bounds);
	g.MeasureString(maximum.c_str(), -1, &font, PointF{}, &format, &maximum_bounds);
	g.MeasureString(L" / ", -1, &font, PointF{}, &format, &separator_bounds);

	// Reserve equal halves using the longer value, including the maximum's '+'.
	constexpr float LABEL_PADDING = 8.0f;
	const float width = 2.0f * std::max(current_bounds.Width, maximum_bounds.Width) + separator_bounds.Width;
	const float scale = std::min(1.0f, (bar.Width - 2.0f * LABEL_PADDING) / std::max(1.0f, width));
	const float size = TEXT_SIZE * scale;
	const float separator_width = separator_bounds.Width * scale;
	const float value_width = (bar.Width - separator_width) * 0.5f - LABEL_PADDING;
	const float y = bar.Y + center_nudge(size);
	const RectF current_layout(bar.X + LABEL_PADDING, y, value_width, bar.Height);
	const RectF separator_layout(current_layout.GetRight(), y, separator_width, bar.Height);
	const RectF maximum_layout(separator_layout.GetRight(), y, value_width, bar.Height);

	format.SetAlignment(StringAlignmentFar);
	draw_text_label(g, current.c_str(), family, size, WHITE_TEXT, current_layout, &format);
	format.SetAlignment(StringAlignmentCenter);
	draw_text_label(g, L" / ", family, size, WHITE_TEXT, separator_layout, &format);
	format.SetAlignment(StringAlignmentNear);
	draw_text_label(g, maximum.c_str(), family, size, WHITE_TEXT, maximum_layout, &format);
}

// Twelve player colours, one per rank, repeating after the twelfth. The hues are
// hand-picked so the first twelve read apart even at pastel saturation: warm and
// cool hues interleave so neighbouring ranks never collide, and the twelve cover
// the wheel without two landing in the same family. Red (~0°) and green
// (90°..150°) and their shades stay out of the set so no player colour ever reads
// as the target HP-bar red or the healing green; pink (~338°) and magenta
// (~298°) are kept because they sit clearly apart from both. The bar fill uses a
// slightly lower value than the old sweep so it reads a touch darker, and the
// number lightens it further toward white.
std::vector<Color> build_rank_palette()
{
	const auto hsv = [](double hue, double saturation, double value) {
		const double chroma = value * saturation;
		const double sector = std::fmod(hue, 360.0) / 60.0;
		const double x = chroma * (1.0 - std::abs(std::fmod(sector, 2.0) - 1.0));

		double r = 0.0, g = 0.0, b = 0.0;

		if (sector < 1.0)
		{
			r = chroma;
			g = x;
		} else if (sector < 2.0)
		{
			r = x;
			g = chroma;
		} else if (sector < 3.0)
		{
			g = chroma;
			b = x;
		} else if (sector < 4.0)
		{
			g = x;
			b = chroma;
		} else if (sector < 5.0)
		{
			r = x;
			b = chroma;
		} else
		{
			r = chroma;
			b = x;
		}

		const double m = value - chroma;
		const auto byte = [](double channel) {
			return static_cast<BYTE>(std::clamp(channel * 255.0 + 0.5, 0.0, 255.0));
		};

		return Color(255, byte(r + m), byte(g + m), byte(b + m));
	};

	constexpr double hues[] = {
		25.0,  // orange
		190.0, // cyan
		265.0, // violet
		55.0,  // yellow
		298.0, // magenta
		210.0, // azure
		72.0,  // lime
		338.0, // pink
		160.0, // mint
		40.0,  // amber
		238.0, // blue
		318.0, // magenta-pink
	};

	constexpr double BAR_SATURATION = 0.40;
	constexpr double BAR_VALUE = 0.75;

	std::vector<Color> palette;
	palette.reserve(12);

	for (const double hue : hues)
	{
		palette.push_back(hsv(hue, BAR_SATURATION, BAR_VALUE));
	}

	return palette;
}

const Color &rank_color(int rank)
{
	static const std::vector<Color> palette = build_rank_palette();
	return palette[static_cast<std::size_t>(std::max(0, rank - 1)) % palette.size()];
}

// Mix `color` toward white so a label drawn on top of its own bar fill stays
// readable while keeping the same hue.
Color lighten(const Color &color, float amount)
{
	const auto toward = [&](BYTE channel) {
		return static_cast<BYTE>(std::clamp(channel + (255.0f - channel) * amount + 0.5f, 0.0f, 255.0f));
	};
	return Color(color.GetA(), toward(color.GetR()), toward(color.GetG()), toward(color.GetB()));
}

// Adds a rectangle outline to `path` with per-corner rounding. A sharp corner is
// just the two adjacent edges meeting at the vertex; a rounded corner is a 90° arc.
// The damage-share segments use this so only the corners that reach the HP bar's
// own rounded edge are rounded, while interior corners stay square.
void add_outline_rect(GraphicsPath &path, const RectF &rect, float radius, bool round_tl, bool round_tr, bool round_bl, bool round_br)
{
	const float r = std::min(radius, std::min(rect.Width, rect.Height) * 0.5f);
	const float d = r * 2.0f;
	const float left = rect.X;
	const float top = rect.Y;
	const float right = rect.GetRight();
	const float bottom = rect.GetBottom();

	// Edge endpoints stop at the arc tangent when their corner is rounded and run
	// all the way to the vertex otherwise. Every consecutive primitive therefore
	// shares a point, so GDI+ chains them into one closed figure without extra moves.
	const float top_x0 = round_tl ? left + r : left;
	const float top_x1 = round_tr ? right - r : right;
	const float right_y0 = round_tr ? top + r : top;
	const float right_y1 = round_br ? bottom - r : bottom;
	const float bottom_x0 = round_br ? right - r : right;
	const float bottom_x1 = round_bl ? left + r : left;
	const float left_y0 = round_bl ? bottom - r : bottom;
	const float left_y1 = round_tl ? top + r : top;

	path.AddLine(top_x0, top, top_x1, top); // top edge, also sets the figure start

	if (round_tr)
	{
		path.AddArc(right - d, top, d, d, 270.0f, 90.0f);
	}

	path.AddLine(right, right_y0, right, right_y1); // right edge

	if (round_br)
	{
		path.AddArc(right - d, bottom - d, d, d, 0.0f, 90.0f);
	}

	path.AddLine(bottom_x0, bottom, bottom_x1, bottom); // bottom edge

	if (round_bl)
	{
		path.AddArc(left, bottom - d, d, d, 90.0f, 90.0f);
	}

	path.AddLine(left, left_y0, left, left_y1); // left edge

	if (round_tl)
	{
		path.AddArc(left, top, d, d, 180.0f, 90.0f);
	}

	path.CloseFigure();
}

// Damage-share outlines on the HP bar's empty (already removed) portion. Each
// visible caster contributes one outlined, unfilled segment sized by its share of
// the target's total damage, laid left to right in list order (rank 1 first).
void draw_hp_damage_shares(Graphics &g, const RectF &bar, float hp_fraction, const std::vector<std::pair<double, Color>> &segments)
{
	if (segments.empty() || hp_fraction >= 1.0f)
	{
		return;
	}

	const float empty_start = bar.X + bar.Width * hp_fraction;
	const float empty_width = bar.Width * (1.0f - hp_fraction);

	// Keep the thin outline inside the black border, with matching outer corners.
	constexpr float INSET = 1.5f;
	const float top = bar.Y + INSET;
	const float bottom = bar.GetBottom() - INSET;
	const float corner_radius = CORNER_RADIUS - INSET;
	constexpr float SEG_GAP = 1.0f; // keep adjacent outlines from merging into one line

	float x = empty_start;

	for (std::size_t i = 0; i < segments.size(); ++i)
	{
		const auto &[share, color] = segments[i];
		const float width = empty_width * static_cast<float>(std::clamp(share, 0.0, 1.0));

		if (width > SEG_GAP)
		{
			const bool first = (i == 0);
			const bool last = (i + 1 == segments.size());
			// The first segment touches the bar's rounded left edge only at 0 HP,
			// when the empty region starts at the bar's own left border.
			const bool on_left_edge = first && hp_fraction <= 0.0f;

			// The first segment otherwise starts 1 px right of the HP fill so its
			// 1 px stroke does not cover the red fill; interior boundaries keep a
			// half-gap from the neighbouring outline.
			const float left = on_left_edge ? bar.X + INSET
											: (first ? x + 1.0f : x + SEG_GAP * 0.5f);
			const float right = last ? bar.GetRight() - INSET : x + width - SEG_GAP * 0.5f;

			if (right > left)
			{
				GraphicsPath outline;
				add_outline_rect(outline, RectF(left, top, right - left, bottom - top), corner_radius, on_left_edge, last, on_left_edge, last);
				Pen pen(color, 1.0f);
				g.DrawPath(&pen, &outline);
			}
		}

		x += width;
	}
}

std::wstring compact_value(std::uint64_t value)
{
	if (value < 1000) return std::to_wstring(value);
	if (value >= 999'995'000) return std::format(L"{:.2f} млрд", value / 1'000'000'000.0);
	if (value >= 999'995) return std::format(L"{:.2f} млн", value / 1'000'000.0);
	return std::format(L"{:.2f} тыс", value / 1000.0);
}

double share_fraction(std::uint64_t damage, std::uint64_t total)
{
	if (total == 0)
	{
		return 0.0;
	}

	return static_cast<double>(damage) / static_cast<double>(total);
}

// The font is monospaced. Cache outlined numeric glyphs once per colour instead
// of rasterizing every changing counter five times per animation frame.
class NumericAtlas
{
public:
	void setDensity(int value)
	{
		if (density != value)
		{
			colors.clear();
			density = value;
		}
	}

	void draw(Graphics &g, const std::wstring &text, const FontFamily *family, Color color, const RectF &layout, StringAlignment alignment, float text_size = TEXT_SIZE)
	{
		if (advance == 0.0f)
		{
			Font font(family, TEXT_SIZE, TEXT_STYLE, UnitPixel);
			RectF bounds;
			g.MeasureString(L"0", 1, &font, PointF{}, StringFormat::GenericTypographic(), &bounds);
			advance = bounds.Width;
		}

		auto &atlas = colors[color.GetValue()];

		if (!atlas)
		{
			auto next = std::make_unique<Bitmap>(CELL_W * static_cast<int>(GLYPHS.size()) * density, CELL_H * density, PixelFormat32bppPARGB);

			if (next->GetLastStatus() != Ok)
			{
				throw std::runtime_error("Numeric atlas allocation failed");
			}

			Graphics paint(next.get());
			paint.Clear(Color(0, 0, 0, 0));
			paint.ScaleTransform(static_cast<float>(density), static_cast<float>(density));
			paint.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
			StringFormat format(StringFormat::GenericTypographic());
			format.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
			format.SetLineAlignment(StringAlignmentCenter);

			for (std::size_t i = 0; i < GLYPHS.size(); ++i)
			{
				const wchar_t glyph[] = {GLYPHS[i], 0};
				draw_text_label(paint, glyph, family, TEXT_SIZE, color, RectF(static_cast<float>(i * CELL_W + 2), center_nudge(TEXT_SIZE), CELL_W, CELL_H), &format);
			}

			atlas = std::move(next);
		}

		const float width = advance * static_cast<float>(text.size());
		const float scale = std::min(text_size / TEXT_SIZE, (layout.Width - 2.0f) / std::max(1.0f, width));
		float x = layout.X + 1.0f;

		if (alignment == StringAlignmentFar)
		{
			x = layout.GetRight() - width * scale - 1.0f;
		} else if (alignment == StringAlignmentCenter)
		{
			x = layout.X + (layout.Width - width * scale) * 0.5f;
		}

		const float top = layout.Y + (layout.Height - CELL_H * scale) * 0.5f;

		for (wchar_t glyph : text)
		{
			const auto index = GLYPHS.find(glyph);

			if (index != std::wstring_view::npos)
			{
				g.DrawImage(atlas.get(), RectF(x - 2.0f * scale, top, CELL_W * scale, CELL_H * scale), static_cast<float>(index * CELL_W * density), 0.0f, static_cast<float>(CELL_W * density), static_cast<float>(CELL_H * density), UnitPixel);
			}

			x += advance * scale;
		}
	}

private:
	static constexpr std::wstring_view GLYPHS = L"0123456789.kmb/s%";
	static constexpr int CELL_W = 16;
	static constexpr int CELL_H = 26;
	float advance = 0.0f;
	int density = 1;
	std::map<ARGB, std::unique_ptr<Bitmap>> colors;
};

void draw_soft_glint(Graphics &g, const RectF &area, float center, float width, float slant, Color peak)
{
	const float left = center - width * 0.5f;
	const float slope = slant / area.Height;
	const float dx = width / (1.0f + slope * slope);
	// Align the gradient perpendicular to the slanted band so both edges fade to zero.
	LinearGradientBrush light(PointF(left, area.Y), PointF(left + dx, area.Y + dx * slope), Color(0, peak.GetR(), peak.GetG(), peak.GetB()), peak);
	light.SetBlendBellShape(0.5f);
	const PointF band[] = {{left, area.Y}, {left + width, area.Y}, {left + width - slant, area.GetBottom()}, {left - slant, area.GetBottom()}};
	g.FillPolygon(&light, band, 4);
}

void draw_bar_glint(Graphics &g, const RectF &bar, float fraction, double phase)
{
	if (fraction <= 0.0f || phase >= GLINT_SWEEP_SECONDS)
	{
		return;
	}

	const float filled_width = bar.Width * fraction;
	constexpr float BAND_WIDTH = 24.0f;
	const float x = bar.X - BAND_WIDTH + static_cast<float>(phase / GLINT_SWEEP_SECONDS) * (filled_width + 2.0f * BAND_WIDTH);
	GraphicsPath shape;
	rounded_rect(shape, bar, BAR_CORNER_RADIUS);
	const GraphicsState saved = g.Save();
	g.SetClip(&shape, CombineModeIntersect);
	g.SetClip(RectF(bar.X, bar.Y, filled_width, bar.Height), CombineModeIntersect);
	draw_soft_glint(g, bar, x + BAND_WIDTH * 0.5f, BAND_WIDTH, 6.0f, Color(108, 255, 255, 255));
	g.Restore(saved);
}

void draw_defense_glass(Graphics &g, float row_y, const DefenseIndicator &indicator, const Layout &layout)
{
	if (indicator.remaining <= 0.0)
	{
		return;
	}

	const bool active = indicator.phase == DefensePhase::ACTIVE;
	const bool broken = indicator.phase == DefensePhase::BROKEN;
	const bool perfect = indicator.phase == DefensePhase::PERFECT;
	const double age = indicator.age;
	const double flash = active ? 0.0 : std::pow(std::max(0.0, 1.0 - std::max(0.0, age - DEFENSE_FLASH_HOLD_SECONDS) / (DEFENSE_FLASH_SECONDS - DEFENSE_FLASH_HOLD_SECONDS)), 2.0);
	const float name_x = NAME_X + 2 * WEAPON_ICON + WEAPON_GAP + ICON_NAME_GAP;
	const RectF pane(name_x, row_y + 2.0f, NAME_X + layout.name_width() - name_x, ROW_HEIGHT - 4.0f);
	const auto tint = [&](double alpha, bool pale = false) {
		const BYTE visible_alpha = static_cast<BYTE>(std::clamp(alpha, 0.0, 255.0));

		if (perfect)
		{
			return Color(visible_alpha, Q_INDICATOR_VIOLET.GetR(), Q_INDICATOR_VIOLET.GetG(), Q_INDICATOR_VIOLET.GetB());
		}

		if (broken)
		{
			return Color(visible_alpha, 255, 35, 26);
		}

		return Color(visible_alpha, 255, pale ? 248 : 213, pale ? 204 : 103);
	};
	GraphicsPath shape;
	rounded_rect(shape, RectF(pane.X + 0.5f, pane.Y + 0.5f, pane.Width - 1.0f, pane.Height - 1.0f), 4.0f);
	const GraphicsState saved = g.Save();
	g.SetClip(pane, CombineModeIntersect);
	g.SetClip(&shape, CombineModeIntersect);

	const double base_alpha = perfect ? 128.0 : (active ? 112.0 : 88.0);
	const double flash_alpha = broken ? 60.0 : (perfect ? 70.0 : 80.0);
	const SolidBrush glass(tint(base_alpha + flash_alpha * flash));
	g.FillPath(&glass, &shape);
	const SolidBrush upper(tint(23.0 + 22.0 * flash, true));
	g.FillRectangle(&upper, pane.X, pane.Y, pane.Width, pane.Height * 0.44f);

	if (!broken)
	{
		// A continuous reflection reverses direction instead of resetting offscreen.
		const float sweep = static_cast<float>((1.0 - std::cos(age * 2.0 * 3.141592653589793 / DEFENSE_GLINT_SECONDS)) * 0.5);
		constexpr float REFLECTION_HALF_WIDTH = 22.0f;
		constexpr float REFLECTION_SLANT = 13.0f;
		const float x = pane.X + REFLECTION_HALF_WIDTH + REFLECTION_SLANT + sweep * (pane.Width - 2.0f * REFLECTION_HALF_WIDTH - REFLECTION_SLANT);

		const Color reflection = perfect ? Color(120, 240, 211, 255) : tint(100.0, true);
		draw_soft_glint(g, pane, x, 2.0f * REFLECTION_HALF_WIDTH, REFLECTION_SLANT, reflection);
		// Separate spectral fringes from the bright core so the colors remain visible.
		// Compensate for the impact overlay that dims the result's spectral colors.
		const double spectrum_gain = active ? 1.0 : 1.35 + 0.45 * flash;
		draw_soft_glint(g, pane, x - 14.0f, 20.0f, REFLECTION_SLANT, Color(static_cast<BYTE>(65.0 * spectrum_gain), 255, 85, 115));
		draw_soft_glint(g, pane, x, 18.0f, REFLECTION_SLANT, Color(static_cast<BYTE>(40.0 * spectrum_gain), 95, 255, 140));
		draw_soft_glint(g, pane, x + 14.0f, 20.0f, REFLECTION_SLANT, Color(static_cast<BYTE>(65.0 * spectrum_gain), 95, 145, 255));
	}

	if (flash > 0.0)
	{
		const double impact_alpha = broken ? 150.0 : (perfect ? 125.0 : 165.0);
		const SolidBrush impact(tint(impact_alpha * flash, !broken));
		g.FillPath(&impact, &shape);
	}

	g.Restore(saved);
}

void draw_contributions(Graphics &g, const FontFamily *family, const CasterStat &stat, std::uint64_t total_damage, std::uint64_t total_healing, Color player_color, float row_y, NumericAtlas &numbers, double glint_phase, double damage_share, const Layout &layout)
{
	const RectF damage_bar(static_cast<float>(layout.bar_x()), row_y + BAR_LABEL_H, static_cast<float>(layout.contribution_width), static_cast<float>(BAR_H));
	const RectF heal_bar(damage_bar.X, damage_bar.Y + BAR_H + BAR_GAP, damage_bar.Width, damage_bar.Height);
	const float damage_fraction = static_cast<float>(std::clamp(share_fraction(stat.damage, total_damage), 0.0, 1.0));
	const float heal_fraction = static_cast<float>(std::clamp(share_fraction(stat.healing, total_healing), 0.0, 1.0));
	draw_rounded_bar(g, damage_bar, BAR_CORNER_RADIUS, damage_fraction, player_color);
	draw_bar_glint(g, damage_bar, damage_fraction, glint_phase);
	const Color damage_text = lighten(player_color, DAMAGE_TEXT_LIGHTEN);
	const float column_scale = static_cast<float>(layout.contribution_width) / BAR_W;
	const float percent_width = DAMAGE_PERCENT_W * column_scale;
	const float value_width = (BAR_W - DAMAGE_PERCENT_W) * 0.5f * column_scale;
	const RectF percent_label(layout.bar_x() + BAR_LABEL_INSET, row_y, percent_width - 2.0f * BAR_LABEL_INSET, BAR_LABEL_H);
	const RectF damage_label(layout.bar_x() + percent_width + BAR_LABEL_INSET, row_y, value_width - 2.0f * BAR_LABEL_INSET, BAR_LABEL_H);
	const RectF healing_label(layout.bar_x() + value_width + percent_width + BAR_LABEL_INSET, row_y, value_width - 2.0f * BAR_LABEL_INSET, BAR_LABEL_H);

	numbers.draw(g, compact_value(stat.damage), family, damage_text, damage_label, StringAlignmentNear);

	const std::wstring damage_percentage = std::to_wstring(std::lround(damage_share * 100.0)) + L'%';
	numbers.draw(g, damage_percentage, family, damage_text, percent_label, StringAlignmentNear, DAMAGE_PERCENT_SIZE);

	if (stat.healing > 0)
	{
		draw_rounded_bar(g, heal_bar, BAR_CORNER_RADIUS, heal_fraction, HEAL_BAR_GREEN);
		draw_bar_glint(g, heal_bar, heal_fraction, glint_phase < 0.08 ? GLINT_PERIOD_SECONDS : glint_phase - 0.08);
		numbers.draw(g, compact_value(stat.healing), family, HEAL_TEXT_GREEN, healing_label, StringAlignmentFar);
	}
}

std::wstring utf8_to_wide(const std::string &text)
{
	if (text.empty())
	{
		return {};
	}

	const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);

	if (needed <= 0)
	{
		return {};
	}

	std::wstring result(static_cast<std::size_t>(needed), L'\0');
	MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), result.data(), needed);

	return result;
}

std::wstring overlay_message(const std::wstring &body, bool show_dot_warning, CaptureMode mode, const std::string &recording, bool large_scale)
{
	std::wstring message;
	const auto append = [&](std::wstring_view text) {
		if (text.empty())
		{
			return;
		}

		if (!message.empty())
		{
			message += L'\n';
		}

		message += text;
	};

	// Mode notices are rebuilt every frame from the current view.
	if (show_dot_warning)
	{
		append(L"Доты других игроков не учитываются.");
	}

	if (mode == CaptureMode::RawSocket)
	{
		append(L"Безопасный режим отключён.\nОверлей работает, но для безопасности вы можете сменить режим кнопкой со щитом вверху.");
	}

	append(utf8_to_wide(recording));

	if (large_scale)
	{
		append(L"Массовый бой: часть урона может быть пропущена.");
	}

	append(body);

	return message;
}

// Draw a pen stroke twice: first in OUTLINE_COLOR 2 px wider, then in the icon
// colour. The extra width spreads 1 px on each side, producing the same near-black
// 1 px outline the text glyphs carry, so every control reads as an outlined glyph.
void outlined_stroke(const std::function<void(const Pen &)> &draw, float width, const Color &color)
{
	Pen outline(OUTLINE_COLOR, width + 2.0f);
	outline.SetStartCap(LineCapRound);
	outline.SetEndCap(LineCapRound);
	draw(outline);

	Pen fg(color, width);
	fg.SetStartCap(LineCapRound);
	fg.SetEndCap(LineCapRound);
	draw(fg);
}

// Fill a closed shape with the same 1 px near-black outline: four 1 px offset
// copies in OUTLINE_COLOR, then the icon colour on top — mirroring draw_text_label.
void outlined_fill(Graphics &g, const std::function<void(const SolidBrush &)> &fill, const Color &color)
{
	const SolidBrush outline(OUTLINE_COLOR);
	const SolidBrush fg(color);
	constexpr float OUTLINE_OFFSETS[][2] = {{-1.0f, 0.0f}, {1.0f, 0.0f}, {0.0f, -1.0f}, {0.0f, 1.0f}};

	for (const auto &[dx, dy] : OUTLINE_OFFSETS)
	{
		const GraphicsState state = g.Save();
		g.TranslateTransform(dx, dy);
		fill(outline);
		g.Restore(state);
	}

	fill(fg);
}

void draw_screenshot_icon(Graphics &g, int left, int top)
{
	const float cx = static_cast<float>(left) + BUTTON * 0.5f;
	const float cy = static_cast<float>(top) + BUTTON * 0.5f;
	const PointF body[] = {{cx - 6.0f, cy - 3.0f}, {cx - 3.0f, cy - 3.0f}, {cx - 2.0f, cy - 5.0f}, {cx + 2.0f, cy - 5.0f}, {cx + 3.0f, cy - 3.0f}, {cx + 6.0f, cy - 3.0f}, {cx + 6.0f, cy + 5.0f}, {cx - 6.0f, cy + 5.0f}};

	outlined_stroke([&](const Pen &p) {
		g.DrawPolygon(&p, body, 8);
		g.DrawEllipse(&p, cx - 2.0f, cy - 1.0f, 4.0f, 4.0f);
	}, 1.5f, Color(255, 205, 210, 215));
}

void draw_reset_icon(Graphics &g, int left, int top)
{
	const float cx = static_cast<float>(left) + BUTTON / 2.0f;
	const float cy = static_cast<float>(top) + BUTTON / 2.0f;
	const float r = (CONTROL_GLYPH_SIZE - CONTROL_STROKE) * 0.5f;
	const Color color(255, 205, 210, 215);

	// The clockwise tangent points into the right-hand gap, keeping the head distinct.
	outlined_stroke([&](const Pen &p) {
		g.DrawArc(&p, cx - r, cy - r, 2.0f * r, 2.0f * r, 45.0f, 270.0f);
	}, CONTROL_STROKE, color);

	const PointF head[] = {
		PointF(cx + 5.0f, cy - 1.0f),
		PointF(cx + 0.5f, cy - 1.5f),
		PointF(cx + 4.5f, cy - 5.5f),
	};
	outlined_fill(g, [&](const SolidBrush &b) {
		g.FillPolygon(&b, head, 3);
	}, color);
}

void draw_history_icon(Graphics &g, const RECT &bounds)
{
	const float cx = static_cast<float>(bounds.left) + BUTTON * 0.5f;
	const float cy = static_cast<float>(bounds.top) + BUTTON * 0.5f;
	outlined_stroke([&](const Pen &pen) {
		g.DrawRectangle(&pen, cx - 5.0f, cy - 6.0f, 10.0f, 12.0f);
		for (const float y : {-3.0f, 0.0f, 3.0f})
		{
			g.DrawLine(&pen, cx - 2.0f, cy + y, cx + 2.0f, cy + y);
		}
	}, 1.4f, Color(255, 205, 210, 215));
}

void draw_sort_icon(Graphics &g, const RECT &bounds, bool ascending)
{
	const float cx = static_cast<float>(bounds.left) + BUTTON * 0.5f;
	const float cy = static_cast<float>(bounds.top) + BUTTON * 0.5f;
	const float direction = ascending ? -1.0f : 1.0f;
	outlined_stroke([&](const Pen &pen) {
		g.DrawLine(&pen, cx - 6, cy - 4, cx + 1, cy - 4);
		g.DrawLine(&pen, cx - 6, cy, cx - 1, cy);
		g.DrawLine(&pen, cx - 6, cy + 4, cx - 3, cy + 4);
		g.DrawLine(&pen, cx + 4, cy - 5, cx + 4, cy + 5);
		g.DrawLine(&pen, cx + 2, cy + 3 * direction, cx + 4, cy + 5 * direction);
		g.DrawLine(&pen, cx + 6, cy + 3 * direction, cx + 4, cy + 5 * direction);
	}, 1.4f, Color(255, 205, 210, 215));
}

void draw_lock_icon(Graphics &g, int left, int top, bool locked)
{
	const float cx = static_cast<float>(left) + BUTTON * 0.5f;
	const float cy = static_cast<float>(top) + BUTTON * 0.5f;
	const Color color = locked ? Color(255, 255, 210, 80) : Color(255, 225, 230, 235);

	outlined_stroke([&](const Pen &p) {
		g.DrawLine(&p, cx - 3.0f, cy + 1.0f, cx - 3.0f, cy - 2.0f);
		g.DrawArc(&p, cx - 3.0f, cy - 5.0f, 6.0f, 6.0f, 180.0f, locked ? 180.0f : 135.0f);

		if (locked)
		{
			g.DrawLine(&p, cx + 3.0f, cy - 2.0f, cx + 3.0f, cy + 1.0f);
		}

		g.DrawRectangle(&p, cx - 5.0f, cy, 10.0f, 5.0f);
	}, CONTROL_STROKE, color);

	const SolidBrush fill(color);
	g.FillRectangle(&fill, cx - 0.5f, cy + 2.0f, 1.0f, 1.0f);
}

void draw_close_icon(Graphics &g, int left, int top)
{
	const float cx = static_cast<float>(left) + BUTTON * 0.5f;
	const float cy = static_cast<float>(top) + BUTTON * 0.5f;
	const Color color(255, 230, 100, 100);

	outlined_stroke([&](const Pen &p) {
		g.DrawLine(&p, cx - 5.0f, cy - 5.0f, cx + 5.0f, cy + 5.0f);
		g.DrawLine(&p, cx + 5.0f, cy - 5.0f, cx - 5.0f, cy + 5.0f);
	}, CONTROL_STROKE, color);
}

// A left-pointing triangle: the target-cycle button. Same outlined-fill treatment
// as the other control glyphs so it reads as a button rather than bare text.
void draw_cycle_icon(Graphics &g, int left, int top)
{
	const Color color(255, 205, 210, 215);
	const float cx = static_cast<float>(left) + CYCLE_BUTTON / 2.0f;
	const float cy = static_cast<float>(top) + CYCLE_BUTTON / 2.0f;
	constexpr float R = CONTROL_GLYPH_SIZE * 0.5f;

	PointF triangle[3] = {
		PointF(cx + R, cy - R),
		PointF(cx + R, cy + R),
		PointF(cx - R, cy),
	};
	outlined_fill(g, [&](const SolidBrush &b) {
		g.FillPolygon(&b, triangle, 3);
	}, color);
}

void draw_mode_icon(Graphics &g, int left, int top, CaptureMode mode)
{
	const float cx = static_cast<float>(left) + BUTTON * 0.5f;
	const float cy = static_cast<float>(top) + BUTTON * 0.5f;

	// One shield shape for both capture modes: the checkmark marks the default
	// Npcap state, while raw socket keeps the same shield in grey without it.
	const bool npcap = (mode == CaptureMode::Npcap);
	GraphicsPath shield;
	shield.AddLine(cx, cy - 6.0f, cx + 4.5f, cy - 4.5f);
	shield.AddBezier(cx + 4.5f, cy - 4.5f, cx + 4.5f, cy + 1.5f, cx + 3.5f, cy + 4.0f, cx, cy + 6.0f);
	shield.AddBezier(cx, cy + 6.0f, cx - 3.5f, cy + 4.0f, cx - 4.5f, cy + 1.5f, cx - 4.5f, cy - 4.5f);
	shield.CloseFigure();
	outlined_fill(g, [&](const SolidBrush &fill) {
		g.FillPath(&fill, &shield);
	}, npcap ? Color(255, 44, 125, 77) : Color(255, 100, 110, 120));
	const Pen rim(npcap ? CONTROL_ON_GREEN : Color(255, 159, 170, 181), 1.2f);
	g.DrawPath(&rim, &shield);

	if (npcap)
	{
		const PointF check[] = {{cx - 2.5f, cy}, {cx - 0.5f, cy + 2.0f}, {cx + 2.5f, cy - 1.5f}};
		const Pen tick(Color(255, 187, 240, 204), 1.2f);
		g.DrawLines(&tick, check, 3);
	}
}

void draw_dot_icon(Graphics &g, int left, int top, bool enabled)
{
	const float cx = static_cast<float>(left) + BUTTON * 0.5f;
	const float cy = static_cast<float>(top) + BUTTON * 0.5f;
	GraphicsPath flame;
	flame.AddBezier(cx + 1.0f, cy - 8.0f, cx, cy - 4.5f, cx - 3.0f, cy - 2.5f, cx - 2.0f, cy - 0.5f);
	flame.AddBezier(cx - 2.0f, cy - 0.5f, cx - 2.8f, cy - 0.7f, cx - 3.0f, cy - 1.8f, cx - 3.0f, cy - 3.0f);
	flame.AddBezier(cx - 3.0f, cy - 3.0f, cx - 5.5f, cy + 1.5f, cx - 3.5f, cy + 5.5f, cx, cy + 5.5f);
	flame.AddBezier(cx, cy + 5.5f, cx + 4.5f, cy + 5.5f, cx + 5.0f, cy + 0.5f, cx + 3.0f, cy - 2.5f);
	flame.AddBezier(cx + 3.0f, cy - 2.5f, cx + 2.8f, cy - 0.5f, cx + 1.6f, cy - 1.3f, cx + 1.0f, cy - 8.0f);
	flame.CloseFigure();
	outlined_fill(g, [&](const SolidBrush &fill) {
		g.FillPath(&fill, &flame);
	}, enabled ? Color(255, 242, 130, 44) : Color(255, 65, 73, 82));

	if (enabled)
	{
		GraphicsPath core;
		core.AddBezier(cx + 0.5f, cy - 2.0f, cx + 0.5f, cy + 0.5f, cx - 2.0f, cy + 1.0f, cx - 1.5f, cy + 3.5f);
		core.AddBezier(cx - 1.5f, cy + 3.5f, cx, cy + 6.0f, cx + 3.5f, cy + 3.0f, cx + 0.5f, cy - 2.0f);
		core.CloseFigure();
		const SolidBrush glow(Color(255, 255, 225, 125));
		g.FillPath(&glow, &core);
	} else
	{
		const Pen rim(Color(255, 135, 147, 159), 1.0f);
		g.DrawPath(&rim, &flame);
	}
}

// Width of a single-line label at `size` in `family`, measured with the same
// GDI+ line box the outlined draw pass uses, so measured and drawn widths agree.
float measure_label(Graphics &g, const wchar_t *text, const FontFamily *family, float size)
{
	const Font font(family, size, TEXT_STYLE, UnitPixel);
	RectF bounds;
	g.MeasureString(text, -1, &font, PointF{}, &bounds);

	return bounds.Width;
}

// These assets already carry their colours and outlines; no extra tint pass is needed.
void draw_icon(Graphics &g, Gdiplus::Bitmap *bitmap, int left, int top, int size)
{
	if (!bitmap)
	{
		return;
	}

	const INT w = static_cast<INT>(bitmap->GetWidth());
	const INT h = static_cast<INT>(bitmap->GetHeight());
	const Rect dest(left, top, size, size);
	g.DrawImage(bitmap, dest, 0, 0, w, h, UnitPixel);
}

struct DeathLabel
{
	std::wstring text;
	float x = 0.0f;
	float text_width = 0.0f;
	float width = 0.0f;
	bool skull = false;
	bool left = false;
};

// Prefer independent numbers over decoration. Keeping every possible last
// placement lets a later marker move its neighbour left instead of merging it.
std::vector<DeathLabel> layout_death_labels(Graphics &g, const std::vector<std::pair<float, int>> &markers, const FontFamily *family, const RectF &bar, bool has_skull)
{
	if (markers.empty())
	{
		return {};
	}

	constexpr float GAP = 3.0f; // includes the text outline and separation from ticks
	std::vector<std::size_t> sorted(markers.size());

	for (std::size_t i = 0; i < sorted.size(); ++i)
	{
		sorted[i] = i;
	}

	std::stable_sort(sorted.begin(), sorted.end(), [&](auto a, auto b) {
		return markers[a].first < markers[b].first;
	});

	struct Placement
	{
		DeathLabel label;
		// Lexicographic score: fewer merges, more skulls, tighter groups, right side.
		std::tuple<int, int, float, int> score;
		int previous = -1;
	};
	std::vector<Placement> placements;
	std::vector<std::vector<int>> ending(markers.size() + 1);
	const auto text_width = [&](const std::wstring &text) {
		return std::ceil(measure_label(g, text.c_str(), family, TEXT_SIZE)) + 2.0f;
	};

	for (std::size_t end = 1; end <= sorted.size(); ++end)
	{
		for (std::size_t first = 0; first < end; ++first)
		{
			std::vector<std::size_t> chronology(sorted.begin() + first, sorted.begin() + end);
			std::sort(chronology.begin(), chronology.end());
			std::wstring text;

			for (auto index : chronology)
			{
				text += (text.empty() ? L"" : L",") + std::to_wstring(markers[index].second);
			}

			const float digits = text_width(text);
			const float first_x = std::round(markers[sorted[first]].first);
			const float last_x = std::round(markers[sorted[end - 1]].first);

			for (bool with_skull : {true, false})
			{
				if (with_skull && !has_skull)
				{
					continue;
				}

				const float width = digits + (with_skull ? DEATH_SKULL_GAP + DEATH_SKULL : 0);

				if (width > bar.Width)
				{
					continue;
				}

				for (bool left : {false, true})
				{
					const float x = std::clamp(left ? first_x - GAP - width : last_x + GAP, bar.X, bar.GetRight() - width);
					Placement candidate{{text, x, digits, width, with_skull, left}, {static_cast<int>(end - first - 1), with_skull ? -1 : 0, last_x - first_x, left ? 1 : 0}};
					bool found = first == 0;

					for (int previous : ending[first])
					{
						const auto &prior = placements[previous];

						if (prior.label.x + prior.label.width + GAP > x)
						{
							continue;
						}

						const auto &[merges, skulls, span, sides] = prior.score;
						const auto score = std::make_tuple(merges + static_cast<int>(end - first - 1), skulls - static_cast<int>(with_skull), span + last_x - first_x, sides + static_cast<int>(left));

						if (!found || score < candidate.score)
						{
							candidate.score = score;
							candidate.previous = previous;
							found = true;
						}
					}

					if (found)
					{
						ending[end].push_back(static_cast<int>(placements.size()));
						placements.push_back(std::move(candidate));
					}
				}
			}
		}
	}

	std::vector<DeathLabel> labels;

	if (!ending.back().empty())
	{
		int best = *std::min_element(ending.back().begin(), ending.back().end(), [&](int a, int b) {
			return placements[a].score < placements[b].score;
		});

		while (best >= 0)
		{
			labels.push_back(placements[best].label);
			best = placements[best].previous;
		}

		std::reverse(labels.begin(), labels.end());
	} else
	{
		// A full wipe can exceed the entire row even without icons. Keep the font
		// readable and report omitted ranks explicitly rather than clipping them.
		std::wstring prefix;
		DeathLabel label;
		label.skull = has_skull;

		for (std::size_t count = 0; count < markers.size(); ++count)
		{
			const std::wstring text = prefix + (prefix.empty() ? L"" : L" ") + L"+" + std::to_wstring(markers.size() - count);
			const float digits = text_width(text);
			const float width = digits + (has_skull ? DEATH_SKULL_GAP + DEATH_SKULL : 0);

			if (width > bar.Width)
			{
				break;
			}

			label = {text, std::clamp(markers.front().first + GAP, bar.X, bar.GetRight() - width), digits, width, has_skull, false};
			prefix += (prefix.empty() ? L"" : L",") + std::to_wstring(markers[count].second);
		}

		labels.push_back(std::move(label));
	}

	return labels;
}

void draw_death_markers(Graphics &g, const std::vector<std::pair<float, int>> &markers, const FontFamily *family, const RectF &bar, float row_y, int row_h, Gdiplus::Bitmap *skull)
{
	Pen pen(STALE_GRAY, 2.0f);
	pen.SetStartCap(LineCapRound);
	pen.SetEndCap(LineCapRound);

	for (const auto &[x, rank] : markers)
	{
		const float line_x = std::round(x);
		// Extend beside the rank label so its HP tick remains easy to follow.
		g.DrawLine(&pen, line_x, row_y, line_x, bar.GetBottom());
	}

	StringFormat format(StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
	format.SetLineAlignment(StringAlignmentCenter);

	for (const auto &label : layout_death_labels(g, markers, family, bar, skull != nullptr))
	{
		const float icon_space = label.skull ? static_cast<float>(DEATH_SKULL_GAP + DEATH_SKULL) : 0.0f;
		const float text_x = label.x + (label.left ? icon_space : 0);
		draw_text_label(g, label.text.c_str(), family, TEXT_SIZE, WHITE_TEXT, RectF(text_x + 1.0f, row_y + center_nudge(TEXT_SIZE), label.text_width, static_cast<float>(row_h)), &format);

		if (label.skull)
		{
			const int skull_x = static_cast<int>(label.left ? label.x : label.x + label.text_width + DEATH_SKULL_GAP);
			draw_icon(g, skull, skull_x, static_cast<int>(row_y) + (row_h - DEATH_SKULL) / 2, DEATH_SKULL);
		}
	}
}

enum class RoleIcon
{
	TANK,
	HEALER,
	DAMAGE
};

RoleIcon role_for(const WeaponPair &weapons)
{
	const auto has = [&](WeaponType type) {
		const auto id = static_cast<std::uint8_t>(type);
		return weapons.first == id || weapons.second == id;
	};

	if (has(WeaponType::SWORD_AND_SHIELD) && (has(WeaponType::GREATSWORD) || has(WeaponType::WAND)))
	{
		return RoleIcon::TANK;
	}

	if (has(WeaponType::WAND) && has(WeaponType::LONGBOW))
	{
		return RoleIcon::HEALER;
	}

	return RoleIcon::DAMAGE;
}

Color role_color(RoleIcon role)
{
	switch (role)
	{
		case RoleIcon::TANK:
			return Color(255, 120, 175, 255); // lighter blue
		case RoleIcon::HEALER:
			return Color(255, 120, 240, 150); // lighter green
		case RoleIcon::DAMAGE:
			return Color(255, 255, 140, 140); // lighter red
	}

	return WHITE_TEXT;
}

void draw_weapon_icon(Graphics &g, Gdiplus::Bitmap *bitmap, int left, int top, Color color)
{
	if (!bitmap)
	{
		return;
	}

	// Tint the weapon to the role color while preserving its shading: bright
	// highlights stay bright and the source's dark edges/internal lines stay dark,
	// so each weapon reads as an outlined glyph instead of a flat silhouette.
	const float cr = static_cast<float>(color.GetR()) / 255.0f;
	const float cg = static_cast<float>(color.GetG()) / 255.0f;
	const float cb = static_cast<float>(color.GetB()) / 255.0f;

	// Map source luminance (Rec.601) onto [floor, 1.0] of the role color so the
	// darkest source pixels become a darker role shade, never pure black.
	constexpr float floor = 0.45f;
	constexpr float slope = 0.55f;

	// GDI+ multiplies a row vector [R,G,B,A,1] by this matrix, so the translation
	// (the floor) sits in the last row.
	ColorMatrix tint = {
		cr * slope * 0.299f,
		cg * slope * 0.299f,
		cb * slope * 0.299f,
		0.0f,
		0.0f,
		cr * slope * 0.587f,
		cg * slope * 0.587f,
		cb * slope * 0.587f,
		0.0f,
		0.0f,
		cr * slope * 0.114f,
		cg * slope * 0.114f,
		cb * slope * 0.114f,
		0.0f,
		0.0f,
		0.0f,
		0.0f,
		0.0f,
		1.0f,
		0.0f,
		cr * floor,
		cg * floor,
		cb * floor,
		0.0f,
		1.0f,
	};

	ImageAttributes tint_attr;
	tint_attr.SetColorMatrix(&tint, ColorMatrixFlagsDefault, ColorAdjustTypeBitmap);

	// A near-black outline, matching the text, keeps the icon readable on a light
	// background: draw the silhouette solid OUTLINE_COLOR shifted 1 px in each
	// cardinal direction, then the colored icon on top.
	const float or_ = static_cast<float>(OUTLINE_COLOR.GetR()) / 255.0f;
	const float og_ = static_cast<float>(OUTLINE_COLOR.GetG()) / 255.0f;
	const float ob_ = static_cast<float>(OUTLINE_COLOR.GetB()) / 255.0f;
	ColorMatrix outline = {
		0.0f,
		0.0f,
		0.0f,
		0.0f,
		0.0f,
		0.0f,
		0.0f,
		0.0f,
		0.0f,
		0.0f,
		0.0f,
		0.0f,
		0.0f,
		0.0f,
		0.0f,
		0.0f,
		0.0f,
		0.0f,
		1.0f,
		0.0f,
		or_,
		og_,
		ob_,
		0.0f,
		1.0f,
	};

	ImageAttributes outline_attr;
	outline_attr.SetColorMatrix(&outline, ColorMatrixFlagsDefault, ColorAdjustTypeBitmap);

	const INT w = static_cast<INT>(bitmap->GetWidth());
	const INT h = static_cast<INT>(bitmap->GetHeight());
	constexpr int OFF[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};

	for (const auto &[dx, dy] : OFF)
	{
		const Rect outline_dest(left + dx, top + dy, WEAPON_ICON, WEAPON_ICON);
		g.DrawImage(bitmap, outline_dest, 0, 0, w, h, UnitPixel, &outline_attr);
	}

	const Rect dest(left, top, WEAPON_ICON, WEAPON_ICON);
	g.DrawImage(bitmap, dest, 0, 0, w, h, UnitPixel, &tint_attr);
}

// Settings persist under LOCALAPPDATA instead of HKCU so the overlay leaves no
// identifiable registry key; the values survive restarts and the location is neutral.
std::wstring settings_path()
{
	std::wstring path(MAX_PATH, L'\0');
	const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", path.data(), static_cast<DWORD>(path.size()));

	if (!length || length >= path.size())
	{
		return {};
	}

	path.resize(length);
	path += L"\\overlay_window\\settings.cfg";
	return path;
}

// Optional trailing values keep older configs compatible: mode, DoT, size, zoom, column.
struct Settings
{
	int x = 24;
	int y = 24;
	bool locked = false;
	CaptureMode mode = CaptureMode::Npcap;
	bool include_periodic_damage = true;
	int width = DEFAULT_WIDTH;
	int height = DEFAULT_HEIGHT;
	int zoom = DEFAULT_ZOOM;
	int contribution_width = BAR_W;
};

// The capture thread's startup fallback can overlap window-thread setting changes.
std::mutex settings_mutex;

bool read_settings(Settings &settings)
{
	const std::wstring path = settings_path();

	if (path.empty())
	{
		return false;
	}

	const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

	if (file == INVALID_HANDLE_VALUE)
	{
		return false;
	}

	char buffer[128];
	DWORD read = 0;
	const BOOL ok = ReadFile(file, buffer, sizeof(buffer) - 1, &read, nullptr);
	CloseHandle(file);

	if (!ok)
	{
		return false;
	}

	buffer[read] = '\0';
	int parsed_x = 0, parsed_y = 0, parsed_locked = 0, parsed_mode = 0, parsed_periodic = 1;
	long long parsed_width = DEFAULT_WIDTH, parsed_height = DEFAULT_HEIGHT;
	long long parsed_zoom = DEFAULT_ZOOM;
	long long parsed_contribution_width = BAR_W;
	const int count = sscanf_s(buffer, "%d %d %d %d %d %lld %lld %lld %lld", &parsed_x, &parsed_y, &parsed_locked, &parsed_mode, &parsed_periodic, &parsed_width, &parsed_height, &parsed_zoom, &parsed_contribution_width);

	if (count < 3)
	{
		return false;
	}

	settings.x = parsed_x;
	settings.y = parsed_y;
	settings.locked = parsed_locked != 0;
	settings.mode = (count >= 4 && parsed_mode == 1) ? CaptureMode::RawSocket : CaptureMode::Npcap;
	settings.include_periodic_damage = count < 5 || parsed_periodic != 0;
	settings.width = static_cast<int>(std::clamp(parsed_width, 1LL, static_cast<long long>(std::numeric_limits<int>::max())));
	settings.height = static_cast<int>(std::clamp(parsed_height, 1LL, static_cast<long long>(std::numeric_limits<int>::max())));
	settings.zoom = static_cast<int>(std::clamp(parsed_zoom, static_cast<long long>(MIN_ZOOM), static_cast<long long>(MAX_ZOOM)));
	settings.contribution_width = static_cast<int>(std::clamp(parsed_contribution_width, static_cast<long long>(BAR_W), static_cast<long long>(std::numeric_limits<int>::max())));
	return true;
}

void write_settings(const Settings &settings)
{
	const std::wstring path = settings_path();

	if (path.empty())
	{
		return;
	}

	const std::wstring directory = path.substr(0, path.find_last_of(L'\\'));
	CreateDirectoryW(directory.c_str(), nullptr); // already-exists is fine

	const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

	if (file == INVALID_HANDLE_VALUE)
	{
		return;
	}

	char buffer[128];
	const int length = std::snprintf(buffer, sizeof(buffer), "%d %d %d %d %d %d %d %d %d", settings.x, settings.y, settings.locked ? 1 : 0, settings.mode == CaptureMode::RawSocket ? 1 : 0, settings.include_periodic_damage ? 1 : 0, settings.width, settings.height, settings.zoom, settings.contribution_width);
	DWORD written = 0;
	WriteFile(file, buffer, static_cast<DWORD>(length), &written, nullptr);
	CloseHandle(file);
}

POINT load_window_position()
{
	std::lock_guard lock(settings_mutex);
	Settings settings;
	read_settings(settings);
	POINT pos{settings.x, settings.y};

	// recover the controls after a monitor is unplugged
	const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
	const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
	const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
	const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);

	if (pos.x < vx || pos.x >= vx + vw || pos.y < vy || pos.y >= vy + vh)
	{
		pos = POINT{24, 24};
	}

	return pos;
}

SIZE load_window_size()
{
	std::lock_guard lock(settings_mutex);
	Settings settings;
	read_settings(settings);

	return SIZE{settings.width, settings.height};
}

int load_zoom()
{
	std::lock_guard lock(settings_mutex);
	Settings settings;
	read_settings(settings);

	return settings.zoom;
}

int load_contribution_width()
{
	std::lock_guard lock(settings_mutex);
	Settings settings;
	read_settings(settings);

	return settings.contribution_width;
}

void save_window_geometry(const RECT &rect, int zoom, int contribution_width)
{
	std::lock_guard lock(settings_mutex);
	Settings settings;
	read_settings(settings);
	settings.x = rect.left;
	settings.y = rect.top;
	settings.width = rect.right - rect.left;
	settings.height = rect.bottom - rect.top;
	settings.zoom = zoom;
	settings.contribution_width = contribution_width;
	write_settings(settings);
}

// Restores the drag-lock state; unlocked on first run so the overlay can be dragged.
bool load_locked()
{
	std::lock_guard lock(settings_mutex);
	Settings settings;
	read_settings(settings);
	return settings.locked;
}

void save_locked(bool locked)
{
	std::lock_guard lock(settings_mutex);
	Settings settings;
	read_settings(settings);
	settings.locked = locked;
	write_settings(settings);
}

CaptureMode load_mode()
{
	std::lock_guard lock(settings_mutex);
	Settings settings;
	read_settings(settings);
	return settings.mode;
}

void save_mode(CaptureMode mode)
{
	std::lock_guard lock(settings_mutex);
	Settings settings;
	read_settings(settings);
	settings.mode = mode;
	write_settings(settings);
}

bool load_periodic_damage()
{
	std::lock_guard lock(settings_mutex);
	Settings settings;
	read_settings(settings);

	return settings.include_periodic_damage;
}

void save_periodic_damage(bool enabled)
{
	std::lock_guard lock(settings_mutex);
	Settings settings;
	read_settings(settings);
	settings.include_periodic_damage = enabled;
	write_settings(settings);
}

std::vector<std::uint8_t> load_resource(int id)
{
	// RT_RCDATA resolves to the ANSI form without UNICODE; use the wide form.
	const auto type = MAKEINTRESOURCEW(10);
	const HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(id), type);

	if (!res)
	{
		return {};
	}

	const HGLOBAL handle = LoadResource(nullptr, res);

	if (!handle)
	{
		return {};
	}

	const void *data = LockResource(handle);
	const DWORD size = SizeofResource(nullptr, res);

	if (!data || !size)
	{
		return {};
	}

	const auto *begin = static_cast<const std::uint8_t *>(data);

	return std::vector<std::uint8_t>(begin, begin + size);
}

// Resource id per WeaponType (index 0 unused).
constexpr int WEAPON_RESOURCE[] = {
	0,
	IDR_WEAPON_DAGGER,
	IDR_WEAPON_SWORD,
	IDR_WEAPON_SWORD2H,
	IDR_WEAPON_STAFF,
	IDR_WEAPON_BOW,
	IDR_WEAPON_CROSSBOW,
	IDR_WEAPON_WAND,
	IDR_WEAPON_SPEAR,
	IDR_WEAPON_ORB,
};

static_assert(std::size(WEAPON_RESOURCE) == MAX_WEAPON_ID + 1);

constexpr int RANK_RESOURCE[] = {IDR_RANK_GOLD, IDR_RANK_SILVER, IDR_RANK_BRONZE};

// Decodes an embedded PNG into a GDI+ bitmap. Bitmap::FromStream reads lazily,
// so the returned stream must outlive the bitmap and is returned in stream_out.
Gdiplus::Bitmap *load_bitmap(const std::vector<std::uint8_t> &bytes, IStream *&stream_out)
{
	stream_out = nullptr;

	if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream_out)))
	{
		return nullptr;
	}

	ULONG written = 0;
	stream_out->Write(bytes.data(), static_cast<ULONG>(bytes.size()), &written);
	LARGE_INTEGER zero{};
	stream_out->Seek(zero, STREAM_SEEK_SET, nullptr);

	Gdiplus::Bitmap *bitmap = Gdiplus::Bitmap::FromStream(stream_out);

	if (!bitmap || bitmap->GetLastStatus() != Ok)
	{
		delete bitmap;
		stream_out->Release();
		stream_out = nullptr;
		return nullptr;
	}

	return bitmap;
}

} // namespace

struct OverlayAnimation
{
	std::array<double, static_cast<std::size_t>(ControlButton::COUNT)> button_pressed_at{};

	void press(ControlButton button, double now)
	{
		button_pressed_at[static_cast<std::size_t>(button)] = now;
	}

	struct Identity
	{
		int rank = 0;
		std::wstring name;
		bool stale = false;
		std::uint8_t first_weapon = 0;
		std::uint8_t second_weapon = 0;
		bool operator==(const Identity &) const = default;
	};

	struct Row
	{
		AnimatedValue position;
		AnimatedValue damage;
		AnimatedValue healing;
		AnimatedValue dps;
		AnimatedValue damage_share;
		AnimatedValue dps_trend;
		double sampled_dps = 0.0;
		double dps_sampled_at = -1.0;
		Identity identity;
		std::unique_ptr<Bitmap> image;
	};

	struct IconGlint
	{
		std::vector<std::uint8_t> alpha;
		std::vector<std::uint32_t> pixels;
		// This bitmap references pixels; destroy it before releasing the buffer.
		std::unique_ptr<Bitmap> image;
	};

	std::map<Bitmap *, IconGlint> icon_glints;
	std::vector<std::uint8_t> button_pixels;
	std::map<CasterKey, Row> rows;
	NumericAtlas numbers;
	std::wstring measured_message;
	int message_width = 0;
	int message_height = 0;
	AnimatedValue hp;
	AnimatedValue elapsed;
	AnimatedValue reset_countdown;
	bool countdown_visible = false;
	AnimatedValue damage;
	AnimatedValue healing;
	std::uint64_t target = 0;
	std::uint64_t last_damage = 0;
	bool include_periodic_damage = true;
	bool q_visible = false;
	double q_started = 0.0;
	double q_previous = 0.0;
	UINT frame_ms = IDLE_FRAME_MS;
	double ambient_time = 0.0;
	double last_frame = 0.0;
	std::unique_ptr<Bitmap> liquid;
	std::unique_ptr<Bitmap> muted_liquid;
	IStream *liquid_stream = nullptr;

	~OverlayAnimation()
	{
		liquid.reset();

		if (liquid_stream)
		{
			liquid_stream->Release();
		}
	}
};

namespace
{

double animation_seconds()
{
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void draw_button_background(Graphics &g, const RECT &bounds, ControlButton button, const OverlayAnimation &visual, double now)
{
	const double pressed_at = visual.button_pressed_at[static_cast<std::size_t>(button)];
	const double remaining = std::clamp(1.0 - (now - pressed_at) / BUTTON_PRESS_SECONDS, 0.0, 1.0);
	const double strength = remaining * remaining;
	const RectF rect(static_cast<float>(bounds.left), static_cast<float>(bounds.top), BUTTON, BUTTON);
	const Color background(static_cast<BYTE>(120 + 100 * strength), static_cast<BYTE>(30 + 65 * strength), static_cast<BYTE>(34 + 65 * strength), static_cast<BYTE>(40 + 65 * strength));
	fill_rounded(g, background, rect, CORNER_RADIUS);

	if (strength > 0.0)
	{
		GraphicsPath border;
		rounded_rect(border, RectF(rect.X + 0.5f, rect.Y + 0.5f, rect.Width - 1.0f, rect.Height - 1.0f), CORNER_RADIUS);
		const Pen pen(Color(static_cast<BYTE>(150 * strength), 215, 225, 235), 1.0f);
		g.DrawPath(&pen, &border);
	}
}

std::uint64_t rounded_count(double value)
{
	const double visible = std::max(0.0, value);

	if (visible >= static_cast<double>(std::numeric_limits<std::uint64_t>::max()))
	{
		return std::numeric_limits<std::uint64_t>::max();
	}

	return static_cast<std::uint64_t>(visible + 0.5);
}

std::uint64_t animated_count(const AnimatedValue &value, std::uint64_t exact, double now)
{
	return value.active(now) ? rounded_count(value.value(now)) : exact;
}

void update_dps_trend(OverlayAnimation::Row &row, double dps, double now, bool inactive)
{
	if (row.dps_sampled_at < 0.0 || inactive)
	{
		row.sampled_dps = dps;
		row.dps_sampled_at = now;
		row.dps_trend.set(0.0, now, DPS_COLOR_SECONDS, true);

		return;
	}

	const double elapsed = now - row.dps_sampled_at;

	if (elapsed < DPS_TREND_SAMPLE_SECONDS)
	{
		return;
	}

	// Measure the raw counter over time, independently of animated number updates.
	const double change = (dps - row.sampled_dps) / std::max(1.0, row.sampled_dps) / elapsed;
	const double full_change = change > 0.0 ? DPS_FULL_RISE_CHANGE : DPS_FULL_FALL_CHANGE;
	const double strength = std::clamp((std::abs(change) - DPS_STABLE_CHANGE) / (full_change - DPS_STABLE_CHANGE), 0.0, 1.0);
	row.dps_trend.set(std::copysign(strength, change), now, DPS_COLOR_SECONDS);
	row.sampled_dps = dps;
	row.dps_sampled_at = now;
}

Color dps_trend_color(double trend)
{
	// NumericAtlas caches by ARGB; 65 palette entries keep smooth transitions bounded.
	const double strength = std::round(std::clamp(std::abs(trend), 0.0, 1.0) * 32.0) / 32.0;
	const auto blend = [](Color from, Color to, double amount) {
		const auto channel = [amount](BYTE a, BYTE b) {
			return static_cast<BYTE>(std::lround(a + (b - a) * amount));
		};

		return Color(255, channel(from.GetR(), to.GetR()), channel(from.GetG(), to.GetG()), channel(from.GetB(), to.GetB()));
	};

	if (trend >= 0.0)
	{
		return blend(WHITE_TEXT, Color(255, 114, 198, 142), strength);
	}

	const Color yellow(255, 239, 214, 139);
	const Color orange(255, 234, 166, 102);
	const Color red(255, 230, 112, 110);

	if (strength <= 0.25)
	{
		return blend(WHITE_TEXT, yellow, strength / 0.25);
	}

	if (strength <= 0.6)
	{
		return blend(yellow, orange, (strength - 0.25) / 0.35);
	}

	return blend(orange, red, (strength - 0.6) / 0.4);
}

void draw_liquid(Graphics &g, Bitmap *liquid, Bitmap *muted_liquid, const RectF &bar, float fraction, double now)
{
	if (!liquid || !muted_liquid)
	{
		return;
	}

	const int frame = static_cast<int>(std::fmod(now * 20.0, LIQUID_FRAMES));
	const float tile_width = static_cast<float>(liquid->GetWidth() / 2);
	const float offset = tile_width - static_cast<float>(std::fmod(now * LIQUID_SCROLL_PX_PER_SECOND, tile_width));
	GraphicsPath shape;
	rounded_rect(shape, bar, CORNER_RADIUS);
	const GraphicsState saved = g.Save();
	g.SetClip(&shape);
	const auto draw_tiles = [&](Bitmap *image) {
		for (float x = 0.0f; x < bar.Width; x += tile_width)
		{
			const float width = std::min(tile_width, bar.Width - x);
			const RectF tile(bar.X + x, bar.Y, width, bar.Height);
			g.DrawImage(image, tile, offset, static_cast<float>(frame * HP_BAR_H), width, bar.Height, UnitPixel);
		}
	};

	if (fraction < 1.0f)
	{
		draw_tiles(muted_liquid);
	}

	if (fraction > 0.0f)
	{
		g.SetClip(RectF(bar.X, bar.Y, bar.Width * fraction, bar.Height), CombineModeIntersect);
		draw_tiles(liquid);
	}

	g.Restore(saved);
	const Pen border(OUTLINE_COLOR, 1.0f);
	g.DrawPath(&border, &shape);
}

// Multiply the smooth highlight by the PNG alpha, keeping transparent holes intact.
void draw_icon_glint(Graphics &g, Bitmap *icon, int x, int y, int size, double phase, OverlayAnimation &visual)
{
	if (!icon || phase >= GLINT_SWEEP_SECONDS)
	{
		return;
	}

	auto &cache = visual.icon_glints[icon];

	if (!cache.image || cache.image->GetWidth() != static_cast<UINT>(size))
	{
		OverlayAnimation::IconGlint prepared;
		prepared.pixels.assign(static_cast<std::size_t>(size) * size, 0);
		prepared.image = std::make_unique<Bitmap>(size, size, size * 4, PixelFormat32bppPARGB, reinterpret_cast<BYTE *>(prepared.pixels.data()));

		if (prepared.image->GetLastStatus() != Ok)
		{
			throw std::runtime_error("Icon glint bitmap allocation failed");
		}

		{
			Graphics mask(prepared.image.get());

			if (mask.DrawImage(icon, 0, 0, size, size) != Ok)
			{
				throw std::runtime_error("Icon glint mask rendering failed");
			}
		}

		prepared.alpha.resize(prepared.pixels.size());

		for (std::size_t i = 0; i < prepared.pixels.size(); ++i)
		{
			prepared.alpha[i] = static_cast<std::uint8_t>(prepared.pixels[i] >> 24);
		}

		// Publish only a complete mask; the old bitmap must release its buffer first.
		cache.image.reset();
		cache = std::move(prepared);
	}

	const double sweep = phase / GLINT_SWEEP_SECONDS * (size + 18) - 7.0;
	const double sigma = size * 0.16;

	for (int row = 0; row < size; ++row)
	{
		for (int column = 0; column < size; ++column)
		{
			const auto index = static_cast<std::size_t>(row) * size + column;
			const double distance = (column + 0.5 - sweep + 9.0 * (row + 0.5) / size) / sigma;
			const auto alpha = static_cast<std::uint32_t>(cache.alpha[index] * 0.45 * std::exp(-0.5 * distance * distance) + 0.5);
			// White in premultiplied ARGB has the same value in all four channels.
			cache.pixels[index] = alpha * 0x01010101u;
		}
	}

	g.DrawImage(cache.image.get(), x, y, size, size);
}

void cache_row_identity(OverlayAnimation::Row &row, const CasterKey &caster, int rank, const CombatSummary &summary, const FontFamily *family, Bitmap *const *icons, Bitmap *const *rank_icons, const Layout &layout, int density)
{
	const auto &stat = summary.casters.at(caster);
	const auto named = summary.caster_names.find(caster);
	const std::wstring name = named != summary.caster_names.end() ? utf8_to_wide(named->second) : L"#" + std::to_wstring(caster.entity_id);
	const auto equipped = summary.caster_weapons.find(caster);
	const WeaponPair weapons = equipped != summary.caster_weapons.end() ? equipped->second : WeaponPair{};
	const OverlayAnimation::Identity identity{rank, name, stat.stale, weapons.first, weapons.second};
	const int image_width = physical_extent(layout.bar_x(), density * 100);
	const int image_height = ROW_HEIGHT * density;

	if (row.image && row.identity == identity && row.image->GetWidth() == static_cast<UINT>(image_width) && row.image->GetHeight() == static_cast<UINT>(image_height))
	{
		return;
	}

	auto image = std::make_unique<Bitmap>(image_width, image_height, PixelFormat32bppPARGB);

	if (image->GetLastStatus() != Ok)
	{
		throw std::runtime_error("Row cache allocation failed");
	}

	{
		Graphics g(image.get());
		g.Clear(Color(0, 0, 0, 0));
		g.ScaleTransform(static_cast<float>(density), static_cast<float>(density));
		g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
		StringFormat format(StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
		format.SetLineAlignment(StringAlignmentCenter);
		format.SetAlignment(StringAlignmentCenter);

		if (rank >= 1 && rank <= 3)
		{
			draw_icon(g, rank_icons[rank - 1], RANK_X + (RANK_W - RANK_ICON_SIZE) / 2, (ROW_HEIGHT - RANK_ICON_SIZE) / 2, RANK_ICON_SIZE);
		} else
		{
			const auto rank_text = std::to_wstring(rank);
			const float size = fit_bold_text(g, rank_text.c_str(), family, RANK_W);
			draw_text_label(g, rank_text.c_str(), family, size, WHITE_TEXT, RectF(RANK_X, center_nudge(size), RANK_W, ROW_HEIGHT), &format);
		}

		const Color role = role_color(role_for(weapons));
		const int icon_y = (ROW_HEIGHT - WEAPON_ICON) / 2;

		if (weapons.first != 0)
		{
			draw_weapon_icon(g, icons[weapons.first], NAME_X, icon_y, role);
		}

		if (weapons.second != 0)
		{
			draw_weapon_icon(g, icons[weapons.second], NAME_X + WEAPON_ICON + WEAPON_GAP, icon_y, role);
		}

		format.SetFormatFlags(StringFormatFlagsNoWrap);
		format.SetAlignment(StringAlignmentNear);
		format.SetTrimming(StringTrimmingEllipsisCharacter);
		const RectF name_layout(NAME_X + NAME_ICON_W, center_nudge(TEXT_SIZE), static_cast<float>(layout.name_width() - NAME_ICON_W), ROW_HEIGHT);
		draw_text_label(g, name.c_str(), family, TEXT_SIZE, stat.stale ? STALE_GRAY : Color(255, 232, 236, 242), name_layout, &format);
	}

	row.identity = identity;
	row.image = std::move(image);
}

} // namespace

Overlay::Overlay()
{
	auto ready = ready_promise.get_future();
	window_thread = std::thread([this] {
		try
		{
			run();
		} catch (...)
		{
			try
			{
				ready_promise.set_exception(std::current_exception());
			} catch (...)
			{
			}
			stop_requested.store(true, std::memory_order_relaxed);
		}
	});

	try
	{
		ready.get();
	} catch (...)
	{
		if (window_thread.joinable())
		{
			window_thread.join();
		}

		throw;
	}
}

Overlay::~Overlay()
{
	if (!stop_requested.exchange(true, std::memory_order_relaxed))
	{
		if (const auto hwnd = window.load())
		{
			PostMessageW(hwnd, WM_CLOSE, 0, 0);
		}
	}

	if (window_thread.joinable())
	{
		window_thread.join();
	}
}

void Overlay::setCaptureMode(CaptureMode value)
{
	mode.store(value, std::memory_order_relaxed);
	save_mode(value);
}

void Overlay::toggleCaptureMode()
{
	const CaptureMode next = mode.load(std::memory_order_relaxed) == CaptureMode::Npcap ? CaptureMode::RawSocket : CaptureMode::Npcap;
	setCaptureMode(next);
}

void Overlay::update(const CombatSummary &summary)
{
	std::lock_guard lock(mutex);
	latest_summary = summary;
	summary_updated_at = std::chrono::steady_clock::now();
}

void Overlay::showError(std::string message)
{
	std::lock_guard lock(mutex);
	error_text = std::move(message);
}

void Overlay::clearError(std::string_view message)
{
	std::lock_guard lock(mutex);

	if (error_text == message)
	{
		error_text.clear();
	}
}

void Overlay::notifyResetComplete(unsigned request, bool saved)
{
	if (request & FINISH_FROM_HISTORY)
	{
		if (const auto hwnd = window.load()) PostMessageW(hwnd, HISTORY_FINISH_COMPLETE, saved, 0);
	}
}

void Overlay::showRecordingError(std::string message)
{
	std::lock_guard lock(mutex);
	recording_error = std::move(message);
}

void Overlay::release_render_resources()
{
	animation.reset();
	release_render_target();
	delete font_family;
	font_family = nullptr;
	delete fonts;
	fonts = nullptr;

	for (int id = 1; id <= MAX_WEAPON_ID; ++id)
	{
		delete weapon_icons[id];
		weapon_icons[id] = nullptr;

		if (weapon_streams[id])
		{
			weapon_streams[id]->Release();
			weapon_streams[id] = nullptr;
		}
	}

	for (int index = 0; index < 3; ++index)
	{
		delete rank_icons[index];
		rank_icons[index] = nullptr;

		if (rank_streams[index])
		{
			rank_streams[index]->Release();
			rank_streams[index] = nullptr;
		}
	}

	delete skull_icon;
	skull_icon = nullptr;

	if (skull_stream)
	{
		skull_stream->Release();
		skull_stream = nullptr;
	}
}

void Overlay::release_render_target()
{
	delete frame;
	frame = nullptr;

	if (dib_dc)
	{
		if (dib && dib_old)
		{
			SelectObject(dib_dc, dib_old);
		}

		DeleteDC(dib_dc);
		dib_dc = nullptr;
	}

	if (dib)
	{
		DeleteObject(dib);
		dib = nullptr;
	}

	dib_old = nullptr;
	dib_bits = nullptr;
	dib_width = 0;
	dib_height = 0;
}

void Overlay::run()
{
	GdiplusStartupInput gdiplus_input;

	if (GdiplusStartup(&gdiplus_token, &gdiplus_input, nullptr) != Ok)
	{
		throw std::runtime_error("GDI+ startup failed");
	}

	try
	{
		// GDI+ keeps the embedded font in memory and simulates bold from regular.
		font_bytes = load_resource(IDR_FONT);

		if (font_bytes.empty())
		{
			throw std::runtime_error("Embedded font missing");
		}

		fonts = new PrivateFontCollection();
		font_family = new FontFamily();
		int found = 0;

		if (fonts->AddMemoryFont(font_bytes.data(), static_cast<INT>(font_bytes.size())) != Ok || fonts->GetFamilies(1, font_family, &found) != Ok || found != 1)
		{
			throw std::runtime_error("Font loading failed");
		}

		// Decode each embedded weapon icon once; the backing stream stays alive
		// for the bitmap's lifetime (Bitmap::FromStream reads lazily).
		for (int id = 1; id <= MAX_WEAPON_ID; ++id)
		{
			const std::vector<std::uint8_t> bytes = load_resource(WEAPON_RESOURCE[id]);

			if (bytes.empty())
			{
				throw std::runtime_error("Embedded weapon icon missing");
			}

			weapon_icons[id] = load_bitmap(bytes, weapon_streams[id]);

			if (!weapon_icons[id])
			{
				throw std::runtime_error("Embedded weapon icon decode failed");
			}
		}

		for (int index = 0; index < 3; ++index)
		{
			rank_icons[index] = load_bitmap(load_resource(RANK_RESOURCE[index]), rank_streams[index]);

			if (!rank_icons[index] || rank_icons[index]->GetWidth() != 32 || rank_icons[index]->GetHeight() != 32)
			{
				throw std::runtime_error("Embedded rank icon decode failed");
			}
		}

		// Shared bitmap for the death labels that have room for an icon.
		{
			const std::vector<std::uint8_t> bytes = load_resource(IDR_SKULL);

			if (bytes.empty())
			{
				throw std::runtime_error("Embedded skull icon missing");
			}

			skull_icon = load_bitmap(bytes, skull_stream);

			if (!skull_icon)
			{
				throw std::runtime_error("Embedded skull icon decode failed");
			}
		}

		// Window.
		animation = std::make_unique<OverlayAnimation>();
		std::unique_ptr<Bitmap> decoded_liquid(load_bitmap(load_resource(IDR_HP_LIQUID), animation->liquid_stream));

		if (!decoded_liquid || decoded_liquid->GetWidth() != HP_TEXTURE_W || decoded_liquid->GetHeight() != HP_BAR_H * LIQUID_FRAMES)
		{
			throw std::runtime_error("Embedded HP animation decode failed");
		}

		// Match the compositing surface once, rather than converting PNG pixels per frame.
		// Two adjacent tiles let a scrolling crop cross the seam in one draw call.
		animation->liquid = std::make_unique<Bitmap>(2 * HP_TEXTURE_W, HP_BAR_H * LIQUID_FRAMES, PixelFormat32bppPARGB);
		{
			Graphics cache(animation->liquid.get());
			// Keep the caustic ridges crimson instead of pale, foam-like highlights.
			// Bake this into the cache so colour grading costs nothing per frame.
			ColorMatrix caustics = {
				1.35f,
				0.85f,
				0.85f,
				0.0f,
				0.0f,
				0.0f,
				1.0f,
				0.0f,
				0.0f,
				0.0f,
				0.0f,
				0.0f,
				1.0f,
				0.0f,
				0.0f,
				0.0f,
				0.0f,
				0.0f,
				1.0f,
				0.0f,
				-0.1f,
				-0.45f,
				-0.42f,
				0.0f,
				1.0f,
			};
			// Pull the highlights towards deep red water so they do not dominate the bar.
			constexpr float CAUSTIC_CONTRAST = 0.8f;
			constexpr float WATER_RGB[] = {105.0f / 255.0f, 8.0f / 255.0f, 18.0f / 255.0f};

			for (int channel = 0; channel < 3; ++channel)
			{
				for (int source = 0; source < 3; ++source)
				{
					caustics.m[source][channel] *= CAUSTIC_CONTRAST;
				}

				caustics.m[4][channel] = caustics.m[4][channel] * CAUSTIC_CONTRAST + WATER_RGB[channel] * (1.0f - CAUSTIC_CONTRAST);
			}

			ImageAttributes grade;
			grade.SetColorMatrix(&caustics);
			const Rect atlas(0, 0, HP_TEXTURE_W, HP_BAR_H * LIQUID_FRAMES);

			for (int tile = 0; tile < 2; ++tile)
			{
				const Rect destination(tile * atlas.Width, 0, atlas.Width, atlas.Height);

				if (cache.DrawImage(decoded_liquid.get(), destination, 0, 0, atlas.Width, atlas.Height, UnitPixel, &grade) != Ok)
				{
					throw std::runtime_error("HP animation cache failed");
				}
			}
		}

		// Neutral, translucent caustics keep removed HP visually distinct from blood.
		animation->muted_liquid = std::make_unique<Bitmap>(2 * HP_TEXTURE_W, HP_BAR_H * LIQUID_FRAMES, PixelFormat32bppPARGB);
		{
			Graphics cache(animation->muted_liquid.get());
			cache.Clear(Color(0, 0, 0, 0));
			ColorMatrix muted = {};
			muted.m[0][0] = muted.m[0][1] = muted.m[0][2] = 1.6f;
			muted.m[4][0] = muted.m[4][1] = muted.m[4][2] = -0.4f;
			muted.m[3][3] = 0.22f;
			muted.m[4][4] = 1.0f;
			ImageAttributes grade;
			grade.SetColorMatrix(&muted);
			const Rect atlas(0, 0, HP_TEXTURE_W, HP_BAR_H * LIQUID_FRAMES);

			for (int tile = 0; tile < 2; ++tile)
			{
				const Rect destination(tile * atlas.Width, 0, atlas.Width, atlas.Height);

				if (cache.DrawImage(decoded_liquid.get(), destination, 0, 0, atlas.Width, atlas.Height, UnitPixel, &grade) != Ok)
				{
					throw std::runtime_error("Muted HP animation cache failed");
				}
			}
		}

		decoded_liquid.reset();
		animation->liquid_stream->Release();
		animation->liquid_stream = nullptr;

		const HINSTANCE instance = GetModuleHandleW(nullptr);
		WNDCLASSEXW wc{};
		wc.cbSize = sizeof(wc);
		wc.lpfnWndProc = wndproc;
		wc.hInstance = instance;
		wc.lpszClassName = OVERLAY_WINDOW_CLASS;
		wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_APPICON));
		wc.hIconSm = LoadIconW(instance, MAKEINTRESOURCEW(IDI_APPICON));
		wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); // IDC_ARROW

		if (!RegisterClassExW(&wc))
		{
			throw std::runtime_error("Window registration failed");
		}

		const POINT pos = load_window_position();
		{
			const HDC screen = GetDC(nullptr);
			Status status;
			{
				Graphics measure(screen);
				Font font(font_family, TEXT_SIZE, TEXT_STYLE, UnitPixel);
				RectF bounds;
				status = measure.MeasureString(L"ШШ…", -1, &font, PointF{}, &bounds);
				minimum_logical_width = std::max(MIN_TOOLBAR_W, FIXED_ROW_W + static_cast<int>(std::ceil(bounds.Width)));
				minimum_message_height = static_cast<int>(std::ceil(2.0f * font.GetHeight(&measure) + 2.0f * MESSAGE_INSET));
			}
			ReleaseDC(nullptr, screen);

			if (status != Ok)
			{
				throw std::runtime_error("Minimum window size measurement failed");
			}
		}

		zoom_percent = load_zoom();
		preferred_contribution_width = load_contribution_width();
		minimum_width = physical_extent(minimum_logical_width, zoom_percent);
		minimum_height = physical_extent(HEADER_HEIGHT + minimum_message_height + ROW_HEIGHT + LIST_BOTTOM_PADDING, zoom_percent);
		const SIZE saved_size = load_window_size();
		const int width = std::max(minimum_width, static_cast<int>(saved_size.cx));
		const int height = std::max(minimum_height, static_cast<int>(saved_size.cy));
		pinned = load_locked();
		mode.store(load_mode(), std::memory_order_relaxed);
		include_periodic_damage = load_periodic_damage();
		window = CreateWindowExW(WINDOW_EX_STYLE, OVERLAY_WINDOW_CLASS, L"", WINDOW_STYLE, pos.x, pos.y, width, height, nullptr, nullptr, instance, this);

		if (!window)
		{
			UnregisterClassW(OVERLAY_WINDOW_CLASS, instance);
			throw std::runtime_error("Window creation failed");
		}

		const SIZE button_size{width, physical_extent(BUTTON_ROW_TOP + BUTTON, zoom_percent)};
		button_window = CreateWindowExW(WINDOW_EX_STYLE, OVERLAY_WINDOW_CLASS, L"", WINDOW_STYLE, pos.x, pos.y, button_size.cx, button_size.cy, window.load(), nullptr, instance, this);

		if (!button_window)
		{
			throw std::runtime_error("Button window creation failed");
		}

		const RECT cycle = physical_rect(cycle_rect(), zoom_percent);
		cycle_window = CreateWindowExW(WINDOW_EX_STYLE, OVERLAY_WINDOW_CLASS, L"", WINDOW_STYLE, pos.x + cycle.left, pos.y + cycle.top, cycle.right - cycle.left, cycle.bottom - cycle.top, window.load(), nullptr, instance, this);

		if (!cycle_window)
		{
			throw std::runtime_error("Cycle window creation failed");
		}

		SetWindowPos(window.load(), HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
		SetTimer(window.load(), 1, IDLE_FRAME_MS, nullptr);
		ready_promise.set_value();

		MSG message{};

		while (!stop_requested.load(std::memory_order_relaxed) && GetMessageW(&message, nullptr, 0, 0) > 0)
		{
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
	} catch (...)
	{
		release_render_resources();

		if (const auto hwnd = window.exchange(nullptr))
		{
			DestroyWindow(hwnd);
		}

		UnregisterClassW(OVERLAY_WINDOW_CLASS, GetModuleHandleW(nullptr));
		GdiplusShutdown(gdiplus_token);
		stop_requested.store(true, std::memory_order_relaxed);
		throw;
	}

	release_render_resources();

	if (const auto hwnd = window.exchange(nullptr))
	{
		DestroyWindow(hwnd);
	}

	UnregisterClassW(OVERLAY_WINDOW_CLASS, GetModuleHandleW(nullptr));
	GdiplusShutdown(gdiplus_token);
	stop_requested.store(true, std::memory_order_relaxed);
}

bool Overlay::prepare_render_target(int width, int height)
{
	if (frame && dib_width == width && dib_height == height)
	{
		return true;
	}

	// Keep the last usable surface until every replacement resource is ready.
	std::unique_ptr<Bitmap> next_frame(new Bitmap(width, height, PixelFormat32bppPARGB));

	if (!next_frame || next_frame->GetLastStatus() != Ok)
	{
		return false;
	}

	BITMAPINFO bi{};
	bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bi.bmiHeader.biWidth = width;
	bi.bmiHeader.biHeight = -height;
	bi.bmiHeader.biPlanes = 1;
	bi.bmiHeader.biBitCount = 32;
	bi.bmiHeader.biCompression = BI_RGB;
	void *next_bits = nullptr;
	const HDC screen = GetDC(nullptr);
	const HBITMAP next_dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &next_bits, nullptr, 0);
	ReleaseDC(nullptr, screen);

	if (!next_dib)
	{
		return false;
	}

	const HDC next_dc = CreateCompatibleDC(nullptr);

	if (!next_dc)
	{
		DeleteObject(next_dib);

		return false;
	}

	const HGDIOBJ next_old = SelectObject(next_dc, next_dib);

	if (!next_old || next_old == HGDI_ERROR)
	{
		DeleteDC(next_dc);
		DeleteObject(next_dib);

		return false;
	}

	release_render_target();
	frame = next_frame.release();
	dib = next_dib;
	dib_dc = next_dc;
	dib_old = next_old;
	dib_bits = next_bits;
	dib_width = width;
	dib_height = height;

	return true;
}

bool Overlay::copy_screenshot()
{
	if (!frame || dib_width <= 0 || dib_height <= 0)
	{
		return false;
	}

	// Use the complete frame, before locked-mode buttons are split into popup windows.
	// An opaque background keeps text readable in applications that discard alpha.
	Bitmap screenshot(dib_width, dib_height, PixelFormat24bppRGB);
	{
		Graphics g(&screenshot);

		if (g.Clear(Color(255, 16, 18, 22)) != Ok || g.DrawImage(frame, 0, 0, dib_width, dib_height) != Ok)
		{
			return false;
		}
	}

	const std::size_t stride = (static_cast<std::size_t>(dib_width) * 3 + 3) & ~std::size_t{3};
	const std::size_t pixels_size = stride * static_cast<std::size_t>(dib_height);
	const HGLOBAL memory = GlobalAlloc(GHND, sizeof(BITMAPINFOHEADER) + pixels_size);
	void *contents = memory ? GlobalLock(memory) : nullptr;

	if (!contents)
	{
		if (memory)
		{
			GlobalFree(memory);
		}

		return false;
	}

	const Rect bounds(0, 0, dib_width, dib_height);
	BitmapData pixels{};

	if (screenshot.LockBits(&bounds, ImageLockModeRead, PixelFormat24bppRGB, &pixels) != Ok)
	{
		GlobalUnlock(memory);
		GlobalFree(memory);

		return false;
	}

	auto *header = static_cast<BITMAPINFOHEADER *>(contents);
	header->biSize = sizeof(BITMAPINFOHEADER);
	header->biWidth = dib_width;
	header->biHeight = dib_height;
	header->biPlanes = 1;
	header->biBitCount = 24;
	header->biCompression = BI_RGB;
	header->biSizeImage = static_cast<DWORD>(pixels_size);
	auto *destination = reinterpret_cast<std::uint8_t *>(header + 1);
	const auto *source = static_cast<const std::uint8_t *>(pixels.Scan0);

	for (int row = 0; row < dib_height; ++row)
	{
		// CF_DIB uses bottom-up scanlines; GDI+ exposes the top row with a signed stride.
		std::memcpy(destination + row * stride, source + static_cast<std::ptrdiff_t>(dib_height - 1 - row) * pixels.Stride, static_cast<std::size_t>(dib_width) * 3);
	}

	screenshot.UnlockBits(&pixels);
	GlobalUnlock(memory);

	if (!OpenClipboard(window.load()))
	{
		GlobalFree(memory);

		return false;
	}

	const bool copied = EmptyClipboard() && SetClipboardData(CF_DIB, memory) != nullptr;
	CloseClipboard();

	if (!copied)
	{
		GlobalFree(memory);
	}

	return copied;
}

void Overlay::render() noexcept
{
	// Layered-window presentation and size corrections can synchronously send WM_SIZE.
	if (rendering)
	{
		return;
	}

	rendering = true;
	// Exceptions must not cross the Windows callback boundary. The timer retries
	// rendering without interrupting capture or discarding the last presented frame.
	try
	{
		render_frame();
	} catch (const std::exception &error)
	{
		OutputDebugStringA(error.what());
	} catch (...)
	{
		OutputDebugStringA("Overlay rendering failed");
	}

	rendering = false;
}

void Overlay::update_zoom(int pointer_x)
{
	const int span = zoom_drag_track.right - zoom_drag_track.left;

	if (!zoom_dragging || span <= 0)
	{
		return;
	}

	const auto offset = std::clamp(static_cast<long long>(pointer_x) - zoom_drag_track.left, 0LL, static_cast<long long>(span));
	const int percent = MIN_ZOOM + static_cast<int>((offset * (MAX_ZOOM - MIN_ZOOM) + span / 2) / span);

	if (percent != pending_zoom_percent)
	{
		pending_zoom_percent = percent;
		render();
	}
}

void Overlay::finish_zoom_drag(bool apply)
{
	if (!zoom_dragging)
	{
		return;
	}

	zoom_dragging = false;

	if (apply)
	{
		zoom_percent = pending_zoom_percent;
	}

	if (GetCapture() == window.load())
	{
		ReleaseCapture();
	}

	render();
	RECT rect{};

	if (GetWindowRect(window.load(), &rect))
	{
		save_window_geometry(rect, zoom_percent, preferred_contribution_width);
	}
}

void Overlay::update_splitter(int pointer_x)
{
	if (!splitter_dragging)
	{
		return;
	}

	RECT client{};
	GetClientRect(window.load(), &client);
	const int width = std::max(minimum_logical_width, logical_extent(client.right, zoom_percent));
	const POINT point = logical_point(POINT{pointer_x, 0}, zoom_percent);
	const auto boundary = static_cast<long long>(point.x) - splitter_grab_offset;
	const auto requested = Layout{width}.dps_x() - COLUMN_GAP - boundary;
	const int maximum = BAR_W + (width - minimum_logical_width);
	const int next = static_cast<int>(std::clamp(requested, static_cast<long long>(BAR_W), static_cast<long long>(maximum)));

	if (next != preferred_contribution_width)
	{
		preferred_contribution_width = next;
		render();
	}
}

void Overlay::finish_splitter_drag()
{
	if (!splitter_dragging)
	{
		return;
	}

	splitter_dragging = false;

	if (GetCapture() == window.load())
	{
		ReleaseCapture();
	}

	RECT rect{};

	if (GetWindowRect(window.load(), &rect))
	{
		save_window_geometry(rect, zoom_percent, preferred_contribution_width);
	}
}

void Overlay::update_window_drag(POINT screen_point) noexcept
{
	if (!window_dragging)
	{
		return;
	}

	try
	{
		const auto dx = static_cast<long long>(screen_point.x) - window_drag_origin.x;
		const auto dy = static_cast<long long>(screen_point.y) - window_drag_origin.y;
		const bool from_left = resize_edge == HTLEFT || resize_edge == HTTOPLEFT || resize_edge == HTBOTTOMLEFT;
		const bool from_right = resize_edge == HTRIGHT || resize_edge == HTTOPRIGHT || resize_edge == HTBOTTOMRIGHT;
		const bool from_top = resize_edge == HTTOP || resize_edge == HTTOPLEFT || resize_edge == HTTOPRIGHT;
		const bool from_bottom = resize_edge == HTBOTTOM || resize_edge == HTBOTTOMLEFT || resize_edge == HTBOTTOMRIGHT;
		auto left = static_cast<long long>(window_drag_rect.left);
		auto top = static_cast<long long>(window_drag_rect.top);
		const auto right = static_cast<long long>(window_drag_rect.right) + (from_right ? dx : 0);
		const auto bottom = static_cast<long long>(window_drag_rect.bottom) + (from_bottom ? dy : 0);
		UINT flags = SWP_NOZORDER | SWP_NOACTIVATE;
		int width = 0;
		int height = 0;

		if (resize_edge == HTNOWHERE)
		{
			left += dx;
			top += dy;
			flags |= SWP_NOSIZE;
		} else
		{
			left += from_left ? dx : 0;
			top += from_top ? dy : 0;
			const auto maximum = static_cast<long long>(std::numeric_limits<int>::max());
			minimum_width = physical_extent(minimum_logical_width, zoom_percent);
			width = static_cast<int>(std::clamp(right - left, static_cast<long long>(minimum_width), maximum));

			if (from_left)
			{
				left = right - width;
			}

			const int message_height = measure_message_height(animation->measured_message, logical_extent(width, zoom_percent));
			minimum_height = physical_extent(HEADER_HEIGHT + std::max(minimum_message_height, message_height) + ROW_HEIGHT + LIST_BOTTOM_PADDING, zoom_percent);
			height = static_cast<int>(std::clamp(bottom - top, static_cast<long long>(minimum_height), maximum));

			if (from_top)
			{
				top = bottom - height;
			}
		}

		const auto coordinate = [](long long value) {
			return static_cast<int>(std::clamp(value, static_cast<long long>(std::numeric_limits<int>::min()), static_cast<long long>(std::numeric_limits<int>::max())));
		};
		// Keep off-screen coordinates and large dimensions out of native frame validation.
		SetWindowPos(window.load(), nullptr, coordinate(left), coordinate(top), width, height, flags);
	} catch (const std::exception &error)
	{
		OutputDebugStringA(error.what());
	} catch (...)
	{
		OutputDebugStringA("Overlay drag failed");
	}
}

void Overlay::finish_window_drag()
{
	if (!window_dragging)
	{
		return;
	}

	window_dragging = false;
	resize_edge = HTNOWHERE;

	if (GetCapture() == window.load())
	{
		ReleaseCapture();
	}

	RECT rect{};

	if (GetWindowRect(window.load(), &rect))
	{
		save_window_geometry(rect, zoom_percent, preferred_contribution_width);
	}
}

int Overlay::measure_message_height(const std::wstring &message, int width)
{
	auto &visual = *animation;

	if (message == visual.measured_message && width == visual.message_width)
	{
		return visual.message_height;
	}

	int height = 0;

	if (!message.empty())
	{
		const HDC screen = GetDC(nullptr);
		Status status;
		{
			Graphics measure(screen);
			Font font(font_family, TEXT_SIZE, TEXT_STYLE, UnitPixel);
			StringFormat format;
			// Even one character per line fits; measurement has no fixed height ceiling.
			const float measure_height = 2.0f * static_cast<float>(message.size() + 1) * font.GetHeight(&measure);
			const RectF text_layout(0.0f, 0.0f, static_cast<float>(width - 2 * MARGIN), measure_height);
			RectF bounds;
			status = measure.MeasureString(message.c_str(), -1, &font, text_layout, &format, &bounds);
			const double text_height = std::ceil(bounds.Height + 2 * MESSAGE_INSET);
			const int max_text_height = std::numeric_limits<int>::max() - HEADER_HEIGHT - ROW_HEIGHT - LIST_BOTTOM_PADDING;

			if (status == Ok && (!std::isfinite(text_height) || text_height > max_text_height))
			{
				status = ValueOverflow;
			}

			if (status == Ok)
			{
				height = std::max(ROW_HEIGHT, static_cast<int>(text_height));
			}
		}
		ReleaseDC(nullptr, screen);

		if (status != Ok)
		{
			throw std::runtime_error("Message measurement failed");
		}
	}

	// Transient measurement failures never replace a usable cache entry.
	visual.measured_message = message;
	visual.message_width = width;
	visual.message_height = height;

	return height;
}

void Overlay::render_frame()
{
	const HWND hwnd = window.load();

	if (!hwnd || !font_family)
	{
		return;
	}

	RECT client{};
	GetClientRect(hwnd, &client);
	const float scale = zoom_percent / 100.0f;
	minimum_width = physical_extent(minimum_logical_width, zoom_percent);
	const int pixel_width = std::max(minimum_width, static_cast<int>(client.right));
	const int width = logical_extent(pixel_width, zoom_percent);
	const int available_contribution_width = BAR_W + (width - minimum_logical_width);
	const Layout layout{width, std::clamp(preferred_contribution_width, BAR_W, available_contribution_width)};

	CombatSummary summary;
	std::string error;
	std::string recording;
	{
		std::lock_guard lock(mutex);
		summary = latest_summary.damageView(include_periodic_damage);

		// The snapshot and window refresh independently; age the countdown at draw time.
		const double age = std::chrono::duration<double>(std::chrono::steady_clock::now() - summary_updated_at).count();

		if (summary.target_cast_remaining > 0.0)
		{
			summary.target_cast_remaining = std::max(0.0, summary.target_cast_remaining - age);
			summary.target_q_attack = summary.target_q_attack && summary.target_cast_remaining > 0.0;
		}

		for (auto &[key, defense] : summary.caster_defenses)
		{
			defense.age += age;
			defense.remaining = std::max(0.0, defense.remaining - age);
		}

		error = error_text;
		recording = recording_error;
	}

	if (mode.load(std::memory_order_relaxed) == CaptureMode::RawSocket && error.starts_with("Npcap не установлен."))
	{
		// The capture thread can still publish the old backend's error after a mode switch.
		error.clear();
	}

	std::vector<CasterKey> order;
	order.reserve(summary.casters.size());

	for (const auto &[caster, stat] : summary.casters)
	{
		order.push_back(caster);
	}

	// Sort on the unanimated snapshot values. Damage is taken from the same
	// (direct-only or combined) view used by the displayed damage and DPS.
	std::map<CasterKey, std::wstring> nicknames;
	if (player_sort == PlayerSort::Nickname)
	{
		for (const auto &[caster, name] : summary.caster_names)
			nicknames.try_emplace(caster, utf8_to_wide(name));
	}
	const auto nickname_order = [&](const CasterKey &a, const CasterKey &b) {
		const auto left = nicknames.find(a), right = nicknames.find(b);
		if (left == nicknames.end() || right == nicknames.end()) return 0;
		const int result = CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE, left->second.c_str(), -1,
			right->second.c_str(), -1, nullptr, nullptr, 0);
		return result ? result - CSTR_EQUAL : left->second.compare(right->second);
	};
	const auto compare = [](auto a, auto b) { return a < b ? -1 : b < a ? 1 : 0; };
	std::sort(order.begin(), order.end(), [&](const CasterKey &a, const CasterKey &b) {
		const auto &left = summary.casters.at(a), &right = summary.casters.at(b);
		int result = 0;
		switch (player_sort)
		{
			case PlayerSort::Damage: result = compare(left.damage, right.damage); break;
			case PlayerSort::Dps:
				result = compare(std::isfinite(left.dps) ? left.dps : 0.0, std::isfinite(right.dps) ? right.dps : 0.0);
				break;
			case PlayerSort::Healing: result = compare(left.healing, right.healing); break;
			case PlayerSort::Nickname:
				// Unknown names stay after named players in either direction.
				if (nicknames.contains(a) != nicknames.contains(b)) return nicknames.contains(a);
				result = nickname_order(a, b);
				break;
		}
		if (result) return player_sort_ascending ? result < 0 : result > 0;
		// Identity breaks ties in either direction; equal rows don't reshuffle.
		return a < b;
	});

	// A death-marker row sits between the target name and the HP bar. Its space
	// is always reserved while combat is shown, so the HP bar and the list below
	// never shift when the first marker appears; markers are drawn only when at
	// least one player died and the target's maximum HP is known.
	const bool has_death_row = summary.started && error.empty() && !summary.death_marks.empty() && summary.target_max_hp > 0;
	// The target-cycle button shows only when the combat has more than one target.
	const bool show_cycle = summary.started && summary.target_count >= 2;
	const float hp_bar_y = static_cast<float>(HP_BAR_Y_WITH_DEATH);
	const int header_height = static_cast<int>(hp_bar_y) + HP_BAR_H + 4;
	const RectF hp_bar(MARGIN, hp_bar_y, static_cast<float>(layout.hp_right() - MARGIN), HP_BAR_H);

	// While idle, put the error directly below the buttons.
	const int content_top = summary.started ? header_height : NAME_Y;
	// Capture errors replace the list. The name hint accompanies the ID rows.
	// Use the roster for warnings so resizing cannot toggle the warning and row count in a loop.
	const int candidates = error.empty() ? static_cast<int>(order.size()) : 0;
	const bool names_missing = candidates > 0 && std::none_of(order.begin(), order.begin() + candidates, [&](const CasterKey &caster) {
		return summary.caster_names.contains(caster);
	});
	const std::wstring body = names_missing
								  ? L"Имена и оружие игроков неизвестны.\nВступите в группу или перезайдите в подземелье."
								  : utf8_to_wide(error);
	const std::wstring message = overlay_message(body, include_periodic_damage && candidates >= 2, mode.load(std::memory_order_relaxed), recording, candidates > 12);

	auto &visual = *animation;
	const int message_height = measure_message_height(message, width);

	minimum_height = physical_extent(HEADER_HEIGHT + std::max(minimum_message_height, message_height) + ROW_HEIGHT + LIST_BOTTOM_PADDING, zoom_percent);
	const int pixel_height = std::max(minimum_height, static_cast<int>(client.bottom));
	const int height = logical_extent(pixel_height, zoom_percent);
	const int players = std::min(candidates, (height - content_top - message_height - LIST_BOTTOM_PADDING) / ROW_HEIGHT);
	splitter_rect = RECT{layout.bar_x() - COLUMN_GAP, std::max(HEADER_HEIGHT, content_top + message_height), layout.bar_x(), height - LIST_BOTTOM_PADDING};

	// Resolve each death to its visible list rank and place its mark at the
	// target's HP fraction at that death. Ranks beyond the visible list are skipped.
	std::vector<std::pair<float, int>> death_markers;

	if (has_death_row)
	{
		std::map<CasterKey, int> rank_by_caster;

		for (int rank = 1; rank <= players; ++rank)
		{
			rank_by_caster.try_emplace(order[rank - 1], rank);
		}

		for (const auto &mark : summary.death_marks)
		{
			const auto found = rank_by_caster.find(mark.caster);

			if (found == rank_by_caster.end())
			{
				continue;
			}

			const double fraction = std::clamp(static_cast<double>(mark.target_hp) / static_cast<double>(summary.target_max_hp), 0.0, 1.0);
			death_markers.emplace_back(hp_bar.X + static_cast<float>(fraction * hp_bar.Width), found->second);
		}
	}

	// Each visible row uses its displayed rank for its badge and color. The HP
	// segments use the same order/colors, but always encode actual damage share.
	std::vector<std::pair<double, Color>> hp_segments;

	if (summary.started && summary.has_target_hp && summary.target_max_hp > 0 && players > 0 && summary.total_damage > 0)
	{
		hp_segments.reserve(static_cast<std::size_t>(players));

		for (int rank = 1; rank <= players; ++rank)
		{
			const CasterStat &stat = summary.casters.at(order[rank - 1]);
			hp_segments.emplace_back(share_fraction(stat.damage, summary.total_damage), rank_color(rank));
		}
	}

	const double now = animation_seconds();
	const bool changed_damage_view = visual.include_periodic_damage != include_periodic_damage;
	const bool reset_animation = !summary.started || visual.target != summary.target_id || (!changed_damage_view && summary.total_damage < visual.last_damage);
	const bool reset_rows = reset_animation || changed_damage_view;

	if (reset_rows)
	{
		// A different numerator is a new baseline, not a change in combat DPS.
		visual.rows.clear();
	}

	if (reset_animation)
	{
		visual.q_visible = false;
		visual.q_started = 0.0;
		visual.q_previous = 0.0;
	}

	visual.target = summary.target_id;
	visual.last_damage = summary.total_damage;
	visual.include_periodic_damage = include_periodic_damage;
	visual.damage.set(static_cast<double>(summary.total_damage), now, NUMBER_SECONDS, reset_rows);
	visual.healing.set(static_cast<double>(summary.total_healing), now, NUMBER_SECONDS, reset_animation);
	visual.hp.set(static_cast<double>(summary.target_hp), now, NUMBER_SECONDS, reset_animation || summary.target_hp == 0);
	visual.elapsed.set(summary.elapsed, now, NUMBER_SECONDS, reset_animation);
	visual.reset_countdown.set(summary.reset_countdown, now, NUMBER_SECONDS, reset_animation || !visual.countdown_visible || summary.reset_countdown == 0);
	visual.countdown_visible = summary.reset_countdown > 0;
	bool transitioning = visual.damage.active(now) || visual.healing.active(now) || visual.hp.active(now) || visual.elapsed.active(now) || visual.reset_countdown.active(now);
	bool moving = false;

	// Raster text caches must have enough pixels for the selected zoom.
	const int density = (zoom_percent + 99) / 100;
	visual.numbers.setDensity(density);

	for (int rank = 0; rank < players; ++rank)
	{
		const CasterKey &key = order[rank];
		const CasterStat &stat = summary.casters.at(key);
		auto &row = visual.rows[key];
		row.position.set(rank * ROW_HEIGHT, now, ROW_MOVE_SECONDS);
		row.damage.set(static_cast<double>(stat.damage), now, NUMBER_SECONDS, stat.stale || stat.stopped);
		row.healing.set(static_cast<double>(stat.healing), now, NUMBER_SECONDS, stat.stale || stat.stopped);
		row.dps.set(stat.dps, now, NUMBER_SECONDS, stat.stale || stat.stopped);
		row.damage_share.set(share_fraction(stat.damage, summary.total_damage), now, NUMBER_SECONDS);
		update_dps_trend(row, stat.dps, now, stat.stale || stat.stopped);
		transitioning = transitioning || row.position.active(now) || row.damage.active(now) || row.healing.active(now) || row.dps.active(now) || row.damage_share.active(now) || row.dps_trend.active(now);
		moving = moving || row.position.active(now);
		cache_row_identity(row, key, rank + 1, summary, font_family, weapon_icons, rank_icons, layout, density);
	}

	// Keep only visible identities; target history and hidden rows do not grow a cache.
	std::erase_if(visual.rows, [&](const auto &entry) {
		return std::find(order.begin(), order.begin() + players, entry.first) == order.begin() + players;
	});
	const bool ambient = summary.started && (players > 0 || (summary.has_target_hp && summary.target_max_hp > 0));

	if (ambient && visual.last_frame > 0.0)
	{
		visual.ambient_time += now - visual.last_frame;
	}

	visual.last_frame = now;

	if (summary.target_q_attack && !visual.q_visible)
	{
		visual.q_previous = visual.q_started;
		visual.q_started = now;
	} else if (summary.target_q_attack && now - visual.q_started >= Q_BEAT_SECONDS)
	{
		// Stay on cadence after a delayed frame without replaying missed beats.
		visual.q_started = now - std::fmod(now - visual.q_started, Q_BEAT_SECONDS);
		visual.q_previous = visual.q_started - Q_BEAT_SECONDS;
	}

	visual.q_visible = summary.target_q_attack;
	const bool q_ripple = visual.q_started > 0.0 && now - visual.q_started < Q_RIPPLE_SECONDS;
	const bool button_feedback = std::any_of(visual.button_pressed_at.begin(), visual.button_pressed_at.end(), [&](double pressed_at) {
		return now - pressed_at < BUTTON_PRESS_SECONDS;
	});
	const bool defense_effect = std::any_of(order.begin(), order.begin() + players, [&](const CasterKey &key) {
		const auto defense = summary.caster_defenses.find(key);

		return defense != summary.caster_defenses.end() && defense->second.remaining > 0.0;
	});
	moving = moving || q_ripple || button_feedback || defense_effect;
	const UINT frame_ms = moving ? FAST_FRAME_MS : (ambient || transitioning ? AMBIENT_FRAME_MS : IDLE_FRAME_MS);

	if (frame_ms != visual.frame_ms)
	{
		SetTimer(hwnd, 1, frame_ms, nullptr);
		visual.frame_ms = frame_ms;
	}

	CombatSummary displayed_hp;
	displayed_hp.has_target_hp = summary.has_target_hp;
	displayed_hp.target_hp = animated_count(visual.hp, summary.target_hp, now);
	displayed_hp.target_max_hp = summary.target_max_hp;
	displayed_hp.target_max_hp_exact = summary.target_max_hp_exact;
	const auto displayed_damage = animated_count(visual.damage, summary.total_damage, now);
	const auto displayed_healing = animated_count(visual.healing, summary.total_healing, now);

	if (!prepare_render_target(pixel_width, pixel_height))
	{
		return;
	}

	// Content may raise the minimum, but never shrink a user-selected viewport.
	if (client.right != pixel_width || client.bottom != pixel_height)
	{
		RECT rect{};
		GetWindowRect(hwnd, &rect);
		const bool from_top = resize_edge == HTTOP || resize_edge == HTTOPLEFT || resize_edge == HTTOPRIGHT;
		const int top = from_top ? rect.bottom - pixel_height : rect.top;
		SetWindowPos(hwnd, nullptr, rect.left, top, pixel_width, pixel_height, SWP_NOZORDER | SWP_NOACTIVATE);
		GetWindowRect(hwnd, &rect);
		save_window_geometry(rect, zoom_percent, preferred_contribution_width);
	}

	{
		Graphics g(frame);
		g.ScaleTransform(scale, scale);
		g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
		g.SetSmoothingMode(SmoothingModeAntiAlias);
		g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
		// Nonzero alpha also makes the rounded corners usable as resize handles.
		g.Clear(Color(pinned ? 0 : 1, 0, 0, 0));

		// The unlocked panel gives the entire area a nonzero alpha for dragging.
		if (!pinned)
		{
			fill_rounded(g, PANEL_BACKGROUND, RectF(0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height)), PANEL_CORNER_RADIUS);
			draw_zoom(g, font_family, width, zoom_dragging ? pending_zoom_percent : zoom_percent);
		}

		auto draw_label = [&](const wchar_t *text, Color color, const RectF &layout, StringAlignment alignment, float size = TEXT_SIZE) {
			StringFormat fmt;
			fmt.SetAlignment(alignment);
			fmt.SetLineAlignment(StringAlignmentCenter);
			fmt.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
			draw_text_label(g, text, font_family, size, color, layout, &fmt);
		};

		if (summary.started)
		{
			// The target name comes from 0x446f when that record was captured.
			std::wstring target = L"—";

			if (summary.target_id)
			{
				if (!summary.target_name.empty())
				{
					target = utf8_to_wide(summary.target_name);
				} else
				{
					target = L"#" + std::to_wstring(summary.target_id);
				}
			}

			draw_target_line(g, target.c_str(), visual.elapsed.value(now), font_family, width);

			if (show_cycle)
			{
				const RECT cycle = cycle_rect();
				draw_button_background(g, cycle, ControlButton::CYCLE, visual, now);
				draw_cycle_icon(g, cycle.left, cycle.top);
			}

			draw_hp_bar(g, displayed_hp, font_family, hp_bar_y, layout);

			if (summary.has_target_hp && summary.target_max_hp > 0)
			{
				const float hp_fraction = static_cast<float>(std::min(1.0, static_cast<double>(displayed_hp.target_hp) / static_cast<double>(summary.target_max_hp)));
				draw_liquid(g, visual.liquid.get(), visual.muted_liquid.get(), hp_bar, hp_fraction, visual.ambient_time);
				draw_hp_damage_shares(g, hp_bar, hp_fraction, hp_segments);
			}

			if (has_death_row)
			{
				draw_death_markers(g, death_markers, font_family, hp_bar, static_cast<float>(HP_BAR_Y), DEATH_ROW_H, skull_icon);
			}

			// HP digits go on top of everything that crosses the bar.
			draw_hp_values(g, displayed_hp, font_family, hp_bar_y, layout);

			if (summary.target_q_attack)
			{
				draw_q_indicator(g, hp_bar, now - visual.q_started);
			}
		}

		int y = content_top;

		if (message_height > 0)
		{
			StringFormat fmt; // default: word wrap
			RectF message_layout(static_cast<float>(MARGIN), static_cast<float>(y) + MESSAGE_INSET, static_cast<float>(width - 2 * MARGIN), static_cast<float>(message_height) - 2 * MESSAGE_INSET);
			draw_text_label(g, message.c_str(), font_family, TEXT_SIZE, ERROR_TEXT, message_layout, &fmt);
			y += message_height;
		}

		if (players > 0)
		{
			std::vector<int> paint_order;

			for (int rank = 0; rank < players; ++rank)
			{
				paint_order.push_back(rank);
			}

			// Rising rows pass in front; transparency is preserved during crossings.
			std::stable_sort(paint_order.begin(), paint_order.end(), [&](int a, int b) {
				const auto priority = [&](int index) {
					const auto &position = visual.rows.at(order[index]).position;

					return position.active(now) ? (position.rising() ? 2 : 1) : 0;
				};

				return priority(a) < priority(b);
			});
			const GraphicsState saved = g.Save();
			g.SetClip(RectF(0.0f, static_cast<float>(y), static_cast<float>(width), static_cast<float>(height - LIST_BOTTOM_PADDING - y)));

			for (int index : paint_order)
			{
				const CasterKey &caster = order[index];
				const CasterStat &stat = summary.casters.at(caster);
				auto &row = visual.rows.at(caster);
				const float row_y = std::round(static_cast<float>(y + row.position.value(now)));
				const Color player_color = rank_color(index + 1);

				if (const auto defense = summary.caster_defenses.find(caster); defense != summary.caster_defenses.end())
				{
					draw_defense_glass(g, row_y, defense->second, layout);
				}

				g.DrawImage(row.image.get(), 0, static_cast<int>(row_y), layout.bar_x(), ROW_HEIGHT);

				CasterStat displayed = stat;
				displayed.damage = animated_count(row.damage, stat.damage, now);
				displayed.healing = animated_count(row.healing, stat.healing, now);
				const double phase = ambient ? std::fmod(visual.ambient_time + static_cast<double>(caster.entity_id % 17) * 0.31, GLINT_PERIOD_SECONDS) : GLINT_PERIOD_SECONDS;
				draw_contributions(g, font_family, displayed, displayed_damage, displayed_healing, player_color, row_y, visual.numbers, phase, row.damage_share.value(now), layout);
				const auto dps_value = animated_count(row.dps, rounded_count(stat.dps), now);
				visual.numbers.draw(g, compact_value(dps_value) + L"/s", font_family, dps_trend_color(row.dps_trend.value(now)), RectF(static_cast<float>(layout.dps_x()), row_y, DPS_W, ROW_HEIGHT), StringAlignmentFar);

				if (ambient)
				{
					const auto &identity = row.identity;

					if (identity.rank >= 1 && identity.rank <= 3)
					{
						const int rank_y = static_cast<int>(row_y) + (ROW_HEIGHT - RANK_ICON_SIZE) / 2;
						draw_icon_glint(g, rank_icons[identity.rank - 1], RANK_X + (RANK_W - RANK_ICON_SIZE) / 2, rank_y, RANK_ICON_SIZE, phase, visual);
					}

					const int icon_y = static_cast<int>(row_y) + (ROW_HEIGHT - WEAPON_ICON) / 2;
					draw_icon_glint(g, weapon_icons[identity.first_weapon], NAME_X, icon_y, WEAPON_ICON, phase, visual);
					draw_icon_glint(g, weapon_icons[identity.second_weapon], NAME_X + WEAPON_ICON + WEAPON_GAP, icon_y, WEAPON_ICON, phase < 0.08 ? GLINT_PERIOD_SECONDS : phase - 0.08, visual);
				}
			}

			g.Restore(saved);
		}

		if (candidates > players)
		{
			const SolidBrush dots(WHITE_TEXT);
			const SolidBrush outline(OUTLINE_COLOR);
			const float center = RANK_X + RANK_W * 0.5f;
			const float dot_y = static_cast<float>(height) - LIST_BOTTOM_PADDING * 0.5f;
			// Keep a visible white core at low zoom instead of outlining over it.
			const float size = std::max(4.0f, 3.0f / scale);

			for (int dot = -1; dot <= 1; ++dot)
			{
				const float x = center + dot * 8.0f - size * 0.5f;
				const float top = dot_y - size * 0.5f;
				g.FillEllipse(&outline, x - 1.0f, top - 1.0f, size + 2.0f, size + 2.0f);
				g.FillEllipse(&dots, x, top, size, size);
			}
		}

		if (!pinned)
		{
			bool visible = splitter_dragging;
			POINT pointer{};

			// Poll with the frame so leaving the client or covering the window cannot leave a stale highlight.
			if (!visible && GetCursorPos(&pointer) && WindowFromPoint(pointer) == hwnd && ScreenToClient(hwnd, &pointer))
			{
				visible = splitter_hit_test(splitter_rect, logical_point(pointer, zoom_percent));
			}

			if (visible)
			{
				const SolidBrush divider(SPLITTER_COLOR);
				const int left = splitter_rect.left + (COLUMN_GAP - SPLITTER_WIDTH) / 2;
				g.FillRectangle(&divider, Rect(left, splitter_rect.top, SPLITTER_WIDTH, splitter_rect.bottom - splitter_rect.top));
			}
		}

		// Screenshot/reset/countdown on the left; capture mode, lock and close on the right.
		const RECT screenshot = screenshot_rect();
		const RECT reset = reset_rect();
		const RECT history = history_rect();
		const RECT pin = pin_rect(width);
		const RECT mode_btn = mode_rect(width);
		const RECT dot = dot_rect(width);
		const RECT close = close_rect(width);
		const int rx = static_cast<int>(reset.left);
		const int ry = static_cast<int>(reset.top);
		const int sx = static_cast<int>(screenshot.left);
		const int sy = static_cast<int>(screenshot.top);
		const int px = static_cast<int>(pin.left);
		const int py = static_cast<int>(pin.top);
		const int mx = static_cast<int>(mode_btn.left);
		const int my = static_cast<int>(mode_btn.top);
		const int dx = static_cast<int>(dot.left);
		const int dy = static_cast<int>(dot.top);
		const int cx = static_cast<int>(close.left);
		const int cy = static_cast<int>(close.top);
		draw_button_background(g, reset, ControlButton::RESET, visual, now);
		draw_button_background(g, screenshot, ControlButton::SCREENSHOT, visual, now);
		draw_button_background(g, pin, ControlButton::PIN, visual, now);
		draw_button_background(g, mode_btn, ControlButton::MODE, visual, now);
		draw_button_background(g, dot, ControlButton::DOT, visual, now);
		draw_button_background(g, close, ControlButton::CLOSE, visual, now);

		draw_button_background(g, history, ControlButton::HISTORY, visual, now);
		draw_history_icon(g, history);
		draw_reset_icon(g, rx, ry);
		draw_screenshot_icon(g, sx, sy);

		const RECT sort = sort_rect();
		if (!pinned)
		{
			draw_button_background(g, sort, ControlButton::SORT, visual, now);
			draw_sort_icon(g, sort, player_sort_ascending);
		}

		// Idle-reset countdown follows the last visible control on the left.
		if (summary.reset_countdown > 0)
		{
			const float countdown_x = static_cast<float>((pinned ? history.right : sort.right) + BUTTON_GAP);
			const int countdown_right = pinned ? dot.left : zoom_rect(width).left;
			const RectF countdown_layout(countdown_x, BUTTON_ROW_TOP + center_nudge(TEXT_SIZE), static_cast<float>(countdown_right - BUTTON_GAP) - countdown_x, BUTTON);
			draw_label(std::to_wstring(animated_count(visual.reset_countdown, summary.reset_countdown, now)).c_str(), Color(255, 236, 158, 74), countdown_layout, StringAlignmentNear);
		}

		draw_lock_icon(g, px, py, pinned);
		draw_mode_icon(g, mx, my, this->mode.load(std::memory_order_relaxed));
		draw_dot_icon(g, dx, dy, include_periodic_damage);
		draw_close_icon(g, cx, cy);

		if (q_ripple)
		{
			// Only the current and previous beat can overlap at this cadence.
			draw_q_ripple(g, hp_bar, width, height, now - visual.q_previous);
			draw_q_ripple(g, hp_bar, width, height, now - visual.q_started);
		}
	}

	// Copy the premultiplied-alpha frame into the DIB and present.
	if (!frame || !dib_dc || !dib_bits)
	{
		return;
	}

	Rect lock_rect(0, 0, dib_width, dib_height);
	BitmapData data{};

	if (frame->LockBits(&lock_rect, ImageLockModeRead, PixelFormat32bppPARGB, &data) != Ok)
	{
		return;
	}

	const std::uint8_t *src = static_cast<const std::uint8_t *>(data.Scan0);
	std::uint8_t *dst = static_cast<std::uint8_t *>(dib_bits);
	const std::size_t row_bytes = static_cast<std::size_t>(dib_width) * 4;

	for (int row = 0; row < dib_height; ++row)
	{
		std::memcpy(dst + static_cast<std::size_t>(row) * row_bytes,
			src + static_cast<std::size_t>(row) * static_cast<std::size_t>(data.Stride),
			row_bytes);
	}

	frame->UnlockBits(&data);

	RECT window_rect{};
	GetWindowRect(hwnd, &window_rect);
	POINT dst_pos{window_rect.left, window_rect.top};
	SIZE size{dib_width, dib_height};
	POINT src_pos{0, 0};
	BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};

	if (pinned)
	{
		// Only buttons belong in the interactive popup. Keep the countdown on
		// the click-through main layer even though the popup now spans both edges.
		const int header_height_pixels = physical_extent(BUTTON_ROW_TOP + BUTTON, zoom_percent);
		const std::size_t header_bytes = row_bytes * header_height_pixels;
		auto &header = visual.button_pixels;
		header.resize(header_bytes);
		std::memcpy(header.data(), dst, header.size());
		std::memset(dst, 0, header.size());
		const std::array buttons{screenshot_rect(), reset_rect(), history_rect(), dot_rect(width), mode_rect(width), pin_rect(width), close_rect(width)};

		for (const RECT &logical_button : buttons)
		{
			const RECT button = physical_rect(logical_button, zoom_percent);
			for (int row = button.top; row < button.bottom; ++row)
			{
				const auto offset = static_cast<std::size_t>(row) * row_bytes + static_cast<std::size_t>(button.left) * 4;
				std::memcpy(dst + offset, header.data() + offset, static_cast<std::size_t>(button.right - button.left) * 4);
			}
		}

		SIZE button_size{pixel_width, header_height_pixels};
		const BOOL presented = UpdateLayeredWindow(button_window, nullptr, &dst_pos, &button_size, dib_dc, &src_pos, 0, &blend, ULW_ALPHA);
		std::memcpy(dst, header.data(), header.size());

		if (!presented)
		{
			return;
		}

		// Avoid compositing the translucent button backgrounds twice.
		for (const RECT &logical_button : buttons)
		{
			const RECT button = physical_rect(logical_button, zoom_percent);
			for (int row = button.top; row < button.bottom; ++row)
			{
				std::memset(dst + static_cast<std::size_t>(row) * row_bytes + static_cast<std::size_t>(button.left) * 4, 0, static_cast<std::size_t>(button.right - button.left) * 4);
			}
		}
	}

	// The cycle button gets its own locked-mode popup (mirrors the button row):
	// copy it from the main layer, then blank it there so it composites once.
	if (pinned && show_cycle)
	{
		const RECT cycle = physical_rect(cycle_rect(), zoom_percent);
		POINT cycle_dst{window_rect.left + cycle.left, window_rect.top + cycle.top};
		SIZE cycle_size{cycle.right - cycle.left, cycle.bottom - cycle.top};
		POINT cycle_src{cycle.left, cycle.top};

		if (!UpdateLayeredWindow(cycle_window, nullptr, &cycle_dst, &cycle_size, dib_dc, &cycle_src, 0, &blend, ULW_ALPHA))
		{
			return;
		}

		const std::size_t cycle_bytes = static_cast<std::size_t>(cycle.right - cycle.left) * 4;

		for (int row = cycle.top; row < cycle.bottom; ++row)
		{
			std::memset(dst + static_cast<std::size_t>(row) * row_bytes + static_cast<std::size_t>(cycle.left) * 4, 0, cycle_bytes);
		}
	}

	if (!UpdateLayeredWindow(hwnd, nullptr, &dst_pos, &size, dib_dc, &src_pos, 0, &blend, ULW_ALPHA))
	{
		return;
	}

	if (pinned != (IsWindowVisible(button_window) != FALSE))
	{
		// Unlike HTTRANSPARENT, a transparent layered window passes input
		// to windows on other threads, including the game.
		SetWindowLongPtrW(hwnd, GWL_EXSTYLE, WINDOW_EX_STYLE | (pinned ? WS_EX_TRANSPARENT : 0));
		ShowWindow(button_window, pinned ? SW_SHOWNOACTIVATE : SW_HIDE);
	}

	const bool show_cycle_popup = pinned && show_cycle;

	if (show_cycle_popup != (IsWindowVisible(cycle_window) != FALSE))
	{
		ShowWindow(cycle_window, show_cycle_popup ? SW_SHOWNOACTIVATE : SW_HIDE);
	}
}

void Overlay::show_sort_menu(HWND hwnd, POINT screen_point)
{
	if (pinned || window_dragging || splitter_dragging || zoom_dragging) return;

	const HMENU menu = CreatePopupMenu();
	if (!menu) return;
	constexpr UINT DAMAGE = 1, DPS = 2, HEALING = 3, NICKNAME = 4, ASCENDING = 5, DESCENDING = 6;
	const bool ok = AppendMenuW(menu, MF_STRING, DAMAGE, L"По общему урону") &&
		AppendMenuW(menu, MF_STRING, DPS, L"По DPS") &&
		AppendMenuW(menu, MF_STRING, HEALING, L"По лечению") &&
		AppendMenuW(menu, MF_STRING, NICKNAME, L"По нику") &&
		AppendMenuW(menu, MF_SEPARATOR, 0, nullptr) &&
		AppendMenuW(menu, MF_STRING, ASCENDING, L"По возрастанию") &&
		AppendMenuW(menu, MF_STRING, DESCENDING, L"По убыванию");
	UINT command = 0;
	if (ok)
	{
		CheckMenuRadioItem(menu, DAMAGE, NICKNAME, DAMAGE + static_cast<UINT>(player_sort), MF_BYCOMMAND);
		CheckMenuRadioItem(menu, ASCENDING, DESCENDING, player_sort_ascending ? ASCENDING : DESCENDING, MF_BYCOMMAND);
		// Use the layered overlay as owner without taking foreground focus away from the game.
		command = static_cast<UINT>(TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
			screen_point.x, screen_point.y, hwnd, nullptr));
	}
	DestroyMenu(menu);
	if (!command || pinned || stop_requested.load(std::memory_order_relaxed)) return;
	if (command >= DAMAGE && command <= NICKNAME) player_sort = static_cast<PlayerSort>(command - DAMAGE);
	else if (command == ASCENDING || command == DESCENDING) player_sort_ascending = command == ASCENDING;
	render();
}

LRESULT CALLBACK Overlay::wndproc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
	auto *self = reinterpret_cast<Overlay *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

	if (message == WM_NCCREATE)
	{
		self = reinterpret_cast<Overlay *>(
			reinterpret_cast<CREATESTRUCTW *>(lparam)->lpCreateParams);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
	}

	switch (message)
	{
		case HISTORY_FINISH_REQUEST:
			if (self && hwnd == self->window.load())
			{
				self->reset_requested.fetch_or(FINISH_FROM_HISTORY, std::memory_order_relaxed);
				return TRUE;
			}
			return FALSE;
		case HISTORY_FINISH_COMPLETE:
			if (self && hwnd == self->window.load()) historyBatchFinished(wparam != 0);
			return 0;
		case WM_SYSCOMMAND:
			if (self && hwnd == self->window.load() && ((wparam & 0xfff0) == SC_SIZE || (wparam & 0xfff0) == SC_MOVE))
			{
				return 0;
			}

			break;
		case WM_SIZE:
			if (self && hwnd == self->window.load() && self->button_window && self->cycle_window)
			{
				self->render();
			}

			break;
		case WM_SETCURSOR:
			if (self && hwnd == self->window.load() && !self->pinned)
			{
				const LRESULT edge = self->window_dragging ? self->resize_edge : LOWORD(lparam);

				if (const auto cursor = window_resize_cursor(edge))
				{
					SetCursor(cursor);
					return TRUE;
				}

				if (self->splitter_dragging || edge == HTCLIENT)
				{
					POINT point{};
					GetCursorPos(&point);
					ScreenToClient(hwnd, &point);
					point = logical_point(point, self->zoom_percent);

					if (self->splitter_dragging || splitter_hit_test(self->splitter_rect, point))
					{
						SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32644))); // IDC_SIZEWE
						return TRUE;
					}
				}
			}

			break;
		case WM_NCHITTEST:
		{
			if (!self)
			{
				break;
			}

			// The cycle-button popup is a button, never a drag handle.
			if (self && hwnd == self->cycle_window)
			{
				return HTCLIENT;
			}

			POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
			ScreenToClient(hwnd, &pt);
			RECT client{};
			GetClientRect(hwnd, &client);
			const int width = logical_extent(client.right, self->zoom_percent);

			if (hwnd == self->window.load() && !self->pinned)
			{
				const int border = std::max(1, RESIZE_EDGE * self->zoom_percent / 100);
				const LRESULT edge = resize_hit_test(pt, client.right, client.bottom, border);

				if (edge != HTCLIENT)
				{
					return edge;
				}
			}

			pt = logical_point(pt, self->zoom_percent);
			const RECT slider = zoom_rect(width);
			const RECT sort = sort_rect();

			if (!self->pinned && (PtInRect(&slider, pt) || PtInRect(&sort, pt) || splitter_hit_test(self->splitter_rect, pt)))
			{
				return HTCLIENT;
			}

			const RECT pin = pin_rect(width);
			const RECT mode = mode_rect(width);
			const RECT dot = dot_rect(width);
			const RECT close = close_rect(width);
			const RECT reset = reset_rect();
			const RECT history = history_rect();
			const RECT screenshot = screenshot_rect();
			const RECT cycle = cycle_rect();

			if (PtInRect(&pin, pt) || PtInRect(&mode, pt) || PtInRect(&dot, pt) || PtInRect(&close, pt) || PtInRect(&reset, pt) || PtInRect(&screenshot, pt) || PtInRect(&history, pt) || PtInRect(&cycle, pt))
			{
				return HTCLIENT; // buttons: always clickable, never draggable
			}

			return self->pinned ? HTTRANSPARENT : HTCAPTION;
		}
		case WM_CONTEXTMENU:
			// DefWindowProc routes both client and caption right-clicks here.
			// Keeping the existing hit tests preserves left drag/resize and pinned clicks.
			if (self && hwnd == self->window.load() && !self->pinned)
			{
				POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
				if (lparam == -1)
				{
					const RECT anchor = physical_rect(sort_rect(), self->zoom_percent);
					point = POINT{anchor.left, anchor.bottom};
					if (!ClientToScreen(hwnd, &point)) return 0;
				}
				self->show_sort_menu(hwnd, point);
				return 0;
			}
			break;
		case WM_NCLBUTTONDOWN:
			if (self && hwnd == self->window.load() && !self->pinned && (wparam == HTCAPTION || (wparam >= HTLEFT && wparam <= HTBOTTOMRIGHT)))
			{
				RECT rect{};
				POINT pointer{};

				if (GetWindowRect(hwnd, &rect) && GetCursorPos(&pointer))
				{
					self->window_drag_rect = rect;
					self->window_drag_origin = pointer;
					self->resize_edge = wparam == HTCAPTION ? HTNOWHERE : static_cast<LRESULT>(wparam);
					SetCapture(hwnd);
					self->window_dragging = GetCapture() == hwnd;

					if (const auto cursor = window_resize_cursor(self->resize_edge))
					{
						SetCursor(cursor);
					}
				}

				return 0;
			}

			break;
		case WM_LBUTTONDOWN:
		{
			if (!self || !self->animation)
			{
				return 0;
			}

			// The cycle-button popup receives only cycle clicks.
			if (hwnd == self->cycle_window)
			{
				self->animation->press(ControlButton::CYCLE, animation_seconds());
				self->request_cycle();
				self->render();
				return 0;
			}

			const POINT pointer{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
			const POINT pt = logical_point(pointer, self->zoom_percent);
			const RECT sort = sort_rect();
			if (hwnd == self->window.load() && !self->pinned && PtInRect(&sort, pt))
			{
				const RECT anchor = physical_rect(sort, self->zoom_percent);
				POINT menu_pos{anchor.left, anchor.bottom};
				if (ClientToScreen(hwnd, &menu_pos))
				{
					self->animation->press(ControlButton::SORT, animation_seconds());
					self->render();
					self->show_sort_menu(hwnd, menu_pos);
				}
				return 0;
			}

			RECT client{};
			GetClientRect(hwnd, &client);
			const int width = logical_extent(client.right, self->zoom_percent);
			const RECT slider = zoom_rect(width);

			if (!self->pinned && hwnd == self->window.load() && splitter_hit_test(self->splitter_rect, pt))
			{
				self->splitter_grab_offset = pt.x - self->splitter_rect.right;
				SetCapture(hwnd);
				self->splitter_dragging = GetCapture() == hwnd;
				SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32644))); // IDC_SIZEWE
				return 0;
			}

			if (!self->pinned && hwnd == self->window.load() && PtInRect(&slider, pt))
			{
				if (pt.x >= slider.left + ZOOM_LABEL_W)
				{
					self->zoom_drag_track = physical_rect(zoom_track_rect(width), self->zoom_percent);
					self->pending_zoom_percent = self->zoom_percent;
					SetCapture(hwnd);
					self->zoom_dragging = GetCapture() == hwnd;
					self->update_zoom(pointer.x);
				}

				return 0;
			}

			const RECT pin = pin_rect(width);
			const RECT mode = mode_rect(width);
			const RECT dot = dot_rect(width);
			const RECT close = close_rect(width);
			const RECT reset = reset_rect();
			const RECT history = history_rect();
			const RECT screenshot = screenshot_rect();
			const RECT cycle = cycle_rect();

			if (PtInRect(&cycle, pt))
			{
				self->animation->press(ControlButton::CYCLE, animation_seconds());
				self->request_cycle();
				self->render();
				return 0;
			}

			if (PtInRect(&screenshot, pt))
			{
				self->animation->press(ControlButton::SCREENSHOT, animation_seconds());
				self->render();

				if (!self->copy_screenshot())
				{
					MessageBeep(MB_ICONWARNING);
				}

				return 0;
			}

			if (PtInRect(&reset, pt))
			{
				self->animation->press(ControlButton::RESET, animation_seconds());
				self->request_reset();
				self->render();
				return 0;
			}

			if (PtInRect(&history, pt))
			{
				self->animation->press(ControlButton::HISTORY, animation_seconds());
				self->render();
				openHistoryWindow(self->window.load());
				return 0;
			}

			if (PtInRect(&dot, pt))
			{
				self->animation->press(ControlButton::DOT, animation_seconds());
				self->include_periodic_damage = !self->include_periodic_damage;
				save_periodic_damage(self->include_periodic_damage);
				self->render();
				return 0;
			}

			if (PtInRect(&mode, pt))
			{
				self->animation->press(ControlButton::MODE, animation_seconds());
				self->toggleCaptureMode();
				self->render();
				return 0;
			}

			if (PtInRect(&pin, pt))
			{
				self->animation->press(ControlButton::PIN, animation_seconds());
				self->pinned = !self->pinned;
				save_locked(self->pinned);
				self->render();
				return 0;
			}

			if (PtInRect(&close, pt))
			{
				const double now = animation_seconds();
				self->animation->press(ControlButton::CLOSE, now);
				self->close_after = now + BUTTON_PRESS_SECONDS;
				self->render();
				return 0;
			}

			return 0;
		}
		case WM_MOUSEMOVE:
			if (self && self->window_dragging)
			{
				POINT point{};

				if (GetCursorPos(&point))
				{
					self->update_window_drag(point);
				}
			} else if (self && self->splitter_dragging)
			{
				self->update_splitter(GET_X_LPARAM(lparam));
			} else if (self && self->zoom_dragging)
			{
				self->update_zoom(GET_X_LPARAM(lparam));
			}

			return 0;
		case WM_LBUTTONUP:
			if (self && self->window_dragging)
			{
				POINT point{};

				if (GetCursorPos(&point))
				{
					self->update_window_drag(point);
				}

				self->finish_window_drag();
			} else if (self && self->splitter_dragging)
			{
				self->update_splitter(GET_X_LPARAM(lparam));
				self->finish_splitter_drag();
			} else if (self && self->zoom_dragging)
			{
				self->update_zoom(GET_X_LPARAM(lparam));
				self->finish_zoom_drag(true);
			}

			return 0;
		case WM_CAPTURECHANGED:
		case WM_CANCELMODE:
			if (self)
			{
				self->finish_window_drag();
				self->finish_splitter_drag();
				self->finish_zoom_drag(false);
			}

			break;
		case WM_TIMER:
			if (self)
			{
				if (self->close_after > 0.0 && animation_seconds() >= self->close_after)
				{
					self->close_after = 0.0;
					PostMessageW(self->window.load(), WM_CLOSE, 0, 0);

					return 0;
				}

				self->render();
			}

			return 0;
		case WM_CLOSE:
			if (self)
			{
				self->stop_requested.store(true, std::memory_order_relaxed);
			}

			PostQuitMessage(0);
			return 0;
	}

	return DefWindowProcW(hwnd, message, wparam, lparam);
}

}
