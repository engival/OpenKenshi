// The crafting bench's pure rules (CRAFTING_SLICE 4.2, 5, 6; kenshi-k16.6.955). The per-tick step is in crafting_sim.cpp.

#include "ksim/economy/crafting.hpp"

#include "kworld/gamedata.hpp"

#include <algorithm>
#include <cmath>

namespace ksim::crafting {

namespace {

std::vector<const kdata::RefEntry*> refsOf(const kdata::Record& record, std::string_view category)
{
	std::vector<const kdata::RefEntry*> out;
	if (const kdata::RefCategory* refs = record.findRefs(category))
		for (const kdata::RefEntry& entry : refs->entries)
			if (entry.v0 != kdata::kReferenceRemoved && !entry.opaqueEntry && !entry.targetID.empty())
				out.push_back(&entry);
	return out;
}

// The WEAPON_MANUFACTURER PLAYER_WEAPONS (the stringID; its name is "Homemade") first, then every other one.
std::vector<const kdata::Record*> makers(const kdata::GameData& data)
{
	std::vector<const kdata::Record*> out;
	for (const kdata::Record* maker : data.byType(kworld::itemTypeByName("WEAPON_MANUFACTURER")))
	{
		if (maker->boolOr("REMOVED", false))
			continue;
		if (maker->stringID == "PLAYER_WEAPONS")
			out.insert(out.begin(), maker);
		else
			out.push_back(maker);
	}
	return out;
}

} // namespace

const kdata::Record* benchFunctionality(const kdata::GameData& data, const kdata::Record& building)
{
	for (const kdata::RefEntry* entry : refsOf(building, "functionality"))
	{
		const kdata::Record* function = data.find(entry->targetID);
		if (function != nullptr && function->intOr("function", 0) == 10)
			return function;
	}
	return nullptr;
}

std::vector<Slot> slotsOf(const kdata::GameData& data, const kdata::Record& bench, const state::CraftEntry& entry)
{
	const kdata::Record* record = data.find(entry.recordSid);
	std::vector<Slot> slots;
	if (record != nullptr && !bench.boolOr("overrides ingredients", false) && entry.kind != kArmour)
		for (const kdata::RefEntry* ref : refsOf(*record, "ingredients"))
			slots.push_back({ref->targetID, ref->v0 / 100.0, 0});
	const std::vector<const kdata::RefEntry*> consumes = refsOf(bench, "consumes");
	if (entry.kind == kArmour && record != nullptr)
	{
		// consumes[0] is the main material, [1] the fabric.
		const double main = record->floatOr("total coverage", 0.0f) * 0.01;
		if (!consumes.empty())
			slots.push_back({consumes[0]->targetID, main, static_cast<std::uint32_t>(std::max(consumes[0]->v0, 0))});
		if (consumes.size() > 1)
			slots.push_back({consumes[1]->targetID, main * record->floatOr("fabrics amount", 0.0f), static_cast<std::uint32_t>(std::max(consumes[1]->v0, 0))});
		return slots;
	}
	if (slots.empty())
		for (const kdata::RefEntry* ref : consumes)
			slots.push_back({ref->targetID, ref->v1 / 100.0, 0});
	for (Slot& slot : slots)
	{
		for (const kdata::RefEntry* ref : consumes)
			if (ref->targetID == slot.item)
				slot.cap = static_cast<std::uint32_t>(std::max(ref->v0, 0));
	}
	return slots;
}

std::vector<Want> inputsWanted(const kdata::GameData& data, const kdata::Record& bench, const state::CraftBench& state)
{
	// A slot with a `consumes` limit asks up to it; an ingredient the bench does not list (cap 0) asks the whole units the queue still needs.
	std::vector<Want> wants;
	for (const state::CraftEntry& entry : state.queue)
	{
		for (const Slot& slot : slotsOf(data, bench, entry))
		{
			const auto at = std::find_if(wants.begin(), wants.end(), [&](const Want& w) { return w.item == slot.item; });
			if (slot.cap > 0 && at == wants.end())
				wants.push_back({slot.item, slot.cap});
			else if (slot.cap == 0 && slot.units > 0.0)
			{
				const std::uint32_t whole = static_cast<std::uint32_t>(std::ceil(slot.units));
				if (at == wants.end())
					wants.push_back({slot.item, whole});
				else
					at->upTo += whole;
			}
		}
	}
	// Less what the input grid already holds.
	for (Want& want : wants)
		want.upTo = want.upTo > state.in.carried(want.item) ? want.upTo - state.in.carried(want.item) : 0;
	wants.erase(std::remove_if(wants.begin(), wants.end(), [](const Want& w) { return w.upTo == 0; }), wants.end());
	return wants;
}

double workHours(const kdata::GameData& data, const state::CraftEntry& entry, double k)
{
	const kdata::Record* record = data.find(entry.recordSid);
	if (record == nullptr)
		return 0.0;
	switch (entry.kind)
	{
	case kCrossbow:
	case kLimb: return record->floatOr("craft time hrs", 0.0f) / k;
	case kWeapon:
	{
		// q = the grade's 0..1 level (M, CQ27); the constants 100, 300, 2, 32 are the exe's.
		const double q = gradeLevel(data, entry.gradeSid) / 100.0;
		return std::clamp(q * q * 100.0 * (record->intOr("value", 0) / 300.0) * 2.0 / k, 2.0, 32.0);
	}
	case kArmour: return 3.0;
	default: return record->intOr("production time", 0);
	}
}

Rate rateOf(const kdata::Record& building, const kdata::Record& bench)
{
	Rate rate;
	const std::int32_t own = building.intOr("max operators", -1);
	rate.maxOperators = own >= 0 ? own : std::max(bench.intOr("max operators", 1), 0);
	rate.statUsed = bench.intOr("stat used", 0);
	rate.automatic = rate.maxOperators == 0 || rate.statUsed == 0;
	rate.rate14 = bench.floatOr("production mult", 1.0f) * building.floatOr("output rate", 1.0f);
	if (rate.maxOperators > 1)
		rate.rate14 /= rate.maxOperators;
	return rate;
}

double productionSpeedK(const kdata::GameData& data)
{
	for (const kdata::Record* record : data.byType(kworld::itemTypeByName("CONSTANTS")))
		if (record->name == "GLOBAL CONSTANTS")
			return record->floatOr("production speed", 2.0f);
	return 2.0;
}

int tierOf(double skill, bool crit) noexcept
{
	const int tier = skill < 20.0 ? 0 : skill < 40.0 ? 1 : skill < 60.0 ? 2 : skill < 80.0 ? 3 : 4;
	return std::min(tier + (crit ? 1 : 0), 5);
}

double critChance(std::uint8_t kind, double skill, int level) noexcept
{
	double base = 0.0;
	if (kind == kWeapon)
		base = level;
	else if (kind == kArmour || kind == kCrossbow)
		base = skill < 5.0 ? 0.0 : skill < 20.0 ? 5.0 : skill < 40.0 ? 20.0 : skill < 60.0 ? 40.0 : skill < 80.0 ? 60.0 : 80.0;
	else
		return 0.0;
	return std::clamp((skill - base) / 50.0, 0.0, 1.0);
}

double critRoll(std::uint64_t seed, std::uint64_t building, std::uint32_t uid) noexcept
{
	std::uint64_t z = seed ^ (building * 0x9E3779B97F4A7C15ull) ^ (static_cast<std::uint64_t>(uid) * 0xBF58476D1CE4E5B9ull);
	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
	z ^= z >> 31;
	return static_cast<double>(z >> 11) / 9007199254740992.0;
}

double* skillRef(state::FighterSkills& skills, std::int32_t statUsed) noexcept
{
	switch (statUsed)
	{
	case 3: return &skills.labouring;
	case 4: return &skills.science;
	case 5: return &skills.engineer;
	case 6: return &skills.robotics;
	case 7: return &skills.weaponSmith;
	case 8: return &skills.armourSmith;
	case 9: return &skills.medic;
	case 13: return &skills.cooking;
	case 38: return &skills.crossbowSmith;
	default: return nullptr;
	}
}

int gradeLevel(const kdata::GameData& data, const std::string& grade)
{
	for (const kdata::Record* maker : makers(data))
		for (const kdata::RefEntry* entry : refsOf(*maker, "weapon models"))
			if (entry->targetID == grade)
				return entry->v0;
	return 0;
}

std::string weaponGrade(const kdata::GameData& data, const std::string& queued, const std::vector<std::string>& allowed, double skill, bool crit)
{
	const int level = gradeLevel(data, queued);
	if (level <= skill && !crit)
		return queued;
	if (crit)
	{
		// The next level above min(L, skill), no bench or unlock check.
		const double above = std::min<double>(level, skill);
		std::string best;
		int bestLevel = 0;
		for (const kdata::Record* maker : makers(data))
		{
			for (const kdata::RefEntry* entry : refsOf(*maker, "weapon models"))
				if (entry->v0 > above && (best.empty() || entry->v0 < bestLevel))
				{
					best = entry->targetID;
					bestLevel = entry->v0;
				}
			if (!best.empty())
				break; // PLAYER_WEAPONS is first
		}
		return best.empty() ? queued : best;
	}
	// Above the skill: the best allowed grade with level <= skill, else the lowest allowed.
	std::string best;
	int bestLevel = -1;
	std::string lowest;
	int lowestLevel = 1 << 30;
	for (const std::string& grade : allowed)
	{
		const int l = gradeLevel(data, grade);
		if (l <= skill && l > bestLevel)
		{
			best = grade;
			bestLevel = l;
		}
		if (l < lowestLevel)
		{
			lowest = grade;
			lowestLevel = l;
		}
	}
	return !best.empty() ? best : !lowest.empty() ? lowest : queued;
}

std::string playerMaker(const kdata::GameData& data)
{
	const std::vector<const kdata::Record*> all = makers(data);
	return !all.empty() && all.front()->stringID == "PLAYER_WEAPONS" ? all.front()->stringID : std::string{};
}

} // namespace ksim::crafting
