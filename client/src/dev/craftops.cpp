// The crafting-bench script ops (kenshi-k16.2.604.1): `dump crafting` and `craft queue|unqueue|move|repeat|put|take ...`. They read the decoder's CRAFTING 71 set
// and send orders 100-103 and 63 at a bench (SIMLINK.md "CRAFTING (type 71)"). Built only with KCLIENT_DEV_TOOLS.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "bridge/simview.hpp"
#include "dev/debughost.hpp"
#include "dev/devhooks.hpp"

namespace dev
{
namespace
{

std::string unspace(std::string s)	// %20 is a space in a script word
{
	for (size_t p; (p = s.find("%20")) != std::string::npos;) { s.replace(p, 3, " "); }
	return s;
}

// A uid argument: a number, or `front` / `last` / `first` for the queue's current entry (a script cannot read the uid the sim picked).
bool entry_uid(const simlink::SimLinkDecoder::CraftBench& b, const std::string& w, uint32_t& uid)
{
	if (w == "front" || w == "first") { if (b.queue.empty()) { return false; } uid = b.queue.front().uid; return true; }
	if (w == "last") { if (b.queue.empty()) { return false; } uid = b.queue.back().uid; return true; }
	char* end = nullptr;
	uid = (uint32_t)std::strtoul(w.c_str(), &end, 10);
	return end && !*end && !w.empty();
}

}	// namespace

bool craftOp(const Context& cx, const std::string& op, const std::vector<std::string>& a)
{
	SimView& sim = cx.sim;
	const auto& dec = sim.decoder();
	if (op == "dump" && a.size() == 1 && a[0] == "crafting")	// dump crafting: per bench, every CRAFTING field; progress extrapolated / as sent (stdout)
	{
		std::vector<uint64_t> ids;
		for (const auto& [id, b] : dec.crafting) { ids.push_back(id); }
		std::sort(ids.begin(), ids.end());
		printf("crafting: %zu benches, frame tick %llu, render tick %.2f, serial %u\n", ids.size(), (unsigned long long)dec.craftingTick, sim.tick(), dec.craftingSerial);
		for (uint64_t id : ids)
		{
			const auto& b = dec.crafting.at(id);
			printf("bench %llu prodState %u repeat %u operator %llu skill %.2f rate %.5f version %u craftVersion %u flags %u frameTick %llu\n", (unsigned long long)b.building,
				(unsigned)b.prodState, (unsigned)b.repeat, (unsigned long long)b.op, (double)b.skill, (double)b.rate, b.version, b.craftVersion, (unsigned)b.flags, (unsigned long long)b.tick);
			for (const auto& in : b.inputs) { printf("  input '%s' held %u partial %.4f unitsPerProduct %.4f\n", dec.str(in.item).c_str(), (unsigned)in.held, (double)in.partial, (double)in.unitsPerProduct); }
			printf("  output '%s' x%u\n", b.outItem ? dec.str(b.outItem).c_str() : "", (unsigned)b.outCount);
			printf("  queue %zu\n", b.queue.size());
			for (const auto& e : b.queue)
			{
				printf("    uid %u recipe '%s' grade '%s' progress %.4f / sent %.4f hours %.3f front %d\n", e.uid, dec.str(e.recipe).c_str(), e.grade ? dec.str(e.grade).c_str() : "",
					sim.craftProgress(e, b), (double)e.progress, (double)e.hours, e.front() ? 1 : 0);
			}
			printf("  craftable %zu\n", b.craftable.size());
			for (const auto& p : b.craftable) { printf("    '%s' grade '%s'\n", dec.str(p.recipe).c_str(), p.grade ? dec.str(p.grade).c_str() : ""); }
		}
		return true;
	}
	if (op != "craft" || a.size() < 2) { return false; }
	// craft queue B RECIPE [GRADE|- [COUNT]] | craft unqueue B UID | craft move B UID INDEX|last | craft repeat B 0|1 | craft put|take CHAR B ITEM [COUNT]; B is `@building:SID@`
	// (or a number); UID may be front / last; RECIPE / ITEM / GRADE take %20 for a space. Each prints "craft: ... sent|not sent"; the sim's answer is the event line.
	const std::string& verb = a[0];
	if (verb == "put" || verb == "take")
	{
		if (a.size() < 4) { cx.scriptError(cx.frames, "craft"); return true; }
		const uint64_t ch = std::strtoull(a[1].c_str(), nullptr, 10), bench = std::strtoull(a[2].c_str(), nullptr, 10);
		const int count = a.size() > 4 ? std::atoi(a[4].c_str()) : 1;
		const bool sent = sim.transferNamed(ch, bench, unspace(a[3]), (uint16_t)std::max(0, std::min(count, 65535)), verb == "take");
		printf("craft: %s %s x%d at %llu by %llu: %s\n", verb.c_str(), unspace(a[3]).c_str(), count, (unsigned long long)bench, (unsigned long long)ch, sent ? "sent" : "not sent");
		return true;
	}
	const uint64_t bench = std::strtoull(a[1].c_str(), nullptr, 10);
	const auto it = dec.crafting.find(bench);	// may be absent: the refusals want an id that is not a bench too
	bool sent = false;
	if (verb == "queue" && a.size() >= 3)
	{
		const std::string grade = a.size() > 3 && a[3] != "-" ? unspace(a[3]) : "";
		const int count = a.size() > 4 ? std::atoi(a[4].c_str()) : 1;
		sent = sim.craftQueue(bench, unspace(a[2]), grade, (uint16_t)std::max(0, std::min(count, 65535)));
		printf("craft: queue '%s' grade '%s' x%d at %llu: %s\n", unspace(a[2]).c_str(), grade.c_str(), count, (unsigned long long)bench, sent ? "sent" : "not sent");
	}
	else if ((verb == "unqueue" || verb == "move") && a.size() >= (verb == "move" ? 4u : 3u))
	{
		uint32_t uid = 0;
		if (!entry_uid(it != dec.crafting.end() ? it->second : simlink::SimLinkDecoder::CraftBench{}, a[2], uid)) { printf("craft: %s: no uid '%s' (empty queue or bad word)\n", verb.c_str(), a[2].c_str()); cx.scriptError(cx.frames, "craft"); return true; }
		if (verb == "unqueue") { sent = sim.craftUnqueue(bench, uid); }
		else { const int idx = a[3] == "last" ? 0xFFFF : std::atoi(a[3].c_str()); sent = sim.craftMove(bench, uid, (uint16_t)idx); }
		printf("craft: %s uid %u%s%s at %llu: %s\n", verb.c_str(), uid, verb == "move" ? " to " : "", verb == "move" ? a[3].c_str() : "", (unsigned long long)bench, sent ? "sent" : "not sent");
	}
	else if (verb == "repeat" && a.size() >= 3)
	{
		sent = sim.craftRepeat(bench, std::atoi(a[2].c_str()) != 0);
		printf("craft: repeat %s at %llu: %s\n", a[2].c_str(), (unsigned long long)bench, sent ? "sent" : "not sent");
	}
	else { cx.scriptError(cx.frames, "craft"); }
	return true;
}

}	// namespace dev
