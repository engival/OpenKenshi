#include "ksim/world/world_state.hpp"

#include "ksim/core/state.hpp"
#include "kworld/gamedata.hpp"

namespace ksim::worldstate {

void collectStatuses(const flecs::world& ecs, Facts& facts, const state::WorldEventState* events)
{
	if (events == nullptr)
		events = ecs.get<state::WorldEventState>(); // the world's own set, when there is one
	if (events != nullptr)
	{
		facts.playerTouched.insert(events->playerTouched.begin(), events->playerTouched.end());
		// The dead set first: it is what remembers a unique character whose body (its instance) is gone.
		for (const std::string& sid : events->dead)
			facts.npcStatus[sid] = kDead;
	}
	ecs.each([&](flecs::entity entity, const state::CharacterInstance& character)
	{
		if (character.templateSid.empty())
			return;
		std::int32_t status = kAlive;
		if (const state::Fighter* f = entity.get<state::Fighter>())
		{
			// A held slave or a caged body is imprisoned (UNSURE: an escaping slave is not counted).
			if (f->dead)
				status = kDead;
			else if (f->cageBuilding != 0 || f->slaveState == 1)
				status = kImprisoned;
		}
		auto [at, inserted] = facts.npcStatus.emplace(character.templateSid, status);
		if (!inserted && status == kDead)
			at->second = kDead; // several instances of one record: dead if any is
	});
}

std::size_t countStates(const kdata::GameData& data)
{
	return data.byType(kworld::itemTypeByName("WORLD_EVENT_STATE")).size();
}

std::size_t countTrue(const kdata::GameData& data, const Facts& facts)
{
	std::size_t count = 0;
	for (const kdata::Record* state : data.byType(kworld::itemTypeByName("WORLD_EVENT_STATE")))
		count += stateHolds(data, facts, *state) ? 1 : 0;
	return count;
}

} // namespace ksim::worldstate
