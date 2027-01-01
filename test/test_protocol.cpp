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

#include <algorithm>
#include <limits>
#include <type_traits>
#include <vector>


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


TEST_F(TestProtocol, answerToAnyRequestFitsIntoADatagram) {
	auto engine = makeEngine(MembershipSettings{.samplingRate = Gossip::MaxSamplesPerPacket});
	for (uint32 i = 0; i < 2U * Gossip::MaxSamplesPerPacket; ++i) {
		auto address = Address{.family = AddressFamily::IPv6, .port = 5670};  // Take the most room
		address.bytes[0]  = 0xFDU;
		address.bytes[15] = static_cast<byte>(i + 1U);
		ASSERT_TRUE(engine.onMessage(0, address, ConnectRequest{.nodeInfo = {.id = {10U + i}, .gen = 1}}).isOk());
	}

	auto const out = engine.onMessage(100, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo, .token = 77}).unwrap();
	ASSERT_EQ(1U, out.directives.size());
	auto const& answer = std::get<SendDatagram>(out.directives[0]).message;
	ASSERT_TRUE(std::holds_alternative<ConnectResponseAck>(answer));
	EXPECT_TRUE(std::get<ConnectResponseAck>(answer).sample.full());
	EXPECT_EQ(77U, std::get<ConnectResponseAck>(answer).token);
	EXPECT_EQ(peerNodeInfo.id, std::get<ConnectResponseAck>(answer).to);
	ByteBuffer<Gossip::MaxMessageSize> buffer{};
	ByteWriter                         writer{buffer};
	EXPECT_TRUE(MessageWriter(writer, GroupID{.value = 1}).write(answer).isOk());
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
	EXPECT_EQ(JoinRefusal::Overloaded, std::get<ConnectResponseRedirect>(redirMsg).reason);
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
								 NackMessage{.seqNo = ping.seqNo, .from = pingReq.to, .targetId = ping.targetId}).isOk());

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


/// A node with two peers, of which one at a time is probed, and the other one can help.
struct TestHelpers : public TestProtocol {
	static constexpr uint32 AckTimeoutMs = 300;

	void SetUp() override {
		TestProtocol::SetUp();
		_engine = makeEngine(MembershipSettings{
				.maxPeers           = 4,
				.targetPeers        = 2,
				.probeIntervalMs    = 1000,
				.ackTimeoutMs       = AckTimeoutMs,
				.indirectProbeCount = 1,
		});
		ASSERT_TRUE(_engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
		ASSERT_TRUE(_engine.onMessage(0, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());
	}

	/// Wait for the next probe.
	void probe() {
		auto out = _engine.onTick(_now).unwrap();
		for (uint32 i = 0; i < 500 && out.directives.empty(); ++i) {
			_now += 10;
			out = _engine.onTick(_now).unwrap();
		}
		ASSERT_EQ(1U, out.directives.size());
		auto const& sent = std::get<SendDatagram>(out.directives[0]);
		ASSERT_TRUE(std::holds_alternative<PingMessage>(sent.message));
		_ping   = std::get<PingMessage>(sent.message);
		_target = (_ping.targetId == peerNodeInfo.id) ? peerNodeInfo : otherNodeInfo;
	}

	/// The time for a direct answer ends. @return Number of helpers that are asked.
	std::size_t missAnswer() {
		_now += _engine.effectiveAckTimeoutMs();
		auto const out = _engine.onTick(_now).unwrap();
		for (auto const& directive : out.directives) {
			EXPECT_TRUE(std::holds_alternative<PingRequestMessage>(std::get<SendDatagram>(directive).message));
		}
		EXPECT_TRUE(out.events.empty());

		return out.directives.size();
	}

	void answer() {
		auto const from = (_target.id == peerNodeInfo.id) ? remoteAddr : otherAddr;
		ASSERT_TRUE(_engine.onMessage(_now, from, AckMessage{.seqNo = _ping.seqNo, .responder = _target}).isOk());
	}

	void answerThroughHelper() {
		auto const helper = (_target.id == peerNodeInfo.id) ? otherNodeInfo : peerNodeInfo;
		auto const from   = (_target.id == peerNodeInfo.id) ? otherAddr : remoteAddr;
		ASSERT_TRUE(_engine.onMessage(_now, from, RelayedAckMessage{
				.seqNo = _ping.seqNo, .from = helper.id, .responder = _target}).isOk());
	}

	TribeEngine _engine{};
	TimestampMs _now{0};
	PingMessage _ping{};
	NodeInfo    _target{};
};


TEST_F(TestHelpers, areSparedOnceAnAnswerWasLate) {
	probe();
	EXPECT_EQ(1U, missAnswer());
	_now += 100;
	answer();
	EXPECT_EQ(1U, _engine.stats().counters.probesLate);

	// The peer is slow, which helpers can not change. Its answer gets as much time as before.
	probe();
	EXPECT_EQ(0U, missAnswer());
	_now += (2U * AckTimeoutMs) - 1U;
	ASSERT_TRUE(_engine.onTick(_now).unwrap().events.empty());
	answer();
	EXPECT_EQ(2U, _engine.stats().counters.probesLate);
	EXPECT_EQ(0U, _engine.stats().counters.suspected);
	EXPECT_EQ(0U, _engine.localHealthMultiplier());
}


TEST_F(TestHelpers, thatAreSparedDoNotKeepASilentPeerAlive) {
	probe();
	EXPECT_EQ(1U, missAnswer());
	answer();

	probe();
	EXPECT_EQ(0U, missAnswer());
	_now += 2U * AckTimeoutMs;
	auto const out = _engine.onTick(_now).unwrap();
	ASSERT_EQ(1U, out.events.size());
	ASSERT_TRUE(std::holds_alternative<PeerSuspected>(out.events[0]));
	EXPECT_EQ(_target.id, std::get<PeerSuspected>(out.events[0]).node.id);
	// Nobody could say whether this node is the slow one.
	EXPECT_EQ(1U, _engine.localHealthMultiplier());
}


TEST_F(TestHelpers, areAskedAgainAfterEnoughAnswersInTime) {
	probe();
	EXPECT_EQ(1U, missAnswer());
	answer();

	for (uint32 i = 0; i < 9; ++i) {
		probe();
		answer();
	}
	probe();
	EXPECT_EQ(0U, missAnswer()) << "nine tenths of an ask";
	answer();

	for (uint32 i = 0; i < 10; ++i) {
		probe();
		answer();
	}
	probe();
	EXPECT_EQ(1U, missAnswer());
}


TEST_F(TestHelpers, areAskedEachTimeWhileAnswersGetLost) {
	for (uint32 i = 0; i < 20; ++i) {
		probe();
		EXPECT_EQ(1U, missAnswer());
		answerThroughHelper();
	}
	EXPECT_EQ(0U, _engine.stats().counters.probesLate);
	EXPECT_EQ(0U, _engine.stats().counters.suspected);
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
			.from = NodeID{.low = 3},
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
			.from = NodeID{.low = 4},
	}).isOk());
	ASSERT_TRUE(g2.push_back(GossipItem{
			.kind = GossipKind::Suspect,
			.node = peerNodeInfo,
			.from = NodeID{.low = 5},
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
	auto engine = makeEngine(MembershipSettings{.tombstoneTtlMs = 5000, .maxClockSkewMs = 2500});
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

	// Self-address is ignored cleanly; valid bootstrap is tracked and asked in the next tick.
	ASSERT_TRUE(engine.addBootstrap(selfAddr, 0).isOk());
	EXPECT_TRUE(engine.bootstraps().empty());

	ASSERT_TRUE(engine.addBootstrap(remoteAddr, 0).isOk());
	ASSERT_EQ(1U, engine.bootstraps().size());
	EXPECT_EQ(0U, *engine.nextDeadlineMs());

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


namespace {

/// Destinations of the ConnectRequests in the output.
std::vector<Address>
askedForJoin(StepOutput const& out) {
	std::vector<Address> asked{};
	for (auto const& directive : out.directives) {
		auto const* const send = std::get_if<SendDatagram>(&directive);
		if (send && std::holds_alternative<ConnectRequest>(send->message)) {
			asked.push_back(send->destination);
		}
	}

	return asked;
}

}  // anonymous namespace


TEST_F(TestProtocol, bootstrapsAreAskedOneAtATime) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 4, .targetPeers = 2, .maxBootstraps = 20});
	for (uint8 i = 0; i < 20; ++i) {
		ASSERT_TRUE(engine.addBootstrap(makeIPv4Address(10, 0, 1, i, 5670), 0).isOk());
	}
	EXPECT_EQ(20U, engine.bootstraps().size());
	EXPECT_TRUE(engine.addBootstrap(makeIPv4Address(10, 0, 1, 20, 5670), 0).isError());

	// Nobody answers: it is the turn of each of them before the first is asked again.
	std::vector<Address> asked{};
	TimestampMs          now = 0;
	while (asked.size() < 20U && now < 400000U) {
		auto const out = askedForJoin(engine.onTick(now).unwrap());
		ASSERT_LE(out.size(), 1U) << "at " << now;
		for (auto const& address : out) {
			EXPECT_EQ(asked.end(), std::find(asked.begin(), asked.end(), address));
			asked.push_back(address);
		}
		ASSERT_GT(*engine.nextDeadlineMs(), now);
		now = *engine.nextDeadlineMs();
	}
	EXPECT_EQ(20U, asked.size());
}


TEST_F(TestProtocol, bootstrapsAreAllAskedIfTheFirstHasRoom) {
	for (bool const hasRoom : {true, false}) {
		auto engine = makeEngine(MembershipSettings{.maxPeers = 8, .targetPeers = 6});
		for (uint8 i = 0; i < 4; ++i) {
			ASSERT_TRUE(engine.addBootstrap(makeIPv4Address(10, 0, 1, i, 5670), 0).isOk());
		}
		auto const first = engine.onTick(0).unwrap();
		ASSERT_EQ(1U, askedForJoin(first).size());
		auto const& send = std::get<SendDatagram>(first.directives[0]);
		ASSERT_TRUE(engine.onMessage(10, send.destination, ConnectResponseAck{
				.token     = std::get<ConnectRequest>(send.message).token,
				.self      = peerNodeInfo,
				.peerCount = hasRoom ? 1U : 8U,
				.capacity  = 8,
		}).isOk());

		// In a young cluster, the others may know nobody yet.
		EXPECT_EQ(hasRoom ? 3U : 0U, askedForJoin(engine.onTick(11).unwrap()).size());
	}
}


TEST_F(TestProtocol, fullNodeSendsNewcomersOnAboveTheLimit) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 8, .targetPeers = 4, .maxSplitsPerSecond = 3});
	auto const join = [&engine](uint8 number, TimestampMs nowMs) {
		return engine.onMessage(nowMs, makeIPv4Address(10, 0, 2, number, 5670),
								ConnectRequest{.nodeInfo = {.id = {100U + number}, .gen = 1}}).unwrap();
	};
	uint8 number = 0;
	for (; number < 8; ++number) {
		static_cast<void>(join(number, 10000));
	}
	ASSERT_TRUE(engine.model().membersFull());

	for (TimestampMs const nowMs : {20000U, 21000U}) {
		uint32               accepted = 0;
		std::vector<Address> alternatives{};
		for (int i = 0; i < 40; ++i) {
			auto const newcomer = makeIPv4Address(10, 0, 2, number, 5670);
			auto const out = join(number, nowMs);
			for (auto const& directive : out.directives) {
				auto const& send = std::get<SendDatagram>(directive);
				if (send.destination != newcomer) {
					continue;
				}
				accepted += std::holds_alternative<ConnectResponseAck>(send.message) ? 1U : 0U;
				if (auto const* const redirect = std::get_if<ConnectResponseRedirect>(&send.message); redirect) {
					EXPECT_TRUE(engine.model().isActiveMemberAddress(redirect->altAddress));
					if (std::find(alternatives.begin(), alternatives.end(), redirect->altAddress) == alternatives.end()) {
						alternatives.push_back(redirect->altAddress);
					}
				}
			}
			++number;
		}
		EXPECT_EQ(3U, accepted);
		EXPECT_GE(alternatives.size(), 5U) << "one peer would have to take them all";
	}
}


TEST_F(TestProtocol, checkLinksAFullViewToPeersOfABootstrap) {
	auto engine = makeEngine(MembershipSettings{
			.maxPeers         = 3,
			.targetPeers      = 1,
			.probeIntervalMs  = 1000000,
			.bootstrapCheckMs = 5000,
	});
	for (uint8 i = 0; i < 3; ++i) {
		ASSERT_TRUE(engine.onMessage(0, makeIPv4Address(10, 0, 2, i, 5670),
									 ConnectRequest{.nodeInfo = {.id = {100U + i}, .gen = 1}}).isOk());
	}
	ASSERT_TRUE(engine.addBootstrap(remoteAddr, 0).isOk());
	ASSERT_TRUE(engine.model().membersFull());

	TimestampMs const checkAt = *engine.nextDeadlineMs();
	ASSERT_LE(checkAt, 5001U);
	auto const check = engine.onTick(checkAt).unwrap();
	ASSERT_EQ(1U, check.directives.size());
	auto const& ping = std::get<SendDatagram>(check.directives[0]);
	EXPECT_EQ(remoteAddr, ping.destination);

	AckMessage answer{.seqNo = std::get<PingMessage>(ping.message).seqNo, .responder = peerNodeInfo};
	ASSERT_TRUE(answer.sample.push_back(PeerSample{.node = otherNodeInfo, .address = otherAddr}).isOk());
	ASSERT_TRUE(engine.onMessage(checkAt + 10, remoteAddr, answer).isOk());
	EXPECT_TRUE(engine.model().findMember(peerNodeInfo.id).isNone()) << "the entry point keeps its places";

	auto const request = engine.onTick(checkAt + 11).unwrap();
	ASSERT_EQ(std::vector<Address>{otherAddr}, askedForJoin(request));
	EXPECT_GT(*engine.nextDeadlineMs(), checkAt + 11);

	auto const linked = engine.onMessage(checkAt + 20, otherAddr, ConnectResponseAck{
			.token     = std::get<ConnectRequest>(std::get<SendDatagram>(request.directives[0]).message).token,
			.self      = otherNodeInfo,
			.peerCount = 3,
			.capacity  = 3,
	}).unwrap();
	EXPECT_TRUE(engine.model().findMember(otherNodeInfo.id).isSome());
	EXPECT_EQ(3U, engine.model().members().size());
	EXPECT_TRUE(std::any_of(linked.directives.begin(), linked.directives.end(), [](auto const& directive) {
		auto const* const send = std::get_if<SendDatagram>(&directive);
		return send && std::holds_alternative<DisconnectMessage>(send->message);
	})) << "one of the old peers is told";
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
			ASSERT_TRUE(engine.onMessage(now, addressOf(peer.id.low), DisconnectMessage{.nodeInfo = peer}).isOk());
			break;
		case 1:
		case 2:
			ASSERT_TRUE(engine.onMessage(now, addressOf(peer.id.low), ConnectRequest{.nodeInfo = peer}).isOk());
			break;
		case 3:
			ASSERT_TRUE(gossip.push_back(GossipItem{
					.kind = GossipKind::Alive, .node = peer, .from = peer.id, .address = addressOf(peer.id.low)}).isOk());
			break;
		default:
			ASSERT_TRUE(gossip.push_back(GossipItem{
					.kind = GossipKind::Suspect,
					.node = NodeInfo{.id = peer.id, .gen = known ? (*known).generation : 0U},
					.from = NodeID{.low = 50U + next(5)}}).isOk());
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
				.targetId      = NodeID{.low = 1000U + i},
				.targetAddress = makeIPv4Address(10, 0, 2, static_cast<uint8>(i + 1U), 5670),
		}).unwrap();
		ASSERT_EQ(1U, out.directives.size());
		EXPECT_TRUE(std::holds_alternative<PingMessage>(std::get<SendDatagram>(out.directives[0]).message));
	}

	// The 17th relay request must receive an immediate Nack instead of being dropped silently.
	auto const overflow = engine.onMessage(100, remoteAddr, PingRequestMessage{
			.seqNo         = 999U,
			.origin        = peerNodeInfo,
			.targetId      = NodeID{.low = 2000U},
			.targetAddress = otherAddr,
	}).unwrap();
	ASSERT_EQ(1U, overflow.directives.size());
	auto const& send = std::get<SendDatagram>(overflow.directives[0]);
	EXPECT_EQ(remoteAddr, send.destination);
	ASSERT_TRUE(std::holds_alternative<NackMessage>(send.message));
	EXPECT_EQ(999U, std::get<NackMessage>(send.message).seqNo);
	EXPECT_EQ(NodeID{.low = 2000U}, std::get<NackMessage>(send.message).targetId);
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
	ASSERT_TRUE(engine.onMessage(200, asked, ConnectResponseAck{.token = token, .self = peerNodeInfo}).isOk());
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

	ASSERT_TRUE(engine.onMessage(100, remoteAddr, ConnectResponseAck{.token = token, .self = peerNodeInfo}).isOk());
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
			return makeIPv4Address(10, 0, 1, static_cast<uint8>(id.low), 5670);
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
				bool const isSuspect = ping->targetId.low < 2U + Suspects;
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

	for (auto const gen : {suspect.gen, uint64{3}}) {
		GossipList rumors{};
		ASSERT_TRUE(rumors.push_back(GossipItem{
				.kind = GossipKind::Suspect, .node = {.id = suspect.id, .gen = gen}, .from = otherNodeInfo.id}).isOk());
		ASSERT_TRUE(engine.onMessage(10, otherAddr, PingMessage{
				.seqNo = 2, .origin = otherNodeInfo, .targetId = selfNodeInfo.id, .gossip = rumors}).isOk());
	}
	EXPECT_TRUE(engine.gossipQueue().empty());
}


/// A node with one peer that names others in its answers. Those hold the peer as well.
struct TestOtherHolders : public TestProtocol {
	static constexpr TimestampMs LongAfter = 10000;  ///< Nothing was heard of the peer for so long that it may be dead.

	static Address holderAddress(uint32 i) { return makeIPv4Address(10, 0, 2, static_cast<uint8>(i), 5670); }

	/// Let the peer @p owner name holder @p i, or a candidate that it only heard of.
	void name(TribeEngine& engine, NodeInfo owner, Address const& ownerAddress, uint32 i, uint32 gen = 1) const {
		SampleList sample{};
		ASSERT_TRUE(sample.push_back(PeerSample{
				.node = {.id = {100U + i}, .gen = gen}, .address = holderAddress(i), .age = 0}).isOk());
		ASSERT_TRUE(engine.onMessage(5, ownerAddress, PingMessage{
				.seqNo = 1, .origin = owner, .targetId = selfNodeInfo.id, .sample = sample}).isOk());
	}

	/// Its view is full enough with one peer, so it tells others.
	TribeEngine makeEngineWithPeer(MembershipSettings settings = {}) {
		settings.targetPeers = 1;
		auto engine = makeEngine(settings);
		EXPECT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());

		return engine;
	}

	/// Who was told of @p kind about @p subject by a message of its own.
	static std::vector<Address> told(StepOutput const& out, GossipKind kind, NodeInfo subject) {
		std::vector<Address> result{};
		for (auto const& directive : out.directives) {
			auto const& sent = std::get<SendDatagram>(directive);
			auto const* ping = std::get_if<PingMessage>(&sent.message);
			if (ping && ping->targetId == NodeID{0} && ping->gossip.size() == 1U
				&& ping->gossip[0].kind == kind && ping->gossip[0].node == subject) {
				EXPECT_NE(0U, ping->seqNo);
				EXPECT_TRUE(ping->sample.empty());  // Or the receiver would take it for a probe, and disconnect.
				result.push_back(sent.destination);
			}
		}

		return result;
	}
};


TEST_F(TestOtherHolders, areToldOfADeathOnce) {
	for (auto const kind : {GossipKind::Dead, GossipKind::Left}) {
		auto engine = makeEngineWithPeer();
		name(engine, peerNodeInfo, remoteAddr, 1);
		name(engine, peerNodeInfo, remoteAddr, 2);
		name(engine, peerNodeInfo, remoteAddr, 2);     // Known already
		name(engine, peerNodeInfo, remoteAddr, 3, 0);  // Only a candidate

		GossipList news{};
		ASSERT_TRUE(news.push_back(GossipItem{.kind = kind, .node = peerNodeInfo, .from = otherNodeInfo.id}).isOk());
		PingMessage const ping{.seqNo = 1, .origin = otherNodeInfo, .targetId = selfNodeInfo.id, .gossip = news};
		std::vector<Address> const expected{holderAddress(1), holderAddress(2)};
		EXPECT_EQ(expected, told(engine.onMessage(LongAfter, otherAddr, ping).unwrap(), kind, peerNodeInfo));

		// The peer is gone, so the news ends here.
		EXPECT_TRUE(told(engine.onMessage(LongAfter + 10, otherAddr, ping).unwrap(), kind, peerNodeInfo).empty());
	}
}


TEST_F(TestOtherHolders, areLearnedFromAnAckAsWell) {
	auto       engine = makeEngineWithPeer();
	SampleList sample{};
	ASSERT_TRUE(sample.push_back(PeerSample{
			.node = {.id = {101}, .gen = 1}, .address = holderAddress(1), .age = 0}).isOk());
	ASSERT_TRUE(sample.push_back(PeerSample{.node = selfNodeInfo, .address = selfAddr, .age = 0}).isOk());
	ASSERT_TRUE(engine.onMessage(5, remoteAddr, AckMessage{
			.seqNo = 1, .responder = peerNodeInfo, .sample = sample}).isOk());

	auto const out = engine.onMessage(10, remoteAddr, LeaveMessage{.nodeInfo = peerNodeInfo}).unwrap();
	EXPECT_EQ(std::vector<Address>{holderAddress(1)}, told(out, GossipKind::Left, peerNodeInfo));
}


TEST_F(TestOtherHolders, areToldOfOurOwnFindingButNotOfAHeardSuspicion) {
	for (bool const isHeardFirst : {false, true}) {
		auto engine = makeEngineWithPeer();
		name(engine, peerNodeInfo, remoteAddr, 1);
		ASSERT_TRUE(engine.onMessage(5, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());
		if (isHeardFirst) {
			GossipList rumor{};
			ASSERT_TRUE(rumor.push_back(GossipItem{
					.kind = GossipKind::Suspect, .node = peerNodeInfo, .from = otherNodeInfo.id}).isOk());
			auto const out = engine.onMessage(10, otherAddr, PingMessage{
					.seqNo = 1, .origin = otherNodeInfo, .targetId = selfNodeInfo.id, .gossip = rumor}).unwrap();
			ASSERT_TRUE(TribeModel::isSuspected(*engine.model().findMember(peerNodeInfo.id)));
			EXPECT_TRUE(told(out, GossipKind::Suspect, peerNodeInfo).empty());
		}

		// The peer does not answer, neither to this node nor to the other one, until it is declared dead.
		std::size_t suspicions = 0;
		std::size_t deaths     = 0;
		for (TimestampMs now = 20; now < 60000; now += 10) {
			auto const out = engine.onTick(now).unwrap();
			suspicions += told(out, GossipKind::Suspect, peerNodeInfo).size();
			deaths     += told(out, GossipKind::Dead, peerNodeInfo).size();
			for (auto const& directive : out.directives) {
				auto const& sent = std::get<SendDatagram>(directive);
				if (sent.destination != otherAddr) {
					continue;
				}
				if (auto const* ping = std::get_if<PingMessage>(&sent.message); ping) {
					ASSERT_TRUE(engine.onMessage(now, otherAddr, AckMessage{
							.seqNo = ping->seqNo, .responder = otherNodeInfo}).isOk());
				} else if (auto const* req = std::get_if<PingRequestMessage>(&sent.message); req) {
					ASSERT_TRUE(engine.onMessage(now, otherAddr, NackMessage{
							.seqNo = req->seqNo, .from = otherNodeInfo.id, .targetId = req->targetId}).isOk());
				}
			}
		}
		EXPECT_EQ(isHeardFirst ? 0U : 1U, suspicions);
		EXPECT_EQ(1U, deaths);
		EXPECT_EQ(1U, engine.model().members().size());
	}
}


TEST_F(TestOtherHolders, onlyTheNewestAreKept) {
	auto engine = makeEngineWithPeer();
	for (uint32 i = 1; i <= 100U; ++i) {
		name(engine, peerNodeInfo, remoteAddr, i);
		auto const holders = (*engine.model().findMember(peerNodeInfo.id)).otherHolders;
		EXPECT_TRUE(holders.contains(holderAddress(i)));
		EXPECT_EQ(std::min<std::size_t>(i, Peer::MaxOtherHolders), holders.size());
	}
}


TEST_F(TestOtherHolders, manyDeathsLeaveRoomForTheAnswer) {
	auto       engine = makeEngine(MembershipSettings{.maxPeers = 16, .targetPeers = 8});
	GossipList news{};
	for (uint32 i = 0; i < Gossip::MaxGossipPerPacket; ++i) {
		NodeInfo const peer{.id = {10U + i}, .gen = 1};
		auto const     address = makeIPv4Address(10, 0, 1, static_cast<uint8>(i), 5670);
		ASSERT_TRUE(engine.onMessage(0, address, ConnectRequest{.nodeInfo = peer}).isOk());
		for (uint32 k = 0; k < Peer::MaxOtherHolders; ++k) {
			name(engine, peer, address, 1U + (i * 4U) + k);
		}
		ASSERT_TRUE(news.push_back(GossipItem{
				.kind = GossipKind::Dead, .node = peer, .from = otherNodeInfo.id}).isOk());
	}

	auto const out = engine.onMessage(LongAfter, otherAddr, PingMessage{
			.seqNo = 9, .origin = otherNodeInfo, .targetId = selfNodeInfo.id, .gossip = news}).unwrap();
	EXPECT_TRUE(engine.model().members().empty());
	ASSERT_EQ(TribeEngine::MaxDirectivesWithNews + 1U, out.directives.size());
	auto const& last = std::get<SendDatagram>(out.directives[TribeEngine::MaxDirectivesWithNews]);
	EXPECT_EQ(otherAddr, last.destination);
	ASSERT_TRUE(std::holds_alternative<AckMessage>(last.message));
	EXPECT_EQ(9U, std::get<AckMessage>(last.message).seqNo);
}


TEST_F(TestOtherHolders, areLeftAloneByWhoOnlyKnowsConfiguredPeersOrLeaves) {
	auto closed = makeEngineWithPeer(MembershipSettings{.isPromiscuous = false});
	name(closed, peerNodeInfo, remoteAddr, 1);
	EXPECT_TRUE(closed.onMessage(10, remoteAddr, LeaveMessage{.nodeInfo = peerNodeInfo}).unwrap().directives.empty());

	auto leaving = makeEngineWithPeer();
	name(leaving, peerNodeInfo, remoteAddr, 1);
	ASSERT_TRUE(leaving.leave(10).isOk());
	EXPECT_TRUE(leaving.onMessage(20, remoteAddr, LeaveMessage{.nodeInfo = peerNodeInfo}).unwrap().directives.empty());
}


TEST_F(TestOtherHolders, areNotToldByANodeThatIsSlowItself) {
	auto engine = makeEngineWithPeer();
	name(engine, peerNodeInfo, remoteAddr, 1);
	ASSERT_TRUE(engine.onMessage(10, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());

	// Nobody answers at all, not even those who should relay. So it is this node that has a problem.
	std::size_t suspicions = 0;
	std::size_t messages   = 0;
	for (TimestampMs now = 20; now < 120000; now += 10) {
		auto const out = engine.onTick(now).unwrap();
		for (auto const& event : out.events) {
			suspicions += std::holds_alternative<PeerSuspected>(event) ? 1U : 0U;
		}
		messages += told(out, GossipKind::Suspect, peerNodeInfo).size();
		messages += told(out, GossipKind::Dead, peerNodeInfo).size();
	}
	EXPECT_GE(suspicions, 2U);
	EXPECT_EQ(0U, messages);
	EXPECT_TRUE(engine.model().members().empty());
}


TEST_F(TestProtocol, aPeerThatWasHeardSinceIsAskedBeforeItsDeathIsBelieved) {
	auto const hearOfDeathAt = [this](TribeEngine& engine, TimestampMs now) {
		GossipList news{};
		EXPECT_TRUE(news.push_back(GossipItem{
				.kind = GossipKind::Dead, .node = peerNodeInfo, .from = otherNodeInfo.id}).isOk());
		return engine.onMessage(now, otherAddr, PingMessage{
				.seqNo = 1, .origin = otherNodeInfo, .targetId = selfNodeInfo.id, .gossip = news}).unwrap();
	};
	constexpr TimestampMs Heard = 1000;
	auto const makeEngineThatHeard = [&, this]() {
		auto engine = makeEngine();
		EXPECT_TRUE(engine.onMessage(Heard, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
		return engine;
	};

	// Nobody is declared dead within 4 s of its last answer, so an older one is believed.
	auto believing = makeEngineThatHeard();
	static_cast<void>(hearOfDeathAt(believing, Heard + 4000U));
	EXPECT_TRUE(believing.model().members().empty());

	// This one is asked at once. It is alive, refutes, and stays.
	auto doubting = makeEngineThatHeard();
	static_cast<void>(hearOfDeathAt(doubting, Heard + 3999U));
	ASSERT_EQ(1U, doubting.model().members().size());
	EXPECT_TRUE(TribeModel::isSuspected(doubting.model().members()[0].peer));
	EXPECT_TRUE(doubting.tombstones().empty());
	auto const asked = doubting.onTick(Heard + 4000U).unwrap();
	bool       isAsked = false;
	for (auto const& directive : asked.directives) {
		auto const& sent = std::get<SendDatagram>(directive);
		auto const* ping = std::get_if<PingMessage>(&sent.message);
		if (ping && sent.destination == remoteAddr) {
			isAsked = true;
			EXPECT_EQ(GossipKind::Suspect, ping->gossip[0].kind);
			ASSERT_TRUE(doubting.onMessage(Heard + 4010U, remoteAddr, AckMessage{
					.seqNo = ping->seqNo, .responder = {.id = peerNodeInfo.id, .gen = 2}}).isOk());
		}
	}
	EXPECT_TRUE(isAsked);
	EXPECT_TRUE(TribeModel::isAlive(doubting.model().members()[0].peer));

	// Without an answer, it is dead after three rounds of probes. Those get longer, as nobody else can be asked here.
	auto waiting = makeEngineThatHeard();
	static_cast<void>(hearOfDeathAt(waiting, Heard + 10U));
	EXPECT_EQ(Heard + 10U + (TribeEngine::RoundsToCheckADeath * 1000U),
			  waiting.model().members()[0].peer.suspicion.deadlineMs);
	for (TimestampMs now = Heard + 20U; now <= Heard + 3010U; now += 10) {
		ASSERT_TRUE(waiting.onTick(now).isOk());
	}
	EXPECT_TRUE(waiting.model().members().empty());
}


TEST_F(TestProtocol, aSlowNodeAsksBeforeItBelievesADeath) {
	auto engine = makeEngine();
	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());

	// Being suspected is a sign that this node is slow.
	GossipList news{};
	ASSERT_TRUE(news.push_back(GossipItem{
			.kind = GossipKind::Suspect, .node = selfNodeInfo, .from = otherNodeInfo.id}).isOk());
	ASSERT_TRUE(news.push_back(GossipItem{
			.kind = GossipKind::Dead, .node = {.id = peerNodeInfo.id, .gen = 5}, .from = otherNodeInfo.id}).isOk());
	ASSERT_TRUE(engine.onMessage(60000, otherAddr, PingMessage{
			.seqNo = 1, .origin = otherNodeInfo, .targetId = selfNodeInfo.id, .gossip = news}).isOk());

	EXPECT_EQ(1U, engine.localHealthMultiplier());
	ASSERT_EQ(1U, engine.model().members().size());
	auto const& peer = engine.model().members()[0].peer;
	EXPECT_TRUE(TribeModel::isSuspected(peer));
	EXPECT_EQ(5U, peer.generation);  // Or its refutation would have to be of an incarnation that is known to be over.
}


TEST_F(TestOtherHolders, areLearnedFromTheAnswerWhenJoining) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 16, .targetPeers = 1});
	ASSERT_TRUE(engine.addSeed(remoteAddr, 0).isOk());
	auto const asked   = engine.onTick(0).unwrap();
	auto const request = std::get<ConnectRequest>(std::get<SendDatagram>(asked.directives[0]).message);

	SampleList sample{};
	ASSERT_TRUE(sample.push_back(PeerSample{.node = {.id = {101}, .gen = 1}, .address = holderAddress(1)}).isOk());
	ASSERT_TRUE(sample.push_back(PeerSample{.node = {.id = {102}, .gen = 0}, .address = holderAddress(2)}).isOk());
	ASSERT_TRUE(engine.onMessage(10, remoteAddr, ConnectResponseAck{
			.token = request.token, .self = peerNodeInfo, .sample = sample}).isOk());

	// No probe was needed.
	auto const out = engine.onMessage(20, remoteAddr, LeaveMessage{.nodeInfo = peerNodeInfo}).unwrap();
	EXPECT_EQ(std::vector<Address>{holderAddress(1)}, told(out, GossipKind::Left, peerNodeInfo));
}


TEST_F(TestOtherHolders, areToldOnlyByWhoHadAFullView) {
	auto const third     = NodeInfo{.id = {4}, .gen = 1};
	auto const thirdAddr = makeIPv4Address(10, 0, 0, 4, 5670);
	auto       engine    = makeEngine(MembershipSettings{.maxPeers = 4, .targetPeers = 2});
	auto const joinAndLeave = [&](TimestampMs now) {
		EXPECT_TRUE(engine.onMessage(now, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
		name(engine, peerNodeInfo, remoteAddr, 1);
		auto const out = engine.onMessage(now + 10, remoteAddr, LeaveMessage{.nodeInfo = peerNodeInfo}).unwrap();
		EXPECT_TRUE(engine.model().findMember(peerNodeInfo.id).isNone());
		peerNodeInfo.gen += 1U;
		return told(out, GossipKind::Left, {.id = peerNodeInfo.id, .gen = peerNodeInfo.gen - 1U}).size();
	};

	EXPECT_EQ(0U, joinAndLeave(10));  // One of two peers: still joining
	ASSERT_TRUE(engine.onMessage(100, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());
	EXPECT_EQ(1U, joinAndLeave(110));

	// It stays so when some peers are gone, or many deaths at once would silence everybody.
	ASSERT_TRUE(engine.onMessage(200, thirdAddr, ConnectRequest{.nodeInfo = third}).isOk());
	ASSERT_TRUE(engine.onMessage(210, otherAddr, LeaveMessage{.nodeInfo = otherNodeInfo}).isOk());
	ASSERT_EQ(1U, engine.model().members().size());
	ASSERT_TRUE(engine.onMessage(220, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
	name(engine, peerNodeInfo, remoteAddr, 1);
	ASSERT_TRUE(engine.onMessage(230, thirdAddr, LeaveMessage{.nodeInfo = third}).isOk());
	EXPECT_EQ(1U, joinAndLeave(240));

	// After losing everybody, it joins anew.
	ASSERT_TRUE(engine.model().members().empty());
	EXPECT_EQ(0U, joinAndLeave(300));
}


TEST_F(TestProtocol, aDeathIsDoubtedForLongerInALargeView) {
	auto const isBelieved = [this](uint32 peers, TimestampMs sinceHeardMs) {
		auto engine = makeEngine(MembershipSettings{.maxPeers = 128, .targetPeers = 96});
		for (uint32 i = 0; i < peers; ++i) {
			EXPECT_TRUE(engine.onMessage(0, makeIPv4Address(10, 0, 1, static_cast<uint8>(i), 5670),
										 ConnectRequest{.nodeInfo = NodeInfo{.id = {10U + i}, .gen = 1}}).isOk());
		}
		GossipList news{};
		EXPECT_TRUE(news.push_back(GossipItem{
				.kind = GossipKind::Dead, .node = {.id = {10}, .gen = 1}, .from = otherNodeInfo.id}).isOk());
		EXPECT_TRUE(engine.onMessage(sinceHeardMs, otherAddr, PingMessage{
				.seqNo = 1, .origin = otherNodeInfo, .targetId = selfNodeInfo.id, .gossip = news}).isOk());
		return engine.model().findMember(NodeID{10}).isNone();
	};

	// The shortest suspicion takes 4 s with up to 9 peers, and 8 s with 99.
	EXPECT_TRUE(isBelieved(5, 4000));
	EXPECT_FALSE(isBelieved(99, 4000));
	EXPECT_FALSE(isBelieved(99, 7999));
	EXPECT_TRUE(isBelieved(99, 8000));
}


// Where no node has room, each one that is asked names another one.
TEST_F(TestProtocol, checkGivesUpWhenItIsOnlySentOn) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 2, .targetPeers = 2, .bootstrapCheckMs = 100000});
	ASSERT_TRUE(engine.addBootstrap(makeIPv4Address(10, 0, 9, 9, 5670), 0).isOk());
	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
	ASSERT_TRUE(engine.onMessage(0, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());

	uint32 checks   = 0;
	uint32 requests = 0;
	uint8  next     = 1;
	for (TimestampMs now = 0; now < 200000; now += 10) {
		auto const out = engine.onTick(now).unwrap();
		for (auto const& directive : out.directives) {
			auto const& sent = std::get<SendDatagram>(directive);
			if (auto const* ping = std::get_if<PingMessage>(&sent.message); ping) {
				bool const isPeer = sent.destination == remoteAddr || sent.destination == otherAddr;
				SampleList sample{};
				if (!isPeer) {
					++checks;
					ASSERT_TRUE(sample.push_back(PeerSample{
							.node = {.id = {50}, .gen = 1}, .address = makeIPv4Address(10, 0, 8, 1, 5670)}).isOk());
				}
				auto const responder = isPeer ? NodeInfo{.id = ping->targetId, .gen = 1} : NodeInfo{.id = {99}, .gen = 1};
				ASSERT_TRUE(engine.onMessage(now, sent.destination, AckMessage{
						.seqNo = ping->seqNo, .responder = responder, .sample = sample}).isOk());
			} else if (auto const* request = std::get_if<ConnectRequest>(&sent.message); request) {
				++requests;
				next = static_cast<uint8>((next % 250U) + 1U);
				ASSERT_TRUE(engine.onMessage(now, sent.destination, ConnectResponseRedirect{
						.token      = request->token,
						.altAddress = makeIPv4Address(10, 0, 7, next, 5670),
						.reason     = JoinRefusal::Overloaded}).isOk());
			}
		}
	}

	EXPECT_GE(checks, 1U);
	EXPECT_GE(requests, checks);
	EXPECT_LE(requests, checks * engine.model().params().seedTtl);
	// The last one named was not asked. It stays a candidate for when peers are wanted.
	for (auto const& entry : engine.model().seeds()) {
		EXPECT_TRUE(entry.seed.rejected || entry.seed.ttl > 0U);
	}
	EXPECT_EQ(2U, engine.model().members().size());
}


TEST_F(TestProtocol, manyBootstrapsLeaveRoomForTheProbe) {
	auto engine = makeEngine(MembershipSettings{
			.maxPeers = 64, .targetPeers = 48, .maxSeeds = 64, .maxBootstraps = 33});
	for (uint32 i = 0; i < 33U; ++i) {
		ASSERT_TRUE(engine.addBootstrap(makeIPv4Address(10, 0, 9, static_cast<uint8>(1U + i), 5670), 0).isOk());
	}
	auto const  asked = engine.onTick(0).unwrap();
	auto const& first = std::get<SendDatagram>(asked.directives[0]);
	ASSERT_TRUE(engine.onMessage(10, first.destination, ConnectResponseAck{
			.token     = std::get<ConnectRequest>(first.message).token,
			.self      = peerNodeInfo,
			.peerCount = 1,
			.capacity  = 64}).isOk());

	// Relays that end in the same step take half of its room.
	for (uint32 i = 0; i < 16U; ++i) {
		ASSERT_TRUE(engine.onMessage(4000, first.destination, PingRequestMessage{
				.seqNo         = 100U + i,
				.origin        = peerNodeInfo,
				.targetId      = {70U + i},
				.targetAddress = makeIPv4Address(10, 0, 8, static_cast<uint8>(1U + i), 5670)}).isOk());
	}

	// It has room, so all others are asked. The probe of the first peer is due as well, but does not fit any more.
	auto const isProbed = [&](StepOutput const& out) {
		for (auto const& directive : out.directives) {
			auto const& sent = std::get<SendDatagram>(directive);
			if (std::holds_alternative<PingMessage>(sent.message) && sent.destination == first.destination) {
				return true;
			}
		}
		return false;
	};
	auto const full = engine.onTick(5000).unwrap();
	EXPECT_TRUE(full.directives.full());
	EXPECT_FALSE(isProbed(full));
	ASSERT_TRUE(engine.nextDeadlineMs().isSome());
	EXPECT_LE(*engine.nextDeadlineMs(), 5000U);
	auto const rest = engine.onTick(5000).unwrap();
	EXPECT_TRUE(isProbed(rest));

	// Those whose requests did not fit are asked after that, maxJoinsUnderWay at a time.
	std::vector<Address> requested{first.destination};
	auto const           note = [&](StepOutput const& out) {
		for (auto const& directive : out.directives) {
			auto const& sent = std::get<SendDatagram>(directive);
			if (std::holds_alternative<ConnectRequest>(sent.message)
				&& std::ranges::find(requested, sent.destination) == requested.end()) {
				requested.push_back(sent.destination);
			}
		}
	};
	note(full);
	note(rest);
	EXPECT_LT(requested.size(), 33U);
	for (TimestampMs now = 5010; now < 15000; now += 10) {
		note(engine.onTick(now).unwrap());
	}
	EXPECT_EQ(33U, requested.size());
}


TEST_F(TestProtocol, bootstrapsAreNotAllAskedLongAfterTheFirstHadRoom) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 4, .targetPeers = 1, .bootstrapCheckMs = 0});
	for (uint8 i = 1; i <= 4U; ++i) {
		ASSERT_TRUE(engine.addBootstrap(makeIPv4Address(10, 0, 9, i, 5670), 0).isOk());
	}
	auto const  asked = engine.onTick(0).unwrap();
	auto const& first = std::get<SendDatagram>(asked.directives[0]);
	ASSERT_TRUE(engine.onMessage(10, first.destination, ConnectResponseAck{
			.token     = std::get<ConnectRequest>(first.message).token,
			.self      = peerNodeInfo,
			.peerCount = 1,
			.capacity  = 4}).isOk());
	ASSERT_TRUE(engine.onTick(20).isOk());

	// The view was full, so nobody else had to be asked. When it loses that peer, one entry point is enough again.
	ASSERT_TRUE(engine.onMessage(30, first.destination, LeaveMessage{.nodeInfo = peerNodeInfo}).isOk());
	ASSERT_EQ(0U, engine.model().members().size());
	for (TimestampMs now = 30; now < 10000; now += 10) {
		auto const out      = engine.onTick(now).unwrap();
		auto const requests = std::ranges::count_if(out.directives, [](auto const& directive) {
			return std::holds_alternative<ConnectRequest>(std::get<SendDatagram>(directive).message);
		});
		if (requests > 0) {
			EXPECT_EQ(1, requests);
			return;
		}
	}
	FAIL() << "nobody was asked";
}


/// A full view of @p count peers with ids from 100.
class TestFullSteps : public TestProtocol {
protected:
	static Address addressOf(uint32 i) {
		return makeIPv4Address(10, 1, static_cast<uint8>(i / 200U), static_cast<uint8>(1U + (i % 200U)), 5670);
	}

	TribeEngine makeEngineWithPeers(uint32 count) {
		auto engine = makeEngine(MembershipSettings{.maxPeers = count, .targetPeers = count, .maxTombstones = count});
		for (uint32 i = 0; i < count; ++i) {
			EXPECT_TRUE(engine.onMessage(0, addressOf(i), ConnectRequest{
					.nodeInfo = NodeInfo{.id = {100U + i}, .gen = 1}}).isOk());
		}
		EXPECT_EQ(count, engine.model().members().size());
		return engine;
	}

	/// What a driver does: it calls the engine when the time that the engine named has come.
	template <typename F>
	static void run(TribeEngine& engine, TimestampMs from, TimestampMs to, F&& handle) {
		auto now = from;
		for (uint32 steps = 0; steps < 100000U; ++steps) {
			auto const next = engine.nextDeadlineMs();
			if (!next || *next > to) {
				return;
			}
			now = std::max(now, *next);
			handle(engine.onTick(now).unwrap());
		}
		FAIL() << "the engine never rests";
	}
};


TEST_F(TestFullSteps, allDeathsAreReportedIfManyPeersDieAtOnce) {
	constexpr uint32 Peers = 100;
	auto             engine = makeEngineWithPeers(Peers);

	// All are suspected at the same time, so their time runs out in the same step.
	for (uint32 i = 0; i < Peers; i += 8U) {
		GossipList rumors{};
		for (uint32 k = i; k < std::min(i + 8U, Peers); ++k) {
			ASSERT_TRUE(rumors.push_back(GossipItem{
					.kind = GossipKind::Suspect, .node = {.id = {100U + k}, .gen = 1}, .from = {7}}).isOk());
		}
		ASSERT_TRUE(engine.onMessage(10, remoteAddr, PingMessage{
				.seqNo = 1, .origin = peerNodeInfo, .gossip = rumors}).isOk());
	}

	std::vector<uint32> dead{};
	std::vector<uint32> removed{};
	run(engine, 10, 600000, [&](StepOutput const& out) {
		for (auto const& event : out.events) {
			if (auto const* died = std::get_if<PeerDead>(&event); died) {
				dead.push_back(died->node.id.low);
			} else if (auto const* gone = std::get_if<PeerRemoved>(&event); gone) {
				removed.push_back(gone->id.low);
			}
		}
	});
	EXPECT_TRUE(engine.model().members().empty());
	EXPECT_EQ(Peers, engine.stats().counters.died);
	EXPECT_EQ(0U, engine.stats().counters.outputLost);
	EXPECT_EQ(Peers, dead.size());
	EXPECT_EQ(Peers, removed.size());
	std::ranges::sort(dead);
	EXPECT_TRUE(std::ranges::adjacent_find(dead) == dead.end());
}


TEST_F(TestFullSteps, aMessageCanCarryAsManyDeathsAsFit) {
	auto       engine = makeEngineWithPeers(9);
	GossipList rumors{};
	for (uint32 i = 0; i < 8U; ++i) {
		ASSERT_TRUE(rumors.push_back(GossipItem{
				.kind = GossipKind::Left, .node = {.id = {100U + i}, .gen = 1}, .from = {7}}).isOk());
	}
	// The sender is a suspect, and answers with a new incarnation.
	GossipList accusation{};
	ASSERT_TRUE(accusation.push_back(GossipItem{
			.kind = GossipKind::Suspect, .node = {.id = {108}, .gen = 1}, .from = {7}}).isOk());
	ASSERT_TRUE(engine.onMessage(10, remoteAddr, PingMessage{
			.seqNo = 1, .origin = peerNodeInfo, .gossip = accusation}).isOk());

	auto const out = engine.onMessage(20, addressOf(8), PingMessage{
			.seqNo = 1, .origin = {.id = {108}, .gen = 2}, .gossip = rumors}).unwrap();
	ASSERT_EQ(17U, out.events.size());
	EXPECT_TRUE(std::holds_alternative<PeerRemoved>(out.events[16]));
}


TEST_F(TestFullSteps, leaveReachesAllPeers) {
	constexpr uint32 Peers  = 100;
	auto             engine = makeEngineWithPeers(Peers);

	std::vector<Address> told{};
	auto const           note = [&](StepOutput const& out) {
		for (auto const& directive : out.directives) {
			auto const& sent = std::get<SendDatagram>(directive);
			ASSERT_TRUE(std::holds_alternative<LeaveMessage>(sent.message));
			told.push_back(sent.destination);
		}
	};
	note(engine.leave(50).unwrap());
	// Another one leaves as well meanwhile, which moves the peers in the table.
	ASSERT_TRUE(engine.onMessage(50, addressOf(0), LeaveMessage{.nodeInfo = {.id = {100}, .gen = 1}}).isOk());
	run(engine, 50, 50, note);

	for (uint32 i = 1; i < Peers; ++i) {
		EXPECT_TRUE(std::ranges::find(told, addressOf(i)) != told.end()) << i;
	}
	EXPECT_EQ(0U, engine.stats().counters.outputLost);
	EXPECT_TRUE(engine.nextDeadlineMs().isNone());
}


TEST_F(TestProtocol, statsTellWhatHappened) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 3, .targetPeers = 2, .maxGossipEntries = 2});
	auto const isEmpty = engine.stats();
	EXPECT_EQ(0U, isEmpty.members);
	EXPECT_EQ(0U, isEmpty.counters.joined);

	NodeInfo const thirdNode{.id = {4}, .gen = 1};
	auto const     thirdAddr = makeIPv4Address(10, 0, 0, 4, 5670);
	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());  // Asked again
	ASSERT_TRUE(engine.onMessage(0, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());
	ASSERT_TRUE(engine.onMessage(0, thirdAddr, ConnectRequest{.nodeInfo = thirdNode}).isOk());
	ASSERT_TRUE(engine.onMessage(0, thirdAddr, ConnectRequest{.nodeInfo = thirdNode}, SenderTrust::Untrusted).isOk());
	{
		auto const stats = engine.stats();
		EXPECT_EQ(3U, stats.members);
		EXPECT_EQ(3U, stats.counters.joined);
		EXPECT_EQ(1U, stats.counters.untrusted);
		EXPECT_EQ(2U, stats.rumorsWaiting);
		EXPECT_EQ(1U, stats.counters.rumorsDisplaced);
	}

	auto const hear = [&](GossipItem const& item) {
		GossipList rumors{};
		ASSERT_TRUE(rumors.push_back(item).isOk());
		ASSERT_TRUE(engine.onMessage(10, thirdAddr, PingMessage{
				.seqNo = 1, .origin = thirdNode, .targetId = selfNodeInfo.id, .gossip = rumors}).isOk());
	};
	hear({.kind = GossipKind::Suspect, .node = peerNodeInfo, .from = {7}});
	hear({.kind = GossipKind::Suspect, .node = peerNodeInfo, .from = {8}});  // Confirmed, but no other suspect
	EXPECT_EQ(1U, engine.stats().suspects);
	EXPECT_EQ(1U, engine.stats().counters.suspected);

	NodeInfo const refuted{.id = peerNodeInfo.id, .gen = peerNodeInfo.gen + 1U};
	hear({.kind = GossipKind::Alive, .node = refuted, .from = refuted.id});
	EXPECT_EQ(0U, engine.stats().suspects);
	EXPECT_EQ(1U, engine.stats().counters.refuted);

	hear({.kind = GossipKind::Suspect, .node = selfNodeInfo, .from = {7}});
	EXPECT_EQ(1U, engine.stats().counters.selfRefuted);
	EXPECT_EQ(1U, engine.stats().localHealthMultiplier);

	hear({.kind = GossipKind::Left, .node = otherNodeInfo, .from = {7}});
	EXPECT_EQ(1U, engine.stats().counters.left);
	EXPECT_EQ(1U, engine.stats().tombstones);

	ASSERT_TRUE(engine.onMessage(20, thirdAddr, DisconnectMessage{.nodeInfo = thirdNode, .altAddress = otherAddr}).isOk());
	EXPECT_EQ(1U, engine.stats().counters.released);
	EXPECT_EQ(1U, engine.stats().members);
	EXPECT_GE(engine.stats().seeds, 1U);
}


TEST_F(TestProtocol, statsCountProbesAndTheirFailures) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 4, .targetPeers = 2});
	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
	ASSERT_TRUE(engine.onMessage(0, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());

	// The first peer never answers. The other one does, and says that it can not reach the first one either.
	uint64 pings    = 0;
	uint64 requests = 0;
	for (TimestampMs now = 0; now < 60000; now += 10) {
		auto const out = engine.onTick(now).unwrap();
		for (auto const& directive : out.directives) {
			auto const& sent = std::get<SendDatagram>(directive);
			if (auto const* ping = std::get_if<PingMessage>(&sent.message); ping && sent.destination == otherAddr) {
				++pings;
				ASSERT_TRUE(engine.onMessage(now, otherAddr, AckMessage{
						.seqNo = ping->seqNo, .responder = otherNodeInfo}).isOk());
			} else if (auto const* ask = std::get_if<PingRequestMessage>(&sent.message); ask) {
				++requests;
				ASSERT_TRUE(engine.onMessage(now, otherAddr, NackMessage{
						.seqNo = ask->seqNo, .from = otherNodeInfo.id, .targetId = ask->targetId}).isOk());
			}
		}
	}

	auto const stats = engine.stats();
	EXPECT_EQ(1U, stats.members);
	EXPECT_EQ(1U, stats.counters.died);
	EXPECT_EQ(1U, stats.counters.suspected);
	EXPECT_GT(requests, 0U);
	EXPECT_EQ(requests, stats.counters.probesUnanswered);
	EXPECT_EQ(requests, stats.counters.probesFailed);
	EXPECT_GE(stats.counters.probes, 30U);
	EXPECT_LE(stats.counters.probes, pings + requests);
}


TEST_F(TestProtocol, statsCountNewcomersThatWereSentOn) {
	auto engine = makeEngine(MembershipSettings{.maxPeers = 1, .targetPeers = 1});
	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
	ASSERT_TRUE(engine.onMessage(0, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());
	EXPECT_EQ(1U, engine.stats().counters.joinsSentOn);
	EXPECT_EQ(1U, engine.stats().counters.joined);

	auto const moved = mv(engine);
	EXPECT_EQ(1U, moved.stats().counters.joinsSentOn);
}


TEST_F(TestFullSteps, deathsLeaveRoomForAProbeThatFailedInTheSameStep) {
	constexpr uint32 Peers  = 20;
	auto             engine = makeEngineWithPeers(Peers);
	for (uint32 i = 0; i < Peers; i += 4U) {
		GossipList rumors{};
		for (uint32 k = i; k < i + 4U; ++k) {
			ASSERT_TRUE(rumors.push_back(GossipItem{
					.kind = GossipKind::Suspect, .node = {.id = {100U + k}, .gen = 1}, .from = {7}}).isOk());
		}
		ASSERT_TRUE(engine.onMessage(10, remoteAddr, PingMessage{
				.seqNo = 1, .origin = peerNodeInfo, .gossip = rumors}).isOk());
	}
	ASSERT_TRUE(engine.onTick(5000).isOk());
	ASSERT_EQ(1U, engine.stats().counters.probes);

	// The process stood still. Now the probe has failed, and the time of all suspects is over.
	uint32 deaths = 0;
	run(engine, 600000, 600000, [&](StepOutput const& out) {
		EXPECT_EQ(0U, out.lost);
		deaths += static_cast<uint32>(std::ranges::count_if(out.events, [](MembershipEvent const& event) noexcept {
			return std::holds_alternative<PeerDead>(event);
		}));
	});
	EXPECT_EQ(1U, engine.stats().counters.probesFailed);
	EXPECT_EQ(Peers, deaths);
}


TEST_F(TestFullSteps, leaveEndsIfTheOthersAreGoneMeanwhile) {
	constexpr uint32 Peers  = 40;
	auto             engine = makeEngineWithPeers(Peers);
	ASSERT_EQ(32U, engine.leave(50).unwrap().directives.size());
	for (uint32 i = 2; i < Peers; ++i) {
		ASSERT_TRUE(engine.onMessage(50, addressOf(i), LeaveMessage{.nodeInfo = {.id = {100U + i}, .gen = 1}}).isOk());
	}
	ASSERT_EQ(2U, engine.model().members().size());

	auto const out = engine.onTick(50).unwrap();
	ASSERT_EQ(2U, out.directives.size());
	EXPECT_TRUE(engine.nextDeadlineMs().isNone());
}


/// Generations are times. Here, the steady clock began at this time of day.
struct TestGenerations : public TestProtocol {
	static constexpr uint64 Start = 1'800'000'000'000U;
	static constexpr uint32 Skew  = 15000;
	static constexpr uint64 Max   = std::numeric_limits<uint64>::max();

	void SetUp() override {
		TestProtocol::SetUp();
		selfNodeInfo.gen  = Start;
		peerNodeInfo.gen  = Start;
		otherNodeInfo.gen = Start;
	}

	/// A node that holds peer and other.
	TribeEngine makeHolder() {
		auto engine = makeEngine(MembershipSettings{.maxClockSkewMs = Skew});
		engine.setClock(0, Start);
		EXPECT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
		EXPECT_TRUE(engine.onMessage(0, otherAddr, ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());
		EXPECT_EQ(2U, engine.model().members().size());

		return engine;
	}

	/// What peer says about @p subject.
	StepOutput tell(TribeEngine& engine, TimestampMs now, GossipKind kind, NodeInfo subject) {
		PingMessage ping{.seqNo = 1, .origin = peerNodeInfo, .targetId = selfNodeInfo.id};
		EXPECT_TRUE(ping.gossip.push_back(
				GossipItem{.kind = kind, .node = subject, .from = peerNodeInfo.id, .address = otherAddr}).isOk());

		return engine.onMessage(now, remoteAddr, ping).unwrap();
	}
};


TEST_F(TestGenerations, claimFromTheFutureDoesNotLockANodeOut) {
	for (auto const kind : {GossipKind::Dead, GossipKind::Suspect}) {
		for (auto const gen : {Max, Max - 1U, Start + 1000U + Skew + 1U}) {
			// The victim keeps its generation, and does not take this for a sign that it is slow.
			auto       victim = makeHolder();
			auto const heard  = tell(victim, 1000, kind, {.id = selfNodeInfo.id, .gen = gen});
			EXPECT_EQ(Start, victim.self().gen);
			EXPECT_EQ(0U, victim.localHealthMultiplier());
			EXPECT_TRUE(heard.events.empty());
			EXPECT_EQ(1U, victim.stats().counters.fromFuture);

			// Nor does a holder believe it.
			auto holder = makeHolder();
			EXPECT_TRUE(tell(holder, 1000, kind, {.id = otherNodeInfo.id, .gen = gen}).events.empty());
			auto const other = holder.model().findMember(otherNodeInfo.id);
			ASSERT_TRUE(other.isSome());
			EXPECT_TRUE(TribeModel::isAlive(*other));
			EXPECT_TRUE(holder.tombstones().empty());
		}
	}
}


TEST_F(TestGenerations, aliveFromTheFutureDoesNotHideLaterNews) {
	auto engine = makeHolder();
	static_cast<void>(tell(engine, 1000, GossipKind::Alive, {.id = otherNodeInfo.id, .gen = Max}));
	EXPECT_EQ(Start, (*engine.model().findMember(otherNodeInfo.id)).generation);

	// Neither as a candidate to ask, nor as another holder.
	PingMessage ping{.seqNo = 1, .origin = peerNodeInfo, .targetId = selfNodeInfo.id};
	ASSERT_TRUE(ping.sample.push_back(
			PeerSample{.node = {.id = {9}, .gen = Max}, .address = makeIPv4Address(10, 0, 0, 9, 5670)}).isOk());
	ASSERT_TRUE(engine.onMessage(1000, remoteAddr, ping).isOk());
	EXPECT_TRUE(engine.model().seeds().empty());
	EXPECT_TRUE((*engine.model().findMember(peerNodeInfo.id)).otherHolders.empty());
}


TEST_F(TestGenerations, worstClaimThatIsBelievedIsOverSoon) {
	// Just within the limit. The victim goes one further, and after a millisecond everybody believes that.
	constexpr TimestampMs Now    = 1000;
	constexpr uint64      Latest = Start + Now + Skew;

	auto victim = makeHolder();
	static_cast<void>(tell(victim, Now, GossipKind::Dead, {.id = selfNodeInfo.id, .gen = Latest}));
	EXPECT_EQ(Latest + 1U, victim.self().gen);

	auto       holder = makeHolder();
	auto const ping   = PingMessage{.seqNo = 1, .origin = {.id = otherNodeInfo.id, .gen = Latest + 1U},
									.targetId = selfNodeInfo.id};
	EXPECT_TRUE(holder.onMessage(Now, otherAddr, ping).unwrap().directives.empty());
	EXPECT_EQ(Start, (*holder.model().findMember(otherNodeInfo.id)).generation);
	EXPECT_EQ(1U, holder.onMessage(Now + 1U, otherAddr, ping).unwrap().directives.size());
	EXPECT_EQ(Latest + 1U, (*holder.model().findMember(otherNodeInfo.id)).generation);
}


TEST_F(TestGenerations, noMessageOfASenderFromTheFutureIsBelieved) {
	auto const future = NodeInfo{.id = peerNodeInfo.id, .gen = Max};
	auto       engine = makeHolder();

	GossipList gossip{};
	ASSERT_TRUE(gossip.push_back(GossipItem{.kind = GossipKind::Dead, .node = otherNodeInfo, .from = future.id}).isOk());
	Message const messages[]{
			ConnectResponseAck{.self = future},
			PingMessage{.origin = future, .gossip = gossip},
			PingRequestMessage{.origin = future, .targetId = {9}, .targetAddress = otherAddr, .gossip = gossip},
			AckMessage{.responder = future, .gossip = gossip},
			RelayedAckMessage{.responder = future, .gossip = gossip},
			LeaveMessage{.nodeInfo = future},
			DisconnectMessage{.nodeInfo = future, .altAddress = otherAddr},
			BroadcastMessage{.nodeInfo = future},
	};
	uint64 ignored = 0;
	for (auto const& message : messages) {
		auto const out = engine.onMessage(1000, remoteAddr, message).unwrap();
		EXPECT_TRUE(out.directives.empty()) << message.index();
		EXPECT_TRUE(out.events.empty()) << message.index();
		EXPECT_EQ(++ignored, engine.stats().counters.fromFuture) << message.index();
	}
	EXPECT_EQ(2U, engine.model().members().size());
	EXPECT_EQ(Start, (*engine.model().findMember(peerNodeInfo.id)).generation);
	EXPECT_TRUE(TribeModel::isAlive(*engine.model().findMember(otherNodeInfo.id)));
}


TEST_F(TestGenerations, newcomerLearnsThatItsClockIsAhead) {
	auto       engine   = makeHolder();
	auto const newcomer = NodeInfo{.id = {4}, .gen = Start + 60000U};
	auto const address  = makeIPv4Address(10, 0, 0, 4, 5670);

	auto const out = engine.onMessage(1000, address, ConnectRequest{.nodeInfo = newcomer, .token = 7}).unwrap();
	ASSERT_EQ(1U, out.directives.size());
	auto const& answer = std::get<SendDatagram>(out.directives[0]);
	EXPECT_EQ(address, answer.destination);
	ASSERT_TRUE(std::holds_alternative<ConnectResponseRejected>(answer.message));
	EXPECT_EQ(JoinRefusal::ClockSkew, std::get<ConnectResponseRejected>(answer.message).reason);
	EXPECT_EQ(7U, std::get<ConnectResponseRejected>(answer.message).token);
	EXPECT_TRUE(engine.model().findMember(newcomer.id).isNone());

	// Time makes the generation true: the node does not have to start again.
	ASSERT_TRUE(engine.onMessage(60000, address, ConnectRequest{.nodeInfo = newcomer}).isOk());
	EXPECT_TRUE(engine.model().findMember(newcomer.id).isSome());
}


TEST_F(TestGenerations, nodeWithoutPeersTakesANewOneWhenItsClockIsSetBack) {
	constexpr uint64 Hour = 3'600'000U;

	selfNodeInfo.gen = Start + Hour;
	auto engine      = makeEngine();
	engine.setClock(0, Start + Hour);
	EXPECT_EQ(Start + Hour, engine.self().gen);
	engine.setClock(5000, Start + 5000U);
	EXPECT_EQ(Start + 5000U, engine.self().gen);

	// With peers it keeps its own, as they ignore a lower one.
	auto accepted = makeHolder();
	accepted.setClock(5000, Start - Hour);
	EXPECT_EQ(Start, accepted.self().gen);
}


TEST_F(TestGenerations, withoutAClockTheHighestOneIsStillIgnored) {
	auto engine = makeEngine();
	ASSERT_TRUE(engine.onMessage(0, remoteAddr, ConnectRequest{.nodeInfo = peerNodeInfo}).isOk());
	static_cast<void>(tell(engine, 1000, GossipKind::Dead, {.id = selfNodeInfo.id, .gen = Max}));
	EXPECT_EQ(Start, engine.self().gen);
	static_cast<void>(tell(engine, 1000, GossipKind::Dead, {.id = selfNodeInfo.id, .gen = Max - 1U}));
	EXPECT_EQ(Max, engine.self().gen);
}


TEST_F(TestGenerations, movedEngineKeepsItsClock) {
	auto first  = makeHolder();
	auto second = mv(first);
	static_cast<void>(tell(second, 1000, GossipKind::Dead, {.id = selfNodeInfo.id, .gen = Max - 1U}));
	EXPECT_EQ(Start, second.self().gen);
	auto third = makeEngine();
	third      = mv(second);
	static_cast<void>(tell(third, 1000, GossipKind::Dead, {.id = selfNodeInfo.id, .gen = Max - 1U}));
	EXPECT_EQ(Start, third.self().gen);
}
