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
 *	@file		test/test_address.cpp
 *	@brief		Test suite for tribe::Address and tribe::NodeInfo
 ******************************************************************************/
#include "tribe/networkAddress.hpp"  // Class being tested.
#include "tribe/nodeInfo.hpp"
#include "tribe/ostream.hpp"

#include <gtest/gtest.h>

#include <sstream>

#include <type_traits>


using namespace tribe;

static_assert(std::is_trivially_copyable_v<Address>, "Address must be trivially copyable");
static_assert(std::is_trivially_copyable_v<NodeID>, "NodeID must be trivially copyable");
static_assert(std::is_trivially_copyable_v<GroupID>, "GroupID must be trivially copyable");
static_assert(std::is_trivially_copyable_v<NodeInfo>, "NodeInfo must be trivially copyable");


TEST(TestAddress, parseIPv4) {
	auto const maybeMulticast = tryParseAddress("238.255.0.1:5670");
	ASSERT_TRUE(maybeMulticast.isOk());
	EXPECT_TRUE((*maybeMulticast).isIPv4());
	EXPECT_EQ(5670U, (*maybeMulticast).port);
	EXPECT_EQ(makeIPv4Address(238, 255, 0, 1, 5670), *maybeMulticast);

	auto const maybeBroadcast = tryParseAddress("255.255.255.255:5670");
	ASSERT_TRUE(maybeBroadcast.isOk());
	EXPECT_EQ(makeIPv4Address(255, 255, 255, 255, 5670), *maybeBroadcast);

	// Trims surrounding whitespace.
	EXPECT_TRUE(tryParseAddress("  10.0.0.1:8080  ").isOk());

	EXPECT_FALSE(tryParseAddress("").isOk());
	EXPECT_FALSE(tryParseAddress("0.0.0.1").isOk());
	EXPECT_FALSE(tryParseAddress("10.1.1.1:56705670").isOk());
	EXPECT_FALSE(tryParseAddress("10.1.1.1:5670abc").isOk());
	EXPECT_FALSE(tryParseAddress("10.1.1.1:-1").isOk());
	EXPECT_FALSE(tryParseAddress("10.1.1.1:+80").isOk());
	EXPECT_FALSE(tryParseAddress("10.1.1.1:0x10").isOk());
	EXPECT_FALSE(tryParseAddress("10.01.1.1:5670").isOk());
	EXPECT_FALSE(tryParseAddress("256.0.0.1:5670").isOk());
	EXPECT_FALSE(tryParseAddress("some-random long string ?!").isOk());
	EXPECT_FALSE(tryParseAddress("8761:0.0.0.1").isOk());
	EXPECT_FALSE(tryParseAddress("32.x.0.1:5670").isOk());
	EXPECT_FALSE(tryParseAddress("32.x.0.1:5670:321").isOk());
	EXPECT_FALSE(tryParseAddress("10.1.1.1:10.1.1.2:5670").isOk());
}


TEST(TestAddress, parseIPv6) {
	auto const maybeLocal = tryParseAddress("[ff02::1]:5678");
	ASSERT_TRUE(maybeLocal.isOk());
	EXPECT_TRUE((*maybeLocal).isIPv6());
	EXPECT_EQ(5678U, (*maybeLocal).port);

	EXPECT_TRUE(tryParseAddress("[::]:0").isOk());
	EXPECT_TRUE(tryParseAddress("[::1]:5670").isOk());
	EXPECT_TRUE(tryParseAddress("[::ffff:192.0.2.128]:5670").isOk());
	EXPECT_TRUE(tryParseAddress("[2001:db8:85a3:8d3:1319:8a2e:370:7348]:5670").isOk());
	EXPECT_TRUE(tryParseAddress("[fe80::27ae:adff:dfa1:743e]:5670").isOk());

	EXPECT_FALSE(tryParseAddress("[fe80::27ae:adff:dfa1:743e]:1235670").isOk());
	EXPECT_FALSE(tryParseAddress("[fe80::27ae:adff:dfa1:743e]:235670:327").isOk());
	EXPECT_FALSE(tryParseAddress("fe80::27ae:adff:dfa1:743e").isOk());
	EXPECT_FALSE(tryParseAddress("[ff02::1678").isOk());
	EXPECT_FALSE(tryParseAddress("[ff02:::1]:5678").isOk());
	EXPECT_FALSE(tryParseAddress("[ff02::1::2]:5678").isOk());
	EXPECT_FALSE(tryParseAddress("fe80::27ae:adff:dfa1:743e:fe80::27ae:adff").isOk());
}


TEST(TestAddress, hashIncludesPortAndFamily) {
	auto const a1 = makeIPv4Address(10, 0, 0, 1, 5000);
	auto const a2 = makeIPv4Address(10, 0, 0, 1, 5001);
	EXPECT_NE(a1, a2);
	EXPECT_NE(hashAddress(a1), hashAddress(a2));

	auto const v6a = tryParseAddress("[::1]:5000").unwrap();
	auto const v6b = tryParseAddress("[::1]:5001").unwrap();
	EXPECT_NE(v6a, v6b);
	EXPECT_NE(hashAddress(v6a), hashAddress(v6b));
}


TEST(TestNodeInfo, equalityAndInequality) {
	NodeInfo const a{{1}, 10};
	NodeInfo const same{{1}, 10};
	NodeInfo const diffGen{{1}, 11};
	NodeInfo const diffId{{2}, 10};

	EXPECT_TRUE(a == same);
	EXPECT_FALSE(a != same);

	EXPECT_FALSE(a == diffGen);
	EXPECT_TRUE(a != diffGen);

	EXPECT_FALSE(a == diffId);
	EXPECT_TRUE(a != diffId);
}


TEST(TestNodeId, isReadAsItIsWritten) {
	for (auto const id : {NodeID{.low = 1}, NodeID{.low = 0xABC}, NodeID{.low = 1, .high = 1},
						  NodeID{.low = 0x0123456789ABCDEFU, .high = 0xFEDCBA9876543210U}, NodeID{.high = 7}}) {
		std::ostringstream text{};
		text << id;
		auto const written = text.str();
		auto const read	   = tryParseNodeID(
			Solace::StringView{written.data(), static_cast<Solace::StringView::size_type>(written.size())});
		ASSERT_TRUE(read.isOk()) << written;
		EXPECT_EQ(id, *read) << written;
	}
	EXPECT_EQ((NodeID{.low = 0xAB}), tryParseNodeID("00Ab").unwrap());

	for (auto const* wrong : {"", "0", "00000000000000000000000000000000", "xyz", "0x1", "-1", " 1", "1 ",
							  "123456789012345678901234567890123"}) {
		EXPECT_TRUE(tryParseNodeID(Solace::StringView{wrong}).isError()) << wrong;
	}
}
