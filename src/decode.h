#pragma once

#include "protocol.h"

#include <cstdint>
#include <compare>
#include <map>
#include <optional>
#include <utility>
#include <set>
#include <span>
#include <string>
#include <vector>

namespace dps
{

// A caster that has not dealt damage for this long is greying out and its DPS
// freezes (the row stays in the list). Distinct from the combat-clear gap below.
inline constexpr double STALE_SECONDS = 5.0;

// close the combat window without splitting short boss-to-add transitions
inline constexpr double COMBAT_CLEAR_SECONDS = 60.0;

// hold briefly to absorb interleaved boss and add hits
inline constexpr double TARGET_HOLD_SECONDS = 1.0;

// The server can reuse an entity ID for a different character during one combat.
struct CasterKey
{
	std::uint64_t entity_id = 0;
	std::uint64_t char_id = 0;
	auto operator<=>(const CasterKey &) const = default;
};

// One player's contribution within the current combat.
struct CasterStat
{
	std::uint64_t damage = 0;
	std::uint64_t periodic_damage = 0; // subset of damage, retained regardless of the D button
	std::uint64_t healing = 0;		   // healing dealt to other players across the combat
	double last_hit = 0.0;			   // stream seconds of this caster's latest hit
	double active_seconds = 0.0;	   // own accumulated time; summaries include up to 5 s after the last hit
	double clock_last_hit = 0.0;
	bool clock_running = false;
	double dps = 0.0; // damage / active_seconds; frozen once stale
	bool stale = false;
	// death and zone transitions stop the row before the idle timeout
	bool stopped = false;
};

// A player death during the current combat, used for the HP-bar timeline marker.
struct DeathMark
{
	CasterKey caster;			 // preserve the row's owner when the entity ID is reused
	std::uint64_t target_hp = 0; // followed target's HP at the moment of death
};

// an unordered pair because swapping active weapons can switch slots
struct WeaponPair
{
	std::uint8_t first = 0;
	std::uint8_t second = 0;
	bool operator==(const WeaponPair &other) const
	{
		return (first == other.first && second == other.second) || (first == other.second && second == other.first);
	}
};

inline constexpr double DEFENSE_RESULT_SECONDS = 2.0;

// Ordered by severity so another component of one Q cannot downgrade its result.
enum class DefensePhase
{
	ACTIVE,
	PERFECT,
	DEFENCE,
	BROKEN,
};

// Relative stream times; the window ages these without changing combat state.
struct DefenseIndicator
{
	DefensePhase phase = DefensePhase::ACTIVE;
	double age = 0.0;
	double remaining = 0.0;
};

// Aggregated view of the current (or most recent retained) combat.
struct CombatSummary
{
	bool started = false; // retained combat data present
	double elapsed = 0.0; // active time on the displayed target (idle gaps out)
	// Visible only while the current connection can still extend this combat.
	int reset_countdown = 0;
	// Damage dealt to the target the meter follows: the denominator for each
	// caster's share. Scoped to the current target.
	std::uint64_t total_damage = 0;
	// Sum of combat-wide healing dealt by the listed players: the denominator
	// for each caster's healing share.
	std::uint64_t total_healing = 0;
	// Number of targets in the current combat roster. The overlay shows its
	// cycle button only when there is more than one.
	std::size_t target_count = 0;
	// Attackers of this target plus every healer in the combat, keyed by identity.
	// Players who never hit this target have zero damage and DPS.
	std::map<CasterKey, CasterStat> casters;
	// Resolved names per row. Unnamed rows display their entity ID.
	std::map<CasterKey, std::string> caster_names;
	// Resolved weapon pair per row (both zero when unknown). The
	// overlay picks a role icon from the set of the two ids.
	std::map<CasterKey, WeaponPair> caster_weapons;
	std::map<CasterKey, DefenseIndicator> caster_defenses;
	// Player deaths on the followed target, with that target's HP at each death.
	std::vector<DeathMark> death_marks;
	// mid-session captures can miss the local player ID, so hits select the target
	std::uint64_t target_id = 0;
	std::uint64_t target_hp = 0;
	std::uint64_t target_max_hp = 0;
	bool has_target_hp = false;
	bool target_max_hp_exact = false;
	// monster name from 0x446f
	std::string target_name;
	// Q presence is separate from its internal countdown when no duration was sent.
	bool target_q_attack = false;
	double target_cast_remaining = 0.0;

	// Selects the displayed numerator without changing retained combat data or clocks.
	CombatSummary damageView(bool include_periodic_damage) const;
};

// combat state and name directories for one captured connection
class Decoder
{
public:
	// `seconds` is a monotonic stream clock (steady-clock elapsed for live capture).
	void onMessage(std::uint16_t opcode, std::span<const std::uint8_t> body, double seconds);

	// Manual reset: drop the current/frozen combat back to the empty state.
	void clear();

	// All-target history is separate from the selected target and DoT UI toggle.
	struct HistoryEvent
	{
		double seconds;
		CasterKey player;
		std::uint64_t damage = 0, healing = 0, q_failures = 0;
	};
	struct QFailure
	{
		double seconds = 0.0;
		CasterKey defender;
		std::string name; // empty if no confirmed nickname at the time of the hit
		std::uint64_t attack_skill_id = 0;
		std::uint64_t attack_entity_id = 0;
		std::uint64_t attack_cast_id = 0;
		WeaponPair weapons;
	};
	struct HistorySnapshot
	{
		double first_hit = 0.0;
		double last_hit = 0.0;
		std::map<CasterKey, CasterStat> participants;
		std::map<std::uint64_t, std::string> names;
		std::vector<HistoryEvent> timeline;
		std::vector<QFailure> q_failures; // exact events linked to this archived battle
		std::map<CasterKey, WeaponPair> weapons; // known equipment keyed like participants
	};
	void archiveCombat(const char *reason);
	void archiveIdleCombat(double seconds);
	std::optional<std::pair<HistorySnapshot, const char *>> takeArchivedCombat();

	struct PartyMember
	{
		std::uint64_t char_id = 0;
		std::string name;
		std::uint64_t entity_id = 0; // 0 when absent from the roster packet
		WeaponPair weapons;
		bool operator==(const PartyMember &) const = default;
	};
	struct PartySnapshot
	{
		double seconds = 0.0;
		std::vector<PartyMember> members; // canonical order by char_id
		std::uint64_t group_key = 0;
	};
	struct RaidMember
	{
		PartyMember player;
		std::uint32_t subgroup = 0; // 1-based raid subgroup slot
		bool operator==(const RaidMember &) const = default;
	};
	struct RaidSnapshot
	{
		double seconds = 0.0;
		std::vector<RaidMember> members; // canonical order by subgroup, then char_id
		std::uint64_t group_key = 0;
	};
	struct GuildMember
	{
		std::uint64_t char_id = 0;
		std::string name;
		std::uint64_t contribution = 0;
		std::uint64_t activity_points = 0;
		bool online = false;
		std::int64_t last_activity_ms = 0; // Unix time; used for the last-seen label when offline
		WeaponPair weapons;
		bool operator==(const GuildMember &) const = default;
	};
	struct GuildSnapshot
	{
		double seconds = 0.0;
		std::vector<GuildMember> members; // canonical order by char_id
	};
	// Standalone logs survive clear(); associated Q are emitted only with the archive.
	std::vector<PartySnapshot> takePartySnapshots();
	std::vector<RaidSnapshot> takeRaidSnapshots();
	std::vector<GuildSnapshot> takeGuildSnapshots();
	std::vector<QFailure> takeQFailures();
	bool hasCombat() const
	{
		return started;
	}

	// A suspended capture displays the retained combat with stale rows and no countdown.
	CombatSummary summary(double seconds, bool receiving = true) const;

	// Cycle the displayed target to the next one in the combat roster. Damage and
	// healing keep accumulating for every target; only the view changes.
	void cycle_target();

private:
	// The target the summary should display: the manual pin while its target is
	// still in the roster, otherwise the auto target (last-hit hold).
	std::uint64_t shown_target() const;
	void reset_combat(double seconds);
	CasterKey caster_key(std::uint64_t entity_id) const;
	void remember_name(std::uint64_t char_id, std::string name);
	void remember_entity(std::uint64_t entity_id, std::uint64_t char_id, double seconds);
	void remember_player(std::uint64_t entity_id);
	void remember_npc(std::uint64_t entity_id, double seconds);
	void discard_player_target(std::uint64_t entity_id);
	void refresh_combat();
	void remember_login_entity(double seconds);
	static std::optional<PartyMember> profile_identity(const std::vector<ProtoField> &fields);
	void remember_profile(std::span<const std::uint8_t> body, double seconds);
	void remember_profile(const PartyMember &member, double seconds);
	void observe_party_list(std::span<const std::uint8_t> body, double seconds);
	void observe_party_member_event(std::span<const std::uint8_t> body, double seconds);
	void publish_party(std::uint64_t key, std::vector<PartyMember> roster, double seconds);
	void observe_raid_list(std::span<const std::uint8_t> body, double seconds);
	void publish_raid(std::uint64_t key, std::vector<RaidMember> roster, double seconds);
	void observe_guild_list(std::span<const std::uint8_t> body, double seconds);
	void remember_entity_name(std::span<const std::uint8_t> body, double seconds);
	void remember_visible(std::span<const std::uint8_t> body, double seconds);
	void stop_caster(std::uint64_t entity_id, double seconds);
	void stop_all_casters(double seconds);
	void finish_target(std::uint64_t entity_id, double seconds);
	// Matches the summary's roster: this target's attackers plus combat-wide healers.
	bool is_listed_caster(const CasterKey &caster, const std::map<CasterKey, CasterStat> &damage_casters) const;
	// Records a death on every target whose list includes this player.
	void record_death(std::uint64_t entity_id);
	void record_clock_stop(std::uint64_t target_id, const CasterKey &key, double seconds);
	void rebuild_caster_clock(std::uint64_t target_id, const CasterKey &key);
	bool is_combat_caster(const CasterKey &caster) const;
	void observe_defense_cast(const CastEvent &cast, double seconds);
	void observe_defense_result(const DamageEvent &event, double seconds);
	// Shared accumulation for direct and periodic hits: extends the
	// combat window and adds `damage` to the (caster, target) pair.
	void apply_damage(std::uint64_t caster_id, std::uint64_t target_id, std::uint64_t damage, bool periodic, bool has_target_hp, std::uint64_t target_hp, double seconds);

	// Adds `amount` to the caster's combat-wide healing total, skipping self-heals
	// (caster == target). Healing is target-independent, so it never extends the
	// combat window or the target's damage rows; the summary includes healers
	// even when they have not dealt damage to the displayed target.
	void apply_heal(std::uint64_t caster_id, std::uint64_t target_id, std::uint64_t amount, double seconds);

	// In-memory directory scoped to one captured TCP connection.
	std::map<std::uint64_t, std::string> char_to_name;
	std::map<std::uint64_t, std::uint64_t> entity_to_char;
	std::map<std::uint64_t, std::uint64_t> char_to_entity;
	std::set<std::uint64_t> player_entities; // known from combat even without a name
	std::set<std::uint64_t> npc_entities;	 // positive spawn/name evidence, not combat heuristics
	std::uint64_t login_char_id = 0;
	std::uint64_t login_entity_id = 0;
	// Equipped weapon pair per character id, from the same profile that carries
	// the name. Keyed by character so a re-mapped entity keeps its class.
	std::map<std::uint64_t, WeaponPair> char_to_weapons;
	// Monster/NPC name per combat entity id (0x446f), for the target header.
	std::map<std::uint64_t, std::string> entity_to_name;
	// Maximum HP can be announced before the first hit, so it lives with the connection.
	std::map<std::uint64_t, std::uint64_t> entity_max_hp;
	// Use the same identity as damage so a reused entity ID cannot transfer healing.
	std::map<CasterKey, std::uint64_t> caster_healing;
	// Value: revival/new action observed; the next direct hit can resume the row.
	// In-flight hits and lingering effects alone cannot revive a dead player.
	std::map<CasterKey, bool> dead_casters;
	struct DefenseState
	{
		DefensePhase phase = DefensePhase::ACTIVE;
		std::uint64_t cast_id = 0;
		std::uint64_t skill_id = 0;
		std::uint64_t attacker_id = 0;
		std::uint64_t attack_cast_id = 0;
		double started = 0.0;
		double until = 0.0;
	};
	std::map<CasterKey, DefenseState> caster_defenses;
	std::uint64_t latest_party_key = 0;
	std::vector<PartyMember> latest_party;
	std::vector<PartySnapshot> pending_party_snapshots;
	std::uint64_t latest_raid_key = 0;
	std::vector<RaidMember> latest_raid;
	std::vector<RaidSnapshot> pending_raid_snapshots;
	std::vector<GuildMember> latest_guild;
	std::vector<GuildSnapshot> pending_guild_snapshots;
	std::vector<QFailure> pending_q_failures;
	std::vector<QFailure> combat_q_failures;
	void release_combat_q_failures();
	// The last hit on any target controls retention for the whole combat.
	bool started = false;
	double last_damage_seconds = 0.0;
	bool combat_archived = false;
	std::optional<std::pair<HistorySnapshot, const char *>> archived_combat;
	enum class TimingKind
	{
		HIT,
		INACTIVE_HIT,
		STOP,
	};
	struct TimingEvent
	{
		double seconds = 0.0;
		CasterKey caster;
		TimingKind kind = TimingKind::HIT;
		std::uint64_t damage = 0;
	};
	// Damage is already represented by the per-target timing stream.
	std::vector<HistoryEvent> extra_history_events;
	bool timeline_complete = true;
	void record_history_event(HistoryEvent event);
	std::size_t timing_hits = 0;
	struct TargetStat
	{
		std::uint64_t damage = 0;
		std::uint64_t hp = 0;
		std::uint64_t highest_hp = 0; // fallback when the server's maximum was missed
		bool has_hp = false;
		bool awaiting_hp = false;	  // first HP-bearing hit after this target was idle
		bool combat_was_idle = false; // retained across DoT until that first known HP
		double last_hit_seconds = 0.0;
		double active_seconds = 0.0; // gap beyond STALE_SECONDS is idle on this target
		std::map<CasterKey, CasterStat> casters;
		// Keep stop boundaries when late profiles merge two identities.
		std::vector<TimingEvent> timing;
		// Deaths of this target's casters, for the HP-bar timeline markers.
		std::vector<DeathMark> deaths;
		bool q_attack = false;
		struct QCast
		{
			std::uint64_t skill_id = 0;
			double started = 0.0;
			// Exact defender captured when a BROKEN outcome is recorded for this cast.
			std::set<CasterKey> failures;
		};
		// Match actual Q results, not ordinary hits inside the visible Q window.
		std::map<std::uint64_t, QCast> q_casts;
		// End of the announced ability window; zero means no duration was sent.
		double cast_end = 0.0;
	};
	std::map<std::uint64_t, TargetStat> targets;
	// The entity id of the most recent damage event: the mob the player is
	// hitting now. Reset with the combat so a stale target never survives.
	std::uint64_t current_target_id = 0;
	// Manual display override set by the cycle button; 0 = follow current_target_id.
	std::uint64_t pinned_target = 0;
};

}
