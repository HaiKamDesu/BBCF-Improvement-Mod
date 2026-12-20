#include "TestLink.h"

#ifdef BBCF_DEV_TOOLS

#include <winsock2.h>
#include <ws2tcpip.h>

#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <random>

#pragma comment(lib, "ws2_32.lib")

namespace TestLink
{
namespace
{
	constexpr uint32_t kMagic = 0x4B4E4C54;   // "TLNK"
	constexpr uint64_t kIdBase = 0x0110000100000000ull;   // an individual Steam account id, as a real one

#pragma pack(push, 1)
	struct Head { uint32_t magic; uint8_t channel; uint8_t pad[3]; uint64_t from; };
#pragma pack(pop)

	struct Config
	{
		Player self;
		int port = 0;
		std::vector<Player> peers;
		std::map<uint64_t, int> peerPorts;
		bool decides = false;
		double latencyMs = 0.0, jitterMs = 0.0, lossPct = 0.0, rateKBps = 0.0;
		std::string name;
	};

	struct Out { uint64_t to; double due; std::vector<uint8_t> bytes; };
	struct In { uint64_t from; std::vector<uint8_t> bytes; };

	std::string Trim(std::string s);
	bool g_tried = false, g_active = false;
	std::map<std::string, std::function<void(const std::string&)>> g_commands;
	DWORD g_lastCommandCheck = 0;

	void RunCommands()
	{
		if (GetTickCount() - g_lastCommandCheck < 200) return;
		g_lastCommandCheck = GetTickCount();
		const std::wstring path = utf8_to_utf16(GamePath("BBCF_IM/testlink_cmd.txt"));
		std::vector<std::string> lines;
		{
			std::ifstream f(path, std::ios::binary);
			if (!f) return;
			std::string line;
			while (std::getline(f, line)) { line = Trim(line); if (!line.empty()) lines.push_back(line); }
		}
		DeleteFileW(path.c_str());
		for (const std::string& line : lines)
		{
			const size_t sp = line.find(' ');
			const std::string name = line.substr(0, sp), args = sp == std::string::npos ? std::string() : line.substr(sp + 1);
			auto it = g_commands.find(name);
			LOG(1, "[TestLink] command: %s%s\n", line.c_str(), it == g_commands.end() ? " (unknown)" : "");
			if (it != g_commands.end()) it->second(args);
		}
	}
	Config g_cfg;
	SOCKET g_sock = INVALID_SOCKET;
	std::mutex g_lock;                         // the game reads P2P from more than one thread
	std::deque<Out> g_out;
	std::map<int, std::deque<In>> g_in;        // by channel
	std::map<uint64_t, double> g_lastDue;      // in order per peer, as Steam's reliable channel
	double g_rateFree = 0.0;
	std::mt19937 g_rng(12345);

	double NowMs()
	{
		static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
		LARGE_INTEGER c;
		QueryPerformanceCounter(&c);
		return c.QuadPart * 1000.0 / f.QuadPart;
	}

	std::string Trim(std::string s)
	{
		while (!s.empty() && (s.back() == '\r' || s.back() == ' ')) s.pop_back();
		while (!s.empty() && s.front() == ' ') s.erase(s.begin());
		return s;
	}

	void Load()
	{
		g_tried = true;
		std::ifstream f(utf8_to_utf16(GamePath("BBCF_IM/testlink.ini")), std::ios::binary);
		if (!f) return;
		std::string line;
		bool enabled = false;
		int selfId = 0, selfSeat = 0;
		while (std::getline(f, line))
		{
			line = Trim(line);
			if (line.empty() || line[0] == ';' || line[0] == '[') continue;
			const size_t eq = line.find('=');
			if (eq == std::string::npos) continue;
			const std::string k = Trim(line.substr(0, eq)), v = Trim(line.substr(eq + 1));
			if (k == "Enabled") enabled = v == "1";
			else if (k == "Name") g_cfg.name = v;
			else if (k == "Id") selfId = std::atoi(v.c_str());
			else if (k == "Port") g_cfg.port = std::atoi(v.c_str());
			else if (k == "Seat") selfSeat = std::atoi(v.c_str());
			else if (k == "Decides") g_cfg.decides = v == "1";
			else if (k == "Match") g_cfg.self.match = std::atoi(v.c_str());
			else if (k == "Host") g_cfg.self.host = v == "1";
			else if (k == "LatencyMs") g_cfg.latencyMs = std::atof(v.c_str());
			else if (k == "JitterMs") g_cfg.jitterMs = std::atof(v.c_str());
			else if (k == "LossPct") g_cfg.lossPct = std::atof(v.c_str());
			else if (k == "RateKBps") g_cfg.rateKBps = std::atof(v.c_str());
			else if (k == "Peer")
			{
				// id|name|port|seat[|match|host]
				Player p;
				int port = 0;
				std::string parts[6];
				size_t at = 0;
				for (int i = 0; i < 6; ++i)
				{
					const size_t bar = v.find('|', at);
					parts[i] = v.substr(at, bar == std::string::npos ? std::string::npos : bar - at);
					if (bar == std::string::npos) break;
					at = bar + 1;
				}
				p.id = kIdBase + (uint64_t)std::atoi(parts[0].c_str());
				p.name = parts[1];
				port = std::atoi(parts[2].c_str());
				p.seat = parts[3].empty() ? -1 : std::atoi(parts[3].c_str());
				p.match = parts[4].empty() ? 1 : std::atoi(parts[4].c_str());
				p.host = parts[5] == "1";
				if (port > 0) { g_cfg.peers.push_back(p); g_cfg.peerPorts[p.id] = port; }
			}
		}
		if (!enabled || selfId <= 0 || g_cfg.port <= 0 || g_cfg.peers.empty()) return;
		g_cfg.self.id = kIdBase + (uint64_t)selfId;
		g_cfg.self.name = g_cfg.name.empty() ? "Test" : g_cfg.name;
		g_cfg.self.seat = selfSeat;   // (match and host were read straight into self)
		WSADATA wsa;
		if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return;
		g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		if (g_sock == INVALID_SOCKET) return;
		u_long nonBlocking = 1;
		ioctlsocket(g_sock, FIONBIO, &nonBlocking);
		int buf = 8 << 20;
		setsockopt(g_sock, SOL_SOCKET, SO_RCVBUF, (const char*)&buf, sizeof(buf));
		setsockopt(g_sock, SOL_SOCKET, SO_SNDBUF, (const char*)&buf, sizeof(buf));
		sockaddr_in a = {};
		a.sin_family = AF_INET;
		a.sin_port = htons((u_short)g_cfg.port);
		inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
		if (bind(g_sock, (sockaddr*)&a, sizeof(a)) != 0)
		{
			LOG(1, "[TestLink] cannot listen on 127.0.0.1:%d (%d)\n", g_cfg.port, WSAGetLastError());
			closesocket(g_sock);
			g_sock = INVALID_SOCKET;
			return;
		}
		g_active = true;
		LOG(1, "[TestLink] ACTIVE: this is \"%s\" (seat %d%s) on port %d, %d peer(s); latency %.0f ms, jitter %.0f ms, loss %.1f%%, rate %s\n",
			g_cfg.self.name.c_str(), selfSeat, g_cfg.decides ? ", decides" : "", g_cfg.port, (int)g_cfg.peers.size(),
			g_cfg.latencyMs, g_cfg.jitterMs, g_cfg.lossPct, g_cfg.rateKBps > 0 ? (std::to_string((int)g_cfg.rateKBps) + " KB/s").c_str() : "unlimited");
	}

	void Ensure() { if (!g_tried) Load(); }

	void PumpLocked()
	{
		if (g_sock == INVALID_SOCKET) return;
		const double now = NowMs();
		// Due packets out, in order.
		while (!g_out.empty() && g_out.front().due <= now)
		{
			Out& o = g_out.front();
			auto port = g_cfg.peerPorts.find(o.to);
			if (port != g_cfg.peerPorts.end())
			{
				sockaddr_in a = {};
				a.sin_family = AF_INET;
				a.sin_port = htons((u_short)port->second);
				inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
				sendto(g_sock, (const char*)o.bytes.data(), (int)o.bytes.size(), 0, (sockaddr*)&a, sizeof(a));
			}
			g_out.pop_front();
		}
		// Arrived packets in.
		static std::vector<uint8_t> buf(65536);
		for (int guard = 0; guard < 4000; ++guard)
		{
			const int n = recv(g_sock, (char*)buf.data(), (int)buf.size(), 0);
			if (n <= 0) break;
			if ((size_t)n < sizeof(Head)) continue;
			Head h;
			memcpy(&h, buf.data(), sizeof(h));
			if (h.magic != kMagic || !g_cfg.peerPorts.count(h.from)) continue;
			g_in[h.channel].push_back({ h.from, std::vector<uint8_t>(buf.begin() + sizeof(Head), buf.begin() + n) });
		}
	}
}

bool Active() { Ensure(); return g_active; }
const Player& Self() { Ensure(); return g_cfg.self; }
const std::vector<Player>& Peers() { Ensure(); return g_cfg.peers; }
bool IsPeer(uint64_t id) { return Active() && g_cfg.peerPorts.count(id) != 0; }
int ThisSeat() { Ensure(); return g_cfg.self.seat; }
bool Decides() { Ensure(); return g_cfg.decides && g_cfg.self.seat >= 0; }
bool AnyHost()
{
	Ensure();
	if (g_cfg.self.host) return true;
	for (const Player& p : g_cfg.peers) if (p.host) return true;
	return false;
}
std::string InstanceName() { Ensure(); return g_active ? g_cfg.self.name : std::string(); }

bool Send(uint64_t to, const void* data, uint32_t size, int channel)
{
	if (!Active() || !g_cfg.peerPorts.count(to) || size > 60000) return false;
	std::lock_guard<std::mutex> g(g_lock);
	Out o;
	o.to = to;
	o.bytes.resize(sizeof(Head) + size);
	Head h{ kMagic, (uint8_t)channel, {}, g_cfg.self.id };
	memcpy(o.bytes.data(), &h, sizeof(h));
	memcpy(o.bytes.data() + sizeof(h), data, size);
	// When it arrives: the latency (with jitter), a round trip more when "lost" (resent), never
	// before the one sent before it (reliable and in order), and no faster than the rate.
	const double now = NowMs();
	double due = now + g_cfg.latencyMs;
	if (g_cfg.jitterMs > 0.0) due += std::uniform_real_distribution<double>(0.0, g_cfg.jitterMs)(g_rng);
	if (g_cfg.lossPct > 0.0 && std::uniform_real_distribution<double>(0.0, 100.0)(g_rng) < g_cfg.lossPct)
		due += 2.0 * g_cfg.latencyMs + 30.0;
	if (g_cfg.rateKBps > 0.0)
	{
		g_rateFree = (std::max)(g_rateFree, now) + size / (g_cfg.rateKBps * 1.024);
		due = (std::max)(due, g_rateFree + g_cfg.latencyMs);
	}
	double& last = g_lastDue[to];
	due = (std::max)(due, last);
	last = due;
	// Keep the queue ordered by time (one peer's packets are already in order).
	auto at = std::upper_bound(g_out.begin(), g_out.end(), due, [](double d, const Out& x) { return d < x.due; });
	o.due = due;
	g_out.insert(at, std::move(o));
	return true;
}

bool Available(uint32_t* size, int channel)
{
	if (!Active()) return false;
	std::lock_guard<std::mutex> g(g_lock);
	PumpLocked();
	auto it = g_in.find(channel);
	if (it == g_in.end() || it->second.empty()) return false;
	if (size) *size = (uint32_t)it->second.front().bytes.size();
	return true;
}

bool Read(void* dest, uint32_t capacity, uint32_t* size, uint64_t* from, int channel)
{
	if (!Active()) return false;
	std::lock_guard<std::mutex> g(g_lock);
	PumpLocked();
	auto it = g_in.find(channel);
	if (it == g_in.end() || it->second.empty()) return false;
	In p = std::move(it->second.front());
	it->second.pop_front();
	const uint32_t n = (uint32_t)(std::min)((size_t)capacity, p.bytes.size());
	memcpy(dest, p.bytes.data(), n);
	if (size) *size = n;
	if (from) *from = p.from;
	return true;
}

int QueuedBytes(uint64_t to)
{
	if (!Active()) return 0;
	std::lock_guard<std::mutex> g(g_lock);
	// What waits to be sent now (the delay a real queue would cause), not what is "in flight".
	const double now = NowMs();
	int n = 0;
	for (const Out& o : g_out)
		if (o.to == to && o.due - g_cfg.latencyMs - g_cfg.jitterMs > now) n += (int)o.bytes.size();
	return n;
}

void Pump()
{
	if (!Active()) return;
	// The game window says which copy it is, so several open side by side can be told apart.
	static bool s_titled = false;
	if (!s_titled && g_gameProc.hWndGameWindow)
	{
		s_titled = true;
		const Player self = Self();
		const std::string role = ThisSeat() < 0 ? "spectating" : Decides() ? "P1, picks the music" : "P2, listens along";
		SetWindowTextW(g_gameProc.hWndGameWindow, utf8_to_utf16("BBCF test copy " + self.name + " (" + role + ")").c_str());
	}
	{
		std::lock_guard<std::mutex> g(g_lock);
		PumpLocked();
	}
	RunCommands();
}

void RegisterCommand(const std::string& name, std::function<void(const std::string& args)> handler)
{
	g_commands[name] = std::move(handler);
}
}

#else   // Release: never on.

namespace TestLink
{
	namespace { Player g_none; std::vector<Player> g_noPeers; }
	bool Active() { return false; }
	const Player& Self() { return g_none; }
	const std::vector<Player>& Peers() { return g_noPeers; }
	bool IsPeer(uint64_t) { return false; }
	int ThisSeat() { return -1; }
	bool Decides() { return false; }
	bool AnyHost() { return false; }
	bool Send(uint64_t, const void*, uint32_t, int) { return false; }
	bool Available(uint32_t*, int) { return false; }
	bool Read(void*, uint32_t, uint32_t*, uint64_t*, int) { return false; }
	int QueuedBytes(uint64_t) { return 0; }
	void Pump() {}
	void RegisterCommand(const std::string&, std::function<void(const std::string&)>) {}
	std::string InstanceName() { return ""; }
}

#endif
