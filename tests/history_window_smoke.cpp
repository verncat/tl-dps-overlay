#include "history.h"
#include "overlay.h"

#include <commctrl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace
{
void check(bool condition, const char *description)
{
	if (!condition)
	{
		throw std::runtime_error(description);
	}
}

HWND find_overlay()
{
	HWND current = nullptr;
	while ((current = FindWindowExW(nullptr, current, dps::OVERLAY_WINDOW_CLASS, nullptr)))
	{
		DWORD pid = 0;
		GetWindowThreadProcessId(current, &pid);
		if (pid == GetCurrentProcessId() && !GetWindow(current, GW_OWNER))
		{
			return current;
		}
	}
	return nullptr;
}

HWND find_visible_owned(HWND owner, bool layered)
{
	for (HWND current = GetWindow(owner, GW_HWNDFIRST); current; current = GetWindow(current, GW_HWNDNEXT))
	{
		if (GetWindow(current, GW_OWNER) == owner && IsWindowVisible(current) &&
			((GetWindowLongPtrW(current, GWL_EXSTYLE) & WS_EX_LAYERED) != 0) == layered)
		{
			return current;
		}
	}
	return nullptr;
}

struct TestDirectory
{
	const std::filesystem::path path = std::filesystem::absolute(L"history-ui-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));

	~TestDirectory()
	{
		std::error_code error;
		std::filesystem::remove_all(path, error);
	}
};

void exercise(const std::filesystem::path &settings, bool locked, int initial_combats)
{
	{
		std::ofstream config(settings);
		config << "24 24 " << locked << " 0 1 500 340 100 178";
		check(config.good(), "Writing test settings failed");
	}
	dps::Overlay overlay;
	const HWND owner = find_overlay();
	check(owner != nullptr, "Overlay window not found");
	HWND button = owner;
	if (locked)
	{
		for (int i = 0; i < 50 && !(button = find_visible_owned(owner, true)); ++i)
		{
			Sleep(20);
		}
		check(button != nullptr, "Locked overlay button window not found");
	}
	POINT point{62, 14};
	ClientToScreen(button, &point);
	check(SendMessageW(button, WM_NCHITTEST, 0, MAKELPARAM(point.x, point.y)) == HTCLIENT, "History button is not hit-testable");
	SendMessageW(button, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(62, 14));
	const HWND history = find_visible_owned(owner, false);
	check(history != nullptr, "History window did not open from the overlay");
	check(!(GetWindowLongPtrW(history, GWL_EXSTYLE) & (WS_EX_TRANSPARENT | WS_EX_NOACTIVATE)), "History window is not interactive");
	for (const int id : {101, 102, 103})
	{
		const HWND control = GetDlgItem(history, id);
		RECT bounds{};
		check(control && IsWindowEnabled(control) && GetClientRect(control, &bounds), "History action is missing or disabled");
		check((GetWindowLongPtrW(control, GWL_STYLE) & BS_TYPEMASK) == BS_OWNERDRAW && bounds.bottom >= 36,
			"History action does not use the updated button style");
		RedrawWindow(control, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
	}
	const HWND combats = GetDlgItem(history, 104);
	const HWND players = GetDlgItem(history, 105);
	check(combats && players && ListView_GetItemCount(combats) == initial_combats && ListView_GetItemCount(players) == (initial_combats == 1 ? 2 : 1),
		"History tables missing initial rows");
	DWORD light = 1;
	DWORD size = sizeof(light);
	const bool apps_dark = RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
		L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size) == ERROR_SUCCESS && light == 0;
	HIGHCONTRASTW contrast{sizeof(contrast), 0, nullptr};
	const bool high_contrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) && (contrast.dwFlags & HCF_HIGHCONTRASTON);
	const auto expected = apps_dark && !high_contrast ? RGB(39, 39, 39) : GetSysColor(COLOR_WINDOW);
	check(ListView_GetBkColor(combats) == expected && ListView_GetBkColor(players) == expected,
		"History tables do not match the Windows app theme");
	ListView_SetBkColor(players, RGB(90, 90, 90));
	SendMessageW(history, WM_SETTINGCHANGE, 0, 0);
	check(ListView_GetBkColor(players) == expected, "History theme was not reapplied on settings change");
	std::cout << "Windows app theme applied: " << (high_contrast ? "high contrast" : apps_dark ? "dark" : "light") << '\n';
	check(overlay.consumeReset() == dps::Overlay::NO_RESET, "Opening history requested a reset");
	const HWND finish = GetDlgItem(history, 101);
	if (locked) SendMessageW(players, WM_KEYDOWN, VK_F5, 0);
	else SendMessageW(finish, BM_CLICK, 0, 0);
	const auto request = overlay.consumeReset();
	check(request == dps::Overlay::FINISH_FROM_HISTORY && !IsWindowEnabled(finish), "History did not request finishing the batch");
	check(ListView_GetItemCount(combats) == initial_combats, "History reloaded before the write completed");
	{
		dps::HistoryStore store;
		const auto start = 1700000100000LL + initial_combats * 10000LL;
		store.save({start, start + 3000, 3000, "manual_reset", {{"entity:17", "Новый участник", 110, 0, 0, 3000}}});
	}
	overlay.notifyResetComplete(request, true);
	for (int i = 0; i < 50 && !IsWindowEnabled(finish); ++i) Sleep(20);
	check(IsWindowEnabled(finish) && ListView_GetItemCount(combats) == initial_combats + 1 && ListView_GetItemCount(players) == 1,
		"History did not show the completed batch");
	SendMessageW(GetDlgItem(history, 107), BM_CLICK, 0, 0);
	const HWND snapshots = GetDlgItem(history, 112), members = GetDlgItem(history, 113);
	check(IsWindowVisible(snapshots) && ListView_GetItemCount(snapshots) == 1 && ListView_GetItemCount(members) == 2,
		"Party roster did not display the independent snapshot and its members");
	check(IsWindowEnabled(GetDlgItem(history, 111)), "Separate roster CSV action is unavailable");
	SendMessageW(GetDlgItem(history, 108), BM_CLICK, 0, 0);
	const HWND q_players = GetDlgItem(history, 114), q_events = GetDlgItem(history, 115);
	check(IsWindowVisible(q_players) && ListView_GetItemCount(q_players) == 2 && ListView_GetItemCount(q_events) == 2,
		"Q journal did not group the two dated events by player");
	SendMessageW(GetDlgItem(history, 109), BM_CLICK, 0, 0);
	const HWND metric = GetDlgItem(history, 117), plot = GetDlgItem(history, 119), detail = GetDlgItem(history, 120);
	check(IsWindowVisible(plot) && detail && SendMessageW(metric, CB_GETCOUNT, 0, 0) >= 4, "Graph controls are unavailable");
	const HWND legend = GetDlgItem(history, 121), battle = GetDlgItem(history, 118);
	check(SendMessageW(battle, CB_GETCOUNT, 0, 0) >= 2, "Battle selector is unavailable");
	const int seeded = static_cast<int>(SendMessageW(battle, CB_GETCOUNT, 0, 0)) - 1;
	SendMessageW(battle, CB_SETCURSEL, seeded, 0);
	SendMessageW(history, WM_COMMAND, MAKEWPARAM(118, CBN_SELCHANGE), reinterpret_cast<LPARAM>(battle));
	check(IsWindowVisible(legend) && ListView_GetItemCount(legend) == 2, "Damage graph did not list both players");
	SendMessageW(metric, CB_SETCURSEL, 3, 0);
	SendMessageW(history, WM_COMMAND, MAKEWPARAM(117, CBN_SELCHANGE), reinterpret_cast<LPARAM>(metric));
	check(IsWindowVisible(legend) && ListView_GetItemCount(legend) == 2, "All-player graph did not list both players in the legend");
	if (!high_contrast)
	{
		NMLVCUSTOMDRAW color{};
		color.nmcd.hdr = {legend, 121, NM_CUSTOMDRAW};
		color.nmcd.dwDrawStage = CDDS_ITEMPREPAINT;
		SendMessageW(history, WM_NOTIFY, 121, reinterpret_cast<LPARAM>(&color));
		const auto first = color.clrText;
		color.nmcd.dwItemSpec = 1;
		SendMessageW(history, WM_NOTIFY, 121, reinterpret_cast<LPARAM>(&color));
		check(first != color.clrText, "Player legend colors are identical");
	}
	RECT bounds{};
	GetClientRect(plot, &bounds);
	const auto dpi = GetDpiForWindow(history);
	const int top = MulDiv(18, dpi, 96);
	SendMessageW(plot, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM((bounds.right + MulDiv(86, dpi, 96) - MulDiv(26, dpi, 96)) / 2, top + 2));
	wchar_t caption[128]{};
	GetWindowTextW(detail, caption, static_cast<int>(std::size(caption)));
	check(std::wstring(caption).find(L"Пижон") != std::wstring::npos && std::wstring(caption).find(L"00:06.500") != std::wstring::npos,
		"Clicking the chart did not show the player and elapsed time");
	SendMessageW(metric, CB_SETCURSEL, 0, 0);
	SendMessageW(history, WM_COMMAND, MAKEWPARAM(117, CBN_SELCHANGE), reinterpret_cast<LPARAM>(metric));
	SendMessageW(plot, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM((bounds.right + MulDiv(86, dpi, 96) - MulDiv(26, dpi, 96)) / 2, top + 2));
	GetWindowTextW(detail, caption, static_cast<int>(std::size(caption)));
	check(std::wstring(caption).find(L"1.21 млн") != std::wstring::npos, "Compact million notation was not shown on the battle graph");
	SendMessageW(metric, CB_SETCURSEL, 2, 0);
	SendMessageW(history, WM_COMMAND, MAKEWPARAM(117, CBN_SELCHANGE), reinterpret_cast<LPARAM>(metric));
	SendMessageW(plot, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM((bounds.right + MulDiv(86, dpi, 96) - MulDiv(26, dpi, 96)) / 2, top + 2));
	GetWindowTextW(detail, caption, static_cast<int>(std::size(caption)));
	check(std::wstring(caption).find(L"1.00 млрд") != std::wstring::npos, "Compact billion notation was not shown on the battle graph");
	const HWND filter = GetDlgItem(history, 116);
	SendMessageW(filter, CB_SETCURSEL, 1, 0);
	SendMessageW(history, WM_COMMAND, MAKEWPARAM(116, CBN_SELCHANGE), reinterpret_cast<LPARAM>(filter));
	check(ListView_GetItemCount(legend) == 1, "Player filter did not reduce the legend to one entry");
	SendMessageW(battle, CB_SETCURSEL, 0, 0);
	SendMessageW(history, WM_COMMAND, MAKEWPARAM(118, CBN_SELCHANGE), reinterpret_cast<LPARAM>(battle));
	check(ListView_GetItemCount(legend) == 0 && !IsWindowEnabled(metric), "A legacy battle displayed made-up time data");
	SendMessageW(history, WM_CLOSE, 0, 0);
	check(!IsWindowVisible(history) && !overlay.closed(), "Closing history unexpectedly closes overlay");
}
}

int main()
{
	try
	{
		// Use a unique build-local directory, not the user's saved data/settings.
		const TestDirectory directory;
		const auto &path = directory.path;
		check(SetEnvironmentVariableW(L"LOCALAPPDATA", path.c_str()) != 0, "Could not set test data directory");
		std::filesystem::create_directories(path / L"overlay_window");
		{
			dps::HistoryStore store;
			store.save({1700000000000, 1700000013000, 13000, "idle", {{"char:16", "Пижон", 1210000, 0, 1000000000, 7000}, {"char:17", "Второй", 50, 0, 0, 7000}}},
				{{0, "char:17", 50, 0, 0}, {5000, "char:17", 0, 0, 1}, {6500, "char:16", 1210000, 1000000000, 2}});
			store.saveLogs({{0, 1700000000000, {{"char:16", "Пижон", "16"}, {"char:17", "Второй", ""}}}},
				{{1700000003000, "char:16", "Пижон", 101, 42, 900}, {1700000008000, "char:16", "Пижон", 101, 42, 901},
				{1700000004000, "char:17", "Второй", 101, 42, 900}});
		}
		const auto settings = path / L"overlay_window" / L"settings.cfg";
		exercise(settings, false, 1);
		exercise(settings, true, 2);
		std::cout << "History opened from both unlocked and locked overlay; SQLite tables loaded\n";
	} catch (const std::exception &error)
	{
		std::cerr << error.what() << '\n';
		return 1;
	}
}
