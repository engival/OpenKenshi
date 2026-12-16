// knav_world_y: the world-y translation on a hand-made mesh (docs/ARCHITECTURE.md "Positions" rule 10, kenshi-ffmi.144).
// One tile: two flat ground polygons at mesh y 0, a deck over the first, a stair that floats above the ground at its foot. The height
// source is a tilted plane, W = 5 + 0.1 x, so a ground polygon's own y (0) is never the answer.
// OUT: a height leaving the query is W on ground, the polygon's own y elsewhere. IN: a world point finds the polygon of its level; a point
// with no level within reach in y finds the ground of its column. snap(out(p)) = p. A groundAtW mesh with no source refuses; no bit = identity.

#include "knav/navmesh.hpp"
#include "knav/travel.hpp"
#include "kworld/error.hpp"
#include "test_util.hpp"

#include <DetourAlloc.h>
#include <DetourNavMeshBuilder.h>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

struct Tilted final : knav::GroundHeights
{
	double groundHeight(double x, double) const override { return 5.0 + 0.1 * x; }
};

constexpr float kCs = 2.0f;
constexpr float kCh = 1.0f;

knav::BakedTile handTile()
{
	// World corners (x, y, z); quantised by cs on x z, ch on y.
	const float corners[][3] = {
		{ 0, 0, 0 }, { 0, 0, 256 }, { 128, 0, 256 }, { 128, 0, 0 }, // 0-3 ground A
		{ 128, 0, 128 }, { 256, 0, 128 }, { 256, 0, 0 }, // 4-6 ground B (with 3)
		{ 32, 60, 32 }, { 32, 60, 96 }, { 96, 60, 96 }, { 96, 60, 32 }, // 7-10 deck over A
		{ 128, 40, 128 }, { 128, 80, 256 }, { 256, 80, 256 }, { 256, 40, 128 }, // 11-14 stair, foot at z 128 (W there 17.8 - 30.6)
	};
	std::vector<unsigned short> verts;
	for (const auto& c : corners)
	{
		verts.push_back(static_cast<unsigned short>(c[0] / kCs));
		verts.push_back(static_cast<unsigned short>(c[1] / kCh));
		verts.push_back(static_cast<unsigned short>(c[2] / kCs));
	}
	constexpr unsigned short N = 0xffff;
	unsigned short polys[4 * 12] = {
		0, 1, 2, 3, N, N, 0, 0, 0, 0, N, N,
		3, 4, 5, 6, N, N, 0, 0, 0, 0, N, N,
		7, 8, 9, 10, N, N, 0, 0, 0, 0, N, N,
		11, 12, 13, 14, N, N, 0, 0, 0, 0, N, N,
	};
	unsigned char areas[4];
	unsigned short flags[4];
	for (int p = 0; p < 4; ++p)
	{
		areas[p] = static_cast<unsigned char>(knav::Area::Land);
		flags[p] = knav::areaFlag(knav::Area::Land);
	}
	flags[2] |= knav::kTopFlag; // the deck and the stair are made polygons: not ground
	flags[3] |= knav::kTopFlag;
	dtNavMeshCreateParams params{};
	params.verts = verts.data();
	params.vertCount = static_cast<int>(verts.size() / 3);
	params.polys = polys;
	params.polyAreas = areas;
	params.polyFlags = flags;
	params.polyCount = 4;
	params.nvp = 6;
	params.walkableHeight = 18.0f;
	params.walkableRadius = 4.0f;
	params.walkableClimb = 5.0f;
	params.bmax[0] = 256.0f;
	params.bmax[1] = 100.0f;
	params.bmax[2] = 256.0f;
	params.cs = kCs;
	params.ch = kCh;
	params.buildBvTree = true;
	unsigned char* data = nullptr;
	int size = 0;
	test::require(dtCreateNavMeshData(&params, &data, &size), "dtCreateNavMeshData failed");
	knav::BakedTile tile;
	tile.data.assign(data, data + size);
	dtFree(data);
	return tile;
}

knav::NavConfig handConfig(bool groundAtW)
{
	knav::NavConfig config;
	config.tilesX = 1;
	config.tilesZ = 1;
	config.window = { 0, 0, 0, 0 };
	config.groundAtW = groundAtW;
	return config;
}

int failures = 0;

void expectY(const char* what, const knav::NavQuery& query, const knav::Point& p, const knav::Point& half, float want)
{
	knav::Point out{};
	const bool found = query.nearestPoint(p, half, out);
	if (!found || std::fabs(out[1] - want) > 0.01f)
	{
		std::printf("FAIL %s: %s y %.3f, want %.3f\n", what, found ? "got" : "nothing,", found ? out[1] : 0.0f, want);
		++failures;
	} else {
		std::printf("ok   %s: y %.3f\n", what, out[1]);
	}
}

} // namespace

int main()
{
	try
	{
		const Tilted tilted;
		knav::NavMesh mesh = knav::NavMesh::fromTiles(handConfig(true), { handTile() });
		mesh.setGround(&tilted);
		const knav::NavQuery query(mesh);
		const knav::Point near{ 2.0f, 10.0f, 2.0f };
		knav::Point out{};

		// OUT and IN on flat ground polygons: W, never the polygon's 0.
		expectY("ground A at W", query, { 20, 8, 200 }, near, 7.0f);
		expectY("ground B at W", query, { 200, 24, 60 }, near, 25.0f);
		// A deck over the ground: y picks the level.
		expectY("under the deck: ground", query, { 60, 12, 60 }, near, 11.0f);
		expectY("on the deck: its own y", query, { 60, 58, 60 }, near, 60.0f);
		// Beside the deck, a little above the ground (ksim_town_guards' case: a point over the ground next to a floor).
		expectY("beside the deck: ground", query, { 100, 19, 60 }, near, 15.0f);
		// The stair floats above W at its foot: its own y.
		expectY("stair foot: its own y", query, { 200, 43, 140 }, { 2, 5, 2 }, 43.75f);
		// A point 100 u under the ground, and one under the deck far below: the ground of the column (the IN rule), never the deck.
		expectY("100 u under ground A", query, { 20, -93, 200 }, near, 7.0f);
		expectY("100 u under the deck", query, { 60, -89, 60 }, near, 11.0f);
		expectY("far over the deck: ground", query, { 60, 400, 60 }, near, 11.0f);
		knav::PolyLoc loc;
		if (!query.locate({ 200, -80, 60 }, near, loc) || std::fabs(loc.point[1] - 25.0f) > 0.01f)
		{
			std::printf("FAIL locate under ground B\n");
			++failures;
		}

		// snap(out(p)) = p.
		for (const knav::Point p : { knav::Point{ 20, -93, 200 }, knav::Point{ 60, 58, 60 }, knav::Point{ 200, 43, 140 }, knav::Point{ 100, 19, 60 } })
		{
			knav::Point first{}, second{};
			const bool a = query.nearestPoint(p, near, first);
			const bool b = a && query.nearestPoint(first, { 0.5f, 0.5f, 0.5f }, second);
			if (!b || std::fabs(first[0] - second[0]) > 0.01f || std::fabs(first[1] - second[1]) > 0.01f || std::fabs(first[2] - second[2]) > 0.01f)
			{
				std::printf("FAIL snap(out(p)) at %.1f %.1f %.1f\n", p[0], p[1], p[2]);
				++failures;
			}
		}

		// No bit, no source: the mesh's own y (a hand mesh, Detour's behaviour); the column rule does not apply.
		{
			const knav::NavMesh bare = knav::NavMesh::fromTiles(handConfig(false), { handTile() });
			const knav::NavQuery bareQuery(bare);
			expectY("no bit: own y", bareQuery, { 20, 3, 200 }, near, 0.0f);
			if (bareQuery.nearestPoint({ 20, -93, 200 }, near, out))
			{
				std::printf("FAIL no bit: a point 93 u under found the mesh\n");
				++failures;
			}
		}

		// The bit with no source refuses; the bit survives the cache, and a named heightmap that is missing still refuses.
		{
			const knav::NavMesh lost = knav::NavMesh::fromTiles(handConfig(true), { handTile() });
			const knav::NavQuery lostQuery(lost);
			bool threw = false;
			try { lostQuery.nearestPoint({ 20, 7, 200 }, near, out); } catch (const kworld::Error&) { threw = true; }
			if (!threw) { std::printf("FAIL groundAtW with no source answered\n"); ++failures; }

			knav::NavConfig named = handConfig(true);
			named.groundMap = "/nonexistent/fullmap.tif";
			const std::string path = (std::filesystem::temp_directory_path() / ("knav_world_y." + std::to_string(::getpid()) + ".knav")).string();
			knav::NavMesh::fromTiles(named, { handTile() }).save(path);
			const knav::NavMesh loaded = knav::NavMesh::load(path);
			std::filesystem::remove(path);
			if (!loaded.config().groundAtW || loaded.config().groundMap != named.groundMap || loaded.ground() != nullptr)
			{
				std::printf("FAIL the cache lost the ground bit or its heightmap name\n");
				++failures;
			}
			const knav::NavQuery loadedQuery(loaded);
			threw = false;
			try { loadedQuery.nearestPoint({ 20, 7, 200 }, near, out); } catch (const kworld::Error&) { threw = true; }
			if (!threw) { std::printf("FAIL a loaded groundAtW mesh with its heightmap missing answered\n"); ++failures; }
		}
	}
	catch (const std::exception& e)
	{
		std::cerr << "knav_world_y: " << e.what() << '\n';
		return 1;
	}
	if (failures != 0)
	{
		std::printf("%d failure(s)\n", failures);
		return 1;
	}
	std::printf("knav_world_y: all cases hold\n");
	return 0;
}
