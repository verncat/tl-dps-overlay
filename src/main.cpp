#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <shellapi.h>

#include "packet.h"
#include "capture.h"
#include "decode.h"
#include "discovery.h"
#include "firewall.h"
#include "framing.h"
#include "history.h"
#include "npcap.h"
#include "overlay.h"
#include "protocol.h"
#include "stream.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <exception>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace
{
using Clock = std::chrono::steady_clock;
constexpr std::uint16_t PREFERRED_GAME_PORT = 11000;
constexpr auto REPAINT_EVERY = std::chrono::milliseconds(100);
constexpr auto CAPTURE_TIMEOUT = std::chrono::seconds(10);
constexpr DWORD PROCESS_EXIT_TIMEOUT_MS = 5000;
constexpr DWORD STARTUP_TIMEOUT_MS = 15000;
using dps::BufferedPacket;

// Missing packets, rather than Windows-only rules, determine capture failure.
constexpr char RAW_NO_TRAFFIC_MESSAGE[] = "Нет данных от игры.\nПроверьте настройки брандмауэра.";

bool has_administrator_rights()
{
	alignas(SID) BYTE administrators_sid[SECURITY_MAX_SID_SIZE];
	DWORD sid_size = sizeof(administrators_sid);
	const BOOL sid_created = CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, administrators_sid, &sid_size);
	BOOL is_administrator = FALSE;

	return sid_created && CheckTokenMembership(nullptr, administrators_sid, &is_administrator) && is_administrator;
}

[[noreturn]] void fail(const char *operation, unsigned long code)
{
	throw std::runtime_error(std::string(operation) + ": ошибка Windows " + std::to_string(code) + ".");
}

struct Handle
{
	HANDLE value = INVALID_HANDLE_VALUE;
	explicit Handle(HANDLE handle)
		: value(handle)
	{
	}
	~Handle()
	{
		if (value != INVALID_HANDLE_VALUE)
		{
			CloseHandle(value);
		}
	}
	Handle(const Handle &) = delete;
	Handle &operator=(const Handle &) = delete;
};

struct StartupGuard
{
	Handle mutex{CreateMutexW(nullptr, FALSE, L"Local\\overlay_window_startup")};

	StartupGuard()
	{
		if (!mutex.value)
		{
			fail("Синхронизация запуска", GetLastError());
		}

		const DWORD waited = WaitForSingleObject(mutex.value, STARTUP_TIMEOUT_MS);

		if (waited != WAIT_OBJECT_0 && waited != WAIT_ABANDONED)
		{
			fail("Ожидание запуска предыдущего экземпляра", waited == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError());
		}
	}

	~StartupGuard()
	{
		ReleaseMutex(mutex.value);
	}
};

bool is_overlay_window(HWND window, DWORD pid)
{
	wchar_t name[256]{};
	DWORD owner = 0;
	GetWindowThreadProcessId(window, &owner);
	constexpr LONG_PTR REQUIRED_STYLE = WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;

	return owner == pid && GetClassNameW(window, name, static_cast<int>(std::size(name))) && std::wcscmp(name, dps::OVERLAY_WINDOW_CLASS) == 0 && (GetWindowLongPtrW(window, GWL_EXSTYLE) & REQUIRED_STYLE) == REQUIRED_STYLE;
}

struct OverlayWindows
{
	std::vector<std::pair<DWORD, HWND>> owners;
	std::exception_ptr error;
};

BOOL CALLBACK collect_overlay_window(HWND window, LPARAM context)
{
	DWORD pid = 0;
	GetWindowThreadProcessId(window, &pid);

	if (pid && is_overlay_window(window, pid))
	{
		auto &windows = *reinterpret_cast<OverlayWindows *>(context);

		try
		{
			windows.owners.emplace_back(pid, window);
		} catch (...)
		{
			// C++ exceptions must not cross a Win32 enumeration callback.
			windows.error = std::current_exception();
			return FALSE;
		}
	}

	return TRUE;
}

std::wstring process_image_path(HANDLE process)
{
	std::wstring path(32768, L'\0'); // Extended-length Windows paths need more than MAX_PATH.
	DWORD length = static_cast<DWORD>(path.size());

	if (!QueryFullProcessImageNameW(process, 0, path.data(), &length))
	{
		fail("Путь процесса", GetLastError());
	}

	path.resize(length);

	return path;
}

FILETIME process_creation_time(HANDLE process)
{
	FILETIME created{}, exited{}, kernel{}, user{};

	if (!GetProcessTimes(process, &created, &exited, &kernel, &user))
	{
		fail("Время запуска процесса", GetLastError());
	}

	return created;
}

bool stop_previous_instances()
{
	const DWORD current_pid = GetCurrentProcessId();
	const auto current_path = process_image_path(GetCurrentProcess());
	const auto current_name = std::filesystem::path(current_path).filename().wstring();
	const auto current_created = process_creation_time(GetCurrentProcess());
	DWORD current_session = 0;

	if (!ProcessIdToSessionId(current_pid, &current_session))
	{
		fail("Сеанс процесса", GetLastError());
	}

	OverlayWindows windows;

	if (!EnumWindows(collect_overlay_window, reinterpret_cast<LPARAM>(&windows)))
	{
		if (windows.error)
		{
			std::rethrow_exception(windows.error);
		}

		fail("Список окон оверлея", GetLastError());
	}

	Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));

	if (snapshot.value == INVALID_HANDLE_VALUE)
	{
		fail("Список процессов", GetLastError());
	}

	PROCESSENTRY32W entry{};
	entry.dwSize = sizeof(entry);

	if (!Process32FirstW(snapshot.value, &entry))
	{
		fail("Чтение списка процессов", GetLastError());
	}

	do
	{
		const auto named_window = std::find_if(windows.owners.begin(), windows.owners.end(), [&](const auto &owner) {
			return owner.first == entry.th32ProcessID && is_overlay_window(owner.second, owner.first);
		});

		if (entry.th32ProcessID == current_pid || (named_window == windows.owners.end() && _wcsicmp(entry.szExeFile, current_name.c_str()) != 0))
		{
			continue;
		}

		DWORD session = 0;

		if (!ProcessIdToSessionId(entry.th32ProcessID, &session))
		{
			const DWORD error = GetLastError();

			if (error == ERROR_INVALID_PARAMETER)
			{
				continue; // The process exited after the snapshot.
			}

			fail("Сеанс процесса", error);
		}

		if (session != current_session)
		{
			continue;
		}

		Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, entry.th32ProcessID));

		if (!process.value)
		{
			const DWORD error = GetLastError();

			if (error == ERROR_INVALID_PARAMETER)
			{
				continue;
			}

			fail("Открытие предыдущего экземпляра", error);
		}

		try
		{
			const bool same_path = _wcsicmp(process_image_path(process.value).c_str(), current_path.c_str()) == 0;
			const bool same_overlay = named_window != windows.owners.end() && is_overlay_window(named_window->second, entry.th32ProcessID);

			if (!same_path && !same_overlay)
			{
				continue;
			}

			const auto created = process_creation_time(process.value);
			const LONG order = CompareFileTime(&created, &current_created);

			// Concurrent launches must not kill a newer copy. PID breaks equal-time ties.
			if (order > 0 || (order == 0 && entry.th32ProcessID > current_pid))
			{
				return false; // A later launch already owns the overlay.
			}

			if (!TerminateProcess(process.value, 0))
			{
				fail("Завершение предыдущего экземпляра", GetLastError());
			}
		} catch (const std::exception &)
		{
			// An exiting process can reject queries/termination before its handle signals.
			if (WaitForSingleObject(process.value, PROCESS_EXIT_TIMEOUT_MS) != WAIT_OBJECT_0)
			{
				throw;
			}
		}

		// TerminateProcess is asynchronous: do not create a new overlay before exit.
		const DWORD waited = WaitForSingleObject(process.value, PROCESS_EXIT_TIMEOUT_MS);

		if (waited != WAIT_OBJECT_0)
		{
			fail("Ожидание завершения предыдущего экземпляра", waited == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError());
		}
	} while (Process32NextW(snapshot.value, &entry));

	if (GetLastError() != ERROR_NO_MORE_FILES)
	{
		fail("Чтение списка процессов", GetLastError());
	}

	return true;
}

struct Winsock
{
	Winsock()
	{
		WSADATA data{};
		const int error = WSAStartup(MAKEWORD(2, 2), &data);

		if (error)
		{
			fail("Запуск сетевой подсистемы", error);
		}
	}
	~Winsock()
	{
		WSACleanup();
	}
	Winsock(const Winsock &) = delete;
	Winsock &operator=(const Winsock &) = delete;
};

struct Socket
{
	SOCKET value = socket(AF_INET, SOCK_RAW, IPPROTO_IP);
	Socket()
	{
		if (value == INVALID_SOCKET)
		{
			const auto error = WSAGetLastError();

			if (error == WSAEACCES)
			{
				throw std::runtime_error("Запустите оверлей от имени администратора.");
			}

			fail("Создание сокета", error);
		}
	}
	~Socket()
	{
		closesocket(value);
	}
	Socket(const Socket &) = delete;
	Socket &operator=(const Socket &) = delete;
};

// Presents a raw socket to the decoder as a PacketSource. The SOCKET is owned by
// the caller's `Socket`, which outlives the source.
struct RawSocketSource final: dps::PacketSource
{
	SOCKET socket_value;

	explicit RawSocketSource(SOCKET value)
		: socket_value(value)
	{
	}

	std::size_t receive(std::span<std::uint8_t> buffer) override
	{
		const int length = recv(socket_value, reinterpret_cast<char *>(buffer.data()), static_cast<int>(buffer.size()), 0);

		if (length == SOCKET_ERROR)
		{
			const auto error = WSAGetLastError();

			if (error != WSAETIMEDOUT)
			{
				fail("Приём пакетов", error);
			}

			return 0;
		}

		return static_cast<std::size_t>(length);
	}
};

struct Options
{
	std::filesystem::path messages;
	std::filesystem::path raw;
};

Options parse_options(int argc, char **argv)
{
	Options options;

	for (int i = 1; i < argc; ++i)
	{
		const std::string_view arg = argv[i];

		if (arg == "--log" || arg == "--raw")
		{
			if (i + 1 == argc || !argv[i + 1][0])
			{
				throw std::runtime_error("Укажите путь к файлу после " + std::string(arg) + ".");
			}

			const std::string_view utf8 = argv[++i];
			std::filesystem::path *target = arg == "--log" ? &options.messages : &options.raw;
			*target = std::u8string(utf8.begin(), utf8.end());
		} else
		{
			throw std::runtime_error("Неизвестный параметр: " + std::string(arg) + ".\nДоступны: --log FILE.log, --raw FILE.pcap.");
		}
	}

	return options;
}

// Local time lets the log be correlated with actions in the game.
std::string wall_clock_ms()
{
	const auto now = std::chrono::system_clock::now();
	const auto time = std::chrono::system_clock::to_time_t(now);
	std::tm local{};
	localtime_s(&local, &time);
	const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
							now.time_since_epoch())
							.count() %
						1000;
	char buffer[16];
	std::snprintf(buffer, sizeof(buffer), "%02d:%02d:%02d.%03d", local.tm_hour, local.tm_min, local.tm_sec, static_cast<int>(millis));

	return buffer;
}

HANDLE open_log(const std::filesystem::path &path, const char *operation)
{
	if (path.empty())
	{
		return INVALID_HANDLE_VALUE;
	}

	const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);

	if (file == INVALID_HANDLE_VALUE)
	{
		fail(operation, GetLastError());
	}

	return file;
}

constexpr char HEX_DIGITS[] = "0123456789abcdef";

struct FieldLevel
{
	std::vector<dps::ProtoField> fields;
	std::size_t next = 0;
};

void append_hex(std::string &out, std::span<const std::uint8_t> bytes)
{
	for (const auto byte : bytes)
	{
		out += HEX_DIGITS[byte >> 4];
		out += HEX_DIGITS[byte & 0x0f];
	}
}

void append_field_string(std::string &out, std::span<const std::uint8_t> bytes)
{
	const std::string_view text(reinterpret_cast<const char *>(bytes.data()), bytes.size());
	out += '"';

	for (std::size_t i = 0; i < text.size(); ++i)
	{
		const char ch = text[i];

		// A Unicode line separator must not split a log entry in a text reader.
		if (ch == '\xe2' && text.substr(i, 2) == "\xe2\x80" && i + 2 < text.size() && (text[i + 2] == '\xa8' || text[i + 2] == '\xa9'))
		{
			out += text[i + 2] == '\xa8' ? "\\u2028" : "\\u2029";
			i += 2;
			continue;
		}

		if (ch == '"' || ch == '\\')
		{
			out += '\\';
		}

		out += ch;
	}

	out += '"';
}

void append_fields(std::string &out, std::span<const std::uint8_t> body, std::vector<FieldLevel> &levels)
{
	const auto open_fields = [&](std::span<const std::uint8_t> bytes, std::size_t depth) {
		if (depth == levels.size())
		{
			levels.emplace_back();
		}

		auto &level = levels[depth];
		level.fields.clear();
		level.next = 0;

		if (!dps::parseProtobuf(bytes, level.fields))
		{
			return false;
		}

		out += '{';

		return true;
	};

	if (!open_fields(body, 0))
	{
		out += "unparsed[";
		append_hex(out, body);
		out += ']';
		return;
	}

	// Nested messages can be deep enough to exhaust the call stack.
	std::size_t depth = 0;

	while (true)
	{
		auto &level = levels[depth];

		if (level.next == level.fields.size())
		{
			out += '}';

			if (depth == 0)
			{
				return;
			}

			--depth;
			continue;
		}

		if (level.next != 0)
		{
			out += ' ';
		}

		const auto field = level.fields[level.next++];
		out += std::to_string(field.number);
		out += '=';

		if (field.wire != 2)
		{
			out += std::to_string(field.varint);
			continue;
		}

		if (dps::plausibleEntityName(field.bytes))
		{
			append_field_string(out, field.bytes);
			continue;
		}

		// Without a schema, a length-delimited field may contain opaque bytes.
		if (!field.bytes.empty() && open_fields(field.bytes, depth + 1))
		{
			++depth;
			continue;
		}

		out += "bytes[";
		append_hex(out, field.bytes);
		out += ']';
	}
}

class MessageLog
{
public:
	const std::string &error() const
	{
		return recording_error;
	}

	explicit MessageLog(const std::filesystem::path &path)
		: file(open_log(path, "Создание журнала"))
	{
	}

	void writeFrames(std::span<const dps::Frame> frames)
	{
		if (!enabled() || frames.empty())
		{
			return;
		}

		const auto timestamp = wall_clock_ms();
		std::vector<FieldLevel> levels;
		std::string line;

		for (const auto &frame : frames)
		{
			line = timestamp;
			line += "\t0x";

			for (int shift = 12; shift >= 0; shift -= 4)
			{
				line += HEX_DIGITS[(frame.opcode >> shift) & 0x0f];
			}

			line += '\t';
			append_fields(line, frame.body, levels);
			line += '\n';

			if (!append(line, timestamp))
			{
				return;
			}
		}

		flush();
	}

	void captureEvent(std::string_view event, std::string_view detail = {})
	{
		if (!enabled())
		{
			return;
		}

		const auto timestamp = wall_clock_ms();
		std::string line = timestamp + "\t# capture ";
		line += event;
		line += '\t';

		for (const char ch : detail)
		{
			line += ch == '\r' || ch == '\n' || ch == '\t' ? ' ' : ch;
		}

		line += '\n';
		append(line, timestamp);
		flush();
	}

private:
	bool enabled() const
	{
		return file.value != INVALID_HANDLE_VALUE && !stopped;
	}

	bool append(std::string_view line, const std::string &timestamp)
	{
		if (!enabled())
		{
			return false;
		}

		constexpr std::size_t MAX_LOG_BYTES = 256 * 1024 * 1024;
		constexpr std::string_view LIMIT_MARKER = "\t# truncated\t256 MiB size limit reached\n";

		if (line.size() > MAX_LOG_BYTES - written - buffer.size() - timestamp.size() - LIMIT_MARKER.size())
		{
			flush();
			stopped = true;
			std::string marker = timestamp;
			marker += LIMIT_MARKER;
			write(marker);
			return false;
		}

		buffer += line;

		if (buffer.size() >= 64 * 1024)
		{
			flush();
		}

		return enabled();
	}

	void flush()
	{
		if (!buffer.empty())
		{
			write(buffer);
			buffer.clear();
		}
	}

	void write(std::string_view line)
	{
		DWORD count = 0;

		if (!WriteFile(file.value, line.data(), static_cast<DWORD>(line.size()), &count, nullptr))
		{
			stopped = true;
			recording_error = "Запись журнала остановлена: ошибка Windows " + std::to_string(GetLastError()) + ".";

			return;
		}

		if (count != line.size())
		{
			stopped = true;
			recording_error = "Запись журнала остановлена: файл записан не полностью.";

			return;
		}

		written += count;
	}

	Handle file;
	std::string buffer;
	std::size_t written = 0;
	bool stopped = false;
	std::string recording_error;
};

class RawPacketLog
{
public:
	const std::string &error() const
	{
		return recording_error;
	}

	explicit RawPacketLog(const std::filesystem::path &path)
		: file(open_log(path, "Создание PCAP"))
	{
		if (file.value != INVALID_HANDLE_VALUE)
		{
			// MSVC Windows targets are little-endian. Link type 228 stores IPv4 headers.
			constexpr std::array<std::uint32_t, 6> PCAP_HEADER{0xa1b2c3d4, 0x00040002, 0, 0, 65535, 228};
			write(std::as_bytes(std::span(PCAP_HEADER)));

			if (!recording_error.empty())
			{
				throw std::runtime_error(recording_error);
			}
		}
	}

	// Returns true once when the next complete packet would exceed the file limit.
	bool writePacket(std::span<const std::uint8_t> packet, std::optional<std::chrono::system_clock::time_point> captured_at = std::nullopt)
	{
		if (file.value == INVALID_HANDLE_VALUE || stopped)
		{
			return false;
		}

		const auto timestamp = captured_at.value_or(std::chrono::system_clock::now()).time_since_epoch();
		const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(timestamp);
		const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(timestamp - seconds);
		const auto length = static_cast<std::uint32_t>(packet.size());
		const std::array<std::uint32_t, 4> header{static_cast<std::uint32_t>(seconds.count()), static_cast<std::uint32_t>(micros.count()), length, length};
		const auto header_bytes = std::as_bytes(std::span(header));
		const auto record_size = header_bytes.size() + packet.size();
		constexpr std::size_t MAX_RAW_BYTES = 256 * 1024 * 1024;

		if (record_size > MAX_RAW_BYTES - written)
		{
			stopped = true;
			return true;
		}

		record.resize(record_size);
		std::memcpy(record.data(), header_bytes.data(), header_bytes.size());
		std::memcpy(record.data() + header_bytes.size(), packet.data(), packet.size());
		write(std::span(record));

		return false;
	}

private:
	void write(std::span<const std::byte> bytes)
	{
		DWORD count = 0;

		if (!WriteFile(file.value, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr))
		{
			stopped = true;
			recording_error = "Запись PCAP остановлена: ошибка Windows " + std::to_string(GetLastError()) + ".";

			return;
		}

		if (count != bytes.size())
		{
			stopped = true;
			recording_error = "Запись PCAP остановлена: файл записан не полностью.";

			return;
		}

		written += count;
	}

	Handle file;
	std::vector<std::byte> record;
	std::size_t written = 0;
	bool stopped = false;
	std::string recording_error;
};

class CombatHistory
{
public:
	const std::string &error() const { return last_error.empty() ? log_error : last_error; }

	void new_capture() { ++capture_generation; }

	bool collect(dps::Decoder &decoder)
	{
		collect_logs(decoder);
		auto archived = decoder.takeArchivedCombat();
		if (!archived)
		{
			return last_error.empty();
		}

		const auto &[snapshot, reason] = *archived;
		try
		{
			dps::HistoryCombat combat;
			combat.started_at = epoch_ms + static_cast<std::int64_t>(snapshot.first_hit * 1000.0);
			combat.ended_at = epoch_ms + static_cast<std::int64_t>(snapshot.last_hit * 1000.0);
			combat.duration_ms = combat.ended_at - combat.started_at;
			combat.end_reason = reason;
			for (const auto &[key, row] : snapshot.participants)
			{
				const auto name = snapshot.names.find(key.char_id);
				const auto equipped = snapshot.weapons.find(key);
				const auto weapons = equipped == snapshot.weapons.end() ? dps::WeaponPair{} : equipped->second;
				combat.participants.push_back({participant_id(key),
					name == snapshot.names.end() ? "#" + std::to_string(key.char_id ? key.char_id : key.entity_id) : name->second,
					row.damage - row.periodic_damage, row.periodic_damage, row.healing, static_cast<std::int64_t>(row.active_seconds * 1000.0),
					weapons.first, weapons.second});
			}

			if (!store)
			{
				store.emplace();
			}
			// Compact high-rate hits into per-player one-second buckets. The
			// point is placed at the last observed event in that bucket.
			std::map<std::pair<dps::CasterKey, std::int64_t>, dps::HistoryTimelineEvent> buckets;
			const auto add = [](std::uint64_t &total, std::uint64_t value) {
				total += (std::min)(value, (std::numeric_limits<std::uint64_t>::max)() - total);
			};
			for (const auto &event : snapshot.timeline)
			{
				const auto ms = (std::max)(std::int64_t{0}, static_cast<std::int64_t>((event.seconds - snapshot.first_hit) * 1000.0 + 0.5));
				auto &row = buckets[{event.player, ms / 1000}];
				row.elapsed_ms = (std::max)(row.elapsed_ms, ms);
				add(row.damage, event.damage);
				add(row.healing, event.healing);
				add(row.q_failures, event.q_failures);
			}
			std::vector<dps::HistoryTimelineEvent> timeline;
			timeline.reserve(buckets.size());
			for (auto &[position, row] : buckets)
			{
				const auto &key = position.first;
				row.participant_id = participant_id(key);
				timeline.push_back(std::move(row));
			}
			std::vector<dps::HistoryQFailure> failures;
			failures.reserve(snapshot.q_failures.size());
			for (const auto &event : snapshot.q_failures) failures.push_back(history_failure(event));
			store->save(combat, timeline, failures);
			last_error.clear();
		} catch (const std::exception &error)
		{
			// The transaction rolled back; the failed archive has no durable ID.
			// Preserve its Q in the journal without guessing a different battle.
			for (const auto &failure : snapshot.q_failures) queue_failure(failure);
			last_error = std::string("Не удалось записать бой в историю: ") + error.what();
			OutputDebugStringA(last_error.c_str());
		}
		return last_error.empty();
	}

	bool close(dps::Decoder &decoder, const char *reason)
	{
		decoder.archiveCombat(reason);
		return collect(decoder);
	}

private:
	const std::int64_t epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
	std::optional<dps::HistoryStore> store;
	std::string last_error, log_error;
	std::uint64_t capture_generation = 0;
	std::vector<dps::HistoryRosterSnapshot> pending_rosters;
	std::vector<dps::HistoryGuildSnapshot> pending_guild;
	std::vector<dps::HistoryQFailure> pending_failures;
	Clock::time_point retry_logs_after{};

	std::string participant_id(const dps::CasterKey &key) const
	{
		if (key.char_id) return "char:" + std::to_string(key.char_id);
		return "entity:" + std::to_string(key.entity_id) + "@" + std::to_string(epoch_ms) + ":" + std::to_string(capture_generation);
	}

	dps::HistoryQFailure history_failure(const dps::Decoder::QFailure &event) const
	{
		return {epoch_ms + static_cast<std::int64_t>(event.seconds * 1000.0), participant_id(event.defender), event.name,
			event.attack_skill_id, event.attack_entity_id, event.attack_cast_id, event.weapons.first, event.weapons.second};
	}

	void queue_failure(const dps::Decoder::QFailure &event)
	{
		if (pending_failures.size() < 4096) pending_failures.push_back(history_failure(event));
	}

	void collect_logs(dps::Decoder &decoder)
	{
		const auto timestamp = [&](double seconds) { return epoch_ms + static_cast<std::int64_t>(seconds * 1000.0); };
		const auto queue_roster = [&](dps::HistoryRosterSnapshot row) {
			// With a prolonged write failure, retain the newest snapshots of *each*
			// kind. A raid burst must not displace unrelated party snapshots.
			const auto same_kind = [&](const auto &other) { return other.is_raid == row.is_raid; };
			if (std::count_if(pending_rosters.begin(), pending_rosters.end(), same_kind) >= 256)
				pending_rosters.erase(std::find_if(pending_rosters.begin(), pending_rosters.end(), same_kind));
			pending_rosters.push_back(std::move(row));
		};
		const auto history_member = [](auto &player, std::uint32_t subgroup) -> dps::HistoryRosterMember {
			return {"char:" + std::to_string(player.char_id), std::move(player.name),
				player.entity_id ? std::to_string(player.entity_id) : std::string{}, player.weapons.first, player.weapons.second, subgroup};
		};
		for (auto &snapshot : decoder.takePartySnapshots())
		{
			dps::HistoryRosterSnapshot row{0, timestamp(snapshot.seconds), {}};
			if (snapshot.group_key) row.group_key = std::to_string(snapshot.group_key);
			row.members.reserve(snapshot.members.size());
			for (auto &player : snapshot.members) row.members.push_back(history_member(player, 0));
			queue_roster(std::move(row));
		}
		for (auto &snapshot : decoder.takeRaidSnapshots())
		{
			dps::HistoryRosterSnapshot row{0, timestamp(snapshot.seconds), {}, true, std::to_string(snapshot.group_key)};
			row.members.reserve(snapshot.members.size());
			for (auto &member : snapshot.members) row.members.push_back(history_member(member.player, member.subgroup));
			queue_roster(std::move(row));
		}
		for (const auto &failure : decoder.takeQFailures()) queue_failure(failure);
		for (auto &snapshot : decoder.takeGuildSnapshots())
		{
			dps::HistoryGuildSnapshot row{0, timestamp(snapshot.seconds), {}};
			row.members.reserve(snapshot.members.size());
			for (auto &member : snapshot.members)
				row.members.push_back({"char:" + std::to_string(member.char_id), std::move(member.name),
					member.contribution, member.activity_points, member.online, member.last_activity_ms, member.weapons.first, member.weapons.second});
			// With a prolonged write failure, keep the newest snapshots available.
			if (pending_guild.size() >= 128) pending_guild.erase(pending_guild.begin());
			pending_guild.push_back(std::move(row));
		}
		if (pending_rosters.empty() && pending_failures.empty() && pending_guild.empty()) return;
		const auto now = Clock::now();
		if (now < retry_logs_after) return;
		try
		{
			if (!store) store.emplace();
			store->saveLogs(pending_rosters, pending_failures);
			pending_rosters.clear();
			pending_failures.clear();
			store->saveGuild(pending_guild);
			pending_guild.clear();
			log_error.clear();
		} catch (const std::exception &error)
		{
			log_error = std::string("Не удалось записать журнал группы, рейда, гильдии или Q: ") + error.what();
			OutputDebugStringA(log_error.c_str());
			retry_logs_after = Clock::now() + std::chrono::seconds(2);
		}
	}
};

void show_recording_errors(const MessageLog &messages, const RawPacketLog &raw, const CombatHistory &history, dps::Overlay &overlay)
{
	std::string error = messages.error();

	if (!raw.error().empty())
	{
		if (!error.empty())
		{
			error += '\n';
		}

		error += raw.error();
	}

	if (!history.error().empty())
	{
		if (!error.empty())
		{
			error += '\n';
		}
		error += history.error();
	}

	overlay.showRecordingError(std::move(error));
}

// The game executable name, XOR-obfuscated so the shipped binary carries no
// contiguous wide literal for it; decoded once per scan at runtime.
std::wstring game_exe_name()
{
	constexpr wchar_t encoded[] = {L'\x0e', L'\x16', L'\x74', L'\x3f', L'\x22', L'\x3f'};
	std::wstring name(encoded, encoded + 6);

	for (auto &ch : name)
	{
		ch ^= 0x5a;
	}

	return name;
}

DWORD game_pid()
{
	Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));

	if (snapshot.value == INVALID_HANDLE_VALUE)
	{
		fail("Список процессов", GetLastError());
	}

	PROCESSENTRY32W entry{};
	entry.dwSize = sizeof(entry);

	if (!Process32FirstW(snapshot.value, &entry))
	{
		fail("Чтение списка процессов", GetLastError());
	}

	const std::wstring game_name = game_exe_name();
	DWORD result = 0;

	do
	{
		if (_wcsicmp(entry.szExeFile, game_name.c_str()) == 0)
		{
			if (result)
			{
				throw std::runtime_error("Найдено несколько подключений игры.\nОставьте один игровой клиент.");
			}

			result = entry.th32ProcessID;
		}
	} while (Process32NextW(snapshot.value, &entry));

	if (GetLastError() != ERROR_NO_MORE_FILES)
	{
		fail("Чтение списка процессов", GetLastError());
	}

	return result; // 0 when the game is not running
}

std::vector<MIB_TCPROW_OWNER_PID> connections(DWORD pid)
{
	DWORD size = 0;
	std::vector<std::uint8_t> storage;

	for (unsigned attempt = 0; attempt < 8; ++attempt)
	{
		const auto error = GetExtendedTcpTable(storage.empty() ? nullptr : storage.data(),
			&size,
			TRUE,
			AF_INET,
			TCP_TABLE_OWNER_PID_CONNECTIONS,
			0);

		if (error == ERROR_INSUFFICIENT_BUFFER)
		{
			if (size > 64 * 1024 * 1024)
			{
				throw std::runtime_error("Превышен лимит таблицы TCP.");
			}

			storage.resize(size);
			continue;
		}

		if (error != NO_ERROR)
		{
			fail("Чтение подключений", error);
		}

		const auto *table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID *>(storage.data());
		std::vector<MIB_TCPROW_OWNER_PID> result;

		for (DWORD i = 0; i < table->dwNumEntries; ++i)
		{
			if (table->table[i].dwOwningPid == pid && table->table[i].dwState == MIB_TCP_STATE_ESTAB)
			{
				result.push_back(table->table[i]);
			}
		}

		return result;
	}

	throw std::runtime_error("Список подключений меняется.\nПовтор захвата...");
}

bool same_connection(const MIB_TCPROW_OWNER_PID &a, const MIB_TCPROW_OWNER_PID &b)
{
	return a.dwLocalAddr == b.dwLocalAddr && a.dwRemoteAddr == b.dwRemoteAddr && a.dwLocalPort == b.dwLocalPort && a.dwRemotePort == b.dwRemotePort && a.dwOwningPid == b.dwOwningPid;
}

// Describes the selected connection in the format packet.cpp expects.
dps::Connection make_endpoint(const MIB_TCPROW_OWNER_PID &row)
{
	dps::Connection endpoint{};
	std::memcpy(endpoint.local.data(), &row.dwLocalAddr, 4);
	std::memcpy(endpoint.remote.data(), &row.dwRemoteAddr, 4);
	endpoint.local_port = ntohs(static_cast<u_short>(row.dwLocalPort));
	endpoint.remote_port = ntohs(static_cast<u_short>(row.dwRemotePort));

	return endpoint;
}

bool loopback_connection(const MIB_TCPROW_OWNER_PID &row)
{
	const auto endpoint = make_endpoint(row);

	return endpoint.local[0] == 127 && endpoint.remote[0] == 127;
}

// Enables inbound capture of `row` on an already-created raw socket.
void enable_raw_capture(SOCKET socket_value, const MIB_TCPROW_OWNER_PID &row)
{
	sockaddr_in local{};
	local.sin_family = AF_INET;
	local.sin_addr.S_un.S_addr = row.dwLocalAddr;

	if (bind(socket_value, reinterpret_cast<const sockaddr *>(&local), sizeof(local)) == SOCKET_ERROR)
	{
		fail("Привязка сокета", WSAGetLastError());
	}

	// Match the Npcap kernel buffer: a boss fight floods the stream and a small
	// socket buffer silently drops inbound packets before recv() ever sees them.
	const int buffer_size = 64 * 1024 * 1024;
	const DWORD timeout_ms = 100;

	if (setsockopt(socket_value, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&buffer_size), sizeof(buffer_size)))
	{
		fail("Настройка буфера сокета", WSAGetLastError());
	}

	if (setsockopt(socket_value, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout_ms), sizeof(timeout_ms)))
	{
		fail("Настройка таймаута сокета", WSAGetLastError());
	}

	DWORD mode = RCVALL_IPLEVEL;
	DWORD returned = 0;

	if (WSAIoctl(socket_value, SIO_RCVALL, &mode, sizeof(mode), nullptr, 0, &returned, nullptr, nullptr))
	{
		fail("Включение захвата", WSAGetLastError());
	}
}

void disable_capture(SOCKET socket_value)
{
	DWORD mode = RCVALL_OFF;
	DWORD returned = 0;

	if (WSAIoctl(socket_value, SIO_RCVALL, &mode, sizeof(mode), nullptr, 0, &returned, nullptr, nullptr))
	{
		fail("Отключение захвата", WSAGetLastError());
	}
}

// Only discovery polls multiple interfaces; normal decoding keeps one source.
class DiscoverySources final: public dps::PacketSource
{
public:
	DiscoverySources(const std::vector<MIB_TCPROW_OWNER_PID> &rows, dps::CaptureMode mode, MessageLog &log)
		: messages(log)
	{
		if (rows.empty() || rows.size() > dps::ConnectionDiscovery::MAX_CONNECTIONS)
		{
			throw std::runtime_error("Не удалось открыть источники поиска: недопустимое число соединений.");
		}

		std::map<dps::Address, std::vector<MIB_TCPROW_OWNER_PID>> interfaces;

		for (const auto &row : rows)
		{
			interfaces[make_endpoint(row).local].push_back(row);
		}

		std::exception_ptr first_error;

		for (const auto &[local, candidates] : interfaces)
		{
			try
			{
				Group group;
				group.local = local;

				if (mode == dps::CaptureMode::RawSocket)
				{
					group.socket = std::make_unique<Socket>();
					enable_raw_capture(group.socket->value, candidates.front());
					group.source = std::make_unique<RawSocketSource>(group.socket->value);
				} else
				{
					std::vector<dps::Connection> endpoints;

					for (const auto &row : candidates)
					{
						endpoints.push_back(make_endpoint(row));
					}

					group.source = dps::openNpcap(endpoints);
				}

				groups.push_back(std::move(group));
			} catch (const std::exception &error)
			{
				if (!first_error)
				{
					first_error = std::current_exception();
				}

				messages.captureEvent("candidate error", error.what());
			}
		}

		if (groups.empty())
		{
			std::rethrow_exception(first_error);
		}
	}

	std::size_t receive(std::span<std::uint8_t> buffer) override
	{
		const auto index = next;
		next = (next + 1) % groups.size();
		last_source = nullptr;

		try
		{
			const auto length = groups[index].source->receive(buffer);
			last_source = groups[index].source.get();

			return length;
		} catch (const std::exception &error)
		{
			messages.captureEvent("candidate error", error.what());
			groups.erase(groups.begin() + index);
			next = 0;

			if (groups.empty())
			{
				throw;
			}

			return 0;
		}
	}

	std::optional<std::chrono::system_clock::time_point> captureTimestamp() const override
	{
		return last_source ? last_source->captureTimestamp() : std::nullopt;
	}

	void select(const dps::Address &local)
	{
		std::erase_if(groups, [&](const auto &group) {
			return group.local != local;
		});
		next = 0;
		last_source = nullptr;

		if (groups.empty())
		{
			throw std::runtime_error("Сетевой интерфейс выбранного игрового потока недоступен.");
		}
	}

private:
	struct Group
	{
		dps::Address local;
		std::unique_ptr<Socket> socket;
		std::unique_ptr<dps::PacketSource> source;
	};
	MessageLog &messages;
	std::vector<Group> groups;
	std::size_t next = 0;
	dps::PacketSource *last_source = nullptr;
};

double elapsed(Clock::time_point start)
{
	return std::chrono::duration<double>(Clock::now() - start).count();
}

struct CaptureSession
{
	MIB_TCPROW_OWNER_PID row{};
	dps::Decoder decoder;
	dps::TcpStream stream;
	std::chrono::system_clock::time_point timestamp_origin = std::chrono::system_clock::now();
	Clock::time_point steady_origin = Clock::now();
	double last_packet_seconds = 0.0;

	double packetSeconds(std::optional<std::chrono::system_clock::time_point> timestamp, Clock::time_point start)
	{
		const double now = elapsed(start);
		double seconds = now;

		if (timestamp)
		{
			seconds = std::chrono::duration<double>(steady_origin - start).count() +
					  std::chrono::duration<double>(*timestamp - timestamp_origin).count();
		}

		// Host timestamps can jump with clock adjustments or arrive out of order.
		// Keep the stream monotonic and prevent future/negative combat durations.
		last_packet_seconds = std::clamp(seconds, last_packet_seconds, now);

		return last_packet_seconds;
	}
};

enum class CaptureResult
{
	RETRY,
	NO_TRAFFIC,
	DISCONNECTED,
};

std::optional<dps::DetectedConnection> discover_connection(dps::PacketSource &source, const std::vector<MIB_TCPROW_OWNER_PID> &rows, dps::CaptureMode mode, Clock::time_point start, dps::Overlay &overlay, dps::CombatSummary &previous)
{
	std::vector<dps::Connection> endpoints;

	for (const auto &row : rows)
	{
		endpoints.push_back(make_endpoint(row));
	}

	dps::ConnectionDiscovery discovery(endpoints);
	std::array<std::uint8_t, 65535> buffer{};
	const auto deadline = Clock::now() + CAPTURE_TIMEOUT;
	auto next_repaint = Clock::now();

	while (!overlay.closed() && overlay.captureMode() == mode)
	{
		const auto length = source.receive(buffer);
		const auto timestamp = source.captureTimestamp().value_or(std::chrono::system_clock::now());

		if (length)
		{
			if (auto detected = discovery.feed(std::span(buffer).first(length), elapsed(start), timestamp))
			{
				return detected;
			}
		}

		const auto now = Clock::now();

		if (now >= deadline)
		{
			throw std::runtime_error("Не удалось распознать игровой поток.\nВозможно, ускоритель или VPN несовместим с выбранным режимом захвата.");
		}

		if (now >= next_repaint)
		{
			if (const auto request = overlay.consumeReset())
			{
				previous = {};
				discovery.clear();
				overlay.notifyResetComplete(request, true);
			}

			overlay.update(previous);
			next_repaint = now + REPAINT_EVERY;
		}
	}

	return std::nullopt;
}

CaptureResult decode_connection(dps::PacketSource &source, const dps::Connection &endpoint, dps::CaptureMode mode, Clock::time_point start, CaptureSession &session, dps::Overlay &overlay, dps::CombatSummary &previous, MessageLog &messages, RawPacketLog &raw, CombatHistory &history, std::vector<BufferedPacket> buffered = {})
{
	auto &decoder = session.decoder;
	auto &stream = session.stream;
	stream.restart();
	dps::FrameDecoder frames;
	std::array<std::uint8_t, 65535> buffer{};
	auto next_repaint = start;
	auto next_connection_check = start;
	auto last_packet = Clock::now();
	const auto decode_deadline = last_packet + CAPTURE_TIMEOUT;
	bool captured = false;
	bool decoded = false;
	std::vector<std::uint8_t> chunk;
	std::vector<dps::Frame> out;
	std::size_t buffered_next = 0;

	while (!overlay.closed())
	{
		// A mode switch tears down this source: the outer loop rebuilds it with
		// the newly selected backend.
		if (overlay.captureMode() != mode)
		{
			return CaptureResult::RETRY;
		}

		std::size_t length = 0;
		std::optional<std::chrono::system_clock::time_point> captured_at;

		if (buffered_next < buffered.size())
		{
			const auto &saved = buffered[buffered_next++];
			length = saved.bytes.size();
			std::copy(saved.bytes.begin(), saved.bytes.end(), buffer.begin());
			captured_at = saved.timestamp;
		} else
		{
			buffered.clear();
			length = source.receive(buffer);
			captured_at = length ? source.captureTimestamp() : std::nullopt;
		}
		const double packet_seconds = length ? session.packetSeconds(captured_at, start) : elapsed(start);

		if (length != 0)
		{
			const auto received = std::span(buffer).first(length);
			const auto packet = dps::parseInbound(received, endpoint);

			if (packet.status != dps::PacketStatus::IGNORED && raw.writePacket(received, captured_at))
			{
				messages.captureEvent("raw limit", "256 MiB size limit reached");
			}

			if (packet.status == dps::PacketStatus::MALFORMED)
			{
				throw std::runtime_error("Повреждён или обрезан пакет игры.\nДанные захвачены не полностью.");
			}

			if (packet.status == dps::PacketStatus::FRAGMENTED)
			{
				throw std::runtime_error("Получен фрагментированный пакет игры.\nСборка фрагментов IPv4 не поддерживается.");
			}

			if (packet.status == dps::PacketStatus::ACCEPTED)
			{
				if (!captured)
				{
					// A valid game packet proves capture works even without a Windows allow rule.
					overlay.clearError(RAW_NO_TRAFFIC_MESSAGE);
				}

				captured = true;
				last_packet = Clock::now();

				if (packet.flags & 0x02)
				{
					return CaptureResult::DISCONNECTED;
				}

				const double seconds = packet_seconds;
				chunk.clear();
				stream.feed(packet.sequence, packet.payload, chunk, seconds);

				if (!chunk.empty())
				{
					out.clear();
					std::exception_ptr framing_error;

					try
					{
						frames.feed(chunk, out);
					} catch (const std::runtime_error &)
					{
						framing_error = std::current_exception();
					}

					messages.writeFrames(out);

					for (const auto &frame : out)
					{
						try
						{
							const bool had_combat = decoder.hasCombat();
							decoder.onMessage(frame.opcode, frame.body, seconds);
							history.collect(decoder);

							if (had_combat && !decoder.hasCombat())
							{
								previous = {};
							}
						} catch (...)
						{
							// A full combat or name table would fail again if retained.
							if (auto summary = decoder.summary(seconds, false); summary.started)
							{
								previous = std::move(summary);
							}

								history.close(decoder, "decode_error");
							history.new_capture();
							decoder = {};
							throw;
						}
					}

					if (framing_error)
					{
						std::rethrow_exception(framing_error);
					}

					if (!decoded && !out.empty())
					{
						decoded = true;
						overlay.showError("");
					}
				}

				if (packet.flags & 0x05)
				{
					return CaptureResult::DISCONNECTED;
				}
			}
		}

		const auto now = Clock::now();
		stream.tick(packet_seconds);

		if (captured && !decoded && now >= decode_deadline)
		{
			throw std::runtime_error("Пакеты игры получены, но игровой протокол не распознан.\nВозможно, ускоритель или VPN несовместим с выбранным режимом захвата.");
		}

		if (now - last_packet >= CAPTURE_TIMEOUT)
		{
			return captured ? CaptureResult::RETRY : CaptureResult::NO_TRAFFIC;
		}

		if (now >= next_repaint)
		{
			show_recording_errors(messages, raw, history, overlay);

			decoder.archiveIdleCombat(elapsed(start));
			history.collect(decoder);

			// Archive before clearing the live meter, then notify the history window.
			if (const auto request = overlay.consumeReset())
			{
				const bool saved = history.close(decoder, "manual_reset");
				decoder.clear();
				previous = {};
				overlay.update(previous);
				overlay.notifyResetComplete(request, saved);
			}

			// Target cycle: move the displayed target to the next one in the
			// roster; damage/healing counting for all targets continues.
			if (overlay.consumeCycle())
			{
				decoder.cycle_target();
			}

			const auto summary = decoded ? decoder.summary(elapsed(start)) : dps::CombatSummary{};
			overlay.update(summary.started ? summary : previous);
			next_repaint = now + REPAINT_EVERY;
		}

		if (now >= next_connection_check)
		{
			const auto &row = session.row;
			const auto active = connections(row.dwOwningPid);

			if (std::none_of(active.begin(), active.end(), [&](const auto &item) {
				return same_connection(row, item);
			}))
			{
				return CaptureResult::DISCONNECTED;
			}

			next_connection_check = now + std::chrono::seconds(1);
		}
	}

	return CaptureResult::RETRY;
}

int run(const Options &options, dps::Overlay &overlay)
{
	MessageLog messages(options.messages);
	RawPacketLog raw(options.raw);
	Winsock winsock;
	dps::CombatSummary last_summary;
	std::optional<CaptureSession> session;
	const auto start = Clock::now();
	CombatHistory history;
	const auto configure_raw_firewall = [&]() {
		if (!dps::ensureFirewallRule())
		{
			messages.captureEvent("firewall error", "Cannot configure Windows Firewall. Trying capture with existing settings.");
		}
	};

	// Startup-only fallback: when the stored backend is Npcap but Npcap is not
	// installed, switch to the raw socket and persist the change. A later manual
	// switch back to Npcap is never auto-reverted.
	if (overlay.captureMode() == dps::CaptureMode::Npcap && !dps::npcapAvailable())
	{
		overlay.setCaptureMode(dps::CaptureMode::RawSocket);
	}

	dps::CaptureMode active_mode = overlay.captureMode();
	std::optional<Clock::time_point> missing_connection_since;

	// Configure Windows directly, but let incoming packets decide whether capture works.
	if (active_mode == dps::CaptureMode::RawSocket)
	{
		configure_raw_firewall();
	}

	while (!overlay.closed())
	{
		// A reset between capture attempts must also clear the suspended combat.
		if (const auto request = overlay.consumeReset())
		{
			bool saved = true;
			if (session)
			{
				saved = history.close(session->decoder, "manual_reset");
				session->decoder.clear();
			}

			last_summary = {};
			overlay.update(last_summary);
			overlay.notifyResetComplete(request, saved);
		}

		// Mode switch: rebuild the source with the new backend on this pass.
		if (const dps::CaptureMode current_mode = overlay.captureMode(); current_mode != active_mode)
		{
			active_mode = current_mode;
			if (session)
			{
				history.close(session->decoder, "mode_switch");
			}
			session.reset();
			last_summary = {};
			overlay.clearError(RAW_NO_TRAFFIC_MESSAGE);

			if (active_mode == dps::CaptureMode::RawSocket)
			{
				configure_raw_firewall();
			}

			overlay.update(last_summary);
		}

		auto result = CaptureResult::RETRY;

		try
		{
			const DWORD pid = game_pid();
			const auto all_rows = pid ? connections(pid) : std::vector<MIB_TCPROW_OWNER_PID>{};

			if (session && std::none_of(all_rows.begin(), all_rows.end(), [&](const auto &row) {
				return same_connection(session->row, row);
			}))
			{
				history.close(session->decoder, "disconnected");
				session.reset();
			}

			auto rows = all_rows;
			bool discover = false;

			if (session)
			{
				rows = {session->row};
			} else
			{
				std::erase_if(rows, [](const auto &row) {
					return ntohs(static_cast<u_short>(row.dwRemotePort)) != PREFERRED_GAME_PORT;
				});
				discover = rows.size() != 1;

				if (discover)
				{
					rows = all_rows;
				}
			}

			if (rows.empty() && pid)
			{
				const auto now = Clock::now();

				if (!missing_connection_since)
				{
					missing_connection_since = now;
				}

				if (now - *missing_connection_since >= CAPTURE_TIMEOUT)
				{
					overlay.showError("Игровое соединение не найдено.\nДождитесь входа в мир.\nЕсли включён ускоритель или VPN, попробуйте отключить его.");
				}
			} else
			{
				missing_connection_since.reset();
			}

			if (discover && rows.size() > dps::ConnectionDiscovery::MAX_CONNECTIONS)
			{
				throw std::runtime_error("Найдено слишком много подключений игры.\nНе удалось однозначно выбрать игровой поток.");
			}

			if (!rows.empty())
			{
				if (!session && !discover)
				{
					session.emplace();
					history.new_capture();
					session->row = rows.front();
				}

				if (!session)
				{
					DiscoverySources source(rows, active_mode, messages);
					messages.captureEvent("begin", active_mode == dps::CaptureMode::RawSocket ? "raw socket" : "npcap");
					CaptureSession detected_session;
					auto detected = discover_connection(source, rows, active_mode, start, overlay, last_summary);

					if (detected)
					{
						detected_session.row = rows[detected->index];
						session = std::move(detected_session);
						const auto endpoint = make_endpoint(session->row);
						source.select(endpoint.local);
						messages.captureEvent("detected", "Game protocol confirmed: remote TCP port " + std::to_string(endpoint.remote_port) + ", local port " + std::to_string(endpoint.local_port));
						result = decode_connection(source, endpoint, active_mode, start, *session, overlay, last_summary, messages, raw, history, std::move(detected->packets));
					}
				} else if (active_mode == dps::CaptureMode::RawSocket)
				{
					Socket socket;
					enable_raw_capture(socket.value, session->row);
					RawSocketSource source(socket.value);
					messages.captureEvent("begin", "raw socket");
					result = decode_connection(source, make_endpoint(session->row), active_mode, start, *session, overlay, last_summary, messages, raw, history);
					disable_capture(socket.value);
				} else
				{
					auto source = dps::openNpcap(make_endpoint(session->row));
					messages.captureEvent("begin", "npcap");
					result = decode_connection(*source, make_endpoint(session->row), active_mode, start, *session, overlay, last_summary, messages, raw, history);
				}

				const auto end_reason = result == CaptureResult::DISCONNECTED ? "connection closed" : overlay.closed() ? "overlay closed"
																													   : "packet timeout";
				messages.captureEvent("end", end_reason);

				if (result == CaptureResult::NO_TRAFFIC)
				{
					if (active_mode == dps::CaptureMode::RawSocket)
					{
						configure_raw_firewall();
					}

					if (session && loopback_connection(session->row))
					{
						overlay.showError("Нет данных от локального прокси игры.\nПроверьте подключение в ускорителе или смените режим захвата.");
					} else if (active_mode == dps::CaptureMode::RawSocket)
					{
						overlay.showError(RAW_NO_TRAFFIC_MESSAGE);
					} else
					{
						overlay.showError("Нет данных от игры.");
					}
				}
			}
		} catch (const std::exception &error)
		{
			const auto *npcap_error = dynamic_cast<const dps::NpcapError *>(&error);
			std::string detail = npcap_error ? npcap_error->userMessage() : error.what();

			try
			{
				messages.captureEvent("error", error.what());
			} catch (const std::exception &log_error)
			{
				detail += '\n';
				detail += log_error.what();
			}

			overlay.showError(std::move(detail));
		}

		if (session)
		{
			if (auto summary = session->decoder.summary(elapsed(start), false); summary.started)
			{
				last_summary = std::move(summary);
			}

			if (result == CaptureResult::DISCONNECTED)
			{
				history.close(session->decoder, "disconnected");
				session.reset();
			} else
			{
				session->decoder.archiveIdleCombat(elapsed(start));
				history.collect(session->decoder);
			}
		}

		show_recording_errors(messages, raw, history, overlay);
		overlay.update(last_summary);

		for (int i = 0; i < 10 && !overlay.closed(); ++i)
		{
			Sleep(100);
		}
	}

	if (session)
	{
		history.close(session->decoder, "closed");
	}

	return 0;
}

}

int main(int argc, char **argv)
{
	std::optional<StartupGuard> startup;

	try
	{
		// Keep renamed launches serialized until a window makes their owner discoverable.
		startup.emplace();

		if (!stop_previous_instances())
		{
			return 0;
		}
	} catch (const std::exception &error)
	{
		startup.reset();
		OutputDebugStringA(error.what());
		const int length = MultiByteToWideChar(CP_UTF8, 0, error.what(), -1, nullptr, 0);
		std::wstring detail(static_cast<std::size_t>(length), L'\0');

		if (length)
		{
			MultiByteToWideChar(CP_UTF8, 0, error.what(), -1, detail.data(), length);
			detail.pop_back();
		}

		const auto message = L"Не удалось перезапустить оверлей.\n" + detail + L"\nЗакройте предыдущий экземпляр вручную и повторите запуск.";
		MessageBoxW(nullptr, message.c_str(), L"Ошибка запуска", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);

		return 1;
	}

	try
	{
		Options options;
		try
		{
			options = parse_options(argc, argv);
		} catch (const std::exception &error)
		{
			// A bad command line surfaces through the overlay like any other error,
			// so the message is visible instead of lost to the debugger.
			dps::Overlay overlay;
			startup.reset();
			overlay.showError(error.what());

			while (!overlay.closed())
			{
				Sleep(100);
			}

			return 1;
		}

		dps::Overlay overlay;
		startup.reset();
		try
		{
			if (!has_administrator_rights())
			{
				throw std::runtime_error("Запустите оверлей от имени администратора.");
			}

			return run(options, overlay);
		} catch (const std::exception &error)
		{
			overlay.showError(error.what());

			while (!overlay.closed())
			{
				Sleep(100);
			}
		}
	} catch (const std::exception &error)
	{
		// The overlay itself failed, so there is no application window for the error.
		OutputDebugStringA(error.what());
	}

	return 1;
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
	int count = 0;
	auto **wide = CommandLineToArgvW(GetCommandLineW(), &count);

	if (!wide)
	{
		return 1;
	}

	std::vector<std::string> arguments;
	arguments.reserve(static_cast<std::size_t>(count));

	for (int i = 0; i < count; ++i)
	{
		const int size = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, nullptr, 0, nullptr, nullptr);

		if (!size)
		{
			LocalFree(wide);
			return 1;
		}

		std::string value(static_cast<std::size_t>(size), '\0');
		WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, value.data(), size, nullptr, nullptr);
		value.pop_back();
		arguments.push_back(std::move(value));
	}

	LocalFree(wide);

	std::vector<char *> argv;

	for (auto &argument : arguments)
	{
		argv.push_back(argument.data());
	}

	return main(count, argv.data());
}
