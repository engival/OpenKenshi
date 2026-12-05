#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

// The published world nav bake, fetched by the combined OpenKenshi binary (kenshi-uqidk under kenshi-379.40.4). Pure: no UI, no sim.
// The release (github engival/OpenKenshi-navmesh, tag navmesh) holds navmesh-manifest.txt ("key value" lines: tree, recipe, datahash, files,
// bytes, source, "asset <name> <size> <sha256>") and navmesh-<tree>.zip, one plain zip holding the directory <tree>/ with its zone_*.knav files.
// Install = fetch the zip to <root>/<name>.part (resumable, HTTP Range) -> sha256 against the manifest -> stream-unzip into <root>/<tree>.tmp/
// -> rename to <root>/<tree>/. A half-finished tree never sits under the real name; the zip goes once the tree is in.
// libcurl (TLS: schannel on Windows), miniz and sha-256 (client/third_party) are the only dependencies.
namespace navfetch
{
	struct Manifest
	{
		std::string tree, recipe, datahash, source;
		int64_t files = 0, bytes = 0;	// zone files in the tree, their total size unpacked
		std::string assetName, assetSha256;
		int64_t assetSize = 0;	// the zip
	};
	// "key value" lines. False with err when tree or the asset line is missing.
	bool parseManifest(const std::string& text, Manifest& out, std::string& err);

	// The default release folder; the host's config key replaces it (a local server in a test).
	extern const char* const kDefaultBase;

	// Blocking: GET base + "navmesh-manifest.txt", parsed. err in the player's words.
	bool fetchManifest(const std::string& base, Manifest& out, std::string& err, int timeoutSeconds = 20);

	// Free bytes on the disk that holds path (or its nearest existing parent); -1 unknown.
	int64_t freeBytes(const std::string& path);
	// What an install of m under root still needs on disk: the zip not yet fetched (a .part counts) plus the unpacked tree.
	int64_t installNeeds(const Manifest& m, const std::string& root);
	// Lower-case hex sha256 of a file, streamed; onBytes(done) may return false to stop (err "cancelled").
	bool sha256File(const std::string& path, std::string& hex, std::string& err, const std::function<bool(int64_t)>& onBytes = {});
	// Unpack zip into dir: entries must sit under the zip's single top directory `top`/ (stripped), never outside dir. onBytes(done, total) false: stop.
	bool unzipTree(const std::string& zip, const std::string& top, const std::string& dir, std::string& err, const std::function<bool(int64_t, int64_t)>& onBytes = {});

	struct Progress
	{
		enum class Phase { kIdle, kDownloading, kVerifying, kUnpacking, kDone, kFailed, kCancelled };
		Phase phase = Phase::kIdle;
		int64_t done = 0, total = 0;	// bytes in the current phase
		double rate = -1, eta = -1;	// per second, seconds left; < 0 unknown
		std::string error;	// kFailed: why, in the player's words
	};

	// One install on its own thread. Destroying it cancels and joins.
	class Install
	{
	public:
		Install(Manifest m, std::string base, std::string root);
		~Install();
		Install(const Install&) = delete;
		Install& operator=(const Install&) = delete;
		void start();
		void cancel();	// keeps the .part (the next try resumes); removes a half-unpacked .tmp
		Progress progress() const;
		bool finished() const;
	private:
		void run();
		bool download(std::string& err);
		void set(Progress::Phase ph, int64_t done, int64_t total, std::string error = {});
		void tick(int64_t done, int64_t total);
		Manifest m_;
		std::string base_, root_;
		mutable std::mutex mu_;
		Progress p_;
		int64_t t0Done_ = 0;	// bytes at the start of the phase (a resumed download's offset)
		double t0Time_ = 0;
		std::atomic<bool> cancel_{ false };
		std::thread th_;
	};
}
