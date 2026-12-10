#include "ksim/net/simlink_status.hpp"

#include "kutil/platform/socket.hpp"

#include <algorithm>
#include <cstring>

namespace ksim::simlink {

namespace {
constexpr std::size_t kMaxText = 2048;
constexpr std::size_t kMaxClientFrameBytes = 4096;
constexpr int kHelloTimeoutMs = 10000;
constexpr auto kProgressInterval = std::chrono::milliseconds(250); // at most 4 progress frames per second

std::string cut(const std::string& text) { return text.size() > kMaxText ? text.substr(0, kMaxText) : text; }
} // namespace

std::uint8_t statusState(ServerProgress::Phase phase)
{
	switch (phase)
	{
	case ServerProgress::Phase::Starting: return kStatusStarting;
	case ServerProgress::Phase::LoadingData: return kStatusLoadingData;
	case ServerProgress::Phase::Menu: return kStatusMenu;
	case ServerProgress::Phase::LoadingNavmesh:
	case ServerProgress::Phase::StartingGame: return kStatusLoadingGame;
	case ServerProgress::Phase::Ready: return kStatusReady;
	case ServerProgress::Phase::Failed: return kStatusFailed;
	}
	return kStatusStarting;
}

void encodeServerStatus(RecordWriter& out, const ServerProgress::Snapshot& s)
{
	const bool failed = s.phase == ServerProgress::Phase::Failed;
	const bool loading = statusState(s.phase) == kStatusLoadingGame;
	out.begin(kServerStatus);
	out.u32("serial", s.serial);
	out.u8("state", statusState(s.phase));
	out.u8("step", s.step);
	out.u8("flags", static_cast<std::uint8_t>((s.abortAllowed && loading ? kStatusAbortAllowed : 0) | (s.estimateSeconds >= 0 ? kStatusEstimateKnown : 0)
		| (s.etaSeconds >= 0 ? kStatusEtaKnown : 0)));
	out.u64("done", s.done);
	out.u64("total", s.total);
	out.f32("estimateSeconds", s.estimateSeconds >= 0 ? static_cast<float>(s.estimateSeconds) : -1.0f);
	out.f32("etaSeconds", s.etaSeconds >= 0 ? static_cast<float>(s.etaSeconds) : -1.0f);
	out.f32("elapsedSeconds", static_cast<float>(std::max(0.0, s.elapsedSeconds)));
	out.str("stage", cut(s.stage));
	out.str("cachePath", cut(s.cachePath));
	out.u8("reasonKind", failed ? s.reasonKind : 0);
	out.str("reason", failed ? cut(s.reason) : std::string());
	out.u64("dataHash", s.dataHash);
	out.end();
}

bool decodeServerStatus(const std::uint8_t* payload, std::size_t size, ServerStatus& out)
{
	Reader r{payload, size};
	out.serial = r.u32();
	out.state = r.u8();
	out.step = r.u8();
	out.flags = r.u8();
	out.done = r.u64();
	out.total = r.u64();
	out.estimateSeconds = r.f32();
	out.etaSeconds = r.f32();
	out.elapsedSeconds = r.f32();
	out.stage = r.str();
	out.cachePath = r.str();
	out.reasonKind = r.u8();
	out.reason = r.str();
	out.dataHash = r.u64();
	return !r.bad && r.at == size;
}

std::vector<ServerProgress::Snapshot> StatusPacer::due(const ServerProgress::Snapshot& now, Clock::time_point at, bool force)
{
	std::vector<ServerProgress::Snapshot> out;
	if (sentAny_ && now.serial == last_.serial)
		return out;
	const bool major = !sentAny_ || force || now.phase != last_.phase || now.step != last_.step || now.abortAllowed != last_.abortAllowed
		|| now.reasonKind != last_.reasonKind || now.dataHash != last_.dataHash || (now.estimateSeconds >= 0) != (last_.estimateSeconds >= 0);
	if (!major && at - lastAt_ < kProgressInterval)
		return out;
	sentAny_ = true;
	last_ = now;
	lastAt_ = at;
	out.push_back(now);
	if (menuAfterFailure_ && now.phase == ServerProgress::Phase::Failed)
	{
		ServerProgress::Snapshot menu;
		menu.phase = ServerProgress::Phase::Menu;
		menu.stage = "waiting for a game start";
		menu.serial = now.serial + 1;
		menu.dataHash = now.dataHash;
		last_ = menu;
		out.push_back(std::move(menu));
	}
	return out;
}

// ---- the early-socket responder ----

namespace {
struct EarlyClient
{
	kutil::net::Socket fd = kutil::net::kNoSocket;
	std::vector<std::uint8_t> in, out;
	std::size_t outSent = 0;
	bool gotHello = false;
	bool closing = false; // flush, then close
	StatusPacer pacer{false};
	std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
};

void queueStatus(EarlyClient& c, const ServerProgress::Snapshot& s)
{
	BinaryWriter writer(c.out);
	encodeServerStatus(writer, s);
}
} // namespace

StatusResponder::StatusResponder(kutil::net::Socket listener, std::shared_ptr<ServerProgress> progress, std::string name)
	: listener_(listener), progress_(std::move(progress)), name_(std::move(name))
{
	thread_ = std::thread([this] { run(); });
}

StatusResponder::~StatusResponder() { finish(); }

void StatusResponder::finish()
{
	stop_ = true;
	if (thread_.joinable())
		thread_.join();
}

void StatusResponder::run()
{
	std::vector<EarlyClient> clients;
	const auto flush = [](EarlyClient& c) -> bool
	{
		while (c.outSent < c.out.size())
		{
			std::size_t n = 0;
			std::string err;
			const kutil::net::Io io = kutil::net::tcpSend(c.fd, c.out.data() + c.outSent, c.out.size() - c.outSent, n, err);
			if (io == kutil::net::Io::Ok) { c.outSent += n; continue; }
			if (io == kutil::net::Io::WouldBlock) return true;
			return false;
		}
		c.out.clear();
		c.outSent = 0;
		return true;
	};
	const auto refuse = [](EarlyClient& c, const std::string& text)
	{
		BinaryWriter writer(c.out);
		writer.begin(kError);
		writer.str("text", text);
		writer.end();
		c.closing = true;
	};
	const auto onFrame = [&](EarlyClient& c, std::uint16_t type, const std::uint8_t* payload, std::size_t size)
	{
		if (type == kError) { c.closing = true; return; }
		if (!c.gotHello)
		{
			if (type != kHello) { refuse(c, "expected HELLO as the first frame, got type " + std::to_string(type)); return; }
			Reader r{payload, size};
			const std::uint32_t magic = r.u32();
			const std::uint16_t protocol = r.u16();
			const std::uint8_t role = r.u8();
			r.u64(); // dataHash: not checked here; the client checks the server's from the first SERVER_STATUS that carries one
			r.str();
			if (r.bad || r.at != size || magic != kMagic || role != 0) { refuse(c, "malformed HELLO"); return; }
			if (protocol != kProtocol) { refuse(c, "protocol mismatch: server " + std::to_string(kProtocol) + ", client " + std::to_string(protocol)); return; }
			c.gotHello = true;
			return;
		}
		if (type == kStartAbort)
		{
			Reader r{payload, size};
			r.u32();
			if (r.bad || r.at != size) { refuse(c, "malformed START_ABORT"); return; }
			const ServerProgress::Snapshot now = progress_->get();
			if (now.abortAllowed && statusState(now.phase) == kStatusLoadingGame)
				progress_->requestAbort();
			return;
		}
		// PING and every other kind: nothing to answer while the world loads (orders wait for the full server).
	};
	const auto tcpDrop = [](EarlyClient& c) { kutil::net::tcpClose(c.fd); c.fd = kutil::net::kNoSocket; };

	bool finalPass = false;
	const auto deadline = [&] { return std::chrono::steady_clock::now(); };
	auto finalUntil = deadline();
	for (;;)
	{
		if (stop_ && !finalPass)
		{
			// The last status goes to every client, then they close; the full server takes the socket after this thread has ended.
			finalPass = true;
			finalUntil = deadline() + std::chrono::milliseconds(500);
			const ServerProgress::Snapshot last = progress_->get();
			for (EarlyClient& c : clients)
			{
				for (const ServerProgress::Snapshot& s : c.pacer.due(last, deadline(), true))
					queueStatus(c, s);
				c.closing = true;
			}
		}
		if (finalPass && (clients.empty() || deadline() >= finalUntil))
			break;
		std::vector<kutil::net::PollEntry> fds;
		fds.push_back({listener_, !finalPass, false, false, false});
		for (EarlyClient& c : clients)
			fds.push_back({c.fd, true, c.outSent < c.out.size(), false, false});
		std::string pollError;
		kutil::net::pollSockets(fds.data(), static_cast<int>(fds.size()), 100, pollError);
		if (!finalPass && fds[0].readable)
		{
			bool loopback = false;
			const kutil::net::Socket fd = kutil::net::tcpAccept(listener_, loopback);
			if (fd != kutil::net::kNoSocket)
			{
				EarlyClient c;
				c.fd = fd;
				BinaryWriter writer(c.out);
				writer.begin(kHello);
				writer.u32("magic", kMagic);
				writer.u16("protocol", kProtocol);
				writer.u8("role", 1);
				writer.u64("dataHash", progress_->get().dataHash);
				writer.str("name", name_);
				writer.end();
				clients.push_back(std::move(c));
			}
		}
		for (std::size_t i = 0; i + 1 < fds.size() && i < clients.size(); ++i)
		{
			EarlyClient& c = clients[i];
			if (c.fd == kutil::net::kNoSocket || !fds[i + 1].readable)
				continue;
			std::uint8_t buffer[4096];
			std::size_t n = 0;
			std::string err;
			const kutil::net::Io io = kutil::net::tcpRecv(c.fd, buffer, sizeof buffer, n, err);
			if (io == kutil::net::Io::Closed || io == kutil::net::Io::Error) { tcpDrop(c); continue; }
			if (io != kutil::net::Io::Ok || c.closing)
				continue;
			c.in.insert(c.in.end(), buffer, buffer + n);
			std::size_t at = 0;
			while (!c.closing && c.in.size() - at >= 6)
			{
				std::uint32_t len;
				std::memcpy(&len, &c.in[at], 4);
				if (len < 2 || len > kMaxClientFrameBytes) { refuse(c, "bad frame length " + std::to_string(len)); break; }
				if (c.in.size() - at - 4 < len)
					break;
				std::uint16_t type;
				std::memcpy(&type, &c.in[at + 4], 2);
				onFrame(c, type, &c.in[at + 6], len - 2);
				at += 4 + len;
			}
			c.in.erase(c.in.begin(), c.in.begin() + static_cast<std::ptrdiff_t>(at));
		}
		const ServerProgress::Snapshot now = progress_->get();
		const auto at = deadline();
		for (EarlyClient& c : clients)
		{
			if (c.fd == kutil::net::kNoSocket)
				continue;
			if (!c.gotHello && !c.closing && at - c.since > std::chrono::milliseconds(kHelloTimeoutMs))
				refuse(c, "HELLO timeout");
			if (!c.closing && !finalPass)
				for (const ServerProgress::Snapshot& s : c.pacer.due(now, at))
					queueStatus(c, s);
			if (!flush(c)) { tcpDrop(c); continue; }
			if (c.closing && c.outSent == c.out.size())
				tcpDrop(c);
		}
		clients.erase(std::remove_if(clients.begin(), clients.end(), [](const EarlyClient& c) { return c.fd == kutil::net::kNoSocket; }), clients.end());
	}
	for (EarlyClient& c : clients)
		tcpDrop(c);
}

} // namespace ksim::simlink
