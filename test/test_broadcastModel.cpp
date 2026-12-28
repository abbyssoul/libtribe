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
 *	@file		test/test_broadcastModel.cpp
 *	@brief		Test suite for tribe::BroadcastModel
 ******************************************************************************/
#include "tribe/broadcastModel.hpp"  // Class being tested.

#include <gtest/gtest.h>

#include <type_traits>


using namespace tribe;

static_assert(!std::is_copy_constructible_v<BroadcastModel>, "BroadcastModel must be move-only");
static_assert(!std::is_copy_assignable_v<BroadcastModel>, "BroadcastModel must be move-only");
static_assert(std::is_nothrow_move_constructible_v<BroadcastModel>, "BroadcastModel must be nothrow movable");
static_assert(std::is_nothrow_move_assignable_v<BroadcastModel>, "BroadcastModel must be nothrow movable");


TEST(TestBroadcastModel, initialModel) {
	auto maybeModel = makeBroadcastModel();
	ASSERT_TRUE(maybeModel.isOk());
	auto const model = maybeModel.moveResult();

	ASSERT_TRUE(model.groups().empty());
}


TEST(TestBroadcastModel, joinGroup) {
	auto model = makeBroadcastModel(2).unwrap();

	auto const group1Address = anyAddress(1000);
	ASSERT_TRUE(update(model, JoinBroadcastGroup{group1Address}).isOk());
	ASSERT_EQ(1U, model.groups().size());
	ASSERT_TRUE(model.findGroup(group1Address).isSome());

	auto const group2Address = anyAddress(1001);
	ASSERT_TRUE(update(model, JoinBroadcastGroup{group2Address}).isOk());
	ASSERT_EQ(2U, model.groups().size());
	ASSERT_TRUE(model.findGroup(group2Address).isSome());

	// At capacity: third group is rejected without growing storage.
	auto const overflow = update(model, JoinBroadcastGroup{anyAddress(1002)});
	EXPECT_TRUE(overflow.isError());
	EXPECT_EQ(static_cast<int>(TribeError::CapacityExceeded), overflow.getError().value());
	EXPECT_EQ(2U, model.groups().size());
}


TEST(TestBroadcastModel, leaveBroadcastGroup) {
	auto const groupAddress = tryParseAddress("10.1.2.3:7654").unwrap();
	auto       model        = makeBroadcastModel().unwrap();

	ASSERT_TRUE(update(model, JoinBroadcastGroup{groupAddress}).isOk());
	ASSERT_EQ(1U, model.groups().size());
	ASSERT_TRUE(model.findGroup(groupAddress).isSome());

	ASSERT_TRUE(update(model, LeaveBroadcastGroup{groupAddress}).isOk());
	ASSERT_EQ(0U, model.groups().size());
	ASSERT_TRUE(model.findGroup(groupAddress).isNone());
}


TEST(TestBroadcastModel, leaveBroadcastGroupNonExistent) {
	auto const groupAddress = tryParseAddress("10.1.2.3:7654").unwrap();
	auto       model        = makeBroadcastModel().unwrap();

	ASSERT_TRUE(update(model, JoinBroadcastGroup{groupAddress}).isOk());
	ASSERT_EQ(1U, model.groups().size());

	auto const someAddress = anyAddress(0);
	ASSERT_TRUE(update(model, LeaveBroadcastGroup{someAddress}).isOk());
	ASSERT_EQ(1U, model.groups().size());
	ASSERT_TRUE(model.findGroup(someAddress).isNone());
	ASSERT_TRUE(model.findGroup(groupAddress).isSome());
}


TEST(TestBroadcastModel, broadcastAndUpdateRoundsClampAtZero) {
	auto const groupAddress = tryParseAddress("239.0.0.1:5670").unwrap();
	auto       model        = makeBroadcastModel().unwrap();

	ASSERT_TRUE(update(model, JoinBroadcastGroup{groupAddress}).isOk());
	ASSERT_EQ(BroadcastGroup{}, *model.findGroup(groupAddress));

	ASSERT_TRUE(update(model, Broadcast{groupAddress, 2}).isOk());
	EXPECT_EQ(1, (*model.findGroup(groupAddress)).ttl);

	// Consuming more rounds than remaining clamps to 0 without underflow.
	ASSERT_TRUE(update(model, Broadcast{groupAddress, 10}).isOk());
	EXPECT_EQ(0, (*model.findGroup(groupAddress)).ttl);

	ASSERT_TRUE(update(model, UpdateBroadcastRounds{groupAddress, 5}).isOk());
	EXPECT_EQ(5, (*model.findGroup(groupAddress)).ttl);
}
