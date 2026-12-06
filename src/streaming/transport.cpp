#include "streaming/transport.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#if defined(__linux__)
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace Streaming {
#if defined(__linux__)
static bool SameUser(int socket) {
	ucred peer {};
	socklen_t size = sizeof(peer);
	return getsockopt(socket, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 && size == sizeof(peer) &&
	       peer.uid == geteuid();
}

ReceiveResult ReceivePacket(int socket, Json& packet) {
	char bytes[PacketLimit];
	iovec iov {bytes, sizeof(bytes)};
	msghdr message {};
	message.msg_iov = &iov;
	message.msg_iovlen = 1;
	// With no ancillary buffer Linux discards any received descriptors and sets MSG_CTRUNC.
	const auto count = recvmsg(socket, &message, MSG_DONTWAIT);
	if (count < 0)
		return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? ReceiveResult::Again
		                                                               : ReceiveResult::Closed;
	if (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) return ReceiveResult::Invalid;
	if (count == 0) return ReceiveResult::Closed;
	packet = Json::parse(bytes, bytes + count, nullptr, false);
	return packet.is_object() ? ReceiveResult::Packet : ReceiveResult::Invalid;
}

bool SendPacket(int socket, const Json& packet) {
	const auto data = packet.dump();
	return data.size() <= PacketLimit &&
	       send(socket, data.data(), data.size(), MSG_DONTWAIT | MSG_NOSIGNAL) ==
	           static_cast<ssize_t>(data.size());
}

static int Connect(const std::string& path) {
	if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) return -1;
	const auto slash = path.rfind('/');
	if (slash == std::string::npos) return -1;
	struct stat status {};
	if (lstat(path.c_str(), &status) != 0 || !S_ISSOCK(status.st_mode) ||
	    status.st_uid != geteuid() || (status.st_mode & 077) != 0)
		return -1;
	if (lstat(path.substr(0, slash).c_str(), &status) != 0 || !S_ISDIR(status.st_mode) ||
	    status.st_uid != geteuid() || (status.st_mode & 077) != 0)
		return -1;
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) return -1;
	sockaddr_un address {};
	address.sun_family = AF_UNIX;
	std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
	if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || !SameUser(fd)) {
		close(fd);
		return -1;
	}
	return fd;
}
#endif

Transport::Transport(std::string path, MetricsHooks metrics)
    : m_path(std::move(path)), m_metrics(std::move(metrics)),
      m_worker([this](std::stop_token stop) { Run(stop); }) {}

void Transport::Run(std::stop_token stop) {
#if defined(__linux__)
	int socket = -1;
	bool hello_sent = false;
	bool accepted = false;
	auto retry = std::chrono::steady_clock::now();
	MetricsSubscription subscription;
	MetricsPacer metrics_pacer;
	UnknownTypeLog unknown_types;
	const auto set_subscription = [&](const MetricsSubscription& next) {
		const bool changed = next.keys != subscription.keys;
		subscription = next;
		if (changed && m_metrics.subscribed) m_metrics.subscribed(subscription.keys);
	};
	const auto disconnect = [&] {
		set_subscription({});
		metrics_pacer.Reset();
		if (socket >= 0) close(socket);
		socket = -1;
		hello_sent = false;
		accepted = false;
		retry = std::chrono::steady_clock::now() + std::chrono::seconds(1);
	};

	while (!stop.stop_requested()) {
		const auto now = std::chrono::steady_clock::now();
		if (socket < 0) {
			if (now >= retry) {
				socket = Connect(m_path);
				retry = now + std::chrono::seconds(1);
			}
			if (socket < 0) {
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
				continue;
			}
		}
		if (!hello_sent)
			hello_sent = SendPacket(socket, {{"type", "hello"}, {"version", 1}, {"frames", false}});

		pollfd poller {socket, POLLIN, 0};
		if ((poll(&poller, 1, 2) < 0 && errno != EINTR) ||
		    (poller.revents & (POLLERR | POLLHUP | POLLNVAL))) {
			disconnect();
			continue;
		}
		bool invalid = false;
		for (size_t count = 0; count < 32; count++) {
			Json packet;
			const auto result = ReceivePacket(socket, packet);
			if (result == ReceiveResult::Again) break;
			if (result != ReceiveResult::Packet || !packet.contains("type") ||
			    !packet["type"].is_string()) {
				invalid = true;
				break;
			}
			const auto& type = packet["type"].get_ref<const std::string&>();
			// AGS can welcome with its highest supported version. Our hello selects v1.
			if (type == "welcome") continue;
			if (type == "accepted" && hello_sent && packet.contains("version") &&
			    packet["version"].is_number_integer() && packet["version"] == 1 &&
			    packet.contains("frames") && packet["frames"] == false) {
				accepted = true;
				continue;
			}
			if (type == "accepted" || type == "error" || type == "refused") {
				invalid = true;
				break;
			}
			if (type == "metrics.subscribe") {
				MetricsSubscription next;
				if (accepted && ParseMetricsSubscribe(packet, next))
					set_subscription(next);
				else if (accepted && unknown_types.First("metrics.subscribe(malformed)"))
					std::fprintf(stderr, "AGS session: ignoring malformed metrics.subscribe\n");
				continue;
			}
			if (unknown_types.First(type)) {
				const bool printable = std::all_of(type.begin(), type.end(), [](unsigned char c) {
					return c >= 0x20 && c < 0x7f;
				});
				std::fprintf(stderr, "AGS session: ignoring unknown packet type \"%.40s\"\n",
				             printable ? type.c_str() : "<non-printable>");
			}
		}
		if (invalid) {
			disconnect();
			continue;
		}
		if (accepted && subscription.keys != 0 && m_metrics.sample &&
		    metrics_pacer.Due(now, subscription.interval_ms)) {
			// Restart even when the socket is busy to avoid resampling every pass.
			metrics_pacer.Attempted(now);
			if (const auto message = BuildMetricsMessage(
			        subscription.keys, m_metrics.sample(subscription.keys), MonotonicMs()))
				SendPacket(socket, *message);
		}
	}
	disconnect();
#else
	(void)stop;
#endif
}
} // namespace Streaming
