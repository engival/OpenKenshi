// knav_doordiff: dev tool (kenshi-k16.7.467). Compares the door-keyed polygons of two baked cache trees (zone_X_Z_*.knav): per zone and door key,
// the polygon count and the horizontal area (u2) keyed in each tree. Prints a row for every door whose count or area differs by more than 0.01 u2.
// Usage: knav_doordiff OLD_TREE NEW_TREE      Rows: zone, key, old polys, old area, new polys, new area, shipped area, box centre x z.
//   The shipped column is the area of the shipped navtiles' faceData 4 / 5 faces of the zone whose centre lies inside the door's xz box (the keyed
//   polygons' bounding box over both trees, +20 u): a door beside another door counts that one's faces too. The end lines total the doors keyed in
//   both trees by whether the new area moved toward or away from the shipped one.
//        knav_doordiff --dump ZONE_FILE KEY    One row per polygon keyed KEY: centre x y z, area, corners, flags.
//        knav_doordiff --near ZONE_FILE X Z R  Every polygon within R u of (X, Z): door key, corners, neighbour marks (| border, # tile edge, +n linked).
//        knav_doordiff --dump ZONE_FILE 0      one row per door key of the file (polygons, area, box).
//        knav_doordiff --shipped X Z CX CZ HALF   the shipped faceData 4/5 faces of zone X,Z with the centre within HALF u of CX CZ (corners listed).

#include "knav/native.hpp"
#include "knav/navmesh.hpp"

#include <DetourNavMesh.h>

#include <cmath>
#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <string>

namespace
{

struct Door
{
	int count = 0;
	double area = 0;
	double x0 = 1e30, z0 = 1e30, x1 = -1e30, z1 = -1e30;
};
using Doors = std::map<std::uint64_t, Door>;

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

std::map<std::pair<int, int>, std::string> zoneFiles(const std::string& tree)
{
	std::map<std::pair<int, int>, std::string> files;
	for (const auto& entry : std::filesystem::directory_iterator(tree))
	{
		const std::string name = entry.path().filename().string();
		int x = 0, z = 0;
		if (name.rfind("zone_", 0) == 0 && name.size() > 5 && name.compare(name.size() - 5, 5, ".knav") == 0 && std::sscanf(name.c_str(), "zone_%d_%d_", &x, &z) == 2)
			files[{ x, z }] = entry.path().string();
	}
	return files;
}

Doors doorsOf(const std::string& path)
{
	Doors out;
	const knav::NavMesh mesh = knav::NavMesh::load(path);
	for (const knav::BakedTile& baked : mesh.tiles())
	{
		const dtMeshTile* tile = mesh.detour().getTileAt(baked.x, baked.z, 0);
		if (!tile)
			continue;
		for (const knav::DoorPoly& door : baked.doors)
		{
			const dtPoly& poly = tile->polys[door.poly];
			double twice = 0;
			for (int k = 0; k < poly.vertCount; ++k)
			{
				const float* a = &tile->verts[poly.verts[k] * 3];
				const float* b = &tile->verts[poly.verts[(k + 1) % poly.vertCount] * 3];
				twice += static_cast<double>(a[0]) * b[2] - static_cast<double>(b[0]) * a[2];
			}
			Door& entry = out[door.door];
			++entry.count;
			entry.area += std::fabs(twice) / 2;
			for (int k = 0; k < poly.vertCount; ++k)
			{
				const float* a = &tile->verts[poly.verts[k] * 3];
				entry.x0 = std::min<double>(entry.x0, a[0]); entry.x1 = std::max<double>(entry.x1, a[0]);
				entry.z0 = std::min<double>(entry.z0, a[2]); entry.z1 = std::max<double>(entry.z1, a[2]);
			}
		}
	}
	return out;
}

} // namespace

int main(int argc, char** argv)
{
	if (argc == 2 && (std::string(argv[1]) == "--help" || std::string(argv[1]) == "-h"))
	{
		std::cout << "usage: knav_doordiff OLD_TREE NEW_TREE\n"
			"       knav_doordiff --dump ZONE_FILE DOOR_KEY   (key 0: one row per door key of the file)\n"
			"       knav_doordiff --shipped X Z CX CZ HALF       shipped faceData 4/5 faces of zone X,Z centred within HALF u of CX CZ\n"
			"       knav_doordiff --near ZONE_FILE X Z R         every polygon within R u of X Z: door key, corners, neighbour marks\n"
			"Per door key: the keyed door-polygon area in two nav cache trees and in the shipped navtiles (faceData 4/5 in the door's\n"
			"box + 20 u), with toward / away totals. --dump lists one door's polygons in one zone file (kenshi-k16.7.467).\n";
		return 0;
	}
	if (argc == 6 && std::string(argv[1]) == "--near") // --near ZONE_FILE X Z R: every polygon whose centre lies within R u of (X, Z), with corners and neighbour marks (| border, # tile edge, + linked)
	{
		const knav::NavMesh mesh = knav::NavMesh::load(argv[2]);
		const double qx = std::atof(argv[3]), qz = std::atof(argv[4]), r = std::atof(argv[5]);
		for (const knav::BakedTile& baked : mesh.tiles())
		{
			const dtMeshTile* tile = mesh.detour().getTileAt(baked.x, baked.z, 0);
			if (!tile)
				continue;
			for (int i = 0; i < tile->header->polyCount; ++i)
			{
				const dtPoly& poly = tile->polys[i];
				double cx = 0, cz = 0, twice = 0;
				for (int k = 0; k < poly.vertCount; ++k)
				{
					const float* a = &tile->verts[poly.verts[k] * 3];
					const float* b = &tile->verts[poly.verts[(k + 1) % poly.vertCount] * 3];
					cx += a[0] / poly.vertCount; cz += a[2] / poly.vertCount;
					twice += static_cast<double>(a[0]) * b[2] - static_cast<double>(b[0]) * a[2];
				}
				if (std::hypot(cx - qx, cz - qz) > r)
					continue;
				std::string door = "-";
				for (const knav::DoorPoly& dp : baked.doors)
					if (dp.poly == i)
						door = std::to_string(dp.door);
				std::printf("t%d,%d p%d door %s area %.1f flags %u :", baked.x, baked.z, i, door.c_str(), std::fabs(twice) / 2, static_cast<unsigned>(poly.flags));
				for (int k = 0; k < poly.vertCount; ++k)
				{
					const float* a = &tile->verts[poly.verts[k] * 3];
					std::printf(" (%.2f,%.2f,%.2f)%s", a[0], a[1], a[2], poly.neis[k] == 0 ? "|" : poly.neis[k] & 0x8000 ? "#" : ("+" + std::to_string(poly.neis[k] - 1)).c_str());
				}
				std::printf("\n");
			}
		}
		return 0;
	}
	if (argc == 4 && std::string(argv[1]) == "--dump")
	{
		const knav::NavMesh mesh = knav::NavMesh::load(argv[2]);
		const std::uint64_t key = std::strtoull(argv[3], nullptr, 10);
		if (key == 0) // key 0: list every key of the file with its polygon count, area and box
		{
			for (const auto& [k, d] : doorsOf(argv[2]))
				std::printf("key %llu polys %d area %.1f box x %.0f..%.0f z %.0f..%.0f\n", static_cast<unsigned long long>(k), d.count, d.area, d.x0, d.x1, d.z0, d.z1);
			return 0;
		}
		for (const knav::BakedTile& baked : mesh.tiles())
		{
			const dtMeshTile* tile = mesh.detour().getTileAt(baked.x, baked.z, 0);
			for (const knav::DoorPoly& door : baked.doors)
			{
				if (!tile || door.door != key)
					continue;
				const dtPoly& poly = tile->polys[door.poly];
				double cx = 0, cy = 0, cz = 0, twice = 0;
				for (int k = 0; k < poly.vertCount; ++k)
				{
					const float* a = &tile->verts[poly.verts[k] * 3];
					const float* b = &tile->verts[poly.verts[(k + 1) % poly.vertCount] * 3];
					cx += a[0] / poly.vertCount; cy += a[1] / poly.vertCount; cz += a[2] / poly.vertCount;
					twice += static_cast<double>(a[0]) * b[2] - static_cast<double>(b[0]) * a[2];
				}
				std::printf("%.1f %.1f %.1f area %.1f n %d flags %u :", cx, cy, cz, std::fabs(twice) / 2, poly.vertCount, static_cast<unsigned>(poly.flags));
				for (int k = 0; k < poly.vertCount; ++k)
				{
					const float* a = &tile->verts[poly.verts[k] * 3];
					std::printf(" (%.2f,%.2f,%.2f)%s", a[0], a[1], a[2], poly.neis[k] == 0 ? "|" : poly.neis[k] & 0x8000 ? "#" : "+");
				}
				std::printf("\n");
			}
		}
		return 0;
	}
	if (argc == 7 && std::string(argv[1]) == "--shipped") // --shipped X Z BOX_CX BOX_CZ HALF: shipped faceData 4/5 faces of zone X,Z whose centre lies within HALF u of the box centre
	{
		const double cx0 = std::atof(argv[4]), cz0 = std::atof(argv[5]), half = std::atof(argv[6]);
		for (const knav::native::Mesh& mesh : knav::native::loadTile(knav::native::navtilesDir(KENSHI_DATA), std::atoi(argv[2]), std::atoi(argv[3])))
			for (const knav::native::Face& face : mesh.faces)
			{
				if (face.data != 4 && face.data != 5)
					continue;
				double cx = 0, cy = 0, cz = 0, twice = 0;
				for (std::uint32_t e = face.startEdge; e < face.startEdge + face.numEdges; ++e)
				{
					const auto& p = mesh.vertices[mesh.edges[e].a];
					const auto& q = mesh.vertices[mesh.edges[e].b];
					cx += p[0] / face.numEdges; cy += p[1] / face.numEdges; cz += p[2] / face.numEdges;
					twice += p[0] * q[2] - q[0] * p[2];
				}
				if (std::fabs(cx - cx0) <= half && std::fabs(cz - cz0) <= half)
				{
					std::printf("data %d  %.1f %.1f %.1f area %.1f n %d :", face.data, cx, cy, cz, std::fabs(twice) / 2, face.numEdges);
					for (std::uint32_t e = face.startEdge; e < face.startEdge + face.numEdges; ++e)
					{
						const auto& p = mesh.vertices[mesh.edges[e].a];
						std::printf(" (%.1f,%.1f,%.1f)", p[0], p[1], p[2]);
					}
					std::printf("\n");
				}
			}
		return 0;
	}
	if (argc != 3)
	{
		std::cerr << "usage: knav_doordiff OLD_TREE NEW_TREE\n";
		return 2;
	}
	const auto oldFiles = zoneFiles(argv[1]), newFiles = zoneFiles(argv[2]);
	const std::string navtiles = knav::native::navtilesDir(KENSHI_DATA);
	int changed = 0, toward = 0, away = 0, grew50 = 0, shrank = 0;
	double towardArea = 0, awayArea = 0, sumOld = 0, sumNew = 0, sumShip = 0;
	for (const auto& [zone, path] : newFiles)
	{
		const auto before = oldFiles.find(zone);
		if (before == oldFiles.end())
			continue;
		const Doors a = doorsOf(before->second), b = doorsOf(path);
		std::map<std::uint64_t, int> keys;
		for (const auto& [key, v] : a) keys[key];
		for (const auto& [key, v] : b) keys[key];
		std::vector<knav::native::Mesh> shipped;
		bool loaded = false;
		for (const auto& [key, unused] : keys)
		{
			const auto x = a.find(key), y = b.find(key);
			const Door oldV = x == a.end() ? Door{} : x->second, newV = y == b.end() ? Door{} : y->second;
			if (oldV.count == newV.count && std::fabs(oldV.area - newV.area) <= 0.01)
				continue;
			if (!loaded)
			{
				loaded = true;
				try { shipped = knav::native::loadTile(navtiles, zone.first, zone.second); } catch (const std::exception&) {}
			}
			const double bx0 = std::min(oldV.x0, newV.x0) - 20, bx1 = std::max(oldV.x1, newV.x1) + 20;
			const double bz0 = std::min(oldV.z0, newV.z0) - 20, bz1 = std::max(oldV.z1, newV.z1) + 20;
			double ship = 0;
			for (const knav::native::Mesh& mesh : shipped)
				for (const knav::native::Face& face : mesh.faces)
				{
					if (face.data != 4 && face.data != 5)
						continue;
					double cx = 0, cz = 0, twice = 0;
					for (std::uint32_t e = face.startEdge; e < face.startEdge + face.numEdges; ++e)
					{
						const auto& p = mesh.vertices[mesh.edges[e].a];
						const auto& q = mesh.vertices[mesh.edges[e].b];
						cx += p[0] / face.numEdges; cz += p[2] / face.numEdges;
						twice += p[0] * q[2] - q[0] * p[2];
					}
					if (cx >= bx0 && cx <= bx1 && cz >= bz0 && cz <= bz1)
						ship += std::fabs(twice) / 2;
				}
			std::printf("%d,%d\t%llu\t%d\t%.2f\t%d\t%.2f\t%.2f\t%.0f %.0f\n", zone.first, zone.second, static_cast<unsigned long long>(key), oldV.count, oldV.area,
				newV.count, newV.area, ship, (bx0 + bx1) / 2, (bz0 + bz1) / 2);
			++changed;
			if (oldV.count > 0 && newV.count > 0)
			{
				const double delta = std::fabs(oldV.area - ship) - std::fabs(newV.area - ship);
				(delta > 0 ? toward : away) += 1;
				(delta > 0 ? towardArea : awayArea) += std::fabs(delta);
				grew50 += newV.area - oldV.area > 50;
				shrank += newV.area < oldV.area;
				sumOld += oldV.area; sumNew += newV.area; sumShip += ship;
			}
		}
	}
	std::printf("# %d door rows differ\n", changed);
	std::printf("# keyed in both: toward shipped %d (|gap| closed %.0f u2), away %d (|gap| opened %.0f u2); grew over 50 u2 %d; shrank %d; area old %.0f new %.0f shipped %.0f\n",
		toward, towardArea, away, awayArea, grew50, shrank, sumOld, sumNew, sumShip);
	return 0;
}
