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
 * libtribe Scale Simulation
 *	@file		test/scale/tribe_sim.cpp
 *	@brief		Command to run large simulated clusters by hand
 ******************************************************************************/
#include "scaleSimulation.hpp"

#include <clime/parser.hpp>
#include <solace/output_utils.hpp>
#include <solace/version.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>


using namespace Solace;
using namespace tribe;
using namespace tribe::scale;


namespace /* anonymous */ {

Version const AppVersion{0, 1, 0};

/// Times on the command line are in seconds.
struct Options {
	SimulationSettings simulation{};
	uint32             seconds{60};
	uint32             reportEvery{30};
	uint32             joinSeconds{10};
	uint32             killAt{30};
	uint32             churnFrom{30};
	uint32             partitionAt{30};
	uint32             partitionSeconds{30};
	uint32             delayMs{10};
	uint32             maxDelayMs{0};
	uint32             replaySeconds{30};
	uint32             slowAt{30};
	uint32             slowSeconds{30};
	uint32             sharedWaitMs{500};
};


char const*
findProblem(Options const& options) noexcept {
	auto const& simulation = options.simulation;
	auto const  isShare    = [](float64 value) noexcept { return value >= 0 && value <= 1; };

	if (simulation.bootstraps == 0) {
		return "--bootstraps must not be 0";
	}
	if (simulation.nodes <= simulation.bootstraps || simulation.nodes > ScaleSimulation::MaxNodes) {
		return "--nodes must be more than --bootstraps, and 16777216 at most";
	}
	if (options.seconds == 0 || options.reportEvery == 0) {
		return "--seconds and --every must not be 0";
	}
	if (options.delayMs < ScaleSimulation::StepMs || options.maxDelayMs < options.delayMs
		|| options.maxDelayMs > 10000) {
		return "--delay-ms must be 10 or more, and --max-delay-ms between it and 10000";
	}
	if (!isShare(simulation.replay) || options.replaySeconds > 600) {
		return "--replay is a share between 0 and 1, and --replay-seconds 600 at most";
	}
	if (!isShare(simulation.loss) || !isShare(simulation.kill) || !isShare(simulation.churn)
		|| !isShare(simulation.partition) || !isShare(simulation.shared)) {
		return "--loss, --kill, --churn, --partition and --shared are shares between 0 and 1";
	}
	if (!(simulation.shared > 0) && (simulation.sharedRate > 0 || simulation.slowRate > 0)) {
		return "--shared-rate and --slow-rate have no effect without --shared";
	}
	if (options.sharedWaitMs > 5000) {
		return "--shared-wait-ms must be 5000 or less";
	}
	if (simulation.receiveRate == 0 && simulation.receiveQueue > 0) {
		return "--receive-queue has no effect without --receive-rate";
	}
	if (simulation.membership.maxPeers == 0) {
		return "--max-peers must not be 0";
	}

	return nullptr;
}


void
printHeader() {
	std::printf("%5s %8s %8s %8s %6s %7s %7s %6s %7s %6s %7s %8s %6s %7s %8s %7s %6s %6s\n",
				"time", "up", "joined", "largest", "peers", "dead-l%", "1-side%", "msg/s", "bytes/s", "join/s",
				"lost%", "dropped", "old%", "busiest", "deaths", "false", "p50-s", "p99-s");
}


float64
percent(uint64 part, uint64 all) noexcept {
	return (all > 0) ? 100.0 * static_cast<float64>(part) / static_cast<float64>(all) : 0.0;
}


void
print(Report const& report) {
	auto const up      = static_cast<float64>(std::max<uint64>(report.up, 1U));
	auto const seconds = static_cast<float64>(report.windowMs) / 1000.0;
	auto const rate    = [up, seconds](uint64 count) { return static_cast<float64>(count) / seconds / up; };

	std::printf("%5.0f %8llu %8llu %8llu %6.2f %7.2f %7.2f %6.2f %7.0f %6.2f %7.2f %8llu "
				"%6.1f %7.0f %8llu %7llu %6.1f %6.1f\n",
				static_cast<float64>(report.nowMs) / 1000.0,
				static_cast<unsigned long long>(report.up),                // NOLINT(runtime/int): for printf
				static_cast<unsigned long long>(report.joined),            // NOLINT(runtime/int)
				static_cast<unsigned long long>(report.largestComponent),  // NOLINT(runtime/int)
				static_cast<float64>(report.links) / up,
				percent(report.deadLinks, report.links),
				percent(report.oneSidedLinks, report.links),
				rate(report.messages), rate(report.bytes), rate(report.joinMessages),
				percent(report.lost, report.messages),
				static_cast<unsigned long long>(report.dropped),           // NOLINT(runtime/int)
				percent(report.oldNews, report.rumors),
				static_cast<float64>(report.busiest) / seconds,
				static_cast<unsigned long long>(report.deathsFound),       // NOLINT(runtime/int)
				static_cast<unsigned long long>(report.falseDeaths),       // NOLINT(runtime/int)
				static_cast<float64>(report.medianDeathMs) / 1000.0,
				static_cast<float64>(report.slowestDeathsMs) / 1000.0);
	std::fflush(stdout);
}


int
run(Options const& options) {
	auto const started = std::chrono::steady_clock::now();

	ScaleSimulation simulation{options.simulation};
	printHeader();
	for (uint64 at = 0; at < options.seconds;) {
		at = std::min<uint64>(at + options.reportEvery, options.seconds);
		simulation.runUntil(at * 1000U);
		print(simulation.report());
	}

	auto const elapsed = std::chrono::duration<float64>(std::chrono::steady_clock::now() - started);
	std::printf("Took %.1f s\n", elapsed.count());

	return EXIT_SUCCESS;
}

}  // anonymous namespace


int
main(int argc, char const* argv[]) {
	using clime::Parser;

	Options options{};
	auto&   simulation = options.simulation;
	auto&   membership = simulation.membership;

	auto const action = Parser{"Simulate a large cluster of TribeEngines. The same options give the same results"}
			.options({
					Parser::printHelp(),
					Parser::printVersion("tribe_sim", AppVersion),
					{{"n", "nodes"}, "Nodes in the cluster (default: 1000)", &simulation.nodes},
					{{"t", "seconds"}, "Simulated seconds to run (default: 60)", &options.seconds},
					{{"e", "every"}, "Seconds between reports (default: 30)", &options.reportEvery},
					{{"T", "threads"}, "Threads, no effect on the results (default: 0, one for each core)",
					 &simulation.threads},
					{{"S", "seed"}, "Seed of everything random (default: 42)", &simulation.seed},
					{{"b", "bootstraps"}, "Entry points that all nodes know (default: 4)", &simulation.bootstraps},
					{{"j", "join-seconds"}, "Nodes start within this time (default: 10)", &options.joinSeconds},
					{{"d", "delay-ms"}, "Time a datagram takes (default: 10)", &options.delayMs},
					{{"D", "max-delay-ms"}, "Longest time, if it varies", &options.maxDelayMs},
					{{"E", "clock-error-ms"}, "How far each clock may be ahead or behind (default: 0)", &simulation.maxClockErrorMs},
					{{"R", "replay"}, "Share of the datagrams that are recorded and sent again", &simulation.replay},
					{{"W", "replay-seconds"}, "They come again within this time (default: 30)", &options.replaySeconds},
					{{"l", "loss"}, "Share of the datagrams that get lost, such as 0.01", &simulation.loss},
					{{"k", "kill"}, "Share of the nodes that die at once", &simulation.kill},
					{{"K", "kill-at"}, "When they die, in seconds (default: 30)", &options.killAt},
					{{"c", "churn"}, "Share of the nodes that die or return each second", &simulation.churn},
					{{"C", "churn-from"}, "When that starts, in seconds (default: 30)", &options.churnFrom},
					{{"p", "partition"}, "Share of the nodes cut off from the others", &simulation.partition},
					{{"P", "partition-at"}, "When that starts, in seconds (default: 30)", &options.partitionAt},
					{{"L", "partition-seconds"}, "How long it lasts (default: 30)", &options.partitionSeconds},
					{{"r", "receive-rate"}, "Datagrams a node handles each second (default: 0, no limit)",
					 &simulation.receiveRate},
					{{"q", "receive-queue"}, "Datagrams that can wait at a node with a limit",
					 &simulation.receiveQueue},
					{{"H", "shared"}, "Share of the nodes that run on one computer, and share its time", &simulation.shared},
					{{"N", "shared-rate"}, "Datagrams it handles each second for each of them (default: 0, no limit)",
					 &simulation.sharedRate},
					{{"O", "slow-rate"}, "The same, while it is slow (default: 0, never slow)", &simulation.slowRate},
					{{"F", "slow-at"}, "When it gets slow, in seconds (default: 30)", &options.slowAt},
					{{"G", "slow-seconds"}, "How long it stays slow (default: 30)", &options.slowSeconds},
					{{"Q", "shared-wait-ms"}, "Longest time that datagrams wait there (default: 500)",
					 &options.sharedWaitMs},
					{{"x", "max-peers"}, "Largest view of a node (default: 16)", &membership.maxPeers},
					{{"y", "target-peers"}, "Peers a node looks for (default: 12)", &membership.targetPeers},
					{{"u", "max-splits"}, "Newcomers a full node takes in each second (default: 50)",
					 &membership.maxSplitsPerSecond},
					{{"s", "max-seeds"}, "Seeds a node keeps (default: 32)", &membership.maxSeeds},
					{{"i", "probe-interval-ms"}, "Time between probes (default: 1000)", &membership.probeIntervalMs},
					{{"a", "ack-timeout-ms"}, "Time to answer a probe (default: 500)", &membership.ackTimeoutMs},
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

	options.maxDelayMs = (options.maxDelayMs > 0) ? options.maxDelayMs : options.delayMs;
	if (auto const* problem = findProblem(options)) {
		std::cerr << problem << '\n';

		return EXIT_FAILURE;
	}

	simulation.joinMs          = TimestampMs{options.joinSeconds} * 1000U;
	simulation.killAtMs        = TimestampMs{options.killAt} * 1000U;
	simulation.churnFromMs     = TimestampMs{options.churnFrom} * 1000U;
	simulation.partitionFromMs = TimestampMs{options.partitionAt} * 1000U;
	simulation.partitionMs     = (simulation.partition > 0) ? TimestampMs{options.partitionSeconds} * 1000U : 0U;
	simulation.replayMs        = (simulation.replay > 0) ? TimestampMs{options.replaySeconds} * 1000U : 0U;
	simulation.slowFromMs      = TimestampMs{options.slowAt} * 1000U;
	simulation.slowMs          = (simulation.slowRate > 0) ? TimestampMs{options.slowSeconds} * 1000U : 0U;
	simulation.sharedWaitMs    = (simulation.shared > 0) ? options.sharedWaitMs : 0U;
	simulation.minDelayMs      = options.delayMs;
	simulation.maxDelayMs      = options.maxDelayMs;

	try {
		return run(options);
	} catch (std::exception const& ex) {
		std::cerr << "Fatal error: " << ex.what() << '\n';

		return EXIT_FAILURE;
	}
}
