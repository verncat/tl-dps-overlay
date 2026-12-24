#include "history.h"
#include "history_window.h"
#include "history_weapons.h"
#include "overlay.h"

#include <commctrl.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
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

std::wstring cell(HWND list, int row, int column)
{
	wchar_t text[128]{};
	LVITEMW item{};
	item.iSubItem = column;
	item.pszText = text;
	item.cchTextMax = static_cast<int>(std::size(text));
	SendMessageW(list, LVM_GETITEMTEXTW, static_cast<WPARAM>(row), reinterpret_cast<LPARAM>(&item));
	return text;
}

std::string read_file(const std::filesystem::path &path)
{
	std::ifstream input(path, std::ios::binary);
	check(input.is_open(), "Could not read test CSV");
	return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void exercise_csv(const std::filesystem::path &path)
{
	const dps::HistoryGuildSnapshot selected{9, 1700000100000, {
		{"char:1", "Лира", 7800, 2611, true, 1700000000123, 5, 7}, {"char:2", "=Лира,\"Б\"", 0, 0, false, 0}}};
	const auto full = path / L"full.csv", site = path / L"site.csv";
	dps::writeGuildCsv(full, selected, false);
	dps::writeGuildCsv(site, selected, true);
	check(read_file(full) == "\xef\xbb\xbf" "nickname;contribution;activity_points;online;last_activity_utc;weapon_class\r\n"
		"\"Лира\";\"7800\";\"2611\";\"1\";\"2023-11-14T22:13:20.123Z\";\"" + dps::historyWeaponPairUtf8(5, 7) + "\"\r\n"
		"\"'=Лира,\"\"Б\"\"\";\"0\";\"0\";\"0\";\"\";\"—\"\r\n", "Full Guild CSV layout, UTC time, UTF-8 BOM, weapon class, or spreadsheet guard did not match");
	check(read_file(site) == "nickname,activity_points\r\nЛира,2611\r\n\"=Лира,\"\"Б\"\"\",0\r\n",
		"Site CSV must have two columns, exact UTF-8 nicknames, no BOM, and comma-separated rows");
}

void click_column(HWND history, HWND list, int column, bool descending = false)
{
	const HWND header = ListView_GetHeader(list);
	check(header != nullptr, "Sortable ListView does not have a column header");
	NMLISTVIEW click{};
	click.hdr = {list, static_cast<UINT_PTR>(GetDlgCtrlID(list)), LVN_COLUMNCLICK};
	click.iSubItem = column;
	SendMessageW(history, WM_NOTIFY, click.hdr.idFrom, reinterpret_cast<LPARAM>(&click));
	HDITEMW item{};
	item.mask = HDI_FORMAT;
	check(SendMessageW(header, HDM_GETITEMW, column, reinterpret_cast<LPARAM>(&item)) &&
		(item.fmt & (HDF_SORTUP | HDF_SORTDOWN)) == (descending ? HDF_SORTDOWN : HDF_SORTUP), "Sort direction indicator did not match the clicked column");
}

std::wstring selected_cell(HWND list, int column)
{
	const auto row = ListView_GetNextItem(list, -1, LVNI_SELECTED);
	return row < 0 ? L"" : cell(list, row, column);
}

std::wstring caption(HWND control)
{
	wchar_t text[192]{};
	GetWindowTextW(control, text, static_cast<int>(std::size(text)));
	return text;
}

RECT window_bounds(HWND window)
{
	RECT bounds{};
	check(GetWindowRect(window, &bounds) != 0, "Could not get control geometry");
	return bounds;
}

void exercise_weapon_hover(HWND history, HWND list)
{
	RECT client{}, column{};
	GetClientRect(list, &client);
	check(ListView_GetSubItemRect(list, 0, 8, LVIR_BOUNDS, &column), "Weapon column has no bounds");
	if (column.right > client.right)
		ListView_Scroll(list, column.right - client.right, 0);
	check(ListView_GetSubItemRect(list, 0, 8, LVIR_BOUNDS, &column) && column.left >= 0 && column.left < client.right,
		"Could not bring the weapon column into view");
	LVHITTESTINFO hit{{(column.left + (std::min)(column.right, client.right)) / 2, (column.top + column.bottom) / 2}};
	check(ListView_SubItemHitTest(list, &hit) == 0 && hit.iSubItem == 8, "The hover point did not hit the weapon cell");
	SendMessageW(list, WM_MOUSEMOVE, 0, MAKELPARAM(hit.pt.x, hit.pt.y));
	HWND tip = FindWindowExW(nullptr, nullptr, TOOLTIPS_CLASSW, nullptr);
	while (tip && GetWindow(tip, GW_OWNER) != history) tip = FindWindowExW(nullptr, tip, TOOLTIPS_CLASSW, nullptr);
	// The synthetic pointer does not move the real cursor. Windows may hide a
	// tracking popup when this process does not own the active desktop window.
	check(tip != nullptr, "Weapon cell hover did not create an owned tooltip");
	wchar_t text[128]{};
	TTTOOLINFOW tool{sizeof(tool)};
	tool.hwnd = history;
	tool.uId = 1;
	tool.lpszText = text;
	SendMessageW(tip, TTM_GETTEXTW, std::size(text), reinterpret_cast<LPARAM>(&tool));
	check(text == dps::historyWeaponPair(5, 7), "Weapon tooltip did not show both recorded weapons");
	SendMessageW(list, WM_MOUSELEAVE, 0, 0);
	check(!IsWindowVisible(tip), "Weapon tooltip stayed visible after leaving the table");
	ListView_Scroll(list, -client.right, 0);
}

void exercise_guild(HWND history, int initial_combats)
{
	SendMessageW(history, WM_COMMAND, MAKEWPARAM(122, BN_CLICKED), 0);
	const HWND snapshots = GetDlgItem(history, 123), members = GetDlgItem(history, 124);
	const HWND reload = GetDlgItem(history, 110), exporter = GetDlgItem(history, 125);
	const HWND search = GetDlgItem(history, 128), online = GetDlgItem(history, 129), summary = GetDlgItem(history, 130);
	check(IsWindowVisible(snapshots) && IsWindowVisible(members) && IsWindowVisible(reload) &&
		IsWindowVisible(exporter) && IsWindowEnabled(exporter) && !GetDlgItem(history, 126) &&
		IsWindowVisible(search) && IsWindowVisible(online) && IsWindowVisible(summary), "Unified Guild toolbar is unavailable");
	check(window_bounds(summary).bottom <= window_bounds(snapshots).top && window_bounds(snapshots).bottom <= window_bounds(search).top &&
		window_bounds(search).right <= window_bounds(online).left && window_bounds(search).bottom <= window_bounds(members).top,
		"Guild summary, filters, and tables overlap at measured DPI");
	const int count = ListView_GetItemCount(snapshots);
	check(count == initial_combats + 1 && ListView_GetNextItem(snapshots, -1, LVNI_SELECTED) == 0 && ListView_GetItemCount(members) == 2,
		"Latest Guild snapshot was not selected initially");
	check(cell(members, 0, 0) == L"Лира" && cell(members, 0, 1) == L"7\u00a0800" && cell(members, 0, 2) == L"2\u00a0611" &&
		cell(members, 0, 3) == L"В сети" && cell(members, 0, 4) != L"—", "Guild columns did not show latest snapshot values");
	click_column(history, members, 1);
	check(cell(members, 0, 0) == L"Нова", "Guild contribution sorting compared formatted text");
	click_column(history, members, 2);
	check(cell(members, 0, 0) == L"Нова", "Guild activity points sorting did not compare raw scores");
	click_column(history, members, 4, false);
	check(cell(members, 0, 0) == L"Нова", "Guild activity time did not use precise raw timestamps");
	const auto latest = selected_cell(snapshots, 0);
	const auto all_summary = caption(summary);
	check(all_summary.find(L"Участники: 2") != std::wstring::npos && all_summary.find(L"В сети: 1") != std::wstring::npos &&
		all_summary.find(L"Снимок:") != std::wstring::npos, "Guild did not show complete snapshot totals and timestamp");
	SetWindowTextW(search, L"  ЛИр ");
	check(ListView_GetItemCount(members) == 1 && cell(members, 0, 0) == L"Лира" && caption(summary) == all_summary &&
		selected_cell(snapshots, 0) == latest && IsWindowEnabled(exporter), "Filtering changed Guild snapshot or totals");
	SetWindowTextW(search, L"НОВА");
	SendMessageW(online, CB_SETCURSEL, 1, 0);
	SendMessageW(history, WM_COMMAND, MAKEWPARAM(129, CBN_SELCHANGE), reinterpret_cast<LPARAM>(online));
	check(ListView_GetItemCount(members) == 0 && IsWindowEnabled(exporter), "Guild filters did not compose or hid full snapshot export");
	SetWindowTextW(search, L"");
	check(ListView_GetItemCount(members) == 1 && cell(members, 0, 0) == L"Лира", "Online-only Guild filter showed offline rows");
	SendMessageW(online, CB_SETCURSEL, 0, 0);
	SendMessageW(history, WM_COMMAND, MAKEWPARAM(129, CBN_SELCHANGE), reinterpret_cast<LPARAM>(online));
	check(ListView_GetItemCount(members) == 2 && cell(members, 0, 0) == L"Нова", "Guild filtering lost the sort order");
	click_column(history, snapshots, 1);
	check(selected_cell(snapshots, 0) == latest && ListView_GetItemCount(members) == 2, "Sorting Guild snapshots changed the selected record");
	ListView_SetItemState(snapshots, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
	check(ListView_GetItemCount(members) == 1 && cell(members, 0, 0) == L"Раньше" && cell(members, 0, 3) == L"Не в сети",
		"Selecting an older Guild snapshot did not switch rows");
	{
		dps::HistoryStore store;
		store.saveGuild({{0, 1700000200000LL + initial_combats * 1000LL, {
			{"char:1", "Лира", 7800, 2611, true, 1700000000123}, {"char:2", "Нова", 52, static_cast<std::uint64_t>(initial_combats), false, 1700000000012}}}});
	}
	SendMessageW(history, WM_COMMAND, MAKEWPARAM(110, BN_CLICKED), reinterpret_cast<LPARAM>(reload));
	check(ListView_GetItemCount(snapshots) == count + 1 && ListView_GetNextItem(snapshots, -1, LVNI_SELECTED) == 0 &&
		ListView_GetItemCount(members) == 1 && cell(members, 0, 0) == L"Раньше", "Guild refresh lost historical selection or did not load new snapshot");
}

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
	const HWND site = GetDlgItem(history, 127), guild_tab = GetDlgItem(history, 122);
	check(IsWindowVisible(site) && window_bounds(guild_tab).right <= window_bounds(site).left, "Site is not right-aligned in the navigation panel");
	const auto original = window_bounds(history);
	const auto min_dpi = GetDpiForWindow(history);
	SetWindowPos(history, nullptr, 0, 0, MulDiv(560, min_dpi, 96), MulDiv(460, min_dpi, 96), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
	check(window_bounds(guild_tab).right <= window_bounds(site).left && window_bounds(GetDlgItem(history, 131)).bottom <= window_bounds(GetDlgItem(history, 105)).top,
		"Minimum DPI-scaled window size overlaps its navigation or combat search controls");
	SetWindowPos(history, nullptr, 0, 0, original.right - original.left, original.bottom - original.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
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
	int player_columns[9]{};
	check(ListView_GetColumnOrderArray(players, static_cast<int>(std::size(player_columns)), player_columns) &&
		player_columns[0] == 0 && player_columns[1] == 8 && player_columns[2] == 4 && player_columns[3] == 5,
		"Player, weapons, damage and DPS should be the first visible columns");
	const auto selected_fight = selected_cell(combats, 0);
	click_column(history, combats, 3);
	check(selected_cell(combats, 0) == selected_fight && ListView_GetItemCount(players) == (initial_combats == 1 ? 2 : 1),
		"Sorting combat damage changed the selected fight");
	if (initial_combats == 1)
	{
		click_column(history, players, 5);
		check(cell(players, 0, 0) == L"Второй", "Player DPS was sorted as display text");
		click_column(history, players, 5, true);
		check(cell(players, 0, 0) == L"Пижон", "Player DPS descending sort did not reverse the rows");
		const HWND search = GetDlgItem(history, 131);
		check(IsWindowVisible(search) && window_bounds(search).bottom <= window_bounds(players).top, "Combat search is missing or overlaps its table");
		SetWindowTextW(search, L"ТОРОЙ");
		check(ListView_GetItemCount(players) == 1 && cell(players, 0, 0) == L"Второй" && selected_cell(combats, 0) == selected_fight,
			"Cyrillic nickname search did not preserve the selected combat");
		SetWindowTextW(search, L"");
		check(ListView_GetItemCount(players) == 2 && cell(players, 0, 0) == L"Пижон" && cell(players, 0, 8) == dps::historyWeaponPair(5, 7),
			"Clearing search lost player sort order or weapon class data");
		exercise_weapon_hover(history, players);
	}
	DWORD light = 1;
	DWORD size = sizeof(light);
	const bool apps_dark = RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
		L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size) == ERROR_SUCCESS && light == 0;
	HIGHCONTRASTW contrast{sizeof(contrast), 0, nullptr};
	const bool high_contrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) && (contrast.dwFlags & HCF_HIGHCONTRASTON);
	const auto expected = apps_dark && !high_contrast ? RGB(33, 36, 42) : GetSysColor(COLOR_WINDOW);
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
	check(IsWindowVisible(snapshots) && ListView_GetItemCount(snapshots) == 2 && ListView_GetItemCount(members) == 2,
		"Party roster did not display the independent snapshot and its members");
	check(IsWindowEnabled(GetDlgItem(history, 111)), "Separate roster CSV action is unavailable");
	const auto selected_party = selected_cell(snapshots, 0);
	click_column(history, snapshots, 1);
	check(selected_cell(snapshots, 0) == selected_party && ListView_GetItemCount(members) == 2, "Sorting party dates changed the selected roster");
	click_column(history, members, 1);
	check(cell(members, 0, 1) == L"char:2", "Party character IDs were sorted lexically, not numerically");
	SendMessageW(history, WM_COMMAND, MAKEWPARAM(110, BN_CLICKED), 0);
	check(selected_cell(snapshots, 0) == selected_party && cell(members, 0, 1) == L"char:2", "Party refresh lost selection or sort order");
	if (locked)
	{
		dps::HistoryStore store;
		store.saveLogs({{0, 1700000200000, {{"char:16", "Пижон", "16"}}}}, {});
		SendMessageW(history, WM_COMMAND, MAKEWPARAM(110, BN_CLICKED), 0);
		const auto solo = selected_cell(snapshots, 0);
		check(solo != selected_party && ListView_GetItemCount(members) == 1, "Refresh did not follow the latest solo snapshot");
		store.saveLogs({{0, 1700000300000, {{"char:16", "Пижон", "16"}, {"char:2", "Второй", ""}}}}, {});
		SendMessageW(history, WM_COMMAND, MAKEWPARAM(110, BN_CLICKED), 0);
		check(selected_cell(snapshots, 0) != solo && ListView_GetItemCount(members) == 2, "Refresh kept showing solo after a new group snapshot");
		for (int row = 0; row < ListView_GetItemCount(snapshots); ++row)
			if (cell(snapshots, row, 0) == solo) ListView_SetItemState(snapshots, row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
		SendMessageW(history, WM_COMMAND, MAKEWPARAM(110, BN_CLICKED), 0);
		check(selected_cell(snapshots, 0) == solo && ListView_GetItemCount(members) == 1, "Refresh lost a manually selected older snapshot");
		store.saveLogs({{0, 1700000400000, {{"char:16", "Пижон", "16", 0, 0, 2}, {"char:2", "Второй", "", 0, 0, 1}}, true, "18446744073709551615"}}, {});
		SendMessageW(history, WM_COMMAND, MAKEWPARAM(110, BN_CLICKED), 0);
		for (int row = 0; row < ListView_GetItemCount(snapshots); ++row)
			if (cell(snapshots, row, 3) == L"Рейд") ListView_SetItemState(snapshots, row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
		check(selected_cell(snapshots, 3) == L"Рейд" && ListView_GetItemCount(members) == 2 &&
			cell(members, 0, 4) == L"1" && cell(members, 1, 4) == L"2", "Raid scope or subgroup labels were not displayed");
		store.saveLogs({
			{0, 1700000500000, {{"char:9", "Другой рейд", "", 0, 0, 1}}, true, "7"},
			{0, 1700000600000, {{"char:16", "Пижон", "99", 0, 0, 5}, {"char:3", "Третий", "", 0, 0, 1}}, true, "18446744073709551615"}}, {});
		SendMessageW(history, WM_COMMAND, MAKEWPARAM(110, BN_CLICKED), 0);
		check(ListView_GetItemCount(members) == 3 && cell(members, 0, 5) == L"Исчез из состава" &&
			cell(members, 1, 5) == L"Добавился" && cell(members, 2, 5) == L"2 → 5",
			"Raid diff did not match characters against the previous snapshot of the same raid");
	}
	exercise_guild(history, initial_combats);
	check(IsWindowVisible(GetDlgItem(history, 135)) && IsWindowEnabled(GetDlgItem(history, 135)),
		"Guild upload is not available for a selected snapshot");
	SendMessageW(GetDlgItem(history, 108), BM_CLICK, 0, 0);
	const HWND q_players = GetDlgItem(history, 114), q_events = GetDlgItem(history, 115);
	const HWND q_scope = GetDlgItem(history, 132), q_combat = GetDlgItem(history, 133);
	const HWND send_q = GetDlgItem(history, 136);
	check(IsWindowVisible(send_q) && !IsWindowEnabled(send_q), "Q must not upload without a selected event");
	ListView_SetItemState(q_events, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
	check(IsWindowEnabled(send_q), "Q with a stable character ID cannot be selected for uploading");
	ListView_SetItemState(q_events, -1, 0, LVIS_SELECTED);
	check(!IsWindowEnabled(send_q), "Q upload remained enabled after deselecting the event");
	const auto choose_q = [&](HWND combo, int row) {
		SendMessageW(combo, CB_SETCURSEL, row, 0);
		SendMessageW(history, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(combo), CBN_SELCHANGE), reinterpret_cast<LPARAM>(combo));
	};
	check(IsWindowVisible(q_scope) && IsWindowVisible(q_combat) && SendMessageW(q_scope, CB_GETCURSEL, 0, 0) == 0 && !IsWindowEnabled(q_combat),
		"Q tab did not open the complete journal by default");
	check(window_bounds(GetDlgItem(history, 110)).right <= window_bounds(q_scope).left && window_bounds(q_scope).right <= window_bounds(q_combat).left &&
		window_bounds(q_scope).bottom <= window_bounds(q_players).top, "Q scope controls overlap");
	check(IsWindowVisible(q_players) && ListView_GetItemCount(q_players) == 2 && ListView_GetItemCount(q_events) == 2,
		"Q journal did not group the two dated events by player");
	const auto selected_q = selected_cell(q_players, 3);
	click_column(history, q_players, 1);
	check(cell(q_players, 0, 3) == L"char:17" && selected_cell(q_players, 3) == selected_q && ListView_GetItemCount(q_events) == 2,
		"Q group sort switched event ownership");
	click_column(history, q_events, 3);
	check(cell(q_events, 0, 3) == L"2", "Q event IDs were sorted lexically, not numerically");
	choose_q(q_scope, 1);
	check(IsWindowEnabled(q_combat) && SendMessageW(q_combat, CB_GETCURSEL, 0, 0) == 0 && ListView_GetItemCount(q_players) == 0 && ListView_GetItemCount(q_events) == 0,
		"Most recent unlinked battle was not the default or inherited unrelated events");
	const auto seeded_q = static_cast<int>(SendMessageW(q_combat, CB_GETCOUNT, 0, 0)) - 1;
	choose_q(q_combat, seeded_q);
	check(ListView_GetItemCount(q_players) == 1 && selected_cell(q_players, 3) == L"char:16" && cell(q_players, 0, 1) == L"1" &&
		ListView_GetItemCount(q_events) == 1 && cell(q_events, 0, 0) == L"+00:08.000" && cell(q_events, 0, 3) == L"19",
		"Battle Q scope leaked legacy events or lost exact details and elapsed time");
	SendMessageW(history, WM_COMMAND, MAKEWPARAM(110, BN_CLICKED), 0);
	check(SendMessageW(q_combat, CB_GETCURSEL, 0, 0) == seeded_q && selected_cell(q_players, 3) == L"char:16",
		"Q refresh did not retain the chosen battle and player");
	choose_q(q_scope, 0);
	check(ListView_GetItemCount(q_players) == 2 && ListView_GetItemCount(q_events) == 2 && cell(q_events, 0, 3) == L"2",
		"Returning to all Q events lost legacy data or the event sort");
	SendMessageW(GetDlgItem(history, 106), BM_CLICK, 0, 0);
	for (int row = 0, count = ListView_GetItemCount(combats); row < count; ++row)
		if (cell(combats, row, 0) == L"1") ListView_SetItemState(combats, row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
	const HWND q_action = GetDlgItem(history, 134);
	check(IsWindowVisible(q_action) && IsWindowEnabled(q_action) && selected_cell(combats, 0) == L"1",
		"Selected battle action is unavailable");
	SendMessageW(q_action, BM_CLICK, 0, 0);
	check(SendMessageW(q_scope, CB_GETCURSEL, 0, 0) == 1 && SendMessageW(q_combat, CB_GETCURSEL, 0, 0) == seeded_q &&
		ListView_GetItemCount(q_events) == 1 && cell(q_events, 0, 3) == L"19", "Battle action opened the wrong Q scope or record");
	SendMessageW(GetDlgItem(history, 106), BM_CLICK, 0, 0);
	SendMessageW(GetDlgItem(history, 108), BM_CLICK, 0, 0);
	check(SendMessageW(q_scope, CB_GETCURSEL, 0, 0) == 0 && ListView_GetItemCount(q_players) == 2,
		"Reopening the Q tab did not return to all events");
	SendMessageW(GetDlgItem(history, 109), BM_CLICK, 0, 0);
	const HWND metric = GetDlgItem(history, 117), plot = GetDlgItem(history, 119), detail = GetDlgItem(history, 120);
	check(IsWindowVisible(plot) && detail && SendMessageW(metric, CB_GETCOUNT, 0, 0) >= 4, "Graph controls are unavailable");
	const HWND legend = GetDlgItem(history, 121), battle = GetDlgItem(history, 118);
	const auto plot_rect = window_bounds(plot), legend_rect = window_bounds(legend);
	check(plot_rect.right <= legend_rect.left || plot_rect.bottom <= legend_rect.top, "Graph plot overlaps the responsive legend");
	check(SendMessageW(battle, CB_GETCOUNT, 0, 0) >= 2, "Battle selector is unavailable");
	const int seeded = static_cast<int>(SendMessageW(battle, CB_GETCOUNT, 0, 0)) - 1;
	SendMessageW(battle, CB_SETCURSEL, seeded, 0);
	SendMessageW(history, WM_COMMAND, MAKEWPARAM(118, CBN_SELCHANGE), reinterpret_cast<LPARAM>(battle));
	check(IsWindowVisible(legend) && ListView_GetItemCount(legend) == 2, "Damage graph did not list both players");
	click_column(history, legend, 1);
	check(cell(legend, 0, 0).find(L"Второй") != std::wstring::npos && cell(legend, 0, 1) == L"50" &&
		cell(legend, 1, 1) == L"1.21 млн", "Legend did not show or sort the final numeric metric");
	SendMessageW(metric, CB_SETCURSEL, 3, 0);
	SendMessageW(history, WM_COMMAND, MAKEWPARAM(117, CBN_SELCHANGE), reinterpret_cast<LPARAM>(metric));
	check(IsWindowVisible(legend) && ListView_GetItemCount(legend) == 2, "All-player graph did not list both players in the legend");
	click_column(history, legend, 0);
	ListView_SetItemState(legend, 0, LVIS_SELECTED, LVIS_SELECTED);
	const auto selected_legend = selected_cell(legend, 0);
	check(caption(detail).find(L"Выделен: Второй") != std::wstring::npos, "Legend selection did not identify the emphasized player");
	click_column(history, legend, 0, true);
	check(selected_cell(legend, 0) == selected_legend && ListView_GetNextItem(legend, -1, LVNI_SELECTED) == 1,
		"Legend sort moved selection to a different graph series");
	if (!high_contrast)
	{
		NMLVCUSTOMDRAW color{};
		color.nmcd.hdr = {legend, 121, NM_CUSTOMDRAW};
		color.nmcd.dwDrawStage = CDDS_ITEMPREPAINT;
		SendMessageW(history, WM_NOTIFY, 121, reinterpret_cast<LPARAM>(&color));
		const auto first = color.clrText;
		color.nmcd.dwItemSpec = 1;
		color.nmcd.lItemlParam = 1;
		SendMessageW(history, WM_NOTIFY, 121, reinterpret_cast<LPARAM>(&color));
		check(first != color.clrText, "Player legend colors are identical");
	}
	ListView_SetItemState(legend, -1, 0, LVIS_SELECTED);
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
			store.save({1700000000000, 1700000013000, 13000, "idle", {{"char:16", "Пижон", 1210000, 0, 1000000000, 7000, 5, 7}, {"char:17", "Второй", 50, 0, 0, 7000}}},
				{{0, "char:17", 50, 0, 0}, {5000, "char:17", 0, 0, 1}, {6500, "char:16", 1210000, 1000000000, 2}},
				{{1700000008000, "char:16", "Пижон", 101, 42, 19}});
			store.saveLogs({{0, 1699900000000, {{"char:33", "Старый состав", "2"}}},
				{0, 1700000000000, {{"char:16", "Пижон", "16"}, {"char:2", "Второй", ""}}}},
				{{1700000008000, "char:16", "Пижон", 101, 42, 2},
				{1700000004000, "char:17", "Второй", 101, 42, 900}});
			store.saveGuild({{0, 1700000000000, {{"char:3", "Раньше", 1, 0, false, 1700000000000}}},
				{0, 1700000100000, {{"char:1", "Лира", 7800, 2611, true, 1700000000123}, {"char:2", "Нова", 51, 0, false, 1700000000012}}}});
		}
		exercise_csv(path);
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
