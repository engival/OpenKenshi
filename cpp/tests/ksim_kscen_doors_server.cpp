// kenshi-k16.6.874 (client kenshi-m8cv9): ksim_server on a world bake (--navworld) streams the doors of a .kscen building it stands.
// The server opens MeshNavigator::openWorld; the building's zone is gathered and baked from the game data when it is stood, so its door
// polygons exist and the interactables stream carries the house's doors (state 2 for locked=1). The Session below is the server's own:
// tests/data/door_locked.kscen through scenario::apply, the frames decoded as the client reads them. argv[1]: the world navmesh bake
// directory (exit 77 without the scenario's region).
#include "ksim/combat/combat_data.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/net/simlink.hpp"
#include "ksim/net/simlink_scenario.hpp"
#include "ksim/save/scenario_file.hpp"
#include "ksim/core/simulation.hpp"

#include "ksim/dev/build_paths.hpp"

#include "kworld/coords.hpp"
#include "kworld/loadorder.hpp"
#include "knav/native.hpp"
#include "knav/navmesh.hpp"
#include "test_util.hpp"

#include <cmath>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

using namespace ksim;
namespace ks = ksim::simlink;

namespace {

template <typename T>
T at(const std::vector<std::uint8_t>& b, std::size_t pos)
{
	test::require(pos + sizeof(T) <= b.size(), "frame overrun");
	T v;
	std::memcpy(&v, b.data() + pos, sizeof(T));
	return v;
}

// The doors of the house's building as the wire last said them: id -> state.
void parse(const std::vector<std::uint8_t>& bytes, std::map<std::uint64_t, std::uint8_t>& doors)
{
	for (std::size_t pos = 0; pos < bytes.size();)
	{
		const std::uint32_t len = at<std::uint32_t>(bytes, pos);
		const std::uint16_t type = at<std::uint16_t>(bytes, pos + 4);
		const std::vector<std::uint8_t> body(bytes.begin() + static_cast<std::ptrdiff_t>(pos + 6), bytes.begin() + static_cast<std::ptrdiff_t>(pos + 4 + len));
		pos += 4 + len;
		if (type != ks::kInteractable || body.size() < 46 || body[16] != ks::kInteractableDoor)
			continue;
		const std::uint64_t id = at<std::uint64_t>(body, 8);
		doors[id] = body[45];
	}
}

} // namespace

int main(int argc, char** argv)
{
	try
	{
		scenario::File file = scenario::parseFile(KSIM_KSCEN_DOORS);
		const kworld::ZoneCell zone = kworld::zoneCellOf(file.centreX, file.centreZ);
		if (argc < 2 || !std::filesystem::exists(std::string(argv[1]) + "/" + knav::regionFileName(zone.x / knav::kRegionZones, zone.z / knav::kRegionZones))
			|| !std::filesystem::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cout << "ksim_kscen_doors_server: SKIPPED: needs the world navmesh bake with the scenario's region and the shipped navtiles\n";
			return 77;
		}
		std::vector<kworld::ZoneCell> zones;
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				zones.push_back({zone.x + dx, zone.z + dz});
		SpawnOptions spawn;
		spawn.seed = 7;
		Simulation sim = Simulation::newGame(KENSHI_DATA, kworld::resolveLoadOrder(KENSHI_DATA, ""), spawn);
		sim.markPristine();
		const std::shared_ptr<const kdata::GameData> gameData = sim.gameData();
		const std::shared_ptr<const CombatData> combatData = CombatData::build(*gameData, KENSHI_DATA);
		CombatSettings settings;
		settings.substeps = 2;
		sim.enableCombat(combatData, settings);
		sim.enableNavigation(MeshNavigator::openWorld(argv[1], zones, KENSHI_DATA)); // as the server's --navworld
		simlink::ServerContext context;
		context.gameData = gameData;
		scenario::check(*gameData, file);
		sim.newWorld();
		sim.run(1);
		scenario::apply(sim, *gameData, *combatData, context, file, 5);

		ks::Session session(sim, context);
		std::map<std::uint64_t, std::uint8_t> doors;
		{
			std::vector<std::uint8_t> bytes;
			ks::BinaryWriter w(bytes);
			session.begin(w);
			std::vector<std::uint8_t> hello;
			ks::BinaryWriter h(hello);
			h.begin(ks::kHello);
			h.u32("magic", ks::kMagic);
			h.u16("protocol", ks::kProtocol);
			h.u8("role", 0);
			h.u64("dataHash", context.dataHash);
			h.str("name", "test");
			h.end();
			test::require(session.onFrame(ks::kHello, hello.data() + 6, hello.size() - 6, w), "hello refused");
			session.sendTick(w, true);
			parse(bytes, doors);
		}
		for (int tick = 0; tick < 40; ++tick)
		{
			sim.tick();
			std::vector<std::uint8_t> bytes;
			ks::BinaryWriter w(bytes);
			session.sendTick(w, false);
			parse(bytes, doors);
		}
		// The house's doors are the sim's player-owned building doors (the Hub's are nobody's or a town's); each must be on the wire, locked.
		std::size_t house = 0, onWire = 0, locked = 0;
		sim.world().ecs().each([&](const state::Id& id, const state::Door& door)
		{
			if (door.ownerSid != sim.playerFactionSid() || door.building == 0)
				return;
			++house;
			const auto wire = doors.find(id.value);
			onWire += wire != doors.end();
			locked += wire != doors.end() && wire->second == 2;
		});
		std::cout << "the house has " << house << " doors, " << onWire << " on the wire, " << locked << " locked there\n";
		test::require(house > 0, "the stood house has no door entity");
		test::require(onWire == house, "a door of the stood house did not reach the interactables stream");
		test::require(locked == house, "a door of the locked=1 house is not state 2 on the wire");
		std::cout << "ksim_kscen_doors_server: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_kscen_doors_server: FAIL: " << e.what() << "\n";
		return 1;
	}
}
