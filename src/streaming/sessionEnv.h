#ifndef KYTY_STREAMING_SESSION_ENV_H
#define KYTY_STREAMING_SESSION_ENV_H
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Streaming {

enum class SessionSocketSource { None, Ags, ProtocolMismatch };

struct SessionSocketChoice {
	const char*         path   = nullptr; // Null unless a usable socket was chosen.
	SessionSocketSource source = SessionSocketSource::None;
};

[[nodiscard]] inline SessionSocketChoice SelectSessionSocket(const char* ags_socket,
                                                             const char* ags_protocol) noexcept {
	if (ags_socket == nullptr || *ags_socket == '\0') return {};
	// Every AGS host sets 2; the descriptor-free v1 hello works under 1 and 2.
	if (ags_protocol != nullptr &&
	    (std::strcmp(ags_protocol, "1") == 0 || std::strcmp(ags_protocol, "2") == 0))
		return {ags_socket, SessionSocketSource::Ags};
	return {nullptr, SessionSocketSource::ProtocolMismatch};
}

// The one environment lookup for every read site. Logs a protocol mismatch once.
[[nodiscard]] inline SessionSocketChoice SessionSocketFromEnvironment() noexcept {
	// MyGS hosts set the MSS_ names; older hosts only the AGS_ ones. Each pair is read whole.
	const char* mss    = std::getenv("MSS_SESSION_SOCKET");
	const bool  is_mss = mss != nullptr && *mss != '\0';
	const auto  choice = is_mss ? SelectSessionSocket(mss, std::getenv("MSS_SESSION_PROTOCOL"))
	                            : SelectSessionSocket(std::getenv("AGS_SESSION_SOCKET"),
	                                                  std::getenv("AGS_SESSION_PROTOCOL"));
	if (choice.source == SessionSocketSource::ProtocolMismatch) {
		static std::atomic_flag logged = ATOMIC_FLAG_INIT;
		if (!logged.test_and_set(std::memory_order_relaxed))
			std::fprintf(stderr, "Session socket ignored: expected %s_SESSION_PROTOCOL=1 or 2\n",
			             is_mss ? "MSS" : "AGS");
	}
	return choice;
}

// Session socket path, or null when none is usable.
[[nodiscard]] inline const char* SessionSocket() noexcept {
	return SessionSocketFromEnvironment().path;
}

// F2 / Shift+F2 do nothing during an AGS session. The client draws its own overlay.
[[nodiscard]] inline constexpr bool
OverlayToggleAllowed(const SessionSocketChoice& choice) noexcept {
	return choice.source != SessionSocketSource::Ags;
}

} // namespace Streaming
#endif
