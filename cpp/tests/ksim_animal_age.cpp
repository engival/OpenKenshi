// A squad animal rolls its age at spawn (rwh.193 section 5, createRandomSquad 140583a10): age = rand * `animal age random` - 0.1 +
// the entry's v2 * 0.01, clamped >= 0, for an `animals` / `animals2` member, by the one makeFighter every spawn path (new game, world
// squads, residents) builds a fighter with. Every world SQUAD_TEMPLATE with an animals list is swept over seeds: each age lies in its own
// range, and a template whose range has width shows more than one age. Anything not in such a list stays 1. The age is saved (v119).

#include "ksim/combat/combat.hpp"
#include "ksim/combat/combat_data.hpp"
#include "ksim/core/clock.hpp"
#include "ksim/economy/trade.hpp"
#include "ksim/core/simulation.hpp"
#include "ksim/save/scenario_file.hpp"

#include "kdata/gamedata.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"

#include "sim_access.hpp"
#include "test_util.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <memory>
#include <set>
#include <sstream>
#include <string>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

using namespace ksim;

int main()
{
	try
	{
		const auto gd = std::make_shared<const kdata::GameData>(kworld::loadMergedGameData(KENSHI_DATA));
		const auto data = CombatData::build(*gd, KENSHI_DATA);
		const std::int32_t animalType = kworld::itemTypeByName("ANIMAL_CHARACTER");
		std::size_t entries = 0;
		std::size_t spread = 0;
		for (const kdata::Record* squad : gd->byType(kworld::itemTypeByName("SQUAD_TEMPLATE")))
		{
			const double random = squad->floatOr("animal age random", 0.1);
			std::set<std::string> listed; // makeFighter takes the FIRST entry naming an animal (it knows the character, not its list slot: UNSURE for a repeat)
			for (const std::string_view list : {"animals", "animals2"})
			{
				const kdata::RefCategory* refs = squad->findRefs(list);
				if (refs == nullptr)
					continue;
				for (const kdata::RefEntry& entry : refs->entries)
				{
					const kdata::Record* animal = gd->find(entry.targetID);
					if (animal == nullptr || animal->type != animalType || !listed.insert(entry.targetID).second)
						continue;
					const double low = std::max(0.0, entry.v2 * 0.01 - 0.1);
					const double high = std::max(0.0, entry.v2 * 0.01 - 0.1 + random);
					std::set<double> seen;
					for (std::uint64_t seed = 1; seed <= 40; ++seed)
					{
						std::uint64_t rng = seed * 7919;
						const state::Fighter f = data->makeFighter(*gd, entry.targetID, "", rng, squad->stringID);
						test::require(f.age >= low - 1e-9 && f.age <= high + 1e-9, squad->name + ": " + animal->name + " age " + std::to_string(f.age)
							+ " outside " + std::to_string(low) + ".." + std::to_string(high));
						seen.insert(f.age);
					}
					++entries;
					if (high > low + 1e-6)
					{
						test::require(seen.size() > 1, squad->name + ": " + animal->name + " rolled one age over a " + std::to_string(high - low) + " wide range (random " + std::to_string(random) + ", v2 " + std::to_string(entry.v2) + ")");
						++spread;
					}
				}
			}
		}
		test::require(entries > 0 && spread > 0, "the data has world squads with animals lists, some with an age range");
		std::cout << "ksim_animal_age: " << entries << " animals entries swept, " << spread << " with a range\n";

		// Out of a squad's animals list: adult. A human never rolls.
		std::uint64_t rng = 5;
		for (const kdata::Record* animal : gd->byType(animalType))
		{
			test::require(data->makeFighter(*gd, animal->stringID, "", rng).age == 1.0, "an animal spawned with no squad template stays adult");
			break;
		}

		// A saved / scenario character's own `age` wins over the roll; an absent one keeps it.
		{
			scenario::Char c;
			std::vector<scenario::Item> carried;
			std::set<std::string> unmapped;
			state::Fighter rolled = data->makeFighter(*gd, gd->byType(animalType).front()->stringID, "", rng);
			rolled.age = 0.8;
			scenario::applyChar(*gd, *data, c, rolled, carried, unmapped);
			test::require(rolled.age == 0.8, "a character with no age kept the roll");
			c.age = 0.25;
			scenario::applyChar(*gd, *data, c, rolled, carried, unmapped);
			test::require(rolled.age == 0.25, "an explicit age did not win over the roll");
		}

		// rwh.248: what the age drives, on the Bonedog (scale min / max / lifespan read from its record, never hard-coded).
		{
			const kdata::Record* dog = nullptr;
			for (const kdata::Record* animal : gd->byType(animalType))
				if (animal->name == "Bonedog")
					dog = animal;
			test::require(dog != nullptr, "no Bonedog in the data");
			const double scaleMin = dog->floatOr("scale min", 0.3f);
			const double scaleMax = dog->floatOr("scale max", 1.0f);
			const double lifespan = dog->floatOr("lifespan", 20.0f);
			test::require(scaleMax > scaleMin && lifespan > 0.0, "the Bonedog's record has no scale range / lifespan");
			const auto aged = [&](double age)
			{
				std::uint64_t seed = 11;
				state::Fighter d = data->makeFighter(*gd, dog->stringID, "", seed);
				const double from = d.bodyScale();
				d.age = age;
				data->applyBodyScale(d, from);
				return d;
			};
			const state::Fighter adult = aged(1.0);
			const state::Fighter pup = aged(0.0);
			test::require(adult.scaleMin == scaleMin && adult.scaleMax == scaleMax && adult.lifespan == lifespan, "the fighter did not take the record's scale / lifespan");
			test::require(std::abs(pup.bodyScale() - scaleMin) < 1e-9, "an age 0 Bonedog's scale is not scale min");
			test::require(std::abs(adult.bodyScale() - scaleMax) < 1e-9, "an age 1 Bonedog's scale is not scale max");
			const double pupRadius = data->pathRadius(pup);
			test::require(std::abs(pupRadius - data->pathRadius(adult.raceSid) * scaleMin) < 1e-9, "the pup's path radius is not the race's x scale min");
			test::require(std::abs(data->body(pup).radius - pupRadius) < 1e-9, "the pup's route body differs from its radius");
			test::require(!pup.parts.empty() && std::abs(pup.parts[0].maxHealth - adult.parts[0].maxHealth * scaleMin / scaleMax) < 1e-9, "the pup's part max HP is not scaled");
			test::require(pup.maxBloodRace < adult.maxBloodRace, "the pup's max blood is not smaller");
			test::require(CombatRules::effectiveStat(pup, CombatRules::kStatStrength) == 0.0 && CombatRules::effectiveStat(pup, CombatRules::kStatAttack) == 0.0
				&& CombatRules::effectiveStat(pup, CombatRules::kStatMartialArts) == 0.0 && CombatRules::weaponSkill(pup) == 0.0, "a pup has stat efficacy");
			test::require(CombatRules::effectiveStat(adult, CombatRules::kStatStrength) > 0.0, "an adult has no strength");
			test::require(trade::animalPrice(1000.0, 0.0) == 100 && trade::animalPrice(1000.0, 1.0) == 1100, "the animal price is not base x (age + 0.1)");
			test::require(std::string(CombatData::ageWord(0.0)) == "Pup" && std::string(CombatData::ageWord(0.39)) == "Pup" && std::string(CombatData::ageWord(0.4)) == "Teen"
				&& std::string(CombatData::ageWord(0.6)) == "Adult" && std::string(CombatData::ageWord(1.1)) == "Adult" && std::string(CombatData::ageWord(1.11)) == "Elder", "the AGE words");
			// Growth: one game day at a time; Adult after 0.6 of the lifespan, 1.0 at the lifespan, and it stops at 1.1.
			state::Fighter grower = pup;
			double days = 0.0;
			bool sawAdult = false;
			while (grower.age < CombatData::kMaxAge && days < lifespan * 2.0)
			{
				data->growAnimal(grower, kGameDaySeconds);
				days += 1.0;
				sawAdult = sawAdult || std::string(CombatData::ageWord(grower.age)) == "Adult";
			}
			test::require(sawAdult && grower.age == CombatData::kMaxAge, "the pup did not grow to Adult and stop at 1.1");
			test::require(std::abs(days - lifespan * CombatData::kMaxAge) <= 1.0, "growth took " + std::to_string(days) + " days over a " + std::to_string(lifespan) + " day lifespan");
			test::require(std::abs(grower.bodyScale() - (scaleMin + (scaleMax - scaleMin) * 1.1)) < 1e-9, "the grown body scale");
			const double stopped = grower.age;
			data->growAnimal(grower, kGameDaySeconds * 10.0);
			test::require(grower.age == stopped, "growth did not stop at 1.1");
			// A human stays 1.0 with scale 1 and no growth.
			std::uint64_t humanSeed = 3;
			state::Fighter human = data->makeFighter(*gd, gd->byType(kworld::itemTypeByName("CHARACTER")).front()->stringID, "", humanSeed);
			const double humanRadius = data->pathRadius(human.raceSid);
			data->growAnimal(human, kGameDaySeconds * 100.0);
			test::require(human.age == 1.0 && human.bodyScale() == 1.0 && data->pathRadius(human) == humanRadius, "a human's age or scale moved");
		}

		// The save keeps it.
		Simulation sim = Simulation::load(KENSHI_DATA, 91);
		sim.setGameData(gd);
		CombatSettings settings;
		settings.substeps = 2;
		sim.enableCombat(data, settings);
		state::Fighter f = data->makeFighter(*gd, gd->byType(animalType).front()->stringID, "", rng);
		f.age = 0.37;
		const state::Fighter sent = f;
		f.x = -50978.8;
		f.z = 2932.48;
		f.y = 1647.0;
		const std::uint64_t id = sim.spawnFighter(std::move(f)).get<state::Id>()->value;
		std::ostringstream out;
		sim.save(out);
		std::istringstream in(out.str());
		sim.reload(in);
		const state::Fighter* back = sim.combat()->find(id);
		test::require(back != nullptr, "the animal is gone after the reload");
		test::require(back->age == 0.37, "the animal's age was not kept by the save: " + std::to_string(back->age));
		test::require(back->scaleMin == sent.scaleMin && back->scaleMax == sent.scaleMax && back->lifespan == sent.lifespan, "the scale range / lifespan was not kept by the save");
		std::cout << "ksim_animal_age: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_animal_age: FAILED: " << e.what() << "\n";
		return 1;
	}
}
