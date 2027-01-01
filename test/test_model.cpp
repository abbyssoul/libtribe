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
 *	@file		test/test_model.cpp
 *	@brief		Test suite for tribe::TribeModel
 ******************************************************************************/
#include "tribe/tribeModel.hpp"  // Class being tested.

#include "tribe/ostream.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <random>
#include <type_traits>


using namespace tribe;

static_assert(!std::is_copy_constructible_v<TribeModel>, "TribeModel must be move-only");
static_assert(!std::is_copy_assignable_v<TribeModel>, "TribeModel must be move-only");
static_assert(std::is_nothrow_move_constructible_v<TribeModel>, "TribeModel must be nothrow movable");
static_assert(std::is_nothrow_move_assignable_v<TribeModel>, "TribeModel must be nothrow movable");


TEST(TestTribeModel, initialModel) {
	auto model = makeTribeModel(NodeInfo{{10}, 0}).unwrap();

	ASSERT_TRUE(model.seeds().empty());
	ASSERT_TRUE(model.members().empty());
}


TEST(TestTribeModel, addAndForgetSeed) {
	auto const address = tryParseAddress("10.1.2.3:7654").unwrap();
	auto       model   = makeTribeModel(NodeInfo{{10}, 0}).unwrap();

	ASSERT_TRUE(update(model, AddSeed{address, SeedToken{}}).isOk());
	ASSERT_EQ(1U, model.seeds().size());
	ASSERT_TRUE(model.members().empty());

	// Forgetting a non-existent seed leaves existing seeds intact.
	ASSERT_TRUE(update(model, ForgetSeed{anyAddress(0)}).isOk());
	ASSERT_EQ(1U, model.seeds().size());

	ASSERT_TRUE(update(model, ForgetSeed{address}).isOk());
	ASSERT_EQ(0U, model.seeds().size());
}


TEST(TestTribeModel, seedCapacityEvictsRejectedSeed) {
	auto model = makeTribeModel(NodeInfo{.id = {10}, .gen = 0}, MembershipSettings{.maxSeeds = 1}).unwrap();

	auto const seedA = tryParseAddress("10.1.2.3:7654").unwrap();
	auto const seedB = tryParseAddress("10.1.2.4:7654").unwrap();

	ASSERT_TRUE(update(model, AddSeed{seedA, SeedToken{}}).isOk());
	// Full of active seeds: adding seedB returns CapacityExceeded.
	EXPECT_TRUE(update(model, AddSeed{seedB, SeedToken{}}).isError());

	// Mark seedA rejected: adding seedB now evicts seedA cleanly.
	ASSERT_TRUE(update(model, MarkSeedRejected{seedA}).isOk());
	ASSERT_TRUE(update(model, AddSeed{seedB, SeedToken{}}).isOk());
	EXPECT_EQ(1U, model.seeds().size());
	EXPECT_TRUE(model.findSeed(seedA).isNone());
	EXPECT_TRUE(model.findSeed(seedB).isSome());
}


TEST(TestTribeModel, addPeerAndGenerationRules) {
	auto const address = tryParseAddress("10.1.2.3:7654").unwrap();
	auto       model   = makeTribeModel(NodeInfo{{32}, 0}).unwrap();

	// Never add self.
	ASSERT_TRUE(update(model, AddPeer{anyAddress(4324), {{32}, 3}}).isOk());
	ASSERT_EQ(0U, model.members().size());

	// Add peer at generation 8.
	NodeInfo const nodeInfo{{13}, 8};
	ASSERT_TRUE(update(model, AddPeer{address, nodeInfo}).isOk());
	ASSERT_EQ(1U, model.members().size());

	// Older generation does not overwrite existing record.
	ASSERT_TRUE(update(model, AddPeer{anyAddress(213), prevGeneration(nodeInfo)}).isOk());
	ASSERT_EQ(1U, model.members().size());
	auto const peerOld = model.findMember(nodeInfo.id);
	ASSERT_TRUE(peerOld.isSome());
	EXPECT_EQ(nodeInfo.gen, (*peerOld).generation);
	EXPECT_EQ(address, (*peerOld).address);

	// Newer generation updates address and generation.
	auto const address2 = tryParseAddress("10.1.2.9:9999").unwrap();
	ASSERT_TRUE(update(model, AddPeer{address2, nextGeneration(nodeInfo)}).isOk());
	ASSERT_EQ(1U, model.members().size());
	auto const peerNew = model.findMember(nodeInfo.id);
	ASSERT_TRUE(peerNew.isSome());
	EXPECT_EQ(nodeInfo.gen + 1, (*peerNew).generation);
	EXPECT_EQ(address2, (*peerNew).address);
}


TEST(TestTribeModel, addPeerAtCapacity) {
	auto model = makeTribeModel(NodeInfo{.id = {100}, .gen = 0}, MembershipSettings{.maxPeers = 1}).unwrap();

	ASSERT_TRUE(update(model, AddPeer{anyAddress(1), {{1}, 0}}).isOk());
	auto const res = update(model, AddPeer{anyAddress(4324), {{23}, 1}});
	EXPECT_TRUE(res.isError());
	EXPECT_EQ(static_cast<int>(TribeError::CapacityExceeded), res.getError().value());

	ASSERT_EQ(1U, model.members().size());
	ASSERT_TRUE(model.findMember({1}).isSome());
}


TEST(TestTribeModel, forgetPeer) {
	auto const address = tryParseAddress("10.1.2.3:7654").unwrap();
	auto       model   = makeTribeModel(NodeInfo{{100}, 0}).unwrap();

	ASSERT_TRUE(update(model, AddPeer{address, {{1}, 0}}).isOk());
	ASSERT_TRUE(update(model, ForgetPeer{{32}}).isOk());
	ASSERT_EQ(1U, model.members().size());

	ASSERT_TRUE(update(model, ForgetPeer{{1}}).isOk());
	ASSERT_EQ(0U, model.members().size());
}


TEST(TestTribeModel, updatePeerAddressAndGeneration) {
	auto const address1 = tryParseAddress("10.1.2.3:7654").unwrap();
	auto const address2 = tryParseAddress("1.12.23.53:987").unwrap();
	auto       model    = makeTribeModel(NodeInfo{{100}, 0}).unwrap();

	ASSERT_TRUE(update(model, AddPeer{anyAddress(321), {{1}, 0}}).isOk());

	ASSERT_TRUE(update(model, UpdatePeerAddress{{{1}, 3}, address1}).isOk());
	EXPECT_EQ(address1, (*model.findMember({1})).address);

	// Older generation is ignored.
	ASSERT_TRUE(update(model, UpdatePeerAddress{{{1}, 1}, address2}).isOk());
	EXPECT_EQ(address1, (*model.findMember({1})).address);

	// Non-existent peer is ignored.
	ASSERT_TRUE(update(model, UpdatePeerAddress{{{7127}, 0}, address2}).isOk());
	EXPECT_EQ(1U, model.members().size());

	// Generation update accepts >= and ignores <.
	ASSERT_TRUE(update(model, UpdatePeerGeneration{{1}, 8, 5}).isOk());
	EXPECT_EQ(8U, (*model.findMember({1})).generation);

	ASSERT_TRUE(update(model, UpdatePeerGeneration{{1}, 4, 1}).isOk());
	EXPECT_EQ(8U, (*model.findMember({1})).generation);
}


TEST(TestTribeModel, pronouncePeerDead) {
	auto model = makeTribeModel(NodeInfo{{100}, 0}).unwrap();
	ASSERT_TRUE(update(model, AddPeer{anyAddress(321), {{1}, 0}}).isOk());
	EXPECT_EQ(Peer::State::Alive, (*model.findMember({1})).liveness.state);

	ASSERT_TRUE(update(model, PronouncePeerDead{{{32}, 1}}).isOk());
	EXPECT_EQ(Peer::State::Alive, (*model.findMember({1})).liveness.state);

	ASSERT_TRUE(update(model, PronouncePeerDead{{{1}, 1}}).isOk());
	EXPECT_EQ(Peer::State::Dead, (*model.findMember({1})).liveness.state);
}


TEST(TestTribeModel, decayPeerInfoAndExpiry) {
	auto model = makeTribeModel(NodeInfo{{100}, 0}).unwrap();
	ASSERT_TRUE(update(model, AddSeed{anyAddress(888), SeedToken{}}).isOk());
	ASSERT_TRUE(update(model, AddPeer{anyAddress(321), {{1}, 0}}).isOk());
	ASSERT_TRUE(update(model, AddPeer{anyAddress(12), {{2}, 0}}).isOk());
	ASSERT_TRUE(update(model, AddPeer{anyAddress(13), {{3}, 0}}).isOk());
	ASSERT_TRUE(update(model, PronouncePeerDead{{{3}, 3}}).isOk());

	(*model.findMember({3})).liveness.ttl = 0;
	(*model.findSeed(anyAddress(888))).ttl = 1;

	auto const decayRate = 1.0f - (Peer::MaybeNotAlive * 0.9f / Peer::CertainlyAlive);
	ASSERT_TRUE(update(model, DecayPeerInfo{1, 1000, decayRate}).isOk());

	EXPECT_EQ(2U, model.members().size());
	EXPECT_EQ(0U, model.seeds().size());

	auto const peer1 = model.findMember({1});
	ASSERT_TRUE(peer1.isSome());
	EXPECT_EQ(model.params().ttl - 1, (*peer1).liveness.ttl);
	EXPECT_EQ(Peer::State::Suspected, (*peer1).liveness.state);
}


TEST(TestTribeModel, decayPeerInfoDoesNotUnderflow) {
	auto model = makeTribeModel(NodeInfo{.id = {100}, .gen = 0}, MembershipSettings{.ttl = 3}).unwrap();

	ASSERT_TRUE(update(model, AddSeed{anyAddress(888), SeedToken{}}).isOk());
	ASSERT_TRUE(update(model, AddPeer{anyAddress(321), {{1}, 0}}).isOk());

	auto const decayRate = 1.0f - (Peer::MaybeNotAlive * 0.9f / Peer::CertainlyAlive);
	ASSERT_TRUE(update(model, DecayPeerInfo{15, 1000, decayRate}).isOk());

	ASSERT_EQ(1U, model.members().size());
	ASSERT_EQ(0U, model.seeds().size());

	auto const peer1 = model.findMember({1});
	ASSERT_TRUE(peer1.isSome());
	EXPECT_EQ(0U, (*peer1).liveness.ttl);
	EXPECT_EQ(Peer::State::Suspected, (*peer1).liveness.state);
}


TEST(TestTribeModel, findRedirectAddressPrefersHealthyLeastLoadedPeer) {
	auto model = makeTribeModel(NodeInfo{{100}, 0}).unwrap();
	ASSERT_TRUE(model.findRedirectAddress().isNone());

	auto const addr1 = tryParseAddress("10.1.2.3:7654").unwrap();
	auto const addr2 = tryParseAddress("10.1.2.4:7654").unwrap();
	ASSERT_TRUE(update(model, AddPeer{addr1, {{1}, 0}}).isOk());
	EXPECT_EQ(addr1, model.findRedirectAddress());

	// Expired peer must not be selected for redirect.
	(*model.findMember({1})).liveness.ttl = 0;
	EXPECT_TRUE(model.findRedirectAddress().isNone());

	// Restore peer 1 with higher peerCount and add peer 2 with lower peerCount.
	(*model.findMember({1})).liveness.ttl = 5;
	(*model.findMember({1})).peerCount    = 40;
	ASSERT_TRUE(update(model, AddPeer{addr2, {{2}, 0}}).isOk());
	(*model.findMember({2})).peerCount = 5;

	EXPECT_EQ(addr2, model.findRedirectAddress());
}


TEST(TestTribeModel, ageSeedsAndReplaceSeedCyclonSwap) {
	auto model = makeTribeModel(NodeInfo{.id = {10}, .gen = 0}, MembershipSettings{.maxSeeds = 2}).unwrap();

	auto const seedA = tryParseAddress("10.1.2.3:7654").unwrap();
	auto const seedB = tryParseAddress("10.1.2.4:7654").unwrap();
	auto const seedC = tryParseAddress("10.1.2.5:7654").unwrap();

	ASSERT_TRUE(model.addSeed(seedA, SeedToken{}, NodeID{.low = 1}, 0, 0).isOk());
	ASSERT_TRUE(model.addSeed(seedB, SeedToken{}, NodeID{.low = 2}, 0, 0).isOk());

	model.ageSeeds();
	EXPECT_EQ(1U, (*model.findSeed(seedA)).age);
	EXPECT_EQ(1U, (*model.findSeed(seedB)).age);

	// Cyclon swap replaces the specified victim slot even when table is full.
	EXPECT_TRUE(model.replaceSeed(seedA, seedC, SeedToken{}, NodeID{.low = 3}, 1, 0));
	EXPECT_TRUE(model.findSeed(seedA).isNone());
	EXPECT_TRUE(model.findSeed(seedC).isSome());

	// Forget dead seed by NodeID.
	model.forgetSeedById(NodeID{.low = 2});
	EXPECT_TRUE(model.findSeed(seedB).isNone());
	EXPECT_EQ(1U, model.seeds().size());
}


TEST(TestTribeModel, membersAreFoundWhileTheyComeGoAndMove) {
	constexpr Solace::uint32 Ids       = 60;
	constexpr Solace::uint32 Addresses = 40;  // Fewer than ids, so that some peers have the same address.
	auto const addressOf = [](Solace::uint32 i) { return makeIPv4Address(10, 0, 0, static_cast<Solace::uint8>(i), 7000); };

	auto model = makeTribeModel(NodeInfo{{1000}, 0}, MembershipSettings{.maxPeers = 33}).unwrap();

	std::map<Solace::uint32, Solace::uint32> expected{};  // Id to address
	Solace::uint32                           gen = 0;
	std::mt19937                             random{7};
	for (int step = 0; step < 20000; ++step) {
		auto const id      = static_cast<Solace::uint32>(random() % Ids);
		auto const address = static_cast<Solace::uint32>(random() % Addresses);
		switch (random() % 4U) {
		case 0:
		case 1:
			if (model.addPeer(addressOf(address), NodeInfo{{id}, ++gen})) {
				expected[id] = address;
			} else {
				ASSERT_EQ(33U, expected.size());
				ASSERT_FALSE(expected.contains(id));
			}
			break;
		case 2:
			model.forgetPeer({id});
			expected.erase(id);
			break;
		default:
			model.updatePeerAddress(NodeInfo{{id}, ++gen}, addressOf(address));
			if (expected.contains(id)) {
				expected[id] = address;
			}
			break;
		}

		ASSERT_EQ(expected.size(), model.members().size());
		for (Solace::uint32 i = 0; i < Ids; ++i) {
			auto const peer = model.findMember({i});
			ASSERT_EQ(expected.contains(i), peer.isSome()) << i << " at step " << step;
			if (peer) {
				ASSERT_EQ(addressOf(expected[i]), (*peer).address);
			}
		}
		for (Solace::uint32 i = 0; i < Addresses; ++i) {
			auto const known = std::any_of(expected.begin(), expected.end(), [i](auto const& e) { return e.second == i; });
			ASSERT_EQ(known, model.isActiveMemberAddress(addressOf(i))) << i << " at step " << step;
		}
	}
}


TEST(TestTribeModel, expiredMembersAreNotFoundAnyMore) {
	auto const address1 = tryParseAddress("10.1.2.3:7654").unwrap();
	auto const address2 = tryParseAddress("10.1.2.4:7654").unwrap();
	auto       model    = makeTribeModel(NodeInfo{{10}, 0}).unwrap();
	ASSERT_TRUE(model.addPeer(address1, NodeInfo{{1}, 0}).isOk());
	ASSERT_TRUE(model.addPeer(address2, NodeInfo{{2}, 0}).isOk());

	model.pronouncePeerDead(NodeInfo{{1}, 0});
	EXPECT_FALSE(model.isActiveMemberAddress(address1));
	(*model.findMember({1})).liveness.ttl = 0;
	model.decayPeerInfo(1, 1, 0.01f);

	EXPECT_TRUE(model.findMember({1}).isNone());
	ASSERT_TRUE(model.findMember({2}).isSome());
	EXPECT_EQ(address2, (*model.findMember({2})).address);
	EXPECT_TRUE(model.isActiveMemberAddress(address2));
}


TEST(TestTribeModel, idsThatDifferInOneHalfAreDifferentNodes) {
	auto       model   = makeTribeModel(NodeInfo{.id = {.low = 1}, .gen = 1}, MembershipSettings{}).unwrap();
	auto const address = makeIPv4Address(10, 0, 0, 2, 5670);
	auto const other   = makeIPv4Address(10, 0, 0, 3, 5670);
	ASSERT_TRUE(model.addPeer(address, NodeInfo{.id = {.low = 2, .high = 7}, .gen = 1}, 0).isOk());
	ASSERT_TRUE(model.addPeer(other, NodeInfo{.id = {.low = 2, .high = 8}, .gen = 1}, 0).isOk());

	EXPECT_EQ(2U, model.members().size());
	EXPECT_EQ(address, (*model.findMember(NodeID{.low = 2, .high = 7})).address);
	EXPECT_EQ(other, (*model.findMember(NodeID{.low = 2, .high = 8})).address);
	EXPECT_TRUE(model.findMember(NodeID{.low = 2}).isNone());
}
