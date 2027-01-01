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
	NodeInfo selfNodeInfo{.id = {.low = 321, .high = 0xFEDCBA9876543210U}, .gen = 19};
	NodeInfo otherNodeInfo{.id = {.low = 7177, .high = 1}, .gen = 0x100000007U};

	ByteBuffer<Gossip::MaxMessageSize> buffer{};
};


TEST_F(TestGossipMessage, headerLayout) {
	ByteWriter    writer{buffer};
	MessageWriter msgWriter{writer, GroupID{.value = 0x04030201}, 0x0807060504030201U};
	ASSERT_TRUE(msgWriter.write(LeaveMessage{
			.nodeInfo = {.id = {.low = 0x1716151413121110U, .high = 0x1F1E1D1C1B1A1918U}, .gen = 0x3736353433323130U},
			.to       = {.low = 0x2726252423222120U, .high = 0x2F2E2D2C2B2A2928U},
	}).isOk());

	byte const expected[]{
			2, 9, 0, 0, 1, 2, 3, 4,
			0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F,
			0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F,
			1, 2, 3, 4, 5, 6, 7, 8,
			0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37,
	};
	EXPECT_EQ(wrapMemory(expected), buffer.data());
	EXPECT_EQ(sizeof(expected), Gossip::headerSize() + sizeof(uint64));

	ByteReader reader{buffer};
	auto const envelope = MessageParser{}.parseEnvelope(reader).unwrap();
	EXPECT_EQ(0x0807060504030201U, envelope.header.stamp);
	EXPECT_EQ(std::get<LeaveMessage>(envelope.message).nodeInfo.id, envelope.header.from);
	EXPECT_EQ(std::get<LeaveMessage>(envelope.message).to, envelope.header.to);
}


TEST_F(TestGossipMessage, laterVersionsMayAddFieldsButNotFlags) {
	ByteWriter writer{buffer};
	ASSERT_TRUE(MessageWriter(writer, clusterId).write(LeaveMessage{.nodeInfo = selfNodeInfo}).isOk());
	ASSERT_TRUE(writer.writeLE(uint32{7}).isOk());
	{
		ByteReader reader{buffer};
		EXPECT_TRUE(MessageParser{}.parse(reader, clusterId).isOk());
		EXPECT_EQ(sizeof(uint32), reader.remaining());
	}

	constexpr MemoryView::size_type FlagsAt = 3;
	auto const sent = buffer.data();
	byte       changed[64]{};
	ASSERT_LE(sent.size(), sizeof(changed));
	for (MemoryView::size_type i = 0; i < sent.size(); ++i) {
		changed[i] = sent[i];
	}
	changed[FlagsAt] = 1;
	ByteReader reader{wrapMemory(changed).slice(0, sent.size())};
	auto const result = MessageParser{}.parse(reader, clusterId);
	ASSERT_TRUE(result.isError());
	EXPECT_EQ(static_cast<int>(TribeError::InvalidMessage), result.getError().value());
}


TEST_F(TestGossipMessage, longestMessagesLeaveRoomForASignature) {
	constexpr MemoryView::size_type LongestTag = 32;

	Address address{.family = AddressFamily::IPv6, .port = 5670};
	address.bytes[0] = 0xFDU;
	GossipList gossip{};
	while (!gossip.full()) {
		ASSERT_TRUE(gossip.push_back(GossipItem{.kind = GossipKind::Suspect, .address = address}).isOk());
	}
	SampleList sample{};
	while (!sample.full()) {
		ASSERT_TRUE(sample.push_back(PeerSample{.address = address}).isOk());
	}

	Message const messages[]{
			PingMessage{.gossip = gossip, .sample = sample},
			AckMessage{.gossip = gossip, .sample = sample},
			PingRequestMessage{.targetAddress = address, .gossip = gossip},
			RelayedAckMessage{.gossip = gossip},
			ConnectResponseAck{.sample = sample},
	};
	for (auto const& message : messages) {
		ByteWriter writer{buffer};
		ASSERT_TRUE(MessageWriter(writer, clusterId).write(message).isOk());
		EXPECT_LE(writer.viewWritten().size() + LongestTag, Gossip::MaxMessageSize) << message.index();
	}
}


TEST_F(TestGossipMessage, connectRequestRoundTrip) {
	ConnectRequest const sent{
			.nodeInfo  = otherNodeInfo,
			.to        = selfNodeInfo.id,
			.token     = 0xFFEEDDCCBBAA9988U,
			.address   = makeIPv4Address(10, 0, 0, 5, 5670),
			.toAddress = tryParseAddress("[2001:db8::42]:9000").unwrap(),
	};
	ByteWriter    writer{buffer};
	MessageWriter msgWriter{writer, clusterId};
	ASSERT_TRUE(msgWriter.write(sent).isOk());

	auto const r = expectMessage<ConnectRequest>(clusterId);
	ASSERT_TRUE(r.isOk());
	EXPECT_EQ(sent.nodeInfo, (*r).nodeInfo);
	EXPECT_EQ(sent.to, (*r).to);
	EXPECT_EQ(sent.token, (*r).token);
	EXPECT_EQ(sent.address, (*r).address);
	EXPECT_EQ(sent.toAddress, (*r).toAddress);

	// A node may not know its own address.
	ByteWriter again{buffer};
	ASSERT_TRUE(MessageWriter(again, clusterId).write(ConnectRequest{.nodeInfo = otherNodeInfo}).isOk());
	auto const unknown = expectMessage<ConnectRequest>(clusterId);
	ASSERT_TRUE(unknown.isOk());
	EXPECT_TRUE((*unknown).address.empty());
}


TEST_F(TestGossipMessage, connectResponseAckWithSamplesRoundTrip) {
	constexpr uint64 Token = 12345;
	SampleList samples{};
	ASSERT_TRUE(samples.push_back(PeerSample{
			.node    = otherNodeInfo,
			.address = makeIPv4Address(10, 0, 0, 5, 5670),
			.age     = 2,
	}).isOk());

	ByteWriter    writer{buffer};
	MessageWriter msgWriter{writer, clusterId};
	ASSERT_TRUE(msgWriter.write(ConnectResponseAck{
			.token     = Token,
			.self      = selfNodeInfo,
			.to        = otherNodeInfo.id,
			.peerCount = 4,
			.capacity  = 16,
			.sample    = samples,
	}).isOk());

	auto const r = expectMessage<ConnectResponseAck>(clusterId);
	ASSERT_TRUE(r.isOk());
	EXPECT_EQ(Token, (*r).token);
	EXPECT_EQ(otherNodeInfo.id, (*r).to);
	EXPECT_EQ(selfNodeInfo, (*r).self);
	EXPECT_EQ(4U, (*r).peerCount);
	EXPECT_EQ(16U, (*r).capacity);
	ASSERT_EQ(1U, (*r).sample.size());
	EXPECT_EQ(samples[0], (*r).sample[0]);
}


TEST_F(TestGossipMessage, connectResponseRedirectAndRejectedRoundTrip) {
	auto const altIPv4 = tryParseAddress("10.1.1.3:12483").unwrap();

	{
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, clusterId};
		ASSERT_TRUE(msgWriter.write(ConnectResponseRedirect{
				.from       = selfNodeInfo.id,
				.to         = otherNodeInfo.id,
				.token      = 5,
				.altAddress = altIPv4,
				.reason     = JoinRefusal::Forbidden,
		}).isOk());

		auto const r = expectMessage<ConnectResponseRedirect>(clusterId);
		ASSERT_TRUE(r.isOk());
		EXPECT_EQ(altIPv4, (*r).altAddress);
		EXPECT_EQ(selfNodeInfo.id, (*r).from);
		EXPECT_EQ(otherNodeInfo.id, (*r).to);
		EXPECT_EQ(5U, (*r).token);
		EXPECT_EQ(JoinRefusal::Forbidden, (*r).reason);
	}

	{
		auto const    altIPv6 = tryParseAddress("[2001:db8::42]:9000").unwrap();
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, clusterId};
		ASSERT_TRUE(msgWriter.write(ConnectResponseRedirect{.altAddress = altIPv6}).isOk());

		auto const r = expectMessage<ConnectResponseRedirect>(clusterId);
		ASSERT_TRUE(r.isOk());
		EXPECT_EQ(altIPv6, (*r).altAddress);
	}

	{
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, clusterId};
		ASSERT_TRUE(msgWriter.write(ConnectResponseRejected{
				.from         = selfNodeInfo.id,
				.to           = otherNodeInfo.id,
				.token        = 6,
				.reason       = JoinRefusal::Unauthorized,
				.retryAfterMs = 1500,
		}).isOk());

		auto const r = expectMessage<ConnectResponseRejected>(clusterId);
		ASSERT_TRUE(r.isOk());
		EXPECT_EQ(selfNodeInfo.id, (*r).from);
		EXPECT_EQ(otherNodeInfo.id, (*r).to);
		EXPECT_EQ(6U, (*r).token);
		EXPECT_EQ(JoinRefusal::Unauthorized, (*r).reason);
		EXPECT_EQ(1500U, (*r).retryAfterMs);
	}
}


TEST_F(TestGossipMessage, pingPingReqAckNackWithPiggybackRoundTrip) {
	GossipList gossip{};
	ASSERT_TRUE(gossip.push_back(GossipItem{
			.kind    = GossipKind::Alive,
			.node    = otherNodeInfo,
			.address = makeIPv4Address(10, 0, 0, 9, 5670),
	}).isOk());
	ASSERT_TRUE(gossip.push_back(GossipItem{
			.kind = GossipKind::Dead,
			.node = NodeInfo{.id = {98}, .gen = 4},
			.from = otherNodeInfo.id,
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
				.to            = NodeID{.low = 3},
				.targetId      = otherNodeInfo.id,
				.targetAddress = targetAddr,
				.gossip        = gossip,
		}).isOk());

		auto const r = expectMessage<PingRequestMessage>(clusterId);
		ASSERT_TRUE(r.isOk());
		EXPECT_EQ(202U, (*r).seqNo);
		EXPECT_EQ(selfNodeInfo, (*r).origin);
		EXPECT_EQ(NodeID{.low = 3}, (*r).to);
		EXPECT_EQ(otherNodeInfo.id, (*r).targetId);
		EXPECT_EQ(targetAddr, (*r).targetAddress);
		EXPECT_EQ(gossip, (*r).gossip);
	}

	{
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, clusterId};
		ASSERT_TRUE(msgWriter.write(AckMessage{
				.seqNo     = 101,
				.responder = otherNodeInfo,
				.to        = selfNodeInfo.id,
				.gossip    = gossip,
				.sample    = samples,
		}).isOk());

		auto const r = expectMessage<AckMessage>(clusterId);
		ASSERT_TRUE(r.isOk());
		EXPECT_EQ(101U, (*r).seqNo);
		EXPECT_EQ(otherNodeInfo, (*r).responder);
		EXPECT_EQ(selfNodeInfo.id, (*r).to);
		EXPECT_EQ(gossip, (*r).gossip);
		EXPECT_EQ(samples, (*r).sample);
	}

	{
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, clusterId};
		ASSERT_TRUE(msgWriter.write(RelayedAckMessage{
				.seqNo     = 202,
				.from      = NodeID{.low = 3},
				.to        = selfNodeInfo.id,
				.responder = otherNodeInfo,
				.gossip    = gossip,
		}).isOk());

		auto const r = expectMessage<RelayedAckMessage>(clusterId);
		ASSERT_TRUE(r.isOk());
		EXPECT_EQ(202U, (*r).seqNo);
		EXPECT_EQ(NodeID{.low = 3}, (*r).from);
		EXPECT_EQ(selfNodeInfo.id, (*r).to);
		EXPECT_EQ(otherNodeInfo, (*r).responder);
		EXPECT_EQ(gossip, (*r).gossip);
	}

	{
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, clusterId};
		ASSERT_TRUE(msgWriter.write(NackMessage{
				.seqNo    = 202,
				.from     = NodeID{.low = 3},
				.to       = selfNodeInfo.id,
				.targetId = otherNodeInfo.id,
		}).isOk());

		auto const r = expectMessage<NackMessage>(clusterId);
		ASSERT_TRUE(r.isOk());
		EXPECT_EQ(202U, (*r).seqNo);
		EXPECT_EQ(NodeID{.low = 3}, (*r).from);
		EXPECT_EQ(selfNodeInfo.id, (*r).to);
		EXPECT_EQ(otherNodeInfo.id, (*r).targetId);
	}
}


TEST_F(TestGossipMessage, leaveDisconnectAndBroadcastRoundTrip) {
	{
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, clusterId};
		ASSERT_TRUE(msgWriter.write(LeaveMessage{.nodeInfo = otherNodeInfo, .to = selfNodeInfo.id}).isOk());

		auto const r = expectMessage<LeaveMessage>(clusterId);
		ASSERT_TRUE(r.isOk());
		EXPECT_EQ(otherNodeInfo, (*r).nodeInfo);
		EXPECT_EQ(selfNodeInfo.id, (*r).to);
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

	// Wrong protocol version, in a datagram that is shorter than our header.
	{
		byte const badVer[]{1, static_cast<byte>(Gossip::MessageType::Broadcast), 0, 0, 0, 0, 0, 0, 0, 0};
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
		byte const badType[48]{Gossip::ProtocolVersion, 100};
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
			ConnectResponseRedirect{.altAddress = Address{}, .reason = JoinRefusal::Overloaded});
	ASSERT_TRUE(badAddrRes.isError());
	EXPECT_EQ(static_cast<int>(TribeError::InvalidAddress), badAddrRes.getError().value());
}
