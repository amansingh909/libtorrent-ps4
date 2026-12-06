// streamio torrent probe (throwaway spike).
//
// Answers one question: can libtorrent stream video on a PS4? It joins a torrent
// from a magnet link and plays it back the way a video player would: a simulated
// playhead moves through the file at a fixed bitrate, only a window ahead of it is
// downloaded, and pieces in that window get deadlines (libtorrent's streaming
// mode). The numbers that matter are startup time, stalls and total stall time.
//
// Output goes to <dir>/probe.log (flushed per line, so it survives a crash) and,
// on PS4, to system notifications. <dir> is /data/streamio-probe on PS4.
// Drop a magnet link in <dir>/magnet.txt to test a different torrent.

#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/alert_types.hpp>
#include <libtorrent/enum_net.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/session_params.hpp>
#include <libtorrent/settings_pack.hpp>
#include <libtorrent/torrent_handle.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/torrent_status.hpp>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/udp.hpp>

#include <netdb.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <exception>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef __OPENORBIS__
#include <time.h>
#include <orbis/NetCtl.h>
#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>
#endif

namespace lt = libtorrent;
using clk = std::chrono::steady_clock;

namespace {

// Ubuntu 24.04.4 desktop ISO: legal, big, and seeded by thousands of regular
// BitTorrent clients. Its own tracker is HTTPS, which this build can't reach, so
// peers have to come from DHT and the UDP trackers, same as an addon infoHash.
char const default_magnet[] =
	"magnet:?xt=urn:btih:01c137287d6f0ed05a56742dae794f632c79ff3d"
	"&dn=ubuntu-24.04.4-desktop-amd64.iso"
	"&tr=udp%3A%2F%2Ftracker.opentrackr.org%3A1337%2Fannounce"
	"&tr=udp%3A%2F%2Fopen.demonii.com%3A1337%2Fannounce"
	"&tr=udp%3A%2F%2Ftracker.torrent.eu.org%3A451%2Fannounce";

// a typical 1080p web release
constexpr double play_mbit = 8.0;
constexpr std::int64_t play_bytes_per_sec = std::int64_t(play_mbit * 1e6 / 8);
constexpr std::int64_t start_buffer = 10LL * 1024 * 1024;  // before playback starts
constexpr std::int64_t rebuffer = 4LL * 1024 * 1024;       // after a stall
constexpr double window_secs = 60;                         // downloaded ahead of the playhead
// Refill the window in batches. Topping it up continuously leaves only a handful of
// wanted pieces, all already in flight, which keeps libtorrent in end-game mode: every
// idle peer re-requests a block someone else is downloading (request_blocks.cpp). That
// wasted 526 to 717 MB to play 300 MB. A batch gives idle peers real work instead.
constexpr double refill_below_secs = 30;
constexpr double deadline_secs = 10;                       // urgent stretch ahead of the playhead
constexpr std::int64_t stop_after_played = 300LL * 1024 * 1024;
constexpr std::int64_t max_download = 1536LL * 1024 * 1024; // hard cap for the console's drive
constexpr auto run_time = std::chrono::minutes(10);

clk::time_point const start = clk::now();
FILE* log_file = nullptr;

double secs() { return std::chrono::duration<double>(clk::now() - start).count(); }

void log(char const* fmt, ...)
{
	char msg[1024];
	va_list ap;
	va_start(ap, fmt);
	std::vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	std::printf("[%7.1f] %s\n", secs(), msg);
	std::fflush(stdout);
	if (log_file)
	{
		std::fprintf(log_file, "[%7.1f] %s\n", secs(), msg);
		std::fflush(log_file);
	}
}

#ifdef __OPENORBIS__
std::string const data_dir = "/data/streamio-probe";

void notify(std::string const& text)
{
	OrbisNotificationRequest req;
	std::memset(&req, 0, sizeof(req));
	req.type = NotificationRequest;
	req.targetId = -1;
	std::strncpy(req.message, text.c_str(), sizeof(req.message) - 1);
	sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
	log("notify: %s", text.c_str());
}

std::string netctl(int code, char const* (*field)(OrbisNetCtlInfo const&))
{
	OrbisNetCtlInfo info;
	std::memset(&info, 0, sizeof(info));
	int const r = sceNetCtlGetInfo(code, &info);
	if (r < 0) return "error " + std::to_string(r);
	return field(info);
}

// libtorrent can't enumerate interfaces on PS4; hand it what NetCtl reports.
void setup_network()
{
	// GMCA and wiliwili load libSceNet before any lookup: musl's resolver asks it for
	// the DNS servers (sceNetGetDnsInfo)
	if (static_cast<int>(sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET)) < 0)
		log("load Net module failed");
	if (static_cast<int>(sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NETCTL)) < 0)
		log("load NetCtl module failed");
	int const r = sceNetCtlInit();
	if (r < 0) log("sceNetCtlInit failed: %d", r);

	std::string const ip = netctl(ORBIS_NET_CTL_INFO_IP_ADDRESS, [](OrbisNetCtlInfo const& i) -> char const* { return i.ip_address; });
	std::string const mask = netctl(ORBIS_NET_CTL_INFO_NETMASK, [](OrbisNetCtlInfo const& i) -> char const* { return i.netmask; });
	std::string const gw = netctl(ORBIS_NET_CTL_INFO_DEFAULT_ROUTE, [](OrbisNetCtlInfo const& i) -> char const* { return i.default_route; });
	std::string const dns = netctl(ORBIS_NET_CTL_INFO_PRIMARY_DNS, [](OrbisNetCtlInfo const& i) -> char const* { return i.primary_dns; });
	log("netctl: ip=%s netmask=%s gateway=%s dns=%s", ip.c_str(), mask.c_str(), gw.c_str(), dns.c_str());

	// Jailbroken consoles often use a custom DNS that blocks Sony's update servers, and
	// some don't resolve anything else (165.227.83.145 timed out on every lookup). Like
	// GMCA, use our own resolvers for this app only (musl dns.patch); the console's
	// setting stays as it is.
	primary_dns = inet_addr("1.1.1.1");
	secondary_dns = inet_addr("8.8.8.8");
	log("app DNS: 1.1.1.1, 8.8.8.8 (console DNS left as %s)", dns.c_str());

	lt::error_code e1, e2, e3;
	auto const a_ip = lt::make_address(ip, e1);
	auto const a_mask = lt::make_address(mask, e2);
	auto const a_gw = lt::make_address(gw, e3);
	log("parsed netctl addresses");
	if (e1 || e2 || e3) log("couldn't parse netctl addresses, libtorrent will only see loopback");
	else lt::ps4_set_network(a_ip, a_mask, a_gw);
	log("ps4_set_network done");
}

extern "C" int __real_clock_gettime(clockid_t, struct timespec*);
// crashlog.c and ps4_mem.c
extern "C" void (*streamio_crashlog_note)(char const*);
extern "C" size_t streamio_free_flexible_memory();
extern "C" volatile int streamio_sigpipe_count;

std::string free_memory()
{
	return " | free mem " + std::to_string(streamio_free_flexible_memory() / (1024 * 1024)) + " MB"
		+ " | SIGPIPE " + std::to_string(streamio_sigpipe_count);
}

// Shows the clock bug directly: raw kernel ids 1 (FreeBSD CPU time) and 4 (FreeBSD
// monotonic) against steady_clock, which goes through ps4/ps4_clock.c
void check_clocks()
{
	auto raw = [](clockid_t id) {
		timespec ts{};
		return __real_clock_gettime(id, &ts) == 0 ? double(ts.tv_sec) + ts.tv_nsec / 1e9 : -1.0;
	};
	double const v0 = raw(1), m0 = raw(4);
	auto const s0 = clk::now();
	std::this_thread::sleep_for(std::chrono::seconds(1));
	double const v1 = raw(1), m1 = raw(4);
	double const s = std::chrono::duration<double>(clk::now() - s0).count();
	log("clocks over a 1s sleep: raw id 1 moved %.3fs, raw id 4 moved %.3fs, steady_clock moved %.3fs"
		, v1 - v0, m1 - m0, s);
}

void idle_forever()
{
	// returning from main on PS4 doesn't close the app cleanly; let the user close it
	for (;;) std::this_thread::sleep_for(std::chrono::seconds(60));
}
#else
std::string data_dir = "probe-data";

void notify(std::string const& text) { log("notify: %s", text.c_str()); }
std::string free_memory() { return {}; }
void check_clocks() {}
void setup_network() {}
void idle_forever() {}
#endif

std::string read_magnet()
{
	FILE* f = std::fopen((data_dir + "/magnet.txt").c_str(), "r");
	if (!f) return default_magnet;
	char buf[4096] = {};
	std::size_t const n = std::fread(buf, 1, sizeof(buf) - 1, f);
	std::fclose(f);
	std::string m(buf, n);
	while (!m.empty() && (m.back() == '\n' || m.back() == '\r' || m.back() == ' ')) m.pop_back();
	return m.rfind("magnet:", 0) == 0 ? m : std::string(default_magnet);
}

// separates "DNS is broken" from "torrent is broken" in the log
void check_dns(char const* host)
{
	addrinfo hints;
	std::memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	addrinfo* res = nullptr;
	log("resolving %s", host);
	auto const t0 = clk::now();
	int const r = getaddrinfo(host, nullptr, &hints, &res);
	double const ms = std::chrono::duration<double, std::milli>(clk::now() - t0).count();
	if (r != 0 || !res)
	{
		log("dns %s: FAILED (%d) after %.0f ms", host, r, ms);
		return;
	}
	char addr[INET_ADDRSTRLEN] = {};
	inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr, addr, sizeof(addr));
	log("dns %s: %s (%.0f ms)", host, addr, ms);
	freeaddrinfo(res);
}

void check_entropy()
{
	FILE* f = std::fopen("/dev/urandom", "rb");
	unsigned char b[8] = {};
	bool const ok = f && std::fread(b, 1, sizeof(b), f) == sizeof(b);
	if (f) std::fclose(f);
	log("/dev/urandom: %s", ok ? "readable" : "NOT readable (libtorrent needs it for peer IDs and encryption)");
}

// ---- UDP diagnostics -------------------------------------------------------
// On PS4 build 5, every UDP tracker announce and DHT ping got no reply, while DNS
// (also UDP, via musl's resolver) worked. These cases send a BEP 15 "connect"
// request to a UDP tracker, starting the way musl's resolver does UDP and ending
// the way libtorrent does it, to show which difference breaks it.

struct udp_case
{
	char const* name;
	bool bind_lan;    // bind to the LAN address (libtorrent binds 192.168.x.x:6881)
	int bind_port;
	bool nonblocking; // FIONBIO + select(), like Asio's select reactor
	bool use_msg;     // sendmsg/recvmsg, like Asio
	int ip_option;    // raw IPPROTO_IP option number set to 0 before sending, or -1
};

void fill_connect_request(unsigned char* req, std::uint32_t txid)
{
	std::uint64_t const protocol_id = 0x41727101980ULL;
	for (int i = 0; i < 8; ++i) req[i] = (unsigned char)(protocol_id >> (56 - 8 * i));
	std::memset(req + 8, 0, 4); // action 0: connect
	for (int i = 0; i < 4; ++i) req[12 + i] = (unsigned char)(txid >> (24 - 8 * i));
}

bool check_connect_reply(unsigned char const* resp, long n, std::uint32_t txid)
{
	if (n < 16) return false;
	std::uint32_t action = 0, tx = 0;
	for (int i = 0; i < 4; ++i) action = (action << 8) | resp[i];
	for (int i = 0; i < 4; ++i) tx = (tx << 8) | resp[4 + i];
	return action == 0 && tx == txid;
}

void run_udp_case(udp_case const& c, sockaddr_in const& tracker, in_addr lan)
{
	int const s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0)
	{
		log("udp [%s]: socket() failed: %s", c.name, std::strerror(errno));
		return;
	}
	auto fail = [&](char const* what, int err) {
		log("udp [%s] fd=%d: %s failed: %s", c.name, s, what, err ? std::strerror(err) : "timeout");
		close(s);
	};

	if (c.bind_lan || c.bind_port)
	{
		sockaddr_in b;
		std::memset(&b, 0, sizeof(b));
#ifdef __OPENORBIS__
		b.sin_len = sizeof(b);
#endif
		b.sin_family = AF_INET;
		b.sin_port = htons(std::uint16_t(c.bind_port));
		if (c.bind_lan) b.sin_addr = lan;
		if (bind(s, reinterpret_cast<sockaddr*>(&b), sizeof(b)) != 0) return fail("bind", errno);
	}
	if (c.nonblocking)
	{
		int one = 1;
		if (ioctl(s, FIONBIO, &one) != 0) return fail("ioctl(FIONBIO)", errno);
	}
	if (c.ip_option >= 0)
	{
		// raw number on purpose: ps4_compat.h remaps the IP_* names
		int zero = 0;
		int const r = setsockopt(s, IPPROTO_IP, c.ip_option, &zero, sizeof(zero));
		log("udp [%s] fd=%d: setsockopt(IPPROTO_IP, %d, 0) -> %s", c.name, s, c.ip_option
			, r == 0 ? "accepted" : std::strerror(errno));
	}

	std::uint32_t const txid = 0x5eed0000u + std::uint32_t(s);
	unsigned char req[16];
	fill_connect_request(req, txid);
	long n;
	if (c.use_msg)
	{
		iovec iov{req, sizeof(req)};
		msghdr m;
		std::memset(&m, 0, sizeof(m));
		m.msg_name = const_cast<sockaddr_in*>(&tracker);
		m.msg_namelen = sizeof(tracker);
		m.msg_iov = &iov;
		m.msg_iovlen = 1;
		n = sendmsg(s, &m, 0);
	}
	else
		n = sendto(s, req, sizeof(req), 0, reinterpret_cast<sockaddr const*>(&tracker), sizeof(tracker));
	if (n != long(sizeof(req))) return fail(c.use_msg ? "sendmsg" : "sendto", errno);

	if (c.nonblocking)
	{
		fd_set rs;
		FD_ZERO(&rs);
		FD_SET(s, &rs);
		timeval tv{3, 0};
		int const r = select(s + 1, &rs, nullptr, nullptr, &tv);
		if (r <= 0) return fail("select", r < 0 ? errno : 0);
	}
	else
	{
		pollfd pfd{s, POLLIN, 0};
		int const r = poll(&pfd, 1, 3000);
		if (r <= 0) return fail("poll", r < 0 ? errno : 0);
	}

	unsigned char resp[64];
	sockaddr_in from;
	std::memset(&from, 0, sizeof(from));
	if (c.use_msg)
	{
		iovec iov{resp, sizeof(resp)};
		msghdr m;
		std::memset(&m, 0, sizeof(m));
		m.msg_name = &from;
		m.msg_namelen = sizeof(from);
		m.msg_iov = &iov;
		m.msg_iovlen = 1;
		n = recvmsg(s, &m, 0);
	}
	else
	{
		socklen_t fl = sizeof(from);
		n = recvfrom(s, resp, sizeof(resp), 0, reinterpret_cast<sockaddr*>(&from), &fl);
	}
	if (n < 0) return fail(c.use_msg ? "recvmsg" : "recvfrom", errno);
	log("udp [%s] fd=%d: %s (%ld bytes)", c.name, s
		, check_connect_reply(resp, n, txid) ? "OK, tracker replied" : "got a packet but not the reply", n);
	close(s);
}

// libtorrent's actual path: Asio udp::socket, bound like libtorrent, select reactor
void run_asio_case(sockaddr_in const& tracker, in_addr lan)
{
	namespace ip = boost::asio::ip;
	boost::asio::io_context ioc;
	ip::udp::socket sock(ioc);
	boost::system::error_code ec;
	sock.open(ip::udp::v4(), ec);
	if (!ec) sock.bind(ip::udp::endpoint(ip::address_v4(ntohl(lan.s_addr)), 0), ec);
	if (ec)
	{
		log("udp [asio]: open/bind failed: %s", ec.message().c_str());
		return;
	}
	ip::udp::endpoint const to(ip::address_v4(ntohl(tracker.sin_addr.s_addr)), ntohs(tracker.sin_port));
	std::uint32_t const txid = 0x5eedaaaau;
	unsigned char req[16];
	fill_connect_request(req, txid);
	sock.send_to(boost::asio::buffer(req), to, 0, ec);
	if (ec)
	{
		log("udp [asio]: send_to failed: %s", ec.message().c_str());
		return;
	}
	unsigned char resp[64];
	ip::udp::endpoint from;
	bool done = false;
	sock.async_receive_from(boost::asio::buffer(resp), from, [&](boost::system::error_code const& e, std::size_t n) {
		done = true;
		if (e) log("udp [asio] fd=%d: async_receive_from failed: %s", int(sock.native_handle()), e.message().c_str());
		else log("udp [asio] fd=%d: %s (%d bytes)", int(sock.native_handle())
			, check_connect_reply(resp, long(n), txid) ? "OK, tracker replied" : "got a packet but not the reply", int(n));
	});
	ioc.run_for(std::chrono::seconds(3));
	if (!done) log("udp [asio] fd=%d: async_receive_from timed out", int(sock.native_handle()));
}

void check_udp()
{
	addrinfo hints;
	std::memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_DGRAM;
	addrinfo* res = nullptr;
	if (getaddrinfo("tracker.opentrackr.org", "1337", &hints, &res) != 0 || !res)
	{
		log("udp: can't resolve tracker.opentrackr.org");
		return;
	}
	sockaddr_in tracker;
	std::memcpy(&tracker, res->ai_addr, sizeof(tracker));
	freeaddrinfo(res);

	// the local address the kernel picks toward the tracker
	in_addr lan{};
	int const probe = socket(AF_INET, SOCK_DGRAM, 0);
	sockaddr_in local;
	socklen_t ll = sizeof(local);
	if (probe >= 0 && connect(probe, reinterpret_cast<sockaddr*>(&tracker), sizeof(tracker)) == 0
		&& getsockname(probe, reinterpret_cast<sockaddr*>(&local), &ll) == 0)
		lan = local.sin_addr;
	if (probe >= 0) close(probe);
	char lan_str[INET_ADDRSTRLEN] = {};
	inet_ntop(AF_INET, &lan, lan_str, sizeof(lan_str));
	log("udp: testing tracker.opentrackr.org:1337 from local address %s, FD_SETSIZE %d", lan_str, int(FD_SETSIZE));

	udp_case const cases[] = {
		{"plain sendto/poll/recvfrom", false, 0, false, false, -1},
		{"bound to LAN ip", true, 0, false, false, -1},
		{"bound to LAN ip:6881", true, 6881, false, false, -1},
		{"sendmsg/recvmsg", false, 0, false, true, -1},
		{"FIONBIO + select", false, 0, true, false, -1},
		{"libtorrent-like: LAN ip:6881, FIONBIO, select, msg", true, 6881, true, true, -1},
#ifdef __OPENORBIS__
		// what libtorrent's set_traffic_class did before ps4_compat.h remapped IP_TOS
		{"option 1: Linux IP_TOS = FreeBSD IP_OPTIONS", false, 0, false, false, 1},
		{"option 3: FreeBSD IP_TOS", false, 0, false, false, 3},
#endif
	};
	for (auto const& c : cases) run_udp_case(c, tracker, lan);
	run_asio_case(tracker, lan);
}

std::string mb(std::int64_t bytes) { return std::to_string(bytes / (1024 * 1024)) + " MB"; }

std::string clock_str(double s)
{
	char buf[16];
	std::snprintf(buf, sizeof(buf), "%d:%02d", int(s) / 60, int(s) % 60);
	return buf;
}

// A player reading the torrent front to back. Wanted pieces download in order and
// are added in batches: when less than refill_below_secs is wanted past the playhead,
// the window grows back to window_secs. Pieces within deadline_secs of the playhead
// also get a deadline of when the playhead will reach them.
struct stream_sim
{
	lt::torrent_handle h;
	std::shared_ptr<lt::torrent_info const> ti;
	std::vector<bool> wanted;
	std::vector<bool> deadline_set;
	std::int64_t wanted_end = 0;     // bytes from the start that are wanted

	lt::piece_index_t prefix_end{0}; // first piece we don't have, counting from 0
	std::int64_t prefix_bytes = 0;   // contiguous bytes from the start of the file
	double playhead = 0;             // bytes played
	bool playing = false;

	double startup = -1;
	int stalls = 0;
	double stall_time = 0;
	double stall_started = 0;

	void begin(std::shared_ptr<lt::torrent_info const> t)
	{
		ti = std::move(t);
		wanted.assign(std::size_t(ti->num_pieces()), false);
		deadline_set.assign(std::size_t(ti->num_pieces()), false);
		// nothing outside the window: keeps the download bounded, like a real player
		h.prioritize_pieces(std::vector<lt::download_priority_t>(
			std::size_t(ti->num_pieces()), lt::dont_download));
		// queue the first window right away so the torrent never looks finished
		tick(0);
	}

	void tick(double dt)
	{
		if (!ti) return;

		while (prefix_end < ti->end_piece() && h.have_piece(prefix_end))
		{
			prefix_bytes += ti->piece_size(prefix_end);
			++prefix_end;
		}

		if (playing)
		{
			playhead += double(play_bytes_per_sec) * dt;
			if (playhead >= double(prefix_bytes) && prefix_end < ti->end_piece())
			{
				playhead = double(prefix_bytes);
				playing = false;
				++stalls;
				stall_started = secs();
				log("STALL #%d at %s of playback", stalls, clock_str(playhead / play_bytes_per_sec).c_str());
			}
		}
		else
		{
			std::int64_t const need = startup < 0 ? start_buffer : rebuffer;
			if (prefix_bytes - std::int64_t(playhead) >= need || prefix_end == ti->end_piece())
			{
				playing = true;
				if (startup < 0)
				{
					startup = secs();
					log("PLAYBACK STARTED after %.1fs (%s buffered)", startup, mb(prefix_bytes).c_str());
				}
				else
				{
					stall_time += secs() - stall_started;
					log("resumed after %.1fs stall", secs() - stall_started);
				}
			}
		}

		if (wanted_end - std::int64_t(playhead) < std::int64_t(refill_below_secs * play_bytes_per_sec))
			wanted_end = std::int64_t(playhead) + std::int64_t(window_secs * play_bytes_per_sec);
		std::int64_t const window_end = wanted_end;
		std::int64_t const deadline_end = std::int64_t(playhead) + std::int64_t(deadline_secs * play_bytes_per_sec);
		for (lt::piece_index_t p = prefix_end; p < ti->end_piece(); ++p)
		{
			std::size_t const i = std::size_t(static_cast<int>(p));
			std::int64_t const offset = std::int64_t(static_cast<int>(p)) * ti->piece_length();
			if (offset > window_end) break;
			if (!wanted[i])
			{
				wanted[i] = true;
				h.piece_priority(p, lt::top_priority);
			}
			if (offset > deadline_end || deadline_set[i] || h.have_piece(p)) continue;
			deadline_set[i] = true;
			double const ahead = std::max(0.0, double(offset) - playhead);
			h.set_piece_deadline(p, int(ahead * 1000 / play_bytes_per_sec));
		}
	}

	double played_secs() const { return playhead / play_bytes_per_sec; }
	std::int64_t buffered() const { return std::max<std::int64_t>(0, prefix_bytes - std::int64_t(playhead)); }
};

// bump when handing a new build to the console, so logs say which one ran
constexpr int probe_build = 10;

int run()
{
	// first thing, so "never started" and "crashed early" look different
	notify("streamio probe build " + std::to_string(probe_build) + " starting");
	if (mkdir(data_dir.c_str(), 0777) != 0 && errno != EEXIST)
		notify("probe: mkdir " + data_dir + " failed: " + std::strerror(errno));
	log_file = std::fopen((data_dir + "/probe.log").c_str(), "w");
	if (!log_file) notify("probe: can't write " + data_dir + "/probe.log: " + std::strerror(errno));
	log("streamio torrent probe build %d, libtorrent %s, simulated playback at %.0f Mbit/s"
		, probe_build, lt::version(), play_mbit);
#ifdef __OPENORBIS__
	streamio_crashlog_note = [](char const* msg) { log("%s", msg); };
	log("free flexible memory at start:%s", free_memory().c_str());
#endif

	check_clocks();
	setup_network();
	check_dns("router.bittorrent.com");
	check_dns("tracker.opentrackr.org");
	check_entropy();
	check_udp();

	log("creating session");
	lt::settings_pack sp;
	sp.set_str(lt::settings_pack::listen_interfaces, "0.0.0.0:6881");
	sp.set_str(lt::settings_pack::user_agent, "streamio-probe/0.2");
	sp.set_int(lt::settings_pack::alert_mask, lt::alert_category::error
		| lt::alert_category::status | lt::alert_category::storage
		| lt::alert_category::tracker | lt::alert_category::dht
		// for the SET_DSCP result and the first DHT packets in and out
		| lt::alert_category::session_log | lt::alert_category::dht_log);
	sp.set_bool(lt::settings_pack::enable_dht, true);
	// fewer moving parts: no multicast discovery or router port mapping
	sp.set_bool(lt::settings_pack::enable_lsd, false);
	sp.set_bool(lt::settings_pack::enable_upnp, false);
	sp.set_bool(lt::settings_pack::enable_natpmp, false);
	sp.set_int(lt::settings_pack::connections_limit, 100);
	// a streaming torrent is "finished" whenever the window is full; keep the seeds
	sp.set_bool(lt::settings_pack::close_redundant_connections, false);

	lt::session ses(lt::session_params(std::move(sp)));
	log("session created");

	std::string const magnet = read_magnet();
	log("magnet: %s", magnet.c_str());
	lt::error_code ec;
	lt::add_torrent_params atp = lt::parse_magnet_uri(magnet, ec);
	if (ec)
	{
		log("bad magnet: %s", ec.message().c_str());
		notify("probe: bad magnet link");
		return 1;
	}
	atp.save_path = data_dir + "/dl";
	atp.flags |= lt::torrent_flags::sequential_download;
	lt::torrent_handle h = ses.add_torrent(std::move(atp), ec);
	if (ec)
	{
		log("add_torrent failed: %s", ec.message().c_str());
		notify("probe: add_torrent failed");
		return 1;
	}

	stream_sim sim;
	sim.h = h;
	double metadata = -1, first_peer = -1;
	int dht_nodes = 0, max_peers = 0;
	int dht_packets_logged = 0;
	std::int64_t downloaded = 0, redundant = 0, failed = 0, kept = 0;
	auto last_tick = clk::now();
	auto next_status = clk::now();
	auto next_notify = clk::now() + std::chrono::seconds(15);
	std::string stop_reason = "time limit";

	while (clk::now() - start < run_time)
	{
		std::vector<lt::alert*> alerts;
		ses.wait_for_alert(std::chrono::milliseconds(250));
		ses.pop_alerts(&alerts);
		int batch_dht_nodes = -1;
		for (lt::alert* a : alerts)
		{
			if (lt::alert_cast<lt::metadata_received_alert>(a) && metadata < 0)
			{
				metadata = secs();
				auto ti = h.torrent_file();
				log("METADATA after %.1fs: %s, %s, %d pieces of %d KB", metadata
					, ti->name().c_str(), mb(ti->total_size()).c_str(), ti->num_pieces(), ti->piece_length() / 1024);
				sim.begin(ti);
			}
			else if (auto const* la = lt::alert_cast<lt::log_alert>(a))
			{
				std::string const m = la->message();
				if (m.find("DSCP") != std::string::npos) log("session: %s", m.c_str());
			}
			else if (lt::alert_cast<lt::dht_pkt_alert>(a))
			{
				if (dht_packets_logged < 40)
				{
					++dht_packets_logged;
					log("%s", a->message().c_str());
				}
			}
			else if (lt::alert_cast<lt::dht_log_alert>(a)) {}
			else if (auto const* ds = lt::alert_cast<lt::dht_stats_alert>(a))
			{
				// one alert per DHT node (one per listen socket); report the best
				int n = 0;
				for (auto const& b : ds->routing_table) n += b.num_nodes;
				batch_dht_nodes = std::max(batch_dht_nodes, n);
			}
			else if (a->category() & lt::alert_category::error)
				log("error alert: %s", a->message().c_str());
			else if (lt::alert_cast<lt::listen_succeeded_alert>(a) || lt::alert_cast<lt::dht_bootstrap_alert>(a)
				|| lt::alert_cast<lt::tracker_reply_alert>(a))
				log("%s", a->message().c_str());
			// once playing, the torrent flips to "finished" every time the window fills
			else if (lt::alert_cast<lt::state_changed_alert>(a) && sim.startup < 0)
				log("%s", a->message().c_str());
		}
		if (batch_dht_nodes >= 0) dht_nodes = batch_dht_nodes;

		double const dt = std::chrono::duration<double>(clk::now() - last_tick).count();
		if (dt < 1.0) continue;
		last_tick = clk::now();
		sim.tick(dt);

		if (clk::now() < next_status) continue;
		next_status = clk::now() + std::chrono::seconds(2);
		ses.post_dht_stats();

		lt::torrent_status const st = h.status();
		downloaded = st.total_payload_download;
		redundant = st.total_redundant_bytes;
		failed = st.total_failed_bytes;
		kept = st.total_done;
		max_peers = std::max(max_peers, st.num_peers);
		if (st.num_peers > 0 && first_peer < 0)
		{
			first_peer = secs();
			log("FIRST PEER after %.1fs", first_peer);
		}

		log("%s %s | buffer %s | stalls %d (%.0fs) | peers %d | down %.1f Mbit/s | total %s (kept %s, redundant %s, failed %s) | dht nodes %d%s"
			, sim.playing ? "playing" : "waiting", clock_str(sim.played_secs()).c_str(), mb(sim.buffered()).c_str()
			, sim.stalls, sim.stall_time, st.num_peers, st.download_payload_rate * 8.0 / 1e6
			, mb(downloaded).c_str(), mb(kept).c_str(), mb(redundant).c_str(), mb(failed).c_str(), dht_nodes
			, free_memory().c_str());

		if (clk::now() >= next_notify)
		{
			next_notify = clk::now() + std::chrono::seconds(15);
			char text[256];
			std::snprintf(text, sizeof(text), "%s %s | buffer %s | stalls %d | %.1f Mbit/s"
				, sim.playing ? "playing" : "waiting", clock_str(sim.played_secs()).c_str()
				, mb(sim.buffered()).c_str(), sim.stalls, st.download_payload_rate * 8.0 / 1e6);
			notify(text);
		}

		if (std::int64_t(sim.playhead) >= stop_after_played)
		{
			stop_reason = "played " + mb(stop_after_played);
			break;
		}
		if (downloaded >= max_download)
		{
			stop_reason = "download cap " + mb(max_download);
			break;
		}
	}

	if (!sim.playing && sim.startup >= 0) sim.stall_time += secs() - sim.stall_started;
	log("SUMMARY stop=%s metadata=%.1fs first_peer=%.1fs startup=%.1fs played=%s stalls=%d stall_time=%.1fs downloaded=%s kept=%s redundant=%s failed=%s max_peers=%d"
		, stop_reason.c_str(), metadata, first_peer, sim.startup, clock_str(sim.played_secs()).c_str()
		, sim.stalls, sim.stall_time, mb(downloaded).c_str(), mb(kept).c_str(), mb(redundant).c_str(), mb(failed).c_str(), max_peers);
	char text[256];
	std::snprintf(text, sizeof(text), "probe done: played %s, %d stalls (%.0fs). Log: %s/probe.log"
		, clock_str(sim.played_secs()).c_str(), sim.stalls, sim.stall_time, data_dir.c_str());
	notify(text);

	// don't leave the download on the console's drive
	ses.remove_torrent(h, lt::session::delete_files);
	std::this_thread::sleep_for(std::chrono::seconds(3));
	log("removed downloaded data");
	return 0;
}

} // namespace

int main(int argc, char** argv)
{
#ifndef __OPENORBIS__
	if (argc > 1) data_dir = argv[1];
#else
	(void)argc;
	(void)argv;
#endif
	int ret = 1;
	try
	{
		ret = run();
	}
	catch (std::exception const& e)
	{
		log("EXCEPTION: %s", e.what());
		notify(std::string("probe crashed: ") + e.what());
	}
	if (log_file) std::fclose(log_file);
	log_file = nullptr;
	idle_forever();
	return ret;
}
