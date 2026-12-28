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
 *	@file		test/test_gossip_messages.cpp
 *	@brief		Test suite for versioned MessageWriter and MessageParser
 ******************************************************************************/
#include "tribe/protocol/messageParser.hpp"  // Class being tested.
#include "tribe/protocol/messageWriter.hpp"

#include <solace/byteBuffer.hpp>
#include <solace/posixErrorDomain.hpp>
#include <solace/uuid.hpp>

#include <gtest/gtest.h>


using namespace tribe;
using namespace Solace;


struct TestGossipMessage : public ::testing::Test {
	template <typename MessageType>
	Result<MessageType, Error> expectMessage(GroupID cluster = GroupID{.value = 42}) {
		MessageParser parser{};
		ByteReader    reader{buffer};

		auto maybeMessage = parser.parse(reader, cluster);
		if (!maybeMessage) {
			ADD_FAILURE() << "Failed to parse message from buffer";
			return maybeMessage.moveError();
		}

		auto& msg = *maybeMessage;
		if (!std::holds_alternative<MessageType>(msg)) {
			ADD_FAILURE() << "Unexpected message type parsed";
			return tribe::makeError(TribeError::InvalidMessage, "expectMessage");
		}

		EXPECT_EQ(0U, reader.remaining());

		return Ok(std::get<MessageType>(mv(msg)));
	}

protected:
	GroupID  clusterId{.value = 42};
	NodeInfo selfNodeInfo{.id = {321}, .gen = 19};
	NodeInfo otherNodeInfo{.id = {7177}, .gen = 7};

	ByteBuffer<Gossip::MaxMessageSize> buffer{};
};


TEST_F(TestGossipMessage, connectRequestRoundTrip) {
	auto const token = makeRandomUUID();
	byte const authBytes[]{'s', 'e', 'c', 'r', 'e', 't'};

	ByteWriter    writer{buffer};
	MessageWriter msgWriter{writer, clusterId};
	ASSERT_TRUE(msgWriter.write(ConnectRequest{
			.nodeInfo = otherNodeInfo,
			.token    = token.view(),
			.auth     = wrapMemory(authBytes),
	}).isOk());

	auto const r = expectMessage<ConnectRequest>(clusterId);
	ASSERT_TRUE(r.isOk());
	EXPECT_EQ(otherNodeInfo, (*r).nodeInfo);
	EXPECT_EQ(token.view(), (*r).token);
	EXPECT_EQ(wrapMemory(authBytes), (*r).auth);
}


TEST_F(TestGossipMessage, connectResponseAckWithSamplesRoundTrip) {
	auto const token = makeRandomUUID();
	SampleList samples{};
	ASSERT_TRUE(samples.push_back(PeerSample{
			.node    = otherNodeInfo,
			.address = makeIPv4Address(10, 0, 0, 5, 5670),
			.age     = 2,
	}).isOk());

	ByteWriter    writer{buffer};
	MessageWriter msgWriter{writer, clusterId};
	ASSERT_TRUE(msgWriter.write(ConnectResponseAck{
			.token     = token.view(),
			.self      = selfNodeInfo,
			.peerCount = 4,
			.capacity  = 16,
			.sample    = samples,
	}).isOk());

	auto const r = expectMessage<ConnectResponseAck>(clusterId);
	ASSERT_TRUE(r.isOk());
	EXPECT_EQ(token.view(), (*r).token);
	EXPECT_EQ(selfNodeInfo, (*r).self);
	EXPECT_EQ(4U, (*r).peerCount);
	EXPECT_EQ(16U, (*r).capacity);
	ASSERT_EQ(1U, (*r).sample.size());
	EXPECT_EQ(samples[0], (*r).sample[0]);
}


TEST_F(TestGossipMessage, connectResponseRedirectAndRejectedRoundTrip) {
	auto const altIPv4 = tryParseAddress("10.1.1.3:12483").unwrap();
	auto const reason  = Solace::makeError(BasicError::Overflow, "server full");

	{
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, clusterId};
		ASSERT_TRUE(msgWriter.write(ConnectResponseRedirect{.altAddress = altIPv4, .reason = reason}).isOk());

		auto const r = expectMessage<ConnectResponseRedirect>(clusterId);
		ASSERT_TRUE(r.isOk());
		EXPECT_EQ(altIPv4, (*r).altAddress);
		EXPECT_EQ(reason, (*r).reason);
		EXPECT_EQ(StringView{"server full"}, (*r).reason.tag());
	}

	{
		auto const    altIPv6 = tryParseAddress("[2001:db8::42]:9000").unwrap();
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, clusterId};
		ASSERT_TRUE(msgWriter.write(ConnectResponseRedirect{.altAddress = altIPv6, .reason = reason}).isOk());

		auto const r = expectMessage<ConnectResponseRedirect>(clusterId);
		ASSERT_TRUE(r.isOk());
		EXPECT_EQ(altIPv6, (*r).altAddress);
	}

	{
		auto const    nakReason = tribe::makeError(TribeError::Forbidden, "closed");
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, clusterId};
		ASSERT_TRUE(msgWriter.write(ConnectResponseRejected{.reason = nakReason}).isOk());

		auto const r = expectMessage<ConnectResponseRejected>(clusterId);
		ASSERT_TRUE(r.isOk());
		EXPECT_EQ(nakReason, (*r).reason);
		EXPECT_EQ(StringView{"closed"}, (*r).reason.tag());
	}
}


TEST_F(TestGossipMessage, pingPingReqAckNackWithPiggybackRoundTrip) {
	GossipList gossip{};
	ASSERT_TRUE(gossip.push_back(GossipItem{
			.kind    = GossipKind::Alive,
			.node    = otherNodeInfo,
			.from    = selfNodeInfo.id,
			.address = makeIPv4Address(10, 0, 0, 9, 5670),
	}).isOk());
	ASSERT_TRUE(gossip.push_back(GossipItem{
			.kind = GossipKind::Suspect,
			.node = NodeInfo{.id = {99}, .gen = 3},
			.from = selfNodeInfo.id,
	}).isOk());

	SampleList samples{};
	ASSERT_TRUE(samples.push_back(PeerSample{
			.node    = NodeInfo{.id = {55}, .gen = 2},
			.address = makeIPv4Address(10, 0, 0, 55, 5670),
			.age     = 1,
	}).isOk());

	{
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, clusterId};
		ASSERT_TRUE(msgWriter.write(PingMessage{
				.seqNo    = 101,
				.origin   = selfNodeInfo,
				.targetId = otherNodeInfo.id,
				.gossip   = gossip,
				.sample   = samples,
		}).isOk());

		auto const r = expectMessage<PingMessage>(clusterId);
		ASSERT_TRUE(r.isOk());
		EXPECT_EQ(101U, (*r).seqNo);
		EXPECT_EQ(selfNodeInfo, (*r).origin);
		EXPECT_EQ(otherNodeInfo.id, (*r).targetId);
		EXPECT_EQ(gossip, (*r).gossip);
		EXPECT_EQ(samples, (*r).sample);
	}

	{
		auto const    targetAddr = makeIPv4Address(10, 0, 0, 77, 5670);
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, clusterId};
		ASSERT_TRUE(msgWriter.write(PingRequestMessage{
				.seqNo         = 202,
				.origin        = selfNodeInfo,
				.targetId      = otherNodeInfo.id,
				.targetAddress = targetAddr,
				.gossip        = gossip,
		}).isOk());

		auto const r = expectMessage<PingRequestMessage>(clusterId);
		ASSERT_TRUE(r.isOk());
		EXPECT_EQ(202U, (*r).seqNo);
		EXPECT_EQ(targetAddr, (*r).targetAddress);
		EXPECT_EQ(gossip, (*r).gossip);
	}

	{
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, clusterId};
		ASSERT_TRUE(msgWriter.write(AckMessage{
				.seqNo     = 101,
				.responder = otherNodeInfo,
				.gossip    = gossip,
				.sample    = samples,
		}).isOk());

		auto const r = expectMessage<AckMessage>(clusterId);
		ASSERT_TRUE(r.isOk());
		EXPECT_EQ(101U, (*r).seqNo);
		EXPECT_EQ(otherNodeInfo, (*r).responder);
		EXPECT_EQ(gossip, (*r).gossip);
		EXPECT_EQ(samples, (*r).sample);
	}

	{
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, clusterId};
		ASSERT_TRUE(msgWriter.write(NackMessage{.seqNo = 202, .targetId = otherNodeInfo.id}).isOk());

		auto const r = expectMessage<NackMessage>(clusterId);
		ASSERT_TRUE(r.isOk());
		EXPECT_EQ(202U, (*r).seqNo);
		EXPECT_EQ(otherNodeInfo.id, (*r).targetId);
	}
}


TEST_F(TestGossipMessage, leaveDisconnectAndBroadcastRoundTrip) {
	auto const token = makeRandomUUID();
	{
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, clusterId};
		ASSERT_TRUE(msgWriter.write(LeaveMessage{.nodeInfo = otherNodeInfo, .token = token.view()}).isOk());

		auto const r = expectMessage<LeaveMessage>(clusterId);
		ASSERT_TRUE(r.isOk());
		EXPECT_EQ(otherNodeInfo, (*r).nodeInfo);
		EXPECT_EQ(token.view(), (*r).token);
	}

	{
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, clusterId};
		auto const    altAddress = makeIPv4Address(10, 0, 0, 4, 5670);
		ASSERT_TRUE(msgWriter.write(DisconnectMessage{.nodeInfo = selfNodeInfo, .altAddress = altAddress}).isOk());

		auto const r = expectMessage<DisconnectMessage>(clusterId);
		ASSERT_TRUE(r.isOk());
		EXPECT_EQ(selfNodeInfo, (*r).nodeInfo);
		EXPECT_EQ(altAddress, (*r).altAddress);
	}

	{
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, clusterId};
		ASSERT_TRUE(msgWriter.write(BroadcastMessage{.nodeInfo = selfNodeInfo}).isOk());

		auto const r = expectMessage<BroadcastMessage>(clusterId);
		ASSERT_TRUE(r.isOk());
		EXPECT_EQ(selfNodeInfo, (*r).nodeInfo);
	}
}


TEST_F(TestGossipMessage, rejectsBadVersionClusterBytecodeAndTruncation) {
	MessageParser parser{};

	// Wrong protocol version.
	{
		byte const badVer[]{99, static_cast<byte>(Gossip::MessageType::Broadcast), 0, 0, 0, 0, 0, 0, 0, 0};
		ByteReader reader{wrapMemory(badVer)};
		auto const res = parser.parse(reader);
		ASSERT_TRUE(res.isError());
		EXPECT_EQ(static_cast<int>(TribeError::UnsupportedVersion), res.getError().value());
	}

	// Wrong cluster ID.
	{
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, GroupID{.value = 7}};
		ASSERT_TRUE(msgWriter.write(BroadcastMessage{.nodeInfo = selfNodeInfo}).isOk());

		ByteReader reader{buffer};
		auto const res = parser.parse(reader, GroupID{.value = 99});
		ASSERT_TRUE(res.isError());
		EXPECT_EQ(static_cast<int>(TribeError::ClusterMismatch), res.getError().value());
	}

	// Undefined message type bytecode.
	{
		byte const badType[]{Gossip::ProtocolVersion, 100, 0, 0, 0, 0, 0, 0};
		ByteReader reader{wrapMemory(badType)};
		auto const res = parser.parse(reader);
		ASSERT_TRUE(res.isError());
		EXPECT_EQ(static_cast<int>(TribeError::InvalidMessage), res.getError().value());
	}

	// Every truncated prefix of a PingRequestMessage must fail cleanly.
	{
		GossipList gossip{};
		ASSERT_TRUE(gossip.push_back(GossipItem{
				.kind    = GossipKind::Alive,
				.node    = otherNodeInfo,
				.from    = selfNodeInfo.id,
				.address = makeIPv4Address(10, 0, 0, 1, 5670),
		}).isOk());

		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, clusterId};
		ASSERT_TRUE(msgWriter.write(PingRequestMessage{
				.seqNo         = 5,
				.origin        = selfNodeInfo,
				.targetId      = otherNodeInfo.id,
				.targetAddress = makeIPv4Address(10, 0, 0, 2, 5670),
				.gossip        = gossip,
		}).isOk());

		auto const fullView = buffer.data();
		for (MemoryView::size_type len = 0; len < fullView.size(); ++len) {
			ByteReader reader{fullView.slice(0, len)};
			EXPECT_TRUE(parser.parse(reader, clusterId).isError()) << "Expected failure at len=" << len;
		}
	}
}


TEST_F(TestGossipMessage, writerReportsBufferOverflowAndInvalidAddress) {
	ByteBuffer<4> tinyBuf{};
	ByteWriter    tinyWriter{tinyBuf};
	MessageWriter tinyMsgWriter{tinyWriter, clusterId};

	auto const overflowRes = tinyMsgWriter.write(ConnectRequest{.nodeInfo = otherNodeInfo});
	ASSERT_TRUE(overflowRes.isError());
	EXPECT_EQ(static_cast<int>(TribeError::BufferOverflow), overflowRes.getError().value());

	ByteWriter    writer{buffer};
	MessageWriter msgWriter{writer, clusterId};
	auto const    badAddrRes = msgWriter.write(
			ConnectResponseRedirect{.altAddress = Address{}, .reason = tribe::makeError(TribeError::Overloaded, "x")});
	ASSERT_TRUE(badAddrRes.isError());
	EXPECT_EQ(static_cast<int>(TribeError::InvalidAddress), badAddrRes.getError().value());
}
