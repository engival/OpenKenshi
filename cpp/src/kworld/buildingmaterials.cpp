// The building part material pick (kworld/buildingmaterials.hpp; rules: docs/reference/BUILDING_MATERIALS.md). Moved from the
// client's world/buildings.cpp Resolver (kenshi-ffmi.134), the rolls unchanged.
#include "kworld/buildingmaterials.hpp"

#include "kdata/format.hpp"
#include "kdata/gamedata.hpp"

namespace kworld {

namespace {

std::uint64_t mix(std::uint64_t h)
{
	h ^= h >> 30;
	h *= 0xbf58476d1ce4e5b9ULL;
	h ^= h >> 27;
	h *= 0x94d049bb133111ebULL;
	return h ^ (h >> 31);
}

// Weighted pick over the live entries of a ref category; weight(e) <= 0 counts as 100 (fcs.def: "0 -> 100").
template <class W>
const kdata::RefEntry* pick(const kdata::RefCategory& c, std::uint64_t seed, const std::string& salt, W weight)
{
	double total = 0;
	for (const kdata::RefEntry& e : c.entries)
		if (e.v0 != kdata::kReferenceRemoved)
			total += weight(e) > 0 ? weight(e) : 100;
	if (total <= 0)
		return nullptr;
	double r = materialRoll(seed, salt) / 100.0 * total;
	const kdata::RefEntry* last = nullptr;
	for (const kdata::RefEntry& e : c.entries)
	{
		if (e.v0 == kdata::kReferenceRemoved)
			continue;
		last = &e;
		r -= weight(e) > 0 ? weight(e) : 100;
		if (r < 0)
			break;
	}
	return last;
}

const kdata::Record* partMaterialAt(const kdata::GameData& gd, const kdata::Record& part, const kdata::Record& building, std::uint64_t seed, int depth)
{
	if (const kdata::RefCategory* c = part.findRefs("material"); c && !c->entries.empty())
		return materialSpec(gd, c->entries.front().targetID, seed);
	if (depth < 3)
	{
		const kdata::RefCategory* match = part.findRefs("material match");
		if (match && materialRoll(seed, part.stringID + "/match") < part.intOr("material match chance", 100))
		{
			for (const kdata::RefEntry& e : match->entries)
				if (const kdata::Record* other = gd.find(e.targetID); other && e.v0 != kdata::kReferenceRemoved)
					return partMaterialAt(gd, *other, building, seed, depth + 1);
		}
	}
	const kdata::RefCategory* base = building.findRefs("material");
	if (base && !base->entries.empty())
	{
		const kdata::RefEntry* e = pick(*base, seed, part.stringID + "/base", [](const kdata::RefEntry&) { return 0; });
		return e ? materialSpec(gd, e->targetID, seed) : nullptr;
	}
	return nullptr;
}

} // namespace

std::uint64_t materialSeed(const std::string& s)
{
	std::uint64_t h = 1469598103934665603ULL;
	for (const unsigned char c : s)
		h = (h ^ c) * 1099511628211ULL;
	return h;
}

double materialRoll(std::uint64_t seed, const std::string& salt)
{
	return static_cast<double>(mix(seed ^ materialSeed(salt)) >> 11) * (100.0 / 9007199254740992.0);
}

const kdata::Record* materialSpec(const kdata::GameData& gd, const std::string& sid, std::uint64_t seed)
{
	const kdata::Record* r = gd.find(sid);
	for (int depth = 0; r && depth < 4; depth++)
	{
		const kdata::RefCategory* c = r->findRefs("material");
		if (!c || c->entries.empty())
			return r;
		const kdata::RefEntry* e = pick(*c, seed, sid, [](const kdata::RefEntry& x) { return x.v0; });
		r = e ? gd.find(e->targetID) : nullptr;
	}
	return r;
}

const kdata::Record* partMaterial(const kdata::GameData& gd, const kdata::Record& part, const kdata::Record& building, std::uint64_t seed)
{
	return partMaterialAt(gd, part, building, seed, 0);
}

} // namespace kworld
