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
 *	@brief		Test suite for tribe::MessageWriter and tribe::MessageParser
 ******************************************************************************/
#include "tribe/protocol/messageParser.hpp"  // Class being tested.
#include "tribe/protocol/messageWriter.hpp"

#include <solace/posixErrorDomain.hpp>
#include <solace/uuid.hpp>

#include <gtest/gtest.h>


using namespace tribe;
using namespace Solace;


struct TestGossipMessage : public ::testing::Test {
	template <typename MessageType>
	Result<MessageType, Error> expectMessage() {
		MessageParser parser{};
		ByteReader    reader{messageWriter.writer().viewWritten()};

		auto maybeMessage = parser.parse(reader);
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

	void SetUp() override {
		wrapMemory(buffer).fill(0xFF);
	}

protected:
	NodeInfo selfNodeInfo{{321}, 19};
	NodeInfo otherNodeInfo{{7177}, 7};

	byte          buffer[128]{};
	ByteWriter    writer{wrapMemory(buffer)};
	MessageWriter messageWriter{writer};
};


TEST_F(TestGossipMessage, connectRequestRoundTrip) {
	auto const token = makeRandomUUID();
	byte const authBytes[]{'s', 'e', 'c', 'r', 'e', 't'};

	ASSERT_TRUE(messageWriter.write(ConnectRequest{otherNodeInfo, token.view(), wrapMemory(authBytes)}).isOk());

	auto const r = expectMessage<ConnectRequest>();
	ASSERT_TRUE(r.isOk());
	EXPECT_EQ(otherNodeInfo, (*r).nodeInfo);
	EXPECT_EQ(token.view(), (*r).token);
	EXPECT_EQ(wrapMemory(authBytes), (*r).auth);
}


TEST_F(TestGossipMessage, connectResponseAckRoundTrip) {
	auto const uuid = makeRandomUUID();
	ASSERT_TRUE(messageWriter.write(ConnectResponseAck{uuid.view(), selfNodeInfo}).isOk());

	auto const r = expectMessage<ConnectResponseAck>();
	ASSERT_TRUE(r.isOk());
	EXPECT_EQ(uuid.view(), (*r).token);
	EXPECT_EQ(selfNodeInfo, (*r).self);
}


TEST_F(TestGossipMessage, connectResponseRedirectIPv4AndIPv6RoundTrip) {
	auto const altIPv4 = tryParseAddress("10.1.1.3:12483").unwrap();
	auto const reason  = Solace::makeError(BasicError::Overflow, "server full");

	ASSERT_TRUE(messageWriter.write(ConnectResponseRedirect{altIPv4, reason}).isOk());

	auto const r = expectMessage<ConnectResponseRedirect>();
	ASSERT_TRUE(r.isOk());
	EXPECT_EQ(altIPv4, (*r).altAddress);
	EXPECT_EQ(reason, (*r).reason);
	EXPECT_EQ(StringView{"server full"}, (*r).reason.tag());

	writer.clear();
	auto const altIPv6 = tryParseAddress("[2001:db8::42]:9000").unwrap();
	ASSERT_TRUE(messageWriter.write(ConnectResponseRedirect{altIPv6, reason}).isOk());

	auto const r6 = expectMessage<ConnectResponseRedirect>();
	ASSERT_TRUE(r6.isOk());
	EXPECT_EQ(altIPv6, (*r6).altAddress);
	EXPECT_EQ(reason, (*r6).reason);
}


TEST_F(TestGossipMessage, connectResponseRejectedRoundTrip) {
	auto const reason = tribe::makeError(TribeError::Forbidden, "closed");
	ASSERT_TRUE(messageWriter.write(ConnectResponseRejected{reason}).isOk());

	auto const r = expectMessage<ConnectResponseRejected>();
	ASSERT_TRUE(r.isOk());
	EXPECT_EQ(reason, (*r).reason);
	EXPECT_EQ(StringView{"closed"}, (*r).reason.tag());
}


TEST_F(TestGossipMessage, leaveMessageRoundTrip) {
	auto const token = makeRandomUUID();
	ASSERT_TRUE(messageWriter.write(LeaveMessage{otherNodeInfo, token.view()}).isOk());

	auto const r = expectMessage<LeaveMessage>();
	ASSERT_TRUE(r.isOk());
	EXPECT_EQ(otherNodeInfo, (*r).nodeInfo);
	EXPECT_EQ(token.view(), (*r).token);
}


TEST_F(TestGossipMessage, pingAndPongRoundTrip) {
	ASSERT_TRUE(messageWriter.write(PingMessage{selfNodeInfo.id, otherNodeInfo.id, 3}).isOk());
	auto const ping = expectMessage<PingMessage>();
	ASSERT_TRUE(ping.isOk());
	EXPECT_EQ(selfNodeInfo.id, (*ping).originId);
	EXPECT_EQ(otherNodeInfo.id, (*ping).targetId);
	EXPECT_EQ(3U, (*ping).ttl);

	writer.clear();
	ASSERT_TRUE(messageWriter.write(PongMessage{selfNodeInfo.id, otherNodeInfo, 2}).isOk());
	auto const pong = expectMessage<PongMessage>();
	ASSERT_TRUE(pong.isOk());
	EXPECT_EQ(selfNodeInfo.id, (*pong).originId);
	EXPECT_EQ(otherNodeInfo, (*pong).targetInfo);
	EXPECT_EQ(2U, (*pong).ttl);
}


TEST_F(TestGossipMessage, broadcastMessageRoundTrip) {
	ASSERT_TRUE(messageWriter.write(BroadcastMessage{selfNodeInfo}).isOk());

	auto const r = expectMessage<BroadcastMessage>();
	ASSERT_TRUE(r.isOk());
	EXPECT_EQ(selfNodeInfo, (*r).nodeInfo);
}


TEST_F(TestGossipMessage, rejectsUndefinedHeaderBytecodesAndTruncatedPayloads) {
	MessageParser parser{};

	// Undefined bytecode in the gap between PongDirect (69) and Broadcast (250) must be rejected.
	byte const    gapBytes[]{100, 0, 0, 0};
	ByteReader    gapReader{wrapMemory(gapBytes)};
	auto const    gapRes = parser.parse(gapReader);
	ASSERT_TRUE(gapRes.isError());
	EXPECT_EQ(static_cast<int>(TribeError::InvalidMessage), gapRes.getError().value());

	// Truncated ConnectResponseRedirect must fail cleanly.
	auto const altIPv4 = tryParseAddress("10.1.1.3:12483").unwrap();
	auto const reason  = tribe::makeError(TribeError::Overloaded, "full");
	ASSERT_TRUE(messageWriter.write(ConnectResponseRedirect{altIPv4, reason}).isOk());

	auto const fullView = writer.viewWritten();
	for (MemoryView::size_type truncatedLen = 0; truncatedLen < fullView.size(); ++truncatedLen) {
		ByteReader truncatedReader{fullView.slice(0, truncatedLen)};
		auto const res = parser.parse(truncatedReader);
		EXPECT_TRUE(res.isError()) << "Expected failure for truncated length " << truncatedLen;
	}
}


TEST_F(TestGossipMessage, writerReportsBufferOverflowAndInvalidAddress) {
	byte          tinyBuf[4]{};
	ByteWriter    tinyWriter{wrapMemory(tinyBuf)};
	MessageWriter tinyMsgWriter{tinyWriter};

	auto const overflowRes = tinyMsgWriter.write(ConnectRequest{otherNodeInfo});
	ASSERT_TRUE(overflowRes.isError());
	EXPECT_EQ(static_cast<int>(TribeError::BufferOverflow), overflowRes.getError().value());

	// Writing an Unspecified address must fail with InvalidAddress.
	auto const badAddrRes = messageWriter.write(
			ConnectResponseRedirect{Address{}, tribe::makeError(TribeError::Overloaded, "x")});
	ASSERT_TRUE(badAddrRes.isError());
	EXPECT_EQ(static_cast<int>(TribeError::InvalidAddress), badAddrRes.getError().value());
}
