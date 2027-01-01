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
/*******************************************************************************
 * libtribe Example: metrics of a peer for a collector
 *	@file		examples/peerTelemetry.hpp
 *	@brief		Which numbers of a peer are sent. How they are sent is the work of libmetriq.
 ******************************************************************************/
#pragma once
#ifndef TRIBE_EXAMPLES_PEERTELEMETRY_HPP
#define TRIBE_EXAMPLES_PEERTELEMETRY_HPP

#include "datagramSocket.hpp"

#include "tribe/protocol/seal.hpp"
#include "tribe/tribe.hpp"

#include <logq/log.hpp>
#include <metriq/exporter.hpp>
#include <solace/optional.hpp>
#include <solace/types.hpp>

#include <asio/io_context.hpp>

#include <functional>
#include <mutex>
#include <thread>


namespace tribe::example {

/// All numbers of a peer at one time.
struct PeerNumbers {
	EngineStats                      engine{};
	SocketCounters                   socket{};
	Solace::Optional<Solace::uint32> kernelDrops{};
	tribe::Seal::Counters            refused{};
	Solace::uint64                   lostLogLines{0};
};


/// Add all metrics of a peer to a request.
void
writeMetrics(metriq::Writer& out, PeerNumbers const& numbers);


/**
 * Sends the numbers of a peer to a collector, from a thread of its own. The thread that drives the engine only copies its
 * numbers once a second, and never waits: neither for the collector nor for that thread.
 */
class PeerTelemetry {
public:
	/// @param io Runs the peer. It has to outlive this.
	/// @param read Called by the thread that runs @p io.
	/// @throws std::system_error If there can not be a thread.
	PeerTelemetry(metriq::Collector const& collector, metriq::Resource resource, logq::Log& log, asio::io_context& io,
				  std::function<PeerNumbers()> read);

	/// Send the last numbers, which takes two seconds at most. The IO context must not run any more.
	~PeerTelemetry();

	PeerTelemetry(PeerTelemetry const&) = delete;
	PeerTelemetry& operator= (PeerTelemetry const&) = delete;

private:
	metriq::ExporterSettings settingsFor(metriq::Collector const& collector, metriq::Resource resource, logq::Log& log,
										 asio::io_context& io);

	std::function<PeerNumbers()> _read;
	std::mutex                   _mutex{};    ///< For the numbers. Only the thread of the exporter waits for it.
	PeerNumbers                  _numbers{};
	metriq::Exporter             _exporter;
	std::thread                  _thread;
};

}  // End of namespace tribe::example
#endif  // TRIBE_EXAMPLES_PEERTELEMETRY_HPP
