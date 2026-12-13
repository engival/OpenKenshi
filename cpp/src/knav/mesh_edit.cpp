// The linked-mesh cut session (mesh_edit.hpp; kenshi-k16.7.645).
#include "mesh_edit.hpp"

#include "knav/ground.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <tuple>

namespace knav::mesh_edit
{
namespace
{

std::size_t components(const native::Mesh& m)
{
	std::vector<std::size_t> root(m.faces.size());
	std::iota(root.begin(), root.end(), 0);
	const auto find = [&](std::size_t x)
	{
		while (root[x] != x)
			x = root[x] = root[root[x]];
		return x;
	};
	for (std::size_t f = 0; f < m.faces.size(); ++f)
		for (std::uint32_t k = m.faces[f].startEdge; k < m.faces[f].startEdge + m.faces[f].numEdges; ++k)
		{
			const std::int32_t o = m.edges[k].oppositeFace;
			if (o >= 0 && static_cast<std::size_t>(o) < m.faces.size())
				root[find(f)] = find(static_cast<std::size_t>(o));
		}
	std::size_t count = 0;
	for (std::size_t f = 0; f < m.faces.size(); ++f)
		count += find(f) == f;
	return count;
}

std::size_t mutualPairs(const native::Mesh& m)
{
	std::size_t count = 0;
	for (std::size_t e = 0; e < m.edges.size(); ++e)
	{
		const std::int32_t o = m.edges[e].oppositeEdge;
		count += o > static_cast<std::int32_t>(e) && m.edges[static_cast<std::size_t>(o)].oppositeEdge == static_cast<std::int32_t>(e);
	}
	return count;
}

} // namespace

Session::Session(native::Mesh& mesh, double minPart) : mesh_(mesh), minPart_(minPart), base_(mesh.vertices.size()) {}

std::uint32_t Session::addVertex(const P3& p)
{
	added_.push_back(p);
	return static_cast<std::uint32_t>(base_ + added_.size() - 1);
}

bool Session::twins(std::uint32_t e) const
{
	const native::Edge& edge = mesh_.edges[e];
	if (edge.oppositeEdge < 0)
		return false;
	const native::Edge& o = mesh_.edges[static_cast<std::size_t>(edge.oppositeEdge)];
	return o.oppositeEdge == static_cast<std::int32_t>(e) && o.a == edge.b && o.b == edge.a;
}

std::uint32_t Session::vertexOnEdge(std::uint32_t e, double t)
{
	const native::Edge& edge = mesh_.edges[e];
	if (t <= 0)
		return edge.a;
	if (t >= 1)
		return edge.b;
	std::uint32_t key = e;
	if (twins(e) && static_cast<std::uint32_t>(edge.oppositeEdge) < e)
	{
		key = static_cast<std::uint32_t>(edge.oppositeEdge);
		t = 1 - t;
	}
	std::vector<std::pair<double, std::uint32_t>>& known = onEdge_[key];
	for (const auto& [u, v] : known)
		if (std::fabs(u - t) < 1e-9)
			return v;
	const P3& a = mesh_.vertices[mesh_.edges[key].a];
	const P3& b = mesh_.vertices[mesh_.edges[key].b];
	const std::uint32_t v = addVertex({ a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t, a[2] + (b[2] - a[2]) * t });
	known.push_back({ t, v });
	return v;
}

void Session::replaceFace(std::size_t f, std::vector<Piece> pieces)
{
	pieces_[f] = std::move(pieces);
}

Stats Session::commit()
{
	Stats st;
	const std::vector<native::Edge>& E = mesh_.edges;
	const std::vector<native::Face>& F = mesh_.faces;
	st.componentsBefore = components(mesh_);
	st.pairsBefore = mutualPairs(mesh_);

	// every face as pieces: a face left alone is one piece of its whole edges
	std::vector<std::vector<Piece>> all(F.size());
	for (std::size_t f = 0; f < F.size(); ++f)
	{
		if (const auto it = pieces_.find(f); it != pieces_.end())
		{
			all[f] = std::move(it->second);
			++st.facesReplaced;
			continue;
		}
		Piece whole;
		for (std::uint32_t k = 0; k < F[f].numEdges; ++k)
		{
			whole.verts.push_back(E[F[f].startEdge + k].a);
			whole.src.push_back({ static_cast<std::int32_t>(F[f].startEdge + k), 0.0, 1.0 });
		}
		all[f].push_back(std::move(whole));
	}

	// the stretches of every source edge, by t: (t0, the vertex at t0)
	std::vector<std::vector<std::pair<double, std::uint32_t>>> starts(E.size());
	for (const std::vector<Piece>& pieces : all)
		for (const Piece& p : pieces)
			for (std::size_t i = 0; i < p.verts.size(); ++i)
				if (p.src[i].edge >= 0)
					starts[static_cast<std::size_t>(p.src[i].edge)].push_back({ p.src[i].t0, p.verts[i] });
	for (auto& s : starts)
		std::sort(s.begin(), s.end());

	const auto lengthXZ = [&](std::size_t e)
	{
		const P3& a = mesh_.vertices[E[e].a];
		const P3& b = mesh_.vertices[E[e].b];
		return std::hypot(b[0] - a[0], b[2] - a[2]);
	};
	// t of point p on edge e's own segment (xz projection, clamped)
	const auto along = [&](std::size_t e, const P3& p)
	{
		const P3& a = mesh_.vertices[E[e].a];
		const P3& b = mesh_.vertices[E[e].b];
		const double dx = b[0] - a[0], dz = b[2] - a[2], len2 = dx * dx + dz * dz;
		return len2 > 0 ? std::clamp(((p[0] - a[0]) * dx + (p[2] - a[2]) * dz) / len2, 0.0, 1.0) : 0.0;
	};

	// each pair, once: a split on one side that the other lacks becomes the other's own split
	std::vector<std::vector<std::pair<double, std::uint32_t>>> inserts(E.size());
	for (std::size_t e = 0; e < E.size(); ++e)
	{
		const std::int32_t oi = E[e].oppositeEdge;
		if (oi <= static_cast<std::int32_t>(e) || E[static_cast<std::size_t>(oi)].oppositeEdge != static_cast<std::int32_t>(e))
			continue;
		const std::size_t o = static_cast<std::size_t>(oi);
		if (starts[e].size() <= 1 && starts[o].size() <= 1)
			continue;
		const bool tw = twins(static_cast<std::uint32_t>(e));
		const auto give = [&](std::size_t from, std::size_t to)
		{
			const double length = lengthXZ(to);
			for (std::size_t k = 1; k < starts[from].size(); ++k)
			{
				const auto [t, v] = starts[from][k];
				const double u = tw ? 1 - t : along(to, vertex(v));
				bool have = false;
				for (std::size_t j = 1; j < starts[to].size() && !have; ++j)
					have = starts[to][j].second == v || std::fabs(starts[to][j].first - u) * length < minPart_;
				if (have || u * length < minPart_ || (1 - u) * length < minPart_)
					continue;
				const P3& a = mesh_.vertices[E[to].a];
				const P3& b = mesh_.vertices[E[to].b];
				inserts[to].push_back({ u, tw ? v : addVertex({ a[0] + (b[0] - a[0]) * u, a[1] + (b[1] - a[1]) * u, a[2] + (b[2] - a[2]) * u }) });
			}
		};
		give(e, o);
		give(o, e);
	}
	for (std::size_t f = 0; f < all.size(); ++f)
	{
		bool grew = false;
		for (Piece& p : all[f])
		{
			Piece out;
			for (std::size_t i = 0; i < p.verts.size(); ++i)
			{
				out.verts.push_back(p.verts[i]);
				const Src s = p.src[i];
				if (s.edge < 0 || inserts[static_cast<std::size_t>(s.edge)].empty())
				{
					out.src.push_back(s);
					continue;
				}
				std::vector<std::pair<double, std::uint32_t>> in;
				for (const auto& x : inserts[static_cast<std::size_t>(s.edge)])
					if (x.first > s.t0 + 1e-12 && x.first < s.t1 - 1e-12)
						in.push_back(x);
				std::sort(in.begin(), in.end());
				double t0 = s.t0;
				for (const auto& [t, v] : in)
				{
					out.src.push_back({ s.edge, t0, t });
					out.verts.push_back(v);
					t0 = t;
				}
				out.src.push_back({ s.edge, t0, s.t1 });
				grew = grew || !in.empty();
			}
			p = std::move(out);
		}
		st.facesTouched += grew && !pieces_.count(f);
	}

	// write the faces and edges
	std::vector<native::Face> faces;
	std::vector<native::Edge> edges;
	std::vector<Src> srcOf;
	std::vector<std::int32_t> faceOf;
	std::vector<std::size_t> sourceFace; // per output face
	for (std::size_t f = 0; f < all.size(); ++f)
		for (const Piece& p : all[f])
		{
			native::Face nf = F[f];
			nf.startEdge = static_cast<std::uint32_t>(edges.size());
			nf.numEdges = static_cast<std::uint16_t>(p.verts.size());
			for (std::size_t i = 0; i < p.verts.size(); ++i)
			{
				native::Edge ne;
				ne.a = p.verts[i];
				ne.b = p.verts[(i + 1) % p.verts.size()];
				if (p.src[i].edge >= 0)
				{
					ne.flags = E[static_cast<std::size_t>(p.src[i].edge)].flags;
					ne.linked = E[static_cast<std::size_t>(p.src[i].edge)].linked;
				}
				edges.push_back(ne);
				srcOf.push_back(p.src[i]);
				faceOf.push_back(static_cast<std::int32_t>(faces.size()));
			}
			faces.push_back(nf);
			sourceFace.push_back(f);
		}
	const auto pair = [&](std::size_t x, std::size_t y)
	{
		edges[x].oppositeEdge = static_cast<std::int32_t>(y);
		edges[x].oppositeFace = faceOf[y];
		edges[y].oppositeEdge = static_cast<std::int32_t>(x);
		edges[y].oppositeFace = faceOf[x];
	};

	// cut lines: with the piece across, by vertex ids
	std::map<std::tuple<std::size_t, std::uint32_t, std::uint32_t>, std::size_t> cutLines;
	for (std::size_t x = 0; x < edges.size(); ++x)
		if (srcOf[x].edge < 0)
			cutLines[{ sourceFace[static_cast<std::size_t>(faceOf[x])], edges[x].a, edges[x].b }] = x;
	for (const auto& [key, x] : cutLines)
	{
		if (edges[x].oppositeEdge >= 0)
			continue;
		const auto twin = cutLines.find({ std::get<0>(key), std::get<2>(key), std::get<1>(key) });
		if (twin != cutLines.end() && twin->second != x && edges[twin->second].oppositeEdge < 0)
			pair(x, twin->second);
		else
			++st.cutLinesUnpaired;
	}

	// source pairs: their stretches crosswise (one count each side), else by overlap along the edge
	std::vector<std::vector<std::pair<double, std::size_t>>> stretches(E.size());
	for (std::size_t x = 0; x < edges.size(); ++x)
		if (srcOf[x].edge >= 0)
			stretches[static_cast<std::size_t>(srcOf[x].edge)].push_back({ srcOf[x].t0, x });
	for (auto& s : stretches)
		std::sort(s.begin(), s.end());
	for (std::size_t e = 0; e < E.size(); ++e)
	{
		if (E[e].linked && stretches[e].size() > 1)
			++st.linkedSplit;
		const std::int32_t oi = E[e].oppositeEdge;
		if (oi < 0)
			continue;
		const std::size_t o = static_cast<std::size_t>(oi);
		const auto& A = stretches[e];
		const auto& B = stretches[o];
		if (E[o].oppositeEdge != static_cast<std::int32_t>(e))
		{
			// a one-way partner (not made by this mesh's passes): kept one-way while both are whole
			if (A.size() == 1 && B.size() == 1)
			{
				edges[A[0].second].oppositeEdge = static_cast<std::int32_t>(B[0].second);
				edges[A[0].second].oppositeFace = faceOf[B[0].second];
			}
			continue;
		}
		if (o < e)
			continue;
		if (A.size() == B.size())
		{
			for (std::size_t i = 0; i < A.size(); ++i)
				pair(A[i].second, B[B.size() - 1 - i].second);
			continue;
		}
		const bool tw = twins(static_cast<std::uint32_t>(e));
		const auto span = [&](std::size_t x) -> std::pair<double, double>
		{
			if (srcOf[x].edge == static_cast<std::int32_t>(e))
				return { srcOf[x].t0, srcOf[x].t1 };
			if (tw)
				return { 1 - srcOf[x].t1, 1 - srcOf[x].t0 };
			const double u = along(e, vertex(edges[x].a)), v = along(e, vertex(edges[x].b));
			return { std::min(u, v), std::max(u, v) };
		};
		std::vector<std::tuple<double, std::size_t, std::size_t>> overlaps;
		for (const auto& [ta, x] : A)
			for (const auto& [tb, y] : B)
			{
				const auto [a0, a1] = span(x);
				const auto [b0, b1] = span(y);
				if (const double shared = std::min(a1, b1) - std::max(a0, b0); shared > 0)
					overlaps.push_back({ shared, x, y });
			}
		std::sort(overlaps.begin(), overlaps.end(), [](const auto& l, const auto& r) { return std::get<0>(l) > std::get<0>(r); });
		std::size_t made = 0;
		for (const auto& [shared, x, y] : overlaps)
			if (edges[x].oppositeEdge < 0 && edges[y].oppositeEdge < 0)
			{
				pair(x, y);
				++made;
			}
		st.partsUnpaired += A.size() + B.size() - 2 * made;
		st.pairsLost += made == 0;
	}

	mesh_.vertices.insert(mesh_.vertices.end(), added_.begin(), added_.end());
	mesh_.faces = std::move(faces);
	mesh_.edges = std::move(edges);
	added_.clear();
	onEdge_.clear();
	pieces_.clear();
	base_ = mesh_.vertices.size();
	st.pairsAfter = mutualPairs(mesh_);
	st.asymmetry = ground::oppositeAsymmetry(mesh_);
	st.componentsAfter = components(mesh_);
	return st;
}

} // namespace knav::mesh_edit
