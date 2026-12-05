#pragma once

#include "decode.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace Gdiplus
{
class Bitmap;
class FontFamily;
class PrivateFontCollection;
}

// Backing IStream for a Bitmap loaded with Bitmap::FromStream; GDI+ may read
// from it lazily, so it must outlive the Bitmap.
struct IStream;

namespace dps
{

inline constexpr wchar_t OVERLAY_WINDOW_CLASS[] = L"overlay_window";

struct OverlayAnimation;

// Capture backend selected by the mode button. Npcap is the default; the raw
// socket path needs a firewall allow rule and is offered as a fallback.
enum class CaptureMode
{
	Npcap,
	RawSocket,
};

// window thread owns rendering. The capture thread publishes snapshots.
class Overlay
{
public:
	Overlay();
	~Overlay();
	Overlay(const Overlay &) = delete;
	Overlay &operator=(const Overlay &) = delete;

	// Thread-safe: publish the latest combat snapshot for display.
	void update(const CombatSummary &summary);
	// empty UTF-8 message clears the error
	void showError(std::string message);
	// Clear a resolved error without hiding a different capture failure.
	void clearError(std::string_view message);
	// Recording failures remain visible while combat updates continue.
	void showRecordingError(std::string message);
	// consume the pending reset from the window thread
	enum ResetRequest : unsigned { NO_RESET = 0, RESET_METER = 1, FINISH_FROM_HISTORY = 2 };
	unsigned consumeReset()
	{
		return reset_requested.exchange(NO_RESET, std::memory_order_acq_rel);
	}
	void notifyResetComplete(unsigned request, bool saved);
	// consume the pending target-cycle from the window thread
	bool consumeCycle()
	{
		return cycle_requested.exchange(false, std::memory_order_acq_rel);
	}
	bool closed() const
	{
		return stop_requested.load(std::memory_order_relaxed);
	}
	// The capture backend the capture thread should use right now.
	CaptureMode captureMode() const
	{
		return mode.load(std::memory_order_relaxed);
	}
	// Sets the capture backend and persists it so the choice survives a restart.
	// Called by the window thread on the mode button and by the capture thread's
	// startup fallback.
	void setCaptureMode(CaptureMode value);
	// Flips the capture backend (and persists it). Called by the window thread on
	// the mode button; the capture thread notices the change and rebuilds its source.
	void toggleCaptureMode();

private:
	void run();
	void render() noexcept;
	void render_frame();
	int measure_message_height(const std::wstring &message, int width);
	void update_zoom(int pointer_x);
	void finish_zoom_drag(bool apply);
	void update_splitter(int pointer_x);
	void finish_splitter_drag();
	void update_window_drag(POINT screen_point) noexcept;
	void finish_window_drag();
	void show_sort_menu(HWND hwnd, POINT screen_point);
	bool copy_screenshot();
	bool prepare_render_target(int width, int height);
	void release_render_target();
	void release_render_resources();
	void request_reset()
	{
		reset_requested.fetch_or(RESET_METER, std::memory_order_relaxed);
	}
	void request_cycle()
	{
		cycle_requested.store(true, std::memory_order_relaxed);
	}
	static LRESULT CALLBACK wndproc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);

	std::atomic_bool stop_requested{false};
	std::atomic<unsigned> reset_requested{NO_RESET};
	std::atomic_bool cycle_requested{false};
	std::atomic<CaptureMode> mode{CaptureMode::Npcap};
	std::atomic<HWND> window{nullptr};
	HWND button_window = nullptr; // owned popup, used while locked
	HWND cycle_window = nullptr;  // owned popup for the target-cycle button, used while locked
	std::mutex mutex;
	CombatSummary latest_summary;
	std::chrono::steady_clock::time_point summary_updated_at;
	std::string error_text;
	std::string recording_error;
	std::promise<void> ready_promise;
	std::thread window_thread;
	bool pinned = false;				 // unlocked by default; restored from settings in run()
	bool include_periodic_damage = true; // presentation only, owned by the window thread
	enum class PlayerSort { Damage, Dps, Healing, Nickname };
	PlayerSort player_sort = PlayerSort::Damage;
	bool player_sort_ascending = false;
	double close_after = 0.0;			 // window-thread deadline for the close button's feedback
	bool rendering = false;
	int minimum_width = 0;
	int minimum_logical_width = 0;
	int minimum_height = 0;
	int minimum_message_height = 0;
	LRESULT resize_edge = HTNOWHERE; // preserves the opposite edge when wrapping raises the minimum height
	int zoom_percent = 100;
	int pending_zoom_percent = 100;
	bool zoom_dragging = false;
	RECT zoom_drag_track{}; // physical track frozen for the gesture, even if the window grows
	int preferred_contribution_width = 178;
	RECT splitter_rect{};
	bool splitter_dragging = false;
	int splitter_grab_offset = 0;
	bool window_dragging = false;
	POINT window_drag_origin{};
	RECT window_drag_rect{};

	// GDI+ and layered-window rendering state (owned by the message thread).
	ULONG_PTR gdiplus_token = 0;
	Gdiplus::PrivateFontCollection *fonts = nullptr;
	Gdiplus::FontFamily *font_family = nullptr;
	Gdiplus::Bitmap *frame = nullptr;
	std::unique_ptr<OverlayAnimation> animation;
	std::vector<std::uint8_t> font_bytes;
	// Equipped-weapon icons, indexed by WeaponType (index 0 unused).
	Gdiplus::Bitmap *weapon_icons[MAX_WEAPON_ID + 1] = {};
	IStream *weapon_streams[MAX_WEAPON_ID + 1] = {};
	// Leaderboard badges for places 1..3, decoded once and owned by the window thread.
	Gdiplus::Bitmap *rank_icons[3] = {};
	IStream *rank_streams[3] = {};
	// Shared skull asset for death labels with enough space for an icon.
	Gdiplus::Bitmap *skull_icon = nullptr;
	IStream *skull_stream = nullptr;
	HBITMAP dib = nullptr;
	HDC dib_dc = nullptr;
	HGDIOBJ dib_old = nullptr;
	void *dib_bits = nullptr;
	int dib_width = 0;
	int dib_height = 0;
};

}
