/*
*  Copyright 2019 Ivan Ryabov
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
 *	@file		test/test_protocol.cpp
 *	@brief		Test suite for TribeEngine Partial-View SWIM + Lifeguard state machine
 ******************************************************************************/
#include "tribe/protocol/messageParser.hpp"
#include "tribe/protocol/messageWriter.hpp"
#include "tribe/tribe.hpp"

#include <solace/byteBuffer.hpp>

#include <gtest/gtest.h>

#include <type_traits>


using namespace tribe;
using namespace Solace;

static_assert(!std::is_copy_constructible_v<TribeEngine>, "TribeEngine must be move-only");
static_assert(!std::is_copy_assignable_v<TribeEngine>, "TribeEngine must be move-only");
static_assert(std::is_nothrow_move_constructible_v<TribeEngine>, "TribeEngine must be nothrow movable");
static_assert(std::is_nothrow_move_assignable_v<TribeEngine>, "TribeEngine must be nothrow movable");


struct TestProtocol : public ::testing::Test {
	void SetUp() override {
		selfAddr   = makeIPv4Address(10, 0, 0, 1, 5670);
		remoteAddr = makeIPv4Address(10, 0, 0, 2, 5670);
		otherAddr  = makeIPv4Address(10, 0, 0, 3, 5670);
	}

	TribeEngine makeEngine(MembershipSettings settings = {}) {
		return makeTribeEngine(selfNodeInfo, selfAddr, settings, 42).unwrap();
	}

protected:
	Address  selfAddr{};
	Address  remoteAddr{};
	Address  otherAddr{};
	NodeInfo selfNodeInfo{.id = {1}, .gen = 1};
	NodeInfo peerNodeInfo{.id = {2}, .gen = 1};
	NodeInfo otherNodeInfo{.id = {3}, .gen = 1};
};


TEST_F(TestProtocol, joinHeadroomTargetPeersAndRedirectWhenAtMaxPeers) {
	auto engine = makeEngine(MembershipSettings{
			.maxPeers        = 2,
			.targetPeers     = 1,
			.allowedToJoin   = true,
			.allowedRedirect = true,
	});

	// Add two seeds: engine should proactively join only up to targetPeers (1), keeping 1 slot as headroom.
	ASSERT_TRUE(engine.addSeed(remoteAddr, 0).isOk());
	ASSERT_TRUE(engine.addSeed(otherAddr, 0).isOk());

	auto const tick1 = engine.onTick(0).unwrap();
	ASSERT_GE(tick1.directives.size(), 1U);
	auto const& sendReq = std::get<SendDatagram>(tick1.directives[0]);
	ASSERT_TRUE(std::holds_alternative<ConnectRequest>(sendReq.message));
	auto const token = std::get<ConnectRequest>(sendReq.message).token;

	// Complete join with first seed -> active size reaches targetPeers (1).
	auto const ackOut = engine.onMessage(10, sendReq.destination,
										 ConnectResponseAck{.token = token, .self = peerNodeInfo}).unwrap();
	EXPECT_EQ(1U, engine.model().members().size());
	ASSERT_EQ(1U, ackOut.events.size());
	EXPECT_TRUE(std::holds_alternative<PeerJoined>(ackOut.events[0]));

	// Subsequent tick at targetPeers does NOT proactively emit JoinReq for the second seed.
	auto const tickAtTarget = engine.onTick(3000).unwrap();
	for (auto const& d : tickAtTarget.directives) {
		auto const& sd = std::get<SendDatagram>(d);
		EXPECT_FALSE(std::holds_alternative<ConnectRequest>(sd.message));
	}

	// Incoming ConnectRequest IS still accepted into the reserved headroom slot (1 -> 2 == maxPeers).
	auto const inJoin = engine.onMessage(3100, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).unwrap();
	EXPECT_EQ(2U, engine.model().members().size());
	ASSERT_EQ(1U, inJoin.directives.size());
	EXPECT_TRUE(std::holds_alternative<ConnectResponseAck>(std::get<SendDatagram>(inJoin.directives[0]).message));

	// A third peer arriving at maxPeers is redirected to a healthy active peer.
	auto const fourthAddr = makeIPv4Address(10, 0, 0, 4, 5670);
	auto const overflow   = engine.onMessage(3200, fourthAddr,
											 ConnectRequest{.nodeInfo = NodeInfo{.id = {4}, .gen = 1}}).unwrap();
	EXPECT_EQ(2U, engine.model().members().size());
	ASSERT_EQ(1U, overflow.directives.size());
	auto const& redirMsg = std::get<SendDatagram>(overflow.directives[0]).message;
	ASSERT_TRUE(std::holds_alternative<ConnectResponseRedirect>(redirMsg));
	EXPECT_EQ(static_cast<int>(TribeError::Overloaded),
			  std::get<ConnectResponseRedirect>(redirMsg).reason.value());
}


TEST_F(TestProtocol, unknownPeerPingRespectsSenderTrustWithoutMutatingView) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 4, .targetPeers = 2});

	PingMessage const unknownPing{
			.seqNo    = 77,
			.origin   = otherNodeInfo,
			.targetId = selfNodeInfo.id,
	};

	// Untrusted non-member Ping is silently dropped: zero directives, zero view mutations.
	auto const untrustedOut = engine.onMessage(100, otherAddr, unknownPing, SenderTrust::Untrusted).unwrap();
	EXPECT_TRUE(untrustedOut.directives.empty());
	EXPECT_TRUE(untrustedOut.events.empty());
	EXPECT_TRUE(engine.model().members().empty());

	// Authenticated fellow cluster member gets a polite Ack WITHOUT being added to our partial view.
	auto const trustedOut = engine.onMessage(200, otherAddr, unknownPing, SenderTrust::ClusterMember).unwrap();
	EXPECT_TRUE(engine.model().members().empty());
	EXPECT_TRUE(trustedOut.events.empty());
	ASSERT_EQ(1U, trustedOut.directives.size());
	auto const& send = std::get<SendDatagram>(trustedOut.directives[0]);
	EXPECT_EQ(otherAddr, send.destination);
	ASSERT_TRUE(std::holds_alternative<AckMessage>(send.message));
	EXPECT_EQ(77U, std::get<AckMessage>(send.message).seqNo);
	EXPECT_EQ(selfNodeInfo, std::get<AckMessage>(send.message).responder);
}


TEST_F(TestProtocol, directTimeoutTriggersIndirectPingReqAndNackUpdatesLhm) {
	auto engine = makeEngine(MembershipSettings{
			.maxPeers           = 4,
			.targetPeers        = 2,
			.probeIntervalMs    = 1000,
			.ackTimeoutMs       = 300,
			.indirectProbeCount = 1,
	});

	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
	ASSERT_TRUE(engine.onMessage(0, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());

	// Trigger first direct Ping at t=1000.
	auto const probeTick = engine.onTick(1000).unwrap();
	ASSERT_EQ(1U, probeTick.directives.size());
	auto const& pingSend = std::get<SendDatagram>(probeTick.directives[0]);
	ASSERT_TRUE(std::holds_alternative<PingMessage>(pingSend.message));
	auto const ping = std::get<PingMessage>(pingSend.message);

	// Direct ACK times out at t=1300 -> engine emits PingRequestMessage to the other healthy peer.
	auto const indirectTick = engine.onTick(1300).unwrap();
	ASSERT_EQ(1U, indirectTick.directives.size());
	auto const& reqSend = std::get<SendDatagram>(indirectTick.directives[0]);
	ASSERT_TRUE(std::holds_alternative<PingRequestMessage>(reqSend.message));
	auto const& pingReq = std::get<PingRequestMessage>(reqSend.message);
	EXPECT_EQ(ping.seqNo, pingReq.seqNo);
	EXPECT_EQ(ping.targetId, pingReq.targetId);
	EXPECT_EQ(pingSend.destination, pingReq.targetAddress);

	// Helper sends Nack (proving local node is healthy, target didn't reply).
	ASSERT_TRUE(engine.onMessage(1500, reqSend.destination,
								 NackMessage{.seqNo = ping.seqNo, .targetId = ping.targetId}).isOk());

	// Indirect phase expires at t=1900 -> target becomes Suspected, LHM stays 0 because Nack arrived!
	auto const suspectTick = engine.onTick(1900).unwrap();
	EXPECT_EQ(0U, engine.localHealthMultiplier());
	ASSERT_EQ(1U, suspectTick.events.size());
	ASSERT_TRUE(std::holds_alternative<PeerSuspected>(suspectTick.events[0]));
	EXPECT_EQ(ping.targetId, std::get<PeerSuspected>(suspectTick.events[0]).node.id);
}


TEST_F(TestProtocol, missingNacksBumpLhmAndStretchTimeouts) {
	auto engine = makeEngine(MembershipSettings{
			.maxPeers           = 4,
			.targetPeers        = 2,
			.probeIntervalMs    = 1000,
			.ackTimeoutMs       = 300,
			.indirectProbeCount = 1,
	});

	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
	ASSERT_TRUE(engine.onMessage(0, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());

	ASSERT_TRUE(engine.onTick(1000).isOk());  // Direct ping sent.
	ASSERT_TRUE(engine.onTick(1300).isOk());  // Indirect PingReq sent.
	// No Ack and NO Nack arrives -> indirect timeout at 1900 bumps LHM from 0 to 1.
	ASSERT_TRUE(engine.onTick(1900).isOk());
	EXPECT_EQ(1U, engine.localHealthMultiplier());
	EXPECT_EQ(2000U, engine.effectiveProbeIntervalMs());
	EXPECT_EQ(600U, engine.effectiveAckTimeoutMs());
}


TEST_F(TestProtocol, lifeguardDogpileShrinksSuspicionDeadline) {
	auto engine = makeEngine(MembershipSettings{
			.maxPeers               = 6,
			.targetPeers            = 4,
			.probeIntervalMs        = 1000,
			.suspicionMult          = 4,
			.suspicionMaxMult       = 6,
			.suspicionConfirmations = 3,
	});

	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
	ASSERT_TRUE(engine.onMessage(0, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());

	// First suspicion arrives via gossip from node 3 -> deadline set using 1 confirmer.
	GossipList g1{};
	ASSERT_TRUE(g1.push_back(GossipItem{
			.kind = GossipKind::Suspect,
			.node = peerNodeInfo,
			.from = NodeID{.value = 3},
	}).isOk());
	ASSERT_TRUE(engine.onMessage(1000, otherAddr,
								 PingMessage{.seqNo = 1, .origin = otherNodeInfo, .targetId = selfNodeInfo.id, .gossip = g1}).isOk());

	auto const firstDeadline = (*engine.model().findMember(peerNodeInfo.id)).suspicion.deadlineMs;
	EXPECT_GT(firstDeadline, 1000U);

	// Independent confirmations from nodes 4 and 5 shrink the suspicion deadline monotonically.
	GossipList g2{};
	ASSERT_TRUE(g2.push_back(GossipItem{
			.kind = GossipKind::Suspect,
			.node = peerNodeInfo,
			.from = NodeID{.value = 4},
	}).isOk());
	ASSERT_TRUE(g2.push_back(GossipItem{
			.kind = GossipKind::Suspect,
			.node = peerNodeInfo,
			.from = NodeID{.value = 5},
	}).isOk());
	ASSERT_TRUE(engine.onMessage(1100, otherAddr,
								 PingMessage{.seqNo = 2, .origin = otherNodeInfo, .targetId = selfNodeInfo.id, .gossip = g2}).isOk());

	auto const shrunkDeadline = (*engine.model().findMember(peerNodeInfo.id)).suspicion.deadlineMs;
	EXPECT_LT(shrunkDeadline, firstDeadline);
}


TEST_F(TestProtocol, selfRefutationBumpsIncarnationAndLhm) {
	auto engine = makeEngine();
	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());

	GossipList suspectSelf{};
	ASSERT_TRUE(suspectSelf.push_back(GossipItem{
			.kind = GossipKind::Suspect,
			.node = selfNodeInfo,
			.from = peerNodeInfo.id,
	}).isOk());

	auto const out = engine.onMessage(100, remoteAddr, PingMessage{
			.seqNo    = 9,
			.origin   = peerNodeInfo,
			.targetId = selfNodeInfo.id,
			.gossip   = suspectSelf,
	}).unwrap();

	EXPECT_EQ(selfNodeInfo.gen + 1U, engine.self().gen);
	EXPECT_EQ(1U, engine.localHealthMultiplier());
	ASSERT_EQ(1U, out.events.size());
	ASSERT_TRUE(std::holds_alternative<SelfRefuted>(out.events[0]));
	EXPECT_EQ(selfNodeInfo.gen + 1U, std::get<SelfRefuted>(out.events[0]).newIncarnation);
}


TEST_F(TestProtocol, tombstoneRejectsZombieResurrection) {
	auto engine = makeEngine(MembershipSettings{.tombstoneTtlMs = 5000});
	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
	ASSERT_EQ(1U, engine.model().members().size());

	// Peer 2 leaves voluntarily -> tombstoned at gen 1 until t=5100.
	auto const leaveOut = engine.onMessage(100, remoteAddr, LeaveMessage{.nodeInfo = peerNodeInfo}).unwrap();
	EXPECT_TRUE(engine.model().members().empty());
	EXPECT_EQ(1U, engine.tombstones().size());
	EXPECT_EQ(2U, leaveOut.events.size());  // PeerLeft + PeerRemoved.

	// Stale ConnectRequest with same gen 1 while tombstoned is ignored.
	auto const zombie = engine.onMessage(500, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).unwrap();
	EXPECT_TRUE(engine.model().members().empty());
	EXPECT_TRUE(zombie.directives.empty());

	// Rejoin with higher generation (gen 2) IS accepted cleanly.
	auto const rejoin = engine.onMessage(600, remoteAddr,
										 ConnectRequest{.nodeInfo = nextGeneration(peerNodeInfo)}).unwrap();
	EXPECT_EQ(1U, engine.model().members().size());
	ASSERT_EQ(1U, rejoin.directives.size());
	EXPECT_TRUE(std::holds_alternative<ConnectResponseAck>(std::get<SendDatagram>(rejoin.directives[0]).message));
}
