/*
*  Copyright 2027 Ivan Ryabov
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
 * @file: test/test_seal.cpp
 * @author: soultaker
 *******************************************************************************/
#include "tribe/protocol/seal.hpp"  // Class being tested

#include "tribe/errorDomain.hpp"
#include "tribe/protocol/messageWriter.hpp"

#include <solace/byteWriter.hpp>
#include <solace/stringView.hpp>

#include <gtest/gtest.h>

#include <array>
#include <cstddef>  // std::ptrdiff_t
#include <limits>
#include <vector>


using namespace Solace;
using namespace tribe;


struct TestSeal : public ::testing::Test {
	static constexpr GroupID Cluster{.value = 1};
	static constexpr uint64  Now = 1'800'000'000'000'000U;

	static Seal makeSeal(uint8 number, StringView secret) {
		Seal seal{Cluster};
		EXPECT_TRUE(seal.addKey(number, secret.view()).isOk());

		return seal;
	}

	static std::vector<byte> closed(Seal& seal, Message const& message, uint64 now = Now) {
		std::array<byte, Gossip::MaxMessageSize> buffer{};
		auto const datagram = seal.close(message, now, wrapMemory(buffer.data(), buffer.size())).unwrap();

		return std::vector<byte>(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(datagram.size()));
	}

	static MemoryView viewOf(std::vector<byte> const& bytes) { return wrapMemory(bytes.data(), bytes.size()); }

	static int errorOf(Seal& seal, std::vector<byte> const& datagram) {
		auto const result = seal.open(viewOf(datagram), Now);

		return result ? 0 : result.getError().value();
	}

	static PingMessage ping() {
		PingMessage message{
				.seqNo    = 7,
				.origin   = {.id = {.low = 2, .high = 0xAA}, .gen = 3},
				.targetId = {.low = 1},
		};
		EXPECT_TRUE(message.gossip.push_back(GossipItem{.kind = GossipKind::Dead, .node = {.id = {5}, .gen = 1}}).isOk());

		return message;
	}
};


/// The bytes come from another implementation of HMAC (Python), so that nodes of other programs can be written.
TEST_F(TestSeal, knownDatagram) {
	auto       seal     = makeSeal(7, "secret");
	auto const datagram = closed(seal, LeaveMessage{.nodeInfo = {.id = {.low = 2, .high = 0xAA}, .gen = 3}, .to = {1}}, 5);

	byte const expected[]{
			2, 9, 7, 0, 1, 0, 0, 0,
			2, 0, 0, 0, 0, 0, 0, 0, 0xAA, 0, 0, 0, 0, 0, 0, 0,
			1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
			5, 0, 0, 0, 0, 0, 0, 0,
			3, 0, 0, 0, 0, 0, 0, 0,
			0xA4, 0x4A, 0xD6, 0x1F, 0x5D, 0xDE, 0x22, 0xD4,
			0x2D, 0x66, 0xEB, 0x8B, 0x40, 0x09, 0x0F, 0xB2,
	};
	EXPECT_EQ(wrapMemory(expected), viewOf(datagram));
}


TEST_F(TestSeal, memberReadsWhatAnotherMemberWrote) {
	auto       sender   = makeSeal(1, "secret");
	auto       receiver = makeSeal(1, "secret");
	auto const message  = ping();
	auto const envelope = receiver.open(viewOf(closed(sender, message)), Now).unwrap();

	EXPECT_EQ(1U, envelope.header.key);
	EXPECT_EQ(Now, envelope.header.stamp);
	EXPECT_EQ(message.origin.id, envelope.header.from);
	EXPECT_EQ(message.targetId, envelope.header.to);
	ASSERT_TRUE(std::holds_alternative<PingMessage>(envelope.message));
	EXPECT_EQ(message.origin, std::get<PingMessage>(envelope.message).origin);
	EXPECT_EQ(message.gossip, std::get<PingMessage>(envelope.message).gossip);
}


TEST_F(TestSeal, anyChangedBitIsNoticed) {
	auto       seal     = makeSeal(1, "secret");
	auto const original = closed(seal, ping());
	for (std::size_t bit = 0; bit < original.size() * 8U; ++bit) {
		auto changed = original;
		changed[bit / 8U] = static_cast<byte>(changed[bit / 8U] ^ (1U << (bit % 8U)));
		EXPECT_NE(0, errorOf(seal, changed)) << bit;
	}
	EXPECT_EQ(0, errorOf(seal, original));
	// The eight bits of the number of the key: 1 becomes 0, or a number that is not there.
	EXPECT_EQ(1U, seal.counters().notSigned);
	EXPECT_EQ(7U, seal.counters().unknownKey);
}


TEST_F(TestSeal, anyOtherLengthIsNoticed) {
	auto       seal     = makeSeal(1, "secret");
	auto const original = closed(seal, ping());
	for (std::size_t size = 0; size < original.size(); ++size) {
		EXPECT_NE(0, errorOf(seal, {original.begin(), original.begin() + static_cast<std::ptrdiff_t>(size)})) << size;
	}
	auto longer = original;
	longer.push_back(0);
	EXPECT_EQ(static_cast<int>(TribeError::WrongSignature), errorOf(seal, longer));
}


TEST_F(TestSeal, strangersAreRefused) {
	auto member = makeSeal(1, "secret");

	Seal unsignedSeal{Cluster};
	EXPECT_EQ(static_cast<int>(TribeError::NotSigned), errorOf(member, closed(unsignedSeal, ping())));
	auto otherSecret = makeSeal(1, "Secret");
	EXPECT_EQ(static_cast<int>(TribeError::WrongSignature), errorOf(member, closed(otherSecret, ping())));
	auto otherNumber = makeSeal(2, "secret");
	EXPECT_EQ(static_cast<int>(TribeError::UnknownKey), errorOf(member, closed(otherNumber, ping())));
	Seal otherCluster{GroupID{.value = 2}};
	ASSERT_TRUE(otherCluster.addKey(1, StringView{"secret"}.view()).isOk());
	EXPECT_EQ(static_cast<int>(TribeError::ClusterMismatch), errorOf(member, closed(otherCluster, ping())));

	EXPECT_EQ(1U, member.counters().notSigned);
	EXPECT_EQ(1U, member.counters().wrongSignature);
	EXPECT_EQ(1U, member.counters().unknownKey);
	EXPECT_EQ(1U, member.counters().undecodable);

	// Who has no secret must not take a signature for checked.
	EXPECT_EQ(static_cast<int>(TribeError::UnknownKey), errorOf(unsignedSeal, closed(member, ping())));
}


TEST_F(TestSeal, withoutASecretNothingIsSigned) {
	Seal seal{Cluster};
	EXPECT_EQ(0U, seal.signingKey());
	auto const datagram = closed(seal, ping());
	EXPECT_EQ(0U, seal.open(viewOf(datagram), Now).unwrap().header.key);

	auto const signedSize = [] {
		auto other = makeSeal(1, "secret");
		return closed(other, ping()).size();
	}();
	EXPECT_EQ(datagram.size() + Seal::TagSize, signedSize);
}


/// A signature that somebody made with the secret itself, for another purpose, is none here.
TEST_F(TestSeal, secretIsNotUsedItself) {
	auto seal     = makeSeal(1, "secret");
	auto datagram = closed(seal, ping());

	auto const size = datagram.size() - Seal::TagSize;
	auto const tag  = hashing::HmacSha256{StringView{"secret"}.view()}.sign(viewOf(datagram).slice(0, size));
	for (std::size_t i = 0; i < Seal::TagSize; ++i) {
		datagram[size + i] = tag[static_cast<uint32>(i)];
	}
	EXPECT_EQ(static_cast<int>(TribeError::WrongSignature), errorOf(seal, datagram));
}


/// A member with a fault signs a message that ends too early. The signature must not be read as the missing fields.
TEST_F(TestSeal, signatureIsNotPartOfTheMessage) {
	auto seal     = makeSeal(1, "secret");
	auto datagram = closed(seal, LeaveMessage{.nodeInfo = {.id = {2}, .gen = 1}});
	datagram.resize(Gossip::headerSize());

	auto const key = hashing::HmacSha256{StringView{"secret"}.view()}.sign(StringView{"libtribe 2 sign"}.view());
	auto const tag = hashing::HmacSha256{key.data()}.sign(viewOf(datagram));
	for (uint32 i = 0; i < Seal::TagSize; ++i) {
		datagram.push_back(tag[i]);
	}
	EXPECT_EQ(static_cast<int>(TribeError::TruncatedMessage), errorOf(seal, datagram));
	EXPECT_EQ(1U, seal.counters().undecodable);
}


TEST_F(TestSeal, secretIsChangedWhileNodesTalk) {
	auto first  = makeSeal(1, "old");
	auto second = makeSeal(1, "old");
	auto const talk = [&] {
		EXPECT_EQ(0, errorOf(second, closed(first, ping())));
		EXPECT_EQ(0, errorOf(first, closed(second, ping())));
	};

	ASSERT_TRUE(first.addKey(2, StringView{"new"}.view()).isOk());
	EXPECT_EQ(1U, first.signingKey());
	talk();
	ASSERT_TRUE(second.addKey(2, StringView{"new"}.view()).isOk());
	talk();
	ASSERT_TRUE(first.signWith(2).isOk());
	talk();
	ASSERT_TRUE(second.signWith(2).isOk());
	talk();
	ASSERT_TRUE(first.removeKey(1).isOk());
	EXPECT_FALSE(first.hasKey(1));
	EXPECT_TRUE(first.hasKey(2));
	talk();
	ASSERT_TRUE(second.removeKey(1).isOk());
	talk();

	auto left = makeSeal(1, "old");
	EXPECT_EQ(static_cast<int>(TribeError::UnknownKey), errorOf(first, closed(left, ping())));

	// The next change, now the other way round in the table.
	ASSERT_TRUE(first.addKey(1, StringView{"newer"}.view()).isOk());
	ASSERT_TRUE(second.addKey(1, StringView{"newer"}.view()).isOk());
	ASSERT_TRUE(first.signWith(1).isOk());
	talk();
}


TEST_F(TestSeal, allSecretsAreReplacedAtOnce) {
	auto const secret = [](uint8 number, StringView text) { return Seal::Secret{.number = number, .bytes = text.view()}; };
	auto       first  = makeSeal(1, "old");
	auto       second = makeSeal(1, "old");
	auto const stamp  = first.open(viewOf(closed(first, ping())), Now).unwrap().header.stamp;

	ASSERT_TRUE(first.setKeys(secret(2, "new"), secret(1, "old")).isOk());
	EXPECT_EQ(2U, first.signingKey());
	EXPECT_EQ(0, errorOf(first, closed(second, ping())));
	EXPECT_EQ(static_cast<int>(TribeError::UnknownKey), errorOf(second, closed(first, ping())));
	ASSERT_TRUE(second.setKeys(secret(1, "old"), secret(2, "new")).isOk());
	EXPECT_EQ(0, errorOf(second, closed(first, ping())));

	// What it has counted, and the last time, stay.
	EXPECT_EQ(1U, second.counters().unknownKey);
	EXPECT_LT(stamp, first.open(viewOf(closed(first, ping(), Now)), Now).unwrap().header.stamp);

	// An error changes nothing.
	EXPECT_TRUE(first.setKeys(secret(0, "x")).isError());
	EXPECT_TRUE(first.setKeys(secret(3, "")).isError());
	EXPECT_TRUE(first.setKeys(secret(3, "x"), secret(3, "y")).isError());
	EXPECT_TRUE(first.setKeys(secret(3, "x"), secret(0, "y")).isError());
	EXPECT_EQ(2U, first.signingKey());
	EXPECT_TRUE(first.hasKey(1));

	// Both are new: nothing is left of the old ones.
	ASSERT_TRUE(first.setKeys(secret(3, "newer"), secret(4, "newest")).isOk());
	EXPECT_FALSE(first.hasKey(1));
	EXPECT_FALSE(first.hasKey(2));
	EXPECT_EQ(static_cast<int>(TribeError::UnknownKey), errorOf(first, closed(second, ping())));
}


TEST_F(TestSeal, keysThatCanNotWorkAreRefused) {
	Seal       seal{Cluster};
	auto const secret = StringView{"secret"}.view();
	EXPECT_TRUE(seal.addKey(0, secret).isError());
	EXPECT_TRUE(seal.addKey(1, MemoryView{}).isError());
	EXPECT_TRUE(seal.signWith(1).isError());
	EXPECT_TRUE(seal.removeKey(1).isError());

	ASSERT_TRUE(seal.addKey(1, secret).isOk());
	EXPECT_TRUE(seal.addKey(1, StringView{"other"}.view()).isError());
	EXPECT_TRUE(seal.removeKey(1).isError()) << "it signs";
	ASSERT_TRUE(seal.addKey(255, secret).isOk());
	EXPECT_TRUE(seal.addKey(3, secret).isError()) << "no room";
	EXPECT_TRUE(seal.signWith(3).isError());
	EXPECT_EQ(1U, seal.signingKey());
}


TEST_F(TestSeal, eachDatagramIsLaterThanTheOneBefore) {
	auto       seal    = makeSeal(1, "secret");
	auto const stampAt = [&seal](uint64 now) {
		return seal.open(viewOf(closed(seal, ping(), now)), now).unwrap().header.stamp;
	};

	EXPECT_EQ(Now, stampAt(Now));
	EXPECT_EQ(Now + 1U, stampAt(Now));
	EXPECT_EQ(Now + 2U, stampAt(Now - 1000U));
	EXPECT_EQ(Now + 500U, stampAt(Now + 500U));

	// Set back by more than others accept: then it begins anew with the right time.
	EXPECT_EQ(Now - 20'000'000U, stampAt(Now - 20'000'000U));
	EXPECT_EQ(Now - 20'000'000U + 1U, stampAt(Now - 20'000'000U));
}


TEST_F(TestSeal, recordingIsNoticedByItsTime) {
	constexpr uint64 Skew = 15'000'000U;

	auto       seal     = makeSeal(1, "secret");
	auto const datagram = closed(seal, ping());
	auto const trustAt  = [&](uint64 now) { return seal.open(viewOf(datagram), now).unwrap().trust; };

	EXPECT_EQ(SenderTrust::ClusterMember, trustAt(Now));
	EXPECT_EQ(SenderTrust::ClusterMember, trustAt(Now + Skew));
	EXPECT_EQ(SenderTrust::ClusterMember, trustAt(Now - Skew));
	EXPECT_EQ(0U, seal.counters().wrongTime);
	EXPECT_EQ(SenderTrust::WrongTime, trustAt(Now + Skew + 1U));
	EXPECT_EQ(SenderTrust::WrongTime, trustAt(Now - Skew - 1U));
	EXPECT_EQ(SenderTrust::WrongTime, trustAt(0));
	EXPECT_EQ(SenderTrust::WrongTime, trustAt(std::numeric_limits<uint64>::max()));
	EXPECT_EQ(4U, seal.counters().wrongTime);
}


TEST_F(TestSeal, bufferThatIsTooSmall) {
	auto       seal = makeSeal(1, "secret");
	auto const size = closed(seal, ping()).size();
	for (std::size_t room = 0; room < size; ++room) {
		std::vector<byte> buffer(size + 8U, byte{0xEE});
		auto const        result = seal.close(ping(), Now, wrapMemory(buffer.data(), room));
		ASSERT_TRUE(result.isError()) << room;
		EXPECT_EQ(static_cast<int>(TribeError::BufferOverflow), result.getError().value());
		for (auto at = room; at < buffer.size(); ++at) {
			ASSERT_EQ(0xEE, buffer[at]) << "written behind the end of " << room;
		}
	}
}


TEST_F(TestSeal, longestMessageFits) {
	auto        seal = makeSeal(1, "secret");
	Address     address{.family = AddressFamily::IPv6, .port = 5670};
	PingMessage longest{};
	while (!longest.gossip.full()) {
		ASSERT_TRUE(longest.gossip.push_back(GossipItem{.kind = GossipKind::Suspect, .address = address}).isOk());
	}
	while (!longest.sample.full()) {
		ASSERT_TRUE(longest.sample.push_back(PeerSample{.address = address}).isOk());
	}
	EXPECT_EQ(0, errorOf(seal, closed(seal, longest)));
}
