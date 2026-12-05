#include "history_window.h"
#include "history.h"

#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <windowsx.h>

#include <algorithm>
#include <charconv>
#include <climits>
#include <cwchar>
#include <exception>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace dps
{
namespace
{
constexpr wchar_t WINDOW_CLASS[] = L"TlDpsOverlay.History";
constexpr int REFRESH = 101;
constexpr int EXPORT_ONE = 102;
constexpr int EXPORT_ALL = 103;
constexpr int COMBATS = 104;
constexpr int PARTICIPANTS = 105;
constexpr int TAB_COMBATS = 106, TAB_ROSTER = 107, TAB_Q = 108, TAB_GRAPH = 109;
constexpr int RELOAD = 110, EXPORT_ROSTER = 111, SNAPSHOTS = 112, ROSTER_MEMBERS = 113;
constexpr int Q_PLAYERS = 114, Q_EVENTS = 115, GRAPH_PLAYER = 116, GRAPH_METRIC = 117, GRAPH_COMBAT = 118, GRAPH_PLOT = 119;
constexpr int GRAPH_LEGEND = 121;
thread_local HWND history_window = nullptr;
thread_local bool finish_pending = false;
constexpr UINT RELOAD_HISTORY = WM_APP + 22;
constexpr UINT BATCH_FINISHED = WM_APP + 23;
constexpr UINT GRAPH_POINTER = WM_APP + 119;

enum class Page { Combats, Roster, Q, Graph };

std::wstring wide(std::string_view text)
{
	if (text.empty()) return {};
	if (text.size() > static_cast<std::size_t>(INT_MAX)) return L"?";
	const int size = static_cast<int>(text.size());
	const int count = MultiByteToWideChar(CP_UTF8, 0, text.data(), size, nullptr, 0);
	if (count <= 0) return L"?";
	std::wstring result(static_cast<std::size_t>(count), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, text.data(), size, result.data(), count);
	return result;
}

std::wstring amount(std::uint64_t number)
{
	auto text = std::to_wstring(number);
	for (auto pos = text.size(); pos > 3;)
	{
		pos -= 3;
		text.insert(pos, 1, L'\u00a0');
	}
	return text;
}

std::wstring duration(std::int64_t ms)
{
	ms = (std::max)(std::int64_t{0}, ms);
	wchar_t text[64]{};
	swprintf_s(text, L"%02lld:%02lld:%02lld.%03lld", ms / 3600000, ms / 60000 % 60, ms / 1000 % 60, ms % 1000);
	return text;
}

// Format both views from the same UTC milliseconds; CSV uses a portable ISO timestamp.
SYSTEMTIME utc_time(std::int64_t ms)
{
	constexpr std::int64_t EPOCH_MS = 11644473600000LL;
	if (ms < -EPOCH_MS || ms > (std::numeric_limits<std::int64_t>::max)() / 10000 - EPOCH_MS)
	{
		return {};
	}
	const auto ticks = static_cast<std::uint64_t>(ms + EPOCH_MS) * 10000;
	const FILETIME ft{static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
	SYSTEMTIME utc{};
	if (!FileTimeToSystemTime(&ft, &utc)) return {};
	return utc;
}

std::wstring local_time(std::int64_t ms)
{
	const auto utc = utc_time(ms);
	SYSTEMTIME local{};
	if (!utc.wYear || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) return L"—";
	wchar_t text[64]{};
	swprintf_s(text, L"%02u.%02u.%04u %02u:%02u:%02u", static_cast<unsigned>(local.wDay), static_cast<unsigned>(local.wMonth),
		static_cast<unsigned>(local.wYear), static_cast<unsigned>(local.wHour), static_cast<unsigned>(local.wMinute), static_cast<unsigned>(local.wSecond));
	return text;
}

std::string utc_text(std::int64_t ms)
{
	const auto utc = utc_time(ms);
	if (!utc.wYear) return {};
	char text[64]{};
	sprintf_s(text, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ", static_cast<unsigned>(utc.wYear), static_cast<unsigned>(utc.wMonth),
		static_cast<unsigned>(utc.wDay), static_cast<unsigned>(utc.wHour), static_cast<unsigned>(utc.wMinute),
		static_cast<unsigned>(utc.wSecond), static_cast<unsigned>(utc.wMilliseconds));
	return text;
}

// Keep the decimal separator portable: '.' in CSV, ',' in the UI.
std::string dps_text(std::uint64_t damage, std::int64_t ms)
{
	const double rate = static_cast<double>(damage) * 1000.0 / static_cast<double>((std::max)(std::int64_t{1000}, ms));
	char value[64]{};
	const auto result = std::to_chars(value, value + sizeof(value), rate, std::chars_format::fixed, 2);
	return result.ec == std::errc{} ? std::string(value, result.ptr) : std::string{};
}

std::wstring reason_label(std::string_view reason)
{
	if (reason == "idle") return L"Пауза без урона";
	if (reason == "target_reset") return L"Сброс цели";
	if (reason == "manual_reset") return L"Ручной сброс";
	if (reason == "mode_switch") return L"Смена режима";
	if (reason == "disconnected") return L"Соединение прервано";
	if (reason == "closed") return L"Оверлей закрыт";
	if (reason == "decode_error") return L"Ошибка разбора данных";
	return reason.empty() ? L"—" : wide(reason);
}

struct Totals
{
	std::uint64_t direct = 0;
	std::uint64_t dot = 0;
	std::uint64_t healing = 0;
	std::uint64_t damage() const { return direct + dot; }
};

Totals totals(const HistoryCombat &combat)
{
	Totals total;
	for (const auto &row : combat.participants)
	{
		total.direct += row.direct_damage;
		total.dot += row.dot_damage;
		total.healing += row.healing;
	}
	return total;
}

void add_csv_cell(std::string &line, std::string_view value, bool protect_formula = false)
{
	if (!line.empty()) line.push_back(';');
	line.push_back('"');
	const auto first = value.find_first_not_of(" \t\r\n\v\f");
	if (protect_formula && ((!value.empty() && std::string_view("\t\r\n").find(value.front()) != std::string_view::npos) ||
		(first != std::string_view::npos && std::string_view("=+-@").find(value[first]) != std::string_view::npos)))
	{
		line.push_back('\'');
	}
	for (const char c : value)
	{
		if (c == '"') line.push_back('"');
		line.push_back(c);
	}
	line.push_back('"');
}

std::string csv_row(const HistoryEntry &entry, const Totals &total, const HistoryParticipant *player = nullptr)
{
	const auto &combat = entry.combat;
	std::string row;
	add_csv_cell(row, player ? "participant" : "combat");
	add_csv_cell(row, std::to_string(entry.id));
	add_csv_cell(row, utc_text(combat.started_at));
	add_csv_cell(row, utc_text(combat.ended_at));
	add_csv_cell(row, std::to_string(combat.duration_ms));
	add_csv_cell(row, combat.end_reason, true);
	add_csv_cell(row, player ? player->participant_id : "", true);
	add_csv_cell(row, player ? player->name : "", true);
	add_csv_cell(row, player ? std::to_string(player->active_ms) : "");
	const Totals data = player ? Totals{player->direct_damage, player->dot_damage, player->healing} : total;
	add_csv_cell(row, std::to_string(data.direct));
	add_csv_cell(row, std::to_string(data.dot));
	add_csv_cell(row, std::to_string(data.damage()));
	add_csv_cell(row, std::to_string(data.healing));
	add_csv_cell(row, dps_text(data.damage(), player ? player->active_ms : combat.duration_ms));
	row += "\r\n";
	return row;
}

[[noreturn]] void io_error(const char *operation, DWORD error)
{
	throw std::runtime_error(std::string(operation) + " (Windows " + std::to_string(error) + ")");
}

std::filesystem::path csv_destination(HWND owner, std::wstring_view suggestion, const wchar_t *title)
{
	std::vector<wchar_t> filename(32768, L'\0');
	std::copy(suggestion.begin(), suggestion.end(), filename.begin());
	OPENFILENAMEW dialog{};
	dialog.lStructSize = sizeof(dialog);
	dialog.hwndOwner = owner;
	dialog.lpstrFilter = L"CSV (*.csv)\0*.csv\0\0";
	dialog.lpstrFile = filename.data();
	dialog.nMaxFile = static_cast<DWORD>(filename.size());
	dialog.lpstrDefExt = L"csv";
	dialog.lpstrTitle = title;
	dialog.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
	if (GetSaveFileNameW(&dialog)) return std::filesystem::path(filename.data());
	if (const auto error = CommDlgExtendedError()) io_error("Диалог сохранения CSV", error);
	return {};
}

void check_export_path(const std::filesystem::path &path)
{
	const auto db = historyPath();
	const auto dest = std::filesystem::weakly_canonical(path);
	for (const auto *suffix : {L"", L"-wal", L"-shm", L"-journal"})
	{
		auto protected_file = db;
		protected_file += suffix;
		const auto normalized = std::filesystem::weakly_canonical(protected_file);
		if (CompareStringOrdinal(dest.c_str(), -1, normalized.c_str(), -1, TRUE) == CSTR_EQUAL ||
			(std::filesystem::exists(dest) && std::filesystem::exists(normalized) && std::filesystem::equivalent(dest, normalized)))
		{
			throw std::runtime_error("Нельзя сохранять CSV поверх базы истории или её служебного файла.");
		}
	}
}

class ExportFile
{
public:
	explicit ExportFile(const std::filesystem::path &destination)
	{
		for (unsigned attempt = 0; attempt < 64; ++attempt)
		{
			path = destination.parent_path() / (L".tl-history-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
				std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(attempt) + L".tmp");
			file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (file != INVALID_HANDLE_VALUE) return;
			const auto error = GetLastError();
			if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) io_error("Создание файла CSV", error);
		}
		throw std::runtime_error("Не удалось создать временный файл CSV.");
	}

	~ExportFile()
	{
		if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
		if (!path.empty()) DeleteFileW(path.c_str());
	}

	ExportFile(const ExportFile &) = delete;
	ExportFile &operator=(const ExportFile &) = delete;

	void write(std::string_view bytes)
	{
		while (!bytes.empty())
		{
			const auto size = static_cast<DWORD>((std::min)(bytes.size(), std::size_t{64 * 1024}));
			DWORD written = 0;
			if (!WriteFile(file, bytes.data(), size, &written, nullptr)) io_error("Запись CSV", GetLastError());
			if (!written) io_error("Запись CSV", ERROR_WRITE_FAULT);
			bytes.remove_prefix(written);
		}
	}

	void commit(const std::filesystem::path &destination)
	{
		const BOOL closed = CloseHandle(file);
		file = INVALID_HANDLE_VALUE;
		if (!closed) io_error("Закрытие CSV", GetLastError());
		check_export_path(destination);
		if (!MoveFileExW(path.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
		{
			io_error("Сохранение CSV", GetLastError());
		}
		path.clear();
	}

private:
	std::filesystem::path path;
	HANDLE file = INVALID_HANDLE_VALUE;
};

void show_error(HWND parent, std::wstring_view description, const std::exception &error)
{
	const auto message = std::wstring(description) + L"\n\n" + wide(error.what());
	MessageBoxW(parent, message.c_str(), L"История боёв", MB_OK | MB_ICONERROR);
}

void set_text(HWND window, const std::wstring &value)
{
	SetWindowTextW(window, value.c_str());
}

struct Column
{
	const wchar_t *title;
	int width;
	int alignment = LVCFMT_LEFT;
};

constexpr Column COMBAT_COLUMNS[] = {
	{L"№", 58, LVCFMT_RIGHT}, {L"Начало (местное время)", 182}, {L"Длительность", 115, LVCFMT_RIGHT},
	{L"Урон", 112, LVCFMT_RIGHT}, {L"DPS", 95, LVCFMT_RIGHT}, {L"Причина окончания", 170},
};
constexpr Column PLAYER_COLUMNS[] = {
	{L"Участник", 155}, {L"ID", 104}, {L"Прямой урон", 107, LVCFMT_RIGHT}, {L"DoT", 95, LVCFMT_RIGHT},
	{L"Всего урона", 107, LVCFMT_RIGHT}, {L"DPS", 90, LVCFMT_RIGHT}, {L"Лечение", 98, LVCFMT_RIGHT},
	{L"Активное время", 112, LVCFMT_RIGHT},
};

constexpr Column SNAPSHOT_COLUMNS[] = {{L"№", 72, LVCFMT_RIGHT}, {L"Дата (местное время)", 205}, {L"Участников", 105, LVCFMT_RIGHT}};
constexpr Column ROSTER_COLUMNS[] = {{L"Участник", 200}, {L"ID персонажа", 145}, {L"Боевой ID", 145}};
constexpr Column Q_PLAYER_COLUMNS[] = {{L"Участник", 185}, {L"Неудачных Q", 115, LVCFMT_RIGHT}, {L"Последнее событие", 180}, {L"ID", 225}};
constexpr Column Q_EVENT_COLUMNS[] = {{L"Дата (местное время)", 190}, {L"Навык атаки", 100}, {L"ID атакующего", 125}, {L"ID атаки", 130}};
constexpr const wchar_t *METRICS[] = {L"Накопленный урон", L"Средний DPS с начала боя", L"Накопленное лечение", L"Накопленные провалы Q"};

std::wstring player_name(const std::string &name, const std::string &id)
{
	const auto separator = id.find(':');
	const bool anonymous = name.empty() || (separator != std::string::npos && name == "#" + id.substr(separator + 1));
	return anonymous ? L"Ник не получен" : wide(name);
}

std::wstring elapsed_label(std::int64_t ms, int decimals = 0)
{
	wchar_t text[64]{};
	if (decimals == 3)
		swprintf_s(text, L"%02lld:%02lld.%03lld", ms / 60000, ms / 1000 % 60, ms % 1000);
	else if (decimals == 1)
		swprintf_s(text, L"%02lld:%02lld.%01lld", ms / 60000, ms / 1000 % 60, ms / 100 % 10);
	else
		swprintf_s(text, L"%02lld:%02lld", ms / 60000, ms / 1000 % 60);
	return text;
}

std::wstring compact_amount(double value, bool fractional = false)
{
	const wchar_t *suffix = L"";
	int digits = fractional ? 2 : 0;
	if (value >= 999995000.0) { suffix = L" млрд"; value /= 1e9; digits = 2; }
	else if (value >= 999995.0) { suffix = L" млн"; value /= 1e6; digits = 2; }
	else if (value >= 1000.0) { suffix = L" тыс"; value /= 1e3; digits = 2; }
	char text[64]{};
	const auto result = std::to_chars(text, text + sizeof(text), value, std::chars_format::fixed, digits);
	return result.ec == std::errc{} ? wide(std::string_view(text, static_cast<std::size_t>(result.ptr - text))) + suffix : L"—";
}

std::wstring compact_amount(std::uint64_t value)
{
	// The abbreviated UI rounds to two decimals, so a floating conversion is intentional here.
	return compact_amount(static_cast<double>(value));
}

std::wstring compact_dps(std::uint64_t damage, std::int64_t ms)
{
	return compact_amount(static_cast<double>(damage) * 1000.0 / (std::max)(std::int64_t{1000}, ms), true);
}

struct GraphPoint
{
	std::int64_t elapsed_ms;
	double value;
};

struct GraphSeries
{
	std::wstring name;
	std::string id;
	std::size_t color_index;
	std::vector<GraphPoint> points;
};

COLORREF graph_color(std::size_t index, bool dark)
{
	// Golden-angle hue spacing keeps nearby series distinct without a small repeating palette.
	const unsigned hue = static_cast<unsigned>((index % 36000) * 13751 % 36000);
	const unsigned sector = hue / 6000, fraction = hue % 6000;
	const unsigned low = dark ? 100 : 12, high = dark ? 255 : 164;
	const unsigned rising = low + (high - low) * fraction / 6000;
	const unsigned falling = high - (high - low) * fraction / 6000;
	switch (sector)
	{
	case 0: return RGB(high, rising, low);
	case 1: return RGB(falling, high, low);
	case 2: return RGB(low, high, rising);
	case 3: return RGB(low, falling, high);
	case 4: return RGB(rising, low, high);
	default: return RGB(high, low, falling);
	}
}

LRESULT CALLBACK history_keys(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR parent)
{
	const auto window = reinterpret_cast<HWND>(parent);
	if (message == WM_KEYDOWN && wparam == VK_F5)
	{
		SendMessageW(window, WM_COMMAND, REFRESH, 0);
		return 0;
	}
	if (message == WM_KEYDOWN && wparam == VK_TAB)
	{
		if (const auto next = GetNextDlgTabItem(window, hwnd, GetKeyState(VK_SHIFT) < 0)) SetFocus(next);
		return 0;
	}
	return DefSubclassProc(hwnd, message, wparam, lparam);
}

bool high_contrast()
{
	HIGHCONTRASTW settings{sizeof(settings), 0, nullptr};
	return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(settings), &settings, 0) && (settings.dwFlags & HCF_HIGHCONTRASTON);
}

constexpr COLORREF PAGE = RGB(245, 247, 250);
constexpr COLORREF INK = RGB(28, 38, 53);
constexpr COLORREF MUTED = RGB(67, 83, 106);
constexpr COLORREF DARK_PAGE = RGB(32, 32, 32);
constexpr COLORREF DARK_TABLE = RGB(39, 39, 39);
constexpr COLORREF DARK_HEADER = RGB(46, 46, 46);
constexpr COLORREF DARK_INK = RGB(245, 245, 245);
constexpr COLORREF DARK_MUTED = RGB(189, 189, 189);

bool windows_apps_dark()
{
	DWORD light = 1;
	DWORD size = sizeof(light);
	return RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
		L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size) == ERROR_SUCCESS && light == 0;
}

LRESULT CALLBACK button_hover(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR id, DWORD_PTR hovered)
{
	if (message == WM_MOUSEMOVE && !hovered)
	{
		TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
		if (TrackMouseEvent(&track))
		{
			SetWindowSubclass(hwnd, button_hover, id, 1);
			InvalidateRect(hwnd, nullptr, FALSE);
		}
	}
	if ((message == WM_MOUSELEAVE || message == WM_ENABLE) && hovered)
	{
		SetWindowSubclass(hwnd, button_hover, id, 0);
		InvalidateRect(hwnd, nullptr, FALSE);
	}
	return DefSubclassProc(hwnd, message, wparam, lparam);
}

// Header notifications are delivered to the list-view, not the top-level window.
LRESULT CALLBACK dark_list_header(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR enabled)
{
	if (enabled && message == WM_NOTIFY && lparam)
	{
		const auto *notify = reinterpret_cast<const NMHDR *>(lparam);
		if (notify->hwndFrom == ListView_GetHeader(hwnd) && notify->code == NM_CUSTOMDRAW)
		{
			const auto &draw = *reinterpret_cast<const NMCUSTOMDRAW *>(lparam);
			const int saved = SaveDC(draw.hdc);
			if (!saved) return CDRF_DODEFAULT;
			LRESULT result = CDRF_DODEFAULT;
			if (draw.dwDrawStage == CDDS_PREPAINT || draw.dwDrawStage == CDDS_ITEMPREPAINT)
			{
				RECT box = draw.rc;
				if (draw.dwDrawStage == CDDS_PREPAINT) GetClientRect(notify->hwndFrom, &box);
				SetDCBrushColor(draw.hdc, draw.uItemState & (CDIS_HOT | CDIS_SELECTED) ? RGB(62, 62, 62) : DARK_HEADER);
				FillRect(draw.hdc, &box, reinterpret_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
				result = CDRF_NOTIFYITEMDRAW;
				if (draw.dwDrawStage == CDDS_ITEMPREPAINT)
				{
					wchar_t caption[128]{};
					HDITEMW column{};
					column.mask = HDI_TEXT | HDI_FORMAT;
					column.pszText = caption;
					column.cchTextMax = static_cast<int>(std::size(caption));
					SendMessageW(notify->hwndFrom, HDM_GETITEMW, draw.dwItemSpec, reinterpret_cast<LPARAM>(&column));
					SetBkMode(draw.hdc, TRANSPARENT);
					SetTextColor(draw.hdc, DARK_INK);
					SetDCPenColor(draw.hdc, RGB(68, 68, 68));
					SelectObject(draw.hdc, GetStockObject(DC_PEN));
					MoveToEx(draw.hdc, box.right - 1, box.top + 2, nullptr);
					LineTo(draw.hdc, box.right - 1, box.bottom - 2);
					InflateRect(&box, -6, 0);
					DrawTextW(draw.hdc, caption, -1, &box, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX |
						((column.fmt & HDF_RIGHT) ? DT_RIGHT : DT_LEFT));
					result = CDRF_SKIPDEFAULT;
				}
			}
			RestoreDC(draw.hdc, saved);
			return result;
		}
	}
	return DefSubclassProc(hwnd, message, wparam, lparam);
}

LRESULT CALLBACK graph_pointer(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR parent)
{
	if (message == WM_MOUSEMOVE)
	{
		TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
		TrackMouseEvent(&track);
	}
	if (message == WM_MOUSEMOVE || message == WM_MOUSELEAVE || message == WM_LBUTTONDOWN)
	{
		SendMessageW(reinterpret_cast<HWND>(parent), GRAPH_POINTER, message, lparam);
		return 0;
	}
	return DefSubclassProc(hwnd, message, wparam, lparam);
}

class Window
{
public:
	explicit Window(HWND hwnd_) : hwnd(hwnd_) {}

	~Window()
	{
		if (body_font) DeleteObject(body_font);
		if (heading_font) DeleteObject(heading_font);
		if (page_brush) DeleteObject(page_brush);
	}

	void initialize()
	{
		body_font = CreateFontW(-scale(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
		heading_font = CreateFontW(-scale(17), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
		refresh_button = button(L"Завершить батч (F5)", REFRESH);
		EnableWindow(refresh_button, !finish_pending);
		export_one = button(L"Выбранный бой в CSV…", EXPORT_ONE);
		export_all = button(L"Все бои в CSV…", EXPORT_ALL);
		combat_label = child(L"STATIC", L"Завершённые бои", SS_NOPREFIX);
		if (heading_font) SendMessageW(combat_label, WM_SETFONT, reinterpret_cast<WPARAM>(heading_font), FALSE);
		combats = table(COMBATS, COMBAT_COLUMNS);
		summary = child(L"STATIC", L"", SS_NOPREFIX);
		players = table(PARTICIPANTS, PLAYER_COLUMNS);
		status = child(L"STATIC", L"", SS_NOPREFIX | SS_LEFTNOWORDWRAP);
		EnableWindow(export_one, FALSE);
		EnableWindow(export_all, FALSE);
		combat_tab = button(L"Бои", TAB_COMBATS);
		roster_tab = button(L"Состав пати", TAB_ROSTER);
		q_tab = button(L"Неудачные Q", TAB_Q);
		graph_tab = button(L"Графики", TAB_GRAPH);
		reload_button = button(L"Обновить журнал", RELOAD);
		roster_export = button(L"Состав в CSV…", EXPORT_ROSTER);
		snapshots = table(SNAPSHOTS, SNAPSHOT_COLUMNS);
		roster_members = table(ROSTER_MEMBERS, ROSTER_COLUMNS);
		q_players = table(Q_PLAYERS, Q_PLAYER_COLUMNS);
		q_events = table(Q_EVENTS, Q_EVENT_COLUMNS);
		graph_player = combo(GRAPH_PLAYER, L"Игрок");
		graph_metric = combo(GRAPH_METRIC, L"Показатель");
		graph_combat = combo(GRAPH_COMBAT, L"Выбранный бой");
		for (const auto *name : METRICS) combo_add(graph_metric, name);
		SendMessageW(graph_metric, CB_SETCURSEL, 0, 0);
		graph_plot = child(L"STATIC", L"", SS_OWNERDRAW | SS_NOTIFY, GRAPH_PLOT);
		graph_legend = child(WC_LISTVIEWW, L"Легенда графика", LVS_LIST | LVS_SINGLESEL | WS_TABSTOP | WS_BORDER, GRAPH_LEGEND);
		SendMessageW(graph_legend, CCM_SETUNICODEFORMAT, TRUE, 0);
		ListView_SetColumnWidth(graph_legend, 0, scale(210));
		SetWindowSubclass(graph_plot, graph_pointer, 4, reinterpret_cast<DWORD_PTR>(hwnd));
		graph_detail = child(L"STATIC", L"", SS_NOPREFIX, 120);
		set_page(Page::Combats, false);
		apply_theme();
	}

	void apply_theme()
	{
		contrast = high_contrast();
		dark = !contrast && windows_apps_dark();
		if (page_brush) DeleteObject(page_brush);
		page_brush = contrast ? nullptr : CreateSolidBrush(dark ? DARK_PAGE : PAGE);

		const BOOL dark_caption = dark;
		if (FAILED(DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark_caption, sizeof(dark_caption))))
		{
			// Early Windows 10 builds used attribute 19 instead of 20.
			DwmSetWindowAttribute(hwnd, 19, &dark_caption, sizeof(dark_caption));
		}
		for (const HWND list : {combats, players, snapshots, roster_members, q_players, q_events, graph_legend})
		{
			if (!list) continue;
			const COLORREF background = dark ? DARK_TABLE : GetSysColor(COLOR_WINDOW);
			ListView_SetBkColor(list, background);
			ListView_SetTextBkColor(list, background);
			ListView_SetTextColor(list, dark ? DARK_INK : GetSysColor(COLOR_WINDOWTEXT));
			SetWindowSubclass(list, dark_list_header, 3, dark ? 1 : 0);
		}
		RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_FRAME);
	}

	void layout()
	{
		RECT client{};
		GetClientRect(hwnd, &client);
		const int w = static_cast<int>(client.right);
		const int h = static_cast<int>(client.bottom);
		const int x = scale(16);
		const int available = (std::max)(0, w - 2 * x);
		const int top_list_y = scale(133);
		const int top_list_h = (std::max)(0, (h - scale(250)) * 2 / 5);
		const int details_y = top_list_y + top_list_h + scale(12);
		const int bottom_list_y = details_y + scale(68);
		const int status_y = h - scale(29);
		move(combat_tab, x, scale(10), scale(82), scale(34));
		move(roster_tab, x + scale(88), scale(10), scale(124), scale(34));
		move(q_tab, x + scale(218), scale(10), scale(132), scale(34));
		move(graph_tab, x + scale(356), scale(10), scale(107), scale(34));
		move(refresh_button, x, scale(59), scale(160), scale(36));
		move(export_one, x + scale(170), scale(59), scale(192), scale(36));
		move(export_all, x + scale(372), scale(59), scale(144), scale(36));
		move(combat_label, x, scale(106), available, scale(23));
		move(combats, x, top_list_y, available, top_list_h);
		move(summary, x, details_y, available, scale(61));
		move(players, x, bottom_list_y, available, status_y - bottom_list_y - scale(4));
		move(status, x, status_y, available, scale(20));
		move(reload_button, x, scale(59), scale(156), scale(36));
		move(roster_export, x + scale(168), scale(59), scale(154), scale(36));
		const int log_y = scale(106);
		const int log_h = (std::max)(0, (status_y - log_y - scale(15)) * 2 / 5);
		for (const HWND list : {snapshots, q_players}) move(list, x, log_y, available, log_h);
		for (const HWND list : {roster_members, q_events}) move(list, x, log_y + log_h + scale(10), available, status_y - log_y - log_h - scale(15));
		move(graph_combat, x, scale(58), available, scale(300));
		move(graph_player, x, scale(89), scale(185), scale(290));
		move(graph_metric, x + scale(193), scale(89), scale(205), scale(290));
		const int chart_y = scale(124);
		move(graph_plot, x, chart_y, available, status_y - chart_y - scale(126));
		move(graph_legend, x, status_y - scale(120), available, scale(82));
		move(graph_detail, x, status_y - scale(34), available, scale(26));
	}

	void set_page(Page target, bool load = true)
	{
		if (exporting) return;
		if (target == Page::Graph && page == Page::Combats)
		{
			if (const auto *combat = selected(); combat && combat->id != graph_combat_id)
			{
				graph_combat_id = combat->id;
				SendMessageW(graph_player, CB_SETCURSEL, 0, 0);
			}
		}
		page = target;
		const auto visible = [](bool show, std::initializer_list<HWND> controls) {
			for (const HWND control : controls) ShowWindow(control, show ? SW_SHOWNA : SW_HIDE);
		};
		visible(page == Page::Combats, {refresh_button, export_one, export_all, combat_label, combats, summary, players});
		visible(page == Page::Roster || page == Page::Q, {reload_button});
		visible(page == Page::Roster, {roster_export, snapshots, roster_members});
		visible(page == Page::Q, {q_players, q_events});
		visible(page == Page::Graph, {graph_combat, graph_player, graph_metric, graph_plot, graph_legend, graph_detail});
		for (const HWND tab : {combat_tab, roster_tab, q_tab, graph_tab}) InvalidateRect(tab, nullptr, FALSE);
		if (load) refresh();
	}

	void select_extra(UINT_PTR id)
	{
		if (rebuilding) return;
		if (id == SNAPSHOTS)
		{
			ListView_DeleteAllItems(roster_members);
			const int index = ListView_GetNextItem(snapshots, -1, LVNI_SELECTED);
			if (index < 0 || static_cast<std::size_t>(index) >= roster.size()) return;
			int row = 0;
			for (const auto &member : roster[index].members)
				add_row(roster_members, row++, {player_name(member.name, member.participant_id), wide(member.participant_id), member.entity_id.empty() ? L"—" : wide(member.entity_id)});
		}
		else if (id == Q_PLAYERS)
		{
			ListView_DeleteAllItems(q_events);
			const int index = ListView_GetNextItem(q_players, -1, LVNI_SELECTED);
			if (index < 0 || static_cast<std::size_t>(index) >= q_groups.size()) return;
			int row = 0;
			const auto label = [](std::uint64_t id) { return id ? std::to_wstring(id) : std::wstring(L"—"); };
			for (const auto offset : q_groups[index].events)
			{
				const auto &event = failures[offset];
				add_row(q_events, row++, {local_time(event.occurred_at), label(event.attack_skill_id), label(event.attack_entity_id), label(event.attack_cast_id)});
			}
		}
	}

	void finish_batch()
	{
		if (finish_pending || exporting) return;
		if (!SendMessageW(GetWindow(hwnd, GW_OWNER), HISTORY_FINISH_REQUEST, 0, 0))
		{
			set_status(L"Не удалось отправить запрос на завершение батча.");
			return;
		}
		finish_pending = true;
		EnableWindow(refresh_button, FALSE);
		set_status(L"Завершаем батч…");
	}

	void batch_finished(bool saved)
	{
		set_page(Page::Combats, false);
		refresh(true);
		if (!saved) set_status(L"Не удалось записать батч в базу. Подробности — в оверлее.");
		EnableWindow(refresh_button, TRUE);
	}

	void refresh(bool select_latest = false)
	{
		if (exporting) return;
		if (page != Page::Combats && !select_latest)
		{
			refresh_extra();
			return;
		}
		try
		{
			auto fresh = readHistory();
			std::sort(fresh.begin(), fresh.end(), [](const auto &a, const auto &b) {
				return a.combat.started_at != b.combat.started_at ? a.combat.started_at > b.combat.started_at : a.id > b.id;
			});
			for (auto &entry : fresh)
			{
				std::sort(entry.combat.participants.begin(), entry.combat.participants.end(), [](const auto &a, const auto &b) {
					const auto x = a.direct_damage + a.dot_damage;
					const auto y = b.direct_damage + b.dot_damage;
					return x != y ? x > y : a.participant_id < b.participant_id;
				});
			}
			const auto *old = selected();
			const auto keep = old && !select_latest ? old->id : 0;
			entries = std::move(fresh);
			set_status(entries.empty() ? L"Нет завершённых боёв. После боя нажмите F5." :
				L"Боёв в истории: " + std::to_wstring(entries.size()));
			rebuild(keep);
		} catch (const std::exception &error)
		{
			set_status(entries.empty() ? L"Не удалось прочитать историю." : L"Не удалось обновить историю. Показаны предыдущие данные.");
			show_error(hwnd, L"Не удалось прочитать историю боёв.", error);
		}
	}

	void on_selection()
	{
		if (rebuilding) return;
		const auto *entry = selected();
		EnableWindow(export_one, entry != nullptr);
		ListView_DeleteAllItems(players);
		if (!entry)
		{
			set_text(summary, L"Выберите бой в списке.");
			return;
		}
		const auto &combat = entry->combat;
		const auto total = totals(combat);
		set_text(summary, L"Бой №" + std::to_wstring(entry->id) + L" · " + local_time(combat.started_at) + L" — " + local_time(combat.ended_at) +
			L"\r\nУрон: " + compact_amount(total.damage()) + L"  (прямой: " + compact_amount(total.direct) + L", DoT: " + compact_amount(total.dot) + L")   |   DPS: " +
			compact_dps(total.damage(), combat.duration_ms) + L"   |   Лечение: " + compact_amount(total.healing) + L"\r\nУчастников: " +
			std::to_wstring(combat.participants.size()) + L"   |   " + reason_label(combat.end_reason));
		const std::size_t limit = (std::min)(combat.participants.size(), static_cast<std::size_t>(INT_MAX));
		for (std::size_t i = 0; i < limit; ++i)
		{
			const auto &player = combat.participants[i];
			const auto damage = player.direct_damage + player.dot_damage;
			const auto separator = player.participant_id.find(':');
			const bool anonymous = player.name.empty() || (separator != std::string::npos && player.name == "#" + player.participant_id.substr(separator + 1));
			add_row(players, static_cast<int>(i), {anonymous ? L"Ник не получен" : wide(player.name), wide(player.participant_id),
				compact_amount(player.direct_damage), compact_amount(player.dot_damage), compact_amount(damage), compact_dps(damage, player.active_ms),
				compact_amount(player.healing), duration(player.active_ms)});
		}
	}

	void export_csv(bool selected_only)
	{
		const auto *entry = selected_only ? selected() : nullptr;
		if (finish_pending || exporting || (selected_only && !entry) || entries.empty()) return;
		struct ExportGuard
		{
			bool &active;
			~ExportGuard() { active = false; }
		} guard{exporting};
		exporting = true;
		try
		{
			const auto destination = csv_destination(hwnd, selected_only ? L"combat.csv" : L"combat-history.csv", L"Выгрузить историю боёв");
			if (destination.empty()) return;
			check_export_path(destination);
			ExportFile file(destination);
			file.write("\xef\xbb\xbf" "row_type;combat_id;started_at_utc;ended_at_utc;duration_ms;end_reason;participant_id;name;active_ms;direct_damage;dot_damage;total_damage;healing;dps\r\n");
			const auto write_combat = [&](const HistoryEntry &item) {
				const auto total = totals(item.combat);
				file.write(csv_row(item, total));
				for (const auto &row : item.combat.participants) file.write(csv_row(item, total, &row));
			};
			if (entry) write_combat(*entry);
			else for (const auto &item : entries) write_combat(item);
			file.commit(destination);
			set_status(L"CSV сохранён: " + destination.wstring());
		} catch (const std::exception &error)
		{
			show_error(hwnd, L"Не удалось сохранить CSV.", error);
		}
	}

	void export_roster()
	{
		if (finish_pending || exporting || roster.empty()) return;
		struct Guard { bool &active; ~Guard() { active = false; } } guard{exporting};
		exporting = true;
		try
		{
			const auto destination = csv_destination(hwnd, L"party-roster.csv", L"Выгрузить журнал состава");
			if (destination.empty()) return;
			check_export_path(destination);
			ExportFile file(destination);
			file.write("\xef\xbb\xbf" "snapshot_id;recorded_at_utc;participant_id;name;entity_id\r\n");
			for (const auto &snapshot : roster)
			{
				std::string prefix;
				add_csv_cell(prefix, std::to_string(snapshot.id));
				add_csv_cell(prefix, utc_text(snapshot.recorded_at));
				const auto write_member = [&](std::string_view id, std::string_view name, std::string_view entity) {
					auto line = prefix;
					add_csv_cell(line, id, true);
					add_csv_cell(line, name, true);
					add_csv_cell(line, entity, true);
					file.write(line + "\r\n");
				};
				if (snapshot.members.empty()) write_member({}, {}, {});
				for (const auto &member : snapshot.members) write_member(member.participant_id, member.name, member.entity_id);
			}
			file.commit(destination);
			set_status(L"CSV состава сохранён: " + destination.wstring());
		} catch (const std::exception &error)
		{
			show_error(hwnd, L"Не удалось сохранить CSV состава.", error);
		}
	}

	LRESULT static_color(HDC dc, HWND control) const
	{
		if (contrast || !page_brush) return 0;
		SetTextColor(dc, control == status ? (dark ? DARK_MUTED : MUTED) : (dark ? DARK_INK : INK));
		SetBkColor(dc, dark ? DARK_PAGE : PAGE);
		return reinterpret_cast<LRESULT>(page_brush);
	}

	bool draw_button(const DRAWITEMSTRUCT &item) const
	{
		if (item.CtlType != ODT_BUTTON) return false;
		const bool disabled = (item.itemState & ODS_DISABLED) != 0;
		const bool pressed = (item.itemState & ODS_SELECTED) != 0;
		const bool focused = (item.itemState & ODS_FOCUS) != 0;
		const bool accent = !disabled && (item.CtlID == EXPORT_ALL || item.CtlID == EXPORT_ROSTER ||
			item.CtlID == TAB_COMBATS + static_cast<UINT>(page));
		DWORD_PTR hot = 0;
		GetWindowSubclass(item.hwndItem, button_hover, 2, &hot);
		const bool hovered = hot != 0 && !disabled;
		const COLORREF face = contrast ? GetSysColor(pressed ? COLOR_HIGHLIGHT : COLOR_BTNFACE) :
			dark ? (disabled ? RGB(40, 40, 40) : accent ? (pressed ? RGB(71, 151, 210) : hovered ? RGB(115, 199, 255) : RGB(96, 182, 244)) :
				pressed ? RGB(47, 47, 47) : hovered ? RGB(65, 65, 65) : RGB(53, 53, 53)) :
			disabled ? RGB(237, 240, 244) : accent ? (pressed ? RGB(0, 68, 133) : hovered ? RGB(0, 84, 162) : RGB(0, 96, 182)) :
			pressed ? RGB(225, 233, 244) : hovered ? RGB(242, 247, 254) : RGB(255, 255, 255);
		const COLORREF edge = contrast ? GetSysColor(COLOR_WINDOWTEXT) :
			dark ? (accent ? face : disabled ? RGB(64, 64, 64) : hovered || pressed ? RGB(133, 133, 133) : RGB(104, 104, 104)) :
			accent ? RGB(0, 76, 148) : disabled ? RGB(208, 215, 225) : hovered || pressed ? RGB(106, 146, 193) : RGB(170, 183, 200);
		const COLORREF text = contrast ? GetSysColor(disabled ? COLOR_GRAYTEXT : pressed ? COLOR_HIGHLIGHTTEXT : COLOR_BTNTEXT) :
			dark ? (accent ? RGB(13, 30, 43) : disabled ? RGB(152, 152, 152) : DARK_INK) :
			accent ? RGB(255, 255, 255) : disabled ? RGB(99, 112, 130) : INK;

		const HDC dc = item.hDC;
		const int saved = SaveDC(dc);
		if (!saved) return false;
		FillRect(dc, &item.rcItem, contrast || !page_brush ? GetSysColorBrush(COLOR_BTNFACE) : page_brush);
		SelectObject(dc, GetStockObject(DC_BRUSH));
		SelectObject(dc, GetStockObject(DC_PEN));
		RECT box = item.rcItem;
		box.bottom -= scale(2);
		const int radius = scale(9);
		if (!contrast && !disabled && !pressed)
		{
			SetDCBrushColor(dc, dark ? RGB(22, 22, 22) : RGB(213, 221, 232));
			SetDCPenColor(dc, dark ? RGB(22, 22, 22) : RGB(213, 221, 232));
			RoundRect(dc, box.left, box.top + scale(2), box.right, item.rcItem.bottom, radius, radius);
		}
		if (pressed && !contrast) OffsetRect(&box, 0, scale(1));
		SetDCBrushColor(dc, face);
		SetDCPenColor(dc, edge);
		RoundRect(dc, box.left, box.top, box.right, box.bottom, radius, radius);
		if (body_font) SelectObject(dc, body_font);
		SetBkMode(dc, TRANSPARENT);
		SetTextColor(dc, text);
		wchar_t caption[128]{};
		GetWindowTextW(item.hwndItem, caption, static_cast<int>(std::size(caption)));
		DrawTextW(dc, caption, -1, &box, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
		if (focused && !(item.itemState & ODS_NOFOCUSRECT))
		{
			InflateRect(&box, -scale(4), -scale(4));
			DrawFocusRect(dc, &box);
		}
		RestoreDC(dc, saved);
		return true;
	}

	bool draw_graph(const DRAWITEMSTRUCT &item) const
	{
		if (item.CtlID != GRAPH_PLOT) return false;
		const HDC dc = item.hDC;
		const int saved = SaveDC(dc);
		if (!saved) return false;
		const auto frame = item.rcItem;
		const auto area = graph_area(frame);
		const auto paper = dark ? DARK_TABLE : GetSysColor(COLOR_WINDOW);
		const auto ink = dark ? DARK_INK : GetSysColor(COLOR_WINDOWTEXT);
		const auto grid = contrast ? ink : dark ? RGB(83, 83, 83) : RGB(215, 223, 233);
		SelectObject(dc, GetStockObject(DC_BRUSH));
		SelectObject(dc, GetStockObject(DC_PEN));
		SetDCBrushColor(dc, paper);
		FillRect(dc, &frame, reinterpret_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
		if (body_font) SelectObject(dc, body_font);
		SetBkMode(dc, TRANSPARENT);
		SetTextColor(dc, ink);
		if (graph_series.empty() || area.right <= area.left || area.bottom <= area.top)
		{
			auto box = frame;
			DrawTextW(dc, graph_empty_message.c_str(), -1, &box, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
		} else
		{
			const double peak = graph_peak();
			SetDCPenColor(dc, grid);
			const int divisions = graph_metric_index == 3 && peak < 4.0 ? static_cast<int>(peak) : 4;
			for (int tick = 0; tick <= divisions; ++tick)
			{
				const auto y = area.bottom - (area.bottom - area.top) * tick / divisions;
				MoveToEx(dc, area.left, y, nullptr);
				LineTo(dc, area.right + 1, y);
				const auto value = peak * tick / divisions;
				const auto label = compact_amount(value, graph_metric_index != 3 && value < 10 && value != static_cast<int>(value));
				RECT box{frame.left, y - scale(9), area.left - scale(7), y + scale(10)};
				DrawTextW(dc, label.c_str(), -1, &box, DT_RIGHT | DT_SINGLELINE);
			}
			const int time_ticks = graph_duration_ms == 0 ? 1 : graph_duration_ms < 400 ? 2 : 5;
			const int time_decimals = graph_duration_ms == 0 || graph_duration_ms >= 4000 ? 0 : graph_duration_ms >= 100 ? 1 : 3;
			for (int tick = 0; tick < time_ticks; ++tick)
			{
				const auto ms = time_ticks > 1 ? graph_duration_ms / (time_ticks - 1) * tick + graph_duration_ms % (time_ticks - 1) * tick / (time_ticks - 1) : 0;
				const auto x = graph_x(area, ms);
				SetDCPenColor(dc, grid);
				MoveToEx(dc, x, area.top, nullptr);
				LineTo(dc, x, area.bottom + scale(4));
				RECT box{x - scale(34), area.bottom + scale(6), x + scale(34), area.bottom + scale(25)};
				if (tick == time_ticks - 1 && time_ticks > 1) { box.left = x - scale(68); box.right = x; }
				const auto label = elapsed_label(ms, time_decimals);
				DrawTextW(dc, label.c_str(), -1, &box, DT_SINGLELINE | ((tick == time_ticks - 1 && time_ticks > 1) ? DT_RIGHT : DT_CENTER));
			}
			RECT axis{area.left, area.bottom + scale(23), area.right, frame.bottom};
			DrawTextW(dc, L"Время с начала боя", -1, &axis, DT_CENTER | DT_SINGLELINE);
			const auto selected = hover_point.first >= 0 ? hover_point : pinned_point;
			const int marked = selected.first >= 0 ? selected.first : ListView_GetNextItem(graph_legend, -1, LVNI_SELECTED);
			const auto draw_line = [&](std::size_t s) {
				const auto &series = graph_series[s];
				const auto color = contrast ? ink : graph_color(series.color_index, dark);
				SetDCPenColor(dc, color);
				SetDCBrushColor(dc, color);
				for (std::size_t i = 0; i < series.points.size(); ++i)
				{
					const auto &point = series.points[i];
					const auto xy = point_position(area, point, peak);
					if (i)
					{
						const auto &before = series.points[i - 1];
						if (graph_metric_index == 1 && before.value > 0)
						{
							// Average DPS decreases between recorded additions: no damage occurred between buckets.
							const auto total = before.value * (std::max)(std::int64_t{1000}, before.elapsed_ms);
							const auto dx = xy.x - graph_x(area, before.elapsed_ms);
							const int steps = (std::max)(1, static_cast<int>(dx) / 5);
							for (int j = 1; j <= steps; ++j)
							{
								const auto span = point.elapsed_ms - before.elapsed_ms;
								const auto when = before.elapsed_ms + span / steps * j + span % steps * j / steps;
								const auto next = point_position(area, {when, total / (std::max)(std::int64_t{1000}, when)}, peak);
								LineTo(dc, next.x, next.y);
							}
						} else LineTo(dc, xy.x, point_position(area, before, peak).y);
						LineTo(dc, xy.x, xy.y);
					} else MoveToEx(dc, xy.x, xy.y, nullptr);
					const bool active = selected == GraphHit{static_cast<int>(s), static_cast<int>(i)};
					const int radius = active ? scale(6) : (series.points.size() <= 50 ? scale(3) : scale(2));
					Ellipse(dc, xy.x - radius, xy.y - radius, xy.x + radius + 1, xy.y + radius + 1);
					if (active || (i == series.points.size() - 1 && (marked == static_cast<int>(s) || contrast)))
					{
						RECT marker{xy.x + scale(5), xy.y - scale(16), xy.x + scale(42), xy.y};
						SetTextColor(dc, color);
						DrawTextW(dc, std::to_wstring(s + 1).c_str(), -1, &marker, DT_SINGLELINE);
					}
				}
			};
			for (std::size_t s = 0; s < graph_series.size(); ++s)
				if (static_cast<int>(s) != marked) draw_line(s);
			if (marked >= 0 && static_cast<std::size_t>(marked) < graph_series.size()) draw_line(marked);
		}
		RestoreDC(dc, saved);
		return true;
	}

	LRESULT draw_legend(NMLVCUSTOMDRAW &draw) const
	{
		if (draw.nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
		if (draw.nmcd.dwDrawStage == CDDS_ITEMPREPAINT && draw.nmcd.dwItemSpec < graph_series.size() && !contrast)
			draw.clrText = graph_color(graph_series[draw.nmcd.dwItemSpec].color_index, dark);
		return CDRF_DODEFAULT;
	}

	void pointer(UINT message, LPARAM coordinates)
	{
		GraphHit point{-1, -1};
		if (message != WM_MOUSELEAVE && !graph_series.empty())
		{
			RECT frame{};
			GetClientRect(graph_plot, &frame);
			const auto area = graph_area(frame);
			const POINT xy{GET_X_LPARAM(coordinates), GET_Y_LPARAM(coordinates)};
			const int radius = scale(14);
			const auto preferred = ListView_GetNextItem(graph_legend, -1, LVNI_SELECTED);
			RECT hitbox = area;
			InflateRect(&hitbox, radius, radius);
			if (area.right > area.left && area.bottom > area.top && PtInRect(&hitbox, xy))
			{
				const auto peak = graph_peak();
				int best = radius * radius + 1;
				for (std::size_t s = 0; s < graph_series.size(); ++s)
				{
					const auto &line = graph_series[s];
					const auto first = std::lower_bound(line.points.begin(), line.points.end(), xy.x - radius,
						[&](const auto &p, int x) { return graph_x(area, p.elapsed_ms) < x; });
					for (auto it = first; it != line.points.end(); ++it)
					{
						const auto p = point_position(area, *it, peak);
						const auto dx = p.x - xy.x, dy = p.y - xy.y;
						if (dx > radius) break;
						if (dy < -radius || dy > radius) continue;
						const auto distance = dx * dx + dy * dy;
						if (distance < best || (distance == best && static_cast<int>(s) == preferred))
						{
							best = distance;
							point = {static_cast<int>(s), static_cast<int>(it - line.points.begin())};
						}
					}
				}
			}
		}
		if (message == WM_LBUTTONDOWN) pinned_point = point;
		if (hover_point != point || message == WM_LBUTTONDOWN)
		{
			hover_point = point;
			update_graph_detail();
			InvalidateRect(graph_plot, nullptr, FALSE);
		}
	}

	void graph_changed(int control)
	{
		if (page != Page::Graph) return;
		try
		{
			if (control == GRAPH_COMBAT) select_graph_combat();
			else build_graph();
		} catch (const std::exception &error)
		{
			graph_events.clear();
			build_graph();
			graph_empty_message = L"Не удалось загрузить данные по времени.";
			set_status(graph_empty_message);
			show_error(hwnd, L"Не удалось прочитать данные боя.", error);
		}
	}

	void highlight_legend()
	{
		hover_point = pinned_point = {-1, -1};
		update_graph_detail();
		InvalidateRect(graph_plot, nullptr, FALSE);
	}

	void focus_main() const
	{
		SetFocus(page == Page::Combats ? combats : page == Page::Roster ? snapshots : page == Page::Q ? q_players : graph_combat);
	}
	int scale(int value) const
	{
		const auto dpi = GetDpiForWindow(hwnd);
		return MulDiv(value, dpi ? static_cast<int>(dpi) : 96, 96);
	}

private:
	HWND hwnd;
	HFONT body_font = nullptr, heading_font = nullptr;
	HBRUSH page_brush = nullptr;
	HWND refresh_button = nullptr, export_one = nullptr, export_all = nullptr;
	HWND combat_label = nullptr, combats = nullptr, summary = nullptr, players = nullptr, status = nullptr;
	HWND combat_tab = nullptr, roster_tab = nullptr, q_tab = nullptr, graph_tab = nullptr;
	HWND reload_button = nullptr, roster_export = nullptr, snapshots = nullptr, roster_members = nullptr;
	HWND q_players = nullptr, q_events = nullptr;
	HWND graph_combat = nullptr, graph_player = nullptr, graph_metric = nullptr, graph_plot = nullptr, graph_detail = nullptr;
	Page page = Page::Combats;
	struct QGroup { std::string id, name; std::vector<std::size_t> events; };
	std::vector<HistoryEntry> entries, graph_entries;
	std::vector<HistoryRosterSnapshot> roster;
	std::vector<HistoryQFailure> failures;
	std::vector<QGroup> q_groups;
	std::vector<std::string> graph_ids;
	std::vector<std::wstring> graph_names;
	HWND graph_legend = nullptr;
	std::vector<GraphSeries> graph_series;
	std::vector<HistoryTimelineEvent> graph_events;
	std::int64_t graph_combat_id = 0, graph_duration_ms = 0;
	std::wstring graph_empty_message;
	int graph_metric_index = 0;
	using GraphHit = std::pair<int, int>;
	GraphHit hover_point{-1, -1}, pinned_point{-1, -1};
	bool rebuilding = false;
	bool exporting = false;
	bool dark = false;
	bool contrast = false;

	static void move(HWND control, int x, int y, int w, int h)
	{
		if (control) MoveWindow(control, x, y, (std::max)(0, w), (std::max)(0, h), TRUE);
	}

	HWND child(const wchar_t *class_name, const wchar_t *title, DWORD style, int id = 0, DWORD ex = 0)
	{
		const auto handle = CreateWindowExW(ex, class_name, title, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, hwnd,
			id ? reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)) : nullptr, GetModuleHandleW(nullptr), nullptr);
		if (!handle) io_error("Создание элемента окна", GetLastError());
		SendMessageW(handle, WM_SETFONT, body_font ? reinterpret_cast<WPARAM>(body_font) : reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), FALSE);
		if (style & WS_TABSTOP) SetWindowSubclass(handle, history_keys, 1, reinterpret_cast<DWORD_PTR>(hwnd));
		return handle;
	}

	static void combo_add(HWND control, const wchar_t *label)
	{
		SendMessageW(control, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
	}

	HWND combo(int id, const wchar_t *label)
	{
		return child(L"COMBOBOX", label, CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, id);
	}

	HWND button(const wchar_t *title, int id)
	{
		const auto handle = child(L"BUTTON", title, BS_OWNERDRAW | WS_TABSTOP, id);
		SetWindowSubclass(handle, button_hover, 2, 0);
		return handle;
	}

	template<std::size_t N>
	HWND table(int id, const Column (&columns)[N])
	{
		const auto list = child(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_TABSTOP | WS_BORDER, id);
		SendMessageW(list, CCM_SETUNICODEFORMAT, TRUE, 0);
		ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
		for (std::size_t i = 0; i < N; ++i)
		{
			LVCOLUMNW column{};
			column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
			column.pszText = const_cast<wchar_t *>(columns[i].title);
			column.cx = scale(columns[i].width);
			column.fmt = columns[i].alignment;
			SendMessageW(list, LVM_INSERTCOLUMNW, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(&column));
		}
		return list;
	}

	static void add_row(HWND list, int index, std::initializer_list<std::wstring> cells)
	{
		LVITEMW item{};
		item.mask = LVIF_TEXT;
		item.iItem = index;
		item.pszText = const_cast<wchar_t *>(cells.begin()->c_str());
		const auto inserted = static_cast<int>(SendMessageW(list, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&item)));
		if (inserted < 0) return;
		for (auto it = cells.begin() + 1; it != cells.end(); ++it)
		{
			item.iSubItem = static_cast<int>(it - cells.begin());
			item.pszText = const_cast<wchar_t *>(it->c_str());
			SendMessageW(list, LVM_SETITEMTEXTW, static_cast<WPARAM>(inserted), reinterpret_cast<LPARAM>(&item));
		}
	}

	const HistoryEntry *selected() const
	{
		const int index = ListView_GetNextItem(combats, -1, LVNI_SELECTED);
		return index >= 0 && static_cast<std::size_t>(index) < entries.size() ? &entries[static_cast<std::size_t>(index)] : nullptr;
	}

	void refresh_extra()
	{
		try
		{
			if (page == Page::Roster)
			{
				const int previous = ListView_GetNextItem(snapshots, -1, LVNI_SELECTED);
				const auto keep = previous >= 0 && static_cast<std::size_t>(previous) < roster.size() ? roster[previous].id : 0;
				roster = readRosterHistory();
				std::sort(roster.begin(), roster.end(), [](const auto &a, const auto &b) {
					return a.recorded_at != b.recorded_at ? a.recorded_at > b.recorded_at : a.id > b.id;
				});
				rebuilding = true;
				ListView_DeleteAllItems(snapshots);
				int select = 0;
				for (std::size_t i = 0; i < roster.size() && i < INT_MAX; ++i)
				{
					const auto &snapshot = roster[i];
					add_row(snapshots, static_cast<int>(i), {std::to_wstring(snapshot.id), local_time(snapshot.recorded_at), amount(snapshot.members.size())});
					if (snapshot.id == keep) select = static_cast<int>(i);
				}
				select_row(snapshots, select);
				rebuilding = false;
				select_extra(SNAPSHOTS);
				EnableWindow(roster_export, !roster.empty());
				set_status(roster.empty() ? L"Пока нет сохранённых снимков состава." : L"Снимков состава: " + amount(roster.size()));
			} else if (page == Page::Q)
			{
				const int previous = ListView_GetNextItem(q_players, -1, LVNI_SELECTED);
				const auto keep = previous >= 0 && static_cast<std::size_t>(previous) < q_groups.size() ? q_groups[previous].id : std::string{};
				load_failures();
				std::map<std::string, QGroup> grouped;
				for (std::size_t i = 0; i < failures.size(); ++i)
				{
					const auto &event = failures[i];
					const auto key = event.participant_id.empty() ? "?" + std::to_string(i) : event.participant_id;
					auto &group = grouped[key];
					group.id = key;
					if (group.name.empty() && player_name(event.name, event.participant_id) != L"Ник не получен") group.name = event.name;
					group.events.push_back(i);
				}
				q_groups.clear();
				for (auto &[key, group] : grouped) q_groups.push_back(std::move(group));
				std::sort(q_groups.begin(), q_groups.end(), [this](const auto &a, const auto &b) {
					if (a.events.size() != b.events.size()) return a.events.size() > b.events.size();
					const auto first = failures[a.events.front()].occurred_at;
					const auto second = failures[b.events.front()].occurred_at;
					return first != second ? first > second : a.id < b.id;
				});
				rebuilding = true;
				ListView_DeleteAllItems(q_players);
				int select = 0;
				for (std::size_t i = 0; i < q_groups.size() && i < INT_MAX; ++i)
				{
					const auto &group = q_groups[i];
					const auto &latest = failures[group.events.front()];
					add_row(q_players, static_cast<int>(i), {player_name(group.name, latest.participant_id), amount(group.events.size()),
						local_time(latest.occurred_at), wide(latest.participant_id)});
					if (group.id == keep) select = static_cast<int>(i);
				}
				select_row(q_players, select);
				rebuilding = false;
				select_extra(Q_PLAYERS);
				set_status(failures.empty() ? L"Пока нет записей о неудачных Q." : L"Неудачных Q: " + amount(failures.size()) + L" · игроков: " + amount(q_groups.size()));
			} else
			{
				graph_entries = readHistory();
				populate_graph_combats();
				select_graph_combat();
			}
		} catch (const std::exception &error)
		{
			rebuilding = false;
			set_status(L"Не удалось обновить журнал.");
			show_error(hwnd, L"Не удалось обновить журнал.", error);
		}
	}

	static int combo_selection(HWND control) { return static_cast<int>(SendMessageW(control, CB_GETCURSEL, 0, 0)); }

	void populate_graph_combats()
	{
		SendMessageW(graph_combat, CB_RESETCONTENT, 0, 0);
		int select = 0;
		for (std::size_t i = 0; i < graph_entries.size(); ++i)
		{
			const auto &entry = graph_entries[i];
			const auto label = L"Бой №" + std::to_wstring(entry.id) + L" · " + local_time(entry.combat.started_at) + L" · " +
				elapsed_label((std::max)(std::int64_t{0}, entry.combat.duration_ms), 1);
			const auto row = SendMessageW(graph_combat, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
			if (row < 0) break;
			if (entry.id == graph_combat_id) select = static_cast<int>(row);
		}
		SendMessageW(graph_combat, CB_SETCURSEL, select, 0);
		EnableWindow(graph_combat, !graph_entries.empty());
	}

	void select_graph_combat()
	{
		const auto index = combo_selection(graph_combat);
		const auto *entry = index >= 0 && static_cast<std::size_t>(index) < graph_entries.size() ? &graph_entries[index] : nullptr;
		const bool changed_fight = graph_combat_id != (entry ? entry->id : 0);
		const auto current = combo_selection(graph_player);
		const auto keep = !changed_fight && current > 0 && static_cast<std::size_t>(current - 1) < graph_ids.size() ? graph_ids[current - 1] : std::string{};
		graph_combat_id = entry ? entry->id : 0;
		graph_duration_ms = entry ? (std::max)(std::int64_t{0}, entry->combat.duration_ms) : 0;
		graph_events = entry ? readCombatTimeline(entry->id) : std::vector<HistoryTimelineEvent>{};
		std::stable_sort(graph_events.begin(), graph_events.end(), [](const auto &a, const auto &b) { return a.elapsed_ms < b.elapsed_ms; });
		std::map<std::string, std::wstring> known;
		if (entry)
			for (const auto &player : entry->combat.participants)
				if (!player.participant_id.empty()) known.try_emplace(player.participant_id, player_name(player.name, player.participant_id));
		for (const auto &event : graph_events)
		{
			if (event.participant_id.empty() || event.elapsed_ms < 0) continue;
			known.try_emplace(event.participant_id, player_name({}, event.participant_id));
			graph_duration_ms = (std::max)(graph_duration_ms, event.elapsed_ms);
		}
		SendMessageW(graph_player, CB_RESETCONTENT, 0, 0);
		combo_add(graph_player, L"Все участники");
		graph_ids.clear();
		graph_names.clear();
		int select = 0;
		std::vector<std::pair<std::wstring, std::string>> alphabetical;
		for (const auto &[id, name] : known) alphabetical.emplace_back(name, id);
		std::sort(alphabetical.begin(), alphabetical.end());
		for (const auto &[name, id] : alphabetical)
		{
			const auto label = name + L" · " + wide(id);
			const auto item = SendMessageW(graph_player, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
			if (item < 0) break;
			graph_ids.push_back(id);
			graph_names.push_back(name);
			if (id == keep) select = static_cast<int>(item);
		}
		SendMessageW(graph_player, CB_SETCURSEL, select, 0);
		EnableWindow(graph_player, !graph_events.empty() && !graph_ids.empty());
		EnableWindow(graph_metric, !graph_events.empty());
		build_graph();
	}

	void build_graph()
	{
		const int participant = combo_selection(graph_player);
		const auto metric = std::clamp(combo_selection(graph_metric), 0, static_cast<int>(std::size(METRICS)) - 1);
		graph_metric_index = metric;
		graph_series.clear();
		hover_point = pinned_point = {-1, -1};
		const auto previous_legend = ListView_GetNextItem(graph_legend, -1, LVNI_SELECTED);
		ListView_DeleteAllItems(graph_legend);
		if (graph_events.empty())
		{
			graph_empty_message = graph_combat_id ? L"У этого боя нет данных по времени. Завершите новый бой, чтобы увидеть график." : L"Нет завершённых боёв.";
			set_status(graph_combat_id ? L"Итоги боя доступны на вкладке «Бои»." : L"Выберите завершённый бой на вкладке «Бои».");
		} else
		{
			std::map<std::string, std::size_t> indices;
			std::vector<std::uint64_t> totals;
			for (std::size_t i = 0; i < graph_ids.size(); ++i)
			{
				if (participant > 0 && static_cast<std::size_t>(participant - 1) != i) continue;
				indices.emplace(graph_ids[i], graph_series.size());
				graph_series.push_back({graph_names[i], graph_ids[i], i, {{0, 0}}});
				totals.push_back(0);
			}
			const auto value_at = [metric](std::uint64_t count, std::int64_t ms) {
				const auto value = static_cast<double>(count);
				return metric == 1 ? value * 1000.0 / (std::max)(std::int64_t{1000}, ms) : value;
			};
			for (const auto &event : graph_events)
			{
				const auto index = indices.find(event.participant_id);
				if (event.elapsed_ms < 0 || index == indices.end()) continue;
				const auto delta = metric == 2 ? event.healing : metric == 3 ? event.q_failures : event.damage;
				if (!delta) continue;
				auto &count = totals[index->second];
				count += (std::min)(delta, (std::numeric_limits<std::uint64_t>::max)() - count);
				auto &line = graph_series[index->second].points;
				const auto value = value_at(count, event.elapsed_ms);
				if (line.back().elapsed_ms == event.elapsed_ms) line.back().value = value;
				else line.push_back({event.elapsed_ms, value});
			}
			std::map<std::wstring, unsigned> repeats;
			for (const auto &series : graph_series) ++repeats[series.name];
			for (std::size_t i = 0; i < graph_series.size(); ++i)
			{
				auto &series = graph_series[i];
				if (series.points.back().elapsed_ms < graph_duration_ms)
					series.points.push_back({graph_duration_ms, value_at(totals[i], graph_duration_ms)});
				const auto label = std::to_wstring(i + 1) + L"  ■  " + series.name +
					(repeats[series.name] > 1 || series.name == L"Ник не получен" ? L" · " + wide(series.id) : L"");
				add_row(graph_legend, static_cast<int>(i), {label});
			}
			if (previous_legend >= 0 && static_cast<std::size_t>(previous_legend) < graph_series.size())
				ListView_SetItemState(graph_legend, previous_legend, LVIS_SELECTED, LVIS_SELECTED);
			graph_empty_message = L"Нет данных для выбранного фильтра.";
			set_status(L"Бой №" + std::to_wstring(graph_combat_id) + L" · " + METRICS[metric] + L" · игроков: " + amount(graph_series.size()));
		}
		update_graph_detail();
		InvalidateRect(graph_plot, nullptr, FALSE);
	}

	void update_graph_detail()
	{
		const auto [series, index] = hover_point.first >= 0 ? hover_point : pinned_point;
		if (series < 0)
			set_text(graph_detail, graph_series.empty() ? L"" : L"Наведите на точку, чтобы увидеть значение. Щёлкните, чтобы закрепить.");
		else
		{
			const auto &line = graph_series[series];
			const auto &point = line.points[index];
			set_text(graph_detail, std::to_wstring(series + 1) + L". " + line.name + L"  ·  " + elapsed_label(point.elapsed_ms, 3) + L"  ·  " + compact_amount(point.value, graph_metric_index == 1));
		}
	}

	RECT graph_area(RECT frame) const
	{
		return {frame.left + scale(86), frame.top + scale(18), frame.right - scale(26), frame.bottom - scale(41)};
	}

	double graph_peak() const
	{
		double peak = 1;
		for (const auto &series : graph_series)
			for (const auto &point : series.points) peak = (std::max)(peak, point.value);
		return peak;
	}

	int graph_x(RECT area, std::int64_t elapsed_ms) const
	{
		const auto ratio = graph_duration_ms > 0 ? static_cast<double>(elapsed_ms) / graph_duration_ms : 0.0;
		return area.left + static_cast<int>((area.right - area.left) * ratio);
	}

	POINT point_position(RECT area, const GraphPoint &point, double peak) const
	{
		return {graph_x(area, point.elapsed_ms), area.bottom - static_cast<int>((area.bottom - area.top) * point.value / peak)};
	}

	void load_failures()
	{
		failures = readQFailures();
		std::stable_sort(failures.begin(), failures.end(), [](const auto &a, const auto &b) { return a.occurred_at > b.occurred_at; });
	}

	static void select_row(HWND list, int index)
	{
		if (!ListView_GetItemCount(list)) return;
		ListView_SetItemState(list, index, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
		ListView_EnsureVisible(list, index, FALSE);
	}

	void set_status(const std::wstring &text) { set_text(status, text); }

	void rebuild(std::int64_t keep)
	{
		rebuilding = true;
		ListView_DeleteAllItems(combats);
		EnableWindow(export_all, !entries.empty());
		const std::size_t limit = (std::min)(entries.size(), static_cast<std::size_t>(INT_MAX));
		int select = 0;
		for (std::size_t i = 0; i < limit; ++i)
		{
			const auto &entry = entries[i];
			const auto &combat = entry.combat;
			const auto total = totals(combat);
			add_row(combats, static_cast<int>(i), {std::to_wstring(entry.id), local_time(combat.started_at), duration(combat.duration_ms),
				compact_amount(total.damage()), compact_dps(total.damage(), combat.duration_ms), reason_label(combat.end_reason)});
			if (entry.id == keep) select = static_cast<int>(i);
		}
		if (limit)
		{
			ListView_SetItemState(combats, select, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
			ListView_EnsureVisible(combats, select, FALSE);
		}
		rebuilding = false;
		on_selection();
	}
};

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
	using State = std::shared_ptr<Window>;
	auto *slot = reinterpret_cast<State *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
	const State window = slot ? *slot : State{};
	try
	{
		switch (message)
		{
		case WM_NCCREATE:
			SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(new State(std::make_shared<Window>(hwnd))));
			return TRUE;
		case WM_CREATE:
			window->initialize();
			return 0;
		case WM_SIZE:
			if (window) window->layout();
			return 0;
		case WM_GETMINMAXINFO:
			if (window)
			{
				auto &size = reinterpret_cast<MINMAXINFO *>(lparam)->ptMinTrackSize;
				size.x = window->scale(560);
				size.y = window->scale(460);
				return 0;
			}
			break;
		case WM_ERASEBKGND:
			if (window)
			{
				const auto dc = reinterpret_cast<HDC>(wparam);
				const auto brush = reinterpret_cast<HBRUSH>(window->static_color(dc, nullptr));
				if (brush)
				{
					RECT client{};
					GetClientRect(hwnd, &client);
					FillRect(dc, &client, brush);
					return TRUE;
				}
			}
			break;
		case WM_CTLCOLORSTATIC:
			if (window)
			{
				if (const auto brush = window->static_color(reinterpret_cast<HDC>(wparam), reinterpret_cast<HWND>(lparam))) return brush;
			}
			break;
		case WM_DRAWITEM:
			if (window && lparam)
			{
				const auto &item = *reinterpret_cast<const DRAWITEMSTRUCT *>(lparam);
				if (window->draw_graph(item) || window->draw_button(item)) return TRUE;
			}
			break;
		case WM_SYSCOLORCHANGE:
		case WM_SETTINGCHANGE:
		case WM_THEMECHANGED:
			if (window) window->apply_theme();
			break;
		case WM_SETFOCUS:
			if (window) window->focus_main();
			return 0;
		case WM_NOTIFY:
			if (window)
			{
				const auto *notify = reinterpret_cast<const NMHDR *>(lparam);
				if (notify && notify->idFrom == GRAPH_LEGEND && notify->code == NM_CUSTOMDRAW)
					return window->draw_legend(*reinterpret_cast<NMLVCUSTOMDRAW *>(lparam));
				if (notify && notify->code == LVN_ITEMCHANGED &&
					(notify->idFrom == COMBATS || notify->idFrom == SNAPSHOTS || notify->idFrom == Q_PLAYERS || notify->idFrom == GRAPH_LEGEND))
				{
					const auto *item = reinterpret_cast<const NMLISTVIEW *>(lparam);
					if ((item->uChanged & LVIF_STATE) && ((item->uOldState ^ item->uNewState) & LVIS_SELECTED))
					{
						if (notify->idFrom == COMBATS) window->on_selection();
						else if (notify->idFrom == GRAPH_LEGEND) window->highlight_legend();
						else window->select_extra(notify->idFrom);
					}
				}
			}
			break;
		case RELOAD_HISTORY:
			if (window && !finish_pending) window->refresh();
			return 0;
		case BATCH_FINISHED:
			if (window) window->batch_finished(wparam != 0);
			return 0;
		case GRAPH_POINTER:
			if (window) window->pointer(static_cast<UINT>(wparam), lparam);
			return 0;
		case WM_COMMAND:
			if (window)
			{
				switch (LOWORD(wparam))
				{
				case REFRESH: window->finish_batch(); return 0;
				case EXPORT_ONE: window->export_csv(true); return 0;
				case EXPORT_ALL: window->export_csv(false); return 0;
				case TAB_COMBATS: window->set_page(Page::Combats); return 0;
				case TAB_ROSTER: window->set_page(Page::Roster); return 0;
				case TAB_Q: window->set_page(Page::Q); return 0;
				case TAB_GRAPH: window->set_page(Page::Graph); return 0;
				case RELOAD: window->refresh(); return 0;
				case EXPORT_ROSTER: window->export_roster(); return 0;
				case GRAPH_PLAYER:
				case GRAPH_METRIC:
				case GRAPH_COMBAT:
					if (HIWORD(wparam) == CBN_SELCHANGE) window->graph_changed(LOWORD(wparam));
					return 0;
				}
			}
			break;
		case WM_NCDESTROY:
			if (history_window == hwnd) history_window = nullptr;
			SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
			delete slot;
			break;
		}
	} catch (const std::exception &error)
	{
		show_error(hwnd, L"Ошибка окна истории боёв.", error);
		if (message == WM_CREATE) return -1;
		return 0;
	}
	return DefWindowProcW(hwnd, message, wparam, lparam);
}
}

void historyBatchFinished(bool saved)
{
	finish_pending = false;
	if (history_window) SendMessageW(history_window, BATCH_FINISHED, saved, 0);
}

void openHistoryWindow(HWND owner)
{
	if (history_window && IsWindow(history_window))
	{
		ShowWindow(history_window, IsIconic(history_window) ? SW_RESTORE : SW_SHOW);
		SetForegroundWindow(history_window);
		SendMessageW(history_window, RELOAD_HISTORY, 0, 0);
		return;
	}

	try
	{
		const INITCOMMONCONTROLSEX controls{sizeof(INITCOMMONCONTROLSEX), ICC_LISTVIEW_CLASSES};
		if (!InitCommonControlsEx(&controls)) io_error("Инициализация таблицы", GetLastError());
		const auto instance = GetModuleHandleW(nullptr);
		WNDCLASSW wc{};
		wc.lpfnWndProc = window_proc;
		wc.hInstance = instance;
		wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); // IDC_ARROW even without UNICODE
		wc.hbrBackground = reinterpret_cast<HBRUSH>(static_cast<INT_PTR>(COLOR_BTNFACE + 1));
		wc.lpszClassName = WINDOW_CLASS;
		if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) io_error("Регистрация окна", GetLastError());
		history_window = CreateWindowExW(0, WINDOW_CLASS, L"История боёв — TL DPS Overlay", WS_OVERLAPPEDWINDOW,
			CW_USEDEFAULT, CW_USEDEFAULT, 980, 690, owner, nullptr, instance, nullptr);
		if (!history_window) io_error("Создание окна истории", GetLastError());
		ShowWindow(history_window, SW_SHOWNORMAL);
		SetForegroundWindow(history_window);
		SendMessageW(history_window, RELOAD_HISTORY, 0, 0);
	} catch (const std::exception &error)
	{
		show_error(owner, L"Не удалось открыть историю боёв.", error);
	}
}

}
