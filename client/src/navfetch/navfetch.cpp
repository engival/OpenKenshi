#include "navfetch/navfetch.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <vector>

#ifdef _WIN32
#include <io.h>
#include <stdio.h>
#endif

#include <curl/curl.h>

extern "C"
{
#include "miniz/miniz.h"
#include "sha256/sha-256.h"
}

namespace fs = std::filesystem;

namespace navfetch
{
	const char* const kDefaultBase = "https://github.com/engival/OpenKenshi-navmesh/releases/download/navmesh/";

	namespace
	{
		double nowSeconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

		// Every path here crosses the API as UTF-8 text. A narrow path on Windows is read in the ANSI code page, so a profile folder with
		// non-ASCII letters (C:\Users\Jos\u00e9) fails: build paths from UTF-8 (char8_t) and open files by the wide path.
		fs::path pathOf(const std::string& s) { return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size())); }
		std::string utf8Of(const fs::path& p) { const std::u8string u = p.u8string(); return std::string(reinterpret_cast<const char*>(u.data()), u.size()); }
		FILE* openFile(const fs::path& p, const char* mode)
		{
#ifdef _WIN32
			std::wstring wm;
			for (const char* c = mode; *c; ++c) { wm += (wchar_t)*c; }
			return _wfopen(p.c_str(), wm.c_str());
#else
			return fopen(p.c_str(), mode);
#endif
		}

		std::string withSlash(std::string s) { if (!s.empty() && s.back() != '/') { s += '/'; } return s; }

		struct CurlInit { CurlInit() { curl_global_init(CURL_GLOBAL_DEFAULT); } ~CurlInit() { curl_global_cleanup(); } };
		void curlOnce() { static CurlInit init; (void)init; }

		std::string curlWords(CURLcode rc, long http, const char* what)
		{
			char buf[160];
			if (rc == CURLE_COULDNT_RESOLVE_HOST || rc == CURLE_COULDNT_CONNECT || rc == CURLE_OPERATION_TIMEDOUT) { return std::string("no connection (") + curl_easy_strerror(rc) + ")"; }
			if (rc == CURLE_HTTP_RETURNED_ERROR || http >= 400) { snprintf(buf, sizeof buf, "%s: the server answered %ld", what, http); return buf; }
			return std::string(what) + ": " + curl_easy_strerror(rc);
		}

		size_t toString(char* p, size_t sz, size_t n, void* user) { static_cast<std::string*>(user)->append(p, sz * n); return sz * n; }

		struct FileSink
		{
			FILE* f = nullptr;
			bool wrote = false;
			std::function<bool(int64_t, int64_t)> prog;
			int64_t offset = 0;
			bool ranged = false;	// the server honoured the Range (206)
			CURL* c = nullptr;
		};
		size_t toFile(char* p, size_t sz, size_t n, void* user)
		{
			FileSink& s = *static_cast<FileSink*>(user);
			if (!s.wrote)
			{
				s.wrote = true;
				long code = 0;
				curl_easy_getinfo(s.c, CURLINFO_RESPONSE_CODE, &code);
				if (s.offset > 0 && code != 206) { return 0; }	// asked to resume, answered with the whole file: the caller restarts from byte 0
			}
			return fwrite(p, sz, n, s.f);
		}
		int xfer(void* user, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t)
		{
			FileSink& s = *static_cast<FileSink*>(user);
			return s.prog && !s.prog(s.offset + dlnow, s.offset + dltotal) ? 1 : 0;
		}

		std::string lower(std::string s) { for (char& c : s) { if (c >= 'A' && c <= 'Z') { c = char(c - 'A' + 'a'); } } return s; }
	}

	bool parseManifest(const std::string& text, Manifest& out, std::string& err)
	{
		Manifest m;
		std::istringstream in(text);
		for (std::string line; std::getline(in, line);)
		{
			while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) { line.pop_back(); }
			std::istringstream w(line);
			std::string key;
			if (!(w >> key)) { continue; }
			if (key == "tree") { w >> m.tree; }
			else if (key == "recipe") { w >> m.recipe; }
			else if (key == "datahash") { w >> m.datahash; }
			else if (key == "source") { w >> m.source; }
			else if (key == "files") { w >> m.files; }
			else if (key == "bytes") { w >> m.bytes; }
			else if (key == "asset") { std::string hash; w >> m.assetName >> m.assetSize >> hash; m.assetSha256 = lower(hash); }
		}
		if (m.tree.empty()) { err = "the manifest names no tree"; return false; }
		if (m.assetName.empty() || m.assetSize <= 0 || m.assetSha256.size() != 64) { err = "the manifest has no usable asset line"; return false; }
		// The names go into file paths: only plain names (the tree is "w<recipe>_<hash>", the asset navmesh-<tree>.zip).
		for (const std::string* s : { &m.tree, &m.assetName })
		{
			if (s->find_first_of("/\\:") != std::string::npos || *s == "." || *s == ".." || s->find("..") != std::string::npos) { err = "the manifest names an unsafe path"; return false; }
		}
		out = m;
		return true;
	}

	bool fetchManifest(const std::string& base, Manifest& out, std::string& err, int timeoutSeconds)
	{
		curlOnce();
		CURL* c = curl_easy_init();
		if (!c) { err = "cannot start the download library"; return false; }
		std::string body;
		curl_easy_setopt(c, CURLOPT_URL, (withSlash(base) + "navmesh-manifest.txt").c_str());
		curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
		curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
		curl_easy_setopt(c, CURLOPT_TIMEOUT, (long)timeoutSeconds);
		curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
		curl_easy_setopt(c, CURLOPT_USERAGENT, "OpenKenshi");
		curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, toString);
		curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
		const CURLcode rc = curl_easy_perform(c);
		long http = 0;
		curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
		curl_easy_cleanup(c);
		if (rc != CURLE_OK) { err = curlWords(rc, http, "the published bake's manifest"); return false; }
		if (body.size() > (1 << 20)) { err = "the manifest is not a manifest"; return false; }
		return parseManifest(body, out, err);
	}

	int64_t freeBytes(const std::string& path)
	{
		std::error_code ec;
		fs::path p = fs::absolute(pathOf(path), ec);
		while (!p.empty() && !fs::exists(p, ec)) { const fs::path up = p.parent_path(); if (up == p) { break; } p = up; }
		const fs::space_info si = fs::space(p, ec);
		return ec ? -1 : (int64_t)si.available;
	}

	int64_t installNeeds(const Manifest& m, const std::string& root)
	{
		std::error_code ec;
		const uintmax_t part = fs::file_size(pathOf(root) / pathOf(m.assetName + ".part"), ec);
		const int64_t have = ec ? 0 : (int64_t)part;
		const int64_t zipLeft = m.assetSize > have ? m.assetSize - have : 0;
		return zipLeft + m.bytes;
	}

	bool sha256File(const std::string& path, std::string& hex, std::string& err, const std::function<bool(int64_t)>& onBytes)
	{
		FILE* f = openFile(pathOf(path), "rb");
		if (!f) { err = "cannot read " + path; return false; }
		uint8_t hash[SIZE_OF_SHA_256_HASH];
		Sha_256 st;
		sha_256_init(&st, hash);
		std::vector<char> buf(1 << 20);
		int64_t done = 0;
		for (size_t n; (n = fread(buf.data(), 1, buf.size(), f)) > 0;)
		{
			sha_256_write(&st, buf.data(), n);
			done += (int64_t)n;
			if (onBytes && !onBytes(done)) { fclose(f); err = "cancelled"; return false; }
		}
		const bool bad = ferror(f) != 0;
		fclose(f);
		if (bad) { err = "cannot read " + path; return false; }
		sha_256_close(&st);
		static const char* d = "0123456789abcdef";
		hex.clear();
		for (uint8_t b : hash) { hex += d[b >> 4]; hex += d[b & 15]; }
		return true;
	}

	namespace
	{
		struct OutFile { FILE* f; bool bad; int64_t* done; int64_t total; const std::function<bool(int64_t, int64_t)>* prog; bool stop; };
		size_t writeEntry(void* user, mz_uint64, const void* p, size_t n)
		{
			OutFile& o = *static_cast<OutFile*>(user);
			if (fwrite(p, 1, n, o.f) != n) { o.bad = true; return 0; }
			*o.done += (int64_t)n;
			if (o.prog && *o.prog && !(*o.prog)(*o.done, o.total)) { o.stop = true; return 0; }
			return n;
		}
		// A zip name that stays inside the folder: no drive, no leading slash, no backslash, no ".." part.
		bool plainName(const std::string& n)
		{
			if (n.empty() || n[0] == '/' || n.find('\\') != std::string::npos || n.find(':') != std::string::npos) { return false; }
			size_t at = 0;
			while (at <= n.size())
			{
				size_t e = n.find('/', at);
				if (e == std::string::npos) { e = n.size(); }
				if (n.compare(at, e - at, "..") == 0) { return false; }
				at = e + 1;
			}
			return true;
		}
	}

	bool unzipTree(const std::string& zip, const std::string& top, const std::string& dir, std::string& err, const std::function<bool(int64_t, int64_t)>& onBytes)
	{
		mz_zip_archive za;
		memset(&za, 0, sizeof za);
		FILE* zf = openFile(pathOf(zip), "rb");
		if (!zf) { err = "the archive does not open: cannot read " + zip; return false; }
		struct FileCloser { FILE* f; ~FileCloser() { fclose(f); } } fileCloser{ zf };
		if (!mz_zip_reader_init_cfile(&za, zf, 0, 0)) { err = std::string("the archive does not open: ") + mz_zip_get_error_string(mz_zip_get_last_error(&za)); return false; }
		struct Closer { mz_zip_archive* z; ~Closer() { mz_zip_reader_end(z); } } closer{ &za };
		const mz_uint count = mz_zip_reader_get_num_files(&za);
		const std::string prefix = top + "/";
		int64_t total = 0;
		for (mz_uint i = 0; i < count; ++i)
		{
			mz_zip_archive_file_stat st;
			if (!mz_zip_reader_file_stat(&za, i, &st)) { err = "the archive is damaged"; return false; }
			if (!st.m_is_directory) { total += (int64_t)st.m_uncomp_size; }
		}
		std::error_code ec;
		fs::create_directories(pathOf(dir), ec);
		if (ec) { err = "cannot create " + dir + ": " + ec.message(); return false; }
		int64_t done = 0;
		for (mz_uint i = 0; i < count; ++i)
		{
			mz_zip_archive_file_stat st;
			mz_zip_reader_file_stat(&za, i, &st);
			if (st.m_is_directory) { continue; }
			const std::string name = st.m_filename;
			if (!plainName(name) || name.compare(0, prefix.size(), prefix) != 0) { err = "the archive holds a file outside " + top + "/: " + name; return false; }
			const fs::path out = pathOf(dir) / pathOf(name.substr(prefix.size()));
			fs::create_directories(out.parent_path(), ec);
			OutFile o{ openFile(out, "wb"), false, &done, total, &onBytes, false };
			if (!o.f) { err = "cannot write " + utf8Of(out); return false; }
			const mz_bool ok = mz_zip_reader_extract_to_callback(&za, i, writeEntry, &o, 0);
			const bool closeBad = fclose(o.f) != 0;
			if (o.stop) { err = "cancelled"; return false; }
			if (!ok || o.bad || closeBad)
			{
				err = o.bad || closeBad ? "cannot write " + utf8Of(out) + " (disk full?)" : "the archive is damaged at " + name;
				return false;
			}
		}
		return true;
	}

	Install::Install(Manifest m, std::string base, std::string root) : m_(std::move(m)), base_(withSlash(std::move(base))), root_(std::move(root)) {}
	Install::~Install() { cancel(); if (th_.joinable()) { th_.join(); } }
	void Install::start() { th_ = std::thread(&Install::run, this); }
	void Install::cancel() { cancel_ = true; }
	Progress Install::progress() const { std::lock_guard<std::mutex> lk(mu_); return p_; }
	bool Install::finished() const
	{
		std::lock_guard<std::mutex> lk(mu_);
		return p_.phase == Progress::Phase::kDone || p_.phase == Progress::Phase::kFailed || p_.phase == Progress::Phase::kCancelled;
	}

	void Install::set(Progress::Phase ph, int64_t done, int64_t total, std::string error)
	{
		std::lock_guard<std::mutex> lk(mu_);
		if (p_.phase != ph) { t0Done_ = done; t0Time_ = nowSeconds(); }
		p_.phase = ph;
		p_.done = done;
		p_.total = total;
		p_.error = std::move(error);
		p_.rate = p_.eta = -1;
	}

	// Rate and time left from the bytes since the phase began (a resumed download's offset left out), once a second has passed.
	void Install::tick(int64_t done, int64_t total)
	{
		std::lock_guard<std::mutex> lk(mu_);
		p_.done = done;
		p_.total = total;
		const double dt = nowSeconds() - t0Time_;
		if (dt >= 1.0 && done > t0Done_)
		{
			p_.rate = double(done - t0Done_) / dt;
			p_.eta = total > done ? double(total - done) / p_.rate : 0;
		}
	}

	bool Install::download(std::string& err)
	{
		const fs::path part = pathOf(root_) / pathOf(m_.assetName + ".part");
		std::error_code ec;
		for (int attempt = 0; attempt < 2; ++attempt)
		{
			int64_t have = 0;
			const uintmax_t sz = fs::file_size(part, ec);
			if (!ec) { have = (int64_t)sz; }
			if (have > m_.assetSize) { fs::remove(part, ec); have = 0; }
			if (have == m_.assetSize) { return true; }	// the whole file is here: verify decides
			curlOnce();
			CURL* c = curl_easy_init();
			if (!c) { err = "cannot start the download library"; return false; }
			FileSink sink;
			sink.f = openFile(part, have > 0 ? "ab" : "wb");
			if (!sink.f) { curl_easy_cleanup(c); err = "cannot write " + utf8Of(part); return false; }
			sink.c = c;
			sink.offset = have;
			set(Progress::Phase::kDownloading, have, m_.assetSize);
			sink.prog = [this](int64_t d, int64_t t) { if (cancel_) { return false; } tick(d, t > 0 ? t : m_.assetSize); return true; };
			curl_easy_setopt(c, CURLOPT_URL, (base_ + m_.assetName).c_str());
			curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
			curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
			curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
			curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);	// under 1 KB/s for 30 s: stalled, fail (the .part resumes)
			curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
			curl_easy_setopt(c, CURLOPT_USERAGENT, "OpenKenshi");
			curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, toFile);
			curl_easy_setopt(c, CURLOPT_WRITEDATA, &sink);
			curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
			curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, xfer);
			curl_easy_setopt(c, CURLOPT_XFERINFODATA, &sink);
			if (have > 0) { curl_easy_setopt(c, CURLOPT_RESUME_FROM_LARGE, (curl_off_t)have); }
			const CURLcode rc = curl_easy_perform(c);
			long http = 0;
			curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
			curl_easy_cleanup(c);
			fclose(sink.f);
			if (rc == CURLE_OK) { return true; }
			if (cancel_) { err = "cancelled"; return false; }
			// The server ignored the Range (answered 200, or 416 for a part it did not like): drop the part and fetch from byte 0 once.
			if (have > 0 && attempt == 0 && (rc == CURLE_WRITE_ERROR || rc == CURLE_RANGE_ERROR || http == 416 || http == 200)) { fs::remove(part, ec); continue; }
			err = curlWords(rc, http, "the download");
			return false;
		}
		return false;
	}

	void Install::run()
	{
		using Ph = Progress::Phase;
		std::error_code ec;
		const fs::path root = pathOf(root_);
		const fs::path part = root / pathOf(m_.assetName + ".part");
		const fs::path tmp = root / pathOf(m_.tree + ".tmp");
		const fs::path real = root / pathOf(m_.tree);
		const auto fail = [this](const std::string& why) { set(cancel_ ? Ph::kCancelled : Ph::kFailed, 0, 0, cancel_ ? std::string() : why); };
		fs::create_directories(root, ec);
		if (ec) { fail("cannot create " + root_ + ": " + ec.message()); return; }
		std::string err;
		if (!download(err)) { fail(err); return; }
		// Verify the zip against the manifest; a wrong one goes (it cannot resume into the right one).
		set(Ph::kVerifying, 0, m_.assetSize);
		const uintmax_t got = fs::file_size(part, ec);
		if (ec || (int64_t)got != m_.assetSize) { fs::remove(part, ec); fail("the download is the wrong size; try again"); return; }
		std::string hex;
		if (!sha256File(utf8Of(part), hex, err, [this](int64_t d) { if (cancel_) { return false; } tick(d, m_.assetSize); return true; })) { fail(err); return; }
		if (hex != m_.assetSha256) { fs::remove(part, ec); fail("the download does not match the published checksum; try again"); return; }
		// Unpack beside the real name, then rename: the tree is whole or absent.
		set(Ph::kUnpacking, 0, m_.bytes);
		fs::remove_all(tmp, ec);
		if (!unzipTree(utf8Of(part), m_.tree, utf8Of(tmp), err, [this](int64_t d, int64_t t) { if (cancel_) { return false; } tick(d, t); return true; }))
		{
			fs::remove_all(tmp, ec);
			fail(err);
			return;
		}
		int64_t files = 0;
		for (const fs::directory_entry& e : fs::directory_iterator(tmp, ec)) { if (e.is_regular_file(ec)) { ++files; } }
		if (m_.files > 0 && files != m_.files)
		{
			fs::remove_all(tmp, ec);
			fail("the archive holds " + std::to_string(files) + " files, the manifest says " + std::to_string(m_.files));
			return;
		}
		if (fs::exists(real, ec))
		{
			// A partial tree by the real name (a hand unzip that stopped, or earlier bakes): the whole one replaces it.
			const fs::path old = root / pathOf(m_.tree + ".old");
			fs::remove_all(old, ec);
			fs::rename(real, old, ec);
			if (ec) { fs::remove_all(tmp, ec); fail("cannot replace " + utf8Of(real) + ": " + ec.message()); return; }
			fs::remove_all(old, ec);
		}
		fs::rename(tmp, real, ec);
		if (ec) { fs::remove_all(tmp, ec); fail("cannot move the tree into place: " + ec.message()); return; }
		fs::remove(part, ec);
		set(Ph::kDone, m_.bytes, m_.bytes);
	}
}
