// AGS session socket: environment selection, tolerant packet handling, live metrics, the
// counter/overlay split and the metrics-only connection.
#include "common/debugCounters.h"
#include "streaming/metrics.h"
#include "streaming/protocol.h"
#include "streaming/sessionEnv.h"
#include "streaming/transport.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

using namespace Streaming;

static void Check(bool ok, const char* what) {
	if (!ok) {
		std::fprintf(stderr, "FAIL: %s\n", what);
		std::abort();
	}
}

static bool Wait(const std::function<bool()>& condition, int milliseconds = 3000) {
	for (int i = 0; i < milliseconds / 2; i++) {
		if (condition()) return true;
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	return false;
}

// ---- environment selection ----------------------------------------------------------------

static void TestEnvSelection() {
	const auto ags = SelectSessionSocket("/run/ags.sock", "1");
	Check(ags.source == SessionSocketSource::Ags && std::strcmp(ags.path, "/run/ags.sock") == 0,
	      "AGS socket with protocol 1 is used");
	const auto ags2 = SelectSessionSocket("/run/ags.sock", "2");
	Check(ags2.source == SessionSocketSource::Ags && std::strcmp(ags2.path, "/run/ags.sock") == 0,
	      "AGS socket with protocol 2 is used");
	for (const char* protocol: {static_cast<const char*>(nullptr), "", "3", "0", "1 ", "01", "2 "}) {
		const auto choice = SelectSessionSocket("/run/ags.sock", protocol);
		Check(choice.path == nullptr && choice.source == SessionSocketSource::ProtocolMismatch,
		      "AGS socket without protocol 1 or 2 is ignored");
		Check(OverlayToggleAllowed(choice), "an unusable socket leaves F2 enabled");
	}
	Check(SelectSessionSocket("", "1").source == SessionSocketSource::None, "empty socket is unset");
	Check(!OverlayToggleAllowed(ags) && OverlayToggleAllowed(SelectSessionSocket(nullptr, nullptr)),
	      "F2 toggles are off while an AGS session socket is in use");

	unsetenv("AGS_SESSION_SOCKET");
	unsetenv("AGS_SESSION_PROTOCOL");
	setenv("KYTY_STREAM_SOCKET", "/run/old.sock", 1);
	Check(SessionSocket() == nullptr, "legacy capture environment is ignored");
	setenv("AGS_SESSION_SOCKET", "/run/ags.sock", 1);
	Check(SessionSocket() == nullptr, "AGS socket without protocol is ignored");
	setenv("AGS_SESSION_PROTOCOL", "1", 1);
	Check(std::strcmp(SessionSocket(), "/run/ags.sock") == 0, "environment AGS name");
	setenv("AGS_SESSION_PROTOCOL", "2", 1);
	Check(std::strcmp(SessionSocket(), "/run/ags.sock") == 0, "environment AGS protocol 2");
	setenv("MSS_SESSION_SOCKET", "/run/mss.sock", 1);
	Check(SessionSocket() == nullptr, "an MSS socket is read with its own protocol, not the AGS one");
	setenv("MSS_SESSION_PROTOCOL", "2", 1);
	Check(std::strcmp(SessionSocket(), "/run/mss.sock") == 0, "the MSS names win over the AGS names");
	unsetenv("MSS_SESSION_SOCKET");
	unsetenv("MSS_SESSION_PROTOCOL");
	unsetenv("AGS_SESSION_SOCKET");
	unsetenv("AGS_SESSION_PROTOCOL");
	unsetenv("KYTY_STREAM_SOCKET");
}

// ---- subscription parsing and the metrics message ----------------------------------------

static void TestCatalog() {
	const std::array<std::array<const char*, 3>, 4> expected {
	    {{"game_fps", "fps", "number"},
		 {"frame_time_ms", "ms", "number"},
		 {"guest_memory_mb", "MB", "number"},
		 {"shader_compiles", "count", "integer"}}};
	for (size_t i = 0; i < MetricCount; i++)
		Check(MetricCatalog[i].key == expected[i][0] && MetricCatalog[i].unit == expected[i][1] &&
		          MetricCatalog[i].type == expected[i][2],
		      "catalog key, unit and type");
	Check(MetricsMinIntervalMs == 1000, "catalog minimum interval");
#ifdef KYTY_ADAPTER_SOURCE
	// The adapter's hello catalog is the reference: one Metric(key, label, unit, type) per entry.
	std::ifstream     file(KYTY_ADAPTER_SOURCE);
	std::stringstream text;
	text << file.rdbuf();
	const auto source = text.str();
	if (source.empty()) {
		std::puts("note: adapter source not found, catalog cross-check skipped");
		return;
	}
	for (size_t i = 0; i < MetricCount; i++) {
		const auto at = source.find("Metric(\"" + std::string(MetricCatalog[i].key) + "\"");
		Check(at != std::string::npos, "adapter lists the metric");
		const auto line = source.substr(at, source.find(')', at) - at);
		Check(line.find(", \"" + std::string(MetricCatalog[i].unit) + "\", \"" +
		                std::string(MetricCatalog[i].type) + "\"") != std::string::npos,
		      "adapter unit and type match the emulator catalog");
	}
#endif
}

static void TestSubscribeParsing() {
	MetricsSubscription s;
	Check(ParseMetricsSubscribe({{"type", "metrics.subscribe"},
	                             {"keys", {"game_fps", "frame_time_ms"}},
	                             {"interval_ms", 2500}},
	                            s) &&
	          s.keys == (MetricBit(Metric::GameFps) | MetricBit(Metric::FrameTimeMs)) &&
	          s.interval_ms == 2500,
	      "keys and interval parsed");
	Check(ParseMetricsSubscribe({{"keys", {"game_fps"}}, {"interval_ms", 250}}, s) &&
	          s.interval_ms == 1000,
	      "interval clamped up to the catalog minimum");
	Check(ParseMetricsSubscribe({{"keys", {"game_fps"}}, {"interval_ms", -5}}, s) &&
	          s.interval_ms == 1000,
	      "negative interval clamped");
	Check(ParseMetricsSubscribe({{"keys", {"game_fps"}}, {"interval_ms", 4000000000LL}}, s) &&
	          s.interval_ms == MetricsMaxIntervalMs,
	      "huge interval clamped down");
	Check(ParseMetricsSubscribe({{"keys", {"game_fps"}}}, s) && s.interval_ms == 1000,
	      "missing interval is the minimum");
	Check(ParseMetricsSubscribe({{"keys", {"game_fps"}}, {"interval_ms", "fast"}}, s) &&
	          s.interval_ms == 1000,
	      "non-integer interval is the minimum");
	Check(ParseMetricsSubscribe({{"keys", {"nope", "cpu_percent", 7, nullptr, "shader_compiles"}},
	                             {"interval_ms", 1000}},
	                            s) &&
	          s.keys == MetricBit(Metric::ShaderCompiles),
	      "unknown and non-string keys are ignored");
	Check(ParseMetricsSubscribe({{"keys", Json::array()}, {"interval_ms", 1000}}, s) && s.keys == 0,
	      "an empty list stops metrics");
	s.keys = 5;
	Check(!ParseMetricsSubscribe({{"keys", "game_fps"}}, s) && s.keys == 5,
	      "keys that is not an array is rejected, old value kept");
	Check(!ParseMetricsSubscribe({{"interval_ms", 1000}}, s) && s.keys == 5,
	      "missing keys rejected");
	Check(!ParseMetricsSubscribe(Json::array(), s), "non-object rejected");
}

static void TestMetricsMessage() {
	MetricValues values;
	values.Set(Metric::GameFps, 59.9);
	values.Set(Metric::FrameTimeMs, 16.7);
	values.Set(Metric::GuestMemoryMb, 8123.5);
	values.Set(Metric::ShaderCompiles, 42);
	auto message = BuildMetricsMessage(
	    MetricBit(Metric::GameFps) | MetricBit(Metric::ShaderCompiles), values, 123456);
	Check(message && (*message)["type"] == "metrics" && (*message)["t_ms"] == 123456 &&
	          (*message)["values"].size() == 2 && (*message)["values"]["game_fps"] == 59.9 &&
	          (*message)["values"]["shader_compiles"] == 42 &&
	          !(*message)["values"].contains("frame_time_ms") &&
	          !(*message)["values"].contains("guest_memory_mb"),
	      "message has only the subscribed keys");
	Check((*message)["values"]["shader_compiles"].is_number_unsigned(),
	      "integer metrics are integers on the wire");
	Check((*message)["values"]["game_fps"].is_number_float(), "number metrics are numbers");
	Check(message->dump().size() <= PacketLimit, "message fits one packet");
	Check(!BuildMetricsMessage(0, values, 1), "no keys, no message");
	MetricValues none;
	Check(!BuildMetricsMessage(MetricBit(Metric::GameFps), none, 1),
	      "a subscribed key without a value is left out, and an empty message is not sent");
	none.Set(Metric::FrameTimeMs, 1.0);
	message = BuildMetricsMessage(~MetricMask {0}, none, 1);
	Check(message && (*message)["values"].size() == 1, "values the source lacks are omitted");
	const auto before = MonotonicMs();
	std::this_thread::sleep_for(std::chrono::milliseconds(5));
	Check(MonotonicMs() >= before + 4, "monotonic clock advances in milliseconds");
}

static void TestUnknownTypeLog() {
	UnknownTypeLog log;
	Check(log.First("future") && !log.First("future") && log.First("other") && !log.First("other"),
	      "each unknown type is reported once");

}

// ---- counters versus overlay --------------------------------------------------------------

static void TestCounterOverlaySplit() {
	using namespace Common::DebugCounters;
	SetOverlayVisible(false);
	SetMetricsCollecting(false);
	const auto base = Get(Counter::ShadersCompiled);
	Add(Counter::ShadersCompiled);
	Check(!Enabled() && !OverlayVisible() && Get(Counter::ShadersCompiled) == base,
	      "nothing collects while no consumer is on");
	SetMetricsCollecting(true);
	Add(Counter::ShadersCompiled, 3);
	Check(Enabled() && MetricsCollecting() && !OverlayVisible() &&
	          Get(Counter::ShadersCompiled) == base + 3,
	      "a metrics subscription collects counters without showing the overlay");
	SetOverlayVisible(true);
	Check(OverlayVisible() && Enabled(), "overlay can be shown on top");
	SetMetricsCollecting(false);
	Check(OverlayVisible() && Enabled(), "dropping metrics keeps a visible overlay collecting");
	SetOverlayVisible(false);
	Add(Counter::ShadersCompiled);
	Check(!Enabled() && Get(Counter::ShadersCompiled) == base + 3, "both off, collection stops");
	SetOverlayVisible(true);
	SetMetricsCollecting(true);
	SetOverlayVisible(false);
	Check(!OverlayVisible() && Enabled(), "hiding the overlay keeps metrics collection");
	SetMetricsCollecting(false);
}

static void TestPacerSamplerBaseline() {
	using Clock = MetricsPacer::Clock;
	MetricsPacer pacer;
	const auto   t0 = Clock::now();
	Check(pacer.Due(t0, 1000), "first message is due at once");
	// A failed send (backpressure) still counts as an attempt: the source is not read again for
	// the whole interval.
	pacer.Attempted(t0);
	Check(!pacer.Due(t0 + std::chrono::milliseconds(2), 1000) &&
	          !pacer.Due(t0 + std::chrono::milliseconds(999), 1000),
	      "no re-sampling every pass after an attempt");
	Check(pacer.Due(t0 + std::chrono::milliseconds(1000), 1000), "due again after the interval");
	pacer.Reset();
	Check(pacer.Due(t0, 1000), "reset makes the next one due");

	std::atomic<int> reads {0};
	{
		PeriodicSampler sampler([&] { return 100.0 + reads++; }, std::chrono::milliseconds(20));
		Check(!sampler.Latest(), "no value before Start");
		sampler.Start();
		Check(Wait([&] { return sampler.Latest().has_value(); }), "first value arrives");
		const int first = reads;
		Check(Wait([&] { return reads > first + 1; }), "keeps refreshing off-thread");
		sampler.Stop();
		const int stopped = reads;
		std::this_thread::sleep_for(std::chrono::milliseconds(60));
		Check(reads == stopped && !sampler.Latest(), "Stop ends the thread and clears the value");
		sampler.Start();
		Check(Wait([&] { return sampler.Latest().has_value(); }), "restart works");
	}

	CounterBaseline baseline;
	baseline.Update(true, 100);
	Check(baseline.Since(100) == 0 && baseline.Since(130) == 30, "counts since the subscription");
	baseline.Update(true, 150);
	Check(baseline.Since(160) == 60, "a key-set change that keeps it does not rebase");
	baseline.Update(false, 200);
	baseline.Update(true, 500);
	Check(baseline.Since(512) == 12, "a new subscription rebases past the unsubscribed gap");
	Check(baseline.Since(10) == 0, "never negative");
}

// ---- transport over a real socket ---------------------------------------------------------

struct Listener {
	char        directory[32] = "/tmp/kyty-metrics-XXXXXX";
	std::string path;
	int         fd   = -1;
	int         peer = -1;
	Listener() {
		Check(mkdtemp(directory) != nullptr, "private socket directory");
		path = std::string(directory) + "/feed.sock";
		fd   = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
		Check(fd >= 0, "listener");
		sockaddr_un address {};
		address.sun_family = AF_UNIX;
		std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
		Check(bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
		          chmod(path.c_str(), 0600) == 0 && listen(fd, 1) == 0,
		      "protected listener");
	}
	void Accept() {
		Check(Wait([&] {
			      peer = accept4(fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
			      return peer >= 0;
		      }),
		      "worker connects");
	}
	// Wait for a packet of the given type.
	bool Next(const char* type, Json& out, int milliseconds = 3000) {
		return Wait(
		    [&] {
			    Json packet;
			    const auto result = ReceivePacket(peer, packet);
			    if (result == ReceiveResult::Packet && packet["type"] == type) {
				    out = std::move(packet);
				    return true;
			    }
			    return false;
		    },
		    milliseconds);
	}
	bool Silent(const char* type, int milliseconds) {
		Json ignored;
		return !Next(type, ignored, milliseconds);
	}
	~Listener() {
		if (peer >= 0) close(peer);
		close(fd);
		unlink(path.c_str());
		rmdir(directory);
	}
};

struct Hooks {
	std::atomic<uint32_t> mask {0};
	std::atomic<int>      samples {0};
	MetricsHooks          Make() {
		MetricsHooks hooks;
		hooks.subscribed = [this](MetricMask keys) {
			mask = keys;
		};
		hooks.sample = [this](MetricMask keys) {
			samples++;
			MetricValues values;
			values.Set(Metric::GameFps, 60.0);
			values.Set(Metric::FrameTimeMs, 16.6);
			values.Set(Metric::GuestMemoryMb, 1024.0);
			values.Set(Metric::ShaderCompiles, 7);
			(void)keys;
			return values;
		};
		return hooks;
	}
};

static Json SubscribePacket(std::initializer_list<const char*> keys, int interval) {
	Json list = Json::array();
	for (auto key: keys)
		list.push_back(key);
	return {{"type", "metrics.subscribe"}, {"keys", list}, {"interval_ms", interval}};
}

static void TestUnsubscribeStopsMetrics() {
	Listener listener;
	Hooks    hooks;
	Transport transport(listener.path, hooks.Make());
	listener.Accept();
	// The host advertises its highest version but still accepts a v1 metrics connection.
	Check(SendPacket(listener.peer, {{"type", "welcome"}, {"version", 2}}), "host welcome");
	Json hello;
	Check(listener.Next("hello", hello), "metrics-only hello without descriptors");
	Check(hello == Json({{"type", "hello"}, {"version", 1}, {"frames", false}}),
	      "hello is marked frames:false and carries no pool fields");
	Json metrics;
	Check(SendPacket(listener.peer, SubscribePacket({"game_fps"}, 1000)), "early subscribe");
	Check(listener.Silent("metrics", 150) && hooks.mask == 0 && hooks.samples == 0,
	      "metrics wait until the host accepts the hello");
	Check(SendPacket(listener.peer, {{"type", "accepted"}, {"version", 1}, {"frames", false}}),
	      "host accepts protocol 1");
	Check(SendPacket(listener.peer, SubscribePacket({"shader_compiles", "guest_memory_mb"}, 1000)),
	      "subscribe");
	Check(listener.Next("metrics", metrics), "first metrics immediately");
	Check(metrics["values"].size() == 2 && metrics["values"]["shader_compiles"] == 7 &&
	          metrics["values"]["shader_compiles"].is_number_unsigned() &&
	          metrics["values"]["guest_memory_mb"] == 1024.0,
	      "values for the subscribed keys");
	Check(hooks.mask == (MetricBit(Metric::ShaderCompiles) | MetricBit(Metric::GuestMemoryMb)),
	      "hook sees the key set");
	Check(SendPacket(listener.peer, {{"type", "future.thing"}}), "unknown packet");
	Check(listener.Silent("metrics", 600), "the catalog interval limits the send rate");
	Check(listener.Next("metrics", metrics, 1500), "unknown packet leaves the subscription active");
	// A malformed subscription leaves the old one in force.
	Check(SendPacket(listener.peer, {{"type", "metrics.subscribe"}, {"keys", 3}}), "malformed");
	Check(listener.Next("metrics", metrics, 2500), "malformed subscribe is ignored");
	Check(hooks.mask != 0, "old subscription kept");
	// An empty list stops everything.
	Check(SendPacket(listener.peer, SubscribePacket({}, 1000)), "empty subscribe");
	Check(Wait([&] { return hooks.mask == 0; }), "hook told to stop collecting");
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	while (listener.Next("metrics", metrics, 20)) {
	} // Drain anything sent before the change landed.
	const int samples = hooks.samples;
	Check(listener.Silent("metrics", 1300), "an empty key list sends nothing");
	Check(hooks.samples == samples, "and the source is not read");
	// A resubscribe works on the same connection.
	Check(SendPacket(listener.peer, SubscribePacket({"game_fps"}, 1000)), "resubscribe");
	Check(listener.Next("metrics", metrics, 2500) && metrics["values"].size() == 1,
	      "metrics resume");
	close(listener.peer);
	listener.peer = -1;
	Check(Wait([&] { return hooks.mask == 0; }), "disconnect clears collection");

	// Reconnection starts fresh and works even when the host sends no welcome.
	listener.Accept();
	Check(listener.Next("hello", hello), "reconnected metrics-only hello");
	Check(listener.Silent("metrics", 150), "reconnection has no subscription");
	Check(SendPacket(listener.peer, {{"type", "accepted"}, {"version", 1}, {"frames", false}}),
	      "reconnect accepted");
	Check(SendPacket(listener.peer, SubscribePacket({"game_fps"}, 1000)), "subscribe again");
	Check(listener.Next("metrics", metrics), "metrics after reconnect");
}

int main() {
	TestEnvSelection();
	TestCatalog();
	TestSubscribeParsing();
	TestMetricsMessage();
	TestUnknownTypeLog();
	TestCounterOverlaySplit();
	TestPacerSamplerBaseline();
	TestUnsubscribeStopsMetrics();
	std::puts("SessionMetricsTests passed");
}
