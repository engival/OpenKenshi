#pragma once

// Assertion classes (test-stall review 5.3.1, INTENT 2026-12-15). Each helper prints its class at the start of the failure
// line, so a red is read from that line alone. docs/RUNBOOK.md "Test labels" says which classes block a merge.
//   invariant(cond, msg)           R1 INVARIANT  a rule of ours that must always hold (crash, determinism, off the mesh, never ends)
//   gameFact(cond, msg, source)    R2 GAMEFACT   a value taken from the game; `source` is the findings/ file that grounds it
//   pin(cond, msg)                 R3 PIN        our own number or output; a red means behaviour changed
//   fixture(cond, msg)             R4 FIXTURE    the set-up is broken (data, bake, premise): exits 77, shown as Skipped, never Failed
// R5 (infra) has no macro: a crash or timeout outside any assertion.
// invariant / gameFact / pin throw test::Failure with the class first; a test's catch prints e.what() unchanged.

#include "test_util.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace test {

inline void invariant(bool condition, const std::string& message)
{
	if (!condition)
		throw Failure("R1 INVARIANT: " + message);
}

inline void gameFact(bool condition, const std::string& message, const char* source)
{
	if (!condition)
		throw Failure("R2 GAMEFACT: " + message + " [" + source + "]");
}

inline void pin(bool condition, const std::string& message)
{
	if (!condition)
		throw Failure("R3 PIN: " + message);
}

// ctest's SKIP_RETURN_CODE 77 must be set on the test (set_tests_properties) for the exit to show as Skipped.
inline void fixture(bool condition, const std::string& message)
{
	if (condition)
		return;
	std::fprintf(stderr, "R4 FIXTURE: %s\n", message.c_str());
	std::fflush(stderr);
	std::exit(77);
}

} // namespace test
