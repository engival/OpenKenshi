#pragma once
// The worn locked shackle entry, one rule for the sim (lock_tasks, world_tasks), the wire (ITEM_LOCK) and the dialogue condition 64.
#include "ksim/core/state.hpp"
#include "kdata/gamedata.hpp"

namespace ksim
{

// The worn ARMOUR entry marked `is locked` in the boots slot (9: Prisoner and Faulty Prisoner Shackles) or the body slot (5: the
// Hive SHACKLES-BODY); those are the data's only three locked records (DIALOGUE_CONDITIONS_STATIC 64). nullptr when none is worn.
// `record` (optional) receives the entry's ARMOUR record.
inline const state::Inventory::Entry* wornLockedShackle(const kdata::GameData* data, const state::Inventory* held, const kdata::Record** record = nullptr)
{
	if (data == nullptr || held == nullptr)
		return nullptr;
	for (const state::Inventory::Entry& entry : held->items)
	{
		if (entry.slot != state::Inventory::kArmourBase + 9 && entry.slot != state::Inventory::kArmourBase + 5)
			continue;
		if (const kdata::Record* found = data->find(entry.itemSid); found != nullptr && found->boolOr("is locked", false))
		{
			if (record != nullptr)
				*record = found;
			return &entry;
		}
	}
	return nullptr;
}

}
