#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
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
};

struct HistoryRosterSnapshot
{
	std::int64_t id = 0;
	std::int64_t recorded_at = 0;
	std::vector<HistoryRosterMember> members;
};

struct HistoryQFailure
{
	std::int64_t occurred_at = 0;
	std::string participant_id;
	std::string name;
	std::uint64_t attack_skill_id = 0;
	std::uint64_t attack_entity_id = 0;
	std::uint64_t attack_cast_id = 0;
};

std::filesystem::path historyPath();
std::vector<HistoryEntry> readHistory(const std::filesystem::path &path = historyPath());
std::vector<HistoryTimelineEvent> readCombatTimeline(std::int64_t combat_id, const std::filesystem::path &path = historyPath());
std::vector<HistoryRosterSnapshot> readRosterHistory(const std::filesystem::path &path = historyPath());
std::vector<HistoryQFailure> readQFailures(const std::filesystem::path &path = historyPath());

class HistoryStore
{
public:
	HistoryStore();
	explicit HistoryStore(const std::filesystem::path &path);
	~HistoryStore();

	HistoryStore(const HistoryStore &) = delete;
	HistoryStore &operator=(const HistoryStore &) = delete;

	void save(const HistoryCombat &combat, const std::vector<HistoryTimelineEvent> &timeline = {});
	void saveLogs(const std::vector<HistoryRosterSnapshot> &snapshots, const std::vector<HistoryQFailure> &failures);

private:
	struct Impl;
	std::unique_ptr<Impl> impl;
};

}
