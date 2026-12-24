#include "history_window.h"
#include "history.h"
#include "history_weapons.h"
#include "history_weapon_icons.h"
#include "history_table_theme.h"
#include "site_sync.h"

#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <climits>
#include <cwchar>
#include <exception>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <thread>
#include <variant>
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
constexpr int TAB_GUILD = 122, GUILD_SNAPSHOTS = 123, GUILD_MEMBERS = 124, EXPORT_GUILD = 125, SITE_SETTINGS = 127;
constexpr int GUILD_SEARCH = 128, GUILD_ONLINE = 129, GUILD_SUMMARY = 130, PLAYER_SEARCH = 131;
constexpr int Q_SCOPE = 132, Q_COMBAT = 133, Q_FROM_COMBAT = 134;
constexpr int SEND_GUILD = 135, SEND_Q = 136;
constexpr UINT_PTR SITE_UPLOAD_TIMER = 410;
constexpr UINT GUILD_CSV_FULL = 1, GUILD_CSV_SITE = 2;
thread_local HWND history_window = nullptr;
thread_local bool finish_pending = false;
constexpr UINT RELOAD_HISTORY = WM_APP + 22;
constexpr UINT BATCH_FINISHED = WM_APP + 23;
constexpr UINT GRAPH_POINTER = WM_APP + 119;
constexpr UINT WEAPON_POINTER = WM_APP + 120;

enum class Page { Combats, Roster, Q, Graph, Guild };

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
	if (player) add_csv_cell(row, historyWeaponPairUtf8(player->first_weapon, player->second_weapon));
	else add_csv_cell(row, {});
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

std::wstring search_text(HWND edit)
{
	wchar_t text[129]{};
	GetWindowTextW(edit, text, static_cast<int>(std::size(text)));
	const std::wstring_view value(text);
	const auto first = value.find_first_not_of(L" \t");
	return first == std::wstring_view::npos ? std::wstring{} :
		std::wstring(value.substr(first, value.find_last_not_of(L" \t") - first + 1));
}

bool matches_nick(std::wstring_view name, std::wstring_view query)
{
	return query.empty() || (!name.empty() && FindStringOrdinal(FIND_FROMSTART, name.data(), static_cast<int>(name.size()),
		query.data(), static_cast<int>(query.size()), TRUE) >= 0);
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
	{L"Участник", 136}, {L"ID", 104}, {L"Прямой", 78, LVCFMT_RIGHT}, {L"DoT", 70, LVCFMT_RIGHT},
	{L"Урон", 89, LVCFMT_RIGHT}, {L"DPS", 91, LVCFMT_RIGHT}, {L"Лечение", 89, LVCFMT_RIGHT},
	{L"Активность", 110, LVCFMT_RIGHT}, {L"Оружие", 78},
};

constexpr Column SNAPSHOT_COLUMNS[] = {{L"№", 72, LVCFMT_RIGHT}, {L"Дата (местное время)", 205}, {L"Участников", 105, LVCFMT_RIGHT}};
constexpr Column GUILD_MEMBERS_COLUMNS[] = {{L"Ник", 142}, {L"Вклад", 77, LVCFMT_RIGHT}, {L"Активность", 99, LVCFMT_RIGHT},
	{L"Статус", 80}, {L"Последняя активность", 170}, {L"Класс (оружие)", 132}};
constexpr Column ROSTER_SNAPSHOTS_COLUMNS[] = {{L"№", 72, LVCFMT_RIGHT}, {L"Дата (местное время)", 205}, {L"Участников", 105, LVCFMT_RIGHT}, {L"Состав", 98}};
constexpr Column ROSTER_COLUMNS[] = {{L"Участник", 150}, {L"ID персонажа", 110}, {L"Боевой ID", 90}, {L"Оружие", 95}, {L"Подгруппа", 95, LVCFMT_RIGHT}, {L"Изменение", 145}};
constexpr Column Q_PLAYER_COLUMNS[] = {{L"Участник", 185}, {L"Неудачных Q", 115, LVCFMT_RIGHT}, {L"Последнее событие", 180}, {L"ID", 225}, {L"Класс (оружие)", 132}};
constexpr Column Q_EVENT_COLUMNS[] = {{L"Дата (местное время)", 190}, {L"Навык атаки", 100}, {L"ID атакующего", 125}, {L"ID атаки", 130}, {L"Класс (оружие)", 132}};
constexpr Column GRAPH_LEGEND_COLUMNS[] = {{L"Игрок", 240}, {L"Итог", 106, LVCFMT_RIGHT}};
constexpr const wchar_t *METRICS[] = {L"Накопленный урон", L"Средний DPS с начала боя", L"Накопленное лечение", L"Накопленные провалы Q"};

// IDs are not necessarily bare integers (e.g. char:10 or entity:2@session).
// Compare numbers within each ID namespace and use the suffix to break ties.
struct SortId
{
	std::string prefix;
	std::uint64_t number = 0;
	std::string suffix;
	bool operator<(const SortId &other) const
	{
		return std::tie(prefix, number, suffix) < std::tie(other.prefix, other.number, other.suffix);
	}
};

SortId sort_id(std::string_view text)
{
	const auto colon = text.find(':');
	const auto start = colon == std::string_view::npos ? std::size_t{} : colon + 1;
	if (start == text.size()) return {{}, 0, std::string(text)};
	std::uint64_t number = 0;
	const auto *end = text.data() + text.size();
	const auto result = std::from_chars(text.data() + start, end, number);
	if (result.ec != std::errc{}) return {{}, 0, std::string(text)};
	return {std::string(text.substr(0, start)), number, std::string(result.ptr, end)};
}

// Compare DPS as a rational number without rounding or overflowing on cross-products.
struct SortRate
{
	std::uint64_t numerator, denominator;
	bool operator<(const SortRate &other) const noexcept
	{
		auto a = numerator, b = denominator, c = other.numerator, d = other.denominator;
		bool reversed = false;
		for (;;)
		{
			if (a / b != c / d) return reversed ? a / b > c / d : a / b < c / d;
			a %= b;
			c %= d;
			if (!a || !c) return reversed ? a > c : a < c;
			std::swap(a, b);
			std::swap(c, d);
			reversed = !reversed;
		}
	}
};

SortRate sort_rate(std::uint64_t damage, std::int64_t elapsed_ms)
{
	return {damage, static_cast<std::uint64_t>((std::max)(std::int64_t{1000}, elapsed_ms))};
}

using SortKey = std::variant<std::wstring, std::int64_t, std::uint64_t, SortId, SortRate>;

using WeaponPair = std::pair<std::uint8_t, std::uint8_t>;

struct TableSort
{
	int column = -1;
	int weapon_column = -1;
	std::vector<WeaponPair> weapons;
	bool descending = false;
	std::vector<std::vector<SortKey>> rows;
};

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
constexpr COLORREF DARK_PAGE = RGB(26, 28, 33);
constexpr COLORREF DARK_TABLE = RGB(33, 36, 42);
constexpr COLORREF DARK_HEADER = RGB(43, 47, 55);
constexpr COLORREF DARK_INK = RGB(245, 245, 245);
constexpr COLORREF DARK_MUTED = RGB(176, 185, 198);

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
					if (column.fmt & (HDF_SORTUP | HDF_SORTDOWN))
					{
						const int center = (box.top + box.bottom) / 2;
						const int half = (std::max)(2, static_cast<int>((box.bottom - box.top) / 5));
						const int x = box.right - half;
						const int direction = column.fmt & HDF_SORTUP ? -1 : 1;
						SetDCPenColor(draw.hdc, DARK_INK);
						MoveToEx(draw.hdc, x - half, center - direction * half / 2, nullptr);
						LineTo(draw.hdc, x, center + direction * half / 2);
						LineTo(draw.hdc, x + half, center - direction * half / 2);
						box.right -= 3 * half;
					}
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

LRESULT CALLBACK weapon_pointer(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR parent)
{
	if (message == WM_MOUSEMOVE)
	{
		TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, hwnd, 0};
		TrackMouseEvent(&tracking);
		SendMessageW(reinterpret_cast<HWND>(parent), WEAPON_POINTER, reinterpret_cast<WPARAM>(hwnd), lparam);
	}
	else if (message == WM_MOUSELEAVE || message == WM_VSCROLL || message == WM_HSCROLL || message == WM_MOUSEWHEEL)
		SendMessageW(reinterpret_cast<HWND>(parent), WEAPON_POINTER, 0, 0);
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
		if (metric_font) DeleteObject(metric_font);
		if (row_spacing) ImageList_Destroy(row_spacing);
		if (page_brush) DeleteObject(page_brush);
	}

	void initialize()
	{
		body_font = CreateFontW(-scale(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
		metric_font = CreateFontW(-scale(18), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
		heading_font = CreateFontW(-scale(16), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
		// No image is drawn; the shared small-image dimensions give report rows breathing room.
		row_spacing = ImageList_Create(1, scale(26), ILC_COLOR32, 0, 1);
		refresh_button = button(L"Завершить бой (F5)", REFRESH);
		EnableWindow(refresh_button, !finish_pending);
		export_one = button(L"Бой в CSV…", EXPORT_ONE);
		export_all = button(L"Все бои в CSV…", EXPORT_ALL);
		combat_q = button(L"Провалы Q в бою", Q_FROM_COMBAT);
		EnableWindow(combat_q, FALSE);
		combat_label = child(L"STATIC", L"Завершённые бои", SS_NOPREFIX);
		if (heading_font) SendMessageW(combat_label, WM_SETFONT, reinterpret_cast<WPARAM>(heading_font), FALSE);
		combats = table(COMBATS, COMBAT_COLUMNS);
		summary = child(L"STATIC", L"", SS_NOPREFIX | SS_ENDELLIPSIS);
		if (heading_font) SendMessageW(summary, WM_SETFONT, reinterpret_cast<WPARAM>(heading_font), FALSE);
		for (std::size_t i = 0; i < std::size(cards); ++i)
		{
			metric_labels[i] = child(L"STATIC", METRIC_LABELS[i], SS_NOPREFIX | SS_ENDELLIPSIS);
			cards[i] = child(L"STATIC", L"—", SS_NOPREFIX | SS_ENDELLIPSIS);
			if (metric_font) SendMessageW(cards[i], WM_SETFONT, reinterpret_cast<WPARAM>(metric_font), FALSE);
		}
		participant_label = child(L"STATIC", L"Участники", SS_NOPREFIX);
		if (heading_font) SendMessageW(participant_label, WM_SETFONT, reinterpret_cast<WPARAM>(heading_font), FALSE);
		player_search_label = child(L"STATIC", L"Поиск по нику", SS_NOPREFIX);
		player_search = nick_edit(PLAYER_SEARCH);
		player_count = child(L"STATIC", L"", SS_NOPREFIX | SS_RIGHT);
		players = table(PARTICIPANTS, PLAYER_COLUMNS);
		// Put the things people look for before technical breakdown/identity columns.
		int order[]{0, 8, 4, 5, 6, 2, 3, 7, 1};
		ListView_SetColumnOrderArray(players, static_cast<int>(std::size(order)), order);
		status = child(L"STATIC", L"", SS_NOPREFIX | SS_LEFTNOWORDWRAP);
		EnableWindow(export_one, FALSE);
		EnableWindow(export_all, FALSE);
		combat_tab = button(L"Бои", TAB_COMBATS);
		roster_tab = button(L"Пати / рейд", TAB_ROSTER);
		q_tab = button(L"Неудачные Q", TAB_Q);
		graph_tab = button(L"Графики", TAB_GRAPH);
		guild_tab = button(L"Гильдия", TAB_GUILD);
		site_settings = button(L"Сайт…", SITE_SETTINGS);
		ShowWindow(site_settings, SW_SHOWNA);
		reload_button = button(L"Обновить журнал", RELOAD);
		roster_export = button(L"Состав в CSV…", EXPORT_ROSTER);
		roster_title = section(L"Снимки пати и рейда");
		roster_members_title = section(L"Участники снимка");
		snapshots = table(SNAPSHOTS, ROSTER_SNAPSHOTS_COLUMNS);
		roster_members = table(ROSTER_MEMBERS, ROSTER_COLUMNS);
		guild_export = button(L"Экспорт ▾", EXPORT_GUILD);
		send_guild = button(L"Отправить снимок…", SEND_GUILD);
		EnableWindow(send_guild, FALSE);
		guild_summary = child(L"STATIC", L"", SS_NOPREFIX | SS_ENDELLIPSIS, GUILD_SUMMARY);
		if (heading_font) SendMessageW(guild_summary, WM_SETFONT, reinterpret_cast<WPARAM>(heading_font), FALSE);
		guild_snapshots = table(GUILD_SNAPSHOTS, SNAPSHOT_COLUMNS);
		guild_search_label = child(L"STATIC", L"Поиск по нику", SS_NOPREFIX);
		guild_search = nick_edit(GUILD_SEARCH);
		guild_online = combo(GUILD_ONLINE, L"Статус игрока в снимке");
		combo_add(guild_online, L"Все участники");
		combo_add(guild_online, L"Только в сети");
		SendMessageW(guild_online, CB_SETCURSEL, 0, 0);
		guild_members = table(GUILD_MEMBERS, GUILD_MEMBERS_COLUMNS);
		EnableWindow(guild_export, FALSE);
		q_scope = combo(Q_SCOPE, L"Область журнала Q");
		combo_add(q_scope, L"Все события");
		combo_add(q_scope, L"Выбранный бой");
		SendMessageW(q_scope, CB_SETCURSEL, 0, 0);
		q_combat = combo(Q_COMBAT, L"Бой для журнала Q");
		q_players_title = section(L"Провалы по игрокам");
		q_events_title = section(L"События выбранного игрока");
		q_players = table(Q_PLAYERS, Q_PLAYER_COLUMNS);
		q_events = table(Q_EVENTS, Q_EVENT_COLUMNS);
		send_q = button(L"Отправить событие…", SEND_Q);
		EnableWindow(send_q, FALSE);
		graph_player = combo(GRAPH_PLAYER, L"Игрок");
		graph_metric = combo(GRAPH_METRIC, L"Показатель");
		graph_combat = combo(GRAPH_COMBAT, L"Выбранный бой");
		for (const auto *name : METRICS) combo_add(graph_metric, name);
		SendMessageW(graph_metric, CB_SETCURSEL, 0, 0);
		graph_plot = child(L"STATIC", L"", SS_OWNERDRAW | SS_NOTIFY, GRAPH_PLOT);
		graph_legend = table(GRAPH_LEGEND, GRAPH_LEGEND_COLUMNS);
		SetWindowTextW(graph_legend, L"Легенда графика");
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
		for (const HWND list : {combats, players, snapshots, roster_members, q_players, q_events, graph_legend, guild_snapshots, guild_members})
		{
			if (!list) continue;
			const COLORREF background = dark ? DARK_TABLE : GetSysColor(COLOR_WINDOW);
			ListView_SetBkColor(list, background);
			ListView_SetTextBkColor(list, background);
			ListView_SetTextColor(list, dark ? DARK_INK : GetSysColor(COLOR_WINDOWTEXT));
			SetWindowSubclass(list, dark_list_header, 3, dark ? 1 : 0);
			apply_history_table_theme(list, dark, DARK_HEADER);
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
		const int top_list_h = std::clamp((h - scale(280)) * 2 / 5, scale(70), scale(230));
		const int details_y = top_list_y + top_list_h + scale(12);
		const int filter_y = details_y + scale(78);
		const int bottom_list_y = filter_y + scale(34);
		const int status_y = h - scale(29);
		const bool compact_tabs = available < scale(635);
		move(combat_tab, x, scale(10), scale(compact_tabs ? 58 : 82), scale(34));
		move(roster_tab, x + scale(compact_tabs ? 63 : 88), scale(10), scale(compact_tabs ? 103 : 124), scale(34));
		move(q_tab, x + scale(compact_tabs ? 171 : 218), scale(10), scale(compact_tabs ? 108 : 132), scale(34));
		move(graph_tab, x + scale(compact_tabs ? 284 : 356), scale(10), scale(compact_tabs ? 75 : 107), scale(34));
		move(guild_tab, x + scale(compact_tabs ? 364 : 469), scale(10), scale(compact_tabs ? 71 : 94), scale(34));
		move(site_settings, x + available - scale(68), scale(10), scale(68), scale(34));
		InvalidateRect(hwnd, nullptr, TRUE);
		move(refresh_button, x, scale(59), scale(160), scale(36));
		move(export_one, x + scale(168), scale(59), scale(134), scale(36));
		move(export_all, x + scale(310), scale(59), scale(148), scale(36));
		move(combat_label, x, scale(106), available - scale(149), scale(23));
		move(combat_q, x + available - scale(140), scale(101), scale(140), scale(28));
		move(combats, x, top_list_y, available, top_list_h);
		move(summary, x, details_y, available, scale(22));
		for (std::size_t i = 0; i < std::size(cards); ++i)
		{
			const int left = x + static_cast<int>(i) * available / 4;
			const int right = x + static_cast<int>(i + 1) * available / 4 - (i == 3 ? 0 : scale(8));
			metric_tiles[i] = {left, details_y + scale(24), right, details_y + scale(70)};
			move(metric_labels[i], left + scale(10), details_y + scale(27), right - left - scale(20), scale(17));
			move(cards[i], left + scale(10), details_y + scale(44), right - left - scale(20), scale(23));
		}
		move(participant_label, x, filter_y + scale(5), scale(106), scale(21));
		move(player_search_label, x + scale(116), filter_y + scale(6), scale(100), scale(18));
		move(player_search, x + scale(220), filter_y, scale(160), scale(25));
		move(player_count, x + scale(388), filter_y + scale(6), available - scale(388), scale(18));
		if (available != layout_width)
		{
			fit_columns(combats, COMBAT_COLUMNS, available, 5);
			fit_columns(players, PLAYER_COLUMNS, available, 0, scale(70));
		}
		move(players, x, bottom_list_y, available, status_y - bottom_list_y - scale(4));
		move(status, x, status_y, available, scale(20));
		move(reload_button, x, scale(59), scale(156), scale(36));
		move(roster_export, x + scale(168), scale(59), scale(154), scale(36));
		move(send_guild, x + scale(168), scale(59), scale(175), scale(36));
		move(guild_export, x + available - scale(132), scale(59), scale(132), scale(36));
		const int log_y = scale(106);
		const int log_h = (std::max)(0, (status_y - log_y - scale(15)) * 2 / 5);
		move(roster_title, x, log_y, available, scale(21));
		move(snapshots, x, log_y + scale(24), available, log_h - scale(24));
		move(roster_members_title, x, log_y + log_h + scale(10), available, scale(21));
		move(roster_members, x, log_y + log_h + scale(34), available, status_y - log_y - log_h - scale(39));
		move(q_scope, x + scale(168), scale(64), scale(143), scale(180));
		move(q_combat, x + scale(321), scale(64), available - scale(321), scale(280));
		move(q_players_title, x, log_y, available, scale(21));
		move(q_players, x, log_y + scale(24), available, log_h - scale(24));
		move(q_events_title, x, log_y + log_h + scale(13), available - scale(181), scale(22));
		move(send_q, x + available - scale(174), log_y + log_h + scale(5), scale(174), scale(30));
		move(q_events, x, log_y + log_h + scale(39), available, status_y - log_y - log_h - scale(44));
		move(guild_summary, x, log_y, available, scale(24));
		const int snapshots_y = log_y + scale(29);
		const int snapshots_h = std::clamp((status_y - snapshots_y) / 4, scale(62), scale(122));
		move(guild_snapshots, x, snapshots_y, available, snapshots_h);
		const int guild_filter_y = snapshots_y + snapshots_h + scale(8);
		move(guild_search_label, x, guild_filter_y + scale(6), scale(100), scale(18));
		move(guild_search, x + scale(104), guild_filter_y, scale(192), scale(25));
		move(guild_online, x + scale(306), guild_filter_y, scale(150), scale(175));
		const int members_y = guild_filter_y + scale(32);
		move(guild_members, x, members_y, available, status_y - members_y - scale(5));

		const bool wide_graph = available >= scale(860);
		const int graph_player_w = scale(wide_graph ? 185 : 170);
		const int graph_metric_w = scale(224);
		move(graph_combat, x, scale(58), wide_graph ? available - graph_player_w - graph_metric_w - scale(20) : available, scale(300));
		const int graph_filters_x = wide_graph ? x + available - graph_player_w - graph_metric_w - scale(10) : x;
		const int graph_filters_y = scale(wide_graph ? 58 : 88);
		move(graph_player, graph_filters_x, graph_filters_y, graph_player_w, scale(290));
		move(graph_metric, graph_filters_x + graph_player_w + scale(10), graph_filters_y, graph_metric_w, scale(290));
		const int chart_y = scale(wide_graph ? 91 : 116);
		const int legend_w = scale(246);
		const int legend_h = scale(82);
		const int chart_end = status_y - scale(26);
		const int plot_w = wide_graph ? available - legend_w - scale(10) : available;
		move(graph_plot, x, chart_y, plot_w, chart_end - chart_y - (wide_graph ? 0 : legend_h + scale(7)));
		move(graph_legend, wide_graph ? x + plot_w + scale(10) : x, wide_graph ? chart_y : chart_end - legend_h,
			wide_graph ? legend_w : available, wide_graph ? chart_end - chart_y : legend_h);
		if (graph_legend && layout_width != available)
		{
			const int value_w = scale(100);
			ListView_SetColumnWidth(graph_legend, 0, (wide_graph ? legend_w : available) - value_w - scale(22));
			ListView_SetColumnWidth(graph_legend, 1, value_w);
		}
		layout_width = available;
		move(graph_detail, x, chart_end + scale(3), available, scale(20));
	}

	void set_page(Page target, bool load = true)
	{
		weapon_hover(nullptr, 0);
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
		visible(page == Page::Combats, {refresh_button, export_one, export_all, combat_q, combat_label, combats, summary, players, participant_label, player_search, player_search_label, player_count});
		for (std::size_t i = 0; i < std::size(cards); ++i) visible(page == Page::Combats, {metric_labels[i], cards[i]});
		InvalidateRect(hwnd, nullptr, TRUE);
		visible(page == Page::Roster || page == Page::Q || page == Page::Guild, {reload_button});
		visible(page == Page::Roster, {roster_export, roster_title, snapshots, roster_members_title, roster_members});
		visible(page == Page::Q, {q_scope, q_combat, q_players_title, q_players, q_events_title, q_events, send_q});
		visible(page == Page::Graph, {graph_combat, graph_player, graph_metric, graph_plot, graph_legend, graph_detail});
		visible(page == Page::Guild, {guild_export, send_guild, guild_summary, guild_snapshots, guild_members, guild_search, guild_search_label, guild_online});
		for (const HWND tab : {combat_tab, roster_tab, q_tab, graph_tab, guild_tab}) InvalidateRect(tab, nullptr, FALSE);
		if (load) refresh();
	}

	void open_q(bool for_battle)
	{
		if (exporting) return;
		if (!for_battle && page == Page::Q) return;
		if (page == Page::Combats)
		{
			const auto *entry = selected();
			if (for_battle && !entry) return;
			q_combat_id = entry ? entry->id : 0;
		}
		SendMessageW(q_scope, CB_SETCURSEL, for_battle ? 1 : 0, 0);
		set_page(Page::Q);
	}

	void change_q_scope()
	{
		if (page == Page::Q && !rebuilding && !exporting) rebuild_q();
	}

	void column_click(HWND list, int column)
	{
		if (tooltip_list == list) weapon_hover(nullptr, 0);
		if (rebuilding || exporting) return;
		const auto found = table_sorts.find(list);
		const auto header = ListView_GetHeader(list);
		if (found == table_sorts.end() || !header || column < 0 || column >= Header_GetItemCount(header)) return;
		auto &sort = found->second;
		sort.descending = sort.column == column && !sort.descending;
		sort.column = column;
		for (int i = 0, count = Header_GetItemCount(header); i < count; ++i)
		{
			HDITEMW item{};
			item.mask = HDI_FORMAT;
			if (!SendMessageW(header, HDM_GETITEMW, i, reinterpret_cast<LPARAM>(&item))) continue;
			item.fmt &= ~(HDF_SORTUP | HDF_SORTDOWN);
			if (i == column) item.fmt |= sort.descending ? HDF_SORTDOWN : HDF_SORTUP;
			SendMessageW(header, HDM_SETITEMW, i, reinterpret_cast<LPARAM>(&item));
		}
		// Sort ListView items, not the underlying objects or graph series.
		rebuilding = true;
		apply_sort(list);
		rebuilding = false;
		const int selected_index = ListView_GetNextItem(list, -1, LVNI_SELECTED);
		if (selected_index >= 0) ListView_EnsureVisible(list, selected_index, FALSE);
	}

	void select_extra(UINT_PTR id, bool keep_member_selection = false)
	{
		if (rebuilding) return;
		if (id == SNAPSHOTS)
		{
			clear_rows(roster_members);
			const int index = selected_identity(snapshots);
			const bool has_selection = index >= 0 && static_cast<std::size_t>(index) < roster.size();
			EnableWindow(roster_export, has_selection);
			const auto *current = has_selection ? &roster[index] : nullptr;
			SetWindowTextW(roster_members_title, L"Участники снимка");
			if (!current) return;
			const auto previous = std::find_if(roster.cbegin() + index + 1, roster.cend(), [&](const auto &candidate) {
				return !current->group_key.empty() && candidate.is_raid == current->is_raid && candidate.group_key == current->group_key;
			});
			const bool compare = previous != roster.cend();
			int row = 0;
			const auto add_member = [&](const HistoryRosterMember &member, const std::wstring &change) {
				const auto name = player_name(member.name, member.participant_id);
				const auto weapons = historyWeaponPair(member.first_weapon, member.second_weapon);
				add_row(roster_members, row++, {name, wide(member.participant_id), member.entity_id.empty() ? L"—" : wide(member.entity_id), weapons,
					member.subgroup ? std::to_wstring(member.subgroup) : L"—", change},
					{name, sort_id(member.participant_id), sort_id(member.entity_id), weapons, static_cast<std::uint64_t>(member.subgroup), change},
					{member.first_weapon, member.second_weapon});
			};
			const auto find_member = [](const auto &members, const auto &id) {
				return std::find_if(members.begin(), members.end(), [&](const auto &member) { return member.participant_id == id; });
			};
			bool changed = false;
			for (const auto &member : current->members)
			{
				std::wstring change;
				if (compare)
				{
					const auto old = find_member(previous->members, member.participant_id);
					if (old == previous->members.end()) change = L"Добавился";
					else if (old->subgroup && member.subgroup && old->subgroup != member.subgroup)
						change = std::to_wstring(old->subgroup) + L" → " + std::to_wstring(member.subgroup);
				}
				changed |= !change.empty();
				add_member(member, change);
			}
			if (compare)
			{
				for (const auto &member : previous->members)
					if (find_member(current->members, member.participant_id) == current->members.end())
					{
						changed = true;
						add_member(member, L"Исчез из состава");
					}
				SetWindowTextW(roster_members_title, changed ? L"Участники и изменения состава" : L"Участники снимка — состав не изменился");
			}
			else SetWindowTextW(roster_members_title, current->group_key.empty() ? L"Участники снимка — ключ группы неизвестен" : L"Участники снимка — нет предыдущего снимка группы");
			apply_sort(roster_members);
		}
		else if (id == GUILD_SNAPSHOTS)
		{
			const int keep = selected_identity(guild_members);
			clear_rows(guild_members);
			const auto *selected = selected_guild();
			update_upload_buttons();
			for (const HWND control : {guild_export, guild_search, guild_online}) EnableWindow(control, selected != nullptr);
			if (!selected)
			{
				set_text(guild_summary, L"Состав гильдии");
				set_status(guild.empty() ? L"Откройте список участников в игре, затем обновите журнал." : L"Выберите снимок состава гильдии.");
				return;
			}
			const auto query = search_text(guild_search);
			const bool online_only = combo_selection(guild_online) == 1;
			const auto &members = selected->members;
			const auto online = static_cast<std::uint64_t>(std::count_if(members.begin(), members.end(), [](const auto &member) { return member.online; }));
			std::size_t shown = 0;
			for (std::size_t i = 0; i < members.size() && i < INT_MAX; ++i)
			{
				const auto &member = members[i];
				if (online_only && !member.online) continue;
				const auto nick = wide(member.name);
				if (!matches_nick(nick, query)) continue;
				const auto weapons = historyWeaponPair(member.first_weapon, member.second_weapon);
				add_row(guild_members, static_cast<int>(i), {nick, amount(member.contribution), amount(member.activity_points),
					member.online ? L"В сети" : L"Не в сети", member.last_activity_ms > 0 ? local_time(member.last_activity_ms) : L"—", weapons},
					{nick, member.contribution, member.activity_points, std::uint64_t{member.online}, member.last_activity_ms, weapons}, {member.first_weapon, member.second_weapon});
				++shown;
			}
			apply_sort(guild_members);
			if (keep_member_selection) select_row(guild_members, keep);
			set_text(guild_summary, L"Участники: " + amount(members.size()) + L"   ·   В сети: " + amount(online) + L"   ·   Снимок: " + local_time(selected->recorded_at));
			set_status((!shown && (online_only || !query.empty()) ? L"Нет совпадений. " : L"") +
				(L"Показано: " + amount(shown) + L" из " + amount(members.size()) + L". Экспорт — весь снимок."));
		}
		else if (id == Q_PLAYERS)
		{
			clear_rows(q_events);
			q_event_offsets.clear();
			const int index = selected_identity(q_players);
			if (index < 0 || static_cast<std::size_t>(index) >= q_groups.size()) { update_upload_buttons(); return; }
			const auto label = [](std::uint64_t id) { return id ? std::to_wstring(id) : std::wstring(L"—"); };
			for (const auto offset : q_groups[index].events)
			{
				const auto &event = failures[offset];
				const auto weapons = historyWeaponPair(event.first_weapon, event.second_weapon);
				if (q_event_offsets.size() >= INT_MAX) break;
				const int row = static_cast<int>(q_event_offsets.size());
				q_event_offsets.push_back(offset);
				add_row(q_events, row, {q_time(event.occurred_at), label(event.attack_skill_id), label(event.attack_entity_id), label(event.attack_cast_id), weapons},
					{event.occurred_at, event.attack_skill_id, event.attack_entity_id, event.attack_cast_id, weapons}, {event.first_weapon, event.second_weapon});
			}
			apply_sort(q_events);
			update_upload_buttons();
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

	void on_selection(bool filter_only = false)
	{
		if (rebuilding) return;
		const auto *entry = selected();
		EnableWindow(export_one, entry != nullptr);
		EnableWindow(combat_q, entry != nullptr);
		EnableWindow(player_search, entry != nullptr);
		const int keep = filter_only ? selected_identity(players) : -1;
		clear_rows(players);
		set_text(player_count, L"");
		if (!entry)
		{
			set_text(summary, L"Выберите бой в списке");
			for (const HWND card : cards) set_text(card, L"—");
			return;
		}
		const auto &combat = entry->combat;
		const auto total = totals(combat);
		set_text(summary, L"Бой №" + std::to_wstring(entry->id) + L"  ·  " + local_time(combat.started_at) + L"  ·  " + reason_label(combat.end_reason));
		set_text(cards[0], compact_amount(total.damage()));
		set_text(cards[1], compact_dps(total.damage(), combat.duration_ms));
		set_text(cards[2], compact_amount(total.healing));
		set_text(cards[3], duration(combat.duration_ms));
		const auto query = search_text(player_search);
		std::size_t shown = 0;
		const std::size_t limit = (std::min)(combat.participants.size(), static_cast<std::size_t>(INT_MAX));
		for (std::size_t i = 0; i < limit; ++i)
		{
			const auto &player = combat.participants[i];
			const auto damage = player.direct_damage + player.dot_damage;
			const auto name = player_name(player.name, player.participant_id);
			if (!matches_nick(name, query)) continue;
			++shown;
			const auto weapons = historyWeaponPair(player.first_weapon, player.second_weapon);
			add_row(players, static_cast<int>(i), {name, wide(player.participant_id),
				compact_amount(player.direct_damage), compact_amount(player.dot_damage), compact_amount(damage), compact_dps(damage, player.active_ms),
				compact_amount(player.healing), duration(player.active_ms), weapons}, {name, sort_id(player.participant_id), player.direct_damage,
				player.dot_damage, damage, sort_rate(damage, player.active_ms), player.healing, player.active_ms, weapons}, {player.first_weapon, player.second_weapon});
		}
		apply_sort(players);
		select_row(players, keep);
		set_text(player_count, L"Показано: " + amount(shown) + L" из " + amount(combat.participants.size()));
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
			file.write("\xef\xbb\xbf" "row_type;combat_id;started_at_utc;ended_at_utc;duration_ms;end_reason;participant_id;name;active_ms;direct_damage;dot_damage;total_damage;healing;dps;weapon_class\r\n");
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
		if (finish_pending || exporting) return;
		const int index = selected_identity(snapshots);
		if (index < 0 || static_cast<std::size_t>(index) >= roster.size()) return;
		const auto &snapshot = roster[index];
		struct Guard { bool &active; ~Guard() { active = false; } } guard{exporting};
		exporting = true;
		try
		{
			const auto destination = csv_destination(hwnd, L"group-roster.csv", L"Выгрузить выбранный состав");
			if (destination.empty()) return;
			check_export_path(destination);
			ExportFile file(destination);
			file.write("\xef\xbb\xbf" "snapshot_id;recorded_at_utc;participant_id;name;entity_id;weapon_class;scope;subgroup\r\n");
			std::string prefix;
			add_csv_cell(prefix, std::to_string(snapshot.id));
			add_csv_cell(prefix, utc_text(snapshot.recorded_at));
			const auto write_member = [&](std::string_view id, std::string_view name, std::string_view entity, std::string_view weapons, std::uint32_t subgroup) {
				auto line = prefix;
				add_csv_cell(line, id, true);
				add_csv_cell(line, name, true);
				add_csv_cell(line, entity, true);
				add_csv_cell(line, weapons);
				add_csv_cell(line, snapshot.is_raid ? "raid" : "party");
				add_csv_cell(line, subgroup ? std::to_string(subgroup) : std::string{});
				file.write(line + "\r\n");
			};
			if (snapshot.members.empty()) write_member({}, {}, {}, {}, 0);
			for (const auto &member : snapshot.members)
				write_member(member.participant_id, member.name, member.entity_id, historyWeaponPairUtf8(member.first_weapon, member.second_weapon), member.subgroup);
			file.commit(destination);
			set_status(L"CSV состава сохранён: " + destination.wstring());
		} catch (const std::exception &error)
		{
			show_error(hwnd, L"Не удалось сохранить CSV состава.", error);
		}
	}

	const HistoryQFailure *selected_upload_q() const
	{
		const int row = selected_identity(q_events);
		if (row < 0 || static_cast<std::size_t>(row) >= q_event_offsets.size()) return nullptr;
		const auto offset = q_event_offsets[row];
		if (offset >= failures.size()) return nullptr;
		const auto &event = failures[offset];
		const std::string_view id = event.participant_id;
		if (event.id <= 0 || !id.starts_with("char:") || id.size() <= 5 || id[5] == '0') return nullptr;
		std::uint64_t character = 0;
		const auto [end, error] = std::from_chars(id.data() + 5, id.data() + id.size(), character);
		return error == std::errc{} && end == id.data() + id.size() && character ? &event : nullptr;
	}

	void update_upload_buttons()
	{
		const bool ready = !upload && !upload_confirming;
		EnableWindow(send_guild, ready && selected_guild());
		EnableWindow(send_q, ready && selected_upload_q());
		EnableWindow(site_settings, ready);
		if (!ready) return;
		if (page == Page::Q && selected_identity(q_events) >= 0 && !selected_upload_q())
			set_status(L"На сайт можно отправить только событие со стабильным ID персонажа (char:…).");
	}

	void start_site_upload(bool is_guild)
	{
		if (upload || upload_confirming || page != (is_guild ? Page::Guild : Page::Q)) return;
		auto request = std::make_shared<Upload>();
		if (is_guild)
		{
			const auto *row = selected_guild();
			if (!row) return;
			request->guild = *row;
		}
		else
		{
			const auto *row = selected_upload_q();
			if (!row) return;
			request->q = *row;
		}
		launch_upload(request, [](Upload &job) { job.context.emplace(getSiteSyncContext()); });
		set_status(L"Проверяю доступ к Shangri La…");
	}

	void poll_site_upload()
	{
		if (!upload || !upload->done.load(std::memory_order_acquire)) return;
		KillTimer(hwnd, SITE_UPLOAD_TIMER);
		auto job = std::exchange(upload, {});
		if (!job->error.empty())
		{
			update_upload_buttons();
			set_status(L"Отправка на сайт не завершена.");
			MessageBoxW(hwnd, wide(job->error).c_str(), L"Shangri La · Ошибка", MB_ICONWARNING | MB_OK);
			return;
		}
		if (!job->space.empty())
		{
			update_upload_buttons();
			set_status(job->result);
			MessageBoxW(hwnd, job->result.c_str(), L"Shangri La · Результат", MB_ICONINFORMATION | MB_OK);
			return;
		}
		const bool is_guild = job->guild.has_value();
		std::vector<const SiteSyncSpace *> spaces;
		for (const auto &space : job->context->spaces)
			if (is_guild ? space.write_guild && space.id != "personal" : space.write_q && space.id == "personal") spaces.push_back(&space);
		if (spaces.empty())
		{
			update_upload_buttons();
			set_status(L"Ключ не даёт прав на отправку выбранного типа данных.");
			MessageBoxW(hwnd, L"Проверьте права ключа в личном кабинете Shangri La.", L"Нет доступа к отправке", MB_ICONWARNING | MB_OK);
			return;
		}
		upload_confirming = true;
		const SiteSyncSpace *destination = spaces.front();
		if (spaces.size() > 1)
		{
			destination = nullptr;
			const auto menu = CreatePopupMenu();
			if (menu)
			{
				for (std::size_t i = 0; i < spaces.size(); ++i)
				{
					std::wstring title = wide(spaces[i]->label);
					for (std::size_t pos = 0; (pos = title.find(L'&', pos)) != std::wstring::npos; pos += 2) title.insert(pos, 1, L'&');
					title += L"  (" + wide(spaces[i]->id) + L")";
					AppendMenuW(menu, MF_STRING, static_cast<UINT_PTR>(i + 1), title.c_str());
				}
				RECT anchor{};
				GetWindowRect(send_guild, &anchor);
				const auto choice = static_cast<std::size_t>(TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY,
					anchor.left, anchor.bottom, hwnd, nullptr));
				DestroyMenu(menu);
				if (choice > 0 && choice <= spaces.size()) destination = spaces[choice - 1];
			}
		}
		bool confirmed = false;
		if (destination)
		{
			const auto upload_summary = is_guild ? L"Снимок гильдии: " + local_time(job->guild->recorded_at) + L"\nУчастников: " + amount(job->guild->members.size()) :
				L"Событие Q: " + local_time(job->q->occurred_at) + L"\n" + player_name(job->q->name, job->q->participant_id) + L" (" + wide(job->q->participant_id) + L")";
			const auto question = upload_summary + L"\n\nПолучатель: shangri-la.puvus.org / " + wide(destination->label) +
				L"\nАккаунт: " + wide(job->context->account_id) + L"\n\nОтправить эту запись?";
			confirmed = MessageBoxW(hwnd, question.c_str(), L"Shangri La · Подтверждение", MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) == IDYES;
		}
		upload_confirming = false;
		if (!confirmed)
		{
			update_upload_buttons();
			set_status(L"Отправка отменена.");
			return;
		}
		job->space = destination->id;
		launch_upload(job, [](Upload &task) {
			const bool guild = task.guild.has_value();
			const std::string dataset = guild ? "guild" : "q_failures";
			const auto &account = task.context->account_id;
			const auto scope = std::to_string(account.size()) + ":" + account + ":" + task.space;
			HistorySiteUpload frozen;
			{
				HistoryStore db;
				frozen = db.prepareSiteUpload(dataset, guild ? task.guild->id : task.q->id,
					guild ? siteSyncGuildData(*task.guild) : siteSyncQData(*task.q), scope);
			}
			const auto replies = pushSiteSync(*task.context, task.space, {{frozen.id, dataset, frozen.data}});
			if (replies.size() != 1) throw std::runtime_error("Сайт не подтвердил операцию. Повторите отправку той же записи.");
			const auto &reply = replies.front();
			if (reply.status == "applied") task.result = L"Отправлено: сайт сохранил запись.";
			else if (reply.status == "unchanged") task.result = L"Без изменений: эта запись уже есть на сайте. Дубликат не создан.";
			else throw std::runtime_error("Сайт не принял запись (" + reply.status + (reply.code.empty() ? "" : ": " + reply.code) + ").");
		});
		set_status(L"Отправляю выбранную запись на Shangri La…");
	}

	void export_guild_menu()
	{
		if (exporting || !selected_guild()) return;
		const HMENU menu = CreatePopupMenu();
		if (!menu) return;
		const bool ready = AppendMenuW(menu, MF_STRING, GUILD_CSV_FULL, L"Полный CSV — весь снимок…") &&
			AppendMenuW(menu, MF_STRING, GUILD_CSV_SITE, L"CSV для сайта — весь снимок…");
		RECT anchor{};
		GetWindowRect(guild_export, &anchor);
		const auto choice = ready ? static_cast<UINT>(TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTALIGN,
			anchor.right, anchor.bottom, hwnd, nullptr)) : 0;
		DestroyMenu(menu);
		if (choice == GUILD_CSV_FULL || choice == GUILD_CSV_SITE) export_guild(choice == GUILD_CSV_SITE);
	}

	void export_guild(bool for_site)
	{
		if (finish_pending || exporting) return;
		const auto *snapshot = selected_guild();
		if (!snapshot) return;
		struct Guard { bool &active; ~Guard() { active = false; } } guard{exporting};
		exporting = true;
		try
		{
			const auto destination = csv_destination(hwnd, for_site ? L"guild-activity.csv" : L"guild-roster.csv",
				for_site ? L"Сохранить CSV для сайта" : L"Сохранить полный CSV гильдии");
			if (destination.empty()) return;
			writeGuildCsv(destination, *snapshot, for_site);
			set_status(L"CSV гильдии сохранён: " + destination.wstring());
		} catch (const std::exception &error)
		{
			show_error(hwnd, L"Не удалось сохранить CSV гильдии.", error);
		}
	}

	bool erase_background(HDC dc) const
	{
		if (contrast || !page_brush) return false;
		RECT client{};
		GetClientRect(hwnd, &client);
		FillRect(dc, &client, page_brush);
		client.bottom = scale(51);
		auto band = CreateSolidBrush(dark ? DARK_TABLE : RGB(232, 239, 248));
		if (band)
		{
			FillRect(dc, &client, band);
			DeleteObject(band);
		}
		if (page == Page::Combats)
		{
			SetDCBrushColor(dc, dark ? DARK_TABLE : GetSysColor(COLOR_WINDOW));
			for (const auto &tile : metric_tiles) FillRect(dc, &tile, reinterpret_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
		}
		return true;
	}

	LRESULT edit_color(HDC dc) const
	{
		if (!dark) return 0;
		SetTextColor(dc, DARK_INK);
		SetBkColor(dc, DARK_TABLE);
		SetDCBrushColor(dc, DARK_TABLE);
		return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
	}

	LRESULT static_color(HDC dc, HWND control) const
	{
		if (contrast || !page_brush) return 0;
		for (std::size_t i = 0; i < std::size(cards); ++i)
		{
			if (control != cards[i] && control != metric_labels[i]) continue;
			const bool label = control == metric_labels[i];
			const COLORREF background = dark ? DARK_TABLE : GetSysColor(COLOR_WINDOW);
			SetTextColor(dc, label ? (dark ? DARK_MUTED : MUTED) : (dark ? DARK_INK : INK));
			SetBkColor(dc, background);
			SetDCBrushColor(dc, background);
			return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
		}
		SetTextColor(dc, (control == status || control == player_count || control == player_search_label || control == guild_search_label) ?
			(dark ? DARK_MUTED : MUTED) : (dark ? DARK_INK : INK));
		SetBkColor(dc, dark ? DARK_PAGE : PAGE);
		return reinterpret_cast<LRESULT>(page_brush);
	}

	bool draw_button(const DRAWITEMSTRUCT &item) const
	{
		if (item.CtlType != ODT_BUTTON) return false;
		const bool disabled = (item.itemState & ODS_DISABLED) != 0;
		const bool pressed = (item.itemState & ODS_SELECTED) != 0;
		const bool focused = (item.itemState & ODS_FOCUS) != 0;
		const bool nav_tab = (item.CtlID >= TAB_COMBATS && item.CtlID <= TAB_GRAPH) || item.CtlID == TAB_GUILD;
		const bool nav = nav_tab || item.CtlID == SITE_SETTINGS;
		const bool current = item.CtlID == (page == Page::Guild ? static_cast<UINT>(TAB_GUILD) : TAB_COMBATS + static_cast<UINT>(page));
		const bool accent = !disabled && (item.CtlID == REFRESH || current);
		DWORD_PTR hot = 0;
		GetWindowSubclass(item.hwndItem, button_hover, 2, &hot);
		const bool hovered = hot != 0 && !disabled;
		const COLORREF face = contrast ? GetSysColor(pressed || current ? COLOR_HIGHLIGHT : COLOR_BTNFACE) :
			dark ? (disabled ? RGB(37, 40, 46) : accent ?
				(current ? (hovered ? RGB(60, 85, 112) : RGB(48, 69, 94)) : pressed ? RGB(98, 152, 211) : hovered ? RGB(157, 201, 246) : RGB(129, 183, 237)) :
				pressed ? RGB(42, 48, 59) : hovered ? RGB(54, 61, 72) : RGB(42, 47, 56)) :
			disabled ? RGB(237, 240, 244) : accent ? (pressed ? RGB(0, 68, 133) : hovered ? RGB(0, 84, 162) : RGB(0, 96, 182)) :
			pressed ? RGB(225, 233, 244) : hovered ? RGB(242, 247, 254) : RGB(255, 255, 255);
		const COLORREF edge = contrast ? GetSysColor(COLOR_WINDOWTEXT) :
			dark ? (accent ? face : disabled ? RGB(64, 64, 64) : hovered || pressed ? RGB(133, 133, 133) : RGB(104, 104, 104)) :
			accent ? RGB(0, 76, 148) : disabled ? RGB(208, 215, 225) : hovered || pressed ? RGB(106, 146, 193) : RGB(170, 183, 200);
		const COLORREF text = contrast ? GetSysColor(disabled ? COLOR_GRAYTEXT : pressed || current ? COLOR_HIGHLIGHTTEXT : COLOR_BTNTEXT) :
			dark ? (current ? RGB(204, 229, 255) : accent ? RGB(15, 29, 47) : disabled ? RGB(152, 152, 152) : DARK_INK) :
			accent ? RGB(255, 255, 255) : disabled ? RGB(99, 112, 130) : INK;

		const HDC dc = item.hDC;
		const int saved = SaveDC(dc);
		if (!saved) return false;
		if (nav && !contrast)
		{
			SetDCBrushColor(dc, dark ? DARK_TABLE : RGB(232, 239, 248));
			FillRect(dc, &item.rcItem, reinterpret_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
		}
		else FillRect(dc, &item.rcItem, contrast || !page_brush ? GetSysColorBrush(COLOR_BTNFACE) : page_brush);
		SelectObject(dc, GetStockObject(DC_BRUSH));
		SelectObject(dc, GetStockObject(DC_PEN));
		RECT box = item.rcItem;
		box.bottom -= scale(2);
		const int radius = scale(9);

		if (pressed && !contrast) OffsetRect(&box, 0, scale(1));
		if (contrast || !nav_tab || current || hovered || pressed)
		{
			SetDCBrushColor(dc, face);
			SetDCPenColor(dc, nav_tab && !contrast ? face : edge);
			RoundRect(dc, box.left, box.top, box.right, box.bottom, radius, radius);
		}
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

	bool draw_combo(const DRAWITEMSTRUCT &item) const
	{
		if (item.CtlType != ODT_COMBOBOX) return false;
		const int saved = SaveDC(item.hDC);
		if (!saved) return false;
		const bool disabled = (item.itemState & ODS_DISABLED) || !IsWindowEnabled(item.hwndItem);
		const bool selected = (item.itemState & ODS_SELECTED) && !(item.itemState & ODS_COMBOBOXEDIT);
		const auto background = !dark ? GetSysColor(selected ? COLOR_HIGHLIGHT : disabled ? COLOR_BTNFACE : COLOR_WINDOW) :
			selected ? RGB(48, 69, 94) : disabled ? DARK_PAGE : DARK_TABLE;
		const auto foreground = !dark ? GetSysColor(selected ? COLOR_HIGHLIGHTTEXT : disabled ? COLOR_GRAYTEXT : COLOR_WINDOWTEXT) :
			disabled ? DARK_MUTED : DARK_INK;
		SetDCBrushColor(item.hDC, background);
		FillRect(item.hDC, &item.rcItem, reinterpret_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
		if (item.itemID != static_cast<UINT>(-1))
		{
			const auto length = SendMessageW(item.hwndItem, CB_GETLBTEXTLEN, item.itemID, 0);
			if (length > 0)
			{
				std::wstring text(static_cast<std::size_t>(length) + 1, L'\0');
				const auto copied = SendMessageW(item.hwndItem, CB_GETLBTEXT, item.itemID, reinterpret_cast<LPARAM>(text.data()));
				if (copied > 0)
				{
					auto box = item.rcItem;
					InflateRect(&box, -scale(6), 0);
					SetTextColor(item.hDC, foreground);
					SetBkMode(item.hDC, TRANSPARENT);
					if (body_font) SelectObject(item.hDC, body_font);
					DrawTextW(item.hDC, text.data(), static_cast<int>(copied), &box, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
				}
			}
		}
		if ((item.itemState & ODS_FOCUS) && !(item.itemState & ODS_NOFOCUSRECT)) DrawFocusRect(item.hDC, &item.rcItem);
		RestoreDC(item.hDC, saved);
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
			const int marked = selected.first >= 0 ? selected.first : selected_identity(graph_legend);
			const HPEN emphasis = marked >= 0 && static_cast<std::size_t>(marked) < graph_series.size() ?
				CreatePen(PS_SOLID, scale(3), contrast ? ink : graph_color(graph_series[static_cast<std::size_t>(marked)].color_index, dark)) : nullptr;
			const auto draw_line = [&](std::size_t s) {
				const auto &series = graph_series[s];
				const auto color = contrast ? ink : graph_color(series.color_index, dark);
				SetDCPenColor(dc, color);
				SelectObject(dc, static_cast<int>(s) == marked && emphasis ? emphasis : GetStockObject(DC_PEN));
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
			if (emphasis)
			{
				SelectObject(dc, GetStockObject(DC_PEN));
				DeleteObject(emphasis);
			}
		}
		RestoreDC(dc, saved);
		return true;
	}

	LRESULT draw_legend(NMLVCUSTOMDRAW &draw) const
	{
		if (draw.nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
		const auto identity = draw.nmcd.lItemlParam;
		if (draw.nmcd.dwDrawStage == CDDS_ITEMPREPAINT && identity >= 0 && static_cast<std::size_t>(identity) < graph_series.size() && !contrast)
			draw.clrText = graph_color(graph_series[static_cast<std::size_t>(identity)].color_index, dark);
		return CDRF_DODEFAULT;
	}

	LRESULT draw_weapons(NMLVCUSTOMDRAW &draw) const
	{
		const auto list = draw.nmcd.hdr.hwndFrom;
		const auto table = table_sorts.find(list);
		if (table == table_sorts.end() || table->second.weapon_column < 0) return CDRF_DODEFAULT;
		const auto &state = table->second;
		if (draw.nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
		if (draw.nmcd.dwDrawStage == CDDS_ITEMPREPAINT) return CDRF_NOTIFYPOSTPAINT;
		if (draw.nmcd.dwDrawStage != CDDS_ITEMPOSTPAINT) return CDRF_DODEFAULT;
		const auto identity = draw.nmcd.lItemlParam;
		if (identity < 0 || static_cast<std::size_t>(identity) >= state.weapons.size()) return CDRF_DODEFAULT;
		RECT cell{};
		const int row = static_cast<int>(draw.nmcd.dwItemSpec);
		if (!ListView_GetSubItemRect(list, row, state.weapon_column, LVIR_BOUNDS, &cell)) return CDRF_DODEFAULT;
		const bool selected = (ListView_GetItemState(list, row, LVIS_SELECTED) & LVIS_SELECTED) != 0;
		const auto dc = draw.nmcd.hdc;
		const int saved = SaveDC(dc);
		if (!saved) return CDRF_DODEFAULT;
		IntersectClipRect(dc, cell.left, cell.top, cell.right, cell.bottom);
		const bool focused = GetFocus() == list;
		const auto background = selected && focused ? GetSysColor(COLOR_HIGHLIGHT) : selected ?
			(contrast ? GetSysColor(COLOR_BTNFACE) : dark ? RGB(67, 67, 67) : GetSysColor(COLOR_BTNFACE)) : ListView_GetBkColor(list);
		SetDCBrushColor(dc, background);
		InflateRect(&cell, 0, -scale(1)); // Keep the native top/bottom focus indication intact.
		FillRect(dc, &cell, reinterpret_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
		const auto [first, second] = state.weapons[static_cast<std::size_t>(identity)];
		const int size = (std::min)(scale(20), static_cast<int>(cell.bottom - cell.top));
		const int y = cell.top + (cell.bottom - cell.top - size) / 2;
		int x = cell.left + scale(7);
		for (const auto weapon : {first, second})
		{
			RECT box{x, y, x + size, y + size};
			if (!weapon_icons.draw(dc, weapon, box))
			{
				SetTextColor(dc, selected && focused ? GetSysColor(COLOR_HIGHLIGHTTEXT) : dark ? DARK_MUTED : GetSysColor(COLOR_WINDOWTEXT));
				SetBkMode(dc, TRANSPARENT);
				DrawTextW(dc, L"—", 1, &box, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
			}
			x += size + scale(5);
		}
		RestoreDC(dc, saved);
		return CDRF_DODEFAULT;
	}

	void weapon_hover(HWND list, LPARAM mouse)
	{
		const auto table = table_sorts.find(list);
		LVHITTESTINFO hit{{GET_X_LPARAM(mouse), GET_Y_LPARAM(mouse)}};
		const int row = table == table_sorts.end() ? -1 : ListView_SubItemHitTest(list, &hit);
		const int identity = row >= 0 && hit.iSubItem == table->second.weapon_column ? row_identity(list, row) : -1;
		if (identity < 0) list = nullptr;
		if (tooltip_list == list && tooltip_identity == identity) return;
		TTTOOLINFOW tool{sizeof(tool)};
		tool.hwnd = hwnd;
		tool.uId = 1;
		if (weapon_tooltip) SendMessageW(weapon_tooltip, TTM_TRACKACTIVATE, FALSE, reinterpret_cast<LPARAM>(&tool));
		tooltip_list = list;
		tooltip_identity = identity;
		if (!list || static_cast<std::size_t>(identity) >= table->second.weapons.size()) return;
		if (!weapon_tooltip)
		{
			weapon_tooltip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
				CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
			if (!weapon_tooltip) return;
			tool.uFlags = TTF_TRACK | TTF_ABSOLUTE;
			tool.lpszText = const_cast<wchar_t *>(L"");
			SendMessageW(weapon_tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
		}
		const auto [first, second] = table->second.weapons[static_cast<std::size_t>(identity)];
		tooltip_text = historyWeaponPair(first, second);
		tool.lpszText = tooltip_text.data();
		SendMessageW(weapon_tooltip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&tool));
		ClientToScreen(list, &hit.pt);
		SendMessageW(weapon_tooltip, TTM_TRACKPOSITION, 0, MAKELPARAM(hit.pt.x + scale(8), hit.pt.y + scale(18)));
		SendMessageW(weapon_tooltip, TTM_TRACKACTIVATE, TRUE, reinterpret_cast<LPARAM>(&tool));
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
			const auto preferred = selected_identity(graph_legend);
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
		if (rebuilding) return;
		hover_point = pinned_point = {-1, -1};
		update_graph_detail();
		InvalidateRect(graph_plot, nullptr, FALSE);
	}

	void focus_main() const
	{
		SetFocus(page == Page::Combats ? combats : page == Page::Roster ? snapshots : page == Page::Q ? q_players : page == Page::Guild ? guild_snapshots : graph_combat);
	}
	int scale(int value) const
	{
		const auto dpi = GetDpiForWindow(hwnd);
		return MulDiv(value, dpi ? static_cast<int>(dpi) : 96, 96);
	}

private:
	HWND hwnd;
	HFONT body_font = nullptr, heading_font = nullptr, metric_font = nullptr;
	static constexpr const wchar_t *METRIC_LABELS[]{L"Общий урон", L"DPS боя", L"Лечение", L"Длительность"};
	HWND metric_labels[4]{}, cards[4]{}, participant_label = nullptr;
	RECT metric_tiles[4]{};
	HBRUSH page_brush = nullptr;
	HWND refresh_button = nullptr, export_one = nullptr, export_all = nullptr, combat_q = nullptr;
	HWND combat_label = nullptr, combats = nullptr, summary = nullptr, players = nullptr, status = nullptr;
	HWND combat_tab = nullptr, roster_tab = nullptr, q_tab = nullptr, graph_tab = nullptr, guild_tab = nullptr, site_settings = nullptr;
	std::map<HWND, TableSort> table_sorts;
	HWND guild_snapshots = nullptr, guild_members = nullptr, guild_export = nullptr, guild_summary = nullptr;
	HWND send_guild = nullptr, send_q = nullptr;
	HWND guild_search = nullptr, guild_search_label = nullptr, guild_online = nullptr;
	HWND player_search = nullptr, player_search_label = nullptr, player_count = nullptr;
	HIMAGELIST row_spacing = nullptr;
	HistoryWeaponIcons weapon_icons;
	std::wstring tooltip_text;
	HWND weapon_tooltip = nullptr, tooltip_list = nullptr;
	int tooltip_identity = -1;
	HWND reload_button = nullptr, roster_export = nullptr, snapshots = nullptr, roster_members = nullptr;
	HWND roster_title = nullptr, roster_members_title = nullptr, q_players_title = nullptr, q_events_title = nullptr;
	HWND q_players = nullptr, q_events = nullptr, q_scope = nullptr, q_combat = nullptr;
	HWND graph_combat = nullptr, graph_player = nullptr, graph_metric = nullptr, graph_plot = nullptr, graph_detail = nullptr;
	Page page = Page::Combats;
	struct QGroup { std::string id, name; std::vector<std::size_t> events; };
	std::vector<HistoryEntry> entries, graph_entries;
	std::vector<HistoryRosterSnapshot> roster;
	std::vector<HistoryGuildSnapshot> guild;
	struct QCombat { std::int64_t id, started_at; };
	std::vector<QCombat> q_combats;
	std::int64_t q_combat_id = 0;
	std::vector<HistoryQFailure> failures;
	std::vector<QGroup> q_groups;
	std::vector<std::size_t> q_event_offsets;
	struct Upload
	{
		std::optional<HistoryGuildSnapshot> guild;
		std::optional<HistoryQFailure> q;
		std::optional<SiteSyncContext> context;
		std::string space, error;
		std::wstring result;
		std::atomic_bool done{false};
	};
	std::shared_ptr<Upload> upload;
	bool upload_confirming = false;

	template<class Work>
	void launch_upload(const std::shared_ptr<Upload> &job, Work work)
	{
		if (!SetTimer(hwnd, SITE_UPLOAD_TIMER, 100, nullptr)) throw std::runtime_error("Не удалось запустить ожидание ответа сайта.");
		job->done.store(false, std::memory_order_relaxed);
		try
		{
			std::thread([job, work] {
				try { work(*job); }
				catch (const std::exception &error) { job->error = error.what(); }
				catch (...) { job->error = "Неизвестная ошибка отправки."; }
				job->done.store(true, std::memory_order_release);
			}).detach();
		}
		catch (...) { KillTimer(hwnd, SITE_UPLOAD_TIMER); update_upload_buttons(); throw; }
		upload = job;
		update_upload_buttons();
	}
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
	int layout_width = -1;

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
		const auto control = child(L"COMBOBOX", label, CBS_DROPDOWNLIST | CBS_HASSTRINGS | CBS_OWNERDRAWFIXED | WS_VSCROLL | WS_TABSTOP, id);
		SendMessageW(control, CB_SETITEMHEIGHT, 0, scale(23));
		SendMessageW(control, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), scale(20));
		return control;
	}

	HWND nick_edit(int id)
	{
		const auto edit = child(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP | WS_BORDER, id);
		SendMessageW(edit, EM_SETLIMITTEXT, 128, 0);
		SendMessageW(edit, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"Фильтр участников…"));
		return edit;
	}

	HWND section(const wchar_t *title)
	{
		const auto label = child(L"STATIC", title, SS_NOPREFIX);
		if (heading_font) SendMessageW(label, WM_SETFONT, reinterpret_cast<WPARAM>(heading_font), FALSE);
		return label;
	}

	HWND button(const wchar_t *title, int id)
	{
		const auto handle = child(L"BUTTON", title, BS_OWNERDRAW | WS_TABSTOP, id);
		SetWindowSubclass(handle, button_hover, 2, 0);
		return handle;
	}

	template<std::size_t N>
	void fit_columns(HWND list, const Column (&columns)[N], int width, std::size_t stretch, int cap = INT_MAX)
	{
		int baseline = 0;
		for (const auto &column : columns) baseline += scale(column.width);
		// Reserve a vertical scrollbar before rows arrive so adding history never shifts columns.
		const int spare = (std::max)(0, width - scale(22) - baseline);
		ListView_SetColumnWidth(list, static_cast<int>(stretch), scale(columns[stretch].width) + (std::min)(spare, cap));
	}

	template<std::size_t N>
	HWND table(int id, const Column (&columns)[N])
	{
		const auto list = child(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_SHAREIMAGELISTS | WS_TABSTOP | WS_BORDER, id);
		const bool has_weapons = id == PARTICIPANTS || id == ROSTER_MEMBERS || id == GUILD_MEMBERS || id == Q_PLAYERS || id == Q_EVENTS;
		if (has_weapons)
		{
			table_sorts[list].weapon_column = id == ROSTER_MEMBERS ? 3 : static_cast<int>(N) - 1;
			SetWindowSubclass(list, weapon_pointer, 5, reinterpret_cast<DWORD_PTR>(hwnd));
		}
		if (row_spacing) ListView_SetImageList(list, row_spacing, LVSIL_SMALL);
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

	void clear_rows(HWND list)
	{
		if (tooltip_list == list) weapon_hover(nullptr, 0);
		ListView_DeleteAllItems(list);
		table_sorts[list].rows.clear();
		table_sorts[list].weapons.clear();
	}

	static int CALLBACK compare_items(LPARAM lhs, LPARAM rhs, LPARAM context)
	{
		const auto &sort = *reinterpret_cast<const TableSort *>(context);
		const auto column = static_cast<std::size_t>(sort.column);
		const auto &a = sort.rows[static_cast<std::size_t>(lhs)][column];
		const auto &b = sort.rows[static_cast<std::size_t>(rhs)][column];
		int order = 0;
		if (const auto *name = std::get_if<std::wstring>(&a))
		{
			const auto comparison = CompareStringOrdinal(name->c_str(), -1, std::get<std::wstring>(b).c_str(), -1, TRUE);
			order = comparison == CSTR_LESS_THAN ? -1 : comparison == CSTR_GREATER_THAN ? 1 : 0;
		}
		else order = a < b ? -1 : b < a ? 1 : 0;
		return order ? (sort.descending ? -order : order) : lhs < rhs ? -1 : lhs > rhs ? 1 : 0;
	}

	void apply_sort(HWND list)
	{
		auto &sort = table_sorts[list];
		if (sort.column >= 0 && !sort.rows.empty())
			ListView_SortItems(list, compare_items, reinterpret_cast<LPARAM>(&sort));
	}

	static int row_identity(HWND list, int row)
	{
		if (row < 0) return -1;
		LVITEMW item{};
		item.mask = LVIF_PARAM;
		item.iItem = row;
		return SendMessageW(list, LVM_GETITEMW, 0, reinterpret_cast<LPARAM>(&item)) ? static_cast<int>(item.lParam) : -1;
	}

	static int selected_identity(HWND list)
	{
		return row_identity(list, ListView_GetNextItem(list, -1, LVNI_SELECTED));
	}

	void add_row(HWND list, int index, std::initializer_list<std::wstring> cells, std::initializer_list<SortKey> keys, WeaponPair weapons = {})
	{
		auto &state = table_sorts[list];
		if (state.rows.size() <= static_cast<std::size_t>(index)) state.rows.resize(static_cast<std::size_t>(index) + 1);
		state.rows[index].assign(keys);
		if (state.weapon_column >= 0)
		{
			if (state.weapons.size() <= static_cast<std::size_t>(index)) state.weapons.resize(static_cast<std::size_t>(index) + 1);
			state.weapons[index] = weapons;
		}
		LVITEMW item{};
		item.mask = LVIF_TEXT | LVIF_PARAM;
		item.iItem = index;
		item.lParam = index;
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
		const int index = selected_identity(combats);
		return index >= 0 && static_cast<std::size_t>(index) < entries.size() ? &entries[static_cast<std::size_t>(index)] : nullptr;
	}

	const HistoryGuildSnapshot *selected_guild() const
	{
		const int index = selected_identity(guild_snapshots);
		return index >= 0 && static_cast<std::size_t>(index) < guild.size() ? &guild[static_cast<std::size_t>(index)] : nullptr;
	}

	void refresh_extra()
	{
		try
		{
			if (page == Page::Roster)
			{
				const int previous = selected_identity(snapshots);
				// Follow the newest snapshot unless the user is browsing an older one.
				const auto keep = previous > 0 && static_cast<std::size_t>(previous) < roster.size() ? roster[previous].id : 0;
				roster = readRosterHistory();
				std::sort(roster.begin(), roster.end(), [](const auto &a, const auto &b) {
					return a.recorded_at != b.recorded_at ? a.recorded_at > b.recorded_at : a.id > b.id;
				});
				rebuilding = true;
				clear_rows(snapshots);
				int select = 0;
				for (std::size_t i = 0; i < roster.size() && i < INT_MAX; ++i)
				{
					const auto &snapshot = roster[i];
					add_row(snapshots, static_cast<int>(i), {std::to_wstring(snapshot.id), local_time(snapshot.recorded_at), amount(snapshot.members.size()), snapshot.is_raid ? L"Рейд" : L"Пати"},
						{snapshot.id, snapshot.recorded_at, static_cast<std::uint64_t>(snapshot.members.size()), std::wstring(snapshot.is_raid ? L"Рейд" : L"Пати")});
					if (snapshot.id == keep) select = static_cast<int>(i);
				}
				apply_sort(snapshots);
				select_row(snapshots, select);
				rebuilding = false;
				select_extra(SNAPSHOTS);
				set_status(roster.empty() ? L"Пока нет сохранённых снимков состава." : L"Снимков состава: " + amount(roster.size()));
			} else if (page == Page::Guild)
			{
				const auto *previous = selected_guild();
				const auto keep = previous && previous != &guild.front() ? previous->id : 0;
				guild = readGuildHistory();
				std::sort(guild.begin(), guild.end(), [](const auto &a, const auto &b) {
					return a.recorded_at != b.recorded_at ? a.recorded_at > b.recorded_at : a.id > b.id;
				});
				rebuilding = true;
				clear_rows(guild_snapshots);
				int select = 0;
				for (std::size_t i = 0; i < guild.size() && i < INT_MAX; ++i)
				{
					const auto &snapshot = guild[i];
					add_row(guild_snapshots, static_cast<int>(i), {std::to_wstring(snapshot.id), local_time(snapshot.recorded_at), amount(snapshot.members.size())},
						{snapshot.id, snapshot.recorded_at, static_cast<std::uint64_t>(snapshot.members.size())});
					if (snapshot.id == keep) select = static_cast<int>(i);
				}
				apply_sort(guild_snapshots);
				select_row(guild_snapshots, select);
				rebuilding = false;
				select_extra(GUILD_SNAPSHOTS);
			} else if (page == Page::Q)
			{
				load_failures();
				populate_q_combats();
				rebuild_q();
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

	void populate_q_combats()
	{
		q_combats.clear();
		SendMessageW(q_combat, CB_RESETCONTENT, 0, 0);
		int select = 0;
		for (const auto &entry : readHistory())
		{
			const auto &combat = entry.combat;
			const auto label = L"Бой №" + std::to_wstring(entry.id) + L" · " + local_time(combat.started_at) + L" · " +
				elapsed_label((std::max)(std::int64_t{0}, combat.duration_ms), 1);
			const auto row = SendMessageW(q_combat, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
			if (row < 0) break;
			q_combats.push_back({entry.id, combat.started_at});
			if (entry.id == q_combat_id) select = static_cast<int>(row);
		}
		SendMessageW(q_combat, CB_SETCURSEL, q_combats.empty() ? static_cast<WPARAM>(-1) : static_cast<WPARAM>(select), 0);
	}

	const QCombat *selected_q_combat() const
	{
		const auto index = combo_selection(q_combat);
		return index < 0 || static_cast<std::size_t>(index) >= q_combats.size() ? nullptr : &q_combats[index];
	}

	std::wstring q_time(std::int64_t time) const
	{
		const auto *combat = combo_selection(q_scope) == 1 ? selected_q_combat() : nullptr;
		if (!combat) return local_time(time);
		// Use unsigned differences for arbitrary int64 values from SQLite.
		const bool before = time < combat->started_at;
		const auto elapsed = before ? static_cast<std::uint64_t>(combat->started_at) - static_cast<std::uint64_t>(time) :
			static_cast<std::uint64_t>(time) - static_cast<std::uint64_t>(combat->started_at);
		return (before ? L"−" : L"+") + elapsed_label(static_cast<std::int64_t>((std::min)(elapsed, static_cast<std::uint64_t>(INT64_MAX))), 3);
	}

	void rebuild_q()
	{
		const bool for_battle = combo_selection(q_scope) == 1;
		const auto *combat = selected_q_combat();
		if (combat) q_combat_id = combat->id;
		EnableWindow(q_combat, for_battle && !q_combats.empty());
		const auto heading = [](HWND list, int index, wchar_t *title) {
			LVCOLUMNW col{};
			col.mask = LVCF_TEXT;
			col.pszText = title;
			ListView_SetColumn(list, index, &col);
		};
		heading(q_players, 2, const_cast<wchar_t *>(for_battle ? L"Последнее от старта" : L"Последнее событие"));
		heading(q_events, 0, const_cast<wchar_t *>(for_battle ? L"От начала боя" : L"Дата (местное время)"));
		const int previous = selected_identity(q_players);
		const auto keep = previous >= 0 && static_cast<std::size_t>(previous) < q_groups.size() ? q_groups[previous].id : std::string{};
		std::map<std::string, QGroup> grouped;
		std::size_t shown = 0;
		for (std::size_t i = 0; i < failures.size(); ++i)
		{
			const auto &event = failures[i];
			if (for_battle && (!combat || event.battle_id != combat->id)) continue;
			++shown;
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
		clear_rows(q_players);
		int select = 0;
		for (std::size_t i = 0; i < q_groups.size() && i < INT_MAX; ++i)
		{
			const auto &group = q_groups[i];
			const auto &latest = failures[group.events.front()];
			const auto name = player_name(group.name, latest.participant_id);
			const auto weapons = historyWeaponPair(latest.first_weapon, latest.second_weapon);
			add_row(q_players, static_cast<int>(i), {name, amount(group.events.size()),
				q_time(latest.occurred_at), wide(latest.participant_id), weapons},
				{name, static_cast<std::uint64_t>(group.events.size()), latest.occurred_at, sort_id(latest.participant_id), weapons}, {latest.first_weapon, latest.second_weapon});
			if (group.id == keep) select = static_cast<int>(i);
		}
		apply_sort(q_players);
		select_row(q_players, select);
		rebuilding = false;
		select_extra(Q_PLAYERS);
		if (for_battle && !combat) set_status(L"Нет завершённых боёв для выбора.");
		else if (for_battle && !shown) set_status(L"Нет событий, привязанных к этому бою. Записи без связи — в «Все события».");
		else if (!shown) set_status(L"Пока нет записей о неудачных Q.");
		else set_status((for_battle ? L"Бой №" + std::to_wstring(combat->id) + L" · " : L"Все события · ") +
			L"неудачных Q: " + amount(shown) + L" · игроков: " + amount(q_groups.size()));
	}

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
		const int previous_legend = selected_identity(graph_legend);
		const auto selected_id = previous_legend >= 0 && static_cast<std::size_t>(previous_legend) < graph_series.size() ? graph_series[previous_legend].id : std::string{};
		graph_series.clear();
		hover_point = pinned_point = {-1, -1};
		clear_rows(graph_legend);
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
			int keep = -1;
			std::map<std::wstring, unsigned> repeats;
			for (const auto &series : graph_series) ++repeats[series.name];
			for (std::size_t i = 0; i < graph_series.size(); ++i)
			{
				auto &series = graph_series[i];
				if (series.points.back().elapsed_ms < graph_duration_ms)
					series.points.push_back({graph_duration_ms, value_at(totals[i], graph_duration_ms)});
				const auto label = std::to_wstring(i + 1) + L"  ■  " + series.name +
					(repeats[series.name] > 1 || series.name == L"Ник не получен" ? L" · " + wide(series.id) : L"");
				const auto result = metric == 1 ? compact_dps(totals[i], graph_duration_ms) : compact_amount(totals[i]);
				const SortKey result_key = metric == 1 ? SortKey{sort_rate(totals[i], graph_duration_ms)} : SortKey{totals[i]};
				add_row(graph_legend, static_cast<int>(i), {label, result}, {series.name, result_key});
				if (series.id == selected_id) keep = static_cast<int>(i);
			}
			apply_sort(graph_legend);
			select_row(graph_legend, keep);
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
		{
			const int selected = selected_identity(graph_legend);
			if (selected >= 0 && static_cast<std::size_t>(selected) < graph_series.size())
			{
				const auto &line = graph_series[selected];
				set_text(graph_detail, L"Выделен: " + line.name + L"  ·  Итог: " + compact_amount(line.points.back().value, graph_metric_index == 1));
			}
			else set_text(graph_detail, graph_series.empty() ? L"" : L"Выберите игрока в легенде или наведите на точку графика.");
		}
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

	static void select_row(HWND list, int identity)
	{
		if (identity < 0) return;
		LVFINDINFOW find{};
		find.flags = LVFI_PARAM;
		find.lParam = identity;
		const int index = static_cast<int>(SendMessageW(list, LVM_FINDITEMW, static_cast<WPARAM>(-1), reinterpret_cast<LPARAM>(&find)));
		if (index < 0) return;
		ListView_SetItemState(list, index, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
		ListView_EnsureVisible(list, index, FALSE);
	}

	void set_status(const std::wstring &text) { set_text(status, text); }

	void rebuild(std::int64_t keep)
	{
		rebuilding = true;
		clear_rows(combats);
		EnableWindow(export_all, !entries.empty());
		const std::size_t limit = (std::min)(entries.size(), static_cast<std::size_t>(INT_MAX));
		int select = 0;
		for (std::size_t i = 0; i < limit; ++i)
		{
			const auto &entry = entries[i];
			const auto &combat = entry.combat;
			const auto total = totals(combat);
			add_row(combats, static_cast<int>(i), {std::to_wstring(entry.id), local_time(combat.started_at), duration(combat.duration_ms),
				compact_amount(total.damage()), compact_dps(total.damage(), combat.duration_ms), reason_label(combat.end_reason)},
				{entry.id, combat.started_at, combat.duration_ms, total.damage(), sort_rate(total.damage(), combat.duration_ms), reason_label(combat.end_reason)});
			if (entry.id == keep) select = static_cast<int>(i);
		}
		apply_sort(combats);
		select_row(combats, select);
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
			if (window && window->erase_background(reinterpret_cast<HDC>(wparam))) return TRUE;
			break;
		case WM_CTLCOLORLISTBOX:
		case WM_CTLCOLOREDIT:
			if (window)
				if (const auto brush = window->edit_color(reinterpret_cast<HDC>(wparam))) return brush;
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
				if (window->draw_graph(item) || window->draw_button(item) || window->draw_combo(item)) return TRUE;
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
				if (notify && notify->code == LVN_COLUMNCLICK)
				{
					window->column_click(notify->hwndFrom, reinterpret_cast<const NMLISTVIEW *>(lparam)->iSubItem);
					return 0;
				}
				if (notify && notify->code == NM_CUSTOMDRAW)
				{
					auto &draw = *reinterpret_cast<NMLVCUSTOMDRAW *>(lparam);
					return notify->idFrom == GRAPH_LEGEND ? window->draw_legend(draw) : window->draw_weapons(draw);
				}
				if (notify && notify->code == LVN_ITEMCHANGED &&
					(notify->idFrom == COMBATS || notify->idFrom == SNAPSHOTS || notify->idFrom == GUILD_SNAPSHOTS || notify->idFrom == Q_PLAYERS || notify->idFrom == Q_EVENTS || notify->idFrom == GRAPH_LEGEND))
				{
					const auto *item = reinterpret_cast<const NMLISTVIEW *>(lparam);
					if ((item->uChanged & LVIF_STATE) && ((item->uOldState ^ item->uNewState) & LVIS_SELECTED))
					{
						if (notify->idFrom == COMBATS) window->on_selection();
						else if (notify->idFrom == GRAPH_LEGEND) window->highlight_legend();
						else if (notify->idFrom == Q_EVENTS) window->update_upload_buttons();
						else window->select_extra(notify->idFrom);
					}
				}
			}
			break;
		case WM_TIMER:
			if (window && wparam == SITE_UPLOAD_TIMER) { window->poll_site_upload(); return 0; }
			break;
		case RELOAD_HISTORY:
			if (window && !finish_pending) window->refresh();
			return 0;
		case BATCH_FINISHED:
			if (window) window->batch_finished(wparam != 0);
			return 0;
		case WM_ACTIVATE:
			if (window && LOWORD(wparam) == WA_INACTIVE) window->weapon_hover(nullptr, 0);
			break;
		case WEAPON_POINTER:
			if (window) window->weapon_hover(reinterpret_cast<HWND>(wparam), lparam);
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
				case TAB_Q: window->open_q(false); return 0;
				case Q_FROM_COMBAT: window->open_q(true); return 0;
				case Q_SCOPE:
				case Q_COMBAT:
					if (HIWORD(wparam) == CBN_SELCHANGE) window->change_q_scope();
					return 0;
				case TAB_GRAPH: window->set_page(Page::Graph); return 0;
				case TAB_GUILD: window->set_page(Page::Guild); return 0;
				case RELOAD: window->refresh(); return 0;
				case EXPORT_ROSTER: window->export_roster(); return 0;
				case EXPORT_GUILD: window->export_guild_menu(); return 0;
				case GUILD_SEARCH:
					if (HIWORD(wparam) == EN_CHANGE) window->select_extra(GUILD_SNAPSHOTS, true);
					return 0;
				case GUILD_ONLINE:
					if (HIWORD(wparam) == CBN_SELCHANGE) window->select_extra(GUILD_SNAPSHOTS, true);
					return 0;
				case PLAYER_SEARCH:
					if (HIWORD(wparam) == EN_CHANGE) window->on_selection(true);
					return 0;
				case SEND_GUILD: window->start_site_upload(true); return 0;
				case SEND_Q: window->start_site_upload(false); return 0;
				case SITE_SETTINGS:
					if (IsWindowEnabled(GetDlgItem(hwnd, SITE_SETTINGS))) openSiteSyncSettings(hwnd);
					return 0;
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

void writeGuildCsv(const std::filesystem::path &destination, const HistoryGuildSnapshot &snapshot, bool for_site)
{
	check_export_path(destination);
	ExportFile file(destination);
	if (for_site) file.write("nickname,activity_points\r\n");
	else file.write("\xef\xbb\xbf" "nickname;contribution;activity_points;online;last_activity_utc;weapon_class\r\n");
	for (const auto &member : snapshot.members)
	{
		std::string line;
		if (for_site)
		{
			// Importers need the exact nickname; quote structural CSV characters only.
			if (member.name.find_first_of(",\"\r\n") == std::string::npos) line = member.name;
			else add_csv_cell(line, member.name);
			line += ',';
			line += std::to_string(member.activity_points);
		}
		else
		{
			add_csv_cell(line, member.name, true);
			add_csv_cell(line, std::to_string(member.contribution));
			add_csv_cell(line, std::to_string(member.activity_points));
			add_csv_cell(line, member.online ? "1" : "0");
			add_csv_cell(line, member.last_activity_ms > 0 ? utc_text(member.last_activity_ms) : std::string{});
			add_csv_cell(line, historyWeaponPairUtf8(member.first_weapon, member.second_weapon));
		}
		file.write(line + "\r\n");
	}
	file.commit(destination);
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
