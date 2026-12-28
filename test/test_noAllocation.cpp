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
 *	@file		test/test_noAllocation.cpp
 *	@brief		Verify zero heap allocation across parsing, encoding and protocol handling
 ******************************************************************************/
#include "tribe/broadcastModel.hpp"
#include "tribe/networkAddress.hpp"
#include "tribe/protocol/messageParser.hpp"
#include "tribe/protocol/messageWriter.hpp"
#include "tribe/tribe.hpp"

#include <gtest/gtest.h>

#include <cstdlib>  // malloc, free
#include <new>


using namespace tribe;
using namespace Solace;


namespace /* anonymous */ {

std::size_t allocationCount = 0;

void*
countedAllocate(std::size_t size) noexcept {
	allocationCount += 1;

	return std::malloc(size ? size : 1);
}

}  // anonymous namespace

void* operator new(std::size_t size) {
	if (void* p = countedAllocate(size)) {
		return p;
	}

	throw std::bad_alloc{};
}
void* operator new[](std::size_t size) { return operator new(size); }
void* operator new(std::size_t size, std::nothrow_t const&) noexcept { return countedAllocate(size); }
void* operator new[](std::size_t size, std::nothrow_t const&) noexcept { return countedAllocate(size); }

void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::nothrow_t const&) noexcept { std::free(p); }
void operator delete[](void* p, std::nothrow_t const&) noexcept { std::free(p); }


TEST(TestNoAllocation, addressParsingAndCodecDoNotAllocate) {
	byte          buf[256]{};
	ByteWriter    writer{wrapMemory(buf)};
	MessageWriter msgWriter{writer};
	MessageParser parser{};

	auto const before = allocationCount;
	{
		auto const v4 = tryParseAddress("10.1.2.3:5670");
		ASSERT_TRUE(v4.isOk());
		auto const v6 = tryParseAddress("[2001:db8::1]:5670");
		ASSERT_TRUE(v6.isOk());
		ASSERT_TRUE(tryParseAddress("bad-address").isError());

		ASSERT_TRUE(msgWriter.write(ConnectResponseRedirect{*v6, tribe::makeError(TribeError::Overloaded, "full")}).isOk());
		ByteReader reader{writer.viewWritten()};
		auto const parsed = parser.parse(reader);
		ASSERT_TRUE(parsed.isOk());

		writer.clear();
		ASSERT_TRUE(msgWriter.write(PingMessage{{1}, {2}, 2}).isOk());
		ByteReader pingReader{writer.viewWritten()};
		ASSERT_TRUE(parser.parse(pingReader).isOk());

		writer.clear();
		ASSERT_TRUE(msgWriter.write(LeaveMessage{{{1}, 2}, {}}).isOk());
		ByteReader leaveReader{writer.viewWritten()};
		ASSERT_TRUE(parser.parse(leaveReader).isOk());
	}
	EXPECT_EQ(before, allocationCount);
}


TEST(TestNoAllocation, modelAndProtocolHandlingDoNotAllocate) {
	MembershipSettings settings{};
	settings.isPromiscuous   = true;
	settings.allowedToJoin   = true;
	settings.allowedRedirect = true;
	settings.maxPeers        = 8;
	settings.maxSeeds        = 8;

	auto model          = makeTribeModel(NodeInfo{{1}, 1}, settings).unwrap();
	auto broadcastModel = makeBroadcastModel(4).unwrap();

	auto const peerA = makeIPv4Address(10, 0, 0, 2, 5670);
	auto const peerB = makeIPv4Address(10, 0, 0, 3, 5670);
	auto const bcast = makeIPv4Address(239, 0, 0, 1, 5670);

	auto const before = allocationCount;
	{
		ASSERT_TRUE(handleMessage(model, ConnectRequest{{{2}, 1}}, peerA).isOk());
		ASSERT_TRUE(handleMessage(model, BroadcastMessage{{{3}, 1}}, peerB).isOk());
		ASSERT_TRUE(handleMessage(model, PingMessage{{2}, {1}, 0}, peerA).isOk());
		ASSERT_TRUE(handleMessage(model, PongMessage{{1}, {{2}, 2}, 0}, peerA).isOk());
		ASSERT_TRUE(tick(model, 500, 1).isOk());

		UpdateEffect::Reply leaveBuf[4]{};
		auto const          leaveCount = buildLeaveMessages(model, arrayView(leaveBuf));
		ASSERT_EQ(1U, leaveCount);

		ASSERT_TRUE(handleMessage(model, LeaveMessage{{{2}, 2}, {}}, peerA).isOk());
		ASSERT_TRUE(update(model, DecayPeerInfo{1, 1000, 0.3f}).isOk());

		ASSERT_TRUE(update(broadcastModel, JoinBroadcastGroup{bcast}).isOk());
		ASSERT_TRUE(update(broadcastModel, Broadcast{bcast, 1}).isOk());
		ASSERT_TRUE(update(broadcastModel, LeaveBroadcastGroup{bcast}).isOk());
	}
	EXPECT_EQ(before, allocationCount);
}
