// 176 HUNTING_BLOODSMELL keeps the smell source's height (positions rule 2, kenshi-k16.7.413): a smell on the Hub's town wall, by the Bar,
// walks the hunter up the ramp and the walk ends on the wall's top, not on the street under it. Needs the shipped navtiles (exit 77 without).

#include "dt27_rig.hpp"

#include "ksim/ai/routines.hpp"
#include "ksim/net/simlink_scenario.hpp"

#include "knav/native.hpp"

#include <filesystem>

namespace {

using namespace ksim;
using namespace dt27;

void huntsUpstairs()
{
	std::vector<kworld::ZoneCell> hub;
	for (int dz = -1; dz <= 1; ++dz)
		for (int dx = -1; dx <= 1; ++dx)
			hub.push_back({simlink::kHubZoneX + dx, simlink::kHubZoneZ + dz});
	Rig rig({{routines::task::HuntingBloodsmell}}, 2);
	rig.sim.enableNavigation(MeshNavigator::openNative(KENSHI_DATA, hub));
	constexpr double kUpX = -51120.0, kUpY = 1649.2, kUpZ = 2451.0; // the made wall's walkway north of the Bar (the point used before, 1671.46, was a wall connector's raised top: the made wall builds none)
	const auto street = rig.sim.navigation()->walker().snap({-51320.0, 1567.16, 2700.0}, 8.0);
	test::require(street.has_value(), "the street start is off the mesh");
	state::Fighter& member = rig.fighterOf(rig.member);
	member.x = street->x;
	member.y = street->y;
	member.z = street->z;
	test::require(rig.sim.setSquadSmell(rig.squad, kUpX, kUpY, kUpZ), "the squad took no smell");
	test::require(rig.until(60.0, [&] { return std::hypot(rig.fighterOf(rig.member).x - kUpX, rig.fighterOf(rig.member).z - kUpZ) < 6.0; }),
		"176: the hunter did not reach the smell's xz in a minute (it is at " + std::to_string(rig.fighterOf(rig.member).x) + " " + std::to_string(rig.fighterOf(rig.member).y) + " " + std::to_string(rig.fighterOf(rig.member).z) + ")");
	const double y = rig.fighterOf(rig.member).y;
	test::require(std::fabs(y - kUpY) < 6.0, "176: the walk ended on another floor (y " + std::to_string(y) + ", the smell at " + std::to_string(kUpY) + ")");
	std::cout << "  176: the hunt ended on the smell's floor\n";
}

} // namespace

int main()
{
	try
	{
		if (!std::filesystem::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cout << "ksim_hunting_smell_floor: SKIPPED: no shipped navtiles\n";
			return 77;
		}
		huntsUpstairs();
		std::cout << "ksim_hunting_smell_floor: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_hunting_smell_floor: FAILED: " << e.what() << "\n";
		return 1;
	}
}
