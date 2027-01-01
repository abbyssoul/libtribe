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
 *	@file		test/scale/scaleSimulation.hpp
 *	@brief		Many TribeEngines in one process, on all cores, with real datagrams
 ******************************************************************************/
#pragma once
#ifndef TRIBE_TEST_SCALE_SCALESIMULATION_HPP
#define TRIBE_TEST_SCALE_SCALESIMULATION_HPP

#include "tribe/tribe.hpp"

#include <solace/memoryManager.hpp>
#include <solace/types.hpp>

#include <cstddef>
#include <vector>


namespace tribe::scale {

/// What happens to the cluster, and when. Shares are between 0 and 1.
struct SimulationSettings {
	Solace::uint32 nodes{1000};     ///< The first @c bootstraps of them are the entry points.
	Solace::uint32 bootstraps{4};   ///< Bootstrap addresses that every node knows.
	Solace::uint32 threads{0};      ///< Does not change the results. 0: one for each core.
	Solace::uint64 seed{42};
	TimestampMs    joinMs{10000};   ///< Nodes start at random times within this time.

	TimestampMs     minDelayMs{10};  ///< Each datagram takes a random time between these two.
	TimestampMs     maxDelayMs{10};
	Solace::uint32  maxClockErrorMs{0};  ///< Each clock is ahead or behind by up to this.
	Solace::float64 replay{0};       ///< Share of the datagrams that somebody records, and sends again once.
	TimestampMs     replayMs{0};     ///< They come again at a random time within this.
	Solace::float64 loss{0};         ///< Share of the datagrams that get lost.

	Solace::float64 kill{0};         ///< Share of the nodes that die at the same moment, at killAtMs.
	TimestampMs     killAtMs{0};

	Solace::float64 churn{0};        ///< Share of the nodes that die or come back each second, from churnFromMs on.
	TimestampMs     churnFromMs{0};

	Solace::float64 partition{0};    ///< Share of the nodes cut off from the others, from partitionFromMs on.
	TimestampMs     partitionFromMs{0};
	TimestampMs     partitionMs{0};  ///< How long the partition lasts.

	Solace::uint32 receiveRate{0};   ///< Datagrams a node can handle each second. 0: no limit.
	Solace::uint32 receiveQueue{0};  ///< Datagrams that can wait in a socket when receiveRate is set.

	// One computer that runs many nodes, which share its time. It handles what its nodes receive and send.
	Solace::float64 shared{0};        ///< Share of the nodes that run on it. Entry points do not.
	Solace::float64 sharedRate{0};    ///< Datagrams it can handle each second for each of its nodes. 0: no limit.
	Solace::float64 slowRate{0};      ///< The same, while it is slow.
	TimestampMs     sharedWaitMs{0};  ///< Datagrams wait for this time at most. What would wait longer is lost.
	TimestampMs     slowFromMs{0};
	TimestampMs     slowMs{0};        ///< How long it is slow.

	MembershipSettings membership{};
};


/// State of the cluster, and what happened since the previous report.
struct Report {
	TimestampMs nowMs{0};

	// State
	Solace::uint64 up{0};                ///< Nodes that run.
	Solace::uint64 joined{0};            ///< Of these, nodes with at least one peer.
	Solace::uint64 largestComponent{0};  ///< Running nodes that are connected to each other.
	Solace::uint64 links{0};             ///< Entries in the active views of running nodes.
	Solace::uint64 deadLinks{0};         ///< Of these, entries of nodes that do not run.
	Solace::uint64 oneSidedLinks{0};     ///< Of these, entries of running nodes that do not hold the other side.
	Solace::uint64 tombstones{0};

	// Since the previous report
	TimestampMs    windowMs{0};
	Solace::uint64 messages{0};         ///< Datagrams sent.
	Solace::uint64 joinMessages{0};     ///< Of these, requests to join and their answers.
	Solace::uint64 bytes{0};            ///< Sent, with the headers of UDP, IPv4 and Ethernet.
	Solace::uint64 lost{0};             ///< Lost on the way, also because of a partition.
	Solace::uint64 dropped{0};          ///< Arrived, but the queue of the socket was full.
	Solace::uint64 busiest{0};          ///< Datagrams that arrived at the node with the most.
	Solace::uint64 rumors{0};           ///< Gossip items sent.
	Solace::uint64 oldNews{0};          ///< Of these, about nodes that died more than a minute ago.
	Solace::uint64 deathsFound{0};      ///< Times that a node declared a dead peer dead.
	Solace::uint64 falseDeaths{0};      ///< Times that a node declared a running peer dead.
	TimestampMs    medianDeathMs{0};    ///< Time from the death of a peer until it was found.
	TimestampMs    slowestDeathsMs{0};  ///< The same, for the 99th percentile.

	bool operator== (Report const&) const noexcept = default;
};


/**
 * A cluster of TribeEngines that exchange datagrams in the real wire format.
 *
 * Time advances in steps of StepMs. In a step, every node first handles what arrived and then its timers. What it sends
 * arrives in a later step, so nodes do not depend on each other within a step and can be divided among threads. Order and
 * chance depend on the nodes only: the same settings give the same reports, for any number of threads.
 */
class ScaleSimulation {
public:
	static constexpr TimestampMs    StepMs   = 10;
	static constexpr Solace::uint32 MaxNodes = 1U << 24U;

	explicit ScaleSimulation(SimulationSettings const& settings);

	ScaleSimulation(ScaleSimulation const&) = delete;
	ScaleSimulation& operator= (ScaleSimulation const&) = delete;

	/// Advance the cluster until @p endMs. The threads only live as long as this call.
	void runUntil(TimestampMs endMs);

	/// Look at the cluster, and start counting anew.
	[[nodiscard]] Report report();

private:
	using Bytes = std::vector<Solace::byte>;

	/// In front of each datagram in a mailbox.
	struct Header {
		Solace::uint32 to{0};
		Solace::uint32 from{0};
		Solace::uint32 number{0};  ///< Of the datagrams of this sender.
		Solace::uint32 size{0};
	};

	struct Mail {
		Header              header{};
		Solace::uint32      turn{0};  ///< Random, so that no sender is always the first.
		Solace::byte const* payload{nullptr};
	};

	struct Node {
		TribeEngine    engine{};
		TimestampMs    downSinceMs{0};
		Solace::uint64 random{0};
		Solace::uint64 firstGeneration{0};  ///< Of the running process.
		Solace::uint32 sent{0};
		Solace::uint64 lastStamp{0};
		bool           up{false};
		bool           cutOff{false};       ///< On the smaller side of a partition.
		bool           shares{false};       ///< Runs on the computer with many nodes.
	};

	/// Counters of one thread, on cache lines of their own.
	struct alignas(64) Counters {
		Report                   sums{};
		std::vector<TimestampMs> deathTimes{};
		Solace::uint64           sharedWork{0};  ///< Datagrams for the shared computer, since the last step.
	};

	/// Everything that only one thread uses.
	struct Worker {
		Solace::uint32    first{0};
		Solace::uint32    last{0};
		Counters          counters{};
		std::vector<Mail> arrived{};
		Bytes             waiting{};      ///< Datagrams in the queues of sockets, ordered by receiver.
		Bytes             nextWaiting{};
	};

	Bytes& mailbox(std::size_t sender, std::size_t receiver, std::size_t slot) noexcept {
		return _mail[(((sender * _workers.size()) + receiver) * _slots) + slot];
	}

	std::size_t workerOf(Solace::uint32 node) const noexcept { return node / _nodesPerWorker; }
	bool partitioned() const noexcept;
	Solace::uint64 random() noexcept;

	/// Start and stop nodes. Runs while no thread works.
	void beginStep();
	/// How long datagrams wait in the shared computer now, and how many are lost.
	void updateSharedComputer() noexcept;
	/// Steps that a datagram waits in the shared computer, or nothing if it is lost there.
	Solace::Optional<Solace::uint64> passSharedComputer(std::size_t workerIndex, Node& node) noexcept;
	/// Milliseconds since 1970, as the clock of this node tells.
	Solace::uint64 clockOf(Solace::uint32 index) const noexcept;
	void startNode(Solace::uint32 index);
	void stopNode(Solace::uint32 index) noexcept;

	void work(std::size_t workerIndex);
	void collectMail(std::size_t workerIndex);
	std::size_t handleMail(std::size_t workerIndex, Solace::uint32 index, std::size_t position);
	void execute(std::size_t workerIndex, Solace::uint32 index, StepOutput const& output);
	void send(std::size_t workerIndex, Solace::uint32 index, SendDatagram const& datagram);

private:
	SimulationSettings          _settings;
	Solace::MemoryManager       _memory;  ///< Of the engines. Has to outlive them.
	std::vector<Node>           _nodes;
	std::vector<TimestampMs>    _due;      ///< Next deadline of each node.
	std::vector<Solace::uint32> _arrivals;  ///< Datagrams that arrived at each node since the last report.
	std::vector<Worker>         _workers;
	std::vector<Bytes>          _mail;     ///< By sending worker, receiving worker and slot of the arrival.
	std::vector<Solace::uint32> _joinOrder;
	std::vector<TimestampMs>    _joinAt;

	std::size_t     _slots{0};
	Solace::uint32  _nodesPerWorker{0};
	Solace::uint64  _random{0};
	Solace::uint64  _step{0};
	std::size_t     _started{0};
	Solace::float64 _churnDue{0};
	TimestampMs     _reportedAtMs{0};

	// Of the shared computer. They only change between steps.
	Solace::uint32  _sharing{0};         ///< Nodes that run on it.
	Solace::float64 _sharedBacklog{0};   ///< Datagrams that wait.
	Solace::float64 _sharedLoss{0};      ///< Share of the datagrams that find no place.
	Solace::uint64  _sharedWaitSteps{0};
	bool            _killed{false};
};

}  // End of namespace tribe::scale
#endif  // TRIBE_TEST_SCALE_SCALESIMULATION_HPP
