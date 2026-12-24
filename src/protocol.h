#pragma once

#include "protobuf.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace dps
{

// Direct-damage event opcode, confirmed against reported hit values.
inline constexpr std::uint16_t DIRECT_TAG = 0x4a7f;

// Actual periodic damage, distinct from effect lifecycle messages 0x4a7b/d.
inline constexpr std::uint16_t DOT_TAG = 0x4a62;

// Direct heal (mirror of 0x4a7f): field 2 target, field 3 caster, field 5 amount.
inline constexpr std::uint16_t HEAL_TAG = 0x4a70;

// Periodic heal tick (mirror of the DoT record 0x4a62).
inline constexpr std::uint16_t HOT_TAG = 0x4a63;

// Entity attributes. Field 1 is the combat ID and field 2 contains the stats.
inline constexpr std::uint16_t ENTITY_STATS_TAG = 0x6f6d;

// Login messages carry the local character's name and entity separately.
inline constexpr std::uint16_t LOGIN_CHARACTER_TAG = 0x746b;
inline constexpr std::uint16_t LOGIN_ENTITY_TAG = 0x6f78;

// generic profile can describe other players, even in a mid-session capture
inline constexpr std::uint16_t NAME_TAG = 0x7870;
inline constexpr std::uint16_t ROSTER_TAG = 0x787f;
inline constexpr std::uint16_t PARTY_MEMBER_EVENT_TAG = 0x787c; // group-keyed member event, not a full list
inline constexpr std::uint16_t PARTY_LIST_TAG = 0x787d; // repeated profiles at 1 -> 5 -> 1
inline constexpr std::uint16_t GUILD_LIST_TAG = 0x7422; // repeated roster rows in root field 2
inline constexpr std::uint16_t ROSTER_UPDATE_TAG = 0x787e;

// secondary source of combat IDs from visible effects
inline constexpr std::uint16_t VISIBLE_TAG = 0x6f79;

// Raid presence covers nearby characters; only RAID_LIST_TAG is a complete roster.
inline constexpr std::uint16_t ENTITY_PROFILE_TAG = 0x1f70;
inline constexpr std::uint16_t RAID_LIST_TAG = 0x1f7c; // 4 -> repeated subgroup 2 -> repeated member 3 -> profile 1
// 0x1f3b is not sufficient to determine a new subgroup composition.
inline constexpr std::size_t MAX_RAID_SUBGROUPS = 8;
inline constexpr std::size_t MAX_RAID_SUBGROUP_MEMBERS = 6;

// internal monster name by combat entity ID
inline constexpr std::uint16_t ENTITY_NAME_TAG = 0x446f;

// NPC spawn: field 3 is the combat ID; fields 4 and 32 repeat its template ID.
inline constexpr std::uint16_t NPC_SPAWN_TAG = 0x6f68;

// Entity death/respawn. Field 1 is the combat entity id; field 2 is empty on
// death and carries a nested {1: respawn_id} on respawn.
inline constexpr std::uint16_t DEATH_TAG = 0x6f52;

// Entity removed from the world (despawn/reset/leave). Field 1 is the combat
// entity id and field 2 == 1 marks removal; the same opcode also carries aggro
// updates where field 2 is the other entity. A despawn is NOT a reliable death
// signal (a mob reset and a player running away produce it too), so it only
// stops a removed caster's clock.
inline constexpr std::uint16_t DESPAWN_TAG = 0x6f2e;
inline constexpr std::uint32_t DESPAWN_ENTITY_FIELD = 1;
inline constexpr std::uint32_t DESPAWN_STATE_FIELD = 2; // varint: 1 = removed

// Local player zone transition (position plus two different zone hashes).
inline constexpr std::uint16_t ZONE_CHANGE_TAG = 0x7a6c;

// Skill-cast announcement: field 18 marks both Q types; field 5 covers the full ability.
inline constexpr std::uint16_t CAST_TAG = 0x4474;

// Field numbers of complete direct-damage records.
inline constexpr std::uint32_t FIELD_TARGET_ID = 2; // target entity id
inline constexpr std::uint32_t FIELD_CASTER_ID = 3; // attacker entity id
// field 8 can omit absorbed damage, so the meter totals field 5
inline constexpr std::uint32_t FIELD_DAMAGE = 5; // nested {1: value}, total/raw damage, x2 units
inline constexpr std::uint32_t FIELD_HEALTH = 9; // nested {1: hp}, x2 units
// Hit outcome does not identify a player: mobs can also evade (result 9).
inline constexpr std::uint32_t FIELD_HIT_RESULT = 6; // varint
// Set (1) on a killing blow. This is the only reliable death signal for the
// local player: their own death is not echoed back as a 0x6f52 record.
inline constexpr std::uint32_t FIELD_KILLED = 7; // varint

inline constexpr std::uint32_t DOT_CASTER_FIELD = 4;
inline constexpr std::uint32_t DOT_TARGET_FIELD = 2;
inline constexpr std::uint32_t DOT_DAMAGE_FIELD = 3; // varint, doubled HP

inline constexpr std::uint32_t HEAL_TARGET_FIELD = 2;
inline constexpr std::uint32_t HEAL_CASTER_FIELD = 3;
inline constexpr std::uint32_t HEAL_AMOUNT_FIELD = 5; // varint, doubled HP
inline constexpr std::uint32_t HOT_TARGET_FIELD = 2;
inline constexpr std::uint32_t HOT_AMOUNT_FIELD = 3; // varint, doubled HP
inline constexpr std::uint32_t HOT_CASTER_FIELD = 4;

// Q presence and the full ability window are carried by the announcement itself.
inline constexpr std::uint32_t CAST_CASTER_FIELD = 1;
inline constexpr std::uint32_t CAST_TOTAL_FIELD = 5;	// varint, doubled full-window milliseconds
inline constexpr std::uint32_t CAST_SPECIAL_FIELD = 18; // varint, 1 = Q ability

// fields 6 and 7 encode each equipped weapon as twice its ID
inline constexpr std::uint32_t WEAPON_FIRST_FIELD = 6;	// first weapon slot (2 * id)
inline constexpr std::uint32_t WEAPON_SECOND_FIELD = 7; // second weapon slot (2 * id)

// dagger ID inferred by elimination in the recorded profiles
enum class WeaponType : std::uint8_t
{
	DAGGERS = 1,
	SWORD_AND_SHIELD = 2,
	GREATSWORD = 3,
	STAFF = 4,
	LONGBOW = 5,
	CROSSBOW = 6,
	WAND = 7,
	SPEAR = 8,
	ORB = 9,
};

inline constexpr auto MAX_WEAPON_ID = static_cast<std::uint8_t>(WeaponType::ORB);

// A raw weapon field carries 2 * id; unsupported or odd values remain unknown.
inline std::uint8_t weaponIdFromField(std::uint64_t value)
{
	if (value < 2 || value > 2 * MAX_WEAPON_ID || (value & 1))
	{
		return 0;
	}

	return static_cast<std::uint8_t>(value / 2);
}

// The damage protocol carries the visible entity ID in doubled units.
inline constexpr std::uint32_t VISIBLE_ENTITY_ID_FIELD = 1;
inline constexpr std::uint32_t VISIBLE_NAME_FIELD = 24;	   // string
inline constexpr std::uint32_t VISIBLE_CHAR_ID_FIELD = 25; // varint
inline constexpr std::uint32_t EFFECT_OWNER_FIELD = 2;	   // varint inside an effect

inline constexpr std::uint32_t LOGIN_CHARACTER_ID_FIELD = 2;
inline constexpr std::uint32_t LOGIN_CHARACTER_NAME_FIELD = 3;
inline constexpr std::uint32_t LOGIN_EFFECTS_FIELD = 4; // repeated, nested

// Field numbers of an entity-name record (0x446f).
inline constexpr std::uint32_t ENTITY_NAME_ID_FIELD = 1;   // bytes: raw varint entity id
inline constexpr std::uint32_t ENTITY_NAME_TEXT_FIELD = 2; // string

// Field numbers of a death/respawn record (0x6f52).
inline constexpr std::uint32_t DEATH_ENTITY_FIELD = 1; // varint: combat entity id
inline constexpr std::uint32_t DEATH_STATE_FIELD = 2;  // wire 2: empty = died

// Field numbers of a zone-transition record (0x7a6c).
inline constexpr std::uint32_t ZONE_OLD_FIELD = 2; // varint: previous zone hash
inline constexpr std::uint32_t ZONE_NEW_FIELD = 3; // varint: next zone hash

struct DamageEvent
{
	bool has_target_hp = false;
	bool has_hit_result = false;
	bool has_damage = false;
	bool has_passed_damage = false;
	std::uint64_t passed_damage = 0;
	std::uint64_t cast_id = 0;
	std::uint64_t skill_id = 0;
	std::uint64_t defense_cast_id = 0;
	std::uint64_t defense_skill_id = 0;
	std::uint64_t damage = 0;	  // field 5 / 2 (total damage, always present on a hit)
	std::uint64_t target_hp = 0;  // field 9 / 2 (0 when absent)
	std::uint64_t caster_id = 0;  // field 3
	std::uint64_t target_id = 0;  // field 2
	std::uint64_t hit_result = 0; // field 6 (1/6/7/10 = mob target, else PvP/player)
	bool killed = false;		  // field 7 (1 = this hit killed the target)
};

// A confirmed periodic damage tick (0x4a62).
struct DotEvent
{
	std::uint64_t damage = 0;
	std::uint64_t caster_id = 0;
	std::uint64_t target_id = 0;
};

// A heal from a direct cast (0x4a70) or a periodic tick (0x4a63). The amount is
// already halved (the wire carries doubled HP).
struct HealEvent
{
	std::uint64_t amount = 0;
	std::uint64_t caster_id = 0;
	std::uint64_t target_id = 0;
};

// The full ability window covers Q charging without guessing a skill-specific impact.
struct CastEvent
{
	std::uint64_t caster_id = 0;
	std::uint64_t cast_id = 0;
	std::uint64_t skill_id = 0;
	bool defense = false;
	bool player_action = false; // nonzero action sequence in field 3, with cast/skill IDs
	std::uint64_t total_ms = 0; // raw field 5; zero means no duration was provided
	bool q_attack = false;		// field 18 == 1, shared by both Q attack types
};

struct EntityMaxHp
{
	std::uint64_t entity_id;
	std::uint64_t max_hp;
};

struct EntityHp
{
	std::uint64_t entity_id;
	std::uint64_t hp;
};

struct CharacterName
{
	std::uint64_t char_id;
	std::string name;
};

// A named visible entity: the combat entity id and character id behind a name.
struct VisibleEntity
{
	std::string name;
	std::uint64_t char_id = 0;
	std::uint64_t entity_id = 0;
};

// server-side monster name without localization
struct EntityName
{
	std::uint64_t entity_id = 0;
	std::string name;
};

// A death/respawn event. `died` is true when field 2 is an empty string (the
// entity was removed from the world) and false when it carries the respawn id.
struct DeathEvent
{
	std::uint64_t entity_id = 0;
	bool died = false;
};

// Decodes a 0x4a7f result, including outcomes without damage (no field 5).
std::optional<DamageEvent> decodeDirect(std::span<const std::uint8_t> body);

// Rejects missing fields, zero damage and negative ZigZag damage.
std::optional<DotEvent> decodeDot(std::span<const std::uint8_t> body);

// Same rejection rules for healing: missing fields, zero or negative amounts.
std::optional<HealEvent> decodeHeal(std::span<const std::uint8_t> body);
std::optional<HealEvent> decodeHot(std::span<const std::uint8_t> body);

// Decodes a 0x4474 cast; requires a nonzero caster. Optional visual metadata
// never invalidates an otherwise accepted cast.
std::optional<CastEvent> decodeCast(std::span<const std::uint8_t> body);
// Both stationary and roll variants, confirmed by the annotated block capture.
bool isDefenseSkill(std::uint64_t skill_id);

// Decodes the optional maximum HP in field 2.7.1 of an entity attributes update.
std::optional<EntityMaxHp> decodeEntityMaxHp(std::span<const std::uint8_t> body);

// Current HP from field 2.4.1, including zero without a maximum-HP update.
std::optional<EntityHp> decodeEntityHp(std::span<const std::uint8_t> body);

std::optional<CharacterName> decodeLoginCharacter(std::span<const std::uint8_t> body);
std::optional<std::uint64_t> decodeLoginEntity(std::span<const std::uint8_t> body);

// Decodes a 0x6f79 body. Returns nullopt unless a plausible name, a character
// id and a combat entity id are all present.
std::optional<VisibleEntity> decodeVisible(std::span<const std::uint8_t> body);

// Decodes a 0x446f body. Returns nullopt unless a combat entity id and a
// plausible name are both present.
std::optional<EntityName> decodeEntityName(std::span<const std::uint8_t> body);

// Requires a nonzero combat ID and matching nonzero template fields.
std::optional<std::uint64_t> decodeNpcSpawn(std::span<const std::uint8_t> body);

// Decodes a 0x6f52 body. Returns nullopt when the entity id or the state field
// is missing.
std::optional<DeathEvent> decodeDeath(std::span<const std::uint8_t> body);

// Decodes a 0x6f2e body into the removed entity id. Returns nullopt unless the
// body matches the despawn shape (field 1 = entity id, field 2 == 1), so the
// aggro updates that share this opcode (field 2 = the other entity id) are ignored.
std::optional<std::uint64_t> decodeDespawn(std::span<const std::uint8_t> body);

// True when the 0x7a6c body carries two different zone hashes (a real zone
// transition rather than an in-zone movement).
bool isZoneTransition(std::span<const std::uint8_t> body);

// Rejects binary garbage so a coincidental field signature never stores a bogus
// name: valid UTF-8, 2-40 units, no control chars.
bool plausibleName(std::span<const std::uint8_t> bytes);

// Same sanity check but for internal entity identifiers (longer ASCII names).
bool plausibleEntityName(std::span<const std::uint8_t> bytes);

}
