// kenshi-k16.9.7: scenarios/intruder_house.kscen headless. The Wanderer stands in the Storm House with its owner, whose doors are locked at load (`locked=1`):
// (a) the trespass sensor fires EV_INTRUDER_FOUND and a line spoken for it carries the important bit (SPEECH flags 16; with 8 for the large font);
// (b) a speaker knocked out mid-line sends SPEECH_END (event 42, `end`) for that speaker.
// (c) the SHOO chain is NOT run here: it needs an unlocked private house with its owner at home (ksim_dialogue_events covers it; see the scenario header).
// Needs the world navmesh bake (argv[1], exit 77 without the Hub region).
#include "ksim/dialogue/dialogue_book.hpp"

#include "scenario_rig.hpp"
#include "test_util.hpp"

#include <iostream>
#include <vector>

using namespace ksim;

int main(int, char** argv)
{
	try
	{
		const scenario::File file = scenario::parseFile(ksim::dev::srcPath("../scenarios/intruder_house.kscen"));
		const std::string world = argv[1] != nullptr ? argv[1] : "";
		if (world.empty() || !scenario_rig::hasRegion(file, world))
		{
			std::cout << "ksim_intruder_scenario: SKIPPED: needs the world navmesh bake with the Hub region (pass its directory)\n";
			return 77;
		}
		scenario_rig::Rig rig(file, world, scenario_rig::Window{4, 7, 6, 9, 4});
		Simulation& sim = rig.sim;
		sim.newWorld();
		sim.run(1);
		sim.enableDialogue(DialogueBook::build(rig.gameData));
		std::vector<Simulation::SpeechEvent> heard;
		sim.setSpeechObserver([&](const Simulation::SpeechEvent& e) { heard.push_back(e); });
		const scenario::Placed placed = scenario::apply(sim, *rig.gameData, *rig.combatData, rig.context, file, 3);
		const std::uint64_t wanderer = placed.idOf.at(1);
		const std::uint64_t owner = placed.idOf.at(2);
		test::require(sim.combat()->find(owner)->houseLocked, "locked=1: the owner's house-locked flag is set at load");
		std::uint64_t victim = 0;
		for (int tick = 0; tick < 20 * 60 && victim == 0; ++tick)
		{
			sim.tick();
			for (const Simulation::SpeechEvent& e : heard)
				victim = victim != 0 || e.end || (e.flags & 16) == 0 ? victim : e.speaker;
		}
		test::require(sim.crimeRecord(wanderer) != nullptr && sim.crimeRecord(wanderer)->crime == 11, "the Wanderer is written up for trespassing (crime 11)");
		test::require(victim != 0, "(a) a line with the important bit (flags 16) was spoken within 60 s");
		for (const Simulation::SpeechEvent& e : heard)
		{
			if (e.speaker == victim && (e.flags & 16) != 0)
			{
				test::require((e.flags & 8) != 0, "an INTRUDER_FOUND line is large and important (flags 24): " + std::to_string(e.flags));
				std::cout << "important line by " << e.speaker << ": " << e.text << " (flags " << int(e.flags) << ")\n";
				break;
			}
		}
		// (b) the speaker goes down mid-line.
		const std::size_t before = heard.size();
		state::Fighter* down = const_cast<CombatArena*>(sim.combat())->find(victim);
		down->unconscious = true;
		down->koTimer = 600.0;
		sim.tick();
		bool ended = false;
		for (std::size_t i = before; i < heard.size(); ++i)
			ended = ended || (heard[i].end && heard[i].speaker == victim);
		test::require(ended, "(b) SPEECH_END (event 42) for the speaker knocked out mid-line");
		std::cout << "ksim_intruder_scenario ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "error: " << e.what() << "\n";
		return 1;
	}
}
