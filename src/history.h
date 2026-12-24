#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace dps
{

struct HistoryParticipant
{
	std::string participant_id;
	std::string name;
	std::uint64_t direct_damage = 0;
	std::uint64_t dot_damage = 0;
	std::uint64_t healing = 0;
	std::int64_t active_ms = 0;
	std::uint8_t first_weapon = 0, second_weapon = 0;
};

struct HistoryTimelineEvent
{
	std::int64_t elapsed_ms = 0;
	std::string participant_id;
	std::uint64_t damage = 0, healing = 0, q_failures = 0;
};

struct HistoryCombat
{
	std::int64_t started_at = 0;
	std::int64_t ended_at = 0;
	std::int64_t duration_ms = 0;
	std::string end_reason;
	std::vector<HistoryParticipant> participants;
};

struct HistoryEntry
{
	std::int64_t id;
	HistoryCombat combat;
};

struct HistoryRosterMember
{
	std::string participant_id;
	std::string name;
	std::string entity_id;
	std::uint8_t first_weapon = 0, second_weapon = 0;
	std::uint32_t subgroup = 0; // 0 if not applicable or unknown
};

struct HistoryRosterSnapshot
{
	std::int64_t id = 0;
	std::int64_t recorded_at = 0;
	std::vector<HistoryRosterMember> members;
	bool is_raid = false;
	std::string group_key; // Decimal uint64; empty for unknown or legacy snapshots.
};

struct HistoryQFailure
{
	std::int64_t occurred_at = 0;
	std::string participant_id;
	std::string name;
	std::uint64_t attack_skill_id = 0;
	std::uint64_t attack_entity_id = 0;
	std::uint64_t attack_cast_id = 0;
	std::uint8_t first_weapon = 0, second_weapon = 0;
	std::int64_t battle_id = 0; // 0 for standalone and legacy Q rows
	std::int64_t id = 0; // Local persistence key, not sent over the API.
};

struct HistoryGuildMember
{
	std::string participant_id;
	std::string name;
	std::uint64_t contribution = 0;
	std::uint64_t activity_points = 0;
	bool online = false;
	std::int64_t last_activity_ms = 0;
	std::uint8_t first_weapon = 0, second_weapon = 0;
};

struct HistoryGuildSnapshot
{
	std::int64_t id = 0;
	std::int64_t recorded_at = 0;
	std::vector<HistoryGuildMember> members;
};

std::filesystem::path historyPath();
std::vector<HistoryGuildSnapshot> readGuildHistory(const std::filesystem::path &path = historyPath());
std::vector<HistoryEntry> readHistory(const std::filesystem::path &path = historyPath());
std::vector<HistoryTimelineEvent> readCombatTimeline(std::int64_t combat_id, const std::filesystem::path &path = historyPath());
std::vector<HistoryRosterSnapshot> readRosterHistory(const std::filesystem::path &path = historyPath());
std::vector<HistoryQFailure> readQFailures(const std::filesystem::path &path = historyPath());

struct HistorySiteUpload
{
	std::string id;
	std::string data;
};

class HistoryStore
{
public:
	HistoryStore();
	explicit HistoryStore(const std::filesystem::path &path);
	~HistoryStore();

	HistoryStore(const HistoryStore &) = delete;
	HistoryStore &operator=(const HistoryStore &) = delete;

	void save(const HistoryCombat &combat, const std::vector<HistoryTimelineEvent> &timeline = {},
		const std::vector<HistoryQFailure> &failures = {});
	void saveGuild(const std::vector<HistoryGuildSnapshot> &snapshots);
	void saveLogs(const std::vector<HistoryRosterSnapshot> &snapshots, const std::vector<HistoryQFailure> &failures);

	// Stage caller-validated canonical JSON for an existing guild or Q row.
	// Retries return the same UUID and data. A different scope (opaque account +
	// space, never a token) is rejected; empty payload is OK only for a retry.
	HistorySiteUpload prepareSiteUpload(std::string_view dataset, std::int64_t local_id, std::string payload, std::string_view scope);

private:
	struct Impl;
	std::unique_ptr<Impl> impl;
};

}
