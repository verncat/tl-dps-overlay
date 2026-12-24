#include "decode.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace dps
{
namespace
{

constexpr std::size_t MAX_ENTITY_HEALTH_ENTRIES = 4096;
constexpr std::size_t MAX_PLAYER_ENTITIES = 4096;
constexpr std::size_t MAX_NPC_ENTITIES = 4096;
constexpr std::size_t MAX_HEALING_CASTERS = 4096;
constexpr std::size_t MAX_DEFENSE_CASTERS = 4096;
constexpr std::size_t MAX_Q_CASTS = 16;
constexpr std::size_t MAX_PARTY_MEMBERS = 4096;
constexpr std::size_t MAX_PENDING_PARTY_SNAPSHOTS = 128;
constexpr std::size_t MAX_PENDING_RAID_SNAPSHOTS = 128;
constexpr std::size_t MAX_GUILD_MEMBERS = 4096;
constexpr std::size_t MAX_PENDING_GUILD_SNAPSHOTS = 128;
constexpr std::size_t MAX_PENDING_Q_FAILURES = 4096;
constexpr std::size_t MAX_TIMING_HITS = 1024 * 1024;
constexpr std::uint32_t GUILD_WEAPON_FIRST_FIELD = 7;
constexpr std::uint32_t GUILD_WEAPON_SECOND_FIELD = 8;

std::uint8_t read_weapon(const std::vector<ProtoField> &fields, std::uint32_t number)
{
	const auto *field = findField(fields, number);
	return field && field->wire == 0 ? weaponIdFromField(field->varint) : 0;
}

double caster_seconds(const CasterStat &stat, double seconds)
{
	const double tail = stat.clock_running ? std::clamp(seconds - stat.clock_last_hit, 0.0, STALE_SECONDS) : 0.0;

	return stat.active_seconds + tail;
}

void advance_caster_clock(CasterStat &stat, double seconds)
{
	stat.active_seconds = caster_seconds(stat, seconds);
	stat.clock_last_hit = seconds;
	stat.clock_running = true;
}

void stop_caster_clock(CasterStat &stat, double seconds)
{
	stat.active_seconds = caster_seconds(stat, seconds);
	stat.clock_running = false;
}

} // namespace

void Decoder::archiveCombat(const char *reason)
{
	if (!started || combat_archived || archived_combat)
	{
		return;
	}

	HistorySnapshot snapshot;
	std::map<CasterKey, std::vector<double>> hits;
	const auto identity = [](CasterKey key) {
		return key.char_id ? CasterKey{0, key.char_id} : key;
	};
	const auto add = [](std::uint64_t &total, std::uint64_t amount) {
		total += std::min(amount, std::numeric_limits<std::uint64_t>::max() - total);
	};
	snapshot.first_hit = last_damage_seconds;
	snapshot.last_hit = last_damage_seconds;

	for (const auto &[id, target] : targets)
	{
		for (const auto &[key, stat] : target.casters)
		{
			auto &row = snapshot.participants[identity(key)];
			add(row.damage, stat.damage);
			add(row.periodic_damage, stat.periodic_damage);
		}

		for (const auto &event : target.timing)
		{
			if (event.kind != TimingKind::STOP)
			{
				snapshot.first_hit = std::min(snapshot.first_hit, event.seconds);
				const auto player = identity(event.caster);
				hits[player].push_back(event.seconds);
				if (timeline_complete) snapshot.timeline.push_back({event.seconds, player, event.damage});
			}
		}
	}

	for (const auto &[key, healing] : caster_healing)
	{
		if (key.char_id || !npc_entities.contains(key.entity_id))
		{
			add(snapshot.participants[identity(key)].healing, healing);
		}
	}

	if (timeline_complete)
	{
		for (auto event : extra_history_events)
		{
			// Healing and Q may arrive after the last outgoing hit but still
			// belong to this battle, until it is archived/reset.
			if (event.seconds < snapshot.first_hit ||
				(!event.player.char_id && npc_entities.contains(event.player.entity_id))) continue;
			event.player = identity(event.player);
			snapshot.timeline.push_back(event);
		}
	}

	// Never turn a later delayed hit into an event for an already archived
	// fight. These candidates were tagged by the live decoder before closing.
	const bool has_battle = !snapshot.participants.empty();
	for (auto &failure : combat_q_failures)
	{
		const auto key = failure.defender;
		if (!has_battle || failure.seconds < snapshot.first_hit || (!key.char_id && npc_entities.contains(key.entity_id)))
		{
			pending_q_failures.push_back(std::move(failure));
			continue;
		}
		const auto player = identity(key);
		snapshot.participants.try_emplace(player);
		if (timeline_complete) snapshot.timeline.push_back({failure.seconds, player, 0, 0, 1});
		snapshot.q_failures.push_back(std::move(failure));
	}
	combat_q_failures.clear();

	for (auto &[key, row] : snapshot.participants)
	{
		if (const auto name = char_to_name.find(key.char_id); name != char_to_name.end())
		{
			snapshot.names.emplace(key.char_id, name->second);
		}

		if (const auto equipment = char_to_weapons.find(key.char_id); equipment != char_to_weapons.end())
		{
			snapshot.weapons.emplace(key, equipment->second);
		}

		if (const auto entry = hits.find(key); entry != hits.end())
		{
			auto &times = entry->second;
			std::sort(times.begin(), times.end());
			for (std::size_t i = 1; i < times.size(); ++i)
			{
				row.active_seconds += std::min(times[i] - times[i - 1], STALE_SECONDS);
			}
		}
	}

	if (!snapshot.participants.empty())
	{
		archived_combat.emplace(std::move(snapshot), reason);
	}
	combat_archived = true;
}

void Decoder::archiveIdleCombat(double seconds)
{
	if (started && seconds - last_damage_seconds >= COMBAT_CLEAR_SECONDS)
	{
		archiveCombat("idle");
	}
}

std::optional<std::pair<Decoder::HistorySnapshot, const char *>> Decoder::takeArchivedCombat()
{
	return std::exchange(archived_combat, std::nullopt);
}

std::vector<Decoder::PartySnapshot> Decoder::takePartySnapshots()
{
	return std::exchange(pending_party_snapshots, {});
}

std::vector<Decoder::RaidSnapshot> Decoder::takeRaidSnapshots()
{
	return std::exchange(pending_raid_snapshots, {});
}

std::vector<Decoder::GuildSnapshot> Decoder::takeGuildSnapshots()
{
	return std::exchange(pending_guild_snapshots, {});
}

std::vector<Decoder::QFailure> Decoder::takeQFailures()
{
	return std::exchange(pending_q_failures, {});
}

void Decoder::release_combat_q_failures()
{
	// A manual discard or an occupied archive slot must not turn these
	// events into candidates for the next fight.
	for (auto &failure : combat_q_failures) pending_q_failures.push_back(std::move(failure));
	combat_q_failures.clear();
}

void Decoder::reset_combat(double seconds)
{
	archiveCombat(seconds - last_damage_seconds >= COMBAT_CLEAR_SECONDS ? "idle" : "target_reset");
	release_combat_q_failures();
	combat_archived = false;
	started = true;
	last_damage_seconds = seconds;
	targets.clear(); // per-combat: a past target's damage/HP/casters are never needed again
	timing_hits = 0;
	current_target_id = 0;
	caster_healing.clear();
	extra_history_events.clear();
	timeline_complete = true;
	dead_casters.clear();
	caster_defenses.clear();
	pinned_target = 0;
}

CasterKey Decoder::caster_key(std::uint64_t entity_id) const
{
	const auto character = entity_to_char.find(entity_id);

	return {entity_id, character == entity_to_char.end() ? 0 : character->second};
}

void Decoder::remember_name(std::uint64_t char_id, std::string name)
{
	if (char_id == 0 || name.empty())
	{
		return;
	}

	if (char_to_name.size() >= 4096 && !char_to_name.contains(char_id))
	{
		throw std::runtime_error("Превышен лимит справочника игроков.");
	}

	char_to_name[char_id] = std::move(name);
}

void Decoder::remember_entity(std::uint64_t entity_id, std::uint64_t char_id, double seconds)
{
	if (entity_id == 0 || char_id == 0)
	{
		return;
	}

	// Both indexes must describe the same pairs, including reused entity IDs.
	if (const auto old = char_to_entity.find(char_id); old != char_to_entity.end())
	{
		if (old->second == entity_id)
		{
			return;
		}

		entity_to_char.erase(old->second);
	}

	if (const auto owner = entity_to_char.find(entity_id); owner != entity_to_char.end() && owner->second != char_id)
	{
		char_to_entity.erase(owner->second);
	}

	entity_to_char[entity_id] = char_id;
	char_to_entity[char_id] = entity_id;
	entity_to_name.erase(entity_id);
	npc_entities.erase(entity_id);
	discard_player_target(entity_id);

	// Resolve a death together with its previously anonymous damage row.
	if (auto death = dead_casters.extract(CasterKey{entity_id, 0}); !death.empty())
	{
		dead_casters.try_emplace(CasterKey{entity_id, char_id}, death.mapped());
	}

	if (auto defense = caster_defenses.extract(CasterKey{entity_id, 0}); !defense.empty())
	{
		defense.key().char_id = char_id;
		const auto existing = caster_defenses.find(defense.key());

		if (existing == caster_defenses.end() || existing->second.started <= defense.mapped().started)
		{
			caster_defenses.insert_or_assign(defense.key(), defense.mapped());
		}
	}

	for (auto &event : extra_history_events)
		if (event.player == CasterKey{entity_id, 0}) event.player.char_id = char_id;

	// Resolve healing collected before the profile without touching previous owners.
	auto healing = caster_healing.extract(CasterKey{entity_id, 0});

	if (!healing.empty())
	{
		healing.key().char_id = char_id;
		auto inserted = caster_healing.insert(std::move(healing));

		if (!inserted.inserted)
		{
			auto &total = inserted.position->second;
			const auto amount = inserted.node.mapped();

			if (total > std::numeric_limits<std::uint64_t>::max() - amount)
			{
				throw std::runtime_error("Переполнен счётчик лечения игрока.");
			}

			total += amount;
		}
	}

	// A character can be identified after their first hit. Keep the first
	// binding for that row even when the world reuses its old entity ID.
	for (auto &[id, target] : targets)
	{
		for (auto &[cast_id, cast] : target.q_casts)
		{
			if (auto prior = cast.failures.extract(CasterKey{entity_id, 0}); !prior.empty())
			{
				prior.value() = {0, char_id};
				cast.failures.insert(std::move(prior));
				const auto nickname = char_to_name.find(char_id);
				const auto resolve = [&](auto &items) {
					for (auto &failure : items)
					{
						if (failure.defender == CasterKey{entity_id, 0} && failure.attack_entity_id == id && failure.attack_cast_id == cast_id)
						{
							failure.defender.char_id = char_id;
							if (nickname != char_to_name.end()) failure.name = nickname->second;
						}
					}
				};
				resolve(pending_q_failures);
				resolve(combat_q_failures);
			}
		}
		for (auto &mark : target.deaths)
		{
			if (mark.caster == CasterKey{entity_id, 0})
			{
				mark.caster.char_id = char_id;
			}
		}

		// If identified and unidentified rows merge, retain their earliest death.
		std::set<CasterKey> death_casters;
		std::erase_if(target.deaths, [&](const auto &mark) {
			return !death_casters.insert(mark.caster).second;
		});

		for (auto &[key, stat] : target.casters)
		{
			if (key.entity_id == entity_id && key.char_id && key.char_id != char_id)
			{
				record_clock_stop(id, key, seconds);
				stat.stopped = true;
			}
		}

		auto unknown = target.casters.extract(CasterKey{entity_id, 0});

		if (!unknown.empty())
		{
			for (auto &hit : target.timing)
			{
				if (hit.caster == CasterKey{entity_id, 0})
				{
					hit.caster.char_id = char_id;
				}
			}

			unknown.key().char_id = char_id;
			auto inserted = target.casters.insert(std::move(unknown));

			if (!inserted.inserted)
			{
				auto &existing = inserted.position->second;
				const auto &resolved = inserted.node.mapped();
				const auto damage = existing.damage + resolved.damage;
				const auto periodic_damage = existing.periodic_damage + resolved.periodic_damage;

				if (resolved.last_hit > existing.last_hit)
				{
					existing = resolved;
				}

				existing.damage = damage;
				existing.periodic_damage = periodic_damage;
				rebuild_caster_clock(id, inserted.position->first);

				if (existing.stopped || dead_casters.contains(inserted.position->first))
				{
					record_clock_stop(id, inserted.position->first, seconds);
				}
			}
		}
	}
}

void Decoder::remember_player(std::uint64_t entity_id)
{
	if (npc_entities.contains(entity_id) || entity_to_char.contains(entity_id))
	{
		return;
	}

	if (player_entities.size() < MAX_PLAYER_ENTITIES)
	{
		player_entities.insert(entity_id);
	}

	discard_player_target(entity_id);
}

void Decoder::discard_player_target(std::uint64_t entity_id)
{
	const auto target = targets.find(entity_id);

	if (target == targets.end())
	{
		return;
	}

	timing_hits -= static_cast<std::size_t>(std::count_if(target->second.timing.begin(), target->second.timing.end(), [](const auto &event) {
		return event.kind != TimingKind::STOP;
	}));
	targets.erase(target);
	refresh_combat();
}

void Decoder::refresh_combat()
{
	if (targets.empty())
	{
		clear();
		return;
	}

	// An ordinary hit can precede positive identification as a player.
	const auto latest = std::max_element(targets.begin(), targets.end(), [](const auto &a, const auto &b) {
		return a.second.last_hit_seconds < b.second.last_hit_seconds;
	});
	last_damage_seconds = latest->second.last_hit_seconds;

	if (!targets.contains(current_target_id))
	{
		current_target_id = latest->first;
	}
}

void Decoder::remember_login_entity(double seconds)
{
	// An existing roster or visibility binding takes precedence over login effects.
	if (login_char_id && login_entity_id && !char_to_entity.contains(login_char_id) && !entity_to_char.contains(login_entity_id))
	{
		remember_entity(login_entity_id, login_char_id, seconds);
	}
}

void Decoder::onMessage(std::uint16_t opcode, std::span<const std::uint8_t> body, double seconds)
{
	if (opcode == LOGIN_CHARACTER_TAG)
	{
		if (auto character = decodeLoginCharacter(body))
		{
			remember_name(character->char_id, std::move(character->name));

			if (!login_char_id)
			{
				login_char_id = character->char_id;
				remember_login_entity(seconds);
			}
		}

		return;
	}

	if (opcode == LOGIN_ENTITY_TAG)
	{
		if (!login_entity_id)
		{
			if (const auto entity = decodeLoginEntity(body))
			{
				login_entity_id = *entity;
				remember_login_entity(seconds);
			}
		}

		return;
	}

	if (opcode == GUILD_LIST_TAG)
	{
		observe_guild_list(body, seconds);
		return;
	}

	if (opcode == RAID_LIST_TAG)
	{
		observe_raid_list(body, seconds);
		return;
	}

	if (opcode == PARTY_LIST_TAG)
	{
		observe_party_list(body, seconds);
		return;
	}

	if (opcode == PARTY_MEMBER_EVENT_TAG)
	{
		observe_party_member_event(body, seconds);
		return;
	}

	if (opcode == NAME_TAG || opcode == ROSTER_TAG || opcode == ROSTER_UPDATE_TAG || opcode == ENTITY_PROFILE_TAG)
	{
		std::vector<ProtoField> fields;

		if (!parseProtobuf(body, fields))
		{
			return;
		}

		if (opcode == NAME_TAG)
		{
			// 0x7870 is a generic character profile, sent for other characters
			// too, so it only feeds the name directory (no self assumption).
			remember_profile(body, seconds);
		} else
		{
			const auto block_number = opcode == ROSTER_UPDATE_TAG ? 2u : 1u;

			for (const auto &field : fields)
			{
				if (field.number != block_number || field.wire != 2)
				{
					continue;
				}

				std::vector<ProtoField> block;

				if (!parseProtobuf(field.bytes, block))
				{
					continue;
				}

				for (const auto &member : block)
				{
					if (member.number == 1 && member.wire == 2)
					{
						remember_profile(member.bytes, seconds);
					}
				}
			}
		}

		return;
	}

	// A combat-entity name (0x446f) is the only captured source of monster/NPC
	// names, so it fills the target-name directory.
	if (opcode == ENTITY_NAME_TAG)
	{
		remember_entity_name(body, seconds);
		return;
	}

	if (opcode == NPC_SPAWN_TAG)
	{
		if (const auto entity = decodeNpcSpawn(body))
		{
			remember_npc(*entity, seconds);
		}

		return;
	}

	if (opcode == VISIBLE_TAG)
	{
		remember_visible(body, seconds);
		return;
	}

	if (opcode == ENTITY_STATS_TAG)
	{
		const auto hp = decodeEntityMaxHp(body);

		if (hp && (entity_max_hp.size() < MAX_ENTITY_HEALTH_ENTRIES || entity_max_hp.contains(hp->entity_id)))
		{
			entity_max_hp[hp->entity_id] = hp->max_hp;
		}

		if (const auto current = decodeEntityHp(body); current && current->hp == 0)
		{
			finish_target(current->entity_id, seconds);
		}

		return;
	}

	// A despawn means the entity left the world for any reason — a mob resetting,
	// a player running away, or a death. It is not a reliable death signal, so it
	// stops the removed caster and Q indicator; the death marker comes from the
	// killing blow (0x4a7f field 7) or the 0x6f52 record instead.
	if (opcode == DESPAWN_TAG)
	{
		if (const auto entity = decodeDespawn(body); entity && *entity)
		{
			stop_caster(*entity, seconds);

			if (const auto target = targets.find(*entity); target != targets.end())
			{
				target->second.q_attack = false;
				target->second.cast_end = 0.0;
				target->second.q_casts.clear();
			}
		}

		return;
	}

	// The death record can arrive without a final direct hit for the target.
	if (opcode == DEATH_TAG)
	{
		if (const auto death = decodeDeath(body); death)
		{
			if (!death->died)
			{
				if (const auto caster = dead_casters.find(caster_key(death->entity_id)); caster != dead_casters.end())
				{
					caster->second = true;
				}

				return;
			}

			stop_caster(death->entity_id, seconds);

			if (const auto target = targets.find(death->entity_id); target != targets.end())
			{
				finish_target(death->entity_id, seconds);
			} else
			{
				record_death(death->entity_id);
			}
		}

		return;
	}

	// Leaving the zone ends every tracked attacker at once: they are no longer
	// hitting our target, so their DPS must not keep diluting over the gap.
	if (opcode == ZONE_CHANGE_TAG)
	{
		if (isZoneTransition(body))
		{
			stop_all_casters(seconds);
		}

		return;
	}

	// Q presence follows the whole announced ability window. Ordinary attacks
	// may be interleaved with charging and must not shorten a timed Q indicator.
	if (opcode == CAST_TAG)
	{
		if (const auto cast = decodeCast(body))
		{
			if (cast->player_action)
			{
				remember_player(cast->caster_id);
			}

			observe_defense_cast(*cast, seconds);

			// A new action is evidence of revival; only a subsequent direct hit
			// can resume a stopped damage row. Old projectiles cannot do that.
			if (const auto caster = dead_casters.find(caster_key(cast->caster_id)); caster != dead_casters.end())
			{
				caster->second = true;
			}

			if (const auto target = targets.find(cast->caster_id); target != targets.end() && (!target->second.has_hp || target->second.hp > 0))
			{
				auto &stat = target->second;

				if (cast->q_attack)
				{
					double end = cast->total_ms ? seconds + static_cast<double>(cast->total_ms) / 2000.0 : 0.0;

					// Overlapping announcements cannot cut short a previously announced window.
					if (stat.q_attack && stat.cast_end > seconds && end > 0.0)
					{
						end = std::max(stat.cast_end, end);
					}

					stat.cast_end = end;
					stat.q_attack = true;

					if (cast->cast_id)
					{
						// Bound visual history even if a server sends overlapping/untimed casts.
						if (stat.q_casts.size() >= MAX_Q_CASTS && !stat.q_casts.contains(cast->cast_id))
						{
							const auto oldest = std::min_element(stat.q_casts.begin(), stat.q_casts.end(), [](const auto &a, const auto &b) {
								return a.second.started < b.second.started;
							});
							stat.q_casts.erase(oldest);
						}

						auto &tracked = stat.q_casts[cast->cast_id];
						if (tracked.skill_id && cast->skill_id && tracked.skill_id != cast->skill_id)
						{
							tracked.failures.clear();
						}
						if (cast->skill_id) tracked.skill_id = cast->skill_id;
						tracked.started = seconds;
					}
				} else
				{
					// Reuse of a cast number by an ordinary attack cannot retain Q status.
					stat.q_casts.erase(cast->cast_id);

					if (stat.cast_end == 0.0)
					{
						// With no announced duration, the next cast is the available end signal.
						stat.q_attack = false;
					}
				}
			}
		}

		return;
	}

	// Periodic HP damage has its own record, independent of the lifecycle
	// messages that announce or refresh effects.
	if (opcode == DOT_TAG)
	{
		const auto dot = decodeDot(body);

		if (!dot)
		{
			return;
		}

		// A self-buff (caster == target) is not damage to an enemy.
		if (dot->caster_id == dot->target_id)
		{
			return;
		}

		if (entity_to_char.contains(dot->target_id) || player_entities.contains(dot->target_id) || npc_entities.contains(dot->caster_id))
		{
			return;
		}

		if (npc_entities.contains(dot->target_id))
		{
			remember_player(dot->caster_id);
		}

		apply_damage(dot->caster_id, dot->target_id, dot->damage, true, false, 0, seconds);
		return;
	}

	// Periodic heal tick (HoT): the mirror of 0x4a62. Like the direct heal path,
	// apply_heal skips self-heals (caster == target).
	if (opcode == HOT_TAG)
	{
		const auto hot = decodeHot(body);

		if (hot)
		{
			apply_heal(hot->caster_id, hot->target_id, hot->amount, seconds);
		}

		return;
	}

	// Direct heal: the mirror of 0x4a7f. Field 5 is the heal amount. Field 12 = 1
	// marks a heavy heal, but — like damage's field 19 — field 5 already includes
	// the doubling, so it is summed as-is (halved) with no extra factor.
	if (opcode == HEAL_TAG)
	{
		const auto heal = decodeHeal(body);

		if (heal)
		{
			apply_heal(heal->caster_id, heal->target_id, heal->amount, seconds);
		}

		return;
	}

	if (opcode != DIRECT_TAG)
	{
		return;
	}

	const auto event = decodeDirect(body);

	if (!event)
	{
		return;
	}

	observe_defense_result(*event, seconds);

	// A killing blow (field 7) against a tracked player marks that player's death
	// on the followed target's HP bar. Falling reports the player as both source
	// and target, so this must precede the self-damage filter.
	if (event->killed)
	{
		const auto caster = caster_key(event->target_id);
		// An NPC may have reused the entity ID of a historical player row.
		const bool listed = !npc_entities.contains(event->target_id) && std::any_of(targets.begin(), targets.end(), [&](const auto &target) {
			return is_listed_caster(caster, target.second.casters);
		});

		if (listed || entity_to_char.contains(event->target_id) || player_entities.contains(event->target_id) || event->target_id == login_entity_id)
		{
			stop_caster(event->target_id, seconds);
			record_death(event->target_id);
			return;
		}
	}

	// A destructible world object (e.g. a buff table) drains its own HP as a
	// countdown timer: source and target are the same entity. It is not combat,
	// so it must not enter the target or caster lists.
	if (event->caster_id == event->target_id)
	{
		return;
	}

	if (npc_entities.contains(event->caster_id))
	{
		remember_player(event->target_id);
		return;
	}

	if (entity_to_char.contains(event->target_id) || player_entities.contains(event->target_id))
	{
		return;
	}

	const bool dead = event->killed || (event->has_target_hp && event->target_hp <= 1);

	if (event->damage)
	{
		if (npc_entities.contains(event->target_id))
		{
			remember_player(event->caster_id);
		}

		// Account for the final hit before freezing the target and selecting its successor.
		apply_damage(event->caster_id, event->target_id, event->damage, false, event->has_target_hp && !dead, event->target_hp, seconds);
	}

	if (dead)
	{
		finish_target(event->target_id, seconds);
	}
}

void Decoder::apply_damage(std::uint64_t caster_id, std::uint64_t target_id, std::uint64_t damage, bool periodic, bool has_target_hp, std::uint64_t target_hp, double seconds)
{
	// Compare the first known HP after a pause with the retained result.
	// DoT may arrive before that direct hit, so preserve the check across it.
	if (const auto previous = targets.find(target_id); previous != targets.end())
	{
		auto &target = previous->second;
		if (seconds - target.last_hit_seconds >= STALE_SECONDS)
		{
			target.awaiting_hp = true;
			target.combat_was_idle = target.combat_was_idle || seconds - last_damage_seconds >= STALE_SECONDS;
		}

		if (target.awaiting_hp && has_target_hp)
		{
			// Healing any target cannot erase a concurrent fight elsewhere.
			if (target.combat_was_idle && target.has_hp && target_hp > target.hp)
			{
				reset_combat(seconds);
			} else
			{
				target.awaiting_hp = false;
				target.combat_was_idle = false;
			}
		}
	}

	// any accepted hit extends the same combat window, including hits on adds
	const double gap = seconds - last_damage_seconds;

	if (!started || combat_archived || gap >= COMBAT_CLEAR_SECONDS)
	{
		reset_combat(seconds);
	}

	if (targets.size() >= 256 && !targets.contains(target_id))
	{
		throw std::runtime_error("Слишком много целей в одном бою.");
	}

	if (timing_hits >= MAX_TIMING_HITS)
	{
		throw std::runtime_error("Превышен лимит истории попаданий.");
	}

	const auto [target_entry, first_hit] = targets.try_emplace(target_id);
	auto &target = target_entry->second;

	if (damage > std::numeric_limits<std::uint64_t>::max() - target.damage)
	{
		throw std::runtime_error("Переполнен счётчик урона по цели.");
	}

	const auto key = caster_key(caster_id);

	if (target.casters.size() >= 256 && !target.casters.contains(key))
	{
		throw std::runtime_error("Слишком много участников боя.");
	}

	auto &stat = target.casters[key];
	const auto death = dead_casters.find(key);
	const bool resumed = !periodic && death != dead_casters.end() && death->second;
	const bool inactive = death != dead_casters.end() && !resumed;
	const bool target_alive = !target.has_hp || target.hp > 0 || (has_target_hp && target_hp > 1);
	const bool clock_active = !inactive && target_alive;
	target.timing.push_back({seconds, key, clock_active ? TimingKind::HIT : TimingKind::INACTIVE_HIT, damage});
	++timing_hits;

	// The first hit anchors this target's clock even if another target was active.
	if (!first_hit)
	{
		target.active_seconds += std::min(seconds - target.last_hit_seconds, STALE_SECONDS);
	}

	last_damage_seconds = seconds;
	target.last_hit_seconds = seconds;
	target.damage += damage;

	if (has_target_hp)
	{
		target.has_hp = true;
		// Captured lethal hits report 1 HP even when the death record is absent.
		target.hp = target_hp == 1 ? 0 : target_hp;

		if (target.hp > target.highest_hp)
		{
			target.highest_hp = target.hp;
		}

		// A later hit above the cached cap means that cap is out of date.
		if (const auto max = entity_max_hp.find(target_id); max != entity_max_hp.end() && target.hp > max->second)
		{
			entity_max_hp.erase(max);
		}
	}

	// A death needs revival evidence before a direct hit can resume the row.
	stat.damage += damage;

	if (periodic)
	{
		stat.periodic_damage += damage;
	}

	if (resumed)
	{
		dead_casters.erase(death);
	}

	if (clock_active)
	{
		advance_caster_clock(stat, seconds);
	}

	stat.last_hit = seconds;
	stat.stopped = inactive;

	// hold the current target across interleaved hits to avoid flicker
	if (current_target_id != target_id)
	{
		const auto current = targets.find(current_target_id);
		const bool held = current != targets.end() && (!current->second.has_hp || current->second.hp > 0) && seconds - current->second.last_hit_seconds < TARGET_HOLD_SECONDS;
		const bool alive = !target.has_hp || target.hp > 0;

		if (!held && alive)
		{
			current_target_id = target_id;
		}
	}
}

void Decoder::apply_heal(std::uint64_t caster_id, std::uint64_t target_id, std::uint64_t amount, double seconds)
{
	// Self-heals (lifesteal, potions, self-cast effects) are not counted: the
	// meter tracks healing dealt to other players only. Healing also only
	// accumulates inside an active combat; a heal before the first hit is
	// irrelevant and the next combat reset clears any such noise anyway.
	if (!started || seconds - last_damage_seconds >= COMBAT_CLEAR_SECONDS || amount == 0 || caster_id == target_id)
	{
		return;
	}

	const auto key = caster_key(caster_id);

	// Healing can arrive before a caster's first hit, outside the damage-row limits.
	if (caster_healing.size() >= MAX_HEALING_CASTERS && !caster_healing.contains(key))
	{
		throw std::runtime_error("Слишком много источников лечения.");
	}

	auto [entry, inserted] = caster_healing.try_emplace(key, amount);

	if (!inserted)
	{
		if (entry->second > std::numeric_limits<std::uint64_t>::max() - amount)
		{
			throw std::runtime_error("Переполнен счётчик лечения игрока.");
		}

		entry->second += amount;
	}
	if (!combat_archived) record_history_event({seconds, key, 0, amount});
}

void Decoder::record_history_event(HistoryEvent event)
{
	if (!timeline_complete) return;
	if (extra_history_events.size() >= MAX_TIMING_HITS)
	{
		// Preserve totals instead of publishing a silently truncated graph.
		timeline_complete = false;
		extra_history_events.clear();
		return;
	}
	extra_history_events.push_back(event);
}

std::optional<Decoder::PartyMember> Decoder::profile_identity(const std::vector<ProtoField> &fields)
{
	const auto *character = findField(fields, 1);
	const auto *name = findField(fields, 2);
	if (!character || character->wire != 0 || !character->varint || !name || name->wire != 2 || !plausibleName(name->bytes))
	{
		return std::nullopt;
	}

	// Entity ID is optional: never infer a binding from ID ranges or timing.
	const auto *entity = findField(fields, 19);
	return PartyMember{character->varint, std::string(name->bytes.begin(), name->bytes.end()), entity && entity->wire == 0 ? entity->varint : 0,
		{read_weapon(fields, WEAPON_FIRST_FIELD), read_weapon(fields, WEAPON_SECOND_FIELD)}};
}

void Decoder::observe_party_list(std::span<const std::uint8_t> body, double seconds)
{
	std::vector<ProtoField> packet, list, wrapper, fields;
	if (!parseProtobuf(body, packet)) return;
	const auto *root = findField(packet, 1);
	if (!root || root->wire != 2 || !parseProtobuf(root->bytes, list)) return;

	// Validate the full repeated path before updating names or emitting a snapshot.
	// No explicit empty/disband packet shape has been verified.
	std::map<std::uint64_t, PartyMember> parsed;
	std::set<std::uint64_t> entity_ids;
	for (const auto &row : list)
	{
		if (row.number != 5) continue;
		wrapper.clear();
		if (row.wire != 2 || !parseProtobuf(row.bytes, wrapper)) return;
		fields.clear();
		const auto *profile = findField(wrapper, 1);
		if (!profile || profile->wire != 2 || !parseProtobuf(profile->bytes, fields)) return;
		auto member = profile_identity(fields);
		if (!member || parsed.size() >= MAX_PARTY_MEMBERS || parsed.contains(member->char_id)) return;
		if (member->entity_id && !entity_ids.insert(member->entity_id).second) return;
		const auto id = member->char_id;
		parsed.try_emplace(id, std::move(*member));
	}
	if (parsed.empty()) return;

	std::vector<PartyMember> roster;
	roster.reserve(parsed.size());
	for (auto &[id, member] : parsed)
	{
		remember_profile(member, seconds);
		roster.push_back(std::move(member));
	}
	const auto *group = findField(list, 1);
	const auto key = group && group->wire == 0 ? group->varint : 0;
	publish_party(key, std::move(roster), seconds);
}

void Decoder::observe_party_member_event(std::span<const std::uint8_t> body, double seconds)
{
	if (!latest_party_key || latest_party.empty()) return;
	std::vector<ProtoField> packet, update, row, fields;
	if (!parseProtobuf(body, packet)) return;
	const auto *root = findField(packet, 1);
	if (!root || root->wire != 2 || !parseProtobuf(root->bytes, update)) return;
	const auto *group = findField(update, 1);
	const auto *operation = findField(update, 3);
	const auto *member = findField(update, 2);
	// In the captured party change, each operation 4 was a member of the
	// next full list for this exact group. Other operations (notably 6 in
	// raid traffic) do not establish an addition or removal.
	if (!group || group->wire != 0 || group->varint != latest_party_key ||
		!operation || operation->wire != 0 || operation->varint != 4 ||
		!member || member->wire != 2 || !parseProtobuf(member->bytes, row)) return;
	const auto *profile = findField(row, 1);
	if (!profile || profile->wire != 2 || !parseProtobuf(profile->bytes, fields)) return;
	auto added = profile_identity(fields);
	if (!added || latest_party.size() >= MAX_PARTY_MEMBERS) return;
	const auto pos = std::lower_bound(latest_party.begin(), latest_party.end(), added->char_id,
		[](const PartyMember &entry, std::uint64_t id) { return entry.char_id < id; });
	if ((pos != latest_party.end() && pos->char_id == added->char_id) ||
		(added->entity_id && std::any_of(latest_party.begin(), latest_party.end(), [&](const PartyMember &entry) {
			return entry.entity_id == added->entity_id;
		}))) return;
	auto roster = latest_party;
	roster.insert(roster.begin() + (pos - latest_party.begin()), *added);
	remember_profile(*added, seconds);
	publish_party(latest_party_key, std::move(roster), seconds);
}

void Decoder::publish_party(std::uint64_t key, std::vector<PartyMember> roster, double seconds)
{
	if (key != latest_party_key || roster != latest_party)
	{
		if (pending_party_snapshots.size() >= MAX_PENDING_PARTY_SNAPSHOTS)
		{
			throw std::runtime_error("Превышен лимит необработанных снимков группы.");
		}
		pending_party_snapshots.push_back({seconds, roster, key});
		latest_party = std::move(roster);
		latest_party_key = key;
	}
}

void Decoder::observe_raid_list(std::span<const std::uint8_t> body, double seconds)
{
	std::vector<ProtoField> packet, raid, subgroup, row, fields;
	if (!parseProtobuf(body, packet)) return;
	const auto *root = findField(packet, 4);
	if (!root || root->wire != 2 || !parseProtobuf(root->bytes, raid)) return;
	const auto *key = findField(raid, 1);
	if (!key || key->wire != 0 || !key->varint) return;

	std::set<std::uint32_t> slots;
	std::set<std::uint64_t> subgroup_keys;
	std::set<std::uint64_t> characters;
	std::vector<RaidMember> roster;
	for (const auto &group : raid)
	{
		if (group.number != 2) continue;
		subgroup.clear();
		if (group.wire != 2 || !parseProtobuf(group.bytes, subgroup)) return;
		// Captured slots 1..8 use ZigZag-encoded zero-based indices: the
		// default field is omitted for slot 1, then 2, 4, ..., 14.
		const auto *index = findField(subgroup, 2);
		if (index && (index->wire != 0 || (index->varint & 1) || index->varint / 2 >= MAX_RAID_SUBGROUPS)) return;
		const auto slot = static_cast<std::uint32_t>(index ? index->varint / 2 + 1 : 1);
		if (!slots.insert(slot).second) return;
		if (const auto *group_key = findField(subgroup, 1); group_key &&
			(group_key->wire != 0 || !group_key->varint || !subgroup_keys.insert(group_key->varint).second)) return;
		std::size_t member_count = 0;
		for (const auto &entry : subgroup)
		{
			if (entry.number != 3) continue;
			row.clear();
			fields.clear();
			if (entry.wire != 2 || ++member_count > MAX_RAID_SUBGROUP_MEMBERS || !parseProtobuf(entry.bytes, row)) return;
			const auto *profile = findField(row, 1);
			if (!profile || profile->wire != 2 || !parseProtobuf(profile->bytes, fields)) return;
			auto member = profile_identity(fields);
			if (!member || !characters.insert(member->char_id).second) return;
			roster.push_back({std::move(*member), slot});
		}
	}
	// Empty subgroups are valid. No empty/disband raid format is verified.
	if (roster.empty()) return;
	publish_raid(key->varint, std::move(roster), seconds);
}

void Decoder::publish_raid(std::uint64_t key, std::vector<RaidMember> roster, double seconds)
{
	std::sort(roster.begin(), roster.end(), [](const RaidMember &a, const RaidMember &b) {
		return a.subgroup != b.subgroup ? a.subgroup < b.subgroup : a.player.char_id < b.player.char_id;
	});
	if (key == latest_raid_key && roster == latest_raid) return;
	if (pending_raid_snapshots.size() >= MAX_PENDING_RAID_SNAPSHOTS)
		throw std::runtime_error("Превышен лимит необработанных снимков рейда.");
	// Only the authoritative local party/profile streams set live combat entity
	// bindings; an off-screen raid member can be in a different instance.
	pending_raid_snapshots.push_back({seconds, roster, key});
	latest_raid = std::move(roster);
	latest_raid_key = key;
}

void Decoder::observe_guild_list(std::span<const std::uint8_t> body, double seconds)
{
	std::vector<ProtoField> packet, fields, profile, counters, timestamp;
	if (!parseProtobuf(body, packet)) return;

	std::map<std::uint64_t, GuildMember> parsed;
	for (const auto &row : packet)
	{
		if (row.number != 2) continue;
		fields.clear();
		profile.clear();
		counters.clear();
		timestamp.clear();
		if (row.wire != 2 || !parseProtobuf(row.bytes, fields) || parsed.size() >= MAX_GUILD_MEMBERS) return;
		const auto *identity = findField(fields, 1);
		const auto *scores = findField(fields, 2);
		const auto *time = findField(fields, 6);
		if (!identity || identity->wire != 2 || !parseProtobuf(identity->bytes, profile) ||
			!time || time->wire != 2 || !parseProtobuf(time->bytes, timestamp)) return;
		if (scores && (scores->wire != 2 || !parseProtobuf(scores->bytes, counters))) return;

		const auto *id = findField(profile, 1);
		const auto *name = findField(profile, 2);
		const auto *online = findField(profile, 6);
		const auto *activity = findField(profile, 10);
		const auto *contribution = findField(counters, 1);
		const auto *epoch = findField(timestamp, 1);
		const auto *nanos = findField(timestamp, 2);
		if (!id || id->wire != 0 || !id->varint || !name || name->wire != 2 || !plausibleName(name->bytes) ||
			(online && online->wire != 0) || (activity && activity->wire != 0) || (contribution && contribution->wire != 0) ||
			!epoch || epoch->wire != 0 || (nanos && (nanos->wire != 0 || nanos->varint >= 1'000'000'000))) return;

		const auto fractional_ms = nanos ? nanos->varint / 1'000'000 : 0;
		constexpr auto max_integer = static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)());
		// Use the last representable millisecond in a four-digit calendar year.
		constexpr std::uint64_t max_unix_ms = 253'402'300'799'999; // 9999-12-31T23:59:59.999Z
		if ((contribution && contribution->varint > max_integer) || (activity && activity->varint > max_integer) ||
			epoch->varint > (max_unix_ms - fractional_ms) / 1000) return;
		if (!parsed.try_emplace(id->varint, GuildMember{id->varint, std::string(name->bytes.begin(), name->bytes.end()),
			contribution ? contribution->varint : 0, activity ? activity->varint : 0, online && online->varint != 0,
			static_cast<std::int64_t>(epoch->varint * 1000 + fractional_ms),
			{read_weapon(fields, GUILD_WEAPON_FIRST_FIELD), read_weapon(fields, GUILD_WEAPON_SECOND_FIELD)}}).second) return;
	}

	// Do not treat a packet without any verified rows as a disband event.
	if (parsed.empty()) return;
	std::vector<GuildMember> roster;
	roster.reserve(parsed.size());
	for (auto &[id, member] : parsed) roster.push_back(std::move(member));
	if (roster == latest_guild) return;
	if (pending_guild_snapshots.size() >= MAX_PENDING_GUILD_SNAPSHOTS)
		throw std::runtime_error("Превышен лимит необработанных снимков гильдии.");
	pending_guild_snapshots.push_back({seconds, roster});
	latest_guild = std::move(roster);
}

void Decoder::remember_profile(std::span<const std::uint8_t> body, double seconds)
{
	std::vector<ProtoField> fields;
	if (!parseProtobuf(body, fields)) return;
	if (const auto member = profile_identity(fields)) remember_profile(*member, seconds);
}

void Decoder::remember_profile(const PartyMember &member, double seconds)
{
	remember_name(member.char_id, member.name);
	if (member.entity_id) remember_entity(member.entity_id, member.char_id, seconds);

	// Name-only profiles must preserve the previously resolved role.
	if (member.weapons.first || member.weapons.second)
	{
		char_to_weapons[member.char_id] = member.weapons;
	}
}

void Decoder::remember_entity_name(std::span<const std::uint8_t> body, double seconds)
{
	const auto entity = decodeEntityName(body);

	if (!entity)
	{
		return;
	}

	if (entity_to_name.size() >= 4096 && !entity_to_name.contains(entity->entity_id))
	{
		throw std::runtime_error("Превышен лимит справочника имён.");
	}

	remember_npc(entity->entity_id, seconds);
	entity_to_name[entity->entity_id] = entity->name;
}

void Decoder::remember_npc(std::uint64_t entity_id, double seconds)
{
	if (npc_entities.contains(entity_id))
	{
		return;
	}

	if (npc_entities.size() >= MAX_NPC_ENTITIES)
	{
		throw std::runtime_error("Превышен лимит справочника NPC.");
	}

	npc_entities.insert(entity_id);
	std::erase_if(extra_history_events, [&](const auto &event) { return event.player == CasterKey{entity_id, 0}; });
	player_entities.erase(entity_id);
	dead_casters.erase(CasterKey{entity_id, 0});
	caster_defenses.erase(CasterKey{entity_id, 0});

	if (const auto owner = entity_to_char.find(entity_id); owner != entity_to_char.end())
	{
		char_to_entity.erase(owner->second);
		entity_to_char.erase(owner);
	}

	// Only unresolved rows can be reclassified. A named player's old row may
	// share an ID with this newly spawned NPC and must retain its contribution.
	for (auto target = targets.begin(); target != targets.end();)
	{
		auto &value = target->second;
		std::erase_if(value.deaths, [&](const auto &mark) {
			return mark.caster == CasterKey{entity_id, 0};
		});

		for (auto &[key, stat] : value.casters)
		{
			if (key.entity_id == entity_id)
			{
				if (key.char_id)
				{
					record_clock_stop(target->first, key, seconds);
				}

				stat.stopped = true;
			}
		}

		const auto caster = value.casters.find(CasterKey{entity_id, 0});

		if (caster != value.casters.end())
		{
			value.damage -= caster->second.damage;
			value.casters.erase(caster);
			timing_hits -= static_cast<std::size_t>(std::count_if(value.timing.begin(), value.timing.end(), [&](const auto &event) {
				return event.caster == CasterKey{entity_id, 0} && event.kind != TimingKind::STOP;
			}));
			std::erase_if(value.timing, [&](const auto &event) {
				return event.caster == CasterKey{entity_id, 0};
			});
			// Repeated reclassification must not retain each target's peak allocation.
			std::vector<TimingEvent>(value.timing).swap(value.timing);

			if (!value.casters.empty())
			{
				value.active_seconds = 0.0;
				bool first_hit = true;

				for (const auto &hit : value.timing)
				{
					if (hit.kind == TimingKind::STOP)
					{
						continue;
					}

					if (!first_hit)
					{
						value.active_seconds += std::min(hit.seconds - value.last_hit_seconds, STALE_SECONDS);
					}

					value.last_hit_seconds = hit.seconds;
					first_hit = false;
				}
			}
		}

		if (value.casters.empty())
		{
			target = targets.erase(target);
		} else
		{
			++target;
		}
	}

	refresh_combat();
}

void Decoder::remember_visible(std::span<const std::uint8_t> body, double seconds)
{
	auto visible = decodeVisible(body);

	if (!visible)
	{
		return;
	}

	remember_name(visible->char_id, std::move(visible->name));
	remember_entity(visible->entity_id, visible->char_id, seconds);
}

void Decoder::finish_target(std::uint64_t entity_id, double seconds)
{
	const auto dead = targets.find(entity_id);

	if (dead == targets.end() || (dead->second.has_hp && dead->second.hp == 0))
	{
		return;
	}

	for (const auto &[key, caster] : dead->second.casters)
	{
		record_clock_stop(entity_id, key, seconds);
	}

	dead->second.has_hp = true;
	dead->second.hp = 0;
	dead->second.cast_end = 0.0;
	dead->second.q_attack = false;
	dead->second.q_casts.clear();

	// A previous hit cannot prove another target is still being attacked.
	// Keep this result until apply_damage observes the next live target's hit.
	if (pinned_target == entity_id)
	{
		current_target_id = entity_id;
		pinned_target = 0;
	}
}

void Decoder::stop_caster(std::uint64_t entity_id, double seconds)
{
	// A caster's death is target-independent: mark them stopped in every target
	// they contributed to, so the row greys out whichever target is followed.
	for (auto &[target, stat] : targets)
	{
		for (auto &[key, caster] : stat.casters)
		{
			if (key.entity_id == entity_id)
			{
				record_clock_stop(target, key, seconds);
				caster.stopped = true;
			}
		}
	}
}

void Decoder::stop_all_casters(double seconds)
{
	caster_defenses.clear();

	for (auto &[target, stat] : targets)
	{
		stat.q_attack = false;
		stat.cast_end = 0.0;
		stat.q_casts.clear();

		for (auto &[key, caster] : stat.casters)
		{
			record_clock_stop(target, key, seconds);
			caster.stopped = true;
		}
	}
}

bool Decoder::is_listed_caster(const CasterKey &caster, const std::map<CasterKey, CasterStat> &damage_casters) const
{
	return damage_casters.contains(caster) || (caster_healing.contains(caster) && (caster.char_id || !npc_entities.contains(caster.entity_id)));
}

void Decoder::record_death(std::uint64_t entity_id)
{
	// Each target whose roster includes this player stores its own HP at death time.
	// A death can be announced twice (0x6f52 plus a 0x4a7f killing blow), so keep
	// one marker per player identity per target.
	const auto caster = caster_key(entity_id);

	for (auto &[target_id, target] : targets)
	{
		if (!is_listed_caster(caster, target.casters))
		{
			continue;
		}

		dead_casters[caster] = false;

		if (!target.has_hp)
		{
			continue;
		}

		const bool exists = std::any_of(target.deaths.begin(), target.deaths.end(), [&](const auto &mark) {
			return mark.caster == caster;
		});

		if (!exists)
		{
			target.deaths.push_back({caster, target.hp});
		}
	}
}

void Decoder::record_clock_stop(std::uint64_t target_id, const CasterKey &key, double seconds)
{
	auto &target = targets.at(target_id);
	auto &caster = target.casters.at(key);

	if (!caster.clock_running)
	{
		return;
	}

	// Keep late-merge stop boundaries. At most one STOP follows each clock-starting hit,
	// so stops remain bounded without consuming the accepted-hit budget.
	target.timing.push_back({seconds, key, TimingKind::STOP});
	stop_caster_clock(caster, seconds);
}

void Decoder::rebuild_caster_clock(std::uint64_t target_id, const CasterKey &key)
{
	auto &target = targets.at(target_id);
	auto &caster = target.casters.at(key);
	CasterStat clock;

	for (const auto &event : target.timing)
	{
		if (event.caster != key)
		{
			continue;
		}

		if (event.kind == TimingKind::HIT)
		{
			advance_caster_clock(clock, event.seconds);
		} else if (event.kind == TimingKind::STOP)
		{
			stop_caster_clock(clock, event.seconds);
		}
	}

	caster.active_seconds = clock.active_seconds;
	caster.clock_last_hit = clock.clock_last_hit;
	caster.clock_running = clock.clock_running;
}

bool Decoder::is_combat_caster(const CasterKey &caster) const
{
	return !npc_entities.contains(caster.entity_id) && std::any_of(targets.begin(), targets.end(), [&](const auto &target) {
		return is_listed_caster(caster, target.second.casters);
	});
}

void Decoder::observe_defense_cast(const CastEvent &cast, double seconds)
{
	const auto key = caster_key(cast.caster_id);
	const auto previous = caster_defenses.find(key);

	if (!cast.defense || !cast.cast_id || !cast.total_ms || !is_combat_caster(key))
	{
		return;
	}

	if (previous != caster_defenses.end() && previous->second.cast_id == cast.cast_id)
	{
		return;
	}

	if (previous == caster_defenses.end() && caster_defenses.size() >= MAX_DEFENSE_CASTERS)
	{
		return;
	}

	// This is the announced ability window, not a claim about key-hold duration.
	const double duration = static_cast<double>(cast.total_ms) / 2000.0;
	caster_defenses[key] = {DefensePhase::ACTIVE, cast.cast_id, cast.skill_id, 0, 0, seconds, seconds + duration};
}

void Decoder::observe_defense_result(const DamageEvent &event, double seconds)
{
	const auto key = caster_key(event.target_id);

	if (event.caster_id == event.target_id || !is_combat_caster(key))
	{
		return;
	}

	// Resolve by the attack's identity, never by "Q is currently visible".
	const auto target = targets.find(event.caster_id);

	if (target == targets.end())
	{
		return;
	}

	const auto q_cast = target->second.q_casts.find(event.cast_id);

	if (q_cast == target->second.q_casts.end() || (event.skill_id && q_cast->second.skill_id && event.skill_id != q_cast->second.skill_id))
	{
		return;
	}

	const auto previous = caster_defenses.find(key);
	const bool linked = event.defense_cast_id && isDefenseSkill(event.defense_skill_id);

	// A delayed result from an older guard must not replace a new button press.
	if (linked && previous != caster_defenses.end() && previous->second.cast_id && previous->second.cast_id != event.defense_cast_id && seconds < previous->second.until)
	{
		return;
	}

	if (linked && previous != caster_defenses.end() && previous->second.cast_id == event.defense_cast_id && previous->second.skill_id && previous->second.skill_id != event.defense_skill_id)
	{
		return;
	}

	// A shield can absorb a landed Q completely without making it a successful defense.
	const bool damaging_hit = event.damage > 0 || (event.has_passed_damage && event.passed_damage > 0);
	const bool zero = event.has_damage && !damaging_hit;
	DefensePhase phase;

	if (zero && event.has_hit_result && (event.hit_result == 14 || event.hit_result == 13))
	{
		phase = event.hit_result == 14 ? DefensePhase::PERFECT : DefensePhase::DEFENCE;
	} else
	{
		if (!damaging_hit)
		{
			// Outcome 12 is deliberately not interpreted as success or failure.
			return;
		}

		phase = DefensePhase::BROKEN;
	}

	const std::uint64_t guard_id = linked ? event.defense_cast_id : 0;

	if (previous != caster_defenses.end())
	{
		const auto &old = previous->second;
		const bool same_hit = old.attacker_id == event.caster_id && old.attack_cast_id == event.cast_id;

		// Multiple hit components must not restart or downgrade the same flash.
		if (same_hit && old.phase != DefensePhase::ACTIVE && old.phase >= phase)
		{
			return;
		}
	} else if (caster_defenses.size() >= MAX_DEFENSE_CASTERS)
	{
		return;
	}

	caster_defenses[key] = {phase, guard_id, linked ? event.defense_skill_id : 0, event.caster_id, event.cast_id, seconds, seconds + DEFENSE_RESULT_SECONDS};

	if (phase != DefensePhase::BROKEN) return;
	auto &failures = q_cast->second.failures;
	// Once known, use the stable character instead of a reusable entity ID.
	const CasterKey identity = key.char_id ? CasterKey{0, key.char_id} : key;
	if (failures.contains(identity)) return;
	if (failures.size() >= MAX_DEFENSE_CASTERS || pending_q_failures.size() + combat_q_failures.size() >= MAX_PENDING_Q_FAILURES)
	{
		throw std::runtime_error("Превышен лимит результатов Q.");
	}
	const auto nickname = char_to_name.find(key.char_id);
	const auto equipment = char_to_weapons.find(key.char_id);
	const bool with_combat = started && !combat_archived && seconds - last_damage_seconds < COMBAT_CLEAR_SECONDS;
	auto &journal = with_combat ? combat_q_failures : pending_q_failures;
	journal.push_back({seconds, key, nickname != char_to_name.end() ? nickname->second : std::string{},
		event.skill_id ? event.skill_id : q_cast->second.skill_id, event.caster_id, event.cast_id,
		equipment != char_to_weapons.end() ? equipment->second : WeaponPair{}});
	failures.insert(identity);
}

void Decoder::clear()
{
	release_combat_q_failures();
	// keep the name directory so a reset does not require a fresh roster
	started = false;
	last_damage_seconds = 0.0;
	targets.clear();
	timing_hits = 0;
	current_target_id = 0;
	caster_healing.clear();
	extra_history_events.clear();
	timeline_complete = true;
	dead_casters.clear();
	caster_defenses.clear();
	pinned_target = 0;
}

std::uint64_t Decoder::shown_target() const
{
	// A manual pin holds until it is cleared (reset / new combat) or its target
	// leaves the roster. It never auto-releases while another target is being
	// hit, so a stale target stays browsable with a greyed row.
	if (targets.contains(pinned_target))
	{
		return pinned_target;
	}

	return current_target_id;
}

void Decoder::cycle_target()
{
	if (targets.empty())
	{
		pinned_target = 0;
		return;
	}

	// Anchor on the currently displayed target, then move to the next one in
	// ascending entity-id order (the roster's map order), wrapping at the end.
	const std::uint64_t anchor = pinned_target && targets.contains(pinned_target) ? pinned_target : current_target_id;
	auto next = targets.find(anchor);

	if (next == targets.end())
	{
		next = targets.begin();
	} else
	{
		++next;

		if (next == targets.end())
		{
			next = targets.begin();
		}
	}

	pinned_target = next->first;
}

CombatSummary CombatSummary::damageView(bool include_periodic_damage) const
{
	CombatSummary result = *this;

	if (!include_periodic_damage)
	{
		for (auto &[key, stat] : result.casters)
		{
			result.total_damage -= stat.periodic_damage;
			stat.damage -= stat.periodic_damage;
			stat.periodic_damage = 0;
			stat.dps = static_cast<double>(stat.damage) / std::max(1.0, stat.active_seconds);
		}
	}

	return result;
}

CombatSummary Decoder::summary(double seconds, bool receiving) const
{
	CombatSummary result;
	result.target_count = targets.size();

	const auto shown_id = shown_target();
	const auto current = targets.find(shown_id);

	if (current != targets.end())
	{
		const auto &stat = current->second;
		result.target_id = shown_id;
		result.target_hp = stat.hp;
		result.has_target_hp = stat.has_hp;
		result.target_max_hp = stat.highest_hp;
		result.elapsed = stat.active_seconds;

		if (!stat.has_hp || stat.hp > 0)
		{
			result.elapsed += std::min(seconds - stat.last_hit_seconds, STALE_SECONDS);
		}

		if (const auto max = entity_max_hp.find(shown_id); max != entity_max_hp.end() && stat.hp <= max->second)
		{
			result.target_max_hp = max->second;
			result.target_max_hp_exact = true;
		}

		result.target_name = entity_to_name.contains(shown_id) ? entity_to_name.at(shown_id) : std::string{};

		// Share denominator is the damage dealt to this target, not the whole
		// combat across every target.
		result.total_damage = stat.damage;
		result.death_marks = stat.deaths;

		// The remaining ability time stays internal; no impact timing is inferred.
		const bool active_cast = stat.cast_end > 0.0 ? seconds < stat.cast_end : seconds - last_damage_seconds < COMBAT_CLEAR_SECONDS;

		if (receiving && stat.q_attack && active_cast)
		{
			result.target_q_attack = true;

			if (stat.cast_end)
			{
				result.target_cast_remaining = stat.cast_end - seconds;
			}
		}
	}

	if (!started)
	{
		return result;
	}

	const double quiet = seconds - last_damage_seconds;
	result.started = true;

	if (receiving && quiet >= STALE_SECONDS && quiet < COMBAT_CLEAR_SECONDS)
	{
		result.reset_countdown = static_cast<int>(std::ceil(COMBAT_CLEAR_SECONDS - quiet));
	}

	if (current != targets.end())
	{
		result.casters = current->second.casters;

		// Healing belongs to the whole combat, including players who never hit this target.
		for (const auto &[key, healing] : caster_healing)
		{
			// Keep historical player identities even if an NPC later reuses their entity ID.
			if (!key.char_id && npc_entities.contains(key.entity_id))
			{
				continue;
			}

			result.casters[key].healing = healing;
		}

		for (auto &[key, view] : result.casters)
		{
			if (const auto name = char_to_name.find(key.char_id); name != char_to_name.end())
			{
				result.caster_names.emplace(key, name->second);
			}

			if (const auto defense = caster_defenses.find(key); receiving && defense != caster_defenses.end() && seconds < defense->second.until)
			{
				result.caster_defenses.emplace(key, DefenseIndicator{defense->second.phase, std::max(0.0, seconds - defense->second.started), defense->second.until - seconds});
			}

			const auto weapons = char_to_weapons.find(key.char_id);
			result.caster_weapons.emplace(key, weapons == char_to_weapons.end() ? WeaponPair{} : weapons->second);

			// Each player's clock includes their own first five idle seconds, then freezes.
			// The target header/retention clocks are independent of this denominator.
			view.active_seconds = caster_seconds(view, seconds);
			view.dps = static_cast<double>(view.damage) / std::max(1.0, view.active_seconds);

			// A death/zone-leave stop greys the row right away; the time-based
			// window remains the fallback for a caster that simply stops hitting.
			view.stopped = view.stopped || dead_casters.contains(key);
			view.stale = !receiving || view.stopped || view.damage == 0 || seconds - view.last_hit >= STALE_SECONDS;

			// Healing-share denominator: the sum of every listed caster's healing.
			// Saturating guard only matters if every row somehow hit uint64 max.
			if (view.healing > std::numeric_limits<std::uint64_t>::max() - result.total_healing)
			{
				result.total_healing = std::numeric_limits<std::uint64_t>::max();
			} else
			{
				result.total_healing += view.healing;
			}
		}
	}

	return result;
}

}
