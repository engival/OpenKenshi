// RETIRED (kenshi-k16.2.584): the staircases' flights measured from the stair meshes, for the height-band floor model (retired/floorfollow_height_bands.*). Not built.
// ---- the staircases' flights (kenshi-k16.2.236.3; the floor model's ff::Flight, kenshi-k16.2.236.14) ----

// One staircase's flight from its own mesh. The treads are the mesh's flat upward faces, grouped by height; a handrail's cap or a stringer is
// a narrow group at its own heights and drops out by width (the Storm House's stair mesh has a 6 u strip beside its 17 u treads). The flight is the full-width
// treads from the foot up, each with its own extent, so a winding stair keeps its bends; the tread is the average run between adjacent centres and the rise the
// average step in height. False: fewer than two full-width treads (a ramp, or a mesh we do not read this way).
// The flat upward faces of a mesh as treads (y = the face's top, its xz box), mesh units plus off.
template <class Mesh>
static void flatFaces(const Mesh& m, const float off[3], std::vector<ff::Tread>& faces)
{
	const size_t n = m.hullPos.size() / 3;
	for (size_t i = 0; i + 2 < m.hullIdx.size(); i += 3)
	{
		const uint32_t a = m.hullIdx[i], b = m.hullIdx[i + 1], c = m.hullIdx[i + 2];
		if (a >= n || b >= n || c >= n) { continue; }
		const float* A = &m.hullPos[a * 3];
		const float* B = &m.hullPos[b * 3];
		const float* C = &m.hullPos[c * 3];
		const double ux = B[0] - A[0], uy = B[1] - A[1], uz = B[2] - A[2];
		const double vx = C[0] - A[0], vy = C[1] - A[1], vz = C[2] - A[2];
		const double nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
		const double len = std::sqrt(nx * nx + ny * ny + nz * nz);
		if (len < 1e-9 || ny / len < 0.98) { continue; }	// a tread is flat (a ramp's 30-40 degree top is out)
		faces.push_back({ std::max({ A[1], B[1], C[1] }) + off[1], std::min({ A[0], B[0], C[0] }) + off[0], std::max({ A[0], B[0], C[0] }) + off[0],
			std::min({ A[2], B[2], C[2] }) + off[2], std::max({ A[2], B[2], C[2] }) + off[2] });
	}
}

bool WorldBuildings::stairTopStep(const MeshEntry& m, const float off[3], ff::Flight& flight, const std::vector<std::pair<const MeshEntry*, std::array<float, 3>>>& mates)
{
	std::vector<ff::Tread> faces;
	const float zero[3] = {};
	flatFaces(m, zero, faces);
	if (faces.size() < 2) { return false; }
	std::sort(faces.begin(), faces.end(), [](const ff::Tread& l, const ff::Tread& r) { return l.y < r.y; });
	std::vector<ff::Tread> treads;
	for (const ff::Tread& f : faces)
	{
		if (!treads.empty() && f.y - treads.back().y <= 0.5f)	// the same tread's triangles
		{
			ff::Tread& t = treads.back();
			t.mnx = std::min(t.mnx, f.mnx); t.mxx = std::max(t.mxx, f.mxx);
			t.mnz = std::min(t.mnz, f.mnz); t.mxz = std::max(t.mxz, f.mxz);
			continue;
		}
		treads.push_back(f);
	}
	float widest = 0;
	for (const ff::Tread& t : treads) { widest = std::max({ widest, t.mxx - t.mnx, t.mxz - t.mnz }); }
	flight.steps.clear();
	for (const ff::Tread& t : treads)
	{
		if (std::max(t.mxx - t.mnx, t.mxz - t.mnz) < 0.6f * widest) { continue; }
		flight.steps.push_back({ t.y + off[1], t.mnx + off[0], t.mxx + off[0], t.mnz + off[2], t.mxz + off[2] });
	}
	if (flight.steps.size() < 2) { return false; }
	// The staircase mesh stops short of the floor it leads to (the Hub Watchtower's flights end 9-46 u under it): the rest of the flight is in the interior meshes beside it
	// (Interior_0n_UPPER, Interior_0n), kenshi-lzt0r. Chain from the top tread: the next flat face group within two rises above the last, near its centre and as wide as
	// a tread. A floor slab, a shelf or a handrail fails the width or the reach, so the chain stops at the landing.
	const size_t own = flight.steps.size();
	if (!mates.empty())
	{
		std::vector<ff::Tread> pool;
		for (const auto& mate : mates) { flatFaces(*mate.first, mate.second.data(), pool); }
		float w = 0;
		for (const ff::Tread& t : flight.steps) { w = std::max({ w, t.mxx - t.mnx, t.mxz - t.mnz }); }
		const double rise0 = (flight.steps.back().y - flight.steps.front().y) / (double)(flight.steps.size() - 1);
		const double run0 = [&] {
			double r = 0;
			for (size_t i = 1; i < flight.steps.size(); i++)
			{
				const ff::Tread& a = flight.steps[i - 1];
				const ff::Tread& b = flight.steps[i];
				r += 0.5 * std::hypot((double)(b.mnx - a.mnx) + (b.mxx - a.mxx), (double)(b.mnz - a.mnz) + (b.mxz - a.mxz));
			}
			return r / (double)(flight.steps.size() - 1);
		}();
		for (int guard = 0; guard < 64; guard++)
		{
			const ff::Tread prev = flight.steps.back();
			const double px = 0.5 * (prev.mnx + prev.mxx), pz = 0.5 * (prev.mnz + prev.mxz);
			const double reach = 1.6 * run0 + 0.5 * w;
			double lowest = 1e30;
			for (const ff::Tread& t : pool)
			{
				if (t.y < prev.y + 0.5 * rise0 || t.y > prev.y + 2.0 * rise0) { continue; }
				if (std::hypot(0.5 * (t.mnx + t.mxx) - px, 0.5 * (t.mnz + t.mxz) - pz) > reach) { continue; }
				if (std::max(t.mxx - t.mnx, t.mxz - t.mnz) < 0.3 * w) { continue; }
				lowest = std::min<double>(lowest, t.y);
			}
			if (lowest > 1e29) { break; }
			ff::Tread next = { (float)lowest, 1e30f, -1e30f, 1e30f, -1e30f };
			for (const ff::Tread& t : pool)
			{
				if (std::fabs(t.y - lowest) > 0.5 || std::hypot(0.5 * (t.mnx + t.mxx) - px, 0.5 * (t.mnz + t.mxz) - pz) > reach) { continue; }
				next.mnx = std::min(next.mnx, t.mnx); next.mxx = std::max(next.mxx, t.mxx);
				next.mnz = std::min(next.mnz, t.mnz); next.mxz = std::max(next.mxz, t.mxz);
			}
			if (std::max(next.mxx - next.mnx, next.mxz - next.mnz) < 0.6f * w || std::max(next.mxx - next.mnx, next.mxz - next.mnz) > 1.6f * w) { break; }
			flight.steps.push_back(next);
		}
	}
	flight.added = (int)(flight.steps.size() - own);
	{
		double turn = 0, prevA = 0;	// the treads' turning, summed over the path: a spiral turns through more than a quarter turn, a straight flight or an L not
		for (size_t i = 1; i < flight.steps.size(); i++)
		{
			const ff::Tread& a = flight.steps[i - 1];
			const ff::Tread& b = flight.steps[i];
			const double ang = std::atan2((double)(b.mnz + b.mxz - a.mnz - a.mxz), (double)(b.mnx + b.mxx - a.mnx - a.mxx));
			if (i > 1) { turn += std::fabs(std::remainder(ang - prevA, 2 * M_PI)); }
			prevA = ang;
		}
		flight.winding = turn > 0.75 * M_PI;
	}
	double run = 0;	// the path along the treads' centres: a winding stair's run is longer than foot to top
	for (size_t i = 1; i < flight.steps.size(); i++)
	{
		const ff::Tread& a = flight.steps[i - 1];
		const ff::Tread& b = flight.steps[i];
		run += 0.5 * std::hypot((double)(b.mnx - a.mnx) + (b.mxx - a.mxx), (double)(b.mnz - a.mnz) + (b.mxz - a.mxz));
	}
	const double steps = (double)(flight.steps.size() - 1);
	flight.tread = (float)(run / steps);	// one tread's run, mesh units
	flight.rise = (float)((flight.steps.back().y - flight.steps.front().y) / steps);	// one tread's rise: the feet a rise under the top tread are one step down the flight
	return flight.tread >= 0.5f;
}

const std::vector<ff::Flight>* WorldBuildings::stairHots(uint32_t bi)
{
	if (const auto it = stairs_.find(bi); it != stairs_.end()) { return &it->second; }
	std::vector<ff::Flight> out;
	if (bi < data_.instances.size())
	{
		const BuildingInstance& b = data_.instances[bi];
		if (b.parent < 0 && b.maxFloor > 0)
		{
			for (uint32_t k = 0; k < b.partCount; k++)
			{
				const uint32_t pid = data_.partRefs[b.firstPart + k];
				const BuildingPartDef& def = data_.parts[pid];
				if (!def.stairs) { continue; }
				ensurePart(pid);
				const int mesh = partRt_[pid].mesh;
				if (mesh < 0) { continue; }	// no mesh to measure (and nothing drawn)
				if (meshes_[mesh].state != Ready) { return nullptr; }	// not loaded yet: retry next frame
				ff::Flight h;
				h.lower = std::min(def.floor, (int)b.maxFloor);	// BUILDING_PART `building floor`: the floor the flight starts on; the one above it is `upper`
				h.upper = std::min(def.floor + 1, (int)b.maxFloor);
				if (h.upper <= h.lower) { continue; }	// a staircase on the top floor leads to no floor this view has (the roof deck is not one)
				double off[3];
				toMesh(offsetFrame, def.offset, off);
				const float offset[3] = { (float)off[0], (float)off[1], (float)off[2] };
				std::vector<std::pair<const MeshEntry*, std::array<float, 3>>> mates;	// the building's other interior meshes: the flight's top may be in one (stairTopStep)
				bool loading = false;
				for (uint32_t j = 0; j < b.partCount; j++)
				{
					const uint32_t mid = data_.partRefs[b.firstPart + j];
					const BuildingPartDef& md = data_.parts[mid];
					if (!md.stairMate || md.floor < def.floor || md.floor > def.floor + 1) { continue; }
					ensurePart(mid);
					const int mm = partRt_[mid].mesh;
					if (mm < 0) { continue; }
					if (meshes_[mm].state != Ready) { loading = true; break; }
					double mo[3];
					toMesh(offsetFrame, md.offset, mo);
					mates.push_back({ &meshes_[mm], { (float)mo[0], (float)mo[1], (float)mo[2] } });
				}
				if (loading) { return nullptr; }
				if (stairTopStep(meshes_[mesh], offset, h, mates))
				{
#ifdef KCLIENT_DEV_TOOLS
					if (logFloor)
					{
						printf("floor: stair flight building %u %s floors %d -> %d: %zu treads, tread %.1f u, rise %.1f u, y %.1f..%.1f, %d from the interior meshes\n", bi,
							nameOfInstance((int)bi).c_str(), h.lower, h.upper, h.steps.size(), h.tread, h.rise, h.steps.front().y, h.steps.back().y, h.added);
					}
#endif
					out.push_back(std::move(h));
				}
			}
		}
	}
	return &stairs_.emplace(bi, std::move(out)).first->second;
}

