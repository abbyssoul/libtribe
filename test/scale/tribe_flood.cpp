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
 * libtribe: Load generator for a real peer
 *	@file		test/scale/tribe_flood.cpp
 *	@brief		Sends pings to a running tribe_peer as fast as it can, at a rate, or in one burst, and counts the answers
 ******************************************************************************/
#include "datagramSocket.hpp"

#include "tribe/protocol/seal.hpp"


#include <clime/parser.hpp>
#include <solace/output_utils.hpp>
#include <solace/version.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <thread>


using namespace Solace;
using namespace tribe;
using namespace tribe::example;


namespace /* anonymous */ {

using Clock = std::chrono::steady_clock;

Version const         AppVersion{0, 1, 0};
constexpr std::size_t MaxThreads = 16;
/// How long to wait for answers after the last ping.
constexpr std::chrono::milliseconds LastAnswers{500};


struct Options {
	StringView target{"127.0.0.1:5670"};
	StringView clusterSecret{};
	uint32     clusterId{1};
	uint32     threads{4};
	uint32     seconds{5};
	uint32     rate{0};
	uint32     burst{0};
	uint32     rumors{Gossip::MaxGossipPerPacket};
};


struct ThreadResult {
	uint64 sent{0};
	uint64 answered{0};
	uint64 notSent{0};
	uint64 answersLost{0};  ///< Lost by this program, and not by the peer.
};


/// A signed ping of a stranger: the peer answers it, and does not change its view.
std::size_t
encodePing(Options const& options, uint32 sender, MutableMemoryView dest) {
	PingMessage ping{.seqNo = 1, .origin = {.id = {.low = 0xF0000000U + sender}, .gen = 1}};
	for (uint32 i = 0; i < options.rumors; ++i) {
		static_cast<void>(ping.gossip.push_back(
				GossipItem{GossipKind::Suspect, {.id = {.low = 0xE0000000U + i}, .gen = 1}, {.low = 1}, {}}));
	}

	Seal seal{GroupID{.value = options.clusterId}};
	if (!options.clusterSecret.empty() && !seal.addKey(1, options.clusterSecret.view())) {
		return 0;
	}
	auto const sinceEpoch = std::chrono::system_clock::now().time_since_epoch();
	auto const nowUs      = std::chrono::duration_cast<std::chrono::microseconds>(sinceEpoch).count();
	auto const datagram   = seal.close(ping, static_cast<uint64>(nowUs), dest);

	return datagram ? (*datagram).size() : 0U;
}


class Sender {
public:
	Sender(Options const& options, Address const& target, uint32 index)
		: _socket{_io, target.isIPv6() ? makeIPv6Address({}, 0) : anyAddress(0), SocketSettings{}}
		, _target{target}
		, _pingSize{encodePing(options, index, wrapMemory(_ping.data(), _ping.size()))} {
	}

	ThreadResult run(Options const& options, Clock::time_point start) {
		std::this_thread::sleep_until(start);
		if (options.burst > 0) {
			send(options.burst / options.threads);
		} else {
			sendSteadily(options, start);
		}

		auto const end = Clock::now() + LastAnswers;
		while (Clock::now() < end) {
			if (takeAnswers() == 0) {
				std::this_thread::sleep_for(std::chrono::microseconds{100});
			}
		}

		return ThreadResult{
				.sent        = _socket.counters().sent,
				.answered    = _socket.counters().received,
				.notSent     = _socket.counters().sendBufferFull + _socket.counters().sendErrors,
				.answersLost = _socket.kernelDrops().orElse(0U),
		};
	}

private:
	void sendSteadily(Options const& options, Clock::time_point start) {
		auto const end           = start + std::chrono::seconds{options.seconds};
		auto const ratePerThread = static_cast<float64>(options.rate) / options.threads;
		uint64     asked         = 0;
		for (auto now = Clock::now(); now < end; now = Clock::now()) {
			auto const due = ratePerThread * std::chrono::duration<float64>(now - start).count();
			if (options.rate == 0 || static_cast<float64>(asked) < due) {
				send(BatchPings);
				asked += BatchPings;
			} else if (takeAnswers() == 0) {
				// Spinning would heat the processor and slow the peer down.
				std::this_thread::sleep_for(std::chrono::microseconds{50});
			}
			takeAnswers();
		}
	}

	void send(uint32 count) {
		for (uint32 i = 0; i < count; ++i) {
			auto buffer = _socket.nextDatagram();
			std::copy_n(_ping.data(), _pingSize, static_cast<byte*>(buffer.dataAddress()));
			_socket.enqueue(_target, _pingSize);
		}
		_socket.flush();
	}

	std::size_t takeAnswers() {
		return _socket.receive([](Address const&, MemoryView) {});
	}

	static constexpr uint32 BatchPings = 32;

	asio::io_context                                  _io{};
	DatagramSocket                                    _socket;
	Address                                           _target;
	std::array<byte, DatagramSocket::MaxDatagramSize> _ping{};
	std::size_t                                       _pingSize;
};


char const*
findProblem(Options const& options) noexcept {
	if (options.threads == 0 || options.threads > MaxThreads) {
		return "--threads must be 1 to 16";
	}
	if (options.seconds == 0) {
		return "--seconds must not be 0";
	}
	if (options.burst > 0 && (options.rate > 0 || options.burst < options.threads)) {
		return "--burst must be at least --threads, and excludes --rate";
	}
	if (options.rumors > Gossip::MaxGossipPerPacket) {
		return "--rumors must be 8 or less";
	}

	return nullptr;
}


void
run(Options const& options, Address const& target) {
	std::array<std::thread, MaxThreads>       threads{};
	std::array<ThreadResult, MaxThreads> results{};
	std::atomic<bool>                    failed{false};

	auto const start = Clock::now() + std::chrono::milliseconds{100};
	for (uint32 i = 0; i < options.threads; ++i) {
		threads[i] = std::thread{[&options, &target, &results, &failed, start, i]() {
			try {
				Sender sender{options, target, i};
				results[i] = sender.run(options, start);
			} catch (std::exception const& ex) {
				std::fprintf(stderr, "Sender failed: %s\n", ex.what());
				failed = true;
			}
		}};
	}

	ThreadResult total{};
	for (uint32 i = 0; i < options.threads; ++i) {
		threads[i].join();
		total.sent += results[i].sent;
		total.answered += results[i].answered;
		total.notSent += results[i].notSent;
		total.answersLost += results[i].answersLost;
	}
	if (failed) {
		throw std::runtime_error{"not all senders ran"};
	}

	auto const share = 100.0 * static_cast<float64>(total.answered)
			/ static_cast<float64>(std::max<uint64>(total.sent, 1U));
	if (options.burst > 0) {
		std::printf("burst=%.0f answered=%.0f (%.1f%%)", static_cast<float64>(total.sent),
					static_cast<float64>(total.answered), share);
	} else {
		std::printf("sent/s=%.0f answered/s=%.0f (%.1f%%)", static_cast<float64>(total.sent) / options.seconds,
					static_cast<float64>(total.answered) / options.seconds, share);
	}
	std::printf(" not-sent=%.0f answers-lost-here=%.0f\n", static_cast<float64>(total.notSent),
				static_cast<float64>(total.answersLost));
}

}  // anonymous namespace


int
main(int argc, char const* argv[]) {
	using clime::Parser;

	Options    options{};
	auto const action = Parser{"Send pings to a running tribe_peer and count its answers"}
								.options({
										Parser::printHelp(),
										Parser::printVersion("tribe_flood", AppVersion),
										{{"t", "target"}, "Peer to send to, ip:port (default: 127.0.0.1:5670)",
										 &options.target},
										{{"g", "cluster-id"}, "Cluster of the peer (default: 1)", &options.clusterId},
										{{"K", "cluster-secret"}, "Secret of the cluster, if it has one",
										 &options.clusterSecret},
										{{"j", "threads"}, "Senders, each with a socket (default: 4)", &options.threads},
										{{"s", "seconds"}, "Time to send (default: 5)", &options.seconds},
										{{"r", "rate"}, "Pings per second of all senders (0 = all they can)",
										 &options.rate},
										{{"b", "burst"}, "Send this many pings at once, and nothing else",
										 &options.burst},
										{{"m", "rumors"}, "Rumors in each ping (default: 8)", &options.rumors},
								})
								.parseDetailed(argc, argv);
	if (!action) {
		auto const& error = action.getError();
		if (!error.cause) {
			return EXIT_SUCCESS;
		}
		std::cerr << "Invalid argument at index " << error.index << ": " << error.cause << '\n';

		return EXIT_FAILURE;
	}

	auto const target = tryParseAddress(options.target);
	if (!target) {
		std::cerr << "Invalid --target: " << target.getError() << '\n';

		return EXIT_FAILURE;
	}
	if (auto const problem = findProblem(options); problem) {
		std::cerr << problem << '\n';

		return EXIT_FAILURE;
	}

	try {
		run(options, *target);
	} catch (std::exception const& ex) {
		std::cerr << "Failed: " << ex.what() << '\n';

		return EXIT_FAILURE;
	}

	return EXIT_SUCCESS;
}
