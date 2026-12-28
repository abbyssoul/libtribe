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
 *	@brief		Test suite for tribe::handleMessage protocol state machine
 ******************************************************************************/
#include "tribe/protocol/messageParser.hpp"
#include "tribe/protocol/messageWriter.hpp"
#include "tribe/tribe.hpp"

#include <solace/uuid.hpp>

#include <gtest/gtest.h>


using namespace tribe;
using namespace Solace;


struct TestProtocol : public ::testing::Test {
	void SetUp() override {
		auto maybeTestAddress = tryParseAddress("10.1.2.3:7654");
		ASSERT_TRUE(maybeTestAddress.isOk());
		remoteAddress = *maybeTestAddress;
	}

	Result<Message, Error> roundTrip(Message const& msg) {
		writer.clear();
		if (auto res = messageWriter.write(msg); !res) {
			return res.moveError();
		}

		ByteReader reader{writer.viewWritten()};

		return messageParser.parse(reader);
	}

	TribeModel makeModel(MembershipSettings settings = {}) {
		return makeTribeModel(selfNodeInfo, settings).unwrap();
	}

protected:
	Address  remoteAddress{};
	NodeInfo selfNodeInfo{{884}, 19};
	NodeInfo peerNodeInfo{{0x321}, 2};
	NodeInfo otherNodeInfo{{7177}, 7};

	byte          buffer[256]{};
	ByteWriter    writer{wrapMemory(buffer)};
	MessageWriter messageWriter{writer};
	MessageParser messageParser{};
};


TEST_F(TestProtocol, emptyMessageParserFails) {
	ByteReader reader{MemoryView{}};
	auto const message = messageParser.parse(reader);
	ASSERT_TRUE(message.isError());
	EXPECT_EQ(static_cast<int>(TribeError::TruncatedMessage), message.getError().value());
}


TEST_F(TestProtocol, connectRequestAccepted) {
	MembershipSettings settings{};
	settings.allowedToJoin   = true;
	settings.allowedRedirect = false;
	settings.maxPeers        = 30;
	auto model               = makeModel(settings);

	auto const msg = roundTrip(ConnectRequest{otherNodeInfo}).unwrap();
	auto const res = handleMessage(model, msg, remoteAddress);
	ASSERT_TRUE(res.isOk());

	EXPECT_EQ(1U, model.members().size());
	ASSERT_EQ(1U, (*res).messages.size());
	ASSERT_TRUE(std::holds_alternative<ConnectResponseAck>((*res).messages[0].message));
	auto const& ack = std::get<ConnectResponseAck>((*res).messages[0].message);
	EXPECT_EQ(model.self(), ack.self);
}


TEST_F(TestProtocol, connectRequestRejectedIfNotAllowedToJoin) {
	MembershipSettings settings{};
	settings.allowedToJoin   = false;
	settings.allowedRedirect = false;
	auto model               = makeModel(settings);

	auto const msg = roundTrip(ConnectRequest{otherNodeInfo}).unwrap();
	auto const res = handleMessage(model, msg, remoteAddress);
	ASSERT_TRUE(res.isOk());

	EXPECT_EQ(0U, model.members().size());
	ASSERT_EQ(1U, (*res).messages.size());
	ASSERT_TRUE(std::holds_alternative<ConnectResponseRejected>((*res).messages[0].message));
	auto const& nak = std::get<ConnectResponseRejected>((*res).messages[0].message);
	EXPECT_EQ(static_cast<int>(TribeError::Forbidden), nak.reason.value());
}


TEST_F(TestProtocol, connectRequestRejectedIfNoPeersToRedirectTo) {
	MembershipSettings settings{};
	settings.allowedToJoin   = false;
	settings.allowedRedirect = true;
	auto model               = makeModel(settings);

	auto const msg = roundTrip(ConnectRequest{otherNodeInfo}).unwrap();
	auto const res = handleMessage(model, msg, remoteAddress);
	ASSERT_TRUE(res.isOk());

	EXPECT_EQ(0U, model.members().size());
	ASSERT_EQ(1U, (*res).messages.size());
	ASSERT_TRUE(std::holds_alternative<ConnectResponseRejected>((*res).messages[0].message));
	EXPECT_EQ(static_cast<int>(TribeError::Forbidden),
			  std::get<ConnectResponseRejected>((*res).messages[0].message).reason.value());
}


TEST_F(TestProtocol, connectRequestRedirectedIfNotAllowedToJoin) {
	MembershipSettings settings{};
	settings.allowedToJoin   = false;
	settings.allowedRedirect = true;
	auto model               = makeModel(settings);

	auto const altAddress = anyAddress(8719);
	ASSERT_TRUE(model.addPeer(altAddress, peerNodeInfo).isOk());

	auto const msg = roundTrip(ConnectRequest{otherNodeInfo}).unwrap();
	auto const res = handleMessage(model, msg, remoteAddress);
	ASSERT_TRUE(res.isOk());

	EXPECT_EQ(1U, model.members().size());
	ASSERT_EQ(1U, (*res).messages.size());
	ASSERT_TRUE(std::holds_alternative<ConnectResponseRedirect>((*res).messages[0].message));
	auto const& redir = std::get<ConnectResponseRedirect>((*res).messages[0].message);
	EXPECT_EQ(static_cast<int>(TribeError::Forbidden), redir.reason.value());
	EXPECT_EQ(altAddress, redir.altAddress);
}


TEST_F(TestProtocol, connectRequestRejectedAtCapacity) {
	MembershipSettings settings{};
	settings.allowedToJoin   = true;
	settings.allowedRedirect = false;
	settings.maxPeers        = 1;
	auto model               = makeModel(settings);

	ASSERT_TRUE(model.addPeer(anyAddress(8719), peerNodeInfo).isOk());

	auto const msg = roundTrip(ConnectRequest{otherNodeInfo}).unwrap();
	auto const res = handleMessage(model, msg, remoteAddress);
	ASSERT_TRUE(res.isOk());

	EXPECT_EQ(1U, model.members().size());
	ASSERT_EQ(1U, (*res).messages.size());
	ASSERT_TRUE(std::holds_alternative<ConnectResponseRejected>((*res).messages[0].message));
	EXPECT_EQ(static_cast<int>(TribeError::Overloaded),
			  std::get<ConnectResponseRejected>((*res).messages[0].message).reason.value());
}


TEST_F(TestProtocol, connectRequestRedirectedAtCapacity) {
	MembershipSettings settings{};
	settings.allowedToJoin   = true;
	settings.allowedRedirect = true;
	settings.maxPeers        = 1;
	auto model               = makeModel(settings);

	auto const altAddress = anyAddress(8719);
	ASSERT_TRUE(model.addPeer(altAddress, peerNodeInfo).isOk());

	auto const msg = roundTrip(ConnectRequest{otherNodeInfo}).unwrap();
	auto const res = handleMessage(model, msg, remoteAddress);
	ASSERT_TRUE(res.isOk());

	EXPECT_EQ(1U, model.members().size());
	ASSERT_EQ(1U, (*res).messages.size());
	ASSERT_TRUE(std::holds_alternative<ConnectResponseRedirect>((*res).messages[0].message));
	auto const& redir = std::get<ConnectResponseRedirect>((*res).messages[0].message);
	EXPECT_EQ(static_cast<int>(TribeError::Overloaded), redir.reason.value());
	EXPECT_EQ(altAddress, redir.altAddress);
}


TEST_F(TestProtocol, connectRequestFromSelfOrPrevGenIgnoredAndNextGenAccepted) {
	MembershipSettings settings{};
	settings.allowedToJoin   = true;
	settings.allowedRedirect = true;
	settings.maxPeers        = 1;
	auto model               = makeModel(settings);

	// Self ignored.
	auto const selfMsg = roundTrip(ConnectRequest{selfNodeInfo}).unwrap();
	auto const selfRes = handleMessage(model, selfMsg, remoteAddress);
	ASSERT_TRUE(selfRes.isOk());
	EXPECT_EQ(0U, model.members().size());
	EXPECT_EQ(0U, (*selfRes).messages.size());

	// Add peerNodeInfo at capacity 1.
	ASSERT_TRUE(model.addPeer(anyAddress(8719), peerNodeInfo).isOk());

	// Previous generation ignored.
	auto const prevMsg = roundTrip(ConnectRequest{prevGeneration(peerNodeInfo)}).unwrap();
	auto const prevRes = handleMessage(model, prevMsg, remoteAddress);
	ASSERT_TRUE(prevRes.isOk());
	EXPECT_EQ(0U, (*prevRes).messages.size());

	// Next generation updates and acknowledges even at capacity.
	auto const nextMsg = roundTrip(ConnectRequest{nextGeneration(peerNodeInfo)}).unwrap();
	auto const nextRes = handleMessage(model, nextMsg, remoteAddress);
	ASSERT_TRUE(nextRes.isOk());
	EXPECT_EQ(1U, model.members().size());
	ASSERT_EQ(1U, (*nextRes).messages.size());
	ASSERT_TRUE(std::holds_alternative<ConnectResponseAck>((*nextRes).messages[0].message));
	EXPECT_EQ(remoteAddress, (*model.findMember(peerNodeInfo.id)).address);
}


TEST_F(TestProtocol, connectResponseAckValidationAndPromotion) {
	auto model = makeModel();

	// Unsolicited Ack ignored.
	auto const fakeToken = makeSeedToken(makeRandomUUID());
	auto const badAck    = roundTrip(ConnectResponseAck{fakeToken.view(), peerNodeInfo}).unwrap();
	auto const badRes    = handleMessage(model, badAck, remoteAddress);
	ASSERT_TRUE(badRes.isOk());
	EXPECT_EQ(0U, model.members().size());
	EXPECT_EQ(0U, (*badRes).messages.size());

	// Known seed promoted and removed from seeds.
	auto const seedToken = makeSeedToken(makeRandomUUID());
	ASSERT_TRUE(model.addSeed(remoteAddress, seedToken).isOk());
	auto const goodAck = roundTrip(ConnectResponseAck{seedToken.view(), peerNodeInfo}).unwrap();
	auto const goodRes = handleMessage(model, goodAck, remoteAddress);
	ASSERT_TRUE(goodRes.isOk());
	EXPECT_EQ(0U, (*goodRes).messages.size());
	EXPECT_EQ(1U, model.members().size());
	EXPECT_EQ(0U, model.seeds().size());
}


TEST_F(TestProtocol, connectResponseAckMatchesSeedByTokenFromAltAddress) {
	auto       model      = makeModel();
	auto const altAddress = anyAddress(8719);
	auto const seedToken  = makeSeedToken(makeRandomUUID());
	ASSERT_TRUE(model.addSeed(altAddress, seedToken).isOk());

	auto const ack = roundTrip(ConnectResponseAck{seedToken.view(), peerNodeInfo}).unwrap();
	auto const res = handleMessage(model, ack, remoteAddress);
	ASSERT_TRUE(res.isOk());
	EXPECT_EQ(1U, model.members().size());
	EXPECT_EQ(0U, model.seeds().size());
	EXPECT_EQ(altAddress, (*model.findMember(peerNodeInfo.id)).address);
}


TEST_F(TestProtocol, connectResponseRedirectAndRejectedMarkSeed) {
	MembershipSettings settings{};
	settings.isPromiscuous = true;
	auto       model       = makeModel(settings);
	auto const altAddress  = tryParseAddress("10.1.2.9:7654").unwrap();
	auto const seedToken   = makeSeedToken(makeRandomUUID());
	ASSERT_TRUE(model.addSeed(remoteAddress, seedToken).isOk());

	auto const redirMsg = ConnectResponseRedirect{altAddress, tribe::makeError(TribeError::Overloaded, "full")};
	auto const redir    = roundTrip(redirMsg).unwrap();
	ASSERT_TRUE(handleMessage(model, redir, remoteAddress).isOk());
	ASSERT_TRUE(model.findSeed(remoteAddress).isSome());
	EXPECT_TRUE((*model.findSeed(remoteAddress)).rejected);
	EXPECT_TRUE(model.findSeed(altAddress).isSome());

	auto const nak = roundTrip(ConnectResponseRejected{tribe::makeError(TribeError::Forbidden, "closed")}).unwrap();
	ASSERT_TRUE(handleMessage(model, nak, altAddress).isOk());
	EXPECT_TRUE((*model.findSeed(altAddress)).rejected);
}


TEST_F(TestProtocol, leaveMarksPeerDead) {
	auto model = makeModel();
	ASSERT_TRUE(model.addPeer(remoteAddress, peerNodeInfo).isOk());

	// Older generation leave is ignored.
	auto const oldLeave = roundTrip(LeaveMessage{prevGeneration(peerNodeInfo), {}}).unwrap();
	ASSERT_TRUE(handleMessage(model, oldLeave, remoteAddress).isOk());
	EXPECT_EQ(Peer::State::Alive, (*model.findMember(peerNodeInfo.id)).liveness.state);

	// Current generation leave marks peer Dead.
	auto const leave = roundTrip(LeaveMessage{peerNodeInfo, {}}).unwrap();
	ASSERT_TRUE(handleMessage(model, leave, remoteAddress).isOk());
	EXPECT_EQ(Peer::State::Dead, (*model.findMember(peerNodeInfo.id)).liveness.state);
}


TEST_F(TestProtocol, pingDirectRelayAndPongRestoreLiveness) {
	auto       model      = makeModel();
	auto const targetAddr = tryParseAddress("10.1.2.9:9000").unwrap();
	ASSERT_TRUE(model.addPeer(remoteAddress, peerNodeInfo).isOk());
	ASSERT_TRUE(model.addPeer(targetAddr, otherNodeInfo).isOk());

	// Direct ping from peerNodeInfo to self replies Pong to remoteAddress.
	auto const directPing = roundTrip(PingMessage{peerNodeInfo.id, selfNodeInfo.id, 0}).unwrap();
	auto const pongOut    = handleMessage(model, directPing, remoteAddress);
	ASSERT_TRUE(pongOut.isOk());
	ASSERT_EQ(1U, (*pongOut).messages.size());
	EXPECT_EQ(remoteAddress, (*pongOut).messages[0].address);
	ASSERT_TRUE(std::holds_alternative<PongMessage>((*pongOut).messages[0].message));
	auto const& pong = std::get<PongMessage>((*pongOut).messages[0].message);
	EXPECT_EQ(peerNodeInfo.id, pong.originId);
	EXPECT_EQ(selfNodeInfo, pong.targetInfo);

	// Indirect ping (ttl == 2) targeting otherNodeInfo is relayed to targetAddr with ttl == 1.
	auto const relayPing = roundTrip(PingMessage{peerNodeInfo.id, otherNodeInfo.id, 2}).unwrap();
	auto const relayOut  = handleMessage(model, relayPing, remoteAddress);
	ASSERT_TRUE(relayOut.isOk());
	ASSERT_EQ(1U, (*relayOut).messages.size());
	EXPECT_EQ(targetAddr, (*relayOut).messages[0].address);
	ASSERT_TRUE(std::holds_alternative<PingMessage>((*relayOut).messages[0].message));
	EXPECT_EQ(1U, std::get<PingMessage>((*relayOut).messages[0].message).ttl);

	// Receiving Pong restores suspected peer back to Alive and updates generation.
	(*model.findMember(otherNodeInfo.id)).liveness.state = Peer::State::Suspected;
	(*model.findMember(otherNodeInfo.id)).liveness.ttl   = 1;
	auto const pongIn = roundTrip(PongMessage{selfNodeInfo.id, nextGeneration(otherNodeInfo), 0}).unwrap();
	ASSERT_TRUE(handleMessage(model, pongIn, targetAddr).isOk());
	auto const refreshed = model.findMember(otherNodeInfo.id);
	ASSERT_TRUE(refreshed.isSome());
	EXPECT_EQ(Peer::State::Alive, (*refreshed).liveness.state);
	EXPECT_EQ(otherNodeInfo.gen + 1, (*refreshed).generation);
	EXPECT_EQ(model.params().ttl, (*refreshed).liveness.ttl);
}


TEST_F(TestProtocol, broadcastDiscoveryAndSelfFiltering) {
	// Not promiscuous -> ignored.
	{
		MembershipSettings settings{};
		settings.isPromiscuous = false;
		auto       model       = makeModel(settings);
		auto const msg         = roundTrip(BroadcastMessage{peerNodeInfo}).unwrap();
		auto const res         = handleMessage(model, msg, remoteAddress);
		ASSERT_TRUE(res.isOk());
		EXPECT_EQ(0U, model.seeds().size());
	}

	// Promiscuous: broadcast from self is ignored; broadcast from unknown peer adds seed.
	{
		MembershipSettings settings{};
		settings.isPromiscuous = true;
		auto model             = makeModel(settings);

		auto const selfBcast = roundTrip(BroadcastMessage{selfNodeInfo}).unwrap();
		ASSERT_TRUE(handleMessage(model, selfBcast, remoteAddress).isOk());
		EXPECT_EQ(0U, model.seeds().size());

		auto const peerBcast = roundTrip(BroadcastMessage{peerNodeInfo}).unwrap();
		ASSERT_TRUE(handleMessage(model, peerBcast, remoteAddress).isOk());
		EXPECT_EQ(1U, model.seeds().size());
		EXPECT_TRUE(model.findSeed(remoteAddress).isSome());
	}

	// Broadcast from known peer bumps generation and refreshes TTL without changing address.
	{
		MembershipSettings settings{};
		settings.isPromiscuous = true;
		settings.maxPeers      = 1;
		auto model             = makeModel(settings);
		ASSERT_TRUE(model.addPeer(remoteAddress, prevGeneration(peerNodeInfo)).isOk());

		auto const altAddress = anyAddress(8719);
		auto const msg        = roundTrip(BroadcastMessage{peerNodeInfo}).unwrap();
		ASSERT_TRUE(handleMessage(model, msg, altAddress).isOk());
		EXPECT_EQ(1U, model.members().size());
		EXPECT_EQ(0U, model.seeds().size());
		EXPECT_EQ(remoteAddress, (*model.findMember(peerNodeInfo.id)).address);
		EXPECT_EQ(peerNodeInfo.gen, (*model.findMember(peerNodeInfo.id)).generation);
	}
}


TEST_F(TestProtocol, tickEmitsSeedJoinsAndSampledProbesWithIndirectRelay) {
	MembershipSettings settings{};
	settings.samplingRate = 2;
	settings.ttl          = 5;
	auto model            = makeModel(settings);

	auto const seedAddr = tryParseAddress("10.1.2.10:5670").unwrap();
	auto const seedTok  = makeSeedToken(makeRandomUUID());
	ASSERT_TRUE(model.addSeed(seedAddr, seedTok).isOk());

	auto const peer1Addr = tryParseAddress("10.1.2.11:5670").unwrap();
	auto const peer2Addr = tryParseAddress("10.1.2.12:5670").unwrap();
	ASSERT_TRUE(model.addPeer(peer1Addr, peerNodeInfo).isOk());
	ASSERT_TRUE(model.addPeer(peer2Addr, otherNodeInfo).isOk());

	// Mark peerNodeInfo as Suspected so tick emits both direct ping and indirect relay via otherNodeInfo.
	(*model.findMember(peerNodeInfo.id)).liveness.state = Peer::State::Suspected;

	auto const maybeOut = tick(model, 500, 0);
	ASSERT_TRUE(maybeOut.isOk());

	bool sawConnect      = false;
	bool sawDirectPing   = false;
	bool sawIndirectPing = false;
	for (auto const& reply : (*maybeOut).messages) {
		if (std::holds_alternative<ConnectRequest>(reply.message)) {
			sawConnect = (reply.address == seedAddr);
		} else if (std::holds_alternative<PingMessage>(reply.message)) {
			auto const& ping = std::get<PingMessage>(reply.message);
			if (ping.targetId == peerNodeInfo.id && ping.ttl == 0 && reply.address == peer1Addr) {
				sawDirectPing = true;
			}
			if (ping.targetId == peerNodeInfo.id && ping.ttl == 1 && reply.address == peer2Addr) {
				sawIndirectPing = true;
			}
		}
	}

	EXPECT_TRUE(sawConnect);
	EXPECT_TRUE(sawDirectPing);
	EXPECT_TRUE(sawIndirectPing);
}


TEST_F(TestProtocol, buildLeaveMessagesTargetsOnlyNonDeadMembers) {
	auto model = makeModel();
	ASSERT_TRUE(model.addPeer(remoteAddress, peerNodeInfo).isOk());
	ASSERT_TRUE(model.addPeer(tryParseAddress("10.1.2.9:9000").unwrap(), otherNodeInfo).isOk());
	model.pronouncePeerDead(otherNodeInfo);

	UpdateEffect::Reply leaveBuf[4]{};
	auto const          count = buildLeaveMessages(model, arrayView(leaveBuf));
	ASSERT_EQ(1U, count);
	EXPECT_EQ(remoteAddress, leaveBuf[0].address);
	ASSERT_TRUE(std::holds_alternative<LeaveMessage>(leaveBuf[0].message));
	EXPECT_EQ(selfNodeInfo, std::get<LeaveMessage>(leaveBuf[0].message).nodeInfo);
}
