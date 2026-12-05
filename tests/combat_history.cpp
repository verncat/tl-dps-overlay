#include "decode.h"
#include "history.h"

#include <chrono>
#include <filesystem>
#include <stdexcept>

namespace
{
void check(bool condition)
{
	if (!condition)
	{
		throw std::runtime_error("Combat history assertion failed");
	}
}
}

int main(int argc, char **argv)
{
	// Use the actual decoder with two targets and two participants.
	constexpr std::uint8_t direct[] = {0x10, 0x20, 0x18, 0x10, 0x2a, 0x02, 0x08, 0x64};
	constexpr std::uint8_t other_target[] = {0x10, 0x22, 0x18, 0x10, 0x2a, 0x02, 0x08, 0x64};
	constexpr std::uint8_t dot[] = {0x10, 0x22, 0x18, 0x28, 0x20, 0x10};
	constexpr std::uint8_t second_player[] = {0x10, 0x22, 0x18, 0x12, 0x2a, 0x02, 0x08, 0x64};
	dps::Decoder decoder;
	decoder.onMessage(dps::DIRECT_TAG, direct, 1);
	decoder.onMessage(dps::DIRECT_TAG, other_target, 3);
	decoder.onMessage(dps::DOT_TAG, dot, 13);
	decoder.onMessage(dps::DIRECT_TAG, second_player, 14);
	decoder.cycle_target();
	decoder.archiveIdleCombat(73);
	check(!decoder.takeArchivedCombat());
	decoder.archiveIdleCombat(74);
	auto archived = decoder.takeArchivedCombat();
	check(archived.has_value());
	const auto &[combat, reason] = *archived;
	check(std::string_view(reason) == "idle" && combat.first_hit == 1 && combat.last_hit == 14);
	check(combat.participants.size() == 2);
	const auto &first = combat.participants.at({16, 0});
	check(first.damage == 120 && first.periodic_damage == 20 && first.active_seconds == 7);
	check(combat.participants.at({18, 0}).damage == 50);
	check(combat.timeline.size() == 4 && combat.timeline.front().seconds == 1 && combat.timeline.front().damage == 50);
	check(combat.timeline[2].seconds == 13 && combat.timeline[2].damage == 20 && combat.timeline[3].player == dps::CasterKey{18, 0});
	decoder.archiveIdleCombat(80);
	check(!decoder.takeArchivedCombat() && decoder.hasCombat());
	decoder.onMessage(dps::DIRECT_TAG, direct, 80);
	check(!decoder.takeArchivedCombat());
	decoder.onMessage(dps::DOT_TAG, dot, 140);
	archived = decoder.takeArchivedCombat();
	check(archived && archived->first.participants.at({16, 0}).damage == 50);
	decoder.archiveCombat("manual_reset");
	archived = decoder.takeArchivedCombat();
	check(archived && archived->first.participants.at({16, 0}).periodic_damage == 20);

	// A roster profile arriving after damage still supplies the nickname to history.
	dps::Decoder named;
	named.onMessage(dps::DIRECT_TAG, direct, 1);
	constexpr std::uint8_t profile[] = {0x08, 0x65, 0x12, 0x05, 'P', 'i', 'z', 'h', 'o', 0x98, 0x01, 0x10};
	named.onMessage(dps::NAME_TAG, profile, 2);
	named.archiveCombat("manual_reset");
	const auto named_combat = named.takeArchivedCombat();
	check(named_combat && named_combat->first.names.at(101) == "Pizho" && named_combat->first.participants.at({0, 101}).damage == 50);

	// Party snapshot uses repeated 1 -> 5 -> 1 profiles. One member has no
	// combat ID in the snapshot; a later per-member update binds that row.
	constexpr std::uint8_t party[] = {0x0a, 31, 0x08, 1,
		0x2a, 14, 0x0a, 12, 0x08, 0x65, 0x12, 5, 'A', 'l', 'p', 'h', 'a', 0x98, 1, 16,
		0x2a, 11, 0x0a, 9, 0x08, 0x66, 0x12, 5, 'B', 'r', 'a', 'v', 'o'};
	constexpr std::uint8_t update[] = {0x0a, 14, 0x0a, 12,
		0x08, 0x66, 0x12, 5, 'B', 'r', 'a', 'v', 'o', 0x98, 1, 18};
	dps::Decoder group;
	group.onMessage(dps::DIRECT_TAG, other_target, 1);
	group.onMessage(dps::DIRECT_TAG, second_player, 2);
	group.onMessage(dps::PARTY_LIST_TAG, party, 3);
	group.onMessage(dps::ROSTER_TAG, update, 4);
	group.archiveCombat("manual_reset");
	const auto group_combat = group.takeArchivedCombat();
	check(group_combat && group_combat->first.participants.size() == 2);
	check(group_combat->first.names.at(101) == "Alpha" && group_combat->first.names.at(102) == "Bravo");
	check(group_combat->first.participants.at({0, 101}).damage == 50 && group_combat->first.participants.at({0, 102}).damage == 50);

	// Also verify the system SQLite writer can commit (optionally to a file for
	// read-back by the viewer); no game or network access required.
	dps::HistoryStore store(argc > 1 ? std::filesystem::path(argv[1]) : std::filesystem::path(L":memory:"));
	store.save({1700000000000, 1700000013000, 13000, "idle", {{"entity:16", "Пижон", 100, 20, 0, 7000}, {"entity:18", "#18", 50, 0, 0, 0}}});

	const auto path = std::filesystem::absolute(L"nickname-test-" + std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count()) + L".sqlite3");
	struct Cleanup
	{
		std::filesystem::path path;
		~Cleanup() { std::error_code error; std::filesystem::remove(path, error); }
	} cleanup{path};
	dps::HistoryStore nickname_store(path);
	nickname_store.save({1, 1001, 1000, "idle", {{"char:101", "#101", 10, 0, 0, 0}, {"entity:16", "#16", 20, 0, 0, 0}}});
	nickname_store.save({1002, 2002, 1000, "idle", {{"char:101", "Пижон", 10, 0, 0, 0, 2, 3}, {"entity:16", "Другой", 20, 0, 0, 0}}},
		{{0, "char:101", 10, 0, 0}, {1000, "entity:16", 20, 9, 1}});
	check(dps::readCombatTimeline(1, path).empty());
	const auto timeline = dps::readCombatTimeline(2, path);
	check(timeline.size() == 2 && timeline[0].elapsed_ms == 0 && timeline[0].damage == 10 && timeline[1].elapsed_ms == 1000);
	check(timeline[1].participant_id == "entity:16" && timeline[1].healing == 9 && timeline[1].q_failures == 1);
	check(dps::readRosterHistory(path).empty() && dps::readQFailures(path).empty());
	constexpr std::uint64_t full_id = 18446744073709551615ULL;
	nickname_store.saveLogs({{0, 1700000000100, {{"char:101", "Пижон", "16", 4, 7}, {"char:102", "Bravo", ""}}}},
		{{1700000000200, "char:101", "Пижон", full_id, 24, 42, 3, 8}, {1700000000300, "entity:17@session", "", 1, 24, 42}});
	const auto rosters = dps::readRosterHistory(path);
	const auto failures = dps::readQFailures(path);
	check(rosters.size() == 1 && rosters[0].recorded_at == 1700000000100 && rosters[0].members.size() == 2);
	check(rosters[0].members[0].name == "Пижон" && rosters[0].members[0].entity_id == "16" && rosters[0].members[1].entity_id.empty());
	check(failures.size() == 2 && failures[0].occurred_at == 1700000000300 && failures[1].attack_skill_id == full_id);
	check(failures[1].name == "Пижон" && failures[1].attack_cast_id == 42);
	check(dps::readGuildHistory(path).empty());
	nickname_store.saveGuild({{0, 1700100000000, {{"char:101", "Тест,Игрок", 123, 456, true, 1700000000500, 9, 6},
		{"char:102", "Bravo", 0, 0, false, 1700000000101}}}, {0, 1700090000000, {{"char:101", "Тест,Игрок", 123, 455, true, 1700000000500}}}});
	const auto guild = dps::readGuildHistory(path);
	check(guild.size() == 2 && guild[0].recorded_at == 1700100000000 && guild[0].members.size() == 2);
	const auto &online = guild[0].members[0], &offline = guild[0].members[1];
	check(online.participant_id == "char:101" && online.name == "Тест,Игрок" && online.contribution == 123 && online.activity_points == 456 && online.online);
	check(!offline.online && offline.contribution == 0 && offline.activity_points == 0 && offline.last_activity_ms == 1700000000101);
	check(guild[1].members.front().activity_points == 455);
	check(online.first_weapon == 9 && online.second_weapon == 6 && !offline.first_weapon && !offline.second_weapon);
	check(rosters[0].members[0].first_weapon == 4 && rosters[0].members[0].second_weapon == 7);
	check(failures[1].first_weapon == 3 && failures[1].second_weapon == 8);
	const auto history = dps::readHistory(path);
	check(history.size() == 2 && history[0].combat.participants[0].first_weapon == 2 && history[0].combat.participants[0].second_weapon == 3);
	check(!history[1].combat.participants[0].first_weapon && !history[1].combat.participants[0].second_weapon);
	check(history.size() == 2 && history[1].combat.participants[0].name == "Пижон" && history[1].combat.participants[1].name == "#16");
	check(failures[0].battle_id == 0 && failures[1].battle_id == 0);
	const dps::HistoryCombat linked_battle{3000, 4000, 1000, "idle", {{"char:101", "Pizho", 50, 0, 0, 1000}}};
	const dps::HistoryQFailure linked_q{3890, "char:101", "Pizho", 3, 32, 55};
	nickname_store.save(linked_battle, {{890, "char:101", 0, 0, 1}}, {linked_q});
	const auto linked = dps::readQFailures(path);
	const auto stored_battles = dps::readHistory(path);
	check(linked.size() == 3 && linked.back().battle_id == stored_battles.front().id && linked.back().attack_cast_id == 55);
	check(dps::readCombatTimeline(stored_battles.front().id, path).size() == 1);
	const dps::HistoryQFailure invalid_q{4900, "char:101", "Pizho", 3, 32, 56, 99};
	bool rejected = false;
	try
	{
		nickname_store.save(linked_battle, {{890, "char:101", 0, 0, 1}}, {linked_q, invalid_q});
	} catch (const std::exception &)
	{
		rejected = true;
	}
	check(rejected && dps::readHistory(path).size() == stored_battles.size() && dps::readQFailures(path).size() == linked.size());

}
