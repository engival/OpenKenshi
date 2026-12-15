// The buildings with special-case actions: one directory each (`<record-slug>/entry.cpp`), listed here.
#include "special.hpp"

#include <cstdlib>

namespace knav
{

namespace special
{
extern const SpecialBuilding kOutpostS4;	// outpost_s4_1111/
extern const SpecialBuilding kStormHouse;	// storm_house_3384/
}

const SpecialBuilding* findSpecial(const std::string& buildingID)
{
	static const SpecialBuilding* const kAll[] = {
		&special::kOutpostS4,
		&special::kStormHouse,
	};
	for (const SpecialBuilding* entry : kAll)
		if (buildingID == entry->building)
			return entry;
	return nullptr;
}

bool specialLog()
{
	static const bool log = KSIM_DEV && std::getenv("KSIM_NAV_SPECIAL_LOG") != nullptr;	// debug output only, a dev build's
	return log;
}

} // namespace knav
