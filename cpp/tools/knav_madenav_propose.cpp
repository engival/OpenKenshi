// knav_madenav_propose: the made-navmesh layout proposer over every building type with an interior mask (kenshi-k16.7.662).
//   knav_madenav_propose OUT_DIR [--data DIR] [--type RECORD_ID] [--sample N]  (N placements per type; default every placement)
// Writes OUT_DIR/<record id>.madenav.tsv per type (format: docs/reference/GROUND_NAVGEN.md "Made navmesh proposer") and OUT_DIR/checks.tsv, worst first:
// placements, blocks, UNSURE polygons, made area against the shipped navtiles' (sampled placements, interior and outdoor apart), whether the door joins the
// outside, and the edges that leave the interior volume other than at the door. Headless; nothing reads the proposals.
#include "kdata/gamedata.hpp"
#include "knav/native.hpp"
#include "kworld/collision.hpp"
#include "kworld/coords.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/heightmap.hpp"
#include "kworld/navhash_source.hpp"
#include "kworld/zones.hpp"
#include "special/madenav_propose.hpp"
#include "tool_args.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>

namespace
{

using V2 = std::array<double, 2>;
using V3 = std::array<double, 3>;

V3 place(const kworld::PlacedInstance& p, const V3& v)
{
	// world = origin + R(q) * local
	const double w = p.qw, x = p.qx, y = p.qy, z = p.qz;
	return { p.x + (1 - 2 * (y * y + z * z)) * v[0] + 2 * (x * y - w * z) * v[1] + 2 * (x * z + w * y) * v[2],
		p.y + 2 * (x * y + w * z) * v[0] + (1 - 2 * (x * x + z * z)) * v[1] + 2 * (y * z - w * x) * v[2],
		p.z + 2 * (x * z - w * y) * v[0] + 2 * (y * z + w * x) * v[1] + (1 - 2 * (x * x + y * y)) * v[2] };
}

double area2(const std::vector<V2>& r)
{
	double a = 0;
	for (std::size_t i = 0; i < r.size(); ++i)
		a += r[i][0] * r[(i + 1) % r.size()][1] - r[(i + 1) % r.size()][0] * r[i][1];
	return a / 2;
}

// subject clipped by a convex clip polygon (Sutherland-Hodgman), the area left
double clippedArea(std::vector<V2> subject, std::vector<V2> clip)
{
	if (area2(clip) < 0)
		std::reverse(clip.begin(), clip.end());
	for (std::size_t i = 0; i < clip.size() && !subject.empty(); ++i)
	{
		const V2 &a = clip[i], &b = clip[(i + 1) % clip.size()];
		const auto side = [&](const V2& p) { return (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0]); };
		std::vector<V2> next;
		for (std::size_t j = 0; j < subject.size(); ++j)
		{
			const V2 &p = subject[j], &q = subject[(j + 1) % subject.size()];
			const double sp = side(p), sq = side(q);
			if (sp >= 0)
				next.push_back(p);
			if ((sp >= 0) != (sq >= 0))
			{
				const double t = sp / (sp - sq);
				next.push_back({ p[0] + t * (q[0] - p[0]), p[1] + t * (q[1] - p[1]) });
			}
		}
		subject = std::move(next);
	}
	return std::fabs(area2(subject));
}

struct Row
{
	std::string id, name;
	bool ruin = false, hasDoor = false;
	std::string doorReason, volumeReason, shipNote;
	std::size_t noUid = 0, noMesh = 0, baseSolids = 0, volumes = 0, outSampled = 0;
	double madeRoof = 0;
	std::size_t placements = 0, blocks = 0, unsurePolys = 0, unsureBuilding = 0, sampled = 0, matched = 0;
	double madeIn = 0, madeOut = 0, shipIn = 0, shipOut = 0;
	bool doorOutside = false;
	std::size_t leaks = 0, wallsOut = 0;
	double score = 0;
	std::string error;
};

}

int main(int argc, char** argv)
{
	tool_args(argc, argv, "knav_madenav_propose OUT_DIR [--data DIR] [--type RECORD_ID] [--sample N]  (N placements per type; default every placement)", { "--data", "--type", "--sample" });
	std::string out, dataDir = KENSHI_DATA, only;
	std::size_t sample = 0;	// 0: every placement
	for (int a = 1; a < argc; ++a)
	{
		const std::string arg = argv[a];
		if (arg == "--data" && a + 1 < argc) dataDir = argv[++a];
		else if (arg == "--type" && a + 1 < argc) only = argv[++a];
		else if (arg == "--sample" && a + 1 < argc) sample = std::stoul(argv[++a]);
		else if (out.empty()) out = arg;
	}
	if (out.empty())
	{
		std::fprintf(stderr, "usage: knav_madenav_propose OUT_DIR [--data DIR] [--type RECORD_ID] [--sample N]  (N placements per type; default every placement)\n");
		return 2;
	}
	try
	{
		std::filesystem::create_directories(out);
		const auto terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		const kdata::GameData gd = kworld::loadMergedGameData(dataDir);
		const auto zones = kworld::Zones::load(dataDir);
		const auto placed = zones.placeMerged(terrain, gd);
		kworld::CollisionLibrary lib(dataDir, gd);
		const std::string tiles = knav::native::navtilesDir(dataDir);
		std::map<std::pair<int, int>, std::vector<knav::native::Mesh>> tileCache;
		const auto tile = [&](int i, int j) -> const std::vector<knav::native::Mesh>&
		{
			auto it = tileCache.find({ i, j });
			if (it == tileCache.end())
			{
				std::vector<knav::native::Mesh> m;
				try { m = knav::native::loadTile(tiles, i, j); } catch (const std::exception&) {}
				it = tileCache.emplace(std::make_pair(i, j), std::move(m)).first;
			}
			return it->second;
		};

		// the shell key: building type + destroyed (placementRuined: spawned as a ruin)
		std::map<std::string, std::vector<const kworld::PlacedInstance*>> byType;
		for (const kworld::PlacedInstance& p : placed)
			if (only.empty() || p.buildingID == only)
				byType[p.buildingID + (kworld::placementRuined(gd, p) ? "#ruin" : "")].push_back(&p);
		// the shipped interior of a placement, by its real link: the tile's interior Info is the placement's saved uid (NAVHASH.md)
		std::map<std::pair<int, int>, std::map<std::string, const knav::native::Mesh*>> linked;
		std::map<std::pair<int, int>, std::set<std::string>> hasUid;	// instance ids the zone data gives a saved uid
		const auto shippedOf = [&](const kworld::PlacedInstance& p, int& why) -> const knav::native::Mesh*
		{
			why = 1;
			for (const kworld::ZoneCell cell : { p.cell, p.positionCell })
			{
				auto it = linked.find({ cell.x, cell.z });
				if (it == linked.end())
				{
					std::map<std::string, const knav::native::Mesh*> byInstance;
					std::map<std::uint64_t, std::string> byUid;
					try
					{
						for (const kworld::NavPlaced& n : kworld::loadNavZone(dataDir, cell, gd))
							if (n.uid != 0)
							{
								byUid.emplace(n.uid, n.instanceID);
								hasUid[{ cell.x, cell.z }].insert(n.instanceID);
							}
					} catch (const std::exception&) {}
					for (const knav::native::Mesh& m : tile(cell.x, cell.z))
						if (m.interior())
						{
							const std::uint64_t uid = std::stoull(m.info, nullptr, 16);
							auto f = byUid.find(uid);
							if (f == byUid.end())
								f = byUid.find(uid & 0xffffff);
							if (f != byUid.end())
								byInstance[f->second] = &m;
						}
					it = linked.emplace(std::make_pair(cell.x, cell.z), std::move(byInstance)).first;
				}
				const auto f = it->second.find(p.instanceID);
				if (f != it->second.end())
					return f->second;
				if (hasUid[{ cell.x, cell.z }].count(p.instanceID))
					why = 2;
			}
			return nullptr;
		};
		std::vector<Row> rows;
		for (const auto& [key, list] : byType)
		{
			const std::string id = key.substr(0, key.find('#'));
			const bool ruin = key.size() != id.size();
			std::vector<kworld::WorldShape> mask;
			if (!lib.addInteriorMask(*list.front(), mask) || mask.empty())
				continue;
			Row row;
			row.id = id;
			row.ruin = ruin;
			if (const kdata::Record* r = gd.find(id))
				row.name = r->name;
			row.placements = list.size();
			try
			{
				const knav::Proposal prop = knav::proposeMadeNav(lib, *list.front(), &gd);
				std::ofstream(out + "/" + id + (ruin ? ".ruin" : "") + ".madenav.tsv") << knav::formatProposal(prop, row.name + (ruin ? " (destroyed)" : ""));
				const knav::MadeNav& nav = prop.nav;
				row.blocks = nav.polys.size();
				row.unsureBuilding = prop.unsure.size();
				row.baseSolids = nav.base.size();
				row.volumes = 1 + nav.volumes.size();
				for (const std::string& n : prop.polyNote)
					row.unsurePolys += !n.empty();
				row.hasDoor = std::any_of(nav.polys.begin(), nav.polys.end(), [](const knav::MadeNavPoly& q) { return q.kind == knav::MadeNavPoly::Kind::Door; });
				for (const std::string& u : prop.unsure)
				{
					if (u.rfind("no door faces", 0) == 0)
						row.doorReason = u;
					if (u.rfind("interior volume", 0) == 0 || u.rfind("the interior mask", 0) == 0 || u.rfind("no interior volume", 0) == 0)
						row.volumeReason += (row.volumeReason.empty() ? "" : " | ") + u;
				}
				const auto links = knav::madeNavLinks(nav);
				std::set<std::pair<std::size_t, std::size_t>> shared;
				for (const knav::MadeNavLink& l : links)
				{
					shared.insert({ l.a, l.edgeA });
					shared.insert({ l.b, l.edgeB });
					const bool aDoor = nav.polys[l.a].kind == knav::MadeNavPoly::Kind::Door, bDoor = nav.polys[l.b].kind == knav::MadeNavPoly::Kind::Door;
					if (nav.polys[l.a].interior != nav.polys[l.b].interior)
					{
						if (!aDoor && !bDoor) ++row.leaks;
					} else if (aDoor != bDoor && (aDoor ? nav.polys[l.b] : nav.polys[l.a]).interior == false)
						row.doorOutside = true;
					if ((aDoor && !nav.polys[l.b].interior) || (bDoor && !nav.polys[l.a].interior))
						row.doorOutside = true;
				}
				const auto solids = knav::madeNavInteriorSolids(nav);
				for (std::size_t i = 0; i < nav.polys.size(); ++i)
				{
					const knav::MadeNavPoly& q = nav.polys[i];
					std::vector<V2> xz;
					for (const V3& c : q.corners)
						xz.push_back({ c[0], c[2] });
					const double a = std::fabs(area2(xz));
					// outdoors above the ground floor (a roof, a deck) is on the shipped interior mesh: counted with the interior
					if (q.interior) row.madeIn += a;
					else if (q.floor >= 1) row.madeRoof += a;
					else row.madeOut += a;
					if (!q.interior || q.kind == knav::MadeNavPoly::Kind::Door)
						continue;
					for (std::size_t e = 0; e < q.corners.size(); ++e)
					{
						if (shared.count({ i, e }))
							continue;
						const V3 &p0 = q.corners[e], &p1 = q.corners[(e + 1) % q.corners.size()];
						const V3 mid = { (p0[0] + p1[0]) / 2, (p0[1] + p1[1]) / 2 + 1.0, (p0[2] + p1[2]) / 2 };
						row.wallsOut += !knav::solid::inside(solids, mid, 1.0);
					}
				}
				// the shipped navtiles at every placement: its interior by the link, the outdoor faces under the made outdoor polygons
				const std::size_t step = sample > 0 ? std::max<std::size_t>(1, list.size() / sample) : 1;
				for (std::size_t k = 0; k < list.size(); k += step)
				{
					const kworld::PlacedInstance& p = *list[k];
					++row.sampled;
					int why = 0;
					const knav::native::Mesh* best = shippedOf(p, why);
					if (best == nullptr)
					{
						(why == 2 ? row.noMesh : row.noUid)++;
						continue;
					}
					++row.matched;
					for (const knav::native::Face& f : best->faces)
					{
						std::vector<V2> r;
						for (std::uint32_t e = f.startEdge; e < f.startEdge + f.numEdges; ++e)
							r.push_back({ best->vertices[best->edges[e].a][0], best->vertices[best->edges[e].a][2] });
						row.shipIn += std::fabs(area2(r));
					}
					double outA = 0;
					if (row.outSampled++ < 6)	// the outdoor comparison is the costly one: the first six linked placements
					for (const knav::native::Mesh& m : tile(p.positionCell.x, p.positionCell.z))
						if (!m.interior())
							for (const knav::MadeNavPoly& q : nav.polys)
							{
								if (q.interior || q.floor >= 1)
									continue;
								std::vector<V2> clip;
								double ylo = 1e300, yhi = -1e300;
								for (const V3& c : q.corners)
								{
									const V3 w = place(p, c);
									clip.push_back({ w[0], w[2] });
									ylo = std::min(ylo, w[1]);
									yhi = std::max(yhi, w[1]);
								}
								double cx0 = 1e300, cx1 = -1e300, cz0 = 1e300, cz1 = -1e300;
								for (const V2& c : clip)
								{
									cx0 = std::min(cx0, c[0]); cx1 = std::max(cx1, c[0]);
									cz0 = std::min(cz0, c[1]); cz1 = std::max(cz1, c[1]);
								}
								for (const knav::native::Face& f : m.faces)
								{
									const auto& v0 = m.vertices[m.edges[f.startEdge].a];
									if (v0[0] < cx0 - 400 || v0[0] > cx1 + 400 || v0[2] < cz0 - 400 || v0[2] > cz1 + 400)
										continue;
									std::vector<V2> r;
									double ym = 0;
									for (std::uint32_t e = f.startEdge; e < f.startEdge + f.numEdges; ++e)
									{
										r.push_back({ m.vertices[m.edges[e].a][0], m.vertices[m.edges[e].a][2] });
										ym += m.vertices[m.edges[e].a][1] / f.numEdges;
									}
									if (ym >= ylo - 6 && ym <= yhi + 6)
										outA += clippedArea(r, clip);
								}
							}
					row.shipOut += outA;
				}
				if (row.matched > 0)
				{
					row.shipIn /= row.matched;
					row.shipOut /= std::min<std::size_t>(row.matched, 6);
				}
			} catch (const std::exception& e) {
				row.error = e.what();
			}
			const auto off = [](double made, double ship) { return made > 0 && ship > 0 ? std::fabs(std::log(made / ship)) : (made > 0 || ship > 0 ? 3.0 : 0.0); };
			const double madeInAll = row.madeIn + row.madeRoof;
			if (row.matched < row.sampled)
				row.shipNote = std::to_string(row.noMesh) + " placement(s) have a saved uid and no interior mesh in their tile (the shipped bake has none), " + std::to_string(row.noUid) + " have no saved uid in the zone data";
			if (row.hasDoor && !row.doorOutside && row.error.empty() && row.doorReason.empty())
				row.doorReason = "the door's polygon has no outdoor polygon across its outer edge: the interior volume reaches past the door (its neighbours there are tagged interior) or the outdoor polygon ends short of it";
			if (!row.hasDoor)
				row.doorReason = row.doorReason.empty() ? "a door polygon was proposed nowhere" : row.doorReason;
			row.score = (row.error.empty() ? 0.0 : 100.0) + 10.0 * row.leaks + (row.doorOutside ? 0.0 : 10.0) + 0.5 * row.wallsOut + row.unsurePolys + 3.0 * row.unsureBuilding
				+ (row.matched > 0 ? off(madeInAll, row.shipIn) * 5 + off(row.madeOut, row.shipOut) * 2 : 5.0);
			std::fprintf(stderr, "%-34s%s placements %4zu blocks %2zu unsure %zu+%zu in %.0f+%.0f/%.0f out %.0f/%.0f %s\n", id.c_str(), ruin ? " (ruin)" : "", row.placements, row.blocks, row.unsurePolys,
				row.unsureBuilding, row.madeIn, row.madeRoof, row.shipIn, row.madeOut, row.shipOut, row.error.c_str());
			rows.push_back(std::move(row));
		}
		std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.score > b.score; });
		std::ofstream t(out + "/checks.tsv");
		t << "type\tdestroyed\tname\tplacements\tblocks\tunsure_polys\tunsure_building\tvolumes\tbase_solids\tmade_in\tmade_roof\tship_in\tin_ratio\tmade_out\tship_out\tout_ratio\tdoor_poly\tdoor_joins_outside\tedges_leaving_volume\twalls_outside_volume\tsampled\tmatched\tscore\tdoor_note\tvolume_note\tship_note\terror\n";
		for (const Row& r : rows)
		{
			char buf[1024];
			std::snprintf(buf, sizeof buf, "%s\t%s\t%s\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%.0f\t%.0f\t%.0f\t%.2f\t%.0f\t%.0f\t%.2f\t%s\t%s\t%zu\t%zu\t%zu\t%zu\t%.1f\t%s\t%s\t%s\t%s\n", r.id.c_str(), r.ruin ? "yes" : "no", r.name.c_str(), r.placements, r.blocks,
				r.unsurePolys, r.unsureBuilding, r.volumes, r.baseSolids, r.madeIn, r.madeRoof, r.shipIn, r.shipIn > 0 ? (r.madeIn + r.madeRoof) / r.shipIn : 0.0, r.madeOut, r.shipOut,
				r.shipOut > 0 ? r.madeOut / r.shipOut : 0.0, r.hasDoor ? "yes" : "NO", r.doorOutside ? "yes" : "NO", r.leaks, r.wallsOut, r.sampled, r.matched, r.score, r.doorReason.c_str(),
				r.volumeReason.c_str(), r.shipNote.c_str(), r.error.c_str());
			t << buf;
		}
		std::fprintf(stderr, "%zu types, checks in %s/checks.tsv\n", rows.size(), out.c_str());
		return 0;
	} catch (const std::exception& e) {
		std::fprintf(stderr, "knav_madenav_propose: %s\n", e.what());
		return 1;
	}
}
