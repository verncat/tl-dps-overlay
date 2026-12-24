#include "decode.h"

#include <cstdio>
#include <initializer_list>
#include <stdexcept>

namespace
{
using Bytes = std::vector<std::uint8_t>;

void require(bool condition, const char *reason)
{
	if (!condition)
	{
		std::fprintf(stderr, "%s\n", reason);
		throw std::runtime_error(reason);
	}
}

void varint(Bytes &bytes, std::uint64_t value)
{
	while (value > 0x7f)
	{
		bytes.push_back(static_cast<std::uint8_t>((value & 0x7f) | 0x80));
		value >>= 7;
	}
	bytes.push_back(static_cast<std::uint8_t>(value));
}

void scalar(Bytes &bytes, unsigned field, std::uint64_t value)
{
	varint(bytes, field << 3);
	varint(bytes, value);
}

void nested(Bytes &bytes, unsigned field, const Bytes &value)
{
	varint(bytes, (field << 3) | 2);
	varint(bytes, value.size());
	bytes.insert(bytes.end(), value.begin(), value.end());
}

Bytes roster(std::initializer_list<dps::Decoder::PartyMember> players, std::uint64_t group = 123)
{
	Bytes list;
	scalar(list, 1, group);
	for (const auto &player : players)
	{
		Bytes profile, wrapper;
		scalar(profile, 1, player.char_id);
		nested(profile, 2, Bytes(player.name.begin(), player.name.end()));
		if (player.weapons.first) scalar(profile, 6, 2u * player.weapons.first);
		if (player.weapons.second) scalar(profile, 7, 2u * player.weapons.second);
		if (player.entity_id) scalar(profile, 19, player.entity_id);
		nested(wrapper, 1, profile);
		scalar(wrapper, 11, 1);
		nested(list, 5, wrapper);
	}
	Bytes packet;
	nested(packet, 1, list);
	return packet;
}

Bytes member_event(std::uint64_t group, std::uint64_t action, const dps::Decoder::PartyMember &member)
{
	Bytes packet, update, row, profile;
	scalar(profile, 1, member.char_id);
	nested(profile, 2, Bytes(member.name.begin(), member.name.end()));
	if (member.entity_id) scalar(profile, 19, member.entity_id);
	nested(row, 1, profile);
	scalar(row, 11, 4);
	scalar(row, 12, 2);
	scalar(update, 1, group);
	nested(update, 2, row);
	scalar(update, 3, action);
	nested(packet, 1, update);
	return packet;
}

Bytes guild_roster(std::initializer_list<dps::Decoder::GuildMember> members, bool bad_time = false)
{
	Bytes packet;
	scalar(packet, 1, 7700); // unrelated envelope value
	for (const auto &member : members)
	{
		Bytes row, profile, counters, timestamp;
		scalar(profile, 1, member.char_id);
		nested(profile, 2, Bytes(member.name.begin(), member.name.end()));
		if (member.online) scalar(profile, 6, 9); // presence value is not a Boolean 1
		if (member.activity_points) scalar(profile, 10, member.activity_points);
		if (member.contribution) scalar(counters, 1, member.contribution);
		scalar(timestamp, 1, static_cast<std::uint64_t>(member.last_activity_ms / 1000));
		if (bad_time) scalar(timestamp, 2, 1'000'000'000);
		else if (const auto ms = member.last_activity_ms % 1000) scalar(timestamp, 2, static_cast<std::uint64_t>(ms) * 1'000'000 + 900'000);
		nested(row, 1, profile);
		nested(row, 2, counters);
		nested(row, 6, timestamp);
		if (member.weapons.first) scalar(row, 7, 2u * member.weapons.first);
		if (member.weapons.second) scalar(row, 8, 2u * member.weapons.second);
		nested(packet, 2, row);
	}
	return packet;
}

Bytes raid_roster(std::initializer_list<std::pair<unsigned, std::vector<dps::Decoder::PartyMember>>> groups)
{
	Bytes raid, packet;
	scalar(raid, 1, 200);
	for (const auto &[slot, members] : groups)
	{
		Bytes group;
		scalar(group, 1, 200 + slot);
		if (slot != 1) scalar(group, 2, 2 * (slot - 1));
		for (const auto &member : members)
		{
			Bytes profile, wrapper;
			scalar(profile, 1, member.char_id);
			nested(profile, 2, Bytes(member.name.begin(), member.name.end()));
			if (member.entity_id) scalar(profile, 19, member.entity_id);
			nested(wrapper, 1, profile);
			nested(group, 3, wrapper);
		}
		nested(raid, 2, group);
	}
	nested(packet, 4, raid);
	return packet;
}

Bytes raid_member_event(std::uint64_t raid, std::uint64_t destination, unsigned action, const dps::Decoder::PartyMember &member)
{
	Bytes packet, row, profile;
	scalar(profile, 1, member.char_id);
	nested(profile, 2, Bytes(member.name.begin(), member.name.end()));
	if (member.entity_id) scalar(profile, 19, member.entity_id);
	nested(row, 1, profile);
	scalar(packet, 1, raid);
	nested(packet, 2, row);
	scalar(packet, 3, destination);
	scalar(packet, 4, action);
	return packet;
}

Bytes hit(std::uint64_t caster, std::uint64_t target, std::uint64_t cast, std::uint64_t skill, bool damaging, int result = 0)
{
	Bytes bytes;
	scalar(bytes, 2, target);
	scalar(bytes, 3, caster);
	if (cast) scalar(bytes, 4, cast);
	nested(bytes, 5, damaging ? Bytes{8, 100} : Bytes{});
	if (result) scalar(bytes, 6, result);
	if (skill) scalar(bytes, 15, skill);
	return bytes;
}

Bytes q_cast(std::uint64_t id)
{
	Bytes bytes;
	scalar(bytes, 1, 32);
	scalar(bytes, 2, id);
	scalar(bytes, 4, 400);
	scalar(bytes, 18, 1);
	return bytes;
}
}

int main()
{
	dps::Decoder decoder;
	const dps::Decoder::GuildMember guild_first{601, "SampleA", 360, 42, true, 1'800'000'000'125, {2, 3}},
		guild_second{602, "SampleB", 0, 0, false, 1'799'978'400'000};
	decoder.onMessage(dps::GUILD_LIST_TAG, guild_roster({guild_second, guild_first}), 0.1);
	decoder.onMessage(dps::GUILD_LIST_TAG, guild_roster({guild_first, guild_second}), 0.2);
	decoder.onMessage(dps::GUILD_LIST_TAG, guild_roster({guild_first, guild_first}), 0.3);
	decoder.onMessage(dps::GUILD_LIST_TAG, guild_roster({guild_first}, true), 0.4);
	decoder.onMessage(dps::GUILD_LIST_TAG, guild_roster({{603, "SampleC", 1ull << 63, 1, false, guild_first.last_activity_ms}}), 0.5);
	decoder.onMessage(dps::GUILD_LIST_TAG, guild_roster({{603, "SampleC", 1, 1, false, 253'402'300'800'000}}), 0.6);
	decoder.clear();
	const auto guild_initial = decoder.takeGuildSnapshots();
	require(guild_initial.size() == 1 && guild_initial[0].seconds == 0.1 && guild_initial[0].members == std::vector{guild_first, guild_second},
		"Guild snapshot had incorrect fields, row ordering, or validation");
	decoder.onMessage(dps::GUILD_LIST_TAG, guild_roster({guild_first, guild_second}), 0.7);
	require(decoder.takeGuildSnapshots().empty() && decoder.takePartySnapshots().empty() && !decoder.hasCombat(),
		"Guild deduplication baseline reset or contaminated another journal");
	auto guild_updated = guild_first;
	++guild_updated.activity_points;
	decoder.onMessage(dps::GUILD_LIST_TAG, guild_roster({guild_second, guild_updated}), 0.8);
	const auto guild_changed = decoder.takeGuildSnapshots();
	require(guild_changed.size() == 1 && guild_changed[0].seconds == 0.8 && guild_changed[0].members == std::vector{guild_updated, guild_second},
		"Guild activity change did not produce a new full snapshot");

	const dps::Decoder::PartyMember first{101, "Alpha", 16, {2, 3}}, second{102, "Bravo", 0};
	{
		dps::Decoder party;
		party.onMessage(dps::PARTY_MEMBER_EVENT_TAG, member_event(123, 4, second), 1);
		require(party.takePartySnapshots().empty(), "Delta without an established list created a partial roster");
		party.onMessage(dps::PARTY_LIST_TAG, roster({first}), 2);
		require(party.takePartySnapshots().size() == 1, "Solo baseline was not recorded");
		party.onMessage(dps::PARTY_MEMBER_EVENT_TAG, member_event(456, 4, second), 3);
		party.onMessage(dps::PARTY_MEMBER_EVENT_TAG, member_event(123, 6, second), 4);
		party.onMessage(dps::PARTY_MEMBER_EVENT_TAG, member_event(123, 4, {102, "", 18}), 5);
		party.onMessage(dps::PARTY_MEMBER_EVENT_TAG, member_event(123, 4, {102, "Bravo", 16}), 6);
		require(party.takePartySnapshots().empty(), "Foreign, unknown or invalid member update modified the roster");
		party.onMessage(dps::PARTY_MEMBER_EVENT_TAG, member_event(123, 4, second), 7);
		const auto joined = party.takePartySnapshots();
		require(joined.size() == 1 && joined[0].seconds == 7 && joined[0].members == std::vector{first, second},
			"Joining a known solo party did not update membership and timestamp");
		party.onMessage(dps::PARTY_MEMBER_EVENT_TAG, member_event(123, 4, second), 8);
		party.onMessage(dps::PARTY_LIST_TAG, roster({first, second}, 456), 9);
		party.onMessage(dps::PARTY_MEMBER_EVENT_TAG, member_event(123, 4, {103, "Charlie", 32}), 10);
		const auto rebound = party.takePartySnapshots();
		require(rebound.size() == 1 && rebound[0].seconds == 9 && rebound[0].group_key == 456 && rebound[0].members == joined[0].members,
			"A new group with the same members did not establish its own snapshot");
		party.onMessage(dps::PARTY_LIST_TAG, roster({first}, 456), 11);
		const auto left = party.takePartySnapshots();
		require(left.size() == 1 && left[0].seconds == 11 && left[0].members == std::vector{first},
			"Authoritative full roster did not replace previous membership");
	}
	{
		dps::Decoder raid;
		const dps::Decoder::PartyMember alpha{201, "Alpha", 16}, bravo{202, "Bravo", 0}, outsider{203, "Charlie", 32};
		raid.onMessage(dps::RAID_LIST_TAG, raid_roster({{1, {bravo}}, {2, {}}, {3, {alpha}}}), 1);
		raid.onMessage(dps::PARTY_LIST_TAG, roster({alpha}), 1);
		const auto full = raid.takeRaidSnapshots();
		const auto party = raid.takePartySnapshots();
		require(full.size() == 1 && full[0].seconds == 1 && full[0].members == std::vector<dps::Decoder::RaidMember>{{bravo, 1}, {alpha, 3}} &&
			party.size() == 1 && party[0].members == std::vector{alpha}, "Raid confused with local party or ignored empty subgroup slots");
		raid.onMessage(dps::RAID_LIST_TAG, raid_roster({{3, {alpha}}, {1, {bravo}}}), 2);
		raid.onMessage(dps::RAID_LIST_TAG, raid_roster({{1, {bravo}}, {2, {bravo}}}), 3);
		raid.onMessage(dps::RAID_LIST_TAG, raid_roster({{1, {bravo}}, {1, {outsider}}}), 4);
		require(raid.takeRaidSnapshots().empty(), "Reordered, duplicate or invalid raid list produced another snapshot");
		const std::vector<dps::Decoder::PartyMember> six{
			bravo, {204, "Delta", 0}, {205, "Echo", 0}, {206, "Foxtrot", 0},
			{207, "Golf", 0}, {208, "Hotel", 0}};
		raid.onMessage(dps::RAID_LIST_TAG, raid_roster({{1, six}, {2, {alpha, outsider}}}), 5);
		const auto original = raid.takeRaidSnapshots();
		require(original.size() == 1 && original[0].members.size() == 8 && original[0].members[5].subgroup == 1 &&
			original[0].members[6].subgroup == 2, "Valid 6+2 raid was not recorded");
		// Observed event points at an already full subgroup. It is not a full swap.
		raid.onMessage(0x1f3b, raid_member_event(200, 201, 6, alpha), 6);
		auto seven = six;
		seven.push_back(alpha);
		raid.onMessage(dps::RAID_LIST_TAG, raid_roster({{1, seven}, {2, {outsider}}}), 7);
		require(raid.takeRaidSnapshots().empty(), "An incomplete event or an invalid 7+1 list changed the roster");
		auto swapped = six;
		swapped[0] = alpha;
		raid.onMessage(dps::RAID_LIST_TAG, raid_roster({{1, swapped}, {2, {bravo, outsider}}}), 8);
		const auto revised = raid.takeRaidSnapshots();
		require(revised.size() == 1 && revised[0].seconds == 8 && revised[0].members.front().player == alpha &&
			revised[0].members[6].player == bravo, "Valid swap in the next full list was not recorded");
	}
	decoder.onMessage(dps::PARTY_LIST_TAG, roster({second, first}), 1);
	decoder.onMessage(dps::PARTY_LIST_TAG, roster({{101, "Alpha", 16, {3, 2}}, second}), 2);
	decoder.onMessage(dps::PARTY_LIST_TAG, roster({first, first}), 3);
	decoder.onMessage(dps::PARTY_LIST_TAG, roster({first, {102, "", 0}}), 4);
	decoder.clear();
	const auto initial = decoder.takePartySnapshots();
	require(initial.size() == 1 && initial[0].seconds == 1 && initial[0].members == std::vector{first, second}, "Invalid, duplicate or reordered roster treated as a change");
	require(!decoder.hasCombat() && decoder.takePartySnapshots().empty(), "Roster depends on combat or was not drained");
	decoder.onMessage(dps::PARTY_LIST_TAG, roster({first, second}), 5);
	require(decoder.takePartySnapshots().empty(), "Combat clear reset the deduplication baseline");
	decoder.onMessage(dps::PARTY_LIST_TAG, roster({first, {102, "Bravo", 18}}), 6);
	const auto changed = decoder.takePartySnapshots();
	require(changed.size() == 1 && changed.front().members[1].entity_id == 18, "Entity binding in a distinct roster was not retained");

	decoder.onMessage(dps::DIRECT_TAG, hit(16, 32, 0, 0, true), 7);
	decoder.onMessage(dps::DIRECT_TAG, hit(18, 32, 0, 0, true), 7);
	decoder.onMessage(dps::CAST_TAG, q_cast(55), 8);
	decoder.onMessage(dps::DIRECT_TAG, hit(32, 16, 54, 400, true), 9); // unannounced cast
	decoder.onMessage(dps::DIRECT_TAG, hit(32, 16, 55, 401, true), 9); // different skill
	decoder.onMessage(dps::DIRECT_TAG, hit(32, 16, 55, 400, false, 12), 9); // ambiguous zero outcome
	decoder.onMessage(dps::DIRECT_TAG, hit(32, 16, 55, 400, false, 14), 9); // successful defense
	require(decoder.takeQFailures().empty(), "An unconfirmed or successful outcome was recorded as failure");
	decoder.onMessage(dps::DIRECT_TAG, hit(32, 16, 55, 0, true), 10);
	decoder.onMessage(dps::CAST_TAG, q_cast(56), 11);
	decoder.onMessage(dps::DIRECT_TAG, hit(32, 16, 56, 400, true), 12);
	decoder.onMessage(dps::CAST_TAG, q_cast(55), 12); // late duplicate announcement
	decoder.onMessage(dps::DIRECT_TAG, hit(32, 16, 55, 400, true), 13); // late multi-hit component
	decoder.onMessage(dps::DIRECT_TAG, hit(32, 18, 55, 400, true), 13); // same cast, different defender
	require(decoder.takeQFailures().empty(), "Active battle Q events escaped to the standalone queue");
	decoder.archiveCombat("manual_reset");
	// Later profiles must not fill a previously unknown class in queued reports.
	decoder.onMessage(dps::PARTY_LIST_TAG, roster({first, {102, "Bravo", 18, {7, 9}}}), 14);
	const auto combat = decoder.takeArchivedCombat();
	require(combat && combat->first.timeline.size() == 5 && combat->first.timeline[2].seconds == 10 &&
		combat->first.timeline[2].q_failures == 1 && combat->first.timeline[4].player == dps::CasterKey{0, 102},
		"Battle timeline did not capture deduplicated Q events after the last outgoing hit");
	require(combat->first.weapons.size() == 1 && combat->first.weapons.at({0, 101}) == first.weapons,
		"Archives omitted known equipment, inferred an unknown pair, or keyed it by a reusable entity ID");
	decoder.clear();
	const auto &failures = combat->first.q_failures;
	require(failures.size() == 3 && decoder.takeQFailures().empty(), "Confirmed battle Q events were not deduplicated and archived exactly once");
	const auto &event = failures.front();
	require(event.seconds == 10 && event.defender == dps::CasterKey{16, 101} && event.name == "Alpha" &&
		event.attack_entity_id == 32 && event.attack_cast_id == 55 && event.attack_skill_id == 400 && event.weapons == first.weapons,
		"Confirmed Q failure lost its exact defender or attack metadata");
	require(failures[1].attack_cast_id == 56 && failures[2].defender == dps::CasterKey{18, 102} && failures[2].weapons == dps::WeaponPair{},
		"Distinct attack/defender was not retained, or a later profile filled an unknown Q-failure class");

	dps::Decoder late;
	late.onMessage(dps::DIRECT_TAG, hit(16, 32, 0, 0, true), 1);
	late.onMessage(dps::CAST_TAG, q_cast(55), 2);
	late.onMessage(dps::DIRECT_TAG, hit(32, 16, 55, 400, true), 3);
	late.onMessage(dps::PARTY_LIST_TAG, roster({first}), 4);
	late.onMessage(dps::DIRECT_TAG, hit(32, 16, 55, 400, true), 5);
	late.onMessage(dps::PARTY_LIST_TAG, roster({{103, "Charlie", 16}}), 6);
	late.onMessage(dps::DIRECT_TAG, hit(16, 32, 0, 0, true), 7);
	late.onMessage(dps::DIRECT_TAG, hit(32, 16, 55, 400, true), 8);
	late.archiveCombat("manual_reset");
	const auto late_archive = late.takeArchivedCombat();
	require(late_archive && late.takeQFailures().empty(), "Late identity changed the Q events' battle membership");
	const auto &rebound = late_archive->first.q_failures;
	require(rebound.size() == 2 && rebound[0].seconds == 3 && rebound[0].defender == dps::CasterKey{16, 101} && rebound[0].name == "Alpha" &&
		rebound[0].weapons == dps::WeaponPair{} &&
		rebound[1].defender == dps::CasterKey{16, 103} && rebound[1].name == "Charlie", "Late binding or entity reuse misattributed Q failures");

	dps::Decoder boundary;
	boundary.onMessage(dps::PARTY_LIST_TAG, roster({first, {102, "Bravo", 18}}), 0);
	boundary.onMessage(dps::DIRECT_TAG, hit(16, 32, 0, 0, true), 1);
	boundary.onMessage(dps::DIRECT_TAG, hit(18, 32, 0, 0, true), 1);
	boundary.onMessage(dps::CAST_TAG, q_cast(55), 2);
	boundary.onMessage(dps::DIRECT_TAG, hit(32, 16, 55, 400, true), 3);
	boundary.archiveCombat("manual_reset");
	boundary.onMessage(dps::DIRECT_TAG, hit(32, 18, 55, 400, true), 4);
	const auto frozen = boundary.takeArchivedCombat();
	const auto standalone = boundary.takeQFailures();
	require(frozen && frozen->first.q_failures.size() == 1 && standalone.size() == 1 && standalone.front().defender.char_id == 102,
		"A late Q after archive mutated the frozen battle or went missing");
	boundary.clear();
	boundary.onMessage(dps::DIRECT_TAG, hit(16, 32, 0, 0, true), 5);
	boundary.onMessage(dps::CAST_TAG, q_cast(55), 6);
	boundary.onMessage(dps::DIRECT_TAG, hit(32, 16, 55, 400, true), 7);
	boundary.clear(); // discard without archive: retain Q as standalone
	boundary.onMessage(dps::DIRECT_TAG, hit(16, 32, 0, 0, true), 8);
	boundary.archiveCombat("manual_reset");
	const auto next = boundary.takeArchivedCombat();
	const auto discarded = boundary.takeQFailures();
	require(next && next->first.q_failures.empty() && discarded.size() == 1 && discarded[0].seconds == 7,
		"A discarded fight lost its Q event or leaked it into the next fight");
}
