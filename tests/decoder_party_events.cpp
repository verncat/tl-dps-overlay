#include "decode.h"

#include <initializer_list>
#include <stdexcept>

namespace
{
using Bytes = std::vector<std::uint8_t>;

void require(bool condition, const char *reason)
{
	if (!condition) throw std::runtime_error(reason);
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

Bytes roster(std::initializer_list<dps::Decoder::PartyMember> players)
{
	Bytes list;
	scalar(list, 1, 123);
	for (const auto &player : players)
	{
		Bytes profile, wrapper;
		scalar(profile, 1, player.char_id);
		nested(profile, 2, Bytes(player.name.begin(), player.name.end()));
		if (player.entity_id) scalar(profile, 19, player.entity_id);
		nested(wrapper, 1, profile);
		scalar(wrapper, 11, 1);
		nested(list, 5, wrapper);
	}
	Bytes packet;
	nested(packet, 1, list);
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
	const dps::Decoder::PartyMember first{101, "Alpha", 16}, second{102, "Bravo", 0};
	decoder.onMessage(dps::PARTY_LIST_TAG, roster({second, first}), 1);
	decoder.onMessage(dps::PARTY_LIST_TAG, roster({first, second}), 2);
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
	decoder.archiveCombat("manual_reset");
	const auto combat = decoder.takeArchivedCombat();
	require(combat && combat->first.timeline.size() == 5 && combat->first.timeline[2].seconds == 10 &&
		combat->first.timeline[2].q_failures == 1 && combat->first.timeline[4].player == dps::CasterKey{0, 102},
		"Battle timeline did not capture deduplicated Q events after the last outgoing hit");
	decoder.clear();
	const auto failures = decoder.takeQFailures();
	require(failures.size() == 3 && decoder.takeQFailures().empty(), "Confirmed hits were not deduplicated and drained independently of combat");
	const auto &event = failures.front();
	require(event.seconds == 10 && event.defender == dps::CasterKey{16, 101} && event.name == "Alpha" &&
		event.attack_entity_id == 32 && event.attack_cast_id == 55 && event.attack_skill_id == 400,
		"Confirmed Q failure lost its exact defender or attack metadata");
	require(failures[1].attack_cast_id == 56 && failures[2].defender == dps::CasterKey{18, 102}, "Distinct attack or defender was not retained");

	dps::Decoder late;
	late.onMessage(dps::DIRECT_TAG, hit(16, 32, 0, 0, true), 1);
	late.onMessage(dps::CAST_TAG, q_cast(55), 2);
	late.onMessage(dps::DIRECT_TAG, hit(32, 16, 55, 400, true), 3);
	late.onMessage(dps::PARTY_LIST_TAG, roster({first}), 4);
	late.onMessage(dps::DIRECT_TAG, hit(32, 16, 55, 400, true), 5);
	late.onMessage(dps::PARTY_LIST_TAG, roster({{103, "Charlie", 16}}), 6);
	late.onMessage(dps::DIRECT_TAG, hit(16, 32, 0, 0, true), 7);
	late.onMessage(dps::DIRECT_TAG, hit(32, 16, 55, 400, true), 8);
	const auto rebound = late.takeQFailures();
	require(rebound.size() == 2 && rebound[0].seconds == 3 && rebound[0].defender == dps::CasterKey{16, 101} && rebound[0].name == "Alpha" &&
		rebound[1].defender == dps::CasterKey{16, 103} && rebound[1].name == "Charlie", "Late binding or entity reuse misattributed Q failures");
}
