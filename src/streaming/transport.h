#pragma once

#include "streaming/metrics.h"

#include <thread>

namespace Streaming {
enum class ReceiveResult { Packet, Again, Closed, Invalid };
ReceiveResult ReceivePacket(int socket, Json& packet);
bool SendPacket(int socket, const Json& packet);

class Transport {
public:
	Transport(std::string path, MetricsHooks metrics);

private:
	void Run(std::stop_token stop);

	std::string m_path;
	MetricsHooks m_metrics;
	std::jthread m_worker;
};
} // namespace Streaming
