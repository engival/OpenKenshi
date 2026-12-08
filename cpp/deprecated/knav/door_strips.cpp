// DEPRECATED, NOT BUILT. The zone bake's door code before the slab door (cpp/src/knav/zone_doors.cpp), moved here whole from
// cpp/src/knav/zone_gen.cpp at helper/door-slab 547e41605 (2026-12-07; user: "Don't DELETE the old processes, but they shouldn't be in our
// working file. They should go to a deprecated directory"). Kept to read, not to compile: it leans on helpers that stayed in zone_doors.cpp
// (DoorRing, hullXZ, rectXZ, faceCentre, centreInside, cutDoorStrip, cutDoorRect, slabRing, dropFaces).
//
// What it was:
//   - strips (to kenshi-ffmi.56): surfgen painted a door face on each building's zone side; cutUnkeyedDoors cut that face's ring out of the
//     ground as a strip before the weld; paintDoors keyed the faces inside it after the weld. Switch: KSIM_NAV_DOOR_RECT=0.
//   - fitted rectangle (kenshi-ffmi.56, .66): the same ring made a rectangle (rectXZ, 0.3 u margin), its ends fitted to the floor
//     (fitDoorEnds), one face (cutDoorRect with fit). Switch: KSIM_NAV_DOOR_RECT unset or 1; 2 and 3 printed.
//   - the slab door as a trial inside cutUnkeyedDoors (KSIM_NAV_DOOR_SLAB): superseded by cutSlabDoors as the bake's last mesh step.
// In bakeZone the calls were: cutUnkeyedDoors after the world cull (step "door cut"), paintDoors after the weld (step "doors painted").
// cutDoorRect began with: if (fit) fitDoorEnds(world, d, 1.0, 1.5);
// slabRing had two variants under KSIM_NAV_DOOR_SLAB: 2 = nearest point in plan, 3 = no weight across the long sides.

// ---------------------------------------------------------------- doorRing
DoorRing doorRing(const native::Mesh& side, const native::Face& door)
{
	DoorRing out;
	out.data = door.data;
	out.key = door.door;
	for (std::uint32_t k = 0; k < door.numEdges; ++k)
		out.ring.push_back(side.vertices[side.edges[door.startEdge + k].a]);
	double area2 = 0;
	for (std::size_t k = 0; k < out.ring.size(); ++k)
	{
		const auto& a = out.ring[k];
		const auto& b = out.ring[(k + 1) % out.ring.size()];
		area2 += a[0] * b[2] - b[0] * a[2];
		out.lo = std::min(out.lo, a[1]);
		out.hi = std::max(out.hi, a[1]);
		out.mx += a[0] / out.ring.size();
		out.mz += a[2] / out.ring.size();
	}
	out.sign = area2 < 0 ? -1.0 : 1.0;
	return out;
}

// ---------------------------------------------------------------- nearestFace
// The walkable face nearest the door's middle within 3 u, in its height band (nullptr: none).
native::Face* nearestFace(native::Mesh& world, const DoorRing& d)
{
	native::Face* best = nullptr;
	double bestD = 3.0 * 3.0;
	for (native::Face& face : world.faces)
	{
		if (face.data == 4 || face.data == 5)
			continue;
		const auto c = faceCentre(world, face);
		const double dist = (c[0] - d.mx) * (c[0] - d.mx) + (c[2] - d.mz) * (c[2] - d.mz);
		if (c[1] < d.lo - 2.0 || c[1] > d.hi + 2.0 || dist >= bestD)
			continue;
		bestD = dist;
		best = &face;
	}
	return best;
}

// ---------------------------------------------------------------- doorRectMode / doorSlabMode (the switches)
// KSIM_NAV_DOOR_RECT: unset or 1, a door is one rectangle (cutDoorRect); 0, the strips before it; 2 prints each door, 3 its face's edges too.
int doorRectMode()
{
	static const int mode = std::getenv("KSIM_NAV_DOOR_RECT") ? std::atoi(std::getenv("KSIM_NAV_DOOR_RECT")) : 1;
	return mode;
}

// KSIM_NAV_DOOR_SLAB=1 (a trial, off by default; kenshi-ffmi.69, user 2026-12-07): a door's rectangle is the foot of its collision slab, each side
// moved in to the mesh under it, and nothing else: no margin, no fit out to a floor corner near it.
bool doorSlabMode()
{
	static const bool on = std::getenv("KSIM_NAV_DOOR_SLAB") != nullptr && std::atoi(std::getenv("KSIM_NAV_DOOR_SLAB")) != 0;
	return on;
}

// ---------------------------------------------------------------- fitDoorEnds
// The door rectangle's two short ends fitted to the mesh: an end moves out to the farthest corner the floor has within `reach` beyond it (the strip
// stopped 0.3 to 0.9 u short of the jamb and left a stub of floor past the door: 45,33, 40,50), or back to the last one when the floor ends inside
// the rectangle's 0.3 u margin, so the end lies on the floor's own edge and adds no corner of its own. The two long sides are fitted the same way
// first, by `side`: a sliver of floor up to that wide beside the door (its edge 0.8 to 1.1 u from the strip's at 45,33) becomes door.
void fitDoorEnds(const native::Mesh& world, DoorRing& d, double reach, double side)
{
	if (d.ring.size() != 4)
		return;
	const bool firstLong = std::hypot(d.ring[1][0] - d.ring[0][0], d.ring[1][2] - d.ring[0][2]) >= std::hypot(d.ring[2][0] - d.ring[1][0], d.ring[2][2] - d.ring[1][2]);
	for (const int s : { firstLong ? 0 : 1, firstLong ? 2 : 3, firstLong ? 1 : 0, firstLong ? 3 : 2 })
	{
		const double limit = (s % 2 == 0) == firstLong ? side : reach;
		if (limit <= 0)
			continue;
		// the end runs a -> b; the long side arriving at a gives the way out
		auto& a = d.ring[static_cast<std::size_t>(s)];
		auto& b = d.ring[static_cast<std::size_t>(s + 1) % 4];
		const auto& before = d.ring[static_cast<std::size_t>(s + 3) % 4];
		const double length = std::hypot(a[0] - before[0], a[2] - before[2]), width = std::hypot(b[0] - a[0], b[2] - a[2]);
		if (length <= 0 || width <= 0)
			continue;
		const double nx = (a[0] - before[0]) / length, nz = (a[2] - before[2]) / length, wx = (b[0] - a[0]) / width, wz = (b[2] - a[2]) / width;
		double far = -1e300;
		for (const native::Face& face : world.faces)
		{
			if (face.numEdges < 3 || face.data == 4 || face.data == 5)
				continue;
			for (std::uint32_t k = 0; k < face.numEdges; ++k)
			{
				const auto& p = world.vertices[world.edges[face.startEdge + k].a];
				const double out = (p[0] - a[0]) * nx + (p[2] - a[2]) * nz, across = (p[0] - a[0]) * wx + (p[2] - a[2]) * wz;
				if (p[1] >= d.lo - 2.0 && p[1] <= d.hi + 2.0 && across > -0.05 && across < width + 0.05 && out > -0.35 && out <= limit)
					far = std::max(far, out);
			}
		}
		if (far == -1e300)
			continue;
		for (auto* corner : { &a, &b })
		{
			(*corner)[0] = std::round(((*corner)[0] + nx * far) * 1024.0) / 1024.0;
			(*corner)[2] = std::round(((*corner)[2] + nz * far) * 1024.0) / 1024.0;
		}
	}
}

// ---------------------------------------------------------------- shapeDoorRing
// The convex hull (xz) of a door shape's vertices, with its height band, as a DoorRing keyed by the shape's door key (data 4: open).
bool shapeDoorRing(const kworld::WorldShape& shape, DoorRing& out)
{
	std::vector<std::array<double, 2>> points;
	for (std::size_t v = 0; v + 2 < shape.vertices.size(); v += 3)
		points.push_back({ shape.vertices[v], shape.vertices[v + 2] });
	std::sort(points.begin(), points.end());
	points.erase(std::unique(points.begin(), points.end()), points.end());
	if (points.size() < 3)
		return false;
	const auto turn = [](const auto& o, const auto& a, const auto& b) { return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0]); };
	std::vector<std::array<double, 2>> hull(2 * points.size());
	std::size_t k = 0;
	for (std::size_t p = 0; p < points.size(); ++p)
	{
		while (k >= 2 && turn(hull[k - 2], hull[k - 1], points[p]) <= 0.0)
			--k;
		hull[k++] = points[p];
	}
	for (std::size_t p = points.size() - 1, lower = k + 1; p-- > 0;)
	{
		while (k >= lower && turn(hull[k - 2], hull[k - 1], points[p]) <= 0.0)
			--k;
		hull[k++] = points[p];
	}
	hull.resize(k > 1 ? k - 1 : k);
	if (hull.size() < 3)
		return false;
	out = DoorRing{};
	out.data = 4;
	out.key = shape.door;
	out.lo = shape.min[1];
	for (const auto& h : hull)
		out.ring.push_back({ h[0], shape.min[1], h[1] });
	out.sign = 1.0;
	return true;
}

// ---------------------------------------------------------------- cutUnkeyedDoors
// Before the weld: every door's ring is cut out of the floor faces it crosses and keyed, so a locked door covers its whole opening (a face keyed by
// centre alone leaves the rest of the opening walkable). A door the generator painted no face for (its volume misses the building's own floor: a
// wall gate over open ground) has no zone-side face; its shape's hull is cut (from `area`: a cached `generated` can outlive its building pointers). Returns the keys cut, and in `fromShapes` how many were shape-only.
std::set<std::uint64_t> cutUnkeyedDoors(native::Mesh& world, std::vector<GeneratedBuilding>& generated, const kworld::AreaGeometry& area,
	std::size_t& fromShapes)
{
	std::set<std::uint64_t> cut, faced;
	// every door is one rectangle, one face (cutDoorRect; kenshi-ffmi.56). KSIM_NAV_DOOR_RECT=0 brings back the strips below.
	static const bool rect = doorRectMode() >= 1;
	std::array<std::size_t, 4> made{};
	for (GeneratedBuilding& one : generated)
	{
		for (const native::Mesh* side : { &one.zoneSide, &one.interior })
			for (const native::Face& door : side->faces)
				if (door.data == 4 || door.data == 5)
					faced.insert(door.door);
		if (rect)
		{
			// One rectangle per door key, around its painted faces. A face that lies over lower faces of the same door for more than half its
			// area is another layer inside the door's volume (a ledge, a roof edge) and is left out: the door is cut on the lowest surface only
			// (user 2026-12-06: "Door cuts should always operate on the lowest mesh of the cutout. It should never try cutting something high up").
			std::map<std::uint64_t, std::vector<DoorRing>> byKey;
			// a doorway with no door (key 0, a ruin's) shares its key with the building's other doorways: its faces group by reach (1 u in plan)
			std::vector<std::vector<DoorRing>> groups;
			// the door's faces of both meshes: the rectangle covers the interior's half of the doorway too
			for (const native::Mesh* side : { static_cast<const native::Mesh*>(&one.zoneSide), static_cast<const native::Mesh*>(&one.interior) })
			for (const native::Face& door : side->faces)
			{
				if (door.data != 4 && door.data != 5)
					continue;
				DoorRing r = doorRing(*side, door);
				if (door.door != 0)
				{
					byKey[door.door].push_back(std::move(r));
					continue;
				}
				std::vector<DoorRing> joined{ r };
				for (std::size_t g = 0; g < groups.size();)
				{
					bool close = false;
					for (const DoorRing& other : groups[g])
						for (const auto& p : other.ring)
							for (const auto& q : r.ring)
								close = close || std::hypot(p[0] - q[0], p[2] - q[2]) < 1.0;
					if (!close) { ++g; continue; }
					joined.insert(joined.end(), groups[g].begin(), groups[g].end());
					groups.erase(groups.begin() + static_cast<std::ptrdiff_t>(g));
				}
				groups.push_back(std::move(joined));
			}
			for (auto& [key, rings] : byKey)
				groups.push_back(std::move(rings));
			for (auto& rings : groups)
			{
				const std::uint64_t key = rings.front().key;
				using namespace Clipper2Lib;
				const auto path = [](const DoorRing& r)
				{
					Path64 out;
					for (const auto& v : r.ring)
						out.push_back(Point64(std::llround(v[0] * 1024.0), std::llround(v[2] * 1024.0)));
					return out;
				};
				DoorRing d;
				d.data = rings.front().data;
				d.key = key;
				std::vector<std::array<double, 3>> points;
				// The lowest level only, also where the higher faces lie beside the lower ones, not over them: from the lowest face up, a face joins
				// while it starts within 2.5 u of the top reached so far (18,25 gate 50: door faces on the wall top 75 u over the ground's, one
				// rectangle over both, ten doors of the town with no route from the gate).
				std::sort(rings.begin(), rings.end(), [](const DoorRing& a, const DoorRing& b) { return a.lo < b.lo; });
				double reached = rings.front().hi;
				for (const DoorRing& r : rings)
				{
					if (r.lo > reached + 2.5)
						break;
					reached = std::max(reached, r.hi);
				}
				for (const DoorRing& r : rings)
				{
					if (r.lo > reached)
						continue;
					Paths64 under;
					for (const DoorRing& other : rings)
						if (other.hi < r.lo - 0.25)
							under.push_back(path(other));
					const double own = std::fabs(Clipper2Lib::Area(path(r)));
					if (!under.empty() && own > 0 && std::fabs(Clipper2Lib::Area(Intersect({ path(r) }, under, FillRule::NonZero))) > 0.5 * own)
						continue;
					points.insert(points.end(), r.ring.begin(), r.ring.end());
					d.lo = std::min(d.lo, r.lo);
					d.hi = std::max(d.hi, r.hi);
				}
				d.ring = rectXZ(std::move(points), 0.3, d.lo);
				bool slab = false;
				if (doorSlabMode() && key != 0)
				{
					std::vector<kworld::WorldShape> body;
					for (const kworld::AreaBuilding& building : area.buildings)
						for (std::size_t i = 0; building.shapes && i < building.shapes->size(); ++i)
							if (const kworld::WorldShape& shape = (*building.shapes)[i]; shape.use == kworld::NavUse::Door && shape.door == key)
								body.push_back(shape);
					if (std::vector<std::array<double, 3>> ring = slabRing(body, { &world, &one.interior }).ring; ring.size() == 4)
					{
						d.lo = std::min({ ring[0][1], ring[1][1], ring[2][1], ring[3][1] });
						d.hi = std::max({ ring[0][1], ring[1][1], ring[2][1], ring[3][1] });
						if (doorRectMode() >= 2)
							std::fprintf(stderr, "door slab %llu: %.3f %.3f %.3f, %.3f %.3f %.3f, %.3f %.3f %.3f, %.3f %.3f %.3f\n", static_cast<unsigned long long>(key), ring[0][0], ring[0][1], ring[0][2],
								ring[1][0], ring[1][1], ring[1][2], ring[2][0], ring[2][1], ring[2][2], ring[3][0], ring[3][1], ring[3][2]);
						d.ring = std::move(ring);
						slab = true;
					}
					else if (doorRectMode() >= 2)
						std::fprintf(stderr, "door slab %llu: NO RING (%zu slab shapes)\n", static_cast<unsigned long long>(key), body.size());
				}
				if (cutDoorRect(world, d, made, one.interior.faces.empty() ? nullptr : &one.interior, !slab) > 0)
					cut.insert(key);
				else if (doorRectMode() >= 2)
					std::fprintf(stderr, "door rect %llu: NOT CUT, %zu faces, ring %zu, band %.1f .. %.1f, first face at %.1f %.1f\n", static_cast<unsigned long long>(key),
						rings.size(), d.ring.size(), d.lo, d.hi, rings.front().mx, rings.front().mz);
			}
			continue;
		}
		// A door's painted part is one face per convex piece of the surface (and per surface); its volume is convex, so the faces of one door within 2 u
		// of each other in height are cut as one strip, the convex hull of their rings: the 0.3 u widenings of neighbouring rings never leave a cluster
		// of slivers where they overlap (kenshi-k16.7.479).
		std::vector<DoorRing> strips;
		for (const native::Face& door : one.zoneSide.faces)
		{
			if (door.data != 4 && door.data != 5)
				continue;
			DoorRing d = doorRing(one.zoneSide, door);
			DoorRing* into = nullptr;
			for (DoorRing& other : strips)
				if (other.key == d.key && other.data == d.data && d.lo <= other.hi + 2.0 && other.lo <= d.hi + 2.0)
					into = &other;
			if (into == nullptr)
				strips.push_back(std::move(d));
			else
			{
				into->ring.insert(into->ring.end(), d.ring.begin(), d.ring.end());
				into->lo = std::min(into->lo, d.lo);
				into->hi = std::max(into->hi, d.hi);
				into->merged = true;
			}
		}
		for (DoorRing& d : strips)
		{
			if (d.merged)
				d.ring = hullXZ(std::move(d.ring));
			if (cutDoorStrip(world, d) > 0)
				cut.insert(d.key);
		}
	}
	for (const kworld::AreaBuilding& building : area.buildings)
		for (std::size_t i = 0; building.shapes && i < building.shapes->size(); ++i)
		{
			const kworld::WorldShape& shape = (*building.shapes)[i];
			DoorRing d;
			if (shape.use != kworld::NavUse::Door || shape.door == 0 || faced.count(shape.door) != 0 || !shapeDoorRing(shape, d))
				continue;
			d.hi = shape.max[1];
			if (rect)
			{
				// the door's volume is its shape moved 5 u down (surfgen.cpp, kenshi-rwh.401): the faces from 5 u under its foot to 2 u over it
				d.lo = shape.min[1] - 3.0;
				d.hi = shape.min[1];
				d.ring = rectXZ(std::move(d.ring), 0.3, shape.min[1]);
				// Ground that rises through the volume (62,25 door 8: a door volume lying along a ramp, the ground 2 to 11 u over its foot, no
				// polygon keyed): the band is the lowest level of the faces under the rectangle inside the volume's heights, chained up as the
				// faces of a painted door are.
				{
					std::vector<std::array<double, 2>> spans;
					for (const native::Face& face : world.faces)
					{
						if (face.numEdges < 3 || face.data == 4 || face.data == 5)
							continue;
						const auto c = faceCentre(world, face);
						bool in = centreInside(d, c[0], c[2]);
						double lo = 1e30, hi = -1e30;
						for (std::uint32_t k = 0; k < face.numEdges; ++k)
						{
							const auto& v = world.vertices[world.edges[face.startEdge + k].a];
							in = in || centreInside(d, v[0], v[2]);
							lo = std::min(lo, v[1]);
							hi = std::max(hi, v[1]);
						}
						if (in && hi >= shape.min[1] - 5.0 && lo <= shape.max[1])
							spans.push_back({ lo, hi });
					}
					std::sort(spans.begin(), spans.end());
					if (!spans.empty())
					{
						d.lo = spans.front()[0];
						d.hi = spans.front()[1];
						for (const auto& span : spans)
						{
							if (span[0] > d.hi + 2.5)
								break;
							d.hi = std::max(d.hi, span[1]);
						}
					}
				}
				bool slab = false;
				if (doorSlabMode())
					if (std::vector<std::array<double, 3>> ring = slabRing({ shape }, { &world }).ring; ring.size() == 4)
					{
						d.lo = std::min({ ring[0][1], ring[1][1], ring[2][1], ring[3][1] });
						d.hi = std::max({ ring[0][1], ring[1][1], ring[2][1], ring[3][1] });
						d.ring = std::move(ring);
						slab = true;
					}
				const DoorRing asked = d;
				if (const std::size_t did = cutDoorRect(world, d, made, nullptr, !slab); did > 0 && cut.insert(shape.door).second)
					++fromShapes;
				else if (did == 0 && doorRectMode() >= 2)
					std::fprintf(stderr, "door rect %llu (shape): NOT CUT, ring %zu, band %.1f .. %.1f, shape %.1f .. %.1f at %.1f %.1f\n", static_cast<unsigned long long>(shape.door),
						asked.ring.size(), asked.lo, asked.hi, shape.min[1], shape.max[1], asked.ring.empty() ? 0.0 : asked.ring[0][0], asked.ring.empty() ? 0.0 : asked.ring[0][2]);
				continue;
			}
			if (cutDoorStrip(world, d) > 0 && cut.insert(shape.door).second)
				++fromShapes;
		}
	if (doorRectMode() >= 2)
		std::fprintf(stderr, "door rect: %zu doors, %zu pieces replaced, %zu corners, %zu crumbs dropped\n", made[0], made[1], made[2], made[3]);
	return cut;
}

// ---------------------------------------------------------------- paintDoors
// Door faces of the zone sides (data 4 / 5), painted on the ground mesh's faces whose centre lies inside them (the zone side's tops come out of
// knav::ground as plain faces: kenshi-k16.7.188 D2); a door with none keys the face nearest its middle within 3 u. Returns {door faces, faces
// painted, doors that keyed nothing}; a door in `cut` was keyed by its strip before the weld.
std::array<std::size_t, 3> paintDoors(native::Mesh& world, const std::vector<GeneratedBuilding>& generated, const std::set<std::uint64_t>& cut)
{
	std::size_t doors = 0, painted = 0, unkeyed = 0;
	for (const GeneratedBuilding& one : generated)
	{
		for (const native::Face& door : one.zoneSide.faces)
		{
			if (door.data != 4 && door.data != 5)
				continue;
			++doors;
			if (cut.count(door.door) != 0)
			{
				++painted;
				continue;
			}
			const DoorRing d = doorRing(one.zoneSide, door);
			const std::size_t before = painted;
			for (native::Face& face : world.faces)
			{
				if (face.data == 4 || face.data == 5)
					continue;
				const auto c = faceCentre(world, face);
				if (c[1] < d.lo - 2.0 || c[1] > d.hi + 2.0 || !centreInside(d, c[0], c[2]))
					continue;
				face.data = door.data;
				face.door = door.door;
				++painted;
			}
			if (painted != before)
				continue;
			if (native::Face* best = nearestFace(world, d))
			{
				best->data = door.data;
				best->door = door.door;
				++painted;
			} else {
				++unkeyed;
			}
		}
	}
	return { doors, painted, unkeyed };
}

