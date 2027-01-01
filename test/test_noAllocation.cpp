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
 *	@brief		Verify zero heap allocation across parsing, encoding and TribeEngine
 ******************************************************************************/
#include "tribe/broadcastModel.hpp"
#include "tribe/networkAddress.hpp"
#include "tribe/protocol/messageParser.hpp"
#include "tribe/protocol/messageWriter.hpp"
#include "tribe/protocol/seal.hpp"
#include "tribe/tribe.hpp"

#include <solace/byteBuffer.hpp>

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


TEST(TestNoAllocation, addressParsingAndVersionedCodecDoNotAllocate) {
	ByteBuffer<Gossip::MaxMessageSize> buf{};
	MessageParser                      parser{};
	GroupID const                      cluster{.value = 7};

	auto const before = allocationCount;
	{
		auto const v4 = tryParseAddress("10.1.2.3:5670");
		ASSERT_TRUE(v4.isOk());
		auto const v6 = tryParseAddress("[2001:db8::1]:5670");
		ASSERT_TRUE(v6.isOk());
		ASSERT_TRUE(tryParseAddress("bad-address").isError());

		GossipList gossip{};
		ASSERT_TRUE(gossip.push_back(GossipItem{
				.kind    = GossipKind::Alive,
				.node    = NodeInfo{.id = {2}, .gen = 3},
				.from    = NodeID{.low = 1},
				.address = *v4,
		}).isOk());
		SampleList samples{};
		ASSERT_TRUE(samples.push_back(PeerSample{
				.node    = NodeInfo{.id = {3}, .gen = 1},
				.address = *v6,
				.age     = 1,
		}).isOk());

		{
			ByteWriter    writer{buf};
			MessageWriter msgWriter{writer, cluster};
			ASSERT_TRUE(msgWriter.write(PingMessage{
					.seqNo    = 11,
					.origin   = NodeInfo{.id = {1}, .gen = 1},
					.targetId = NodeID{.low = 2},
					.gossip   = gossip,
					.sample   = samples,
			}).isOk());
			ByteReader reader{buf};
			ASSERT_TRUE(parser.parse(reader, cluster).isOk());
		}

		{
			ByteWriter    writer{buf};
			MessageWriter msgWriter{writer, cluster};
			ASSERT_TRUE(msgWriter.write(PingRequestMessage{
					.seqNo         = 12,
					.origin        = NodeInfo{.id = {1}, .gen = 1},
					.targetId      = NodeID{.low = 3},
					.targetAddress = *v6,
					.gossip        = gossip,
			}).isOk());
			ByteReader reader{buf};
			ASSERT_TRUE(parser.parse(reader, cluster).isOk());
		}

		{
			ByteWriter    writer{buf};
			MessageWriter msgWriter{writer, cluster};
			ASSERT_TRUE(msgWriter.write(NackMessage{.seqNo = 12, .targetId = NodeID{.low = 3}}).isOk());
			ByteReader reader{buf};
			ASSERT_TRUE(parser.parse(reader, cluster).isOk());
		}
	}
	EXPECT_EQ(before, allocationCount);
}


TEST(TestNoAllocation, tribeEngineAndBroadcastModelDoNotAllocateOnHotPath) {
	auto const settings = MembershipSettings{
			.maxPeers        = 8,
			.targetPeers     = 6,
			.maxSeeds        = 8,
			.maxTombstones   = 8,
			.maxGossipEntries = 8,
			.isPromiscuous   = true,
			.allowedToJoin   = true,
			.allowedRedirect = true,
	};

	auto const selfAddr = makeIPv4Address(10, 0, 0, 1, 5670);
	auto const peerA    = makeIPv4Address(10, 0, 0, 2, 5670);
	auto const peerB    = makeIPv4Address(10, 0, 0, 3, 5670);
	auto const bcast    = makeIPv4Address(239, 0, 0, 1, 5670);

	auto engine         = makeTribeEngine(NodeInfo{.id = {1}, .gen = 1}, selfAddr, settings, 123).unwrap();
	auto broadcastModel = makeBroadcastModel(4).unwrap();

	auto const before = allocationCount;
	{
		ASSERT_TRUE(engine.addBootstrap(peerB, 0).isOk());
		ASSERT_TRUE(engine.addSeed(peerB, 0).isOk());
		ASSERT_TRUE(engine.onMessage(10, peerA, ConnectRequest{.nodeInfo = NodeInfo{.id = {2}, .gen = 1}}).isOk());
		ASSERT_TRUE(engine.onMessage(20, peerB, BroadcastMessage{.nodeInfo = NodeInfo{.id = {3}, .gen = 1}}).isOk());
		ASSERT_TRUE(engine.onMessage(30, peerA, PingMessage{
				.seqNo    = 1,
				.origin   = NodeInfo{.id = {2}, .gen = 1},
				.targetId = NodeID{.low = 1},
		}).isOk());
		ASSERT_TRUE(engine.onMessage(40, peerB, PingMessage{
				.seqNo    = 2,
				.origin   = NodeInfo{.id = {9}, .gen = 1},
				.targetId = NodeID{.low = 1},
		}, SenderTrust::ClusterMember).isOk());
		ASSERT_TRUE(engine.onTick(1050).isOk());
		ASSERT_TRUE(engine.onTick(1600).isOk());
		static_cast<void>(engine.nextDeadlineMs());
		ASSERT_TRUE(engine.onMessage(1700, peerA, LeaveMessage{.nodeInfo = NodeInfo{.id = {2}, .gen = 1}}).isOk());
		// Authenticated rejoin colliding with active tombstone triggers zero-alloc catch-up Ping.
		ASSERT_TRUE(engine.onMessage(1750, peerA, ConnectRequest{.nodeInfo = NodeInfo{.id = {2}, .gen = 1}},
									 SenderTrust::ClusterMember).isOk());
		// Fill the view, so that the last join splits an edge.
		for (uint32 id = 10; id < 20; ++id) {
			ASSERT_TRUE(engine.onMessage(1760, makeIPv4Address(10, 0, 1, static_cast<uint8>(id), 5670),
										 ConnectRequest{.nodeInfo = NodeInfo{.id = {id}, .gen = 1}}).isOk());
		}
		ASSERT_TRUE(engine.model().findMember(NodeID{.low = 19}).isSome());
		ASSERT_TRUE(engine.onMessage(1770, makeIPv4Address(10, 0, 1, 19, 5670), DisconnectMessage{
				.nodeInfo   = NodeInfo{.id = {19}, .gen = 1},
				.altAddress = peerB,
		}).isOk());
		ASSERT_TRUE(engine.model().findMember(NodeID{.low = 19}).isNone());
		ASSERT_GT(engine.stats().members, 0U);
		ASSERT_TRUE(engine.leave(1800).isOk());
		ASSERT_TRUE(engine.onTick(1800).isOk());

		ASSERT_TRUE(update(broadcastModel, JoinBroadcastGroup{.groupAddress = bcast}).isOk());
		ASSERT_TRUE(update(broadcastModel, Broadcast{.groupAddress = bcast, .rounds = 1}).isOk());
		ASSERT_TRUE(update(broadcastModel, LeaveBroadcastGroup{.groupAddress = bcast}).isOk());
	}
	EXPECT_EQ(before, allocationCount);
}


TEST(TestNoAllocation, signedDatagramsDoNotAllocate) {
	byte storage[Gossip::MaxMessageSize]{};

	auto const before = allocationCount;
	{
		Seal seal{GroupID{.value = 7}};
		ASSERT_TRUE(seal.addKey(1, StringView{"old"}.view()).isOk());
		ASSERT_TRUE(seal.addKey(2, StringView{"new"}.view()).isOk());
		ASSERT_TRUE(seal.signWith(2).isOk());
		ASSERT_TRUE(seal.removeKey(1).isOk());
		auto const datagram = seal.close(LeaveMessage{.nodeInfo = {.id = {2}, .gen = 1}}, 1, wrapMemory(storage));
		ASSERT_TRUE(datagram.isOk());
		EXPECT_TRUE(seal.open(*datagram, 1).isOk());
		storage[60] = static_cast<byte>(storage[60] ^ 1U);
		EXPECT_TRUE(seal.open(*datagram, 1).isError());
	}
	EXPECT_EQ(before, allocationCount);
}
