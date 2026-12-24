#include "history.h"
#include "history_weapons.h"
#include "protocol.h"

#include <windows.h>

#include <array>
#include <charconv>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <system_error>

namespace dps
{
namespace
{
struct sqlite3;
struct sqlite3_stmt;

constexpr int SQL_OK = 0;
constexpr int SQL_ROW = 100;
constexpr int SQL_DONE = 101;
constexpr int BUSY_TIMEOUT_MS = 5000;
constexpr auto INTEGER_MAX = static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)());

class SystemLibrary
{
public:
	SystemLibrary() : handle(LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
	{
		if (!handle)
		{
			throw std::runtime_error("Loading System32 winsqlite3.dll failed (Windows error " + std::to_string(GetLastError()) + ")");
		}
	}

	~SystemLibrary()
	{
		FreeLibrary(handle);
	}

	SystemLibrary(const SystemLibrary &) = delete;
	SystemLibrary &operator=(const SystemLibrary &) = delete;

	template<class Function>
	Function get(const char *name) const
	{
		const auto address = GetProcAddress(handle, name);
		if (!address)
		{
			throw std::runtime_error(std::string("Missing winsqlite3 export: ") + name);
		}
		// GetProcAddress requires converting FARPROC to the exact exported signature.
#ifdef _MSC_VER
#pragma warning(suppress : 4191)
#endif
		return reinterpret_cast<Function>(address);
	}

private:
	HMODULE handle;
};

struct SQLite
{
	using Callback = int (__cdecl *)(void *, int, char **, char **);
	using TextDestructor = void (__cdecl *)(void *);

	SystemLibrary library;
	int (__cdecl *const open16)(const void *, sqlite3 **) = library.get<decltype(open16)>("sqlite3_open16");
	int (__cdecl *const close)(sqlite3 *) = library.get<decltype(close)>("sqlite3_close");
	const char *(__cdecl *const errmsg)(sqlite3 *) = library.get<decltype(errmsg)>("sqlite3_errmsg");
	int (__cdecl *const busy_timeout)(sqlite3 *, int) = library.get<decltype(busy_timeout)>("sqlite3_busy_timeout");
	int (__cdecl *const exec)(sqlite3 *, const char *, Callback, void *, char **) = library.get<decltype(exec)>("sqlite3_exec");
	int (__cdecl *const prepare)(sqlite3 *, const char *, int, sqlite3_stmt **, const char **) = library.get<decltype(prepare)>("sqlite3_prepare_v2");
	int (__cdecl *const bind_int64)(sqlite3_stmt *, int, std::int64_t) = library.get<decltype(bind_int64)>("sqlite3_bind_int64");
	int (__cdecl *const bind_text)(sqlite3_stmt *, int, const char *, int, TextDestructor) = library.get<decltype(bind_text)>("sqlite3_bind_text");
	int (__cdecl *const step)(sqlite3_stmt *) = library.get<decltype(step)>("sqlite3_step");
	int (__cdecl *const reset)(sqlite3_stmt *) = library.get<decltype(reset)>("sqlite3_reset");
	int (__cdecl *const finalize)(sqlite3_stmt *) = library.get<decltype(finalize)>("sqlite3_finalize");
	std::int64_t (__cdecl *const last_insert_rowid)(sqlite3 *) = library.get<decltype(last_insert_rowid)>("sqlite3_last_insert_rowid");
	int (__cdecl *const column_type)(sqlite3_stmt *, int) = library.get<decltype(column_type)>("sqlite3_column_type");
	const unsigned char *(__cdecl *const column_text)(sqlite3_stmt *, int) = library.get<decltype(column_text)>("sqlite3_column_text");
	int (__cdecl *const column_bytes)(sqlite3_stmt *, int) = library.get<decltype(column_bytes)>("sqlite3_column_bytes");

	[[noreturn]] void fail(sqlite3 *db, const char *operation, int code) const
	{
		throw std::runtime_error(std::string(operation) + " (SQLite " + std::to_string(code) + "): " + (db ? errmsg(db) : "no database handle"));
	}

	void check(sqlite3 *db, const char *operation, int code) const
	{
		if (code != SQL_OK)
		{
			fail(db, operation, code);
		}
	}
};

struct SQLiteReader
{
	SQLite api;
	int (__cdecl *const open_v2)(const char *, sqlite3 **, int, const char *) = api.library.get<decltype(open_v2)>("sqlite3_open_v2");
	std::int64_t (__cdecl *const column_int64)(sqlite3_stmt *, int) = api.library.get<decltype(column_int64)>("sqlite3_column_int64");
};

struct DbCloser
{
	const SQLite &api;
	void operator()(sqlite3 *db) const { api.close(db); }
};

struct StatementCloser
{
	const SQLite &api;
	void operator()(sqlite3_stmt *stmt) const { api.finalize(stmt); }
};

class Statement
{
public:
	Statement(const SQLite &api_, sqlite3 *db_, const char *sql) : api(api_), db(db_), stmt(nullptr, StatementCloser{api})
	{
		sqlite3_stmt *raw = nullptr;
		const int rc = api.prepare(db, sql, -1, &raw, nullptr);
		stmt.reset(raw);
		api.check(db, "Preparing history statement", rc);
	}

	sqlite3_stmt *get() const { return stmt.get(); }

	void bind(int index, std::int64_t value)
	{
		api.check(db, "Binding history integer", api.bind_int64(stmt.get(), index, value));
	}

	void bind(int index, const std::string &value)
	{
		if (value.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)()))
		{
			throw std::runtime_error("History text is too long for SQLite");
		}
		// SQLITE_TRANSIENT asks SQLite to copy text, including temporary ID strings.
		const auto transient = reinterpret_cast<SQLite::TextDestructor>(static_cast<std::intptr_t>(-1));
		api.check(db, "Binding history text", api.bind_text(stmt.get(), index, value.c_str(), static_cast<int>(value.size()), transient));
	}

	void insert()
	{
		const int rc = api.step(stmt.get());
		if (rc != SQL_DONE)
		{
			api.fail(db, "Inserting history row", rc);
		}
		api.check(db, "Resetting history statement", api.reset(stmt.get()));
	}

private:
	const SQLite &api;
	sqlite3 *db;
	std::unique_ptr<sqlite3_stmt, StatementCloser> stmt;
};

class Transaction
{
public:
	Transaction(const SQLite &api_, sqlite3 *db_) : api(api_), db(db_)
	{
		api.check(db, "Beginning history transaction", api.exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr));
	}

	~Transaction()
	{
		if (!committed)
		{
			api.exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
		}
	}

	Transaction(const Transaction &) = delete;
	Transaction &operator=(const Transaction &) = delete;

	void commit()
	{
		api.check(db, "Committing history transaction", api.exec(db, "COMMIT", nullptr, nullptr, nullptr));
		committed = true;
	}

private:
	const SQLite &api;
	sqlite3 *db;
	bool committed = false;
};

std::filesystem::path default_path()
{
	std::wstring appdata;
	for (;;)
	{
		const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", appdata.data(), static_cast<DWORD>(appdata.size()));
		if (!length)
		{
			throw std::runtime_error("LOCALAPPDATA is not available for the history database");
		}
		if (length < appdata.size())
		{
			appdata.resize(length);
			return std::filesystem::path(appdata) / L"tl-dps-overlay" / L"history.sqlite3";
		}
		appdata.resize(length);
	}
}

void add_total(std::uint64_t &total, std::uint64_t value, const char *field)
{
	if (value > INTEGER_MAX - total)
	{
		throw std::runtime_error(std::string("History ") + field + " exceeds SQLite INTEGER range");
	}
	total += value;
}

constexpr char SCHEMA[] = R"sql(
CREATE TABLE IF NOT EXISTS combats (
 id INTEGER PRIMARY KEY,
 started_at INTEGER NOT NULL,
 ended_at INTEGER NOT NULL,
 duration_ms INTEGER NOT NULL,
 direct_damage INTEGER NOT NULL,
 dot_damage INTEGER NOT NULL,
 healing INTEGER NOT NULL,
 end_reason TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS participants (
 combat_id INTEGER NOT NULL REFERENCES combats(id) ON DELETE CASCADE,
 participant_id TEXT NOT NULL,
 name TEXT NOT NULL,
 direct_damage INTEGER NOT NULL,
 dot_damage INTEGER NOT NULL,
 healing INTEGER NOT NULL,
 active_ms INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS participants_combat_id_idx ON participants(combat_id);
CREATE TABLE IF NOT EXISTS combat_timeline (
 combat_id INTEGER NOT NULL REFERENCES combats(id) ON DELETE CASCADE,
 elapsed_ms INTEGER NOT NULL CHECK(elapsed_ms >= 0),
 participant_id TEXT NOT NULL,
 damage INTEGER NOT NULL,
 healing INTEGER NOT NULL,
 q_failures INTEGER NOT NULL,
 PRIMARY KEY (combat_id, elapsed_ms, participant_id)
);
CREATE TABLE IF NOT EXISTS party_snapshots (
 id INTEGER PRIMARY KEY,
 recorded_at INTEGER NOT NULL,
 is_raid INTEGER NOT NULL DEFAULT 0 CHECK(is_raid IN (0,1)),
 group_key TEXT NOT NULL DEFAULT ''
);
CREATE TABLE IF NOT EXISTS party_members (
 snapshot_id INTEGER NOT NULL REFERENCES party_snapshots(id) ON DELETE CASCADE,
 position INTEGER NOT NULL,
 participant_id TEXT NOT NULL,
 name TEXT NOT NULL,
 entity_id TEXT NOT NULL,
 subgroup INTEGER NOT NULL DEFAULT 0 CHECK(subgroup BETWEEN 0 AND 4294967295),
 PRIMARY KEY (snapshot_id, position)
);
CREATE TABLE IF NOT EXISTS guild_snapshots (
 id INTEGER PRIMARY KEY,
 recorded_at INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS guild_members (
 snapshot_id INTEGER NOT NULL REFERENCES guild_snapshots(id) ON DELETE CASCADE,
 participant_id TEXT NOT NULL,
 name TEXT NOT NULL,
 contribution INTEGER NOT NULL CHECK(contribution >= 0),
 activity_points INTEGER NOT NULL CHECK(activity_points >= 0),
 online INTEGER NOT NULL CHECK(online IN (0,1)),
 last_activity_ms INTEGER NOT NULL CHECK(last_activity_ms >= 0),
 PRIMARY KEY (snapshot_id, participant_id)
);
CREATE TABLE IF NOT EXISTS q_failures (
 id INTEGER PRIMARY KEY,
 occurred_at INTEGER NOT NULL,
 participant_id TEXT NOT NULL,
 name TEXT NOT NULL,
 attack_skill_id TEXT NOT NULL,
 attack_entity_id TEXT NOT NULL,
 attack_cast_id TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS site_uploads (
 uuid TEXT NOT NULL PRIMARY KEY,
 guild_id INTEGER UNIQUE REFERENCES guild_snapshots(id) ON DELETE CASCADE,
 q_id INTEGER UNIQUE REFERENCES q_failures(id) ON DELETE CASCADE,
 scope TEXT NOT NULL CHECK(length(scope) > 0),
 data TEXT NOT NULL CHECK(length(data) > 0),
 CHECK((guild_id IS NULL) <> (q_id IS NULL))
);
)sql";
}

namespace
{
constexpr const char *weapon_tables[] = {"participants", "party_members", "guild_members", "q_failures"};

bool has_column(const SQLite &api, sqlite3 *db, const char *table, const char *column)
{
	Statement query(api, db, "SELECT 1 FROM pragma_table_info(?) WHERE name=?");
	query.bind(1, std::string(table));
	query.bind(2, std::string(column));
	const auto result = api.step(query.get());
	if (result == SQL_ROW) return true;
	if (result == SQL_DONE) return false;
	api.fail(db, "Checking history columns", result);
}

std::string with_weapons(const SQLite &api, sqlite3 *db, std::string sql, const char *table, const char *prefix)
{
	// The history window can open a legacy database before the writer starts.
	const auto col = [&](const char *name) -> std::string {
		return has_column(api, db, table, name) ? std::string(prefix) + name : "0";
	};
	constexpr std::string_view marker = "@weapons@";
	sql.replace(sql.find(marker), marker.size(), col("first_weapon") + "," + col("second_weapon"));
	return sql;
}
}

struct HistoryStore::Impl
{
	SQLite api;
	std::unique_ptr<sqlite3, DbCloser> db{nullptr, DbCloser{api}};
	std::mutex mutex;

	explicit Impl(const std::filesystem::path &path)
	{
		if (path.empty() || path.native().find(L'\0') != std::wstring::npos)
		{
			throw std::runtime_error("Invalid history database path");
		}
		if (const auto parent = path.parent_path(); !parent.empty())
		{
			std::error_code error;
			std::filesystem::create_directories(parent, error);
			if (error)
			{
				throw std::runtime_error("Creating the history database directory failed: " + error.message());
			}
		}
		sqlite3 *raw = nullptr;
		const int rc = api.open16(path.c_str(), &raw);
		db.reset(raw);
		api.check(db.get(), "Opening history database", rc);
		api.check(db.get(), "Setting history busy timeout", api.busy_timeout(db.get(), BUSY_TIMEOUT_MS));
		api.check(db.get(), "Enabling history foreign keys", api.exec(db.get(), "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr));
		Transaction transaction(api, db.get());
		api.check(db.get(), "Initializing history schema", api.exec(db.get(), SCHEMA, nullptr, nullptr, nullptr));
		for (const auto *table : weapon_tables)
		{
			for (const auto *column : {"first_weapon", "second_weapon"})
			{
				if (has_column(api, db.get(), table, column)) continue;
				const auto sql = std::string("ALTER TABLE ") + table + " ADD COLUMN " + column +
					" INTEGER NOT NULL DEFAULT 0 CHECK(" + column + " BETWEEN 0 AND " + std::to_string(MAX_WEAPON_ID) + ")";
				api.check(db.get(), "Adding history weapon columns", api.exec(db.get(), sql.c_str(), nullptr, nullptr, nullptr));
			}
		}
		if (!has_column(api, db.get(), "party_snapshots", "is_raid"))
			api.check(db.get(), "Adding raid snapshot kind", api.exec(db.get(),
				"ALTER TABLE party_snapshots ADD COLUMN is_raid INTEGER NOT NULL DEFAULT 0 CHECK(is_raid IN (0,1))", nullptr, nullptr, nullptr));
		if (!has_column(api, db.get(), "party_snapshots", "group_key"))
			api.check(db.get(), "Adding roster group key", api.exec(db.get(),
				"ALTER TABLE party_snapshots ADD COLUMN group_key TEXT NOT NULL DEFAULT ''", nullptr, nullptr, nullptr));
		if (!has_column(api, db.get(), "party_members", "subgroup"))
			api.check(db.get(), "Adding raid member subgroup", api.exec(db.get(),
				"ALTER TABLE party_members ADD COLUMN subgroup INTEGER NOT NULL DEFAULT 0 CHECK(subgroup BETWEEN 0 AND 4294967295)", nullptr, nullptr, nullptr));
		if (!has_column(api, db.get(), "q_failures", "battle_id"))
			api.check(db.get(), "Adding Q battle link", api.exec(db.get(),
				"ALTER TABLE q_failures ADD COLUMN battle_id INTEGER REFERENCES combats(id) ON DELETE SET NULL", nullptr, nullptr, nullptr));
		api.check(db.get(), "Indexing Q battle links", api.exec(db.get(),
			"CREATE INDEX IF NOT EXISTS q_failures_battle ON q_failures(battle_id) WHERE battle_id IS NOT NULL", nullptr, nullptr, nullptr));
		transaction.commit();
	}
};

std::string historyWeaponPairUtf8(std::uint8_t first, std::uint8_t second)
{
	constexpr std::array<std::string_view, MAX_WEAPON_ID + 1> names{
		"—", "Кинжалы", "Меч и щит", "Двуручный меч", "Посох", "Длинный лук", "Арбалет", "Жезл", "Копьё", "Сфера"};
	if (first > MAX_WEAPON_ID) first = 0;
	if (second > MAX_WEAPON_ID) second = 0;
	if (!first && !second) return std::string(names[0]);
	std::string pair(names[first]);
	pair += " + ";
	pair += names[second];
	return pair;
}

std::wstring historyWeaponPair(std::uint8_t first, std::uint8_t second)
{
	const auto text = historyWeaponPairUtf8(first, second);
	const auto utf8_size = static_cast<int>(text.size());
	const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), utf8_size, nullptr, 0);
	if (size <= 0) return L"—";
	std::wstring result(static_cast<std::size_t>(size), L'\0');
	if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), utf8_size, result.data(), size)) return L"—";
	return result;
}

std::filesystem::path historyPath()
{
	return default_path();
}

namespace
{
constexpr int SQL_INTEGER = 1;
constexpr int SQL_TEXT = 3;
constexpr int SQL_NULL = 5;

std::unique_ptr<sqlite3, DbCloser> open_for_read(const SQLiteReader &reader, const std::filesystem::path &path)
{
	if (path.empty() || path.native().find(L'\0') != std::wstring::npos)
	{
		throw std::runtime_error("Invalid history database path");
	}

	// Use a literal absolute filename rather than SQLite's special filenames.
	const auto absolute = std::filesystem::absolute(path);
	std::error_code error;
	const auto status = std::filesystem::status(absolute, error);
	if (error == std::errc::no_such_file_or_directory || (!error && status.type() == std::filesystem::file_type::not_found))
	{
		return {nullptr, DbCloser{reader.api}};
	}
	if (error)
	{
		throw std::filesystem::filesystem_error("Checking history database", absolute, error);
	}
	if (!std::filesystem::is_regular_file(status))
	{
		throw std::runtime_error("History database is not a regular file");
	}

	constexpr int SQL_OPEN_READONLY = 0x00000001;
	const auto utf8 = absolute.u8string();
	const auto &api = reader.api;
	sqlite3 *raw = nullptr;
	const int opened = reader.open_v2(reinterpret_cast<const char *>(utf8.c_str()), &raw, SQL_OPEN_READONLY, nullptr);
	std::unique_ptr<sqlite3, DbCloser> db(raw, DbCloser{api});
	api.check(db.get(), "Opening history database for reading", opened);
	api.check(db.get(), "Setting history busy timeout", api.busy_timeout(db.get(), BUSY_TIMEOUT_MS));
	api.check(db.get(), "Disabling trusted history schema", api.exec(db.get(), "PRAGMA trusted_schema=OFF", nullptr, nullptr, nullptr));
	return db;
}

std::int64_t column_integer(const SQLiteReader &reader, sqlite3_stmt *stmt, int index)
{
	if (reader.api.column_type(stmt, index) != SQL_INTEGER) throw std::runtime_error("Expected a history integer column");
	return reader.column_int64(stmt, index);
}

std::string column_string(const SQLite &api, sqlite3_stmt *stmt, int index)
{
	if (api.column_type(stmt, index) != SQL_TEXT) throw std::runtime_error("Expected a history text column");
	const auto *value = api.column_text(stmt, index);
	if (!value) throw std::runtime_error("Reading history text failed");
	return {reinterpret_cast<const char *>(value), static_cast<std::size_t>(api.column_bytes(stmt, index))};
}

std::string column_string(const SQLiteReader &reader, sqlite3_stmt *stmt, int index)
{
	return column_string(reader.api, stmt, index);
}

std::string site_upload_uuid(const SQLite &api, sqlite3 *db)
{
	Statement query(api, db, "SELECT lower(hex(randomblob(16)))");
	const int result = api.step(query.get());
	if (result != SQL_ROW) api.fail(db, "Generating site upload UUID", result);
	auto hex = column_string(api, query.get(), 0);
	if (hex.size() != 32 || hex.find_first_not_of("0123456789abcdef") != std::string::npos)
		throw std::runtime_error("Invalid site upload UUID entropy");
	hex[12] = '4';
	hex[16] = "89ab"[(hex[16] <= '9' ? hex[16] - '0' : hex[16] - 'a' + 10) & 3];
	for (const auto offset : {20, 16, 12, 8}) hex.insert(static_cast<std::size_t>(offset), 1, '-');
	return hex;
}

std::uint8_t column_weapon(const SQLiteReader &reader, sqlite3_stmt *stmt, int index)
{
	const auto value = column_integer(reader, stmt, index);
	return value > 0 && value <= MAX_WEAPON_ID ? static_cast<std::uint8_t>(value) : 0;
}

bool next_row(const SQLite &api, sqlite3 *db, const Statement &query)
{
	const int rc = api.step(query.get());
	if (rc == SQL_DONE) return false;
	if (rc != SQL_ROW) api.fail(db, "Reading history", rc);
	return true;
}

bool has_table(const SQLite &api, sqlite3 *db, const std::string &name)
{
	Statement query(api, db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?");
	query.bind(1, name);
	return next_row(api, db, query);
}
}

std::vector<HistoryEntry> readHistory(const std::filesystem::path &path)
{
	const SQLiteReader reader;
	const auto db = open_for_read(reader, path);
	if (!db) return {};
	const auto &api = reader.api;

	// A single SELECT holds one read snapshot. The LEFT JOIN includes empty
	// combats, and the participant combat_id index avoids a per-combat scan.
	const auto sql = with_weapons(api, db.get(), R"sql(
SELECT c.id, c.started_at, c.ended_at, c.duration_ms, c.end_reason,
       p.combat_id, p.participant_id, p.name, p.direct_damage, p.dot_damage, p.healing, p.active_ms, @weapons@
FROM combats AS c LEFT JOIN participants AS p ON p.combat_id = c.id
ORDER BY c.started_at DESC, c.id DESC, p.participant_id;
)sql", "participants", "p.");
	const Statement query(api, db.get(), sql.c_str());
	auto *stmt = query.get();
	const auto integer = [&](int column) {
		if (reader.api.column_type(stmt, column) != SQL_INTEGER)
		{
			throw std::runtime_error("Expected a history integer column");
		}
		return reader.column_int64(stmt, column);
	};
	const auto nonnegative = [&](int column) {
		const auto value = integer(column);
		if (value < 0)
		{
			throw std::runtime_error("Negative history counter");
		}
		return value;
	};
	const auto text = [&](int column) {
		if (reader.api.column_type(stmt, column) != SQL_TEXT)
		{
			throw std::runtime_error("Expected a history text column");
		}
		const auto *value = reader.api.column_text(stmt, column);
		if (!value)
		{
			throw std::runtime_error("Reading history text failed");
		}
		return std::string(reinterpret_cast<const char *>(value), static_cast<std::size_t>(reader.api.column_bytes(stmt, column)));
	};

	std::vector<HistoryEntry> entries;
	for (;;)
	{
		const int rc = api.step(stmt);
		if (rc == SQL_DONE)
		{
			break;
		}
		if (rc != SQL_ROW)
		{
			api.fail(db.get(), "Reading history", rc);
		}

		const auto id = integer(0);
		if (entries.empty() || entries.back().id != id)
		{
			entries.push_back({id, {integer(1), integer(2), nonnegative(3), text(4), {}}});
		}
		if (reader.api.column_type(stmt, 5) != SQL_NULL)
		{
			entries.back().combat.participants.push_back({text(6), text(7),
				static_cast<std::uint64_t>(nonnegative(8)), static_cast<std::uint64_t>(nonnegative(9)),
				static_cast<std::uint64_t>(nonnegative(10)), nonnegative(11), column_weapon(reader, stmt, 12), column_weapon(reader, stmt, 13)});
		}
	}
	// Entity IDs can be reused: only recover nicknames for stable character IDs.
	const auto has_nickname = [](const HistoryParticipant &player) {
		return !player.name.empty() && player.name != "#" + player.participant_id.substr(5);
	};
	std::map<std::string, std::string> nicknames;
	for (const auto &entry : entries)
	{
		for (const auto &player : entry.combat.participants)
		{
			if (player.participant_id.starts_with("char:") && has_nickname(player))
			{
				nicknames.try_emplace(player.participant_id, player.name);
			}
		}
	}
	for (auto &entry : entries)
	{
		for (auto &player : entry.combat.participants)
		{
			const auto name = nicknames.find(player.participant_id);
			if (name != nicknames.end() && !has_nickname(player)) player.name = name->second;
		}
	}
	return entries;
}

std::vector<HistoryTimelineEvent> readCombatTimeline(std::int64_t combat_id, const std::filesystem::path &path)
{
	const SQLiteReader reader;
	const auto db = open_for_read(reader, path);
	if (!db || !has_table(reader.api, db.get(), "combat_timeline")) return {};
	Statement query(reader.api, db.get(), R"sql(
 SELECT elapsed_ms, participant_id, damage, healing, q_failures
 FROM combat_timeline WHERE combat_id=? ORDER BY elapsed_ms, participant_id;
 )sql");
	query.bind(1, combat_id);
	const auto stmt = query.get();
	const auto nonnegative = [&](int index) {
		const auto n = column_integer(reader, stmt, index);
		if (n < 0) throw std::runtime_error("Invalid timeline sample");
		return n;
	};
	std::vector<HistoryTimelineEvent> result;
	while (next_row(reader.api, db.get(), query))
		result.push_back({nonnegative(0), column_string(reader, stmt, 1), static_cast<std::uint64_t>(nonnegative(2)),
			static_cast<std::uint64_t>(nonnegative(3)), static_cast<std::uint64_t>(nonnegative(4))});
	return result;
}

std::vector<HistoryRosterSnapshot> readRosterHistory(const std::filesystem::path &path)
{
	const SQLiteReader reader;
	const auto db = open_for_read(reader, path);
	if (!db || !has_table(reader.api, db.get(), "party_snapshots")) return {};
	// Readers can start before the writer has migrated an existing database.
	const std::string kind = has_column(reader.api, db.get(), "party_snapshots", "is_raid") ? "s.is_raid" : "0";
	const std::string subgroup = has_column(reader.api, db.get(), "party_members", "subgroup") ? "m.subgroup" : "0";
	const std::string group_key = has_column(reader.api, db.get(), "party_snapshots", "group_key") ? "s.group_key" : "''";
	const auto sql = with_weapons(reader.api, db.get(),
		"SELECT s.id, s.recorded_at, m.snapshot_id, m.participant_id, m.name, m.entity_id, @weapons@, " + kind + ", " + subgroup + ", " + group_key +
		" FROM party_snapshots AS s LEFT JOIN party_members AS m ON m.snapshot_id=s.id"
		" ORDER BY s.recorded_at DESC, s.id DESC, m.position;", "party_members", "m.");
	const Statement query(reader.api, db.get(), sql.c_str());
	std::vector<HistoryRosterSnapshot> result;
	const auto stmt = query.get();
	while (next_row(reader.api, db.get(), query))
	{
		const auto id = column_integer(reader, stmt, 0);
		if (result.empty() || result.back().id != id)
		{
			const auto is_raid = column_integer(reader, stmt, 8);
			if (is_raid != 0 && is_raid != 1) throw std::runtime_error("Invalid roster snapshot kind");
			result.push_back({id, column_integer(reader, stmt, 1), {}, is_raid == 1, column_string(reader, stmt, 10)});
		}
		if (reader.api.column_type(stmt, 2) != SQL_NULL)
		{
			const auto subgroup_id = column_integer(reader, stmt, 9);
			if (subgroup_id < 0 || subgroup_id > (std::numeric_limits<std::uint32_t>::max)())
				throw std::runtime_error("Invalid roster subgroup");
			result.back().members.push_back({column_string(reader, stmt, 3), column_string(reader, stmt, 4), column_string(reader, stmt, 5),
				column_weapon(reader, stmt, 6), column_weapon(reader, stmt, 7), static_cast<std::uint32_t>(subgroup_id)});
		}
	}
	return result;
}

std::vector<HistoryGuildSnapshot> readGuildHistory(const std::filesystem::path &path)
{
	const SQLiteReader reader;
	const auto db = open_for_read(reader, path);
	if (!db || !has_table(reader.api, db.get(), "guild_snapshots")) return {};
	const auto sql = with_weapons(reader.api, db.get(), R"sql(
 SELECT s.id,s.recorded_at,m.snapshot_id,m.participant_id,m.name,m.contribution,m.activity_points,m.online,m.last_activity_ms, @weapons@
 FROM guild_snapshots AS s LEFT JOIN guild_members AS m ON m.snapshot_id=s.id
 ORDER BY s.recorded_at DESC,s.id DESC,m.participant_id;
 )sql", "guild_members", "m.");
	const Statement query(reader.api, db.get(), sql.c_str());
	const auto stmt = query.get();
	const auto integer = [&](int field) { return column_integer(reader, stmt, field); };
	std::vector<HistoryGuildSnapshot> result;
	while (next_row(reader.api, db.get(), query))
	{
		const auto id = integer(0);
		if (result.empty() || result.back().id != id) result.push_back({id, integer(1), {}});
		if (reader.api.column_type(stmt, 2) != SQL_NULL)
			result.back().members.push_back({column_string(reader, stmt, 3), column_string(reader, stmt, 4),
				static_cast<std::uint64_t>(integer(5)), static_cast<std::uint64_t>(integer(6)), integer(7) != 0, integer(8), column_weapon(reader, stmt, 9), column_weapon(reader, stmt, 10)});
	}
	return result;
}

std::vector<HistoryQFailure> readQFailures(const std::filesystem::path &path)
{
	const SQLiteReader reader;
	const auto db = open_for_read(reader, path);
	if (!db || !has_table(reader.api, db.get(), "q_failures")) return {};
	auto sql = with_weapons(reader.api, db.get(), R"sql(
 SELECT occurred_at, participant_id, name, attack_skill_id, attack_entity_id, attack_cast_id, @weapons@, @battle@, id
 FROM q_failures ORDER BY occurred_at DESC, id DESC;
 )sql", "q_failures", "");
	constexpr std::string_view battle_marker = "@battle@";
	sql.replace(sql.find(battle_marker), battle_marker.size(),
		has_column(reader.api, db.get(), "q_failures", "battle_id") ? "COALESCE(battle_id,0)" : "0");
	const Statement query(reader.api, db.get(), sql.c_str());
	std::vector<HistoryQFailure> result;
	const auto stmt = query.get();
	const auto number = [&](int index) {
		const auto text = column_string(reader, stmt, index);
		std::uint64_t value = 0;
		const auto last = text.data() + text.size();
		const auto [end, error] = std::from_chars(text.data(), last, value);
		if (error != std::errc{} || end != last) throw std::runtime_error("Invalid attack ID in history");
		return value;
	};
	while (next_row(reader.api, db.get(), query))
		result.push_back({column_integer(reader, stmt, 0), column_string(reader, stmt, 1), column_string(reader, stmt, 2),
			number(3), number(4), number(5), column_weapon(reader, stmt, 6), column_weapon(reader, stmt, 7), column_integer(reader, stmt, 8), column_integer(reader, stmt, 9)});
	return result;
}

HistorySiteUpload HistoryStore::prepareSiteUpload(std::string_view dataset, std::int64_t local_id,
	std::string payload, std::string_view scope)
{
	const bool guild = dataset == "guild";
	if ((!guild && dataset != "q_failures") || local_id <= 0 || scope.empty() || scope.find('\0') != std::string_view::npos)
		throw std::invalid_argument("Invalid site upload dataset, local ID, or scope");

	const std::lock_guard lock(impl->mutex);
	const auto &api = impl->api;
	auto *db = impl->db.get();
	Transaction transaction(api, db);
	HistorySiteUpload upload;
	{
		Statement row(api, db, guild ?
			"SELECT u.uuid,u.scope,u.data FROM guild_snapshots AS s LEFT JOIN site_uploads AS u ON u.guild_id=s.id WHERE s.id=?" :
			"SELECT u.uuid,u.scope,u.data FROM q_failures AS q LEFT JOIN site_uploads AS u ON u.q_id=q.id WHERE q.id=?");
		row.bind(1, local_id);
		if (!next_row(api, db, row)) throw std::invalid_argument("Site upload history row does not exist");
		if (api.column_type(row.get(), 0) != SQL_NULL)
		{
			if (column_string(api, row.get(), 1) != scope)
				throw std::runtime_error("This history row is staged for another account or space");
			upload = {column_string(api, row.get(), 0), column_string(api, row.get(), 2)};
		}
	}
	if (upload.id.empty())
	{
		if (payload.empty() || payload.find('\0') != std::string::npos)
			throw std::invalid_argument("Site upload needs a canonical JSON payload at first stage");
		upload = {site_upload_uuid(api, db), std::move(payload)};
		Statement insert(api, db, guild ?
			"INSERT INTO site_uploads(uuid,guild_id,scope,data) VALUES (?,?,?,?)" :
			"INSERT INTO site_uploads(uuid,q_id,scope,data) VALUES (?,?,?,?)");
		insert.bind(1, upload.id);
		insert.bind(2, local_id);
		insert.bind(3, std::string(scope));
		insert.bind(4, upload.data);
		insert.insert();
	}
	transaction.commit();
	return upload;
}

void HistoryStore::saveGuild(const std::vector<HistoryGuildSnapshot> &snapshots)
{
	if (snapshots.empty()) return;
	const std::lock_guard lock(impl->mutex);
	const auto &api = impl->api;
	auto *db = impl->db.get();
	Transaction transaction(api, db);
	Statement snapshot(api, db, "INSERT INTO guild_snapshots(recorded_at) VALUES (?)");
	Statement member(api, db, "INSERT INTO guild_members(snapshot_id,participant_id,name,contribution,activity_points,online,last_activity_ms,first_weapon,second_weapon) VALUES (?,?,?,?,?,?,?,?,?)");
	for (const auto &entry : snapshots)
	{
		snapshot.bind(1, entry.recorded_at);
		snapshot.insert();
		const auto id = api.last_insert_rowid(db);
		for (const auto &player : entry.members)
		{
			if (player.contribution > INTEGER_MAX || player.activity_points > INTEGER_MAX)
				throw std::runtime_error("Guild score overflow");
			member.bind(1, id);
			member.bind(2, player.participant_id);
			member.bind(3, player.name);
			member.bind(4, static_cast<std::int64_t>(player.contribution));
			member.bind(5, static_cast<std::int64_t>(player.activity_points));
			member.bind(6, static_cast<std::int64_t>(player.online));
			member.bind(7, player.last_activity_ms);
			member.bind(8, player.first_weapon);
			member.bind(9, player.second_weapon);
			member.insert();
		}
	}
	transaction.commit();
}

namespace
{
void insert_q_failures(const SQLite &api, sqlite3 *db, const std::vector<HistoryQFailure> &failures, std::int64_t battle_id)
{
	if (failures.empty()) return;
	Statement failure(api, db, "INSERT INTO q_failures(occurred_at,participant_id,name,attack_skill_id,attack_entity_id,attack_cast_id,first_weapon,second_weapon,battle_id) VALUES (?,?,?,?,?,?,?,?,NULLIF(?,0))");
	for (const auto &event : failures)
	{
		failure.bind(4, std::to_string(event.attack_skill_id));
		failure.bind(5, std::to_string(event.attack_entity_id));
		failure.bind(6, std::to_string(event.attack_cast_id));
		failure.bind(1, event.occurred_at);
		failure.bind(2, event.participant_id);
		failure.bind(3, event.name);
		failure.bind(7, event.first_weapon);
		failure.bind(8, event.second_weapon);
		failure.bind(9, battle_id);
		failure.insert();
	}
}
}

void HistoryStore::saveLogs(const std::vector<HistoryRosterSnapshot> &snapshots, const std::vector<HistoryQFailure> &failures)
{
	if (snapshots.empty() && failures.empty()) return;
	const auto &api = impl->api;
	const auto db = impl->db.get();
	const std::scoped_lock lock(impl->mutex);
	Transaction transaction(api, db);
	Statement snapshot(api, db, "INSERT INTO party_snapshots(recorded_at,is_raid,group_key) VALUES (?,?,?)");
	Statement member(api, db, "INSERT INTO party_members(snapshot_id,position,participant_id,name,entity_id,first_weapon,second_weapon,subgroup) VALUES (?,?,?,?,?,?,?,?)");
	for (const auto &roster : snapshots)
	{
		snapshot.bind(1, roster.recorded_at);
		snapshot.bind(2, roster.is_raid ? 1 : 0);
		snapshot.bind(3, roster.group_key);
		snapshot.insert();
		const auto id = api.last_insert_rowid(db);
		std::int64_t position = 0;
		for (const auto &player : roster.members)
		{
			member.bind(1, id);
			member.bind(2, position++);
			member.bind(3, player.participant_id);
			member.bind(4, player.name);
			member.bind(5, player.entity_id);
			member.bind(6, player.first_weapon);
			member.bind(7, player.second_weapon);
			member.bind(8, static_cast<std::int64_t>(player.subgroup));
			member.insert();
		}
	}
	insert_q_failures(api, db, failures, 0);
	transaction.commit();
}

HistoryStore::HistoryStore() : HistoryStore(default_path()) {}

HistoryStore::HistoryStore(const std::filesystem::path &path) : impl(std::make_unique<Impl>(path)) {}

HistoryStore::~HistoryStore() = default;

void HistoryStore::save(const HistoryCombat &combat, const std::vector<HistoryTimelineEvent> &timeline,
	const std::vector<HistoryQFailure> &failures)
{
	std::uint64_t direct_damage = 0;
	std::uint64_t dot_damage = 0;
	std::uint64_t healing = 0;
	for (const auto &participant : combat.participants)
	{
		add_total(direct_damage, participant.direct_damage, "direct damage");
		add_total(dot_damage, participant.dot_damage, "DoT damage");
		add_total(healing, participant.healing, "healing");
	}

	const std::lock_guard lock(impl->mutex);
	const auto &api = impl->api;
	auto *db = impl->db.get();
	Transaction transaction(api, db);
	Statement combat_insert(api, db, "INSERT INTO combats (started_at, ended_at, duration_ms, direct_damage, dot_damage, healing, end_reason) VALUES (?, ?, ?, ?, ?, ?, ?)");
	combat_insert.bind(1, combat.started_at);
	combat_insert.bind(2, combat.ended_at);
	combat_insert.bind(3, combat.duration_ms);
	combat_insert.bind(4, static_cast<std::int64_t>(direct_damage));
	combat_insert.bind(5, static_cast<std::int64_t>(dot_damage));
	combat_insert.bind(6, static_cast<std::int64_t>(healing));
	combat_insert.bind(7, combat.end_reason);
	combat_insert.insert();
	const auto combat_id = api.last_insert_rowid(db);

	Statement participant_insert(api, db, "INSERT INTO participants (combat_id, participant_id, name, direct_damage, dot_damage, healing, active_ms, first_weapon, second_weapon) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)");
	for (const auto &participant : combat.participants)
	{
		participant_insert.bind(1, combat_id);
		participant_insert.bind(2, participant.participant_id);
		participant_insert.bind(3, participant.name);
		participant_insert.bind(4, static_cast<std::int64_t>(participant.direct_damage));
		participant_insert.bind(5, static_cast<std::int64_t>(participant.dot_damage));
		participant_insert.bind(6, static_cast<std::int64_t>(participant.healing));
		participant_insert.bind(7, participant.active_ms);
		participant_insert.bind(8, participant.first_weapon);
		participant_insert.bind(9, participant.second_weapon);
		participant_insert.insert();
	}
	if (!timeline.empty())
	{
		Statement sample(api, db, "INSERT INTO combat_timeline(combat_id,elapsed_ms,participant_id,damage,healing,q_failures) VALUES (?,?,?,?,?,?)");
		for (const auto &event : timeline)
		{
			if (event.damage > INTEGER_MAX || event.healing > INTEGER_MAX || event.q_failures > INTEGER_MAX)
				throw std::runtime_error("Timeline counter overflow");
			sample.bind(1, combat_id);
			sample.bind(2, event.elapsed_ms);
			sample.bind(3, event.participant_id);
			sample.bind(4, static_cast<std::int64_t>(event.damage));
			sample.bind(5, static_cast<std::int64_t>(event.healing));
			sample.bind(6, static_cast<std::int64_t>(event.q_failures));
			sample.insert();
		}
	}
	insert_q_failures(api, db, failures, combat_id);
	transaction.commit();
}

}
