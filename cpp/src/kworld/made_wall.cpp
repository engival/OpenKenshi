// The made walls of the world: site derivation from the placed pieces, and the walls kwall generates from them (docs/MADE_WALL.md; kenshi-ffmi.90).
#include "kworld/made_wall.hpp"

#include "kdata/gamedata.hpp"
#include "kworld/buildingparts.hpp"
#include "kworld/collision.hpp"
#include "kworld/gamedata.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <numeric>
#include <regex>
#include <set>
#include <sstream>
#include <thread>

namespace kworld {

namespace
{

constexpr double kLink = 600.0;		// u, plan: two wall pieces this near are one wall (the longest block is 290 u; a house in the line leaves a gap of about 200)
constexpr double kHouse = 400.0;	// u, plan: a house this near a wall piece's origin is listed (the piece's far end is up to 290 u from its origin, a wall end looks 150 u ahead)

struct Row
{
	std::string role, name, mesh, col, tex;
	const PlacedInstance* at = nullptr;
};

// The role of a part by its name, as the lab's tools/make_site.py gave it.
std::string roleOf(const std::string& partName)
{
	static const std::vector<std::pair<std::regex, std::string>> roles = {
		{ std::regex("Wall Level \\d+ Connector$"), "connector" }, { std::regex("Wall Level \\d+ Wedge$"), "wedge" }, { std::regex("Wall Level \\d+ Tower$"), "tower" },
		{ std::regex("Wall Level \\d+( Short)?$"), "wall" }, { std::regex("ramp- defensive wall( \\d+)?$"), "ramp" }, { std::regex("Wall GATE - Level \\d+$"), "gate" },
		{ std::regex("turret( cross)? base$"), "turret" } };
	for (const auto& [pattern, role] : roles)
		if (std::regex_search(partName, pattern))
			return role;
	return "";
}

std::string lowered(std::string s)
{
	for (char& c : s)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

std::string textureOf(const kdata::GameData& gd, const kdata::Record& part)
{
	for (const kdata::RefCategory& c : part.references)
		if (c.category.find("material") != std::string::npos)
			for (const auto& e : c.entries)
				if (const kdata::Record* m = gd.find(e.targetID))
					return m->fileOr("texture map");
	return "";
}

// A part's collision file and whether the bake would walk on it (CollisionLibrary::addBuilding's rules for an exterior part).
std::pair<std::string, bool> collisionOf(const kdata::GameData& gd, const kdata::Record& building, const kdata::Record& part, const PlacedInstance& at)
{
	int mode = std::clamp(building.intOr("path mode", 2), 0, 3);
	if (building.boolOr("is node", false))
		mode = 0;
	if (mode == 0 || part.boolOr("passable", false) || part.boolOr("no collision", false))
		return { "", false };
	std::string file = part.fileOr("xml collision");
	if (placementRuined(gd, at) && !part.fileOr("destroyed mesh").empty() && !part.fileOr("destroyed collision").empty())
		file = part.fileOr("destroyed collision");
	const bool upper = part.intOr("building floor", 0) >= 1 || part.boolOr("is stairs", false);
	return { file, !file.empty() && mode == 3 && !part.boolOr("is unwalkable roof", false) && !upper };
}

float floatAt(const kdata::Instance& i, int k)
{
	float v;
	std::memcpy(&v, i.transform.data() + 4 * k, 4);
	return v;
}

}	// namespace

std::vector<WallSite> wallSites(const kdata::GameData& gd, const std::vector<PlacedInstance>& placed, std::string_view dataDir, WallSiteCensus* census)
{
	// the game's records name files without regard to letter case ("automine.xml" for automine.XML): lower-cased path -> the path on disk
	std::map<std::string, std::string> onDisk;
	{
		std::filesystem::path data{ std::string(dataDir) };
		if (data.filename().empty())
			data = data.parent_path();
		const std::string prefix = data.filename().string() + "/";
		std::error_code ec;
		for (std::filesystem::recursive_directory_iterator it(data, ec), end; !ec && it != end; it.increment(ec))
			if (it->is_regular_file(ec))
			{
				const std::string file = prefix + it->path().lexically_relative(data).generic_string();
				onDisk.emplace(lowered(file), file);
			}
	}
	const auto rel = [&](std::string path)
	{
		if (path.rfind(".\\", 0) == 0 || path.rfind("./", 0) == 0)
			path = path.substr(2);
		std::replace(path.begin(), path.end(), '\\', '/');
		const auto real = onDisk.find(lowered(path));
		return real == onDisk.end() ? path : real->second;
	};
	std::vector<WallSite> sites;
	const std::int32_t buildingType = itemTypeByName("BUILDING");

	// every placement's rows: wall family by part name, everything else a house (its outside meshes) with its doors
	std::vector<Row> family, houses;
	std::map<std::string, const kdata::Record*> partOfMesh;	// wall mesh -> its part record, for the nodes
	for (const PlacedInstance& p : placed)
	{
		const kdata::Record* b = gd.find(p.buildingID);
		if (b == nullptr || b->type != buildingType)
			continue;
		const float x = static_cast<float>(p.x), z = static_cast<float>(p.z);
		const auto rowsOf = [&](const kdata::Record& owner, PartStage stage, const char* houseRole)
		{
			for (const std::string& id : selectBuildingParts(gd, owner, x, z, stage))
			{
				const kdata::Record* part = gd.find(id);
				if (part == nullptr)
					continue;
				const bool ruined = placementRuined(gd, p);
				const std::string& destroyed = part->fileOr("destroyed mesh");
				if (ruined && destroyed.empty() && part->intOr("building floor", 0) >= 1)
					continue;
				const std::string& mesh = ruined && !destroyed.empty() ? destroyed : part->fileOr("phs or mesh");
				if (mesh.empty() || !mesh.ends_with(".mesh"))
					continue;
				Row row;
				row.role = stage == PartStage::Door ? "" : roleOf(part->name);
				row.name = owner.stringID + " \"" + part->name + "\"";
				row.mesh = rel(mesh);
				row.tex = rel(textureOf(gd, *part));
				row.at = &p;
				if (stage != PartStage::Door)
				{
					const auto [file, walkable] = collisionOf(gd, *b, *part, p);
					row.col = rel(file);
					if (row.role == "wall" && !walkable)
						row.role = "fence";
				}
				else
					row.col = rel(part->fileOr("xml collision"));
				if (!row.role.empty())
				{
					partOfMesh.emplace(row.mesh, part);
					family.push_back(std::move(row));
				}
				else
				{
					row.role = houseRole;
					houses.push_back(std::move(row));
				}
			}
		};
		rowsOf(*b, PartStage::Exterior, "building");
		if (const auto* doors = b->findRefs("doors"); doors != nullptr && !placementRuined(gd, p))
			for (const auto& entry : doors->entries)
				if (const kdata::Record* door = entry.v0 == kdata::kReferenceRemoved ? nullptr : gd.find(entry.targetID))
					rowsOf(*door, PartStage::Door, "door");
	}

	// walls: the wall family's pieces linked by plan distance (turret bases join a wall, they never link two)
	std::vector<std::size_t> parent(family.size());
	std::iota(parent.begin(), parent.end(), std::size_t{ 0 });
	const auto root = [&](std::size_t i)
	{
		while (parent[i] != i)
			i = parent[i] = parent[parent[i]];
		return i;
	};
	const auto dist2 = [](const PlacedInstance& a, const PlacedInstance& b) { return (a.x - b.x) * (a.x - b.x) + (a.z - b.z) * (a.z - b.z); };
	std::map<std::pair<long, long>, std::vector<std::size_t>> grid;
	for (std::size_t i = 0; i < family.size(); ++i)
		if (family[i].role != "turret")
			grid[{ std::lround(std::floor(family[i].at->x / kLink)), std::lround(std::floor(family[i].at->z / kLink)) }].push_back(i);
	const auto nearCells = [&](const PlacedInstance& p, double reach, const auto& fn)
	{
		const long cx = std::lround(std::floor(p.x / kLink)), cz = std::lround(std::floor(p.z / kLink)), span = static_cast<long>(std::ceil(reach / kLink));
		for (long dz = -span; dz <= span; ++dz)
			for (long dx = -span; dx <= span; ++dx)
				if (const auto it = grid.find({ cx + dx, cz + dz }); it != grid.end())
					for (std::size_t j : it->second)
						if (dist2(p, *family[j].at) < reach * reach)
							fn(j);
	};
	for (std::size_t i = 0; i < family.size(); ++i)
		if (family[i].role != "turret")
			nearCells(*family[i].at, kLink, [&](std::size_t j) { parent[root(j)] = root(i); });
	for (std::size_t i = 0; i < family.size(); ++i)
		if (family[i].role == "turret")
		{
			double best = 1e30;
			std::size_t to = i;
			nearCells(*family[i].at, kLink, [&](std::size_t j) { if (const double d = dist2(*family[i].at, *family[j].at); d < best) { best = d; to = j; } });
			parent[i] = root(to);
		}
	std::map<std::size_t, std::vector<std::size_t>> walls;
	for (std::size_t i = 0; i < family.size(); ++i)
		walls[root(i)].push_back(i);

	std::map<std::string, int> nameCount;
	std::size_t fenceOnly = 0;
	for (const auto& [id, members] : walls)
	{
		std::map<std::string, int> count;
		const Row* first = nullptr;
		double box[4] = { 1e30, 1e30, -1e30, -1e30 };
		std::set<std::pair<int, int>> cells;
		for (std::size_t i : members)
		{
			const Row& r = family[i];
			++count[r.role];
			if (r.role == "wall" && first == nullptr)
				first = &r;
			box[0] = std::min(box[0], r.at->x);
			box[1] = std::min(box[1], r.at->z);
			box[2] = std::max(box[2], r.at->x);
			box[3] = std::max(box[3], r.at->z);
			cells.insert({ r.at->positionCell.x, r.at->positionCell.z });
		}
		if (first == nullptr)
		{
			++fenceOnly;
			continue;
		}
		double o[3] = { std::round(first->at->x), std::round(first->at->y), std::round(first->at->z) };
		std::string name = "wall_" + std::to_string(first->at->positionCell.x) + "_" + std::to_string(first->at->positionCell.z);
		if (const int n = nameCount[name]++; n > 0)
			name += "_" + std::to_string(n);

		std::ostringstream site;
		site << std::setprecision(10) << "# made wall site " << name << ": every town-wall piece of one wall, local to the world point " << o[0] << " " << o[1] << " " << o[2] << ".\n"
			<< "# Made by wallSites from the world data. Fields are tab-separated. File paths are relative to the Kenshi install directory; an empty one = the row has none.\n"
			<< "#\n# piece\trole\trecord\tdrawn mesh\tcollision\ttexture\tqw qx qy qz\tx y z\tscale\n";
		const auto piece = [&](const Row& r)
		{
			const PlacedInstance& p = *r.at;
			site << "piece\t" << r.role << "\t" << r.name << "\t" << r.mesh << "\t" << r.col << "\t" << r.tex << "\t" << p.qw << " " << p.qx << " " << p.qy << " " << p.qz << "\t"
				<< p.x - o[0] << " " << p.y - o[1] << " " << p.z - o[2] << "\t" << p.scale << "\n";
		};
		std::set<std::string> meshes;
		std::set<const PlacedInstance*> walled;
		for (std::size_t i : members)
		{
			piece(family[i]);
			meshes.insert(family[i].mesh);
			walled.insert(family[i].at);
		}
		// houses and doors within kHouse of a piece (not of a turret)
		int houseRows = 0;
		for (const Row& h : houses)
		{
			if (walled.count(h.at) != 0 || h.at->x < box[0] - kHouse || h.at->x > box[2] + kHouse || h.at->z < box[1] - kHouse || h.at->z > box[3] + kHouse)
				continue;
			bool close = false;
			for (std::size_t i : members)
				close = close || (family[i].role != "turret" && dist2(*h.at, *family[i].at) < kHouse * kHouse);
			if (close)
			{
				piece(h);
				++houseRows;
			}
		}
		// the blocks' own nodes: child instances of the part record
		for (const char* kind : { "lightmount", "turretnode" })
		{
			site << "#\n# " << kind << "\tmesh\tx y z (in that mesh's frame)\n";
			for (const std::string& mesh : meshes)
				for (const kdata::Instance& inst : partOfMesh.at(mesh)->instances)
					// the node records: 2998-gamedata.base "n-turret node", 5333-gamedata.base "n-light mount node"
					if (inst.targetStringID == (std::strcmp(kind, "turretnode") == 0 ? "2998-gamedata.base" : "5333-gamedata.base"))
						{
							char at[96];
							std::snprintf(at, sizeof at, "%.3f %.3f %.3f", floatAt(inst, 0), floatAt(inst, 1), floatAt(inst, 2));
							site << kind << "\t" << mesh << "\t" << at << "\n";
						}
		}
		WallSite made;
		made.name = name;
		made.origin = { o[0], o[1], o[2] };
		made.box = { box[0], box[1], box[2], box[3] };
		made.roles = count;
		made.houseRows = houseRows;
		for (const auto& [cx, cz] : cells)
			made.cells.push_back({ cx, cz });
		made.text = site.str();
		sites.push_back(std::move(made));
	}
	if (census != nullptr)
		*census = { family.size(), walls.size(), fenceOnly };
	return sites;
}

MadeWalls::MadeWalls(const kdata::GameData& gameData, const std::vector<PlacedInstance>& placed, std::string_view dataDir)
	: sites_(wallSites(gameData, placed, dataDir))
{
	std::filesystem::path data{ std::string(dataDir) };
	if (data.filename().empty())
		data = data.parent_path();
	root_ = data.parent_path().string();
	walls_.resize(sites_.size());
	tried_.resize(sites_.size(), false);
}

std::shared_ptr<const MadeWall> MadeWalls::build(std::size_t i) const
{
	const WallSite& site = sites_[i];
	auto made = std::make_shared<MadeWall>();
	made->name = site.name;
	std::string err;
	if (!kwall::generate(site.text, site.name, root_, false, made->wall, err))
		std::fprintf(stderr, "made wall %s: %s; its placed blocks stay\n", site.name.c_str(), err.c_str());
	else if (!made->wall.stations.empty())
	{
		kwall::Wall& w = made->wall;
		made->min = { 1e300, 1e300, 1e300 };
		made->max = { -1e300, -1e300, -1e300 };
		const auto world = [&](std::array<double, 3>& p, bool bound)
		{
			for (std::size_t k = 0; k < 3; ++k)
			{
				p[k] += site.origin[k];
				if (bound)
				{
					made->min[k] = std::min(made->min[k], p[k]);
					made->max[k] = std::max(made->max[k], p[k]);
				}
			}
		};
		for (auto& r : w.replaced)
			world(r.at, false);
		for (auto& s : w.stations)
		{
			world(s.inner, true);
			world(s.outer, true);
		}
		for (auto& patch : w.patches)
			for (auto& p : patch.at)
				world(p, true);
		for (auto& box : w.boxes)
			for (auto& p : box)
				world(p, true);
		for (auto& m : w.mounts)
		{
			world(m.at, false);
			if (m.fromGame)
				world(m.was, false);
		}
		return made;
	}
	return nullptr;
}

std::size_t MadeWalls::prepare(const std::vector<std::size_t>& wanted, unsigned threads)
{
	// The generation runs outside mutex_ (kwall::generate is re-entrant); the results go in under it.
	std::vector<std::size_t> todo;
	{
		const std::lock_guard<std::mutex> lock(mutex_);
		for (std::size_t i : wanted)
			if (i < sites_.size() && !tried_[i])
				todo.push_back(i);
	}
	// the biggest sites first: the long walls set the finish, the small ones fill in behind them
	std::sort(todo.begin(), todo.end(), [&](std::size_t a, std::size_t b) { return sites_[a].text.size() > sites_[b].text.size(); });
	std::vector<std::shared_ptr<const MadeWall>> built(todo.size());
	std::atomic<std::size_t> next{ 0 };
	const auto work = [&]() { for (std::size_t k; (k = next++) < todo.size();) built[k] = build(todo[k]); };
	std::vector<std::thread> pool;
	for (unsigned t = 1; t < std::min<std::size_t>(threads, todo.size()); ++t)
		pool.emplace_back(work);
	work();
	for (std::thread& t : pool)
		t.join();
	const std::lock_guard<std::mutex> lock(mutex_);
	for (std::size_t k = 0; k < todo.size(); ++k)
		if (!tried_[todo[k]])
		{
			tried_[todo[k]] = true;
			walls_[todo[k]] = std::move(built[k]);
		}
	return todo.size();
}

std::shared_ptr<const MadeWall> MadeWalls::wall(std::size_t i)
{
	const std::lock_guard<std::mutex> lock(mutex_);
	if (i >= sites_.size())
		return nullptr;
	if (!tried_[i])
	{
		tried_[i] = true;
		walls_[i] = build(i);
	}
	return walls_[i];
}

std::vector<std::shared_ptr<const MadeWall>> MadeWalls::inCells(ZoneCell min, ZoneCell max)
{
	std::vector<std::shared_ptr<const MadeWall>> out;
	const std::lock_guard<std::mutex> lock(mutex_);
	for (std::size_t i = 0; i < sites_.size(); ++i)
	{
		const WallSite& site = sites_[i];
		if (std::none_of(site.cells.begin(), site.cells.end(), [&](const ZoneCell& c) { return c.x >= min.x && c.x <= max.x && c.z >= min.z && c.z <= max.z; }))
			continue;
		if (!tried_[i])
		{
			tried_[i] = true;
			walls_[i] = build(i);
		}
		if (walls_[i])
			out.push_back(walls_[i]);
	}
	return out;
}

} // namespace kworld
