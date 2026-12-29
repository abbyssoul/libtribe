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


TEST_F(TestProtocol, joinsOnlyUpToTargetPeersAndKeepsHeadroom) {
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
	EXPECT_TRUE(std::holds_alternative<ConnectResponseAck>(std::get<SendDatagram>(inJoin.directives[0]).message));}


TEST_F(TestProtocol, fullNodeWithHeadroomSplitsAnEdgeForANewcomer) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 2, .targetPeers = 1});
	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
	ASSERT_TRUE(engine.onMessage(0, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());

	auto const newAddr = makeIPv4Address(10, 0, 0, 4, 5670);
	NodeInfo const newcomer{.id = {4}, .gen = 1};
	auto const out = engine.onMessage(100, newAddr, ConnectRequest{.nodeInfo = newcomer}).unwrap();

	EXPECT_EQ(2U, engine.model().members().size());
	EXPECT_TRUE(engine.model().findMember(newcomer.id).isSome());
	ASSERT_EQ(2U, out.directives.size());

	// The released peer learns who took its place.
	auto const& goodbye = std::get<SendDatagram>(out.directives[0]);
	ASSERT_TRUE(std::holds_alternative<DisconnectMessage>(goodbye.message));
	EXPECT_EQ(selfNodeInfo, std::get<DisconnectMessage>(goodbye.message).nodeInfo);
	EXPECT_EQ(newAddr, std::get<DisconnectMessage>(goodbye.message).altAddress);

	// The newcomer learns about the released peer.
	auto const& welcome = std::get<SendDatagram>(out.directives[1]);
	EXPECT_EQ(newAddr, welcome.destination);
	ASSERT_TRUE(std::holds_alternative<ConnectResponseAck>(welcome.message));
	bool offered = false;
	for (auto const& sample : std::get<ConnectResponseAck>(welcome.message).sample) {
		offered = offered || (sample.address == goodbye.destination);
	}
	EXPECT_TRUE(offered);

	// The released peer is alive: no tombstone and no rumor about it.
	ASSERT_EQ(2U, out.events.size());
	ASSERT_TRUE(std::holds_alternative<PeerRemoved>(out.events[0]));
	auto const releasedId = std::get<PeerRemoved>(out.events[0]).id;
	EXPECT_TRUE(engine.model().findMember(releasedId).isNone());
	EXPECT_TRUE(engine.tombstones().empty());
	for (auto const& entry : engine.gossipQueue()) {
		EXPECT_EQ(GossipKind::Alive, entry.item.kind);
	}

	// Asking again, because the answer was lost, gives the same answer and releases nobody else.
	auto const again = engine.onMessage(200, newAddr, ConnectRequest{.nodeInfo = newcomer}).unwrap();
	ASSERT_EQ(1U, again.directives.size());
	EXPECT_TRUE(std::holds_alternative<ConnectResponseAck>(std::get<SendDatagram>(again.directives[0]).message));
	EXPECT_TRUE(again.events.empty());
}


TEST_F(TestProtocol, fullNodeWithoutHeadroomRedirects) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 2, .targetPeers = 2});
	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
	ASSERT_TRUE(engine.onMessage(0, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());

	auto const overflow = engine.onMessage(100, makeIPv4Address(10, 0, 0, 4, 5670),
										   ConnectRequest{.nodeInfo = NodeInfo{.id = {4}, .gen = 1}}).unwrap();
	EXPECT_EQ(2U, engine.model().members().size());
	EXPECT_TRUE(overflow.events.empty());
	ASSERT_EQ(1U, overflow.directives.size());
	auto const& redirMsg = std::get<SendDatagram>(overflow.directives[0]).message;
	ASSERT_TRUE(std::holds_alternative<ConnectResponseRedirect>(redirMsg));
	EXPECT_EQ(static_cast<int>(TribeError::Overloaded),
			  std::get<ConnectResponseRedirect>(redirMsg).reason.value());
}


TEST_F(TestProtocol, disconnectReleasesThePeerAndKeepsTheReplacement) {
	auto engine = makeEngine();
	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
	DisconnectMessage const goodbye{.nodeInfo = peerNodeInfo, .altAddress = otherAddr};

	auto const forged = engine.onMessage(50, remoteAddr, goodbye, SenderTrust::Untrusted).unwrap();
	EXPECT_TRUE(forged.events.empty());
	EXPECT_EQ(1U, engine.model().members().size());

	auto const out = engine.onMessage(100, remoteAddr, goodbye).unwrap();
	EXPECT_TRUE(engine.model().members().empty());
	EXPECT_TRUE(engine.tombstones().empty());
	EXPECT_TRUE(out.directives.empty());
	ASSERT_EQ(1U, out.events.size());
	EXPECT_TRUE(std::holds_alternative<PeerRemoved>(out.events[0]));
	EXPECT_TRUE(engine.model().findSeed(otherAddr).isSome());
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

	// Stale third-party Alive gossip at gen 1 is blocked by the tombstone (no resurrection).
	ASSERT_TRUE(engine.onMessage(200, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());
	GossipList staleAlive{};
	ASSERT_TRUE(staleAlive.push_back(GossipItem{
			.kind    = GossipKind::Alive,
			.node    = peerNodeInfo,
			.from    = otherNodeInfo.id,
			.address = remoteAddr,
	}).isOk());
	ASSERT_TRUE(engine.onMessage(300, otherAddr, PingMessage{
			.seqNo    = 1,
			.origin   = otherNodeInfo,
			.targetId = selfNodeInfo.id,
			.gossip   = staleAlive,
	}).isOk());
	EXPECT_TRUE(engine.model().findMember(peerNodeInfo.id).isNone());

	// Untrusted ConnectRequest with stale gen 1 is rejected as Unauthorized without leaking tombstone state.
	auto const untrusted = engine.onMessage(400, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo},
											SenderTrust::Untrusted).unwrap();
	EXPECT_TRUE(engine.model().findMember(peerNodeInfo.id).isNone());
	ASSERT_EQ(1U, untrusted.directives.size());
	EXPECT_TRUE(std::holds_alternative<ConnectResponseRejected>(
			std::get<SendDatagram>(untrusted.directives[0]).message));

	// Authenticated ConnectRequest with stale gen 1 does NOT admit the peer, and sends back
	// a Dead(peer, gen=1) catch-up Ping so the restarting node bumps its incarnation to gen 2.
	auto const catchup = engine.onMessage(500, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo},
										  SenderTrust::ClusterMember).unwrap();
	EXPECT_TRUE(engine.model().findMember(peerNodeInfo.id).isNone());
	ASSERT_EQ(1U, catchup.directives.size());
	auto const& catchupMsg = std::get<SendDatagram>(catchup.directives[0]).message;
	ASSERT_TRUE(std::holds_alternative<PingMessage>(catchupMsg));
	auto const& ping = std::get<PingMessage>(catchupMsg);
	ASSERT_EQ(1U, ping.gossip.size());
	EXPECT_EQ(GossipKind::Dead, ping.gossip[0].kind);
	EXPECT_EQ(peerNodeInfo, ping.gossip[0].node);

	// Rejoin with higher generation (gen 2) IS accepted cleanly and clears the superseded tombstone.
	auto const rejoin = engine.onMessage(600, remoteAddr,
										 ConnectRequest{.nodeInfo = nextGeneration(peerNodeInfo)}).unwrap();
	EXPECT_TRUE(engine.model().findMember(peerNodeInfo.id).isSome());
	EXPECT_TRUE(engine.tombstones().empty());
	ASSERT_EQ(1U, rejoin.directives.size());
	EXPECT_TRUE(std::holds_alternative<ConnectResponseAck>(std::get<SendDatagram>(rejoin.directives[0]).message));
}


TEST_F(TestProtocol, persistentBootstrapHealsAfterDepartureWithBackoff) {
	auto engine = makeEngine(MembershipSettings{
			.maxPeers              = 4,
			.targetPeers           = 2,
			.seedRetryMs           = 500,
			.maxBootstrapBackoffMs = 2000,
			.seedTtl               = 2,
	});

	// Self-address is ignored cleanly; valid bootstrap is tracked and immediately queued.
	ASSERT_TRUE(engine.addBootstrap(selfAddr, 0).isOk());
	EXPECT_TRUE(engine.bootstraps().empty());

	ASSERT_TRUE(engine.addBootstrap(remoteAddr, 0).isOk());
	ASSERT_EQ(1U, engine.bootstraps().size());
	EXPECT_EQ(1U, engine.model().seeds().size());

	// Tick 0 sends initial ConnectRequest to bootstrap.
	auto const firstOut = engine.onTick(0).unwrap();
	ASSERT_EQ(1U, firstOut.directives.size());
	auto const& req = std::get<ConnectRequest>(std::get<SendDatagram>(firstOut.directives[0]).message);

	// Bootstrap accepts -> promoted to active member, seed removed, bootstrap entry retained.
	ASSERT_TRUE(engine.onMessage(50, remoteAddr, ConnectResponseAck{
			.token     = req.token,
			.self      = peerNodeInfo,
			.peerCount = 1,
			.capacity  = 4,
	}).isOk());
	EXPECT_EQ(1U, engine.model().members().size());
	EXPECT_TRUE(engine.model().seeds().empty());
	EXPECT_EQ(1U, engine.bootstraps().size());

	// When active peers reach targetPeers (2), no bootstrap retries are scheduled.
	ASSERT_TRUE(engine.onMessage(100, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());
	EXPECT_EQ(2U, engine.model().members().size());
	auto const atTargetOut = engine.onTick(10000).unwrap();
	for (auto const& d : atTargetOut.directives) {
		EXPECT_FALSE(std::holds_alternative<ConnectRequest>(std::get<SendDatagram>(d).message));
	}

	// Bootstrap peer leaves -> active peers drop below targetPeers, bootstrap is re-probed after backoff!
	ASSERT_TRUE(engine.onMessage(10100, remoteAddr, LeaveMessage{.nodeInfo = peerNodeInfo}).isOk());
	EXPECT_EQ(1U, engine.model().members().size());
	auto const deadline = engine.nextDeadlineMs();
	ASSERT_TRUE(deadline.isSome());
	EXPECT_LE(*deadline, 10600U);

	auto const healOut = engine.onTick(10600).unwrap();
	bool       sentConnectToBootstrap = false;
	for (auto const& d : healOut.directives) {
		auto const& send = std::get<SendDatagram>(d);
		if (send.destination == remoteAddr && std::holds_alternative<ConnectRequest>(send.message)) {
			sentConnectToBootstrap = true;
		}
	}
	EXPECT_TRUE(sentConnectToBootstrap);
}


TEST_F(TestProtocol, untrustedDatagramsNeverChangeState) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 4, .targetPeers = 2});
	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
	ASSERT_TRUE(engine.onMessage(0, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());
	ASSERT_TRUE(engine.addSeed(makeIPv4Address(10, 0, 0, 9, 5670), 0).isOk());

	// Anybody can write the id and the address of a member into a datagram.
	GossipList deadRumor{};
	ASSERT_TRUE(deadRumor.push_back(GossipItem{
			.kind = GossipKind::Dead,
			.node = otherNodeInfo,
			.from = peerNodeInfo.id,
	}).isOk());

	Message const forged[]{
			LeaveMessage{.nodeInfo = peerNodeInfo},
			PingMessage{.seqNo = 1, .origin = peerNodeInfo, .targetId = selfNodeInfo.id, .gossip = deadRumor},
			PingRequestMessage{
					.seqNo         = 2,
					.origin        = peerNodeInfo,
					.targetId      = otherNodeInfo.id,
					.targetAddress = otherAddr,
					.gossip        = deadRumor,
			},
			AckMessage{.seqNo = 3, .responder = nextGeneration(peerNodeInfo), .gossip = deadRumor},
			ConnectResponseRejected{},
			BroadcastMessage{.nodeInfo = NodeInfo{.id = {7}, .gen = 1}},
	};
	for (auto const& message : forged) {
		auto const out = engine.onMessage(100, makeIPv4Address(10, 0, 0, 9, 5670), message,
										  SenderTrust::Untrusted).unwrap();
		EXPECT_TRUE(out.directives.empty()) << "message " << message.index();
		EXPECT_TRUE(out.events.empty()) << "message " << message.index();
	}

	EXPECT_EQ(2U, engine.model().members().size());
	ASSERT_TRUE(engine.model().findMember(peerNodeInfo.id).isSome());
	EXPECT_EQ(peerNodeInfo.gen, (*engine.model().findMember(peerNodeInfo.id)).generation);
	EXPECT_TRUE(engine.tombstones().empty());
	ASSERT_EQ(1U, engine.model().seeds().size());
	EXPECT_FALSE(engine.model().seeds()[0].seed.rejected);
}


TEST_F(TestProtocol, deathOfAPeerWeDoNotHoldIsNotPassedOn) {
	auto engine = makeEngine();
	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());

	NodeInfo const stranger{.id = {77}, .gen = 3};
	for (auto const kind : {GossipKind::Dead, GossipKind::Left}) {
		GossipList rumor{};
		ASSERT_TRUE(rumor.push_back(GossipItem{.kind = kind, .node = stranger, .from = peerNodeInfo.id}).isOk());
		ASSERT_TRUE(engine.onMessage(100, remoteAddr, PingMessage{
				.seqNo    = 1,
				.origin   = peerNodeInfo,
				.targetId = selfNodeInfo.id,
				.gossip   = rumor,
		}).isOk());
	}

	// The tombstone still guards against stale rumors, but the news ends here.
	ASSERT_EQ(1U, engine.tombstones().size());
	EXPECT_EQ(stranger.id, engine.tombstones()[0].id);
	for (auto const& entry : engine.gossipQueue()) {
		EXPECT_NE(stranger.id, entry.item.node.id);
	}

	// The holder of a peer does pass on that it left.
	ASSERT_TRUE(engine.onMessage(200, remoteAddr, LeaveMessage{.nodeInfo = peerNodeInfo}).isOk());
	bool passedOn = false;
	for (auto const& entry : engine.gossipQueue()) {
		passedOn = passedOn || (entry.item.node == peerNodeInfo && entry.item.kind == GossipKind::Left);
	}
	EXPECT_TRUE(passedOn);
}


TEST_F(TestProtocol, nextDeadlineIsNeverInThePast) {
	// Direct and indirect phase take 3 * ackTimeoutMs: longer than the interval, as with the default settings.
	auto engine = makeEngine(MembershipSettings{
			.maxPeers        = 4,
			.targetPeers     = 2,
			.maxSeeds        = 1,
			.probeIntervalMs = 1000,
			.ackTimeoutMs    = 500,
	});
	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
	ASSERT_TRUE(engine.onMessage(0, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());

	// Nobody ever answers. The only seed place stays taken, so bootstraps can not always be queued.
	for (uint8 i = 0; i < 3; ++i) {
		ASSERT_TRUE(engine.addBootstrap(makeIPv4Address(10, 0, 1, i, 5670), 0).isOk());
	}

	TimestampMs now = 0;
	for (int step = 0; step < 2000; ++step) {
		auto const deadline = engine.nextDeadlineMs();
		ASSERT_TRUE(deadline.isSome());
		if (*deadline > now) {
			now = *deadline;
		}
		ASSERT_TRUE(engine.onTick(now).isOk());

		auto const next = engine.nextDeadlineMs();
		ASSERT_TRUE(next.isSome());
		ASSERT_GT(*next, now) << "the driver would spin, step " << step;
	}
}


TEST_F(TestProtocol, nextDeadlineIsThatOfTheSuspicionThatEndsFirst) {
	// The probe never ends and nobody is looked for, so only suspicions have deadlines.
	constexpr TimestampMs Never = 1'000'000'000U;
	auto engine = makeEngine(MembershipSettings{.maxPeers = 16, .targetPeers = 0, .ackTimeoutMs = Never});

	uint32       gen          = 1;
	uint32       withSuspects = 0;
	uint32       random       = 1;
	TimestampMs  now          = 1000;
	auto const   next         = [&random](uint32 limit) {
		random = random * 1664525U + 1013904223U;

		return random / 65536U % limit;
	};
	auto const   addressOf    = [](uint32 id) { return makeIPv4Address(10, 0, 1, static_cast<uint8>(id), 5670); };
	auto const   teller       = NodeInfo{.id = {100}, .gen = 1};
	ASSERT_TRUE(engine.onMessage(0, otherAddr, ConnectRequest{.nodeInfo = teller}).isOk());  // Never leaves
	for (int step = 0; step < 5000; ++step) {
		now += 3000;
		NodeInfo const peer{.id = {2U + next(8)}, .gen = ++gen};
		auto const     known = engine.model().findMember(peer.id);
		GossipList     gossip{};
		switch (next(6)) {
		case 0:
			ASSERT_TRUE(engine.onMessage(now, addressOf(peer.id.value), DisconnectMessage{.nodeInfo = peer}).isOk());
			break;
		case 1:
		case 2:
			ASSERT_TRUE(engine.onMessage(now, addressOf(peer.id.value), ConnectRequest{.nodeInfo = peer}).isOk());
			break;
		case 3:
			ASSERT_TRUE(gossip.push_back(GossipItem{
					.kind = GossipKind::Alive, .node = peer, .from = peer.id, .address = addressOf(peer.id.value)}).isOk());
			break;
		default:
			ASSERT_TRUE(gossip.push_back(GossipItem{
					.kind = GossipKind::Suspect,
					.node = NodeInfo{.id = peer.id, .gen = known ? (*known).generation : 0U},
					.from = NodeID{.value = 50U + next(5)}}).isOk());
			break;
		}
		ASSERT_TRUE(engine.onMessage(now, otherAddr,
				PingMessage{.seqNo = 1, .origin = teller, .targetId = selfNodeInfo.id, .gossip = gossip}).isOk());
		ASSERT_TRUE(engine.onTick(now).isOk());

		Optional<TimestampMs> first{none};
		for (auto const& entry : engine.model().members()) {
			if (TribeModel::isSuspected(entry.peer) && (!first || entry.peer.suspicion.deadlineMs < *first)) {
				first = entry.peer.suspicion.deadlineMs;
			}
		}
		if (first) {
			++withSuspects;
			ASSERT_EQ(*first, *engine.nextDeadlineMs()) << "at step " << step;
		} else if (auto const deadline = engine.nextDeadlineMs(); deadline) {
			ASSERT_GE(*deadline, Never) << "at step " << step;
		}
	}
	EXPECT_LT(1000U, withSuspects);
}


TEST_F(TestProtocol, fullRelayTableAnswersWithNack) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 4, .targetPeers = 2});

	for (uint32 i = 0; i < TribeEngine::MaxPendingRelays; ++i) {
		auto const out = engine.onMessage(100, remoteAddr, PingRequestMessage{
				.seqNo         = 100U + i,
				.origin        = peerNodeInfo,
				.targetId      = NodeID{.value = 1000U + i},
				.targetAddress = makeIPv4Address(10, 0, 2, static_cast<uint8>(i + 1U), 5670),
		}).unwrap();
		ASSERT_EQ(1U, out.directives.size());
		EXPECT_TRUE(std::holds_alternative<PingMessage>(std::get<SendDatagram>(out.directives[0]).message));
	}

	// The 17th relay request must receive an immediate Nack instead of being dropped silently.
	auto const overflow = engine.onMessage(100, remoteAddr, PingRequestMessage{
			.seqNo         = 999U,
			.origin        = peerNodeInfo,
			.targetId      = NodeID{.value = 2000U},
			.targetAddress = otherAddr,
	}).unwrap();
	ASSERT_EQ(1U, overflow.directives.size());
	auto const& send = std::get<SendDatagram>(overflow.directives[0]);
	EXPECT_EQ(remoteAddr, send.destination);
	ASSERT_TRUE(std::holds_alternative<NackMessage>(send.message));
	EXPECT_EQ(999U, std::get<NackMessage>(send.message).seqNo);
	EXPECT_EQ(NodeID{.value = 2000U}, std::get<NackMessage>(send.message).targetId);
}


TEST_F(TestProtocol, oneSidedLinkRepairedOnConnectAckOverflowAndDirectPing) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 1, .targetPeers = 1});

	// Queue seed for node 2 and send ConnectRequest.
	ASSERT_TRUE(engine.addSeed(remoteAddr, 0).isOk());
	auto const tickOut = engine.onTick(0).unwrap();
	ASSERT_EQ(1U, tickOut.directives.size());
	auto const token = std::get<ConnectRequest>(std::get<SendDatagram>(tickOut.directives[0]).message).token;

	// While ConnectRequest to node 2 is in flight, node 3 fills our only active slot.
	ASSERT_TRUE(engine.onMessage(10, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());
	ASSERT_TRUE(engine.model().membersFull());

	// Late ConnectResponseAck from node 2 must emit Disconnect so node 2 does not keep a one-sided link.
	auto const ackOut = engine.onMessage(20, remoteAddr, ConnectResponseAck{
			.token = token,
			.self  = peerNodeInfo,
	}).unwrap();
	ASSERT_EQ(1U, ackOut.directives.size());
	auto const& disc = std::get<SendDatagram>(ackOut.directives[0]);
	EXPECT_EQ(remoteAddr, disc.destination);
	ASSERT_TRUE(std::holds_alternative<DisconnectMessage>(disc.message));
	EXPECT_EQ(otherAddr, std::get<DisconnectMessage>(disc.message).altAddress);

	// Direct member Ping (with non-empty sample) from non-member node 2 returns Ack + Disconnect
	// without adding node 2 to our active view.
	SampleList sample{};
	ASSERT_TRUE(sample.push_back(PeerSample{
			.node    = otherNodeInfo,
			.address = otherAddr,
			.age     = 0,
	}).isOk());
	auto const pingOut = engine.onMessage(30, remoteAddr, PingMessage{
			.seqNo    = 42,
			.origin   = peerNodeInfo,
			.targetId = selfNodeInfo.id,
			.sample   = sample,
	}, SenderTrust::ClusterMember).unwrap();
	EXPECT_EQ(1U, engine.model().members().size());
	EXPECT_TRUE(engine.model().findMember(peerNodeInfo.id).isNone());
	ASSERT_EQ(2U, pingOut.directives.size());
	EXPECT_TRUE(std::holds_alternative<AckMessage>(std::get<SendDatagram>(pingOut.directives[0]).message));
	EXPECT_TRUE(std::holds_alternative<DisconnectMessage>(std::get<SendDatagram>(pingOut.directives[1]).message));
}


TEST_F(TestProtocol, deadRumorForgetsSeedAndSuspectRumorIsNotEchoed) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 4, .targetPeers = 2});
	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
	ASSERT_TRUE(engine.onMessage(0, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());

	// Learn node 9 as a passive seed via Alive gossip, then receive Dead rumor for node 9.
	auto const deadAddr = makeIPv4Address(10, 0, 9, 9, 5670);
	NodeInfo const node9{.id = {9}, .gen = 1};
	GossipList aliveGossip{};
	ASSERT_TRUE(aliveGossip.push_back(GossipItem{
			.kind    = GossipKind::Alive,
			.node    = node9,
			.from    = peerNodeInfo.id,
			.address = deadAddr,
	}).isOk());
	ASSERT_TRUE(engine.onMessage(100, remoteAddr, PingMessage{
			.seqNo    = 1,
			.origin   = peerNodeInfo,
			.targetId = selfNodeInfo.id,
			.gossip   = aliveGossip,
	}).isOk());
	ASSERT_TRUE(engine.model().findSeed(deadAddr).isSome());

	GossipList deadGossip{};
	ASSERT_TRUE(deadGossip.push_back(GossipItem{
			.kind = GossipKind::Dead,
			.node = node9,
			.from = peerNodeInfo.id,
	}).isOk());
	ASSERT_TRUE(engine.onMessage(200, remoteAddr, PingMessage{
			.seqNo    = 2,
			.origin   = peerNodeInfo,
			.targetId = selfNodeInfo.id,
			.gossip   = deadGossip,
	}).isOk());
	EXPECT_TRUE(engine.model().findSeed(deadAddr).isNone());

	// Receiving Suspect(peer 2, from=3) queues nothing, so nobody counts it twice (no echo confirmation).
	GossipList suspectGossip{};
	ASSERT_TRUE(suspectGossip.push_back(GossipItem{
			.kind = GossipKind::Suspect,
			.node = peerNodeInfo,
			.from = otherNodeInfo.id,
	}).isOk());
	ASSERT_TRUE(engine.onMessage(300, otherAddr, PingMessage{
			.seqNo    = 3,
			.origin   = otherNodeInfo,
			.targetId = selfNodeInfo.id,
			.gossip   = suspectGossip,
	}).isOk());

	for (auto const& entry : engine.gossipQueue()) {
		EXPECT_FALSE(entry.item.node.id == peerNodeInfo.id && entry.item.kind == GossipKind::Suspect);
	}
}


TEST_F(TestProtocol, requestsUnderWayCountAgainstTheTarget) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 8, .targetPeers = 4, .seedRetryMs = 1000, .samplingRate = 3});
	auto const addSeeds = [&engine](uint8 first, uint8 count, TimestampMs nowMs) {
		for (uint8 i = 0; i < count; ++i) {
			ASSERT_TRUE(engine.addSeed(makeIPv4Address(10, 0, 1, static_cast<uint8>(first + i), 5670), nowMs).isOk());
		}
	};
	auto const requestsAt = [&engine](TimestampMs nowMs) {
		uint32     requests = 0;
		auto const out      = engine.onTick(nowMs).unwrap();
		for (auto const& directive : out.directives) {
			requests += std::holds_alternative<ConnectRequest>(std::get<SendDatagram>(directive).message) ? 1U : 0U;
		}
		auto const next = engine.nextDeadlineMs();
		EXPECT_TRUE(next.isSome() && *next > nowMs) << "at " << nowMs;

		return requests;
	};

	addSeeds(1, 3, 0);
	EXPECT_EQ(3U, requestsAt(0));

	// Seeds that arrive before the answers: only one place is not spoken for.
	addSeeds(11, 3, 10);
	EXPECT_EQ(1U, requestsAt(10));
	addSeeds(21, 3, 20);
	EXPECT_EQ(0U, requestsAt(20));

	// Nobody answered in time. Those places are free again.
	EXPECT_GT(requestsAt(1020), 0U);
}


TEST_F(TestProtocol, onlySomeRequestsAreUnderWayAtATime) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 128, .targetPeers = 96, .maxJoinsUnderWay = 4});

	// As while many join: each moment brings another address. At least half of seedRetryMs = 2000 passes before
	// anybody is asked again.
	uint32     requests = 0;
	Address    asked{};
	auto const hearOfOneMore = [&](uint8 number) {
		TimestampMs const now = TimestampMs{number} * 10U;
		ASSERT_TRUE(engine.addSeed(makeIPv4Address(10, 0, 1, number, 5670), now).isOk());
		auto const out = engine.onTick(now).unwrap();
		for (auto const& directive : out.directives) {
			auto const& sent = std::get<SendDatagram>(directive);
			if (std::holds_alternative<ConnectRequest>(sent.message)) {
				++requests;
				asked = sent.destination;
			}
		}
	};
	for (uint8 i = 1; i <= 20; ++i) {
		hearOfOneMore(i);
	}
	EXPECT_EQ(4U, requests);

	// An answer makes room for one more.
	auto const token = (*engine.model().findSeed(asked)).token;
	ASSERT_TRUE(engine.onMessage(200, asked, ConnectResponseAck{.token = token.view(), .self = peerNodeInfo}).isOk());
	ASSERT_EQ(1U, engine.model().members().size());
	hearOfOneMore(21);
	hearOfOneMore(22);
	EXPECT_EQ(5U, requests);
}


TEST_F(TestProtocol, seedWhoseAnswerIsDueKeepsItsPlace) {
	auto       engine   = makeEngine(MembershipSettings{.maxPeers = 128, .targetPeers = 96, .maxSeeds = 4});
	auto const hearOf   = [&](PeerSample const& sample, TimestampMs nowMs) {
		PingMessage ping{.seqNo = 1, .origin = otherNodeInfo, .targetId = selfNodeInfo.id};
		ASSERT_TRUE(ping.sample.push_back(sample).isOk());
		ASSERT_TRUE(engine.onMessage(nowMs, otherAddr, ping).isOk());
	};
	hearOf({.node = peerNodeInfo, .address = remoteAddr, .age = 5}, 0);
	ASSERT_EQ(1U, engine.onTick(0).unwrap().directives.size());
	auto const token = (*engine.model().findSeed(remoteAddr)).token;

	// Before the answer, this node hears of more and fresher peers than it has room for.
	for (uint8 i = 0; i < 40; ++i) {
		hearOf({.node = {.id = {100U + i}, .gen = 1}, .address = makeIPv4Address(10, 0, 1, i, 5670)}, 10U + i);
	}

	ASSERT_TRUE(engine.onMessage(100, remoteAddr, ConnectResponseAck{.token = token.view(), .self = peerNodeInfo}).isOk());
	EXPECT_TRUE(engine.model().findMember(peerNodeInfo.id).isSome());
}


TEST_F(TestProtocol, disconnectCanBeSentWithoutAnotherPeerToOffer) {
	auto engine = makeEngine();

	SampleList sample{};
	ASSERT_TRUE(sample.push_back(PeerSample{.node = otherNodeInfo, .address = otherAddr, .age = 0}).isOk());
	auto const out = engine.onMessage(0, remoteAddr, PingMessage{
			.seqNo    = 1,
			.origin   = peerNodeInfo,
			.targetId = selfNodeInfo.id,
			.sample   = sample,
	}, SenderTrust::ClusterMember).unwrap();
	ASSERT_TRUE(engine.model().members().empty());
	ASSERT_EQ(2U, out.directives.size());
	auto const& message = std::get<SendDatagram>(out.directives[1]).message;
	ASSERT_TRUE(std::holds_alternative<DisconnectMessage>(message));

	ByteBuffer<Gossip::MaxMessageSize> buffer{};
	ByteWriter                         writer{buffer};
	MessageWriter                      messageWriter{writer, GroupID{1}};
	EXPECT_TRUE(messageWriter.write(message).isOk());

	// The receiver lets go of us, and does not ask us again.
	auto receiver = makeTribeEngine(peerNodeInfo, remoteAddr, MembershipSettings{}, 43).unwrap();
	ASSERT_TRUE(receiver.onMessage(0, selfAddr, ConnectRequest{.nodeInfo = selfNodeInfo}).isOk());
	ASSERT_EQ(1U, receiver.model().members().size());
	ASSERT_TRUE(receiver.onMessage(10, selfAddr, message).isOk());
	EXPECT_TRUE(receiver.model().members().empty());
	EXPECT_TRUE(receiver.model().findSeed(selfAddr).isNone());
}


/// A view of 126 peers, in which a rumor makes 8 healthy peers suspects at once. All of them have refuted it already.
struct TestSuspects : public TestProtocol {
	static constexpr uint32 Peers    = 126;
	static constexpr uint32 Suspects = 8;  ///< All ids from 2 on. The accuser is the last peer.

	/// Let 60 s pass, and count the deaths. Until @p worksFromMs, nothing that the engine sends arrives.
	uint32 countDeaths(TribeEngine& engine, TimestampMs worksFromMs) const {
		auto const addressOf = [](NodeID id) {
			return makeIPv4Address(10, 0, 1, static_cast<uint8>(id.value), 5670);
		};
		for (uint32 i = 0; i < Peers; ++i) {
			NodeInfo const peer{.id = {2U + i}, .gen = 1};
			EXPECT_TRUE(engine.onMessage(0, addressOf(peer.id), ConnectRequest{.nodeInfo = peer}).isOk());
		}

		NodeInfo const accuser{.id = {1U + Peers}, .gen = 1};
		GossipList     rumors{};
		for (uint32 i = 0; i < Suspects; ++i) {
			EXPECT_TRUE(rumors.push_back(GossipItem{
					.kind = GossipKind::Suspect,
					.node = NodeInfo{.id = {2U + i}, .gen = 1},
					.from = accuser.id,
			}).isOk());
		}
		EXPECT_TRUE(engine.onMessage(10, addressOf(accuser.id), PingMessage{
				.seqNo    = 1,
				.origin   = accuser,
				.targetId = selfNodeInfo.id,
				.gossip   = rumors,
		}).isOk());

		uint32 deaths = 0;
		for (TimestampMs now = 20; now < 60000; now += 10) {
			auto const out = engine.onTick(now).unwrap();
			for (auto const& event : out.events) {
				deaths += std::holds_alternative<PeerDead>(event) ? 1U : 0U;
			}
			for (auto const& directive : out.directives) {
				auto const& sent = std::get<SendDatagram>(directive);
				auto const* ping = std::get_if<PingMessage>(&sent.message);
				if (!ping || now < worksFromMs) {
					continue;
				}
				bool const isSuspect = ping->targetId.value < 2U + Suspects;
				EXPECT_TRUE(engine.onMessage(now, sent.destination, AckMessage{
						.seqNo     = ping->seqNo,
						.responder = NodeInfo{.id = ping->targetId, .gen = isSuspect ? 2U : 1U},
				}).isOk());
			}
		}

		return deaths;
	}

	static void expectAllRefuted(TribeEngine const& engine) {
		EXPECT_EQ(Peers, engine.model().members().size());
		for (uint32 i = 0; i < Suspects; ++i) {
			auto const peer = engine.model().findMember(NodeID{2U + i});
			ASSERT_TRUE(peer.isSome());
			EXPECT_TRUE(TribeModel::isAlive(*peer));
			EXPECT_EQ(2U, (*peer).generation);
		}
	}
};


// A round of all peers takes 126 s, and a suspect has 51 s.
TEST_F(TestSuspects, allAreProbedBeforeTheirTimeRunsOut) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 128, .targetPeers = 96});

	EXPECT_EQ(0U, countDeaths(engine, 0));
	expectAllRefuted(engine);
}


TEST_F(TestSuspects, areAskedAgainWhenTheNetworkLostTheFirstProbe) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 128, .targetPeers = 96});

	EXPECT_EQ(0U, countDeaths(engine, 10000));
	expectAllRefuted(engine);
}


TEST_F(TestProtocol, rumorsAboutAnEarlierIncarnationAreAnsweredWithAlive) {
	for (auto const kind : {GossipKind::Suspect, GossipKind::Dead}) {
		NodeInfo const self{.id = selfNodeInfo.id, .gen = 5};
		auto           engine = makeTribeEngine(self, selfAddr, MembershipSettings{}, 42).unwrap();
		ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());

		GossipList rumors{};
		ASSERT_TRUE(rumors.push_back(GossipItem{
				.kind = kind,
				.node = NodeInfo{.id = self.id, .gen = 4},
				.from = otherNodeInfo.id,
		}).isOk());
		PingMessage const ping{.seqNo = 1, .origin = peerNodeInfo, .targetId = self.id, .gossip = rumors};
		auto const        out = engine.onMessage(10, remoteAddr, ping).unwrap();

		// The answer already carries the news. It is no new refutation, and no sign that this node is slow.
		EXPECT_EQ(self, engine.self());
		EXPECT_EQ(0U, engine.localHealthMultiplier());
		EXPECT_TRUE(out.events.empty());
		ASSERT_EQ(1U, out.directives.size());
		auto const& ack = std::get<AckMessage>(std::get<SendDatagram>(out.directives[0]).message);
		GossipItem const alive{.kind = GossipKind::Alive, .node = self, .from = self.id, .address = selfAddr};
		EXPECT_TRUE(ack.gossip.contains(alive));

		// Hearing the rumor again does not start the news anew while it is still being passed on.
		ASSERT_TRUE(engine.onMessage(20, remoteAddr, ping).isOk());
		uint32 found = 0;
		for (auto const& entry : engine.gossipQueue()) {
			if (entry.item == alive) {
				++found;
				EXPECT_EQ(2U, entry.txCount);
			}
		}
		EXPECT_EQ(1U, found);
	}
}


TEST_F(TestProtocol, suspicionIsOnlyPassedOnByThoseWhoFoundIt) {
	auto       engine     = makeEngine();
	auto const isPassedOn = [&engine, this](NodeID suspect) {
		for (auto const& entry : engine.gossipQueue()) {
			if (entry.item.node.id == suspect && entry.item.kind == GossipKind::Suspect) {
				EXPECT_EQ(selfNodeInfo.id, entry.item.from);
				return true;
			}
		}
		return false;
	};
	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
	ASSERT_TRUE(engine.onMessage(0, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());

	// A rumor is believed, and has an effect here, but goes no further. Not even when it names this node as its origin.
	for (auto const from : {otherNodeInfo.id, selfNodeInfo.id}) {
		GossipList rumors{};
		ASSERT_TRUE(rumors.push_back(GossipItem{.kind = GossipKind::Suspect, .node = peerNodeInfo, .from = from}).isOk());
		ASSERT_TRUE(engine.onMessage(10, otherAddr, PingMessage{
				.seqNo = 1, .origin = otherNodeInfo, .targetId = selfNodeInfo.id, .gossip = rumors}).isOk());
		EXPECT_TRUE(TribeModel::isSuspected(*engine.model().findMember(peerNodeInfo.id)));
		EXPECT_FALSE(isPassedOn(peerNodeInfo.id));
	}

	// Nobody answers, so the probes fail here as well. That is a finding of this node.
	for (TimestampMs now = 20; now < 10000 && !isPassedOn(peerNodeInfo.id); now += 10) {
		ASSERT_TRUE(engine.onTick(now).isOk());
	}
	EXPECT_TRUE(isPassedOn(peerNodeInfo.id));
}


TEST_F(TestProtocol, whoKnowsANewerIncarnationAnswersForTheSuspect) {
	NodeInfo const refuted{.id = peerNodeInfo.id, .gen = 7};
	auto const     answerTo = [&](GossipKind kind, uint32 rumoredGen) {
		auto engine = makeEngine();
		EXPECT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = refuted}).isOk());
		EXPECT_TRUE(engine.onMessage(0, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());
		// Until the news that they joined is gone.
		for (uint32 i = 0; i < 100U && !engine.gossipQueue().empty(); ++i) {
			EXPECT_TRUE(engine.onMessage(5, otherAddr, PingMessage{
					.seqNo = 1, .origin = otherNodeInfo, .targetId = selfNodeInfo.id}).isOk());
		}
		EXPECT_TRUE(engine.gossipQueue().empty());

		GossipList rumors{};
		EXPECT_TRUE(rumors.push_back(GossipItem{
				.kind = kind, .node = {.id = refuted.id, .gen = rumoredGen}, .from = otherNodeInfo.id}).isOk());
		auto const out = engine.onMessage(10, otherAddr, PingMessage{
				.seqNo = 2, .origin = otherNodeInfo, .targetId = selfNodeInfo.id, .gossip = rumors}).unwrap();
		return std::get<AckMessage>(std::get<SendDatagram>(out.directives[0]).message).gossip;
	};

	// The answer has the incarnation that the suspect chose itself. Nobody else may raise it.
	GossipItem const alive{.kind = GossipKind::Alive, .node = refuted, .from = selfNodeInfo.id, .address = remoteAddr};
	for (auto const kind : {GossipKind::Suspect, GossipKind::Dead}) {
		EXPECT_TRUE(answerTo(kind, 3).contains(alive));
		// About the current incarnation, this node knows no better.
		EXPECT_FALSE(answerTo(kind, refuted.gen).contains(alive));
	}
}


TEST_F(TestProtocol, nobodyAnswersForAPeerThatIsSuspectedHereToo) {
	NodeInfo const suspect{.id = peerNodeInfo.id, .gen = 7};
	auto           engine = makeEngine();
	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = suspect}).isOk());
	ASSERT_TRUE(engine.onMessage(0, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());
	for (uint32 i = 0; !engine.gossipQueue().empty(); ++i) {
		ASSERT_LT(i, 100U);
		ASSERT_TRUE(engine.onMessage(5, otherAddr, PingMessage{
				.seqNo = 1, .origin = otherNodeInfo, .targetId = selfNodeInfo.id}).isOk());
	}

	for (auto const gen : {suspect.gen, 3U}) {
		GossipList rumors{};
		ASSERT_TRUE(rumors.push_back(GossipItem{
				.kind = GossipKind::Suspect, .node = {.id = suspect.id, .gen = gen}, .from = otherNodeInfo.id}).isOk());
		ASSERT_TRUE(engine.onMessage(10, otherAddr, PingMessage{
				.seqNo = 2, .origin = otherNodeInfo, .targetId = selfNodeInfo.id, .gossip = rumors}).isOk());
	}
	EXPECT_TRUE(engine.gossipQueue().empty());
}
