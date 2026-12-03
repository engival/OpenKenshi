// Offline road normalization (kenshi-k16.6.716 analysis, k16.6.718 fixups). Reads the game data dir, runs kworld::normalizeRoads over the raw roads.
//   kroads_normalize [DATA_DIR] [OUT.tsv]          the analysis: the change list as TSV (stdout or OUT), data stamp in the header, counts per kind
//   kroads_normalize --emit [DATA_DIR] [OUT.tsv]   the fixup rows (format v2, docs/formats/ROAD_FIXUPS.md): the content of data/fixups/roads_normalized.tsv
// Nothing is applied here; the loader applies the generated file, never normalizing at launch.

#include "kworld/roads.hpp"
#include "kworld/roads_normalize.hpp"

#include <cstdio>
#include <exception>
#include <iostream>
#include <string>
#include "tool_args.hpp"

#ifndef KENSHI_DATA
#define KENSHI_DATA ""
#endif

namespace {

std::string at(const kworld::RoadRef& r)
{
	if (r.road.empty())
		return "";
	return r.road + "#" + (r.marker >= 0 ? std::to_string(r.marker) : std::to_string(r.segment) + "+" + std::to_string(r.t).substr(0, 5));
}

std::string num(double v)
{
	char buf[32];
	std::snprintf(buf, sizeof(buf), "%.1f", v);
	return buf;
}

} // namespace

int main(int argc, char** argv)
{
	tool_args(argc, argv, "kroads_normalize [--emit] [DATA_DIR [OUT_FILE]]", { "--emit" });
	try
	{
		const bool emit = argc > 1 && std::string(argv[1]) == "--emit";
		if (emit)
		{
			--argc;
			++argv;
		}
		const std::string dataDir = argc > 1 && argv[1][0] ? argv[1] : KENSHI_DATA;
		std::FILE* out = argc > 2 ? std::fopen(argv[2], "w") : stdout;
		if (!out)
		{
			std::cerr << "cannot write " << argv[2] << "\n";
			return 1;
		}
		const kworld::RoadInputStamp stamp = kworld::roadInputStamp(dataDir);
		const kworld::RoadNetwork net = kworld::RoadNetwork::load(dataDir);
		const kworld::RoadNormalizeResult result = kworld::normalizeRoads(net);
		if (emit)
		{
			const std::string text = kworld::writeRoadFixups(kworld::emitNormalizedFixups(net, result, stamp));
			std::fwrite(text.data(), 1, text.size(), out);
			if (out != stdout)
				std::fclose(out);
			return 0;
		}
		std::fprintf(out, "# kroads_normalize v1 zone=%.0f roads=%zu\n# data_stamp %016llx\n", kworld::RoadNormalizeResult::kZone, net.roads().size(), static_cast<unsigned long long>(stamp.hash));
		for (const auto& layer : stamp.layers)
			std::fprintf(out, "# layer %s size=%llu fnv=%016llx\n", layer.layer.c_str(), static_cast<unsigned long long>(layer.size), static_cast<unsigned long long>(layer.hash));
		for (std::size_t k = 0; k < result.perKind.size(); ++k)
			std::fprintf(out, "# count %s %zu\n", kworld::roadChangeKindName(static_cast<kworld::RoadChange::Kind>(k)), result.perKind[k]);
		const char* names[] = {"0-1", "1-5", "5-10", "10-25", "25-50", "50-100", "100-200"};
		for (std::size_t i = 0; i < 7; ++i)
			std::fprintf(out, "# hist %s cross_pairs=%zu same_road_pairs=%zu marker_to_segment=%zu\n", names[i], result.pairsCross[i], result.pairsSame[i], result.markerSegment[i]);
		std::fprintf(out, "kind\ta\tb\ta_end\tb_end\tx\tz\tx2\tz2\tdistance\tnodes\treversed\tnote\n");
		for (const kworld::RoadChange& c : result.changes)
			std::fprintf(out, "%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%d\t%d\t%s\n", kworld::roadChangeKindName(c.kind), at(c.a).c_str(), at(c.b).c_str(), at(c.aEnd).c_str(), at(c.bEnd).c_str(), num(c.x).c_str(), num(c.z).c_str(),
				c.kind == kworld::RoadChange::Kind::Overlap ? num(c.x2).c_str() : "", c.kind == kworld::RoadChange::Kind::Overlap ? num(c.z2).c_str() : "", num(c.distance).c_str(), c.nodes, c.reversed ? 1 : 0, c.note.c_str());
		if (out != stdout)
			std::fclose(out);
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "kroads_normalize: " << e.what() << "\n";
		return 1;
	}
}
