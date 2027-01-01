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
 *	@file		test/test_simulator.cpp
 *	@brief		Deterministic discrete-event simulator for multi-node partial-view SWIM
 ******************************************************************************/
#include "tribe/protocol/messageParser.hpp"
#include "tribe/protocol/messageWriter.hpp"
#include "tribe/tribe.hpp"

#include <solace/byteBuffer.hpp>

#include <gtest/gtest.h>

#include <deque>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>


using namespace tribe;
using namespace Solace;


namespace /* anonymous */ {

struct InFlightPacket {
	TimestampMs                        deliverAtMs{0};
	uint64                             order{0};
	Address                            src{};
	Address                            dst{};
	ByteBuffer<Gossip::MaxMessageSize> payload{};

	bool operator> (InFlightPacket const& rhs) const noexcept {
		if (deliverAtMs != rhs.deliverAtMs) {
			return deliverAtMs > rhs.deliverAtMs;
		}

		return order > rhs.order;
	}
};

struct SimNode {
	uint32      id{0};
	Address     addr{};
	TribeEngine engine{};
	bool        crashed{false};
	TimestampMs pausedUntilMs{0};
	uint32      selfRefutations{0};
	uint32      deadEvents{0};
};


class ClusterSimulator {
public:
	explicit ClusterSimulator(GroupID cluster = GroupID{.value = 1})
		: _cluster{cluster}
	{}

	SimNode& addNode(uint32 id, MembershipSettings settings, uint64 seed) {
		settings.clusterId = _cluster;
		auto const addr    = makeIPv4Address(10, 0, static_cast<uint8>(id / 250U), static_cast<uint8>(1U + (id % 250U)),
											 static_cast<uint16>(5670U + id));
		auto engine = makeTribeEngine(NodeInfo{.id = {id}, .gen = 1}, addr, settings, seed).unwrap();
		_nodes.push_back(SimNode{.id = id, .addr = addr, .engine = mv(engine)});
		_addrToIdx[addr] = _nodes.size() - 1;

		return _nodes.back();
	}

	SimNode& node(std::size_t idx) { return _nodes[idx]; }

	/// Gracefully leave on a node, then replace its engine with a freshly restarted process.
	void restartNode(std::size_t idx,
					 MembershipSettings settings,
					 uint32 startGen,
					 uint64 rngSeed,
					 bool sendLeave = true) {
		auto& n = _nodes[idx];
		if (sendLeave && !n.crashed) {
			auto const out = n.engine.leave(_nowMs).unwrap();
			processOutput(n, out, 10);
		}
		settings.clusterId = _cluster;
		n.engine           = makeTribeEngine(NodeInfo{.id = {n.id}, .gen = startGen}, n.addr, settings, rngSeed)
									 .unwrap();
		n.crashed          = false;
		n.pausedUntilMs    = 0;
	}

	TimestampMs nowMs() const noexcept { return _nowMs; }

	void blockLink(uint32 fromId, uint32 toId) {
		_blockedLinks.insert(linkKey(fromId, toId));
	}

	void unblockLink(uint32 fromId, uint32 toId) {
		_blockedLinks.erase(linkKey(fromId, toId));
	}

	void runUntil(TimestampMs endTimeMs, TimestampMs latencyMs = 10) {
		uint32 stalled = 0;
		while (_nowMs <= endTimeMs) {
			Optional<TimestampMs> nextEvent{none};

			if (!_wire.empty()) {
				nextEvent = _wire.top().deliverAtMs;
			}

			for (auto const& n : _nodes) {
				if (n.crashed) {
					continue;
				}
				auto const dl = n.engine.nextDeadlineMs();
				if (dl) {
					auto const wake = (*dl < n.pausedUntilMs) ? n.pausedUntilMs : *dl;
					if (nextEvent.isNone() || wake < *nextEvent) {
						nextEvent = wake;
					}
				}
			}

			if (!nextEvent || *nextEvent > endTimeMs) {
				_nowMs = endTimeMs;
				break;
			}

			// Work can be overdue, such as seeds that are needed again. It must be done after a few ticks, though:
			// a deadline that stays in the past makes a driver spin.
			if (*nextEvent > _nowMs) {
				_nowMs  = *nextEvent;
				stalled = 0;
			}
			stalled += 1U;
			ASSERT_LT(stalled, 100U) << "time stands still at " << _nowMs;

			// Deliver all packets due at _nowMs.
			while (!_wire.empty() && _wire.top().deliverAtMs <= _nowMs) {
				auto pkt = _wire.top();
				_wire.pop();

				auto const it = _addrToIdx.find(pkt.dst);
				if (it == _addrToIdx.end()) {
					continue;
				}
				auto& target = _nodes[it->second];
				if (target.crashed || _nowMs < target.pausedUntilMs) {
					continue;
				}

				ByteReader reader{pkt.payload};
				auto const maybeMsg = _parser.parse(reader, _cluster);
				ASSERT_TRUE(maybeMsg.isOk());

				auto const out = target.engine.onMessage(_nowMs, pkt.src, *maybeMsg, SenderTrust::ClusterMember).unwrap();
				processOutput(target, out, latencyMs);
			}

			// Advance timers for all active, unpaused nodes whose deadline is due.
			for (auto& n : _nodes) {
				if (n.crashed || _nowMs < n.pausedUntilMs) {
					continue;
				}
				auto const dl = n.engine.nextDeadlineMs();
				if (dl && *dl <= _nowMs) {
					auto const out = n.engine.onTick(_nowMs).unwrap();
					processOutput(n, out, latencyMs);
				}
			}
		}
	}

	/// Compute number of live nodes reachable via undirected active-view edges starting from startIdx.
	std::size_t reachableLiveCount(std::size_t startIdx) const {
		std::unordered_map<uint32, std::vector<uint32>> adj;
		for (auto const& n : _nodes) {
			if (n.crashed) {
				continue;
			}
			for (auto const& m : n.engine.model().members()) {
				if (!TribeModel::isDead(m.peer)) {
					adj[n.id].push_back(m.id.low);
					adj[m.id.low].push_back(n.id);
				}
			}
		}

		std::unordered_set<uint32> visited;
		std::queue<uint32>         q;
		q.push(_nodes[startIdx].id);
		visited.insert(_nodes[startIdx].id);

		while (!q.empty()) {
			auto const cur = q.front();
			q.pop();
			for (auto const next : adj[cur]) {
				if (visited.insert(next).second) {
					q.push(next);
				}
			}
		}

		return visited.size();
	}

private:
	static uint64 linkKey(uint32 a, uint32 b) noexcept {
		return (static_cast<uint64>(a) << 32U) | b;
	}

	void processOutput(SimNode& sender, StepOutput const& out, TimestampMs latencyMs) {
		ASSERT_EQ(0U, out.lost);
		for (auto const& ev : out.events) {
			if (std::holds_alternative<SelfRefuted>(ev)) {
				sender.selfRefutations += 1U;
			} else if (std::holds_alternative<PeerDead>(ev)) {
				sender.deadEvents += 1U;
			}
		}

		for (auto const& dir : out.directives) {
			auto const& send = std::get<SendDatagram>(dir);
			auto const  it   = _addrToIdx.find(send.destination);
			if (it == _addrToIdx.end()) {
				continue;
			}

			auto const dstId = _nodes[it->second].id;
			if (_blockedLinks.contains(linkKey(sender.id, dstId))) {
				continue;
			}

			ByteBuffer<Gossip::MaxMessageSize> buf{};
			ByteWriter                         writer{buf};
			MessageWriter                      msgWriter{writer, _cluster};
			ASSERT_TRUE(msgWriter.write(send.message).isOk());

			_wire.push(InFlightPacket{
					.deliverAtMs = _nowMs + latencyMs,
					.order       = ++_packetSeq,
					.src         = sender.addr,
					.dst         = send.destination,
					.payload     = buf,
			});
		}
	}

private:
	GroupID                                                                                 _cluster{};
	MessageParser                                                                           _parser{};
	std::deque<SimNode>                                                                     _nodes;
	std::unordered_map<Address, std::size_t>                                                _addrToIdx;
	std::unordered_set<uint64>                                                              _blockedLinks;
	std::priority_queue<InFlightPacket, std::vector<InFlightPacket>, std::greater<>>        _wire;
	TimestampMs                                                                             _nowMs{0};
	uint64                                                                                  _packetSeq{0};
};

}  // anonymous namespace


TEST(TestSimulator, asymmetricPartitionSavedByIndirectPingReq) {
	ClusterSimulator sim{};
	auto const       cfg = MembershipSettings{
			.maxPeers           = 4,
			.targetPeers        = 3,
			.probeIntervalMs    = 500,
			.ackTimeoutMs       = 150,
			.indirectProbeCount = 2,
	};

	auto& n1 = sim.addNode(1, cfg, 101);
	auto& n2 = sim.addNode(2, cfg, 202);
	auto& n3 = sim.addNode(3, cfg, 303);

	ASSERT_TRUE(n2.engine.addSeed(n1.addr, 0).isOk());
	ASSERT_TRUE(n3.engine.addSeed(n1.addr, 0).isOk());
	ASSERT_TRUE(n3.engine.addSeed(n2.addr, 0).isOk());

	// Converge initial 3-node mesh.
	sim.runUntil(1000);
	ASSERT_EQ(2U, n1.engine.model().members().size());
	ASSERT_EQ(2U, n2.engine.model().members().size());
	ASSERT_EQ(2U, n3.engine.model().members().size());

	// Block direct link between node 1 and node 3 while node 2 can still reach both.
	sim.blockLink(1, 3);
	sim.blockLink(3, 1);

	// Run multiple probe cycles: indirect PingReq through node 2 keeps node 3 Alive on node 1!
	sim.runUntil(8000);

	EXPECT_EQ(0U, n1.deadEvents);
	EXPECT_EQ(0U, n3.deadEvents);
	ASSERT_TRUE(n1.engine.model().findMember(NodeID{.low = 3}).isSome());
	EXPECT_EQ(Peer::State::Alive, (*n1.engine.model().findMember(NodeID{.low = 3})).liveness.state);
}


TEST(TestSimulator, lifeguardLhmAndBuddyRefutationSurviveTemporaryPause) {
	ClusterSimulator sim{};
	auto const       cfg = MembershipSettings{
			.maxPeers               = 4,
			.targetPeers            = 3,
			.probeIntervalMs        = 300,
			.ackTimeoutMs           = 100,
			.suspicionMult          = 4,
			.suspicionMaxMult       = 4,
			.suspicionConfirmations = 3,
			.indirectProbeCount     = 2,
	};

	auto& n1 = sim.addNode(1, cfg, 11);
	auto& n2 = sim.addNode(2, cfg, 22);
	auto& n3 = sim.addNode(3, cfg, 33);

	ASSERT_TRUE(n2.engine.addSeed(n1.addr, 0).isOk());
	ASSERT_TRUE(n3.engine.addSeed(n1.addr, 0).isOk());
	ASSERT_TRUE(n3.engine.addSeed(n2.addr, 0).isOk());

	sim.runUntil(1000);

	// Pause node 3 for 1.8s (long enough to trigger suspicion, shorter than Dogpile T_max = 4.8s).
	n3.pausedUntilMs = 2800;
	sim.runUntil(6000);

	// Node 3 refuted the suspicion by bumping incarnation and remains Alive in the cluster!
	EXPECT_GT(n3.selfRefutations, 0U);
	EXPECT_GT(n3.engine.self().gen, 1U);
	EXPECT_EQ(0U, n1.deadEvents);
	EXPECT_EQ(0U, n2.deadEvents);
	ASSERT_TRUE(n1.engine.model().findMember(NodeID{.low = 3}).isSome());
	EXPECT_EQ(Peer::State::Alive, (*n1.engine.model().findMember(NodeID{.low = 3})).liveness.state);
}


TEST(TestSimulator, thirtyNodePartialViewFormsConnectedOverlayAndSelfHealsAfterCrash) {
	ClusterSimulator sim{};
	auto const       cfg = MembershipSettings{
			.maxPeers               = 8,
			.targetPeers            = 6,
			.maxSeeds               = 24,
			.maxTombstones          = 24,
			.maxGossipEntries       = 24,
			.probeIntervalMs        = 400,
			.ackTimeoutMs           = 120,
			.suspicionMult          = 2,
			.suspicionMaxMult       = 3,
			.suspicionConfirmations = 3,
			.indirectProbeCount     = 2,
			.seedRetryMs            = 400,
			.samplingRate           = 4,
			.seedTtl                = 20,
			.isPromiscuous          = true,
			.allowedToJoin          = true,
			.allowedRedirect        = true,
	};

	constexpr std::size_t NodeCount = 30;
	auto const&           seed0     = sim.addNode(1, cfg, 1001);
	auto const            seedAddr  = seed0.addr;

	// All 29 other nodes know ONLY node 1. As a seed they would forget it after some tries, and one of five clusters had a
	// node that stayed alone.
	for (uint32 id = 2; id <= NodeCount; ++id) {
		auto& n = sim.addNode(id, cfg, 1000ULL + id * 17ULL);
		ASSERT_TRUE(n.engine.addBootstrap(seedAddr, 0).isOk());
	}

	sim.runUntil(12000);

	// Every node respects maxPeers, has at least 1 active peer, and the overlay is fully connected!
	for (std::size_t i = 0; i < NodeCount; ++i) {
		auto const count = sim.node(i).engine.model().members().size();
		EXPECT_LE(count, cfg.maxPeers) << "Node " << sim.node(i).id << " exceeded maxPeers";
		EXPECT_GE(count, 1U) << "Node " << sim.node(i).id << " failed to join partial-view overlay";
	}
	EXPECT_EQ(NodeCount, sim.reachableLiveCount(0));

	// Crash 6 nodes (20% of the cluster) simultaneously.
	for (std::size_t i = 24; i < NodeCount; ++i) {
		sim.node(i).crashed = true;
	}

	sim.runUntil(30000);

	// All 24 surviving nodes detect & prune dead peers and remain a single connected overlay.
	for (std::size_t i = 0; i < 24; ++i) {
		auto const& m = sim.node(i).engine.model();
		EXPECT_LE(m.members().size(), cfg.maxPeers);
		for (uint32 crashedId = 25; crashedId <= NodeCount; ++crashedId) {
			EXPECT_TRUE(m.findMember(NodeID{.low = crashedId}).isNone())
					<< "Survivor " << sim.node(i).id << " still holds crashed peer " << crashedId;
		}
	}
	EXPECT_EQ(24U, sim.reachableLiveCount(0));
}


TEST(TestSimulator, rollingRestartsWithResetGenHealMaroonedNodeViaPersistentBootstrap) {
	ClusterSimulator sim{};
	auto const       cfg = MembershipSettings{
			.maxPeers              = 4,
			.targetPeers           = 3,
			.probeIntervalMs       = 400,
			.ackTimeoutMs          = 120,
			.tombstoneTtlMs        = 30000,
			.seedRetryMs           = 400,
			.maxBootstrapBackoffMs = 2000,
			.seedTtl               = 4,
	};

	// Mirror the 3-node homelab topology: node 1 has no bootstrap seeds; nodes 2 & 3 bootstrap from node 1.
	auto& n1 = sim.addNode(1, cfg, 101);
	auto& n2 = sim.addNode(2, cfg, 202);
	auto& n3 = sim.addNode(3, cfg, 303);

	ASSERT_TRUE(n2.engine.addBootstrap(n1.addr, 0).isOk());
	ASSERT_TRUE(n3.engine.addBootstrap(n1.addr, 0).isOk());

	// Initial 3-node triangle converges via peer sampling from node 1.
	sim.runUntil(2000);
	ASSERT_EQ(2U, n1.engine.model().members().size());
	ASSERT_EQ(2U, n2.engine.model().members().size());
	ASSERT_EQ(2U, n3.engine.model().members().size());

	// Step 1: Ctrl-C node 1 (sends Leave -> 30s tombstone on nodes 2 & 3), then restart node 1
	// with NO seeds and reset gen=1!
	sim.restartNode(0, cfg, /*startGen=*/1, 1001, /*sendLeave=*/true);
	sim.runUntil(2200);
	EXPECT_TRUE(n2.engine.model().findMember(NodeID{.low = 1}).isNone());
	EXPECT_TRUE(n3.engine.model().findMember(NodeID{.low = 1}).isNone());

	// Persistent bootstraps on nodes 2 & 3 automatically rediscover node 1, trigger tombstone
	// incarnation catch-up (bumping node 1 gen > 1), and reform the 3-node triangle well before 30s!
	sim.runUntil(8000);
	EXPECT_GT(n1.engine.self().gen, 1U);
	EXPECT_EQ(2U, n1.engine.model().members().size());
	EXPECT_EQ(2U, n2.engine.model().members().size());
	EXPECT_EQ(2U, n3.engine.model().members().size());

	// Step 2: Now restart node 1 AND node 2 in sequence so node 3 drops to 0 active peers,
	// with node 2 only bootstrapping from node 1.
	sim.restartNode(0, cfg, /*startGen=*/1, 2001, /*sendLeave=*/true);
	sim.runUntil(8200);
	sim.restartNode(1, cfg, /*startGen=*/1, 2002, /*sendLeave=*/true);
	ASSERT_TRUE(n2.engine.addBootstrap(n1.addr, sim.nowMs()).isOk());
	sim.runUntil(8400);

	// Node 3 is completely alone right now, yet automatically heals back into {1, 2, 3}!
	EXPECT_TRUE(n3.engine.model().members().empty());

	sim.runUntil(16000);
	EXPECT_EQ(3U, sim.reachableLiveCount(0));
	EXPECT_EQ(2U, n1.engine.model().members().size());
	EXPECT_EQ(2U, n2.engine.model().members().size());
	EXPECT_EQ(2U, n3.engine.model().members().size());
}


TEST(TestSimulator, clusterGrowsFarBeyondTheSizeOfAView) {
	// All views of the first nodes are full long before the others come.
	ClusterSimulator sim{};
	auto const       cfg = MembershipSettings{.maxPeers = 8, .targetPeers = 6, .seedRetryMs = 500};

	constexpr std::size_t NodeCount = 150;
	auto const            seedAddr  = sim.addNode(1, cfg, 1001).addr;
	sim.runUntil(100);
	for (uint32 id = 2; id <= NodeCount; ++id) {
		auto& n = sim.addNode(id, cfg, 1000ULL + id * 17ULL);
		ASSERT_TRUE(n.engine.addBootstrap(seedAddr, sim.nowMs()).isOk());
		if (id % 10U == 0U) {
			sim.runUntil(sim.nowMs() + 500);
		}
	}
	sim.runUntil(sim.nowMs() + 20000);

	std::size_t alone = 0;
	for (std::size_t i = 0; i < NodeCount; ++i) {
		auto const count = sim.node(i).engine.model().members().size();
		EXPECT_LE(count, cfg.maxPeers);
		alone += (count < 2U) ? 1U : 0U;
	}
	EXPECT_EQ(0U, alone);
	EXPECT_EQ(NodeCount, sim.reachableLiveCount(0));
}


TEST(TestSimulator, newsOfDeathsEndsOnceEverybodyHasHeard) {
	ClusterSimulator sim{};
	auto const		 cfg = MembershipSettings{
		.probeIntervalMs = 400, .ackTimeoutMs = 120, .tombstoneTtlMs = 10000, .maxClockSkewMs = 5000};

	constexpr std::size_t NodeCount = 17;
	auto const            seedAddr  = sim.addNode(1, cfg, 1001).addr;
	for (uint32 id = 2; id <= NodeCount; ++id) {
		auto& n = sim.addNode(id, cfg, 1000ULL + id * 17ULL);
		ASSERT_TRUE(n.engine.addBootstrap(seedAddr, 0).isOk());
	}
	sim.runUntil(10000);
	sim.node(NodeCount - 1).crashed = true;
	sim.runUntil(90000);

	for (std::size_t i = 0; i < NodeCount - 1; ++i) {
		auto const& engine = sim.node(i).engine;
		EXPECT_TRUE(engine.model().findMember(NodeID{.low = NodeCount}).isNone());
		EXPECT_TRUE(engine.gossipQueue().empty()) << "node " << sim.node(i).id << " still spreads old news";
		EXPECT_TRUE(engine.tombstones().empty()) << "node " << sim.node(i).id << " was told again and again";
	}
}
