// Gear roll clothing filter and race gates (kenshi-k16.17.13.15; rwh.193 s1.1, 140580390 / 1405815a0):
//   - a `clothing` entry is a candidate when v0 != 0 AND v1 > 0 (v0 a use flag, v1 the weight): v0 = -1 qualifies, v1 <= 0 never does;
//   - a race with `no hats` / `no shirts` / `no shoes` (RaceData +0x7e / +0x7f / +0x80) gets no item of slot 3 / 8 / 9 over a seed sweep,
//     while an ungated race rolled from the same list gets one (the other slots are unchanged).
// Read from the merged game data; the entry-filter part edits an in-memory copy of one CHARACTER's clothing list.

#include "ksim/combat/combat_data.hpp"
#include "kdata/format.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"

#include "test_util.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

using namespace ksim;

namespace {

std::int32_t typeIndex(const char* name)
{
	for (std::int32_t i = 0; kdata::itemTypeName(i) != nullptr; ++i)
		if (std::strcmp(kdata::itemTypeName(i), name) == 0)
			return i;
	throw std::runtime_error(std::string("unknown record type ") + name);
}

bool hasSlot(const state::Fighter& f, int slot)
{
	for (const state::FighterArmour& a : f.armour)
		if (a.slot == slot)
			return true;
	return false;
}

} // namespace

int main()
{
	const kdata::GameData gd = kworld::loadMergedGameData(KENSHI_DATA);
	const std::shared_ptr<const CombatData> data = CombatData::build(gd, KENSHI_DATA);

	// One CHARACTER with a clothing candidate (v0 != 0, v1 > 0) for each of slots 3, 8 and 9.
	const kdata::Record* character = nullptr;
	for (const kdata::Record& r : gd.records())
	{
		const kdata::RefCategory* refs = r.type == typeIndex("CHARACTER") ? r.findRefs("clothing") : nullptr;
		if (refs == nullptr)
			continue;
		bool slot[16] = {};
		for (const kdata::RefEntry& e : refs->entries)
		{
			const kdata::Record* a = e.opaqueEntry ? nullptr : gd.find(e.targetID);
			if (a != nullptr && a->type == typeIndex("ARMOUR") && e.v0 != 0 && e.v1 > 0)
				slot[a->intOr("slot", 0) & 15] = true;
		}
		if (slot[3] && slot[8] && slot[9])
		{
			character = &r;
			break;
		}
	}
	test::require(character != nullptr, "the data has a CHARACTER whose clothing covers hat, shirt and boots");
	const std::string sid = character->stringID;
	std::printf("character %s\n", sid.c_str());

	const RaceCombat* gated[3] = {};
	const RaceCombat* plain = nullptr;
	for (const RaceCombat& race : data->races)
	{
		if (race.noHats && gated[0] == nullptr) gated[0] = &race;
		if (race.noShirts && gated[1] == nullptr) gated[1] = &race;
		if (race.noShoes && gated[2] == nullptr) gated[2] = &race;
		if (!race.noHats && !race.noShirts && !race.noShoes && plain == nullptr) plain = &race;
	}
	test::require(plain != nullptr, "the data has an ungated race");
	const int slotOf[3] = {3, 8, 9};
	const char* name[3] = {"no hats", "no shirts", "no shoes"};
	for (int g = 0; g < 3; ++g)
	{
		test::require(gated[g] != nullptr, std::string("the data has a race with ") + name[g]);
		std::printf("%s: %s\n", name[g], gated[g]->sid.c_str());
		bool plainGot = false;
		for (std::uint64_t seed = 1; seed <= 40; ++seed)
		{
			std::uint64_t rng = seed;
			const state::Fighter f = data->makeFighter(gd, sid, gated[g]->sid, rng);
			test::require(!hasSlot(f, slotOf[g]), gated[g]->sid + " (" + name[g] + ") rolled an item of slot " + std::to_string(slotOf[g]));
			for (int other = 0; other < 3; ++other)
			{
				const bool otherGated = other == 0 ? gated[g]->noHats : other == 1 ? gated[g]->noShirts : gated[g]->noShoes;
				if (!otherGated && other != g)
					test::require(hasSlot(f, slotOf[other]), std::string(name[g]) + " race lost slot " + std::to_string(slotOf[other]));
			}
			rng = seed;
			plainGot = plainGot || hasSlot(data->makeFighter(gd, sid, plain->sid, rng), slotOf[g]);
		}
		test::require(plainGot, std::string("an ungated race rolls slot ") + std::to_string(slotOf[g]));
	}

	// The entry filter: the data is a local copy, edit this character's list in place.
	kdata::RefCategory* refs = const_cast<kdata::RefCategory*>(character->findRefs("clothing"));
	const std::vector<kdata::RefEntry> original = refs->entries;
	for (kdata::RefEntry& e : refs->entries)
		e.v1 = 0; // v0 != 0 but v1 <= 0: never rolled
	for (std::uint64_t seed = 1; seed <= 20; ++seed)
	{
		std::uint64_t rng = seed;
		test::require(data->makeFighter(gd, sid, plain->sid, rng).armour.empty(), "entries with v1 <= 0 roll nothing");
	}
	refs->entries = original;
	for (kdata::RefEntry& e : refs->entries)
		e.v0 = -1; // a use flag: any non-zero qualifies (v0 >= 1 dropped it)
	std::uint64_t rng = 1;
	test::require(hasSlot(data->makeFighter(gd, sid, plain->sid, rng), 3), "v0 = -1 with v1 > 0 qualifies");
	for (kdata::RefEntry& e : refs->entries)
		e.v0 = 0;
	rng = 1;
	test::require(data->makeFighter(gd, sid, plain->sid, rng).armour.empty(), "v0 = 0 never rolls");
	std::printf("ok\n");
	return 0;
}
