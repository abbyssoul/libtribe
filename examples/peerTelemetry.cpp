/*
*  Copyright 2026 Ivan Ryabov
*
*  Licensed under the Apache License, Version 2.0 (the "License");
*  you may not use this file except in compliance with the License.
*  You may obtain a copy of the License at
*
*      http://www.apache.org/licenses/LICENSE-2.0
*
*  Unless required by applicable law or agreed to in writing, software
*  distributed under the License is distributed on an "AS IS" BASIS,
*  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
*  See the License for the specific language governing permissions and
*  limitations under the License.
*/
#include "peerTelemetry.hpp"

#include <asio/post.hpp>

#include <string_view>
#include <utility>


using namespace Solace;
using namespace tribe;
using namespace tribe::example;


void
tribe::example::writeMetrics(metriq::Writer& out, PeerNumbers const& numbers) {
	using Kind = metriq::Writer::Kind;
	auto const& engine = numbers.engine;
	auto const& total  = engine.counters;
	auto const& socket = numbers.socket;

	out.gauge("members", "{peer}", engine.members);
	out.gauge("suspects", "{peer}", engine.suspects);
	out.gauge("seeds", "{address}", engine.seeds);
	out.gauge("tombstones", "{peer}", engine.tombstones);
	out.gauge("rumors.waiting", "{rumor}", engine.rumorsWaiting);
	out.gauge("health.multiplier", "1", engine.localHealthMultiplier);

	out.total("probes", "{probe}", total.probes);
	out.total("probes.unanswered", "{probe}", total.probesUnanswered);
	out.total("probes.failed", "{probe}", total.probesFailed);
	out.total("probes.late", "{probe}", total.probesLate);
	out.total("requests.ignored", "{request}", total.requestsIgnored);

	std::pair<std::string_view, uint64> const events[] = {
			{"joined", total.joined}, {"suspected", total.suspected}, {"refuted", total.refuted},
			{"died", total.died},     {"left", total.left},           {"released", total.released},
	};
	out.beginMetric("peers", "{peer}", Kind::Total);
	for (auto const& [name, count] : events) {
		out.number({{"event", name}}, count);
	}
	out.endMetric();

	out.total("refuted.self", "{rumor}", total.selfRefuted);
	out.total("joins.sent_on", "{request}", total.joinsSentOn);
	out.total("rumors.displaced", "{rumor}", total.rumorsDisplaced);
	out.total("output.lost", "{message}", total.outputLost);

	out.beginMetric("messages.refused", "{message}", Kind::Total);
	out.number({{"reason", "not_signed"}}, numbers.refused.notSigned);
	out.number({{"reason", "unknown_key"}}, numbers.refused.unknownKey);
	out.number({{"reason", "wrong_signature"}}, numbers.refused.wrongSignature);
	out.number({{"reason", "wrong_time"}}, numbers.refused.wrongTime);
	out.number({{"reason", "misdirected"}}, total.misdirected);
	out.number({{"reason", "not_asked"}}, total.notAsked);
	out.number({{"reason", "from_future"}}, total.fromFuture);
	out.number({{"reason", "undecodable"}}, numbers.refused.undecodable);
	out.endMetric();

	out.beginMetric("datagrams", "{datagram}", Kind::Total);
	out.number({{"direction", "receive"}}, socket.received);
	out.number({{"direction", "send"}}, socket.sent);
	out.endMetric();

	out.beginMetric("system_calls", "{call}", Kind::Total);
	out.number({{"direction", "receive"}}, socket.receiveCalls);
	out.number({{"direction", "send"}}, socket.sendCalls);
	out.endMetric();

	out.beginMetric("datagrams.lost", "{datagram}", Kind::Total);
	if (numbers.kernelDrops) {  // Not all systems tell
		out.number({{"reason", "receive_buffer_full"}}, *numbers.kernelDrops);
	}
	out.number({{"reason", "oversized"}}, socket.oversized);
	out.number({{"reason", "send_buffer_full"}}, socket.sendBufferFull);
	out.number({{"reason", "send_error"}}, socket.sendErrors);
	out.endMetric();

	out.total("receive.errors", "{error}", socket.receiveErrors);
	out.total("log.lost", "{line}", numbers.lostLogLines);
}


metriq::ExporterSettings
PeerTelemetry::settingsFor(metriq::Collector const& collector, metriq::Resource resource, logq::Log& log,
						   asio::io_context& io) {
	return {
			.collector = collector,
			.resource  = std::move(resource),
			.write     = [this](metriq::Writer& out) {
				auto const numbers = [this]() {
					auto const lock = std::scoped_lock{_mutex};
					return _numbers;
				}();
				writeMetrics(out, numbers);
			},
			.report = [&log, collector](std::string_view problem) {
				if (problem.empty()) {
					log.info("Metrics are sent again");
				} else {
					log.warning("Can not send metrics to {}: {}. It is tried again every {} s", collector.name(), problem,
								collector.interval);
				}
			},
			.ask    = [this, &io]() { asio::post(io, [this]() { _exporter.answer(); }); },
			.update = [this]() {
				// If the exporter reads them just now, it gets newer ones next time.
				if (auto const lock = std::unique_lock{_mutex, std::try_to_lock}; lock) {
					_numbers = _read();
				}
			},
	};
}


PeerTelemetry::PeerTelemetry(metriq::Collector const& collector, metriq::Resource resource, logq::Log& log,
							 asio::io_context& io, std::function<PeerNumbers()> read)
	: _read{std::move(read)}
	, _numbers{_read()}
	, _exporter{settingsFor(collector, std::move(resource), log, io)}
	, _thread{[this]() noexcept { _exporter.run(); }}
{}


PeerTelemetry::~PeerTelemetry() {
	{
		auto const lock = std::scoped_lock{_mutex};
		_numbers        = _read();
	}
	_exporter.stop();
	_thread.join();
}
