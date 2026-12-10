// Task 379.5: ksim_server's command line and server as a library (ksim/server_main.hpp), without the process around them: --help and
// a usage error give their exit codes through parseServerArgs, and runServer dumps a --no-world snapshot into the log sink.

#include "ksim/net/simlink.hpp"
#include "ksim/server_main.hpp"

#include <atomic>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace ksim;

void require(bool ok, const std::string& what)
{
	if (!ok)
		throw std::runtime_error(what);
}

int parse(std::vector<std::string> words, ServerConfig& config)
{
	std::vector<char*> argv;
	for (std::string& word : words)
		argv.push_back(word.data());
	return parseServerArgs(static_cast<int>(argv.size()), argv.data(), config);
}

} // namespace

int main()
{
	try
	{
		std::ostringstream log;
		ServerConfig help;
		help.log = &log;
		require(parse({"ksim_server", "--help"}, help) == 0, "--help is not exit code 0");
		require(log.str().find("usage: OpenKenshi-server --listen") != std::string::npos, "--help printed no usage text");
		{
			std::ostringstream versionLog;
			ServerConfig version;
			version.log = &versionLog;
			require(parse({"ksim_server", "--version"}, version) == 0, "--version is not exit code 0");
			require(versionLog.str().rfind("OpenKenshi server ", 0) == 0 && versionLog.str().size() > 19 && versionLog.str().back() == '\n', "--version text");
		}
		{
			std::ostringstream wireLog;
			ServerConfig wire;
			wire.log = &wireLog;
			require(parse({"ksim_server", "--wire-version"}, wire) == 0, "--wire-version is not exit code 0");
			require(wireLog.str() == std::to_string(simlink::kProtocol) + "\n", "--wire-version prints kProtocol and a newline");
		}

		ServerConfig bad;
		bad.log = &log;
		require(parse({"ksim_server", "--bogus"}, bad) == 2, "an unknown option is not exit code 2");
		require(parse({"ksim_server"}, bad) == 2, "neither --listen nor --dump-snapshot is not exit code 2");

		{
			// The world seed (kenshi-zj3k): the menu server without --seed rolls one per new game; --seed and scenarios pin it.
			const auto rolls = [&](std::vector<std::string> extra)
			{
				std::vector<std::string> words = {"ksim_server", "--dump-snapshot", "x.txt"};
				words.insert(words.end(), extra.begin(), extra.end());
				ServerConfig probe;
				probe.log = &log;
				require(parse(words, probe) == -1, "a probe command line parses");
				return probe.rollSeed;
			};
			require(rolls({"--scenario", "newgame"}), "--scenario newgame without --seed rolls the seed");
			require(!rolls({"--scenario", "newgame", "--seed", "1"}), "--seed pins it");
			require(!rolls({}) && !rolls({"--scenario", "squad"}), "a scenario run keeps seed 1");
		}

		{
			// kenshi-k16.7.599.2: --load-save and --menu are launch modes of a --listen server and exclude each other and the other game options.
			const auto code = [&](std::vector<std::string> extra)
			{
				std::vector<std::string> words = {"ksim_server", "--listen", "127.0.0.1:0"};
				words.insert(words.end(), extra.begin(), extra.end());
				ServerConfig probe;
				probe.log = &log;
				return parse(words, probe);
			};
			const auto menu = [&](std::vector<std::string> extra)
			{
				std::vector<std::string> words = {"ksim_server", "--listen", "127.0.0.1:0"};
				words.insert(words.end(), extra.begin(), extra.end());
				ServerConfig probe;
				probe.log = &log;
				require(parse(words, probe) == -1, "a menu probe parses");
				return probe.menu;
			};
			require(menu({}) && menu({"--menu"}) && !menu({"--scenario", "duel"}) && !menu({"--scenario-file", "x.kscen"}) && !menu({"--load-save", "a"})
				&& !menu({"--import-save", "x"}) && !menu({"--no-world"}), "no game option is the menu; any game option or --no-world is not");
			require(code({"--load-save", "a"}) == -1 && code({"--menu"}) == -1, "--load-save NAME and --menu parse");
			require(code({"--load-save", "a", "--menu"}) == 2 && code({"--load-save", "a", "--import-save", "x"}) == 2
				&& code({"--menu", "--scenario-file", "x.kscen"}) == 2 && code({"--menu", "--no-world"}) == 2, "the launch modes exclude each other");
		}

		const std::string dump = "ksim_server_lib.txt";
		ServerConfig config;
		std::ostringstream out;
		std::ostringstream err;
		config.log = &err;
		config.out = &out;
		require(parse({"ksim_server", "--scenario", "duel", "--no-world", "--dump-snapshot", dump, "--dump-ticks", "2"}, config) == -1,
			"a good command line did not say run");
		std::uint64_t lastTick = 0;
		config.onTick = [&](std::uint64_t tick) { lastTick = tick; };
		std::atomic<bool> stop{false};
		require(runServer(config, stop) == 0, "runServer failed: " + err.str());
		require(err.str().find("dumped 2 ticks") != std::string::npos, "the log sink missed the dump line: " + err.str());
		require(lastTick != 0, "onTick was never called");
		std::ifstream in(dump);
		std::string first;
		require(static_cast<bool>(std::getline(in, first)) && first.rfind("# ksim_server --dump-snapshot", 0) == 0, "the snapshot file is empty");
		std::remove(dump.c_str());
		std::cout << "ksim_server_lib: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_server_lib: FAILED: " << e.what() << "\n";
		return 1;
	}
}
