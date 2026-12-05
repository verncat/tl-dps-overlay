#include "history.h"

#include <iostream>
#include <limits>
#include <stdexcept>
#include <string_view>

int main(int argc, char **argv)
{
	if (argc != 2)
	{
		return 2;
	}
	const std::string_view mode(argv[1]);
	try
	{
		dps::HistoryCombat combat{1700000000000, 1700000001250, 1250, "reset", {{"player-1", "\xd0\x98\xd0\xbc\xd1\x8f", 100, 25, 50, 900}, {"player-2", "O'Brien", 35, 40, 60, 1100}}};
		if (mode == "default")
		{
			dps::HistoryStore history;
			history.save(combat);
			return 0;
		}
		const auto path = std::filesystem::path(L"history-test-\u0414\u0430\u043d\u043d\u044b\u0435") / L"history.sqlite3";
		if (mode == "read")
		{
			if (!dps::readHistory(path).empty() || std::filesystem::exists(path.parent_path()))
			{
				throw std::runtime_error("Missing history was created by the reader");
			}
			dps::HistoryStore history(path);
			if (!dps::readHistory(path).empty())
			{
				throw std::runtime_error("Expected a new database to have no history");
			}
			history.save(combat);
			combat.participants.clear();
			history.save(combat);
			--combat.started_at;
			history.save(combat);
			const auto entries = dps::readHistory(path);
			if (entries.size() != 3 || entries[0].id != 2 || entries[1].id != 1 || entries[2].id != 3 ||
				!entries[0].combat.participants.empty() || !entries[2].combat.participants.empty())
			{
				throw std::runtime_error("Unexpected history order or participant grouping");
			}
			const auto &result = entries[1].combat;
			if (result.started_at != 1700000000000 || result.ended_at != 1700000001250 || result.duration_ms != 1250 ||
				result.end_reason != "reset" || result.participants.size() != 2)
			{
				throw std::runtime_error("Unexpected history combat fields");
			}
			const auto &player = result.participants[0];
			if (player.participant_id != "player-1" || player.name != "\xd0\x98\xd0\xbc\xd1\x8f" || player.direct_damage != 100 ||
				player.dot_damage != 25 || player.healing != 50 || player.active_ms != 900 || result.participants[1].name != "O'Brien")
			{
				throw std::runtime_error("Unexpected history participant fields");
			}
			return 0;
		}
		dps::HistoryStore history(path);
		if (mode == "save")
		{
			history.save(combat);
			return 0;
		}
		if (mode == "overflow")
		{
			combat.participants[0].direct_damage = static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)());
		}
		else if (mode == "rollback")
		{
			// The integration driver installs a trigger rejecting the second participant.
			combat.participants[1].participant_id = "reject-me";
		}
		else
		{
			return 2;
		}
		try
		{
			history.save(combat);
		}
		catch (const std::runtime_error &error)
		{
			const std::string_view message(error.what());
			return message.find(mode == "overflow" ? "exceeds SQLite INTEGER range" : "test trigger") != std::string_view::npos ? 0 : 1;
		}
	}
	catch (const std::exception &error)
	{
		std::cerr << error.what() << '\n';
	}
	return 1;
}
