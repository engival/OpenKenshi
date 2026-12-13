#pragma once
// One place that cuts faces of a linked mesh and carries its links (user 2026-12-12: "a single central 'chop this polygon into two pieces along
// this line' helper ... they all need a basic 'preserve the metadata / linkages'"; kenshi-k16.7.645). Private to knav's sources.
//
// The caller decides the geometry: which faces, which pieces, which points. The session carries everything else, by name, never by position:
//  - a piece edge says where it came from: a stretch [t0, t1] of one source edge (t from its a to its b; piece edges keep the face's winding),
//    or a cut line inside the face;
//  - an edge pair is decided once, at commit. A pair need not share its vertices (a generated mesh pairs edges up to 2 u apart and 5 u in
//    height, surfgen matchSeparationMax / matchStep, and corners 0.01 u apart are two vertices): where one side was split and the other was
//    not, the other is split at its own point (the split point projected onto its own segment, at its own height) and the stretches pair
//    crosswise; a split within `minPart` of the other's end leaves that side whole and the stretch overlapping it most keeps it;
//  - a cut line pairs with the cut line of the piece across it by vertex ids (one face's pieces share the cut's vertices);
//  - pieces copy the source face (data, top, door, floor, stairTop), piece edges the source edge's flags and linked bit.
// A streaming-link edge has no partner index: the other mesh meets its new corner by its own pass (counted in Stats::linkedSplit).

#include "knav/native.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

namespace knav::mesh_edit
{

using P3 = std::array<double, 3>;

// A piece edge's provenance: the stretch [t0, t1] (t0 < t1) of source edge `edge`, or edge -1: a cut line inside the source face.
struct Src
{
	std::int32_t edge = -1;
	double t0 = 0, t1 = 1;
};

// A simple polygon in the source face's winding; src[i] is the edge verts[i] -> verts[i + 1].
struct Piece
{
	std::vector<std::uint32_t> verts;
	std::vector<Src> src;
};

struct Stats
{
	std::size_t facesReplaced = 0; // faces the caller gave pieces
	std::size_t facesTouched = 0; // faces left whole that took a corner because their partner was split
	std::size_t pairsBefore = 0, pairsAfter = 0; // mutual edge pairs
	std::size_t pairsLost = 0; // source pairs with no pair among their stretches (0)
	std::size_t partsUnpaired = 0; // stretches of a split pair left with no partner (a split within minPart of the other side's end)
	std::size_t cutLinesUnpaired = 0; // cut-line edges with no twin in the face's other pieces (0)
	std::size_t linkedSplit = 0; // streaming-link edges split
	std::size_t asymmetry = 0; // ground::oppositeAsymmetry after the commit (0)
	std::size_t componentsBefore = 0, componentsAfter = 0; // faces joined over opposites (equal)
};

class Session
{
public:
	explicit Session(native::Mesh& mesh, double minPart = 0.05);

	// The vertex at t along edge e (0 = its a, 1 = its b). Both edges of a pair over the same two vertices get one vertex for one point.
	std::uint32_t vertexOnEdge(std::uint32_t e, double t);
	const P3& vertex(std::uint32_t v) const { return v < base_ ? mesh_.vertices[v] : added_[v - base_]; }
	const native::Mesh& mesh() const { return mesh_; }

	// Face f becomes `pieces` (together they cover it).
	void replaceFace(std::size_t f, std::vector<Piece> pieces);
	bool replaced(std::size_t f) const { return pieces_.count(f) != 0; }
	bool anyReplaced() const { return !pieces_.empty(); }
	std::size_t replacedCount() const { return pieces_.size(); }

	// Writes the mesh: faces in their order, each replaced one by its pieces in theirs.
	Stats commit();

private:
	native::Mesh& mesh_;
	double minPart_;
	std::size_t base_;
	std::vector<P3> added_;
	std::map<std::uint32_t, std::vector<std::pair<double, std::uint32_t>>> onEdge_; // per canonical edge: (t, vertex)
	std::map<std::size_t, std::vector<Piece>> pieces_;

	std::uint32_t addVertex(const P3& p);
	bool twins(std::uint32_t e) const;
};

} // namespace knav::mesh_edit
