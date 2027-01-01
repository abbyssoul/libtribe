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
 * libtribe Unit Test Suite
 *	@file		test/test_scale.cpp
 *	@brief		Clusters with many times more nodes than a view holds
 ******************************************************************************/
#include "scale/scaleSimulation.hpp"

#include <gtest/gtest.h>

#include <vector>


using namespace tribe;
using namespace tribe::scale;
using namespace Solace;


namespace /* anonymous */ {

/// Faster timers than the defaults, so that less time has to be simulated.
MembershipSettings
fastMembership() noexcept {
	return MembershipSettings{.maxPeers = 8, .targetPeers = 6, .probeIntervalMs = 300, .ackTimeoutMs = 100};
}

}  // anonymous namespace


TEST(TestScale, resultsDoNotDependOnTheNumberOfThreads) {
	auto settings = SimulationSettings{
			.nodes           = 200,
			.joinMs          = 2000,
			.minDelayMs      = 10,
			.maxDelayMs      = 60,
			.loss            = 0.02,
			.kill            = 0.05,
			.killAtMs        = 5000,
			.churn           = 0.01,
			.churnFromMs     = 5000,
			.partition       = 0.3,
			.partitionFromMs = 8000,
			.partitionMs     = 2000,
			.receiveRate     = 200,
			.receiveQueue    = 5,
			.membership      = fastMembership(),
	};
	auto const run = [&settings](uint32 threads) {
		settings.threads = threads;
		ScaleSimulation simulation{settings};
		simulation.runUntil(4000);
		static_cast<void>(simulation.report());
		simulation.runUntil(15000);

		return simulation.report();
	};

	auto const single = run(1);
	EXPECT_GT(single.messages, 0U);
	EXPECT_GT(single.lost, 0U);
	EXPECT_GT(single.deathsFound, 0U);
	EXPECT_EQ(single, run(2));
	EXPECT_EQ(single, run(3));

	settings.seed = 43;
	EXPECT_NE(single, run(1));
}


TEST(TestScale, thousandNodesFormOneClusterAndFindTheDead) {
	ScaleSimulation simulation{SimulationSettings{
			.nodes      = 1000,
			.threads    = 2,
			.joinMs     = 3000,
			.kill       = 0.02,
			.killAtMs   = 10000,
			.membership = fastMembership(),
	}};

	simulation.runUntil(9990);
	auto const before = simulation.report();
	EXPECT_EQ(1000U, before.up);
	EXPECT_EQ(1000U, before.joined);
	EXPECT_EQ(1000U, before.largestComponent);
	EXPECT_EQ(0U, before.deadLinks);
	EXPECT_EQ(0U, before.lost + before.dropped);

	simulation.runUntil(40000);
	auto const after = simulation.report();
	EXPECT_EQ(980U, after.up);
	EXPECT_EQ(980U, after.largestComponent);
	EXPECT_EQ(0U, after.deadLinks);
	EXPECT_GT(after.deathsFound, 0U);
	EXPECT_EQ(0U, after.falseDeaths);
	EXPECT_LE(after.medianDeathMs, after.slowestDeathsMs);
}


// With a view of 32 of 600 nodes, few of a node's own peers hold the same dead one. So gossip reaches few holders.
TEST(TestScale, holdersOfADeadNodeTellEachOther) {
	auto membership        = fastMembership();
	membership.maxPeers    = 32;
	membership.targetPeers = 24;
	ScaleSimulation simulation{SimulationSettings{
			.nodes      = 600,
			.threads    = 4,
			.joinMs     = 2000,
			.kill       = 0.02,
			.killAtMs   = 15000,  // A round of probes takes 10 s. Then they know each other.
			.membership = membership,
	}};

	simulation.runUntil(14990);
	static_cast<void>(simulation.report());
	simulation.runUntil(22000);
	auto const after = simulation.report();
	// 7 s after the deaths, one link in 3,000 led to a dead node, and one in 100 when only gossip told of them.
	EXPECT_LE(after.deadLinks, after.links / 500U);
	EXPECT_GT(after.deathsFound, 0U);
	EXPECT_EQ(0U, after.falseDeaths);
}


TEST(TestScale, smallClustersWithSeveralEntryPointsDoNotSplit) {
	for (uint32 seed = 1; seed <= 20; ++seed) {
		ScaleSimulation simulation{SimulationSettings{
				.nodes      = 30,
				.bootstraps = 5,
				.threads    = 1,
				.seed       = seed,
				.joinMs     = 1000,
				.membership = {.maxPeers = 8, .targetPeers = 6},
		}};
		simulation.runUntil(20000);
		EXPECT_EQ(30U, simulation.report().largestComponent) << "seed " << seed;
	}
}


TEST(TestScale, partitionKeepsNodesApart) {
	auto settings = SimulationSettings{
			.nodes       = 200,
			.threads     = 1,
			.joinMs      = 1000,
			.partition   = 0.5,
			.partitionMs = 5000,
			.membership  = fastMembership(),
	};
	{
		ScaleSimulation simulation{settings};
		simulation.runUntil(5000);
		auto const report = simulation.report();
		EXPECT_LT(report.largestComponent, 150U);
		EXPECT_GT(report.lost, 0U);
	}

	settings.partitionMs = 0;
	ScaleSimulation simulation{settings};
	simulation.runUntil(5000);
	EXPECT_EQ(200U, simulation.report().largestComponent);
}


TEST(TestScale, slowNodesDropWhatDoesNotFitIntoTheirQueue) {
	auto settings = SimulationSettings{
			.nodes        = 300,
			.bootstraps   = 1,
			.threads      = 1,
			.joinMs       = 0,
			.receiveRate  = 1000,
			.receiveQueue = 10,
			.membership   = fastMembership(),
	};
	{
		// 299 nodes ask in the same step. Ten datagrams are handled, ten can wait.
		ScaleSimulation simulation{settings};
		simulation.runUntil(20);
		EXPECT_EQ(299U - 20U, simulation.report().dropped);
	}

	settings.receiveQueue = 1000;
	ScaleSimulation simulation{settings};
	simulation.runUntil(20);
	EXPECT_EQ(0U, simulation.report().dropped);
}


TEST(TestScale, nodesOfASlowComputerLoseDatagramsUntilItIsFastAgain) {
	auto settings = SimulationSettings{
			.nodes        = 300,
			.joinMs       = 2000,
			.shared       = 0.4,
			.slowRate     = 5,  // At rest, a node receives and sends 13 each second with these timers.
			.sharedWaitMs = 100,
			.slowFromMs   = 10000,
			.slowMs       = 5000,
			.membership   = fastMembership(),
	};
	auto const run = [&settings](uint32 threads) {
		settings.threads = threads;
		ScaleSimulation     simulation{settings};
		std::vector<Report> reports;
		for (TimestampMs const end : {10000U, 15000U, 40000U, 50000U}) {
			simulation.runUntil(end);
			reports.push_back(simulation.report());
		}

		return reports;
	};

	auto const reports = run(1);
	EXPECT_EQ(0U, reports[0].dropped);
	EXPECT_GT(reports[1].dropped, 0U);
	EXPECT_EQ(0U, reports[3].dropped);
	EXPECT_EQ(0U, reports[3].falseDeaths);
	EXPECT_EQ(300U, reports[3].largestComponent);
	EXPECT_EQ(reports, run(3));
}


TEST(TestScale, delaysLeaveNoOneSidedLinksAndNoStorm) {
	struct Delays {
		TimestampMs shortest;
		TimestampMs longest;
	};

	// With 10 ms, few answers find a full table. With 50 ms, 37% of the links were one-sided once.
	for (auto const delays : {Delays{50, 50}, Delays{10, 100}}) {
		ScaleSimulation simulation{SimulationSettings{
				.nodes      = 300,
				.threads    = 4,
				.joinMs     = 2000,
				.minDelayMs = delays.shortest,
				.maxDelayMs = delays.longest,
				// Without the check at an entry point, which makes a node join another one now and then.
				.membership = {.probeIntervalMs = 500, .ackTimeoutMs = 300, .bootstrapCheckMs = 0},
		}};

		simulation.runUntil(10000);
		auto const joining = simulation.report();
		EXPECT_EQ(300U, joining.joined);
		EXPECT_EQ(300U, joining.largestComponent);
		EXPECT_LE(joining.oneSidedLinks, joining.links / 100U) << "up to " << delays.longest << " ms";
		EXPECT_LT(joining.joinMessages, 300U * 60U);

		// A ping finds the last ones: one round of up to 16 peers takes 8 s.
		simulation.runUntil(20000);
		static_cast<void>(simulation.report());

		// Only one probe and one answer for each interval are left.
		simulation.runUntil(23000);
		auto const settled = simulation.report();
		EXPECT_EQ(0U, settled.oneSidedLinks) << "up to " << delays.longest << " ms";
		EXPECT_EQ(0U, settled.joinMessages);
		EXPECT_LE(settled.messages, 300U * 13U);
		EXPECT_EQ(0U, settled.falseDeaths);
	}
}
