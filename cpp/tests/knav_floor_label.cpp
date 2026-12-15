// The floor label (docs/formats/NAVMESH_CACHE.md "Floor label") on a made building: a floor-0 slab, a stairs part (42 deg ramp, 56 u rise, floor 0)
// and a floor-1 deck, all inside one interior-mask box, plus an entrance step (floor 0) outside the box.
//  - the ramp is cut at the stairs part's 70 % line; the piece above is floor 1 with stairTop, the piece below floor 0;
//  - the slab is floor 0, the deck floor 1, the step outdoors; another building's part over the ramp is culled (the interior cull);
//  - after nativeTiles the polygon flags carry floor + 1 in bits 12..14 and 0x800 on the hotspot only; no polygon spans the line;
//  - NavQuery::floorAt reads them back;
//  - the cut keeps the mesh joined (mesh_edit carries the links by name): an uncut neighbour takes the crossing corner, a partner of another length
//    (T-junction) stays paired, a partner with near-duplicate corners pairs stretch by stretch; no pair lost, no component added.

#include "knav/native_tiles.hpp"
#include "knav/navmesh.hpp"
#include "knav/travel.hpp"
#include "kworld/heightmap.hpp"
#include "test_util.hpp"
#include "zone_floors.hpp"

#include <DetourNavMesh.h>

#include <algorithm>
#include <cmath>
#include <iostream>
#include <map>
#include <memory>
#include <numbers>
#include <string>
#include <vector>

namespace
{

constexpr double kX0 = kworld::kWorldMin + 20 * kworld::kZoneSize + 64.0, kZ0 = kworld::kWorldMin + 32 * kworld::kZoneSize + 64.0;
constexpr double kY0 = 100.0, kRise = 56.0, kSlope = 42.0;
const double kRun = kRise / std::tan(kSlope * std::numbers::pi / 180.0);
const double kXa = kX0 + 40, kXb = kXa + kRun, kXd = kXb + 40;
const double kLine = kY0 + 0.7 * kRise;

using Quad = std::array<std::array<double, 3>, 4>;

// faces from quads, opposite edges paired by vertex ids
knav::native::Mesh makeMesh(const std::vector<std::array<double, 3>>& verts, const std::vector<std::vector<std::uint32_t>>& quads, const std::string& info)
{
	knav::native::Mesh mesh;
	mesh.info = info;
	mesh.vertices = verts;
	std::map<std::pair<std::uint32_t, std::uint32_t>, std::int32_t> at;
	for (const auto& quad : quads)
	{
		knav::native::Face face;
		face.startEdge = static_cast<std::uint32_t>(mesh.edges.size());
		face.numEdges = static_cast<std::uint16_t>(quad.size());
		for (std::size_t i = 0; i < quad.size(); ++i)
		{
			knav::native::Edge e;
			e.a = quad[i];
			e.b = quad[(i + 1) % quad.size()];
			at[{ e.a, e.b }] = static_cast<std::int32_t>(mesh.edges.size());
			mesh.edges.push_back(e);
		}
		mesh.faces.push_back(face);
	}
	for (std::size_t f = 0; f < mesh.faces.size(); ++f)
		for (std::uint32_t k = 0; k < mesh.faces[f].numEdges; ++k)
		{
			knav::native::Edge& e = mesh.edges[mesh.faces[f].startEdge + k];
			const auto twin = at.find({ e.b, e.a });
			if (twin != at.end())
			{
				e.oppositeEdge = twin->second;
				for (std::size_t g = 0; g < mesh.faces.size(); ++g)
					if (static_cast<std::uint32_t>(twin->second) >= mesh.faces[g].startEdge && static_cast<std::uint32_t>(twin->second) < mesh.faces[g].startEdge + mesh.faces[g].numEdges)
						e.oppositeFace = static_cast<std::int32_t>(g);
			}
		}
	return mesh;
}

// a part's shape: the quad as two triangles
kworld::WorldShape partShape(const Quad& q, int floor, int part, bool stairs)
{
	kworld::WorldShape s;
	for (const auto& p : q)
		for (int a = 0; a < 3; ++a)
			s.vertices.push_back(static_cast<float>(p[a]));
	s.indices = { 0, 1, 2, 0, 2, 3 };
	s.floor = static_cast<std::int8_t>(floor);
	s.partIndex = static_cast<std::int16_t>(part);
	s.stairPart = stairs;
	return s;
}

// the mask: a closed box
kworld::WorldShape maskBox(const std::array<double, 3>& mn, const std::array<double, 3>& mx)
{
	kworld::WorldShape s;
	for (int i = 0; i < 8; ++i)
	{
		s.vertices.push_back(static_cast<float>(i & 1 ? mx[0] : mn[0]));
		s.vertices.push_back(static_cast<float>(i & 2 ? mx[1] : mn[1]));
		s.vertices.push_back(static_cast<float>(i & 4 ? mx[2] : mn[2]));
	}
	s.indices = { 0, 1, 3, 0, 3, 2, 4, 6, 7, 4, 7, 5, 0, 4, 5, 0, 5, 1, 2, 3, 7, 2, 7, 6, 0, 2, 6, 0, 6, 4, 1, 5, 7, 1, 7, 3 };
	for (int a = 0; a < 3; ++a)
	{
		s.min[a] = static_cast<float>(mn[a]);
		s.max[a] = static_cast<float>(mx[a]);
	}
	return s;
}

double faceLo(const knav::native::Mesh& m, const knav::native::Face& f, int axis, bool hi)
{
	double v = hi ? -1e30 : 1e30;
	for (std::uint32_t k = 0; k < f.numEdges; ++k)
	{
		const double y = m.vertices[m.edges[f.startEdge + k].a][static_cast<std::size_t>(axis)];
		v = hi ? std::max(v, y) : std::min(v, y);
	}
	return v;
}

} // namespace

int main()
{
	try
	{
		const double y1 = kY0 + kRise, z1 = kZ0 + 16;
		// interior: slab 0..3, ramp 1-4-5-2, deck 4-6-7-5; the world mesh: the entrance step outside the mask (x < kX0)
		knav::native::Mesh interior = makeMesh({ { kX0, kY0, kZ0 }, { kXa, kY0, kZ0 }, { kXa, kY0, z1 }, { kX0, kY0, z1 }, { kXb, y1, kZ0 }, { kXb, y1, z1 },
			{ kXd, y1, kZ0 }, { kXd, y1, z1 } }, { { 0, 1, 2, 3 }, { 1, 4, 5, 2 }, { 4, 6, 7, 5 } }, "interior");
		knav::native::Mesh world = makeMesh({ { kX0 - 12, kY0, kZ0 }, { kX0 - 2, kY0, kZ0 }, { kX0 - 2, kY0, z1 }, { kX0 - 12, kY0, z1 } }, { { 0, 1, 2, 3 } }, "");
		world.faces[0].top = true;
		auto shapes = std::make_shared<std::vector<kworld::WorldShape>>();
		shapes->push_back(partShape({ { { kX0, kY0, kZ0 }, { kXa, kY0, kZ0 }, { kXa, kY0, z1 }, { kX0, kY0, z1 } } }, 0, 0, false));
		shapes->push_back(partShape({ { { kXa, kY0, kZ0 }, { kXb, y1, kZ0 }, { kXb, y1, z1 }, { kXa, kY0, z1 } } }, 0, 1, true));
		shapes->push_back(partShape({ { { kXb, y1, kZ0 }, { kXd, y1, kZ0 }, { kXd, y1, z1 }, { kXb, y1, z1 } } }, 1, 2, false));
		shapes->push_back(partShape({ { { kX0 - 12, kY0, kZ0 }, { kX0 - 2, kY0, kZ0 }, { kX0 - 2, kY0, z1 }, { kX0 - 12, kY0, z1 } } }, 0, 3, false)); // the step
		auto mask = std::make_shared<std::vector<kworld::WorldShape>>();
		mask->push_back(maskBox({ kX0 - 1, kY0 - 5, kZ0 - 1 }, { kXd + 1, y1 + 30, z1 + 1 }));
		kworld::AreaGeometry area;
		area.buildings.emplace_back();
		area.buildings.back().id = "test";
		area.buildings.back().shapes = shapes;
		area.buildings.back().mask = mask;
		// another building's floor-0 part 2.4 u over the upper ramp's centre (the Hub's wall in the Watchtower's first flight, kenshi-k16.7.651):
		// it lies inside the test building's interior space, so the interior cull takes it away whole
		auto wall = std::make_shared<std::vector<kworld::WorldShape>>();
		wall->push_back(partShape({ { { kXa, 150, kZ0 }, { kXb, 150, kZ0 }, { kXb, 150, z1 }, { kXa, 150, z1 } } }, 0, 0, false));
		area.buildings.emplace_back();
		area.buildings.back().id = "wall";
		area.buildings.back().shapes = wall;

		const knav::FloorLabelStats stats = knav::labelFloors(world, { &interior }, area);
		test::require(stats.partTrisCulled == 2 && stats.parts == 4 && stats.stairsParts == 1, "the wall culled, four parts, one stairs");
		test::require(stats.facesCut == 1 && stats.facesUncut == 0, "the ramp is cut once");
		test::require(interior.faces.size() == 4, "slab, ramp below, ramp above, deck");
		test::require(world.faces[0].floor == -1, "the entrance step outside the mask is outdoors");
		std::size_t hot = 0;
		for (const knav::native::Face& face : interior.faces)
		{
			const double lo = faceLo(interior, face, 1, false), hi = faceLo(interior, face, 1, true);
			if (face.stairTop)
			{
				++hot;
				test::require(face.floor == 1 && std::abs(lo - kLine) < 1e-6 && std::abs(hi - y1) < 1e-6, "the hotspot runs from the 70 % line to the landing, floor 1");
			} else if (lo > y1 - 1e-6) {
				test::require(face.floor == 1, "the deck is floor 1");
			} else {
				test::require(face.floor == 0 && hi < kLine + 1e-6, "the slab and the lower ramp are floor 0");
			}
		}
		test::require(hot == 1, "one hotspot face");
		for (const knav::native::Edge& e : interior.edges)
			test::require(e.oppositeFace < 0 || interior.edges[static_cast<std::size_t>(e.oppositeEdge)].oppositeEdge == &e - interior.edges.data(), "the opposites are mutual");

		// the cut keeps the mesh joined (knav_outpost_floor2 parted at a cut): a world ramp A (top face) beside a sloped face B that is not a top face
		// and is not cut, and a landing L whose edge is longer than A's upper edge it is paired with (a T-junction, as native meshes have)
		{
			knav::native::Mesh w2 = makeMesh({ { kXa, kY0, kZ0 }, { kXb, y1, kZ0 }, { kXb, y1, z1 }, { kXa, kY0, z1 }, { kXa, kY0, z1 + 8 }, { kXb, y1, z1 + 8 },
				{ kXb, y1, kZ0 - 8 }, { kXd, y1, kZ0 - 8 }, { kXd, y1, z1 }, { kXa, kY0, kZ0 - 8 }, { kXb, y1, kZ0 - 8 }, { kXb + 0.01, y1, kZ0 + 0.01 },
				{ kXa + 0.01, kY0, kZ0 + 0.01 } }, { { 0, 1, 2, 3 }, { 3, 2, 5, 4 }, { 6, 7, 8, 2 }, { 9, 10, 11, 12 } }, "");
			w2.faces[0].top = true;
			w2.faces[2].top = true;
			w2.faces[3].top = true;
			const auto pair = [&](int x, int y)
			{
				w2.edges[static_cast<std::size_t>(x)].oppositeEdge = y;
				w2.edges[static_cast<std::size_t>(y)].oppositeEdge = x;
				w2.edges[static_cast<std::size_t>(x)].oppositeFace = y / 4;
				w2.edges[static_cast<std::size_t>(y)].oppositeFace = x / 4;
			};
			pair(1, 11); // A's 1 -> 2 against L's 2 -> 6
			pair(0, 14); // A's 0 -> 1 against A2's 11 -> 12: a second ramp whose corners are near-duplicates of A's (0.01 u off)
			auto shapes2 = std::make_shared<std::vector<kworld::WorldShape>>();
			shapes2->push_back(partShape({ { { kXa, kY0, kZ0 - 8 }, { kXb, y1, kZ0 - 8 }, { kXb, y1, z1 }, { kXa, kY0, z1 } } }, 0, 0, true));
			shapes2->push_back(partShape({ { { kXb, y1, kZ0 - 8 }, { kXd, y1, kZ0 - 8 }, { kXd, y1, z1 }, { kXb, y1, z1 } } }, 1, 1, false));
			kworld::AreaGeometry area2;
			area2.buildings.emplace_back();
			area2.buildings.back().id = "test2";
			area2.buildings.back().shapes = shapes2;
			const knav::FloorLabelStats s2 = knav::labelFloors(w2, {}, area2);
			test::require(s2.facesCut == 2 && w2.faces.size() == 6, "the top ramps A and A2 are cut, B and L are not");
			std::size_t paired = 0, bEdges = 0;
			for (const knav::native::Face& face : w2.faces)
				if (!face.top)
					bEdges = face.numEdges;
			for (const knav::native::Edge& e : w2.edges)
				if (e.oppositeFace >= 0)
				{
					++paired;
					test::require(w2.edges[static_cast<std::size_t>(e.oppositeEdge)].oppositeEdge == &e - w2.edges.data(), "the opposites are mutual after the cut");
				}
			test::require(bEdges == 5, "B takes the crossing corner on the edge it shares with A");
			test::require(s2.pairsLost == 0 && s2.partsUnpaired == 0 && s2.asymmetry == 0 && s2.componentsLost == 0, "the cut carries every link");
			test::require(paired == 14, "A's two pieces stay joined to each other, to B (both halves), to L (the longer edge) and to A2's pieces (near-duplicate corners)");
		}

		// the tiles and the query
		const knav::NavConfig config = knav::configForWorldZones({ 20, 32 }, { 20, 32 });
		std::vector<knav::TileCoord> coords;
		for (int z = config.window.z0; z <= config.window.z1; ++z)
			for (int x = config.window.x0; x <= config.window.x1; ++x)
				coords.push_back({ x, z });
		const knav::NavMesh navmesh = knav::NavMesh::fromTiles(config, knav::nativeTiles(config, { world, interior }, coords));
		std::size_t flagged = 0, polys = 0;
		for (const knav::BakedTile& baked : navmesh.tiles())
		{
			const dtMeshTile* tile = navmesh.detour().getTileAt(baked.x, baked.z, 0);
			if (tile == nullptr)
				continue;
			for (int p = 0; p < tile->header->polyCount; ++p)
			{
				double lo = 1e9, hi = -1e9, x = 0;
				for (int v = 0; v < tile->polys[p].vertCount; ++v)
				{
					lo = std::min(lo, static_cast<double>(tile->verts[3 * tile->polys[p].verts[v] + 1]));
					hi = std::max(hi, static_cast<double>(tile->verts[3 * tile->polys[p].verts[v] + 1]));
					x += tile->verts[3 * tile->polys[p].verts[v]] / tile->polys[p].vertCount;
				}
				const unsigned flags = tile->polys[p].flags;
				++polys;
				test::require(!(lo < kLine - 0.5 && hi > kLine + 0.5), "no polygon spans the line");
				const int floor = knav::floorOfFlags(flags);
				if (flags & knav::kStairTopFlag)
				{
					++flagged;
					test::require(floor == 1 && lo > kLine - 0.5, "a hotspot polygon is floor 1, above the line");
				} else if (x < kX0) {
					test::require(floor == -1, "the step polygon is outdoors");
				} else {
					test::require(floor == (lo > kLine - 0.5 ? 1 : 0), "the other polygons: floor 0 under the line, 1 over it");
				}
			}
		}
		test::require(polys >= 5 && flagged >= 1, "the tiles hold the pieces, the hotspot flagged");
		knav::NavQuery query(navmesh);
		const knav::Point box{ 1.0f, 2.0f, 1.0f };
		int floor = -9;
		bool top = true;
		const auto at = [&](double x, double y, const char* what, int want, bool wantTop)
		{
			test::require(query.floorAt({ static_cast<float>(x), static_cast<float>(y), static_cast<float>(kZ0 + 8) }, box, floor, top) && floor == want && top == wantTop, what);
		};
		at(kX0 + 20, kY0, "floorAt: the slab is floor 0", 0, false);
		at(kXa + kRun * 0.3, kY0 + kRise * 0.3, "floorAt: low on the ramp is floor 0", 0, false);
		at(kXa + kRun * 0.9, kY0 + kRise * 0.9, "floorAt: high on the ramp is floor 1, hotspot", 1, true);
		at(kXb + 20, y1, "floorAt: the deck is floor 1", 1, false);
		at(kX0 - 7, kY0, "floorAt: the step is outdoors", -1, false);
		std::cout << "knav_floor_label: ok\n";
	} catch (const std::exception& e) {
		std::cerr << "knav_floor_label: FAIL: " << e.what() << "\n";
		return 1;
	}
	return 0;
}
