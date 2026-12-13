#include "world/buildings.hpp"

#include <chrono>
#include <cmath>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <tuple>
#include <unordered_map>

#include "kdata/format.hpp"
#include "kworld/buildingparts.hpp"
#include "kworld/collision.hpp"
#include "kworld/coords.hpp"
#include "kworld/features.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/heightmap.hpp"
#include "kworld/loadorder.hpp"
#include "kworld/zones.hpp"
#include "world/plants.hpp"
#include "world/meshclip.hpp"
#include "world/madewalldraw.hpp"
#include "app/userdirs.hpp"
#include "assets/ogremesh.hpp"
#include "assets/resources.hpp"

namespace
{

uint64_t mix(uint64_t h)
{
	h ^= h >> 30; h *= 0xbf58476d1ce4e5b9ULL;
	h ^= h >> 27; h *= 0x94d049bb133111ebULL;
	return h ^ (h >> 31);
}

uint64_t hashString(const std::string& s)
{
	uint64_t h = 1469598103934665603ULL;
	for (const unsigned char c : s) { h = (h ^ c) * 1099511628211ULL; }
	return h;
}

// Uniform 0..100, deterministic in (seed, salt).
double roll(uint64_t seed, const std::string& salt) { return (double)(mix(seed ^ hashString(salt)) >> 11) * (100.0 / 9007199254740992.0); }

// Weighted pick over the live entries of a ref category; weight(e) <= 0 counts as 100 (fcs.def: "0 -> 100").
template <class W>
const kdata::RefEntry* pick(const kdata::RefCategory& c, uint64_t seed, const std::string& salt, W weight)
{
	double total = 0;
	for (const kdata::RefEntry& e : c.entries) { if (e.v0 != kdata::kReferenceRemoved) { total += weight(e) > 0 ? weight(e) : 100; } }
	if (total <= 0) { return nullptr; }
	double r = roll(seed, salt) / 100.0 * total;
	const kdata::RefEntry* last = nullptr;
	for (const kdata::RefEntry& e : c.entries)
	{
		if (e.v0 == kdata::kReferenceRemoved) { continue; }
		last = &e;
		r -= weight(e) > 0 ? weight(e) : 100;
		if (r < 0) { break; }
	}
	return last;
}

float transformAt(const std::array<std::byte, 28>& t, int i)	// x y z qw qx qy qz
{
	float v;
	memcpy(&v, t.data() + 4 * i, 4);
	return v;
}

// A record's EFFECT instances (BUILDING_PART / BUILDING / MAP_FEATURES): appended to `out`, range returned. The EFFECT record names the
// ParticleUniverse script (`particle system`, its `system` name), its type and whether the weather wind drives it; the instance carries
// the local transform. The instance list has no category name, exactly like `lights`.
void readEffectDefs(const kdata::GameData& gd, const kdata::Record& rec, std::vector<EffectDef>& out, uint32_t& first, uint32_t& count)
{
	static const int effectType = kworld::itemTypeByName("EFFECT");
	first = (uint32_t)out.size();
	count = 0;
	for (const kdata::Instance& in : rec.instances)
	{
		const kdata::Record* r = gd.find(in.targetStringID);
		if (!r || r->type != effectType) { continue; }
		EffectDef e;
		e.script = r->stringOr("particle system");
		if (e.script.empty()) { continue; }
		e.type = r->intOr("type", 0);
		e.windAffected = r->boolOr("wind affected", false);
		for (int k = 0; k < 3; k++) { e.pos[k] = transformAt(in.transform, k); }
		for (int k = 0; k < 4; k++) { e.quat[k] = transformAt(in.transform, 3 + k); }
		out.push_back(e);
		count++;
	}
}

// A record's LIGHT instances (BUILDING records only in practice: the campfire and Holy torch lights). Same fields as the part lights;
// kept separate because these positions are in the building frame, not a part's. Read now; drawn in slice 2.
void readOwnLights(const kdata::GameData& gd, const kdata::Record& rec, std::vector<LightDef>& out, uint32_t& first, uint32_t& count)
{
	static const int lightType = kworld::itemTypeByName("LIGHT");
	first = (uint32_t)out.size();
	count = 0;
	for (const kdata::Instance& in : rec.instances)
	{
		const kdata::Record* r = gd.find(in.targetStringID);
		if (!r || r->type != lightType) { continue; }
		const float w = transformAt(in.transform, 3), x = transformAt(in.transform, 4), y = transformAt(in.transform, 5), z = transformAt(in.transform, 6);
		const int rgb = r->intOr("diffuse", 0xffffff);
		const float pi = 3.14159265f;
		LightDef l = { { transformAt(in.transform, 0), transformAt(in.transform, 1), transformAt(in.transform, 2) },
			{ -2 * (x * y - w * z), -(1 - 2 * (x * x + z * z)), -2 * (y * z + w * x) },
			{ ((rgb >> 16) & 255) / 255.0f, ((rgb >> 8) & 255) / 255.0f, (rgb & 255) / 255.0f },
			r->floatOr("brightness", 1.0f), r->floatOr("variance", 0.0f), r->floatOr("radius", 100.0f),
			std::cos(r->floatOr("inner", 0.0f) * pi / 360), std::cos(r->floatOr("outer", 0.0f) * pi / 360), r->floatOr("falloff", 1.0f),
			r->intOr("type", 0) == 1, r->intOr("effect", 0) };
		out.push_back(l);
		count++;
	}
}

struct Resolver
{
	const kdata::GameData& gd;
	BuildingSet& out;
	std::map<std::tuple<std::string, std::string, float, float, int, float, float, float, bool, int, int, float, bool, float, float, float, float, float, float, int, int, bool, bool, bool, int, bool, bool, float, int, uint32_t, uint32_t>, uint32_t> partIds;
	std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> partLights;	// part record stringID -> its range in BuildingSet::lights
	std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> partEffects;	// part record stringID -> its range in BuildingSet::effects
	int kind = 0;		// BuildingPartDef::kind of the parts being added
	int parentFloor = 0;	// `building floor` of the enclosing part
	bool ruined = false;	// a ruined placement (its squad template's `building ruined`, as kworld's placementRuined): parts use `destroyed mesh`

	int floorOf(const kdata::Record& part) const { return std::clamp(std::max(parentFloor, part.intOr("building floor", 0)), 0, 3); }

	// MATERIAL_SPEC (collection: one weighted pick, val1 = weight) -> final spec record, or null.
	const kdata::Record* spec(const std::string& sid, uint64_t seed) const
	{
		const kdata::Record* r = gd.find(sid);
		for (int depth = 0; r && depth < 4; depth++)
		{
			const kdata::RefCategory* c = r->findRefs("material");
			if (!c || c->entries.empty()) { return r; }
			const kdata::RefEntry* e = pick(*c, seed, sid, [](const kdata::RefEntry& x) { return x.v0; });
			r = e ? gd.find(e->targetID) : nullptr;
		}
		return r;
	}

	// The material spec a part uses: part.material, else `material match`, else the base BUILDING's `material` (BUILDING_MATERIALS.md).
	const kdata::Record* partMaterial(const kdata::Record& part, const kdata::Record& building, uint64_t seed, int depth = 0) const
	{
		if (const kdata::RefCategory* c = part.findRefs("material"); c && !c->entries.empty()) { return spec(c->entries.front().targetID, seed); }
		if (depth < 3)
		{
			const kdata::RefCategory* match = part.findRefs("material match");
			if (match && roll(seed, part.stringID + "/match") < part.intOr("material match chance", 100))
			{
				for (const kdata::RefEntry& e : match->entries)
				{
					if (const kdata::Record* other = gd.find(e.targetID); other && e.v0 != kdata::kReferenceRemoved) { return partMaterial(*other, building, seed, depth + 1); }
				}
			}
		}
		const kdata::RefCategory* base = building.findRefs("material");
		if (base && !base->entries.empty())
		{
			const kdata::RefEntry* e = pick(*base, seed, part.stringID + "/base", [](const kdata::RefEntry&) { return 0; });
			return e ? spec(e->targetID, seed) : nullptr;
		}
		return nullptr;
	}

	float base[3] = {};	// summed offsets of the enclosing parts (a nested part sits in its parent's frame; parent rotation is ignored, except a wind aim)
	int nonMesh = 0;	// inside a part whose `phs or mesh` is not a .mesh: the original builds no Footprint below it (FUN_1407e5f80, kenshi-5awtn.11); the draw still walks on
	bool aiming = false;	// inside a wind-aimed part (rotation function 4): its children turn with it (the windmill heads' rotors)
	float aimPivot[3] = {};
	float aimSpeed = 0;	// the wind-aimed part's `rotation speed max`

	// The part's own offset X/Y/Z; zero for position markers, whose offset marks a standing spot.
	static void own(const kdata::Record& part, float out[3])
	{
		const bool marker = part.boolOr("is for position marker", false);
		out[0] = marker ? 0.0f : part.floatOr("offset X", 0.0f);
		out[1] = marker ? 0.0f : part.floatOr("offset Y", 0.0f);
		out[2] = marker ? 0.0f : part.floatOr("offset Z", 0.0f);
	}

	// A part record's `lights` (its LIGHT instances), read once per record.
	std::pair<uint32_t, uint32_t> lightsOf(const kdata::Record& part)
	{
		static const int lightType = kworld::itemTypeByName("LIGHT");
		auto [it, fresh] = partLights.emplace(part.stringID, std::make_pair((uint32_t)out.lights.size(), 0u));
		if (!fresh) { return it->second; }
		for (const kdata::Instance& in : part.instances)
		{
			const kdata::Record* r = gd.find(in.targetStringID);
			if (!r || r->type != lightType) { continue; }
			const float w = transformAt(in.transform, 3), x = transformAt(in.transform, 4), y = transformAt(in.transform, 5), z = transformAt(in.transform, 6);
			const int rgb = r->intOr("diffuse", 0xffffff);
			const float pi = 3.14159265f;
			LightDef l = { { transformAt(in.transform, 0), transformAt(in.transform, 1), transformAt(in.transform, 2) },
				{ -2 * (x * y - w * z), -(1 - 2 * (x * x + z * z)), -2 * (y * z + w * x) },
				{ ((rgb >> 16) & 255) / 255.0f, ((rgb >> 8) & 255) / 255.0f, (rgb & 255) / 255.0f },
				r->floatOr("brightness", 1.0f), r->floatOr("variance", 0.0f), r->floatOr("radius", 100.0f),
				std::cos(r->floatOr("inner", 0.0f) * pi / 360), std::cos(r->floatOr("outer", 0.0f) * pi / 360), r->floatOr("falloff", 1.0f),
				r->intOr("type", 0) == 1, r->intOr("effect", 0) };
			out.lights.push_back(l);
			it->second.second++;
		}
		return it->second;
	}

	// A part record's `effects` (its EFFECT instances), read once per record like lightsOf.
	std::pair<uint32_t, uint32_t> effectsOf(const kdata::Record& part)
	{
		auto [it, fresh] = partEffects.emplace(part.stringID, std::make_pair((uint32_t)out.effects.size(), 0u));
		if (!fresh) { return it->second; }
		uint32_t first = 0, count = 0;
		readEffectDefs(gd, part, out.effects, first, count);
		it->second = { first, count };
		return it->second;
	}

	// EFFECT / LIGHT instances on a BUILDING record (Campfire/Cooking Pit effects, campfire + Holy torch lights). Read per placement:
	// the instances are few and part-cached effects keep the common path cheap.
	std::pair<uint32_t, uint32_t> ownEffectsOf(const kdata::Record& rec)
	{
		uint32_t first = 0, count = 0;
		readEffectDefs(gd, rec, out.effects, first, count);
		return { first, count };
	}

	std::pair<uint32_t, uint32_t> ownLightsOf(const kdata::Record& rec)
	{
		uint32_t first = 0, count = 0;
		readOwnLights(gd, rec, out.ownLights, first, count);
		return { first, count };
	}

	// The record's use nodes (kenshi-2g4v): `is node`, `node type` 4 instances, as kworld's collision and the sim's routines read them
	std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> recNodes;
	std::pair<uint32_t, uint32_t> nodesOf(const kdata::Record& rec)
	{
		const auto it = recNodes.find(rec.stringID);
		if (it != recNodes.end()) { return it->second; }
		const uint32_t first = (uint32_t)out.nodes.size();
		for (const kdata::Instance& in : rec.instances)
		{
			const kdata::Record* node = in.targetStringID.empty() ? nullptr : gd.find(in.targetStringID);
			if (!node || !node->boolOr("is node", false) || node->intOr("node type", 1) != 4) { continue; }
			BuildingSet::Node n;
			for (int k = 0; k < 3; k++) { n.pos[k] = transformAt(in.transform, k); }
			for (int k = 0; k < 4; k++) { n.quat[k] = transformAt(in.transform, 3 + k); }
			out.nodes.push_back(n);
		}
		return recNodes[rec.stringID] = { first, (uint32_t)out.nodes.size() - first };
	}

	// The first functionality's `animation` ANIMATION name (the sim's routines::functionClip), as an index in BuildingSet::animNames
	uint32_t animationOf(const kdata::Record& rec)
	{
		const kdata::RefCategory* functionality = rec.findRefs("functionality");
		for (size_t i = 0; functionality && i < functionality->entries.size(); i++)
		{
			const kdata::Record* function = gd.find(functionality->entries[i].targetID);
			const kdata::RefCategory* clip = function ? function->findRefs("animation") : nullptr;
			for (size_t k = 0; clip && k < clip->entries.size(); k++)
			{
				if (clip->entries[k].v0 == kdata::kReferenceRemoved) { continue; }
				const kdata::Record* animation = gd.find(clip->entries[k].targetID);
				if (animation && !animation->name.empty())
				{
					const auto f = std::find(out.animNames.begin(), out.animNames.end(), animation->name);
					if (f != out.animNames.end()) { return (uint32_t)(f - out.animNames.begin()); }
					out.animNames.push_back(animation->name);
					return (uint32_t)out.animNames.size() - 1;
				}
			}
		}
		return 0;
	}

	// A cage: a functionality whose `function` is 8 (the sim's routines::kFunctionCage; a Prisoner Cage, or a cage piece of a Slave Shop, Police Station, Prison or Faction HQ layout)
	// A cage whose function-8 functionality has `occupant selection` (BUILDING_FUNCTIONALITY bool, default false): the sim's functionalityFlag(function 8, "occupant selection")
	bool occupantSelection(const kdata::Record& rec)
	{
		const kdata::RefCategory* functionality = rec.findRefs("functionality");
		for (size_t i = 0; functionality && i < functionality->entries.size(); i++)
		{
			const kdata::Record* function = gd.find(functionality->entries[i].targetID);
			if (function && function->intOr("function", 0) == 8 && function->boolOr("occupant selection", false)) { return true; }
		}
		return false;
	}

	bool isCage(const kdata::Record& rec)
	{
		const kdata::RefCategory* functionality = rec.findRefs("functionality");
		for (size_t i = 0; functionality && i < functionality->entries.size(); i++)
		{
			const kdata::Record* function = gd.find(functionality->entries[i].targetID);
			if (function && function->intOr("function", 0) == 8) { return true; }
		}
		return false;
	}

	// MATERIAL_SPEC `tile X` / `tile Y`, which scale the mesh UVs (mesh.glsl v_uv = texcoord0 * tile.xy). A 0 is not a collapse: the only three
	// records that say a zero tile are hanging lamps (indoor_lamp1 behind the Ceiling Lamp, Indoor_GAS LAMP, Old-World_Flouresc-Light, all tile Y 0)
	// and the original draws their shade from the whole texture, not a single texel row (kenshi-k16.2.203.1). 0 reads as 1, as the light bake
	// takes it (WorldBuildings::bakeProbes).
	static float tileOf(const kdata::Record& m, const char* field)
	{
		const float v = m.floatOr(field, 1.0f);
		return v > 0.0f ? v : 1.0f;
	}

	void addPart(const kdata::Record& part, const kdata::Record& building, uint64_t seed, std::vector<uint32_t>& into)
	{
		std::string mesh = part.fileOr("phs or mesh");
		if (ruined)	// GAMEDATA_SCHEMA `destroyed mesh`: "Ground floor will use normal mesh if blank. Upper floors will be removed if blank."
		{
			const std::string& destroyed = part.fileOr("destroyed mesh");
			if (!destroyed.empty()) { mesh = destroyed; }
			else if (floorOf(part) >= 1) { return; }
		}
		std::string lowered = mesh;
		for (char& c : lowered) { c = (char)tolower((unsigned char)c); }
		const auto endsWith = [&](const char* tail) { const size_t n = strlen(tail); return lowered.size() >= n && lowered.compare(lowered.size() - n, n, tail) == 0; };
		if (!endsWith(".mesh") || endsWith("nodemarker.mesh")) { return; }	// nodemarker: the editor's white dummy on spawn / light / use nodes
		const kdata::Record* m = partMaterial(part, building, seed);
		BuildingPartDef d;
		d.mesh = mesh;
		if (m)
		{
			d.texture = m->fileOr("texture map");
			d.tileX = tileOf(*m, "tile X");
			d.tileY = tileOf(*m, "tile Y");
			d.materialType = m->intOr("material type", 0);
			d.normal = m->fileOr("normal map");	// the lit normal (objects.hlsl); its alpha: ALPHA / FOLIAGE cut, EMISSIVE glow
			if (d.materialType == 3) { d.texture2 = m->fileOr("texture map 2"); d.normal2 = m->fileOr("normal map 2"); }
		}
		own(part, d.offset);
		d.marker = part.boolOr("is for position marker", false);
		d.rotFunction = part.intOr("rotation function", 0);
		d.rotAxis = part.intOr("rotation axis", 1);
		const float lo = part.floatOr("rotation speed min", 0.0f), hi = part.floatOr("rotation speed max", 0.0f);
		d.rotSpeed = std::fabs(hi) >= std::fabs(lo) ? hi : lo;
		if (d.marker) { d.offset[0] = d.offset[1] = d.offset[2] = 0; }
		for (int k = 0; k < 3; k++) { d.offset[k] += base[k]; }
		d.aimed = aiming || d.rotFunction == 4;
		for (int k = 0; k < 3; k++) { d.aimPivot[k] = aiming ? aimPivot[k] : d.rotFunction == 4 ? d.offset[k] : 0.0f; }
		d.aimSpeed = aiming ? aimSpeed : d.rotFunction == 4 ? hi : 0.0f;
		if (d.rotFunction == 3)
		{
			d.windMin = part.floatOr("wind speed rotation min", 0.0f);
			d.windMax = part.floatOr("wind speed rotation max", 0.0f);
		}
		d.kind = kind;
		d.interior = kind == 1 || kind == 3;	// the exe's INTERIOR material: interior parts and interior-layout furniture (objects.hlsl dustAmount.y)
		d.floor = ruined ? 0 : floorOf(part);	// a ruin has no upper floor to slice: its destroyed walls (an upper-floor part's `destroyed mesh`) stand on floor 0
		d.blackCap = kind == 0 && lowered.find("black", lowered.find_last_of("/\\") + 1) != std::string::npos;	// the file name, not a directory (buildings/blackmarket/)
		d.sign = kind == 0 && (lowered.find("/signs/") != std::string::npos || lowered.find("\\signs\\") != std::string::npos || lowered.find("misc/signboard") != std::string::npos);
		d.stairs = part.boolOr("is stairs", false);
		d.pathMode = building.intOr("path mode", 2);
		d.walkable = (kind == 0 || kind == 1) && building.intOr("path mode", 2) == 3 && !part.boolOr("is unwalkable roof", false) && !part.boolOr("passable", false) && !part.boolOr("no collision", false);
		d.carve = kind == 2 && !building.boolOr("interior terrain", false);
		d.affectsFootprint = nonMesh == 0 && part.boolOr("affects footprint", false);
		d.aboveGround = part.boolOr("above ground", false);
		d.footprintVertical = part.floatOr("footprint vertical", 0.0f);
		d.groundType = part.intOr("ground type", 0);
		std::tie(d.firstLight, d.lightCount) = lightsOf(part);
		std::tie(d.firstEffect, d.effectCount) = effectsOf(part);
		const auto key = std::make_tuple(d.mesh, d.texture, d.tileX, d.tileY, d.materialType, d.offset[0], d.offset[1], d.offset[2], d.marker, d.rotFunction, d.rotAxis, d.rotSpeed, d.aimed, d.aimPivot[0], d.aimPivot[1], d.aimPivot[2], d.aimSpeed, d.windMin, d.windMax, d.kind, d.floor, d.stairs, d.walkable, d.carve, d.pathMode, d.affectsFootprint, d.aboveGround, d.footprintVertical, d.groundType,
			d.lightCount ? d.firstLight : 0u, d.effectCount ? d.firstEffect : 0u);
		auto [it, fresh] = partIds.emplace(key, (uint32_t)out.parts.size());
		if (fresh) { out.parts.push_back(d); }
		into.push_back(it->second);
	}

	// A ground item's part (BuildingSet::items): the mesh at the item's origin, no offset; false when the record has no drawable mesh.
	bool addItem(const kdata::Record& item, bool groundOnly, std::vector<uint32_t>& into)
	{
		std::string mesh = item.fileOr("ground mesh");
		if (mesh.empty() && !groundOnly) { mesh = item.fileOr("mesh"); }
		if (mesh.empty()) { return false; }
		BuildingPartDef d;
		d.mesh = mesh;
		d.limb = item.intOr("item function", 0) == 0x11;	// a severed limb: SeveredLimbItem binds the item's texture, normal and color maps
		const kdata::RefCategory* c = item.findRefs("material");
		if (const kdata::Record* m = c && !c->entries.empty() ? spec(c->entries.front().targetID, hashString(item.stringID)) : nullptr)
		{
			d.texture = m->fileOr("texture map");
			d.materialType = m->intOr("material type", 0);
			d.normal = m->fileOr("normal map");
			if (d.limb) { d.colorMap = m->fileOr("color map"); }
		}
		into.push_back((uint32_t)out.parts.size());
		out.parts.push_back(d);
		return true;
	}

	// The parts a BUILDING (or door, furniture target) shows at world (x, z): kworld's pick, the same call the sim's collision makes
	// (the original's x/z-seeded rand, kenshi-k16.2.404). `seed` only feeds the material rolls.
	void collect(const kdata::Record& owner, const kdata::Record& building, uint64_t seed, float x, float z, kworld::PartStage stage, std::vector<uint32_t>& into)
	{
		const std::vector<kworld::PickedPart> picks = kworld::selectBuildingPartTree(gd, owner, x, z, stage);
		size_t at = 0;
		walk(picks, at, 0, building, seed, into);
	}

	// The picks at `depth` from `at` on, each followed by the deeper picks that belong to it (pre-order).
	void walk(const std::vector<kworld::PickedPart>& picks, size_t& at, int depth, const kdata::Record& building, uint64_t seed, std::vector<uint32_t>& into)
	{
		while (at < picks.size() && picks[at].depth == depth)
		{
			const std::string& id = picks[at++].id;
			include(id, building, seed, into, picks, at, depth);
		}
	}

	void include(const std::string& sid, const kdata::Record& building, uint64_t seed, std::vector<uint32_t>& into, const std::vector<kworld::PickedPart>& picks, size_t& at, int depth)
	{
		const kdata::Record* part = gd.find(sid);
		if (!part) { return; }
		addPart(*part, building, seed, into);
		std::string lowMesh = part->fileOr("phs or mesh");
		for (char& c : lowMesh) { c = (char)tolower((unsigned char)c); }
		const bool meshPart = lowMesh.size() >= 5 && lowMesh.compare(lowMesh.size() - 5, 5, ".mesh") == 0;
		nonMesh += !meshPart;
		float o[3];
		own(*part, o);
		for (int k = 0; k < 3; k++) { base[k] += o[k]; }
		const int savedFloor = parentFloor;
		parentFloor = floorOf(*part);
		const bool savedAiming = aiming;
		const float savedPivot[3] = { aimPivot[0], aimPivot[1], aimPivot[2] }, savedSpeed = aimSpeed;
		if (!aiming && part->intOr("rotation function", 0) == 4)
		{
			aiming = true;
			for (int k = 0; k < 3; k++) { aimPivot[k] = base[k]; }	// base already holds this part's own offset
			aimSpeed = part->floatOr("rotation speed max", 0.0f);
		}
		walk(picks, at, depth + 1, building, seed, into);
		nonMesh -= !meshPart;
		aiming = savedAiming;
		aimSpeed = savedSpeed;
		for (int k = 0; k < 3; k++) { aimPivot[k] = savedPivot[k]; }
		parentFloor = savedFloor;
		for (int k = 0; k < 3; k++) { base[k] -= o[k]; }
	}

	// A BUILDING's `interior` / `interior mask` list as parts of the given kind (kworld's pick; the seed resets per stage).
	void collectAll(const kdata::Record& building, kworld::PartStage stage, int partKind, uint64_t seed, float x, float z, std::vector<uint32_t>& into)
	{
		kind = partKind;
		collect(building, building, seed, x, z, stage, into);
		kind = 0;
	}
};

// Hand-placed features -> parts and instances of the same set. Each record mesh is one part (a FOLIAGE_MESH `leaves mesh` is a second,
// alpha-tested part); the placement's y is absolute, scale may be non-uniform (uniform part in `scale`, the rest in `stretch`).
void addFeatures(BuildingSet& set, const kdata::GameData& gd, const kworld::Heightmap& terrain, const std::string& dataDir)
{
	const kworld::Features features = kworld::Features::join(gd, dataDir);
	std::map<std::tuple<std::string, std::string, std::string, std::string, float, float, int, int, bool, bool>, uint32_t> partIds;
	std::vector<std::vector<uint32_t>> recordParts(features.records().size());
	for (size_t r = 0; r < features.records().size(); r++)
	{
		const bool plant = plants::isPlant(gd, features.records()[r].recordID);	// the one plant predicate (kenshi-k16.2.420.6.1)
		for (const kworld::FeatureMesh& m : features.records()[r].meshes)
		{
			BuildingPartDef d;
			d.mesh = m.mesh;
			d.texture = m.texture;
			if (uvMapped((int)m.mode)) { d.normal = m.normalMap; }	// the lit normal; its alpha: EMISSIVE the glow, FOLIAGE the cut-out mask
			if (m.mode == kworld::FeatureMode::DualTexture || m.mode == kworld::FeatureMode::DualTriplanar) { d.texture2 = m.texture2; d.normal2 = m.normalMap2; }
			d.tileX = m.tileX;
			d.tileY = m.tileY;
			d.featureMode = (int)m.mode;
			d.alphaCut = m.alphaThreshold;
			d.plant = plant;	// hand-placed plants bend too (mesh.glsl inst_vs), and the occluder fade exempts them
			d.leavesPart = m.leaves;
			d.localCoords = features.records()[r].localCoordinates;
			const auto key = std::make_tuple(d.mesh, d.texture, d.normal, d.texture2, d.tileX, d.tileY, d.featureMode, d.alphaCut, d.localCoords, d.plant);
			auto [it, fresh] = partIds.emplace(key, (uint32_t)set.parts.size());
			if (fresh) { set.parts.push_back(d); }
			recordParts[r].push_back(it->second);
		}
		if (plant) { for (const uint32_t id : recordParts[r]) { set.parts[id].swayMates = recordParts[r]; } }
	}
	set.featurePlacements = features.placements().size();
	set.roadFoliage = features.roadFoliage().size();
	for (const kworld::FeaturePlacement& p : features.placements())
	{
		const kworld::FeatureRecord& rec = features.records()[(size_t)p.record];
		const std::vector<uint32_t>& parts = recordParts[(size_t)p.record];
		set.featureMissing += !rec.found;
		set.featureHidden += rec.found && rec.hidden;
		const float scale = std::fmax(std::fabs(p.scaleX), std::fmax(std::fabs(p.scaleY), std::fabs(p.scaleZ)));
		const kworld::ZoneCell cell = kworld::zoneCellOf(p.x, p.z);
		if (parts.empty() || scale <= 0 || cell.x < 0 || cell.z < 0 || cell.x >= kworld::kZoneCellsPerAxis || cell.z >= kworld::kZoneCellsPerAxis) { continue; }
		BuildingInstance b;
		b.feature = true;
		b.x = p.x; b.y = p.y; b.z = p.z;
		if (p.rotationFinite()) { b.qw = (float)p.qw; b.qx = (float)p.qx; b.qy = (float)p.qy; b.qz = (float)p.qz; }
		b.scale = scale;
		b.stretch[0] = p.scaleX / scale; b.stretch[1] = p.scaleY / scale; b.stretch[2] = p.scaleZ / scale;
		b.ground = (float)terrain.height(p.x, p.z);
		b.firstPart = (uint32_t)set.partRefs.size();
		b.partCount = (uint32_t)parts.size();
		for (const uint32_t id : parts) { set.partRefs.push_back(id); }
		if (const kdata::Record* frec = gd.find(p.recordID))
		{
			uint32_t first = 0, count = 0;
			readEffectDefs(gd, *frec, set.effects, first, count);	// the four MAP_FEATURES storm/steam systems
			b.firstEffect = first; b.effectCount = count;
			readOwnLights(gd, *frec, set.ownLights, first, count);
			b.firstOwnLight = first; b.ownLightCount = count;
		}
		set.featureModes[(int)set.parts[parts[0]].featureMode]++;
		set.cells[kworld::zoneIndexOf(cell)].push_back((uint32_t)set.instances.size());
		set.instances.push_back(b);
		set.featureInstances++;
	}
}

// ---- interiors (docs/reference/INTERIORS.md) ----

std::vector<std::byte> readBytes(const std::string& path)
{
	std::ifstream in(path, std::ios::binary | std::ios::ate);
	if (!in) { throw std::runtime_error("cannot open " + path); }
	std::vector<std::byte> bytes((size_t)in.tellg());
	in.seekg(0);
	in.read((char*)bytes.data(), (std::streamsize)bytes.size());
	return bytes;
}

template <class F>
void parallelFor(size_t n, F f)
{
	std::atomic<size_t> next{ 0 };
	std::vector<std::future<void>> workers;
	for (int t = 0; t < 6; t++) { workers.push_back(std::async(std::launch::async, [&] { for (size_t i; (i = next++) < n;) { f(i); } })); }
	for (std::future<void>& w : workers) { w.get(); }
}

struct LayoutItem
{
	std::string id, target;
	float pos[3], quat[4];		// building-local position; rotation w, x, y, z
	int floor;			// state int `floor`, -1 if the state has none
	uint32_t index;			// the instance's position in the collection, every entry counted (the wire's container `piece`, SIMLINK kind 3 tail)
};

// interiors.level of the four layers in load order: collection sid `<building sid>-<layout name>` -> its furniture. A later layer's collection replaces an
// earlier one of the same sid (410 distinct sids, 71 in more than one layer). `EXT-<building sid>-<exterior layout name>` collections are the outside
// dressing (signs), joined the same way.
std::unordered_map<std::string, std::vector<LayoutItem>> loadLayouts(const std::string& dataDir)
{
	static const char* const layers[] = { "", "Newwworld/", "Dialogue/", "rebirth/" };
	const int collectionType = kworld::itemTypeByName("INSTANCE_COLLECTION"), stateType = kworld::itemTypeByName("GAMESTATE_BUILDING");
	kdata::File files[4];
	parallelFor(4, [&](size_t i)
	{
		const std::string path = dataDir + "/newland/leveldata/" + layers[i] + "interiors.level";
		files[i] = kdata::parse(readBytes(path), "interiors.level");
	});
	// The four layers overlay each other the way the sim's own loader does (kdata::GameData::apply: a later layer's collection merges into the earlier one by
	// instance id, new ids append, an empty target deletes), so a piece's index in the merged list is the sim's (the wire's container / machine `piece`;
	// kenshi-95j9: replacing the collection dropped 43 entries of one Slaver building and renumbered the rest).
	kdata::GameData merged;
	for (kdata::File& f : files) { merged.apply(std::move(f)); }
	std::unordered_map<std::string, std::vector<LayoutItem>> out;
	for (const kdata::Record* rp : merged.byType(collectionType))
	{
		const kdata::Record& r = *rp;
		if (r.instances.empty()) { continue; }
		std::vector<LayoutItem>& items = out[r.stringID];
		for (size_t n = 0; n < r.instances.size(); n++)
		{
			const kdata::Instance& in = r.instances[n];
			if (in.targetStringID.empty()) { continue; }
			LayoutItem it = { in.id, in.targetStringID, { transformAt(in.transform, 0), transformAt(in.transform, 1), transformAt(in.transform, 2) },
				{ transformAt(in.transform, 3), transformAt(in.transform, 4), transformAt(in.transform, 5), transformAt(in.transform, 6) }, -1, (uint32_t)n };
			const kdata::Record* st = in.states.empty() ? nullptr : merged.find(in.states.front());
			if (st && st->type == stateType) { if (const kdata::FieldInt* fl = st->findInt("floor")) { it.floor = fl->value; } }
			items.push_back(std::move(it));
		}
	}
	return out;
}

// "<zone file path>\n<placement instance id>" -> its `interior layout name` and `exterior layout name`, via the placement's first state, a
// GAMESTATE_BUILDING record of the same zone file. Only placements with a non-empty name are kept (the other may be empty). The zone files are parsed a
// second time here (kworld's ZoneFile drops the records).
struct LayoutNames { std::string interior, exterior; };
std::unordered_map<std::string, LayoutNames> loadLayoutNames(const kworld::Zones& zones)
{
	const int buildingList = kworld::itemTypeByName("INSTANCE_COLLECTION"), stateType = kworld::itemTypeByName("GAMESTATE_BUILDING");
	std::vector<std::unordered_map<std::string, LayoutNames>> perFile(zones.files().size());
	parallelFor(zones.files().size(), [&](size_t i)
	{
		const kworld::ZoneFile& zf = zones.files()[i];
		if (zf.placementCount == 0) { return; }
		const kdata::File f = kdata::parse(readBytes(zf.path), "zone");
		std::unordered_map<std::string, LayoutNames> names;
		for (const kdata::Record& r : f.records)
		{
			if (r.type != stateType) { continue; }
			const kdata::FieldString* in = r.findString("interior layout name");
			const kdata::FieldString* ex = r.findString("exterior layout name");
			LayoutNames n{ in ? in->value : "", ex ? ex->value : "" };
			if (!n.interior.empty() || !n.exterior.empty()) { names[r.stringID] = std::move(n); }
		}
		if (names.empty()) { return; }
		for (const kworld::ZoneInstance& zi : zf.instances)
		{
			if (zi.recordType != buildingList || zi.collectionID != "0-buildinglist" || zi.kind != kworld::ZoneInstanceKind::Placement || zi.states.empty()) { continue; }
			if (const auto n = names.find(zi.states.front()); n != names.end()) { perFile[i][zi.instanceID] = n->second; }
		}
	});
	std::unordered_map<std::string, LayoutNames> out;
	for (size_t i = 0; i < perFile.size(); i++) { for (const auto& [id, name] : perFile[i]) { out[zones.files()[i].path + "\n" + id] = name; } }
	return out;
}

void rotateBy(const float q[4], const double v[3], double out[3])	// q = w x y z
{
	const double ux = q[1], uy = q[2], uz = q[3], w = q[0];
	const double cx = uy * v[2] - uz * v[1] + w * v[0], cy = uz * v[0] - ux * v[2] + w * v[1], cz = ux * v[1] - uy * v[0] + w * v[2];
	out[0] = v[0] + 2 * (uy * cz - uz * cy);
	out[1] = v[1] + 2 * (uz * cx - ux * cz);
	out[2] = v[2] + 2 * (ux * cy - uy * cx);
}

// The furniture of one placed building: each layout item is a BUILDING placed in the building's local frame (the same mesh frame as the parts: a floor part
// at y 182 holds furniture at y 182, verified on the Outpost s-III), so its world transform is the building's composed with the item's.
// exterior: an `EXT-` layout (signs): shell parts (kind 0) in the building cells, drawn at the building's range, not only near the camera as furniture is.
void addFurniture(BuildingSet& set, Resolver& rs, const kdata::GameData& gd, const kworld::PlacedInstance& p, uint32_t parent, uint64_t key, const std::vector<LayoutItem>& items, bool exterior)
{
	const BuildingInstance pb = set.instances[parent];
	const float pq[4] = { pb.qw, pb.qx, pb.qy, pb.qz };
	for (const LayoutItem& it : items)
	{
		const kdata::Record* target = gd.find(it.target);
		if (!target) { continue; }
		std::vector<uint32_t> chosen;
		rs.kind = exterior ? 0 : 3;
		// the furniture piece is its own Building: its pick is seeded from its own world x/z
		const double local[3] = { it.pos[0] * pb.scale, it.pos[1] * pb.scale, it.pos[2] * pb.scale };
		double rot[3];
		rotateBy(pq, local, rot);
		rs.collect(*target, *target, hashString(p.instanceID + "/" + it.id), (float)(pb.x + rot[0]), (float)(pb.z + rot[2]), kworld::PartStage::Exterior, chosen);
		rs.kind = 0;
		// A piece with no geometry (a use-node marker, a chair record with no mesh) is still a piece: the wire names it (container / machine tail) and its nodes place a body.
		// It is an instance with no parts, in no draw cell.
		if (chosen.empty()) { set.furnitureNoGeometry++; }
		BuildingInstance f;
		f.x = pb.x + rot[0]; f.y = pb.y + rot[1]; f.z = pb.z + rot[2];
		f.qw = pb.qw * it.quat[0] - pb.qx * it.quat[1] - pb.qy * it.quat[2] - pb.qz * it.quat[3];
		f.qx = pb.qw * it.quat[1] + pb.qx * it.quat[0] + pb.qy * it.quat[3] - pb.qz * it.quat[2];
		f.qy = pb.qw * it.quat[2] - pb.qx * it.quat[3] + pb.qy * it.quat[0] + pb.qz * it.quat[1];
		f.qz = pb.qw * it.quat[3] + pb.qx * it.quat[2] - pb.qy * it.quat[1] + pb.qz * it.quat[0];
		f.scale = target->floatOr("scale", 1.0f) * pb.scale;
		f.ground = pb.ground;
		f.parent = (int32_t)parent;
		// the wire's container tail names an interior piece by this pair (SIMLINK kind 3 tail); an exterior piece's index is another collection's
		f.key = exterior ? 0 : key;
		f.piece = it.index;
		f.floor = (int8_t)std::clamp(it.floor, -1, 3);
		f.ceiling = target->boolOr("ceiling placement", false);
		std::tie(f.firstEffect, f.effectCount) = rs.ownEffectsOf(*target);	// a Campfire placed by a layout
		std::tie(f.firstOwnLight, f.ownLightCount) = rs.ownLightsOf(*target);
		std::tie(f.firstNode, f.nodeCount) = rs.nodesOf(*target);
		f.animation = rs.animationOf(*target);
		if (!exterior && rs.isCage(*target))
		{
			f.cageKey = key;
			set.cageSlots[key]++;
			if (rs.occupantSelection(*target)) { set.cageOccupantKeys.insert(key); }
			const auto at = std::find(set.names.begin(), set.names.end(), target->name);
			f.cageName = (uint32_t)(at - set.names.begin());
			if (at == set.names.end()) { set.names.push_back(target->name); }
		}
		f.firstPart = (uint32_t)set.partRefs.size();
		f.partCount = (uint32_t)chosen.size();
		for (const uint32_t id : chosen) { set.partRefs.push_back(id); }
		if (chosen.empty()) { set.meshless.push_back(f); set.furnitureInstances++; continue; }	// numbered after every drawn instance (loadBuildings)
		if (f.cageKey) { set.cagePieces.push_back((uint32_t)set.instances.size()); }
		(exterior ? set.cells : set.interiorCells)[kworld::zoneIndexOf(kworld::zoneCellOf(f.x, f.z))].push_back((uint32_t)set.instances.size());
		set.instances.push_back(f);
		set.furnitureInstances++;
	}
}

}

namespace
{
struct Seen { const kworld::PlacedInstance* p; uint32_t index; bool mask; };

// kenshi-k16.2.565 (user 2026-12-08 via kenshi-ffmi.92: "Any outside building that tries to exist inside 'interrior space', should get chopped up and
// culled. No navmesh, no art."): the art half. For each building with an interior mask, every OTHER placed building whose DRAWN mesh has a triangle piece
// inside the mask's hull gets its own copy of its parts (BuildingPartDef::clipSet), whose meshes WorldBuildings cuts at the hull's planes when it decodes
// them. The hull is built from this placement's own mask (the mask parts are picked per placement, by its x/z), so a record's variants each get their own.
// Does any triangle (9 floats each) have a piece inside the hull (n . p <= d for every plane)? Each is cut by the planes one after the other.
bool reaches(const std::vector<std::array<float, 4>>& planes, const std::vector<double>& tris, const float mn[3], const float mx[3])
{
	for (size_t t = 0; t + 8 < tris.size(); t += 9)
	{
		const double* v = &tris[t];
		bool out = false;
		for (int a = 0; a < 3 && !out; a++) { out = (v[a] < mn[a] && v[3 + a] < mn[a] && v[6 + a] < mn[a]) || (v[a] > mx[a] && v[3 + a] > mx[a] && v[6 + a] > mx[a]); }
		for (size_t i = 0; i < planes.size() && !out; i++)
		{
			const std::array<float, 4>& pl = planes[i];
			out = true;
			for (int c = 0; c < 3 && out; c++) { out = pl[0] * v[c * 3] + pl[1] * v[c * 3 + 1] + pl[2] * v[c * 3 + 2] > pl[3]; }
		}
		if (out) { continue; }
		std::vector<std::array<double, 3>> poly = { { v[0], v[1], v[2] }, { v[3], v[4], v[5] }, { v[6], v[7], v[8] } };
		for (const std::array<float, 4>& pl : planes)
		{
			std::vector<std::array<double, 3>> next;
			for (size_t i = 0; i < poly.size(); i++)
			{
				const auto& a = poly[i];
				const auto& b = poly[(i + 1) % poly.size()];
				const double da = pl[0] * a[0] + pl[1] * a[1] + pl[2] * a[2] - pl[3], db = pl[0] * b[0] + pl[1] * b[1] + pl[2] * b[2] - pl[3];
				if (da <= 0) { next.push_back(a); }
				if ((da <= 0) != (db <= 0)) { const double u = da / (da - db); next.push_back({ a[0] + (b[0] - a[0]) * u, a[1] + (b[1] - a[1]) * u, a[2] + (b[2] - a[2]) * u }); }
			}
			poly = std::move(next);
			if (poly.empty()) { break; }
		}
		if (poly.size() >= 3) { return true; }
	}
	return false;
}

// How far a mesh shape departs from convex: the largest, over its triangle planes, of the smaller distance a vertex lies on either side (0 = convex).
// The hull of a shape beyond kMaxNonConvex would cover air the shape does not, so such a shape is left out of the cut (art stays: never a hole outdoors).
constexpr double kMaxNonConvex = 0.5;
double nonConvexity(const kworld::WorldShape& s)
{
	double worst = 0;
	for (size_t t = 0; t + 2 < s.indices.size(); t += 3)
	{
		const float* a = &s.vertices[s.indices[t] * 3];
		const float* b = &s.vertices[s.indices[t + 1] * 3];
		const float* c = &s.vertices[s.indices[t + 2] * 3];
		const double u[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, w[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
		const double n[3] = { u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0] };
		const double len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
		if (len < 1e-9) { continue; }
		double lo = 1e30, hi = -1e30;
		for (size_t i = 0; i + 2 < s.vertices.size(); i += 3) { const double d = (n[0] * (s.vertices[i] - a[0]) + n[1] * (s.vertices[i + 1] - a[1]) + n[2] * (s.vertices[i + 2] - a[2])) / len; lo = std::min(lo, d); hi = std::max(hi, d); }
		worst = std::max(worst, std::min(-lo, hi));
	}
	return worst;
}

bool inVolumes(const std::vector<std::vector<std::array<float, 4>>>& vols, double x, double y, double z)
{
	for (const std::vector<std::array<float, 4>>& vol : vols)
	{
		bool in = true;
		for (const std::array<float, 4>& pl : vol) { in = in && pl[0] * x + pl[1] * y + pl[2] * z <= pl[3]; }
		if (in) { return true; }
	}
	return false;
}

struct ArtMesh { bool ok = false, trisLoaded = false; float mn[3] = {}, mx[3] = {}; std::string key; std::vector<float> tris; };	// a part mesh's positions as a triangle list, in mesh units

void clipInteriors(BuildingSet& set, const kdata::GameData& gd, const std::string& dataDir, const std::vector<Seen>& seen)
{
	if (clipDisabled()) { return; }	// a dev-only comparison switch for before / after shots
	const auto t0 = std::chrono::steady_clock::now();
	// The whole result (which victim is cut at which hulls) is cached on disk (kenshi-k16.2.568). Key: the clip code's version, the load order's files (name, path,
	// size, mtime, in order), and every placed building the pass sees (id, transform, mask flag, each part's mesh path / offset / kind / stretch). A mesh or collision
	// file changed in place with its mod file untouched is not seen; delete ~/.cache/kclient/clip-pairs-v1.txt then.
	constexpr int kClipCodeVersion = 1;	// bump when the pass's rules change
	const std::filesystem::path pairsFile = std::filesystem::path(plat::userCacheDir()) / "kclient" / "clip-pairs-v1.txt";
	uint64_t keyHash = 1469598103934665603ull;
	const auto mix = [&](const void* d, size_t n) { for (size_t i = 0; i < n; i++) { keyHash = (keyHash ^ ((const unsigned char*)d)[i]) * 1099511628211ull; } };
	const auto mixStr = [&](const std::string& t) { mix(t.data(), t.size()); const char z = 0; mix(&z, 1); };
	mix(&kClipCodeVersion, sizeof kClipCodeVersion);
	for (const kworld::LoadOrderEntry& e : kworld::vanillaLoadOrder(dataDir).files)
	{
		std::error_code ec;
		const uint64_t size = std::filesystem::file_size(e.path, ec);
		const int64_t mt = std::filesystem::last_write_time(e.path, ec).time_since_epoch().count();
		mixStr(e.name); mixStr(e.path); mix(&size, sizeof size); mix(&mt, sizeof mt);
	}
	for (const Seen& sn : seen)
	{
		const kworld::PlacedInstance& pi = *sn.p;
		const BuildingInstance& bi = set.instances[sn.index];
		mixStr(pi.buildingID); mixStr(pi.instanceID); mix(&sn.mask, sizeof sn.mask); mix(&pi.x, sizeof pi.x); mix(&pi.y, sizeof pi.y); mix(&pi.z, sizeof pi.z);
		mix(&bi.qw, 4 * sizeof(float)); mix(&bi.scale, sizeof bi.scale); mix(bi.stretch, sizeof bi.stretch); mix(&bi.partCount, sizeof bi.partCount);
		for (uint32_t k = bi.firstPart; k < bi.firstPart + bi.partCount; k++) { const BuildingPartDef& d = set.parts[set.partRefs[k]]; mixStr(d.mesh); mix(d.offset, sizeof d.offset); mix(&d.kind, sizeof d.kind); }
	}
	char keyText[64];
	snprintf(keyText, sizeof keyText, "CLIPPAIRS1 %016llx %zu", (unsigned long long)keyHash, seen.size());
	std::vector<std::string> pairLines;	// the pair log lines, kept in the cache so a hit prints the same ones
	std::vector<std::pair<uint32_t, std::vector<uint32_t>>> victims;	// seen index of the victim -> clipHulls indices
	bool cacheHit = false;
	const size_t hullBase = set.clipHulls.size();
	if (!clipRebuild())
	{
		// Every line is checked; any parse failure, a wrong key or a missing END line (a partial write) discards the whole file.
		std::ifstream in(pairsFile);
		std::string line;
		bool good = std::getline(in, line) && line == keyText;
		std::vector<std::vector<std::array<float, 4>>> hulls;
		std::vector<std::pair<uint32_t, std::vector<uint32_t>>> vs;
		std::vector<std::string> pl;
		size_t pairs = 0, lines = 1;
		bool ended = false;
		while (good && std::getline(in, line))
		{
			lines++;
			if (line.rfind("H ", 0) == 0)
			{
				const char* c = line.c_str() + 2;
				char* e;
				const unsigned long n = strtoul(c, &e, 10);
				std::vector<std::array<float, 4>> vol;
				for (unsigned long i = 0; i < n && good; i++) { std::array<float, 4> a; for (float& f : a) { c = e; f = strtof(c, &e); good = good && e != c; } vol.push_back(a); }
				hulls.push_back(std::move(vol));
			}
			else if (line.rfind("V ", 0) == 0)
			{
				const char* c = line.c_str() + 2;
				char* e;
				const unsigned long v = strtoul(c, &e, 10);
				c = e;
				const unsigned long n = strtoul(c, &e, 10);
				std::vector<uint32_t> idx;
				for (unsigned long i = 0; i < n && good; i++) { c = e; const unsigned long h = strtoul(c, &e, 10); good = good && e != c && h < hulls.size(); idx.push_back((uint32_t)h); }
				good = good && v < seen.size();
				vs.emplace_back((uint32_t)v, std::move(idx));
			}
			else if (line.rfind("P ", 0) == 0) { pl.push_back(line.substr(2)); }
			else if (line.rfind("N ", 0) == 0) { good = sscanf(line.c_str() + 2, "%zu", &pairs) == 1; }
			else if (line.rfind("END ", 0) == 0) { size_t total = 0; good = sscanf(line.c_str() + 4, "%zu", &total) == 1 && total == lines; ended = true; break; }
			else { good = false; }
		}
		if (good && ended)
		{
			cacheHit = true;
			const size_t base = set.clipHulls.size();
			for (auto& h : hulls) { set.clipHulls.push_back(std::move(h)); }
			for (auto& [v, idx] : vs) { for (uint32_t& h : idx) { h += (uint32_t)base; } }
			victims = std::move(vs);
			pairLines = std::move(pl);
			set.clipPairs = pairs;
			if (clipLog()) { for (const std::string& l : pairLines) { fprintf(stderr, "%s\n", l.c_str()); } fprintf(stderr, "interior-clip: cache hit, %zu pair lines\n", pairLines.size()); }
		}
	}
	std::unordered_map<uint32_t, std::vector<uint32_t>> hullsOf;	// seen index of the victim -> clipHulls indices
	if (!cacheHit)
	{
	ResourceIndex res;
	if (!res.init(std::filesystem::path(dataDir).parent_path().string())) { return; }
	kworld::CollisionLibrary lib(dataDir, gd);
	const double msInit = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	const auto lap = [](std::chrono::steady_clock::time_point& t) { const auto n = std::chrono::steady_clock::now(); const double ms = std::chrono::duration<double, std::milli>(n - t).count(); t = n; return ms; };
	auto tl = std::chrono::steady_clock::now();
	double msMask = 0, msMesh = 0, msHull = 0, msTest = 0;
	size_t meshLoads = 0, boxHits = 0, keptInside = 0;
	std::unordered_map<std::string, ArtMesh> meshes;	// by located file; kept for the pass, freed after
	std::unordered_map<std::string, std::string> located;	// record path -> file: locate() stats up to three paths, and the pass asks ~100k times
	// The bounds of every mesh the pass has seen live in a file under the user cache, keyed by the located path, its size and mtime (a changed data tree or mod
	// misses by itself): a warm load reads no mesh to test a box, and decodes the triangles only of a part whose box reaches a mask.
	std::unordered_map<std::string, ArtMesh> boundsCache;
	bool boundsDirty = false;
	const std::filesystem::path boundsFile = std::filesystem::path(plat::userCacheDir()) / "kclient" / "clip-bounds-v1.txt";
	const auto fileKey = [](const std::string& file, std::string& key)
	{
		std::error_code ec;
		const auto size = std::filesystem::file_size(file, ec);
		if (ec) { return false; }
		const auto mt = std::filesystem::last_write_time(file, ec);
		if (ec) { return false; }
		key = file + '\t' + std::to_string(size) + '\t' + std::to_string((long long)mt.time_since_epoch().count());
		return true;
	};
	{
		std::ifstream in(boundsFile);
		std::string line;
		while (std::getline(in, line))
		{
			const size_t tab = line.rfind('\t');
			if (tab == std::string::npos) { continue; }
			ArtMesh a;
			int ok = 0;
			if (sscanf(line.c_str() + tab + 1, "%d %f %f %f %f %f %f", &ok, &a.mn[0], &a.mn[1], &a.mn[2], &a.mx[0], &a.mx[1], &a.mx[2]) == 7) { a.ok = ok != 0; boundsCache.emplace(line.substr(0, tab), std::move(a)); }
		}
	}
	const auto loadArt = [](const std::string& file, ArtMesh& a)
	{
		ogre::Mesh m;
		std::string err;
		a.tris.clear();
		a.ok = false;
		if (!ogre::load(file, m, err) || !m.vertexBounds(a.mn, a.mx)) { return; }
		for (const ogre::Submesh& sm : m.submeshes)
		{
			const ogre::Geometry& g = m.geometry(sm);
			for (const uint32_t i : sm.triangleList()) { a.tris.insert(a.tris.end(), { g.pos[(size_t)i * 3], g.pos[(size_t)i * 3 + 1], g.pos[(size_t)i * 3 + 2] }); }
		}
		a.ok = !a.tris.empty();
		a.trisLoaded = true;
	};
	const auto meshOf = [&](const std::string& recordPath) -> ArtMesh&
	{
		auto [lit, lfresh] = located.try_emplace(recordPath);
		if (lfresh) { lit->second = res.locate(recordPath); }
		const std::string& file = lit->second;
		auto [it, fresh] = meshes.emplace(file, ArtMesh{});
		if (!fresh || file.empty()) { return it->second; }
		std::string key;
		if (fileKey(file, key))
		{
			it->second.key = key;
			if (const auto c = boundsCache.find(key); c != boundsCache.end()) { it->second = c->second; it->second.key = key; return it->second; }
		}
		meshLoads++;
		loadArt(file, it->second);
		if (!it->second.key.empty()) { it->second.key = key; boundsCache[key] = it->second; boundsCache[key].tris.clear(); boundsCache[key].trisLoaded = false; boundsDirty = true; }
		return it->second;
	};
	const auto trisOf = [&](ArtMesh& a, const std::string& recordPath) -> const std::vector<float>&
	{
		if (!a.trisLoaded) { meshLoads++; loadArt(located[recordPath], a); }
		return a.tris;
	};
	// A hull is cached by record and chosen mask parts (the picks follow the placement's x/z), in the placement's own frame: world -> local on the first, local -> world after.
	// The mask volume is the UNION of its shapes' own convex hulls, not one hull of all its points (that hull covers open air beside a house).
	using Volumes = std::vector<std::vector<std::array<float, 4>>>;
	struct Hulls { Volumes cut, inner; };	// cut: each mask shape ∩ the shell; inner: the mask shapes alone (a victim placed in the room is judged by these)
	std::unordered_map<std::string, Hulls> localHulls;
	const auto hullOf = [&](size_t m, const std::vector<kworld::WorldShape>& mask) -> Hulls
	{
		const kworld::PlacedInstance& p = *seen[m].p;
		const kdata::Record* rec = gd.find(p.buildingID);
		std::string sig = p.buildingID;
		if (rec) { for (const std::string& id : kworld::selectBuildingParts(gd, *rec, (float)p.x, (float)p.z, kworld::PartStage::InteriorMask)) { sig += '|' + id; } }
		const float q[4] = { (float)p.qw, (float)p.qx, (float)p.qy, (float)p.qz }, qc[4] = { (float)p.qw, (float)-p.qx, (float)-p.qy, (float)-p.qz };
		auto it = localHulls.find(sig);
		if (it == localHulls.end())
		{
			Hulls w, l;
			// The cut region is (a mask shape) ∩ (the building's own shell): the convex hull of its drawn parts. Art above or beside the shell is seen from outside, so it stays.
			// The shell's points are the parts' mesh-box corners, cut down to the extreme point in each of 98 fixed directions (an inner approximation of the hull: it cuts less).
			std::vector<std::array<float, 4>> shell;
			{
				const BuildingInstance& bi = set.instances[seen[m].index];
				std::vector<std::array<double, 3>> pts;
				for (uint32_t k = bi.firstPart; k < bi.firstPart + bi.partCount; k++)
				{
					const BuildingPartDef& def = set.parts[set.partRefs[k]];
					if (def.kind == 2 || def.mesh.empty()) { continue; }
					const ArtMesh& am = meshOf(def.mesh);
					if (!am.ok) { continue; }
					for (int c = 0; c < 8; c++)
					{
						const float corner[3] = { c & 1 ? am.mx[0] : am.mn[0], c & 2 ? am.mx[1] : am.mn[1], c & 4 ? am.mx[2] : am.mn[2] };
						const double sc[3] = { (double)bi.scale * bi.stretch[0] * (corner[0] + def.offset[0]), (double)bi.scale * bi.stretch[1] * (corner[1] + def.offset[1]), (double)bi.scale * bi.stretch[2] * (corner[2] + def.offset[2]) };
						const float bq[4] = { bi.qw, bi.qx, bi.qy, bi.qz };
						double o[3];
						rotateBy(bq, sc, o);
						pts.push_back({ o[0] + bi.x, o[1] + bi.y, o[2] + bi.z });
					}
				}
				std::vector<std::array<double, 3>> dirs;
				for (int x = -1; x <= 1; x++) { for (int y = -1; y <= 1; y++) { for (int z = -1; z <= 1; z++) { if (x || y || z) { dirs.push_back({ (double)x, (double)y, (double)z }); } } } }
				for (const std::array<double, 3>& d : dirs) { (void)d; }
				kworld::WorldShape sh;
				for (const std::array<double, 3>& d : dirs)
				{
					double best = -1e300;
					const std::array<double, 3>* at = nullptr;
					for (const std::array<double, 3>& pt : pts) { const double v = d[0] * pt[0] + d[1] * pt[1] + d[2] * pt[2]; if (v > best) { best = v; at = &pt; } }
					if (at) { sh.vertices.insert(sh.vertices.end(), { (float)(*at)[0], (float)(*at)[1], (float)(*at)[2] }); }
				}
				shell = kworld::interiorMaskHull({ sh });
				if (clipLog()) { fprintf(stderr, "interior-clip: shell of %s: %zu corner points, %zu planes\n", p.buildingID.c_str(), pts.size(), shell.size()); }
			}
			if (shell.empty()) { localHulls.emplace(sig, Hulls{}); return w; }
			const auto toLocal = [&](const std::vector<std::array<float, 4>>& vol)
			{
				std::vector<std::array<float, 4>> lv;
				for (const std::array<float, 4>& pl : vol)
				{
					const double n[3] = { pl[0], pl[1], pl[2] };
					double r[3];
					rotateBy(qc, n, r);
					lv.push_back({ (float)r[0], (float)r[1], (float)r[2], (float)((pl[3] - (n[0] * p.x + n[1] * p.y + n[2] * p.z)) / p.scale) });
				}
				return lv;
			};
			for (const kworld::WorldShape& shape : mask)
			{
				if (shape.half == std::array<float, 3>{} && nonConvexity(shape) > kMaxNonConvex) { continue; }
				std::vector<std::array<float, 4>> inner = kworld::interiorMaskHull({ shape });
				if (inner.empty()) { continue; }
				std::vector<std::array<float, 4>> vol = inner;
				vol.insert(vol.end(), shell.begin(), shell.end());
				l.inner.push_back(toLocal(inner));
				l.cut.push_back(toLocal(vol));
				w.inner.push_back(std::move(inner));
				w.cut.push_back(std::move(vol));
			}
			localHulls.emplace(sig, std::move(l));
			return w;
		}
		const auto toWorld = [&](const Volumes& src)
		{
			Volumes w;
			for (const std::vector<std::array<float, 4>>& lv : src)
			{
				std::vector<std::array<float, 4>> vol;
				for (const std::array<float, 4>& pl : lv)
				{
					const double n[3] = { pl[0], pl[1], pl[2] };
					double r[3];
					rotateBy(q, n, r);
					vol.push_back({ (float)r[0], (float)r[1], (float)r[2], (float)(pl[3] * p.scale + r[0] * p.x + r[1] * p.y + r[2] * p.z) });
				}
				w.push_back(std::move(vol));
			}
			return w;
		};
		return Hulls{ toWorld(it->second.cut), toWorld(it->second.inner) };
	};
	constexpr double kCell = 512, kReach = 700, kSlack = 5;	// the grid cell; how far from a hull a building's origin can be and its art still reach in; box slack
	std::unordered_map<int64_t, std::vector<uint32_t>> grid;
	const auto key = [&](double x, double z) { return (int64_t)std::floor(x / kCell) * 100003 + (int64_t)std::floor(z / kCell); };
	for (size_t k = 0; k < seen.size(); k++) { grid[key(seen[k].p->x, seen[k].p->z)].push_back((uint32_t)k); }
	for (size_t m = 0; m < seen.size(); m++)
	{
		if (!seen[m].mask) { continue; }
		std::vector<kworld::WorldShape> mask;
		lap(tl);
		if (!lib.addInteriorMask(*seen[m].p, mask) || mask.empty()) { continue; }
		msMask += lap(tl);
		float mn[3] = { 1e30f, 1e30f, 1e30f }, mx[3] = { -1e30f, -1e30f, -1e30f };
		for (const kworld::WorldShape& s : mask) { for (size_t i = 0; i + 2 < s.vertices.size(); i += 3) { for (size_t a = 0; a < 3; a++) { mn[a] = std::min(mn[a], s.vertices[i + a]); mx[a] = std::max(mx[a], s.vertices[i + a]); } } }
		if (mn[0] > mx[0]) { continue; }
		if (clipLog())
		{
			for (const kworld::WorldShape& s : mask) { if (s.half == std::array<float, 3>{}) { const double w = nonConvexity(s); fprintf(stderr, "interior-clip: mask shape of %s %s: %s worst %.3f tris %zu\n", seen[m].p->buildingID.c_str(), seen[m].p->instanceID.c_str(), w > kMaxNonConvex ? "NOT convex (skipped)" : "convex", w, s.indices.size() / 3); } }
		}
		Volumes planes, inner;	// built when a victim's art first reaches the mask's box (the brute-force hull is the slow part)
		bool planesDone = false;
		std::vector<uint32_t> hullIdx;	// clipHulls indices of this mask's volumes, once a pair needs them
		for (int64_t cx = (int64_t)std::floor((mn[0] - kReach) / kCell); cx <= (int64_t)std::floor((mx[0] + kReach) / kCell); cx++)
		{
			for (int64_t cz = (int64_t)std::floor((mn[2] - kReach) / kCell); cz <= (int64_t)std::floor((mx[2] + kReach) / kCell); cz++)
			{
				const auto g = grid.find(cx * 100003 + cz);
				if (g == grid.end()) { continue; }
				for (const uint32_t v : g->second)
				{
					if (v == m) { continue; }
					const kworld::PlacedInstance& vp = *seen[v].p;
					if (vp.x < mn[0] - kReach || vp.x > mx[0] + kReach || vp.z < mn[2] - kReach || vp.z > mx[2] + kReach) { continue; }
					if (vp.buildingID == seen[m].p->buildingID && vp.x == seen[m].p->x && vp.z == seen[m].p->z) { continue; }
					const BuildingInstance& b = set.instances[seen[v].index];
					bool hit = false;
					double hl[3] = {}, hh[3] = {};
					for (uint32_t k = b.firstPart; k < b.firstPart + b.partCount && !hit; k++)
					{
						const BuildingPartDef& def = set.parts[set.partRefs[k]];
						if (def.kind == 2 || def.mesh.empty()) { continue; }
						lap(tl);
						ArtMesh& am = meshOf(def.mesh);
						msMesh += lap(tl);
						if (!am.ok) { continue; }
						// the part's world transform: w = Pos + R (scale * stretch * (m + off)); a placement's mesh frame is the Ogre y-up one the offset is already in
						double lo[3] = { 1e30, 1e30, 1e30 }, hi[3] = { -1e30, -1e30, -1e30 };
						const auto world = [&](const float p[3], double out[3])
						{
							const double s[3] = { (double)b.scale * b.stretch[0] * (p[0] + def.offset[0]), (double)b.scale * b.stretch[1] * (p[1] + def.offset[1]), (double)b.scale * b.stretch[2] * (p[2] + def.offset[2]) };
							const float q[4] = { b.qw, b.qx, b.qy, b.qz };
							rotateBy(q, s, out);
							out[0] += b.x; out[1] += b.y; out[2] += b.z;
						};
						for (int c = 0; c < 8; c++)
						{
							const float corner[3] = { c & 1 ? am.mx[0] : am.mn[0], c & 2 ? am.mx[1] : am.mn[1], c & 4 ? am.mx[2] : am.mn[2] };
							double w[3];
							world(corner, w);
							for (int a = 0; a < 3; a++) { lo[a] = std::min(lo[a], w[a]); hi[a] = std::max(hi[a], w[a]); }
						}
						bool apart = false;
						for (int a = 0; a < 3; a++) { apart = apart || hi[a] < mn[a] - kSlack || lo[a] > mx[a] + kSlack; }
						if (apart) { continue; }
						boxHits++;
						if (!planesDone) { lap(tl); { Hulls h = hullOf(m, mask); planes = std::move(h.cut); inner = std::move(h.inner); } planesDone = true; msHull += lap(tl); }
						if (planes.empty()) { break; }	// no shape has 4 points: no volume
						{	// all eight corners of the mesh box beyond one plane of EVERY volume: no triangle can be inside
							bool beyond = true;
							for (const std::vector<std::array<float, 4>>& vol : planes)
							{
								bool volBeyond = false;
								for (const std::array<float, 4>& pl : vol)
								{
									bool all = true;
									for (int c = 0; c < 8 && all; c++)
									{
										const float corner[3] = { c & 1 ? am.mx[0] : am.mn[0], c & 2 ? am.mx[1] : am.mn[1], c & 4 ? am.mx[2] : am.mn[2] };
										double w[3];
										world(corner, w);
										all = pl[0] * w[0] + pl[1] * w[1] + pl[2] * w[2] > pl[3];
									}
									if (all) { volBeyond = true; break; }
								}
								if (!volBeyond) { beyond = false; break; }
							}
							if (beyond) { continue; }
						}
						lap(tl);
						const std::vector<float>& at = trisOf(am, def.mesh);
						std::vector<double> wt(at.size());
						for (size_t i = 0; i + 2 < at.size(); i += 3) { double w[3]; world(&at[i], w); wt[i] = w[0]; wt[i + 1] = w[1]; wt[i + 2] = w[2]; }
						for (const std::vector<std::array<float, 4>>& vol : planes) { if (reaches(vol, wt, mn, mx)) { hit = true; break; } }
						if (hit)
						{	// a victim PLACED inside the hull is part of the interior (a torch, a light): never cut. Its origin inside, or most of this part's vertices inside.
							size_t in = 0;
							for (size_t i = 0; i + 2 < wt.size(); i += 3)
							{
								in += inVolumes(inner, wt[i], wt[i + 1], wt[i + 2]);
							}
							const bool origin = inVolumes(inner, b.x, b.y, b.z);
							if (origin || in * 2 > wt.size() / 3) { hit = false; keptInside++; }
							else { for (int a = 0; a < 3; a++) { hl[a] = lo[a]; hh[a] = hi[a]; } }
						}
						msTest += lap(tl);
					}
					if (!hit) { continue; }
					const kdata::Record* vrec = gd.find(vp.buildingID);
					if (hullIdx.empty()) { for (const std::vector<std::array<float, 4>>& vol : planes) { hullIdx.push_back((uint32_t)set.clipHulls.size()); set.clipHulls.push_back(vol); } }
					hullsOf[v].insert(hullsOf[v].end(), hullIdx.begin(), hullIdx.end());
					if (clipLog())
					{
						for (const kworld::WorldShape& s : mask)
						{
							float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
							for (size_t i = 0; i + 2 < s.vertices.size(); i += 3) { for (size_t a = 0; a < 3; a++) { lo[a] = std::min(lo[a], s.vertices[i + a]); hi[a] = std::max(hi[a], s.vertices[i + a]); } }
							fprintf(stderr, "interior-clip:   volume %s %zu verts box %.0f..%.0f,%.0f..%.0f,%.0f..%.0f\n", s.half == std::array<float, 3>{} ? "mesh" : "box", s.vertices.size() / 3, lo[0], hi[0], lo[1], hi[1], lo[2], hi[2]);
						}
					}
					set.clipPairs++;
					{
						char lb[1024];
						snprintf(lb, sizeof lb, "interior-clip: %s %s at %.0f,%.0f mask %.0f..%.0f,%.0f..%.0f,%.0f..%.0f <- %s %s at %.0f,%.0f name=\"%s\" type=%d box %.0f..%.0f,%.0f..%.0f,%.0f..%.0f\n", seen[m].p->buildingID.c_str(), seen[m].p->instanceID.c_str(), seen[m].p->x, seen[m].p->z, mn[0], mx[0], mn[1], mx[1], mn[2], mx[2], vp.buildingID.c_str(), vp.instanceID.c_str(), vp.x, vp.z, vrec ? vrec->name.c_str() : "?", vrec ? (int)vrec->type : -1, hl[0], hh[0], hl[1], hh[1], hl[2], hh[2]);
						std::string t(lb);
						while (!t.empty() && t.back() == '\n') { t.pop_back(); }
						if (clipLog()) { fprintf(stderr, "%s\n", t.c_str()); }
						pairLines.push_back(std::move(t));
					}
				}
			}
		}
	}
	if (boundsDirty)
		{
			std::error_code ec;
			std::filesystem::create_directories(boundsFile.parent_path(), ec);
			const std::filesystem::path tmp = boundsFile.string() + ".tmp";
			{
				std::ofstream out(tmp, std::ios::trunc);
				char buf[256];
				for (const auto& [key, a] : boundsCache) { snprintf(buf, sizeof buf, "\t%d %.9g %.9g %.9g %.9g %.9g %.9g\n", a.ok ? 1 : 0, a.mn[0], a.mn[1], a.mn[2], a.mx[0], a.mx[1], a.mx[2]); out << key << buf; }
			}
			std::filesystem::rename(tmp, boundsFile, ec);
		}
	if (clipLog()) { fprintf(stderr, "interior-clip: ms init %.0f mask %.0f mesh %.0f (%zu loads) hull %.0f test %.0f, %zu part-box hits, %zu pairs not clipped (victim placed inside the hull)\n", msInit, msMask, msMesh, meshLoads, msHull, msTest, boxHits, keptInside); }
	for (auto& [v, hulls] : hullsOf) { victims.emplace_back(v, std::move(hulls)); }
	}
	std::sort(victims.begin(), victims.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
	if (!cacheHit)
	{	// write the cache: temp file, END line with the line count, then rename (a partial file never carries END)
		std::error_code ec;
		std::filesystem::create_directories(pairsFile.parent_path(), ec);
		const std::filesystem::path tmp = pairsFile.string() + ".tmp";
		size_t lines = 1;
		{
			std::ofstream out(tmp, std::ios::trunc);
			out << keyText << '\n';
			char b[64];
			for (size_t h = hullBase; h < set.clipHulls.size(); h++)
			{
				out << "H " << set.clipHulls[h].size();
				for (const std::array<float, 4>& pl : set.clipHulls[h]) { for (const float f : pl) { snprintf(b, sizeof b, " %.9g", f); out << b; } }
				out << '\n'; lines++;
			}
			for (const auto& [v, idx] : victims) { out << "V " << v << ' ' << idx.size(); for (const uint32_t h : idx) { out << ' ' << h - hullBase; } out << '\n'; lines++; }
			for (const std::string& l : pairLines) { out << "P " << l << '\n'; lines++; }
			out << "N " << set.clipPairs << '\n'; lines++;
			lines++;
			out << "END " << lines << '\n';
		}
		std::filesystem::rename(tmp, pairsFile, ec);
	}
	for (auto& [v, hulls] : victims)
	{
		const uint32_t instance = seen[v].index;
		const int clipSet = (int)set.clipSets.size();
		set.clipSets.push_back(hulls);
		set.clipInstances++;
		const BuildingInstance& b = set.instances[instance];
		for (uint32_t k = b.firstPart; k < b.firstPart + b.partCount; k++)
		{
			const uint32_t id = set.partRefs[k];
			if (set.parts[id].kind == 2) { continue; }	// the mask itself is never drawn
			BuildingPartDef copy = set.parts[id];
			copy.clipSet = clipSet;
			copy.clipInstance = instance;
			set.partRefs[k] = (uint32_t)set.parts.size();
			set.parts.push_back(std::move(copy));
		}
	}
	if (clipLog())	// door leaves of a clipped building whose origin is inside one of its hulls (a leaf is drawn by its own instance, not clipped)
	{
		std::unordered_map<uint32_t, const std::vector<uint32_t>*> byInstance;
		for (auto& [v, hulls] : victims) { byInstance[seen[v].index] = &hulls; }
		size_t doors = 0, inside = 0;
		for (const BuildingInstance& d : set.instances)
		{
			if (d.door == 0 || d.parent < 0) { continue; }
			const auto it = byInstance.find((uint32_t)d.parent);
			if (it == byInstance.end()) { continue; }
			doors++;
			for (const uint32_t h : *it->second)
			{
				bool in = true;
				for (const std::array<float, 4>& pl : set.clipHulls[h]) { in = in && pl[0] * d.x + pl[1] * d.y + pl[2] * d.z <= pl[3]; }
				if (in) { inside++; fprintf(stderr, "interior-clip: door leaf of instance %d inside a hull at %.0f,%.0f,%.0f\n", (int)d.parent, d.x, d.y, d.z); break; }
			}
		}
		fprintf(stderr, "interior-clip: %zu door leaves of clipped buildings, %zu with the origin inside a hull\n", doors, inside);
	}
	set.clipMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}
}

BuildingSet BuildingSet::load(const std::string& dataDir, bool features)
{
	BuildingSet set;
	const auto t0 = std::chrono::steady_clock::now();
	try
	{
		const kdata::GameData gd = kworld::loadMergedGameData(dataDir);
		const kworld::Heightmap terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		const kworld::Zones zones = kworld::Zones::load(dataDir);
		const std::vector<kworld::PlacedInstance> placed = zones.placeMerged(terrain, gd);
		set.placedRaw = placed.size();
		if (!madewall::disabled()) { set.madeWalls = std::make_shared<madewall::Store>(gd, placed, dataDir, 6); }

		const auto tInterior = std::chrono::steady_clock::now();
		const auto layouts = loadLayouts(dataDir);
		const auto layoutNames = loadLayoutNames(zones);
		set.interiorLoadMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tInterior).count();
		std::unordered_map<std::string, uint32_t> nameIds;

		Resolver rs{ gd, set, {}, {}, {} };
		std::vector<Seen> seen;	// the placed buildings, for the interior-mask clip pass below
		for (const kworld::PlacedInstance& p : placed)
		{
			const kdata::Record* building = gd.find(p.buildingID);
			if (!building) { set.missingTarget++; continue; }
			std::vector<uint32_t> chosen;
			const kdata::Record* squad = p.squadTemplate.empty() ? nullptr : gd.find(p.squadTemplate);
			rs.ruined = squad && squad->boolOr("building ruined", false);
			set.ruinedPlacements += rs.ruined;
			rs.collect(*building, *building, hashString(p.instanceID), (float)p.x, (float)p.z, kworld::PartStage::Exterior, chosen);
			if (chosen.empty()) { rs.ruined = false; set.noGeometry++; continue; }
			// a block a made town wall stands in for (kenshi-k16.2.566): not drawn, picked or collided with, so the instance keeps its place (index, key, use nodes) and has no parts
			const int madeSite = set.madeWalls ? set.madeWalls->replaced(p) : -1;
			const bool madeOver = madeSite >= 0;
			if (madeOver)
			{
				set.madeWalls->noteReplaced((size_t)madeSite, set.parts, chosen);	// the wall's material groups
				chosen.clear();
				set.madeBlocks++;
			}
			BuildingInstance b;
			b.x = p.x; b.y = p.y; b.z = p.z;
			b.qw = (float)p.qw; b.qx = (float)p.qx; b.qy = (float)p.qy; b.qz = (float)p.qz;
			b.scale = p.scale;
			b.ground = (float)(p.y - p.relativeY);
			b.height = building->floatOr("building height", 100.0f);
			for (const uint32_t id : chosen) { set.typeCount[set.parts[id].materialType < 5 && set.parts[id].materialType >= 0 ? set.parts[id].materialType : 0]++; }
			const size_t shellParts = chosen.size();
			bool hasMask = false;
			if (!rs.ruined && !madeOver)	// a ruin has no interior: the Hub's ruined Storm Houses have no stairs up in the original (STORM_HOUSE_INTERIOR_LIVE.md "Notes for the bake"); its debris is the shell's `destroyed mesh`
			{
				rs.collectAll(*building, kworld::PartStage::Interior, 1, hashString(p.instanceID), (float)p.x, (float)p.z, chosen);
				rs.collectAll(*building, kworld::PartStage::InteriorMask, 2, hashString(p.instanceID), (float)p.x, (float)p.z, chosen);
				hasMask = std::any_of(chosen.begin() + (ptrdiff_t)shellParts, chosen.end(), [&](uint32_t id) { return set.parts[id].kind == 2; });
			}
			const bool wasRuined = rs.ruined;
			rs.ruined = false;
			set.interiorPartUses += chosen.size() - shellParts;
			b.firstPart = (uint32_t)set.partRefs.size();
			b.partCount = (uint32_t)chosen.size();
			for (const uint32_t id : chosen) { set.partRefs.push_back(id); b.maxFloor = (uint8_t)std::max<int>(b.maxFloor, set.parts[id].floor); }
			if (std::any_of(chosen.begin(), chosen.end(), [&](uint32_t id) { return set.parts[id].stairs; }))	// a staircase's flight continues in the interior meshes beside it (stairTopStep): they keep their triangles
			{
				for (const uint32_t id : chosen)
				{
					BuildingPartDef& d = set.parts[id];
					std::string low = d.mesh;
					std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return (char)std::tolower(c); });
					const std::string file = low.substr(low.find_last_of("/\\") == std::string::npos ? 0 : low.find_last_of("/\\") + 1);
					if (!d.stairs && (d.kind == 1 || (d.kind == 0 && file.find("interior") != std::string::npos))) { d.stairMate = true; }	// the storeys' interior meshes, shell-kind ones too (Storm_House_09_Interior_04_BLACK)
				}
			}
			b.nameId = nameIds.emplace(building->name, (uint32_t)set.names.size()).first->second;
			if (b.nameId == set.names.size()) { set.names.push_back(building->name); }
			std::tie(b.firstEffect, b.effectCount) = rs.ownEffectsOf(*building);	// Campfire / Cooking Pit flames
			std::tie(b.firstOwnLight, b.ownLightCount) = rs.ownLightsOf(*building);	// campfire light (read, drawn in slice 2)
			std::tie(b.firstNode, b.nodeCount) = rs.nodesOf(*building);
			if (madeOver) { b.effectCount = 0; b.ownLightCount = 0; }
			else if (set.madeWalls)	// a turret a made wall seats on its top: the building stands at the mount's `was` (the sim's machine site); it moves by the mount's move (Wall::mounts)
			{
				if (const madewall::Store::Mount* turret = set.madeWalls->turretAt(b.x, b.z))
				{
					b.x += turret->at[0] - turret->was[0]; b.y += turret->at[1] - turret->was[1]; b.z += turret->at[2] - turret->was[2];
					set.madeTurrets++;
				}
			}
			b.animation = rs.animationOf(*building);
			const uint64_t cageKey = kworld::doorKey(kworld::placementId(p));
			if (rs.isCage(*building)) { b.cageKey = cageKey; b.cageName = b.nameId; set.cageSlots[cageKey]++; if (rs.occupantSelection(*building)) { set.cageOccupantKeys.insert(cageKey); } }
			const uint32_t index = (uint32_t)set.instances.size();
			seen.push_back({ &p, index, hasMask });
			const uint64_t key = kworld::doorKey(kworld::placementId(p));	// the wire's `building` for its doors, characters and layout containers
			set.cells[kworld::zoneIndexOf(kworld::zoneCellOf(b.x, b.z))].push_back(index);
			set.byKey[key] = index;
			if (b.cageKey) { set.cagePieces.push_back(index); }	// a thin cage (a Prisoner Pole): the click lands on the ground beside it (kenshi-fyo79)
			set.instances.push_back(b);
			if (b.maxFloor > 0) { set.floorable.push_back(index); }
			// The building's `doors` (child buildings modelled in the parent's frame: the leaf slab in the gap, kworld collision.cpp): one instance per
			// door, drawn with the parent's transform, moved by WorldBuildings::setDoors to the pose the sim's door state gives. Never loaded before
			// (kenshi-k16.2.241.1: the front door of the Storm House was missing open and closed). A ruin has no doors, only doorways.
			if (const kdata::RefCategory* doors = wasRuined ? nullptr : building->findRefs("doors"))
			{
				size_t at = 0;
				for (const kdata::RefEntry& e : doors->entries)
				{
					if (e.v0 == kdata::kReferenceRemoved) { continue; }
					const size_t number = at++;
					const kdata::Record* door = gd.find(e.targetID);
					if (!door) { continue; }
					std::vector<uint32_t> leaf;
					rs.collect(*door, *door, hashString(p.instanceID + "/" + door->stringID), (float)p.x, (float)p.z, kworld::PartStage::Door, leaf);
					if (leaf.empty()) { continue; }
					BuildingInstance d = b;
					d.parent = (int32_t)index;
					d.door = kworld::doorKey(kworld::doorId(p, number));
					d.floor = 0;
					d.maxFloor = 0;
					d.effectCount = d.ownLightCount = 0;
					d.firstPart = (uint32_t)set.partRefs.size();
					d.partCount = (uint32_t)leaf.size();
					for (const uint32_t id : leaf) { set.partRefs.push_back(id); }
					set.cells[kworld::zoneIndexOf(kworld::zoneCellOf(b.x, b.z))].push_back((uint32_t)set.instances.size());
					set.instances.push_back(d);
					set.doorInstances++;
				}
			}
			const auto layoutName = layoutNames.find(p.zonePath + "\n" + p.instanceID);
			if (layoutName == layoutNames.end()) { continue; }
			if (!layoutName->second.interior.empty())
			{
				set.layoutPlacements++;
				if (const auto layout = layouts.find(p.buildingID + "-" + layoutName->second.interior); layout != layouts.end())
				{
					set.layoutJoined++;
					addFurniture(set, rs, gd, p, index, key, layout->second, false);
				} else { set.layoutMissing++; }
			}
			if (!layoutName->second.exterior.empty())
			{
				set.exteriorPlacements++;
				if (const auto layout = layouts.find("EXT-" + p.buildingID + "-" + layoutName->second.exterior); layout != layouts.end())
				{
					set.exteriorJoined++;
					addFurniture(set, rs, gd, p, index, key, layout->second, true);
				}
			}
		}
		if (set.madeWalls)	// the made walls' art: one part and one instance per wall piece (madewall::Store), streamed like any building
		{
			madewall::Store& store = *set.madeWalls;
			for (size_t site = 0; site < store.siteCount(); site++)
			{
				const uint32_t nameId = (uint32_t)set.names.size();
				set.names.push_back("Made wall " + store.siteName(site));
				const auto& origin = store.origin(site);
				const auto& tiles = store.tiles(site);
				const auto& groups = store.groups(site);
				for (size_t k = 0; k < tiles.size(); k++)
				{
					BuildingInstance b;
					b.x = tiles[k].centre[0]; b.y = tiles[k].centre[1]; b.z = tiles[k].centre[2];
					b.ground = (float)origin[1];
					b.nameId = nameId;
					b.firstPart = (uint32_t)set.partRefs.size();
					// one part a material group: the art of a texture some replaced block part used takes that part's settings (shader, alpha map, tiling),
					// the last part the art none named
					for (size_t g = 0; g <= groups.size(); g++)
					{
						BuildingPartDef d;
						if (g < groups.size()) { d = groups[g].def; d.offset[0] = d.offset[1] = d.offset[2] = 0; d.lightCount = d.effectCount = 0; d.marker = false; d.rotFunction = 0; d.aimed = false; d.floor = 0; d.kind = 0; d.stairs = d.stairMate = d.sign = d.blackCap = false; }
						d.mesh = madewall::Store::pathOf(site, k, g);
						d.madeWall = true;
						d.walkable = true;	// the deck: a click on its up-facing triangles is ground (WorldBuildings::groundDrawn)
						d.pathMode = 3;
						set.partRefs.push_back((uint32_t)set.parts.size());
						set.parts.push_back(std::move(d));
						b.partCount++;
					}
					const uint32_t index = (uint32_t)set.instances.size();
					set.cells[kworld::zoneIndexOf(kworld::zoneCellOf(b.x, b.z))].push_back(index);
					set.instances.push_back(b);
					set.madePieces++;
				}
#ifdef KCLIENT_DEV_TOOLS
#endif
#ifdef KCLIENT_DEV_TOOLS
				if (std::getenv("KCLIENT_MADE_WALL_LOG")) { size_t lm = 0, tn = 0, tu = 0; for (const auto& m : store.mounts(site)) { lm += m.kind == "lightmount"; tn += m.kind == "turretnode"; tu += m.kind == "turret"; } fprintf(stderr, "made-wall: mounts %s: %zu turrets (%zu moved to their seat), %zu turret nodes, %zu light mounts (nothing to move: a light mount node is a slot for a player's lamp, the game's wall blocks carry no LIGHT), %zu material groups\n", store.siteName(site).c_str(), tu, store.turretsMoved(site), tn, lm, groups.size()); }
#endif
			}
		}
		for (const kdata::Record* r : gd.byType(kworld::itemTypeByName("BUILDING")))
		{
			if (rs.isCage(*r)) { set.cageRecords[r->stringID] = r->name; if (rs.occupantSelection(*r)) { set.cageOccupantRecords.insert(r->stringID); } }
			if (!r->boolOr("has inventory", false)) { continue; }
			if (const kdata::RefCategory* fn = r->findRefs("functionality"))
			{
				// the exe copies functionality[0].function only (kenshi-rwh.107): test the first entry, not any
				if (!fn->entries.empty())
				{
					const kdata::Record* f = gd.find(fn->entries.front().targetID);
					if (f && f->intOr("function", 0) == 9) { set.shopCounters.insert(r->stringID); }
				}
			}
			std::vector<uint32_t> chosen;
			rs.collect(*r, *r, hashString(r->stringID), 0.0f, 0.0f, kworld::PartStage::Exterior, chosen);	// no placement: the record itself, x/z 0
			if (chosen.empty()) { continue; }
			set.storage[r->stringID] = { (uint32_t)set.partRefs.size(), (uint32_t)chosen.size() };
			set.partRefs.insert(set.partRefs.end(), chosen.begin(), chosen.end());
		}
		for (const kdata::Record* r : gd.byType(kworld::itemTypeByName("BUILDING")))	// the player's buildings that are not storage: the same parts a placement of the record draws
		{
			if (set.storage.count(r->stringID)) { continue; }
			std::vector<uint32_t> chosen;
			rs.collect(*r, *r, hashString(r->stringID), 0.0f, 0.0f, kworld::PartStage::Exterior, chosen);	// no placement: the record itself, x/z 0
			if (chosen.empty()) { continue; }
			BuildingSet::Shell sh;
			sh.first = (uint32_t)set.partRefs.size();
			sh.count = (uint32_t)chosen.size();
			sh.height = r->floatOr("building height", 100.0f);
			std::tie(sh.firstNode, sh.nodeCount) = rs.nodesOf(*r);
			sh.animation = rs.animationOf(*r);
			sh.nameId = nameIds.emplace(r->name, (uint32_t)set.names.size()).first->second;
			if (sh.nameId == set.names.size()) { set.names.push_back(r->name); }
			set.partRefs.insert(set.partRefs.end(), chosen.begin(), chosen.end());
			set.shells[r->stringID] = sh;
		}
		for (const char* type : { "ITEM", "NEST_ITEM", "WEAPON", "CROSSBOW", "ARMOUR", "CONTAINER" })
		{
			const bool groundOnly = strcmp(type, "ITEM") != 0 && strcmp(type, "NEST_ITEM") != 0;
			for (const kdata::Record* r : gd.byType(kworld::itemTypeByName(type)))
			{
				std::vector<uint32_t> chosen;
				if (!rs.addItem(*r, groundOnly, chosen)) { continue; }
				set.items[r->stringID] = { (uint32_t)set.partRefs.size(), 1 };
				set.partRefs.push_back(chosen[0]);
			}
		}
		// the character editor's platform (docs/CLIENT.md "Creation screen"): the BUILDING_PART the editor spawns itself, in no BUILDING; one ref for WorldBuildings::setEditor
		if (const kdata::Record* platform = gd.find("5370-platform_otto.mod"))
		{
			std::vector<uint32_t> chosen;
			rs.addPart(*platform, *platform, 0, chosen);
			if (!chosen.empty()) { set.editorPlatformRef = (int)set.partRefs.size(); set.partRefs.push_back(chosen[0]); }
		}
		clipInteriors(set, gd, dataDir, seen);
		const size_t buildingInstances = set.instances.size() + set.meshless.size() - set.furnitureInstances - set.doorInstances;
		if (features) { addFeatures(set, gd, terrain, dataDir); }
		for (BuildingInstance& f : set.meshless) { set.instances.push_back(std::move(f)); }
		set.meshless.clear();
		char buf[640];
		snprintf(buf, sizeof buf, "%zu placements from kworld (layer-merged), %zu missing target, %zu without mesh parts; %zu instances in %zu cells, %zu distinct parts;"
			" part uses by shader DEFAULT %zu ALPHA %zu FOLIAGE %zu DUAL %zu EMISSIVE %zu;"
			" features: %zu placements, %zu instances (of %zu total), %zu hidden markers, %zu missing records, modes UV %zu TRIPLANAR %zu TERRAIN %zu DUAL %zu FOLIAGE %zu DUAL_TRI %zu EMISSIVE %zu;"
			" %zu road foliage points (no record, not drawn)",
			set.placedRaw, set.missingTarget, set.noGeometry, buildingInstances, set.cells.size(), set.parts.size(),
			set.typeCount[0], set.typeCount[1], set.typeCount[2], set.typeCount[3], set.typeCount[4],
			set.featurePlacements, set.featureInstances, set.instances.size(), set.featureHidden, set.featureMissing,
			set.featureModes[0], set.featureModes[1], set.featureModes[2], set.featureModes[3], set.featureModes[4], set.featureModes[5], set.featureModes[6],
			set.roadFoliage);
		set.report = buf;
		snprintf(buf, sizeof buf, "; interiors: %zu interior/mask part uses, %zu buildings with floors, %zu layout placements (%zu joined, %zu without a collection), %zu exterior layouts (%zu joined), %zu ruined placements, %zu furniture instances (%zu without mesh parts), %zu door leaves, layouts and layout names read in %.0f ms",
			set.interiorPartUses, set.floorable.size(), set.layoutPlacements, set.layoutJoined, set.layoutMissing, set.exteriorPlacements, set.exteriorJoined, set.ruinedPlacements, set.furnitureInstances, set.furnitureNoGeometry, set.doorInstances, set.interiorLoadMs);
		set.report += buf;
		snprintf(buf, sizeof buf, "; interior-mask clip: %zu (mask building, other building) pairs by drawn mesh, %zu buildings get clipped part copies, %.0f ms", set.clipPairs, set.clipInstances, set.clipMs);
		set.report += buf;
		if (set.madeWalls) { set.report += "; " + set.madeWalls->report() + ", " + std::to_string(set.madeBlocks) + " placed blocks without parts, " + std::to_string(set.madePieces) + " wall pieces, " + std::to_string(set.madeTurrets) + " turrets moved to their seat"; }
	}
	catch (const std::exception& e) { set = BuildingSet(); set.report = std::string("building load failed: ") + e.what(); }
	set.loadMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	return set;
}
