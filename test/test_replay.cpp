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
 * @file: test/test_replay.cpp
 * @author: soultaker
 * Somebody without the secret records datagrams, and sends them again.
 *******************************************************************************/
#include "tribe/tribe.hpp"  // Class being tested

#include "tribe/errorDomain.hpp"
#include "tribe/protocol/seal.hpp"

#include <solace/stringView.hpp>

#include <gtest/gtest.h>

#include <array>
#include <functional>
#include <vector>


using namespace Solace;
using namespace tribe;


struct TestReplay : public ::testing::Test {
	static constexpr uint64 StartMs = 1'800'000'000'000U;
	static constexpr uint32 SkewMs  = 15000;

	/// A node with its own clock, and the secret of the cluster.
	struct Node {
		NodeID      id{};
		Address     address{};
		int64       aheadMs{0};
		TribeEngine engine{};
		Seal        seal{GroupID{.value = 1}};
	};

	struct Datagram {
		Address           from{};
		Address           to{};
		std::vector<byte> bytes{};
		std::size_t       kind{0};
	};

	static Address addressOf(uint8 host) { return makeIPv4Address(10, 0, 0, host, 5670); }

	uint64 wallUs(Node const& node) const {
		return static_cast<uint64>(static_cast<int64>(StartMs + _nowMs) + node.aheadMs) * 1000U;
	}

	Node makeNode(uint8 host, MembershipSettings settings = {}, int64 aheadMs = 0) {
		Node node{.id = {.low = host, .high = 0xAB}, .address = addressOf(host), .aheadMs = aheadMs};
		settings.clusterId = GroupID{.value = 1};
		node.engine =
			makeTribeEngine(NodeInfo{.id = node.id, .gen = wallUs(node) / 1000U}, node.address, settings, host)
				.unwrap();
		EXPECT_TRUE(node.seal.addKey(1, StringView{"secret"}.view()).isOk());

		return node;
	}

	/// @return What the node sends because of @p datagram.
	std::vector<Datagram> receive(Node& node, Datagram const& datagram) {
		auto const opened = node.seal.open(wrapMemory(datagram.bytes.data(), datagram.bytes.size()), wallUs(node));
		if (!opened) {
			ADD_FAILURE() << "refused";
			return {};
		}
		node.engine.setClock(_nowMs, wallUs(node) / 1000U);
		_last = node.engine.onMessage(_nowMs, datagram.from, *opened).unwrap();

		return write(node, _last);
	}

	std::vector<Datagram> write(Node& node, StepOutput const& out) {
		std::vector<Datagram> result{};
		for (auto const& directive : out.directives) {
			auto const& send = std::get<SendDatagram>(directive);
			result.push_back(write(node, send.destination, send.message));
		}

		return result;
	}

	Datagram write(Node& node, Address to, Message const& message) {
		std::array<byte, Gossip::MaxMessageSize> buffer{};
		auto const sent = node.seal.close(message, wallUs(node), wrapMemory(buffer.data(), buffer.size())).unwrap();

		return {.from = node.address, .to = to,
				.bytes = std::vector<byte>(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(sent.size())),
				.kind  = message.index()};
	}

	template <typename T>
	static std::vector<Datagram> only(std::vector<Datagram> const& all) {
		std::vector<Datagram> result{};
		for (auto const& datagram : all) {
			if (datagram.kind == Message{T{}}.index()) {
				result.push_back(datagram);
			}
		}

		return result;
	}

	/// The same datagram, from the address of somebody else.
	Datagram recorded(Datagram datagram) const {
		datagram.from = Recorder;

		return datagram;
	}

	/// @p newcomer joins @p host. @return The request and its answer.
	std::array<Datagram, 2> join(Node& newcomer, Node& host) {
		EXPECT_TRUE(newcomer.engine.addSeed(host.address, _nowMs).isOk());
		auto const asked = only<ConnectRequest>(write(newcomer, newcomer.engine.onTick(_nowMs).unwrap()));
		EXPECT_EQ(1U, asked.size());
		auto const answer = only<ConnectResponseAck>(receive(host, asked.at(0)));
		EXPECT_EQ(1U, answer.size());
		static_cast<void>(receive(newcomer, answer.at(0)));
		EXPECT_TRUE(holds(host, newcomer));
		EXPECT_TRUE(holds(newcomer, host));

		return {asked.at(0), answer.at(0)};
	}

	static bool holds(Node const& node, Node const& other) { return node.engine.model().findMember(other.id).isSome(); }

	static Peer peerOf(Node const& node, Node const& other) { return *node.engine.model().findMember(other.id); }

	TimestampMs const& now() const { return _nowMs; }
	void wait(TimestampMs ms) { _nowMs += ms; }

protected:
	Address const Recorder{makeIPv4Address(10, 0, 0, 66, 6666)};
	TimestampMs   _nowMs{1000};
	StepOutput    _last{};
};


TEST_F(TestReplay, recordedRequestDoesNotBringBackAPeerThatIsGone) {
	auto       host    = makeNode(1);
	auto       peer    = makeNode(2);
	auto const request = join(peer, host)[0];

	for (auto const& farewell : write(peer, peer.engine.leave(now()).unwrap())) {
		static_cast<void>(receive(host, farewell));
	}
	ASSERT_FALSE(holds(host, peer));

	// While the tombstone is there, and after it.
	for (TimestampMs const pause : {5000U, 9000U, 16000U, 60000U}) {
		wait(pause);
		ASSERT_TRUE(host.engine.onTick(now()).isOk());
		auto const answers = receive(host, recorded(request));
		EXPECT_FALSE(holds(host, peer)) << now();
		for (auto const& answer : answers) {
			EXPECT_EQ(peer.address, answer.to) << "the recorder gets nothing";
		}
	}
}


TEST_F(TestReplay, requestOnlyCountsWhereItWasSent) {
	auto       host    = makeNode(1);
	auto       other   = makeNode(3);
	auto       peer    = makeNode(2);
	auto const request = join(peer, host)[0];

	EXPECT_TRUE(receive(other, recorded(request)).empty());
	EXPECT_FALSE(holds(other, peer));
	EXPECT_EQ(1U, other.engine.stats().counters.misdirected);

	// Unless it was sent to one of its other addresses.
	ASSERT_TRUE(other.engine.addOwnAddress(host.address).isOk());
	EXPECT_EQ(1U, receive(other, request).size());
	EXPECT_TRUE(holds(other, peer));
}


TEST_F(TestReplay, peerIsReachedAtTheAddressThatItSigned) {
	auto host = makeNode(1);
	auto peer = makeNode(2);
	ASSERT_TRUE(peer.engine.addSeed(host.address, now()).isOk());
	auto const request = write(peer, peer.engine.onTick(now()).unwrap()).at(0);

	// Somebody on the way passes it on from another address.
	auto const answers = receive(host, recorded(request));
	ASSERT_EQ(1U, answers.size());
	EXPECT_EQ(peer.address, answers[0].to);
	EXPECT_EQ(peer.address, peerOf(host, peer).address);

	// A node that only knows "any address" has signed nothing useful.
	auto       unsure  = makeNode(3);
	auto const unknown = write(unsure, host.address, ConnectRequest{
			.nodeInfo = unsure.engine.self(), .token = 1, .address = anyAddress(5670), .toAddress = host.address});
	static_cast<void>(receive(host, unknown));
	EXPECT_EQ(unsure.address, peerOf(host, unsure).address);
}


TEST_F(TestReplay, recordedDisconnectDoesNotCutANewLink) {
	auto host = makeNode(1);
	auto peer = makeNode(2);
	join(peer, host);

	wait(10);
	auto const disconnect = write(peer, host.address, DisconnectMessage{
			.nodeInfo = peer.engine.self(), .to = host.id, .altAddress = addressOf(9)});
	static_cast<void>(receive(host, disconnect));
	ASSERT_FALSE(holds(host, peer));

	// The peer asks again.
	wait(10);
	auto const again = write(peer, host.address, ConnectRequest{
			.nodeInfo = peer.engine.self(), .token = 5, .address = peer.address, .toAddress = host.address});
	static_cast<void>(receive(host, again));
	ASSERT_TRUE(holds(host, peer));
	wait(1000);
	EXPECT_TRUE(receive(host, recorded(disconnect)).empty());
	EXPECT_TRUE(holds(host, peer));

	// A new one counts, also if a later message has overtaken it.
	auto const wanted = write(peer, host.address, DisconnectMessage{
			.nodeInfo = peer.engine.self(), .to = host.id, .altAddress = addressOf(9)});
	static_cast<void>(receive(
		host, write(peer, host.address, PingMessage{.seqNo = 1, .origin = peer.engine.self(), .targetId = host.id})));
	static_cast<void>(receive(host, wanted));
	EXPECT_FALSE(holds(host, peer));
}


/// The same for the side that asked. Its link was made by the answer.
TEST_F(TestReplay, recordedDisconnectDoesNotCutTheLinkOfANewcomer) {
	auto host = makeNode(1);
	auto peer = makeNode(2);
	join(peer, host);
	wait(10);
	auto const disconnect = write(host, peer.address, DisconnectMessage{
			.nodeInfo = host.engine.self(), .to = peer.id, .altAddress = host.address});
	static_cast<void>(receive(peer, disconnect));
	ASSERT_FALSE(holds(peer, host));

	wait(10);
	join(peer, host);
	EXPECT_TRUE(receive(peer, recorded(disconnect)).empty());
	EXPECT_TRUE(holds(peer, host));
}


TEST_F(TestReplay, recordedRequestOfAMemberIsNotAnsweredAgain) {
	auto       host    = makeNode(1);
	auto       peer    = makeNode(2);
	auto const request = join(peer, host)[0];
	wait(10);
	EXPECT_TRUE(receive(host, recorded(request)).empty());
	EXPECT_TRUE(holds(host, peer));
}


/// A tombstone keeps an old farewell away, as who comes back has a higher generation. But there is not always room for
/// one.
TEST_F(TestReplay, recordedLeaveDoesNotRemoveAPeerThatCameBack) {
	auto host  = makeNode(1, MembershipSettings{.maxTombstones = 1});
	auto peer  = makeNode(2);
	auto other = makeNode(3);
	join(peer, host);
	join(other, host);
	wait(10);
	auto const self     = peer.engine.self();
	auto const farewell = write(peer, host.address, LeaveMessage{.nodeInfo = self, .to = host.id});
	static_cast<void>(receive(host, farewell));
	static_cast<void>(
		receive(host, write(other, host.address, LeaveMessage{.nodeInfo = other.engine.self(), .to = host.id})));
	ASSERT_FALSE(holds(host, peer));

	wait(10);
	static_cast<void>(receive(host, write(peer, host.address, ConnectRequest{
			.nodeInfo = self, .token = 5, .address = peer.address, .toAddress = host.address})));
	ASSERT_TRUE(holds(host, peer));
	static_cast<void>(receive(host, recorded(farewell)));
	EXPECT_TRUE(holds(host, peer));
}


TEST_F(TestReplay, redirectCountsOnce) {
	auto host = makeNode(1);
	auto peer = makeNode(2);
	ASSERT_TRUE(peer.engine.addSeed(host.address, now()).isOk());
	auto const request = write(peer, peer.engine.onTick(now()).unwrap()).at(0);
	auto const token   = std::get<ConnectRequest>(
			host.seal.open(wrapMemory(request.bytes.data(), request.bytes.size()), wallUs(host)).unwrap().message).token;
	auto const redirect = write(host, peer.address, ConnectResponseRedirect{
			.from = host.id, .to = peer.id, .token = token, .altAddress = addressOf(9)});

	static_cast<void>(receive(peer, redirect));
	EXPECT_TRUE(peer.engine.model().findSeed(addressOf(9)).isSome());
	EXPECT_EQ(0U, peer.engine.stats().counters.notAsked);
	static_cast<void>(receive(peer, recorded(redirect)));
	EXPECT_EQ(1U, peer.engine.stats().counters.notAsked);
}


TEST_F(TestReplay, messageForAnotherNodeIsIgnored) {
	auto host  = makeNode(1);
	auto other = makeNode(3);
	auto peer  = makeNode(2);
	join(peer, host);
	join(peer, other);
	wait(10);

	// It leaves only one of them.
	auto const farewell = write(peer, host.address, LeaveMessage{.nodeInfo = peer.engine.self(), .to = host.id});
	static_cast<void>(receive(other, recorded(farewell)));
	EXPECT_TRUE(holds(other, peer));
	// A receiver has to be named. Only a newcomer and a check do not know it.
	auto const nobody = write(peer, host.address, LeaveMessage{.nodeInfo = peer.engine.self()});
	static_cast<void>(receive(other, nobody));
	EXPECT_TRUE(holds(other, peer));
	EXPECT_EQ(2U, other.engine.stats().counters.misdirected);
}


TEST_F(TestReplay, recordedPingIsNoSignOfLife) {
	auto host = makeNode(1);
	auto peer = makeNode(2);
	join(peer, host);
	wait(10);
	auto const ping =
		write(peer, host.address, PingMessage{.seqNo = 1, .origin = peer.engine.self(), .targetId = host.id});
	static_cast<void>(receive(host, ping));
	auto const heardAt = now();
	EXPECT_EQ(heardAt, peerOf(host, peer).lastHeardMs);

	wait(5000);
	auto const answers = receive(host, recorded(ping));
	EXPECT_EQ(heardAt, peerOf(host, peer).lastHeardMs);
	ASSERT_EQ(1U, answers.size());
	EXPECT_EQ(peer.address, answers[0].to) << "the recorder gets nothing";

	wait(11000);
	EXPECT_TRUE(receive(host, recorded(ping)).empty()) << "too old";
}


TEST_F(TestReplay, recordedAnswersToARequestAreIgnored) {
	auto host = makeNode(1);
	auto peer = makeNode(2);
	auto const answer = join(peer, host)[1];

	// The same node asks somebody else. What came before has another token.
	auto other = makeNode(3);
	ASSERT_TRUE(peer.engine.addSeed(other.address, now()).isOk());
	wait(3000);
	auto const asked = only<ConnectRequest>(write(peer, peer.engine.onTick(now()).unwrap()));
	ASSERT_EQ(1U, asked.size());
	static_cast<void>(receive(peer, recorded(answer)));
	EXPECT_EQ(1U, peer.engine.stats().counters.notAsked);

	for (Message const& message : {
			Message{ConnectResponseRedirect{.from = other.id, .to = peer.id, .token = 99, .altAddress = addressOf(9)}},
			Message{ConnectResponseRejected{.from = other.id, .to = peer.id, .token = 99}},
	}) {
		static_cast<void>(receive(peer, write(other, peer.address, message)));
		EXPECT_FALSE((*peer.engine.model().findSeed(other.address)).rejected);
		EXPECT_TRUE(peer.engine.model().findSeed(addressOf(9)).isNone());
	}
	EXPECT_EQ(3U, peer.engine.stats().counters.notAsked);
	static_cast<void>(receive(peer, receive(other, asked[0]).at(0)));
	EXPECT_TRUE(holds(peer, other));
}


TEST_F(TestReplay, helpersIgnoreOldRequestsWhateverTheClocksSay) {
	auto       helper = makeNode(1);
	auto       peer   = makeNode(2, {}, -14000);
	auto const limit  = MembershipSettings{}.ackTimeoutMs / 2U;
	join(peer, helper);

	auto const request = [&] {
		return write(peer, helper.address, PingRequestMessage{
				.seqNo = 7, .origin = peer.engine.self(), .to = helper.id, .targetId = {.low = 9}, .targetAddress = addressOf(9)});
	};
	static_cast<void>(receive(helper, write(peer, helper.address, PingMessage{
			.seqNo = 1, .origin = peer.engine.self(), .targetId = helper.id})));
	EXPECT_EQ(1U, only<PingMessage>(receive(helper, request())).size());

	auto const notYet = request();
	auto const old    = request();
	wait(limit);
	EXPECT_EQ(1U, only<PingMessage>(receive(helper, notYet)).size());
	wait(100);
	EXPECT_TRUE(receive(helper, old).empty()) << "not even a Nack";
	EXPECT_EQ(1U, helper.engine.stats().counters.requestsIgnored);

	// Who recorded one can not make the helper believe that this is normal.
	for (uint32 i = 0; i < 50; ++i) {
		EXPECT_TRUE(receive(helper, recorded(old)).empty());
	}
	EXPECT_EQ(1U, only<PingMessage>(receive(helper, request())).size());
}


TEST_F(TestReplay, helpersKnowFromPingsWhatIsNormal) {
	auto helper = makeNode(1);
	auto peer   = makeNode(2);
	join(peer, helper);
	static_cast<void>(receive(helper, write(peer, helper.address, PingMessage{
			.seqNo = 1, .origin = peer.engine.self(), .targetId = helper.id})));

	auto const first = write(peer, helper.address, PingRequestMessage{
			.seqNo = 7, .origin = peer.engine.self(), .to = helper.id, .targetId = {.low = 9}, .targetAddress = addressOf(9)});
	wait(300);
	EXPECT_TRUE(receive(helper, first).empty());
}


TEST_F(TestReplay, helpersGetUsedToACorrectedClock) {
	auto helper = makeNode(1);
	auto peer   = makeNode(2);
	join(peer, helper);

	auto const isHelped = [&] {
		wait(1000);
		return !receive(helper, write(peer, helper.address, PingRequestMessage{
				.seqNo = 7, .origin = peer.engine.self(), .to = helper.id, .targetId = {.low = 9}, .targetAddress = addressOf(9)}))
				.empty();
	};
	EXPECT_TRUE(isHelped());

	peer.aheadMs = -500;  // Now all it sends looks half a second older.
	EXPECT_FALSE(isHelped());
	uint32 refused = 1;
	while (!isHelped() && refused < 100) {
		++refused;
	}
	EXPECT_LE(refused, 20U);

	peer.aheadMs = 500;
	EXPECT_TRUE(isHelped());
}


TEST_F(TestReplay, onlyHelpersThatWereAskedCanAnswerAndOnlyOnce) {
	auto const settings = MembershipSettings{.indirectProbeCount = 2};
	auto       host     = makeNode(1, settings);
	auto       target   = makeNode(2);
	auto       first    = makeNode(3);
	auto       second   = makeNode(4);
	auto       stranger = makeNode(5);
	for (auto* node : {&target, &first, &second}) {
		join(*node, host);
	}

	// Nobody answers the probes until one of them goes through the helpers.
	std::vector<Datagram> asked{};
	while (asked.empty() && now() < 20000) {
		wait(100);
		asked = only<PingRequestMessage>(write(host, host.engine.onTick(now()).unwrap()));
	}
	ASSERT_EQ(2U, asked.size());
	auto& helper = (asked[0].to == first.address) ? first : (asked[0].to == second.address) ? second : target;
	auto const request = std::get<PingRequestMessage>(
			helper.seal.open(wrapMemory(asked[0].bytes.data(), asked[0].bytes.size()), wallUs(helper)).unwrap().message);

	auto const nackFrom = [&](Node& node) {
		return write(node, host.address, NackMessage{
				.seqNo = request.seqNo, .from = node.id, .to = host.id, .targetId = request.targetId});
	};
	auto const ackFrom = [&](Node& node) {
		return write(node, host.address,
					 RelayedAckMessage{.seqNo	  = request.seqNo,
									   .from	  = node.id,
									   .to		  = host.id,
									   .responder = {.id = request.targetId, .gen = StartMs + 1000U}});
	};
	auto const ignored = [&] { return host.engine.stats().counters.notAsked; };

	static_cast<void>(receive(host, nackFrom(stranger)));
	EXPECT_EQ(1U, ignored());
	static_cast<void>(receive(host, ackFrom(stranger)));
	EXPECT_EQ(2U, ignored());
	static_cast<void>(receive(host, write(helper, host.address, NackMessage{
			.seqNo = request.seqNo - 1U, .from = helper.id, .to = host.id, .targetId = request.targetId})));
	EXPECT_EQ(3U, ignored()) << "about an earlier probe";
	static_cast<void>(receive(host, nackFrom(helper)));
	EXPECT_EQ(3U, ignored());
	static_cast<void>(receive(host, nackFrom(helper)));
	EXPECT_EQ(4U, ignored()) << "it has answered already";

	// The other one missing is a sign that this node is slow itself.
	auto const before = host.engine.localHealthMultiplier();
	wait(20000);
	ASSERT_TRUE(host.engine.onTick(now()).isOk());
	EXPECT_EQ(before + 1, host.engine.localHealthMultiplier());
}


TEST_F(TestReplay, nodesTellANewcomerThatTheClocksDiffer) {
	for (int64 const ahead : {60'000, -60'000}) {
		auto host = makeNode(1);
		auto peer = makeNode(2, {}, ahead);
		ASSERT_TRUE(peer.engine.addSeed(host.address, now()).isOk());
		peer.engine.setClock(now(), wallUs(peer) / 1000U);
		auto const request = write(peer, peer.engine.onTick(now()).unwrap()).at(0);

		auto const refusal = receive(host, request);
		EXPECT_FALSE(holds(host, peer));
		ASSERT_EQ(1U, refusal.size());
		EXPECT_EQ(Message{ConnectResponseRejected{}}.index(), refusal[0].kind);

		static_cast<void>(receive(peer, refusal[0]));
		ASSERT_EQ(1U, _last.events.size());
		ASSERT_TRUE(std::holds_alternative<ClockRefused>(_last.events[0]));
		EXPECT_EQ(host.address, std::get<ClockRefused>(_last.events[0]).by);
		EXPECT_EQ(ahead, std::get<ClockRefused>(_last.events[0]).aheadMs);

		// Later, nobody can make it believe that again.
		static_cast<void>(receive(peer, recorded(refusal[0])));
		EXPECT_TRUE(_last.events.empty());
	}
}


TEST_F(TestReplay, nothingElseOfTheWrongTimeIsBelieved) {
	auto host  = makeNode(1);
	auto other = makeNode(3);
	auto peer  = makeNode(2);
	join(other, host);
	join(peer, host);
	wait(10);

	GossipList gossip{};
	ASSERT_TRUE(
		gossip.push_back(GossipItem{.kind = GossipKind::Dead, .node = other.engine.self(), .from = peer.id}).isOk());
	auto const self = peer.engine.self();
	std::vector<Datagram> messages{};
	for (Message const& message : {
			 Message{PingMessage{.seqNo = 1, .origin = self, .targetId = host.id, .gossip = gossip}},
			 Message{AckMessage{.responder = self, .to = host.id, .gossip = gossip}},
			 Message{PingRequestMessage{.origin		   = self,
										.to			   = host.id,
										.targetId	   = other.id,
										.targetAddress = other.address,
										.gossip		   = gossip}},
			 Message{
				 RelayedAckMessage{.from = peer.id, .to = host.id, .responder = other.engine.self(), .gossip = gossip}},
			 Message{LeaveMessage{.nodeInfo = self, .to = host.id}},
			 Message{DisconnectMessage{.nodeInfo = self, .to = host.id, .altAddress = addressOf(9)}},
			 Message{ConnectResponseAck{.self = self, .to = host.id}},
			 Message{BroadcastMessage{.nodeInfo = self}},
		 }) {
		messages.push_back(write(peer, host.address, message));
	}
	wait(SkewMs + 1U);
	for (auto const& message : messages) {
		EXPECT_TRUE(receive(host, recorded(message)).empty()) << message.kind;
		EXPECT_TRUE(_last.events.empty()) << message.kind;
		EXPECT_TRUE(holds(host, peer)) << message.kind;
		EXPECT_TRUE(TribeModel::isAlive(peerOf(host, other))) << message.kind;
	}
}


/// The answer to a Ping goes to the address of the peer, which the rumors in it may just have removed.
TEST_F(TestReplay, pingThatRemovesItsOwnSender) {
	auto host = makeNode(1);
	auto peer = makeNode(2);
	join(peer, host);
	wait(5000);

	PingMessage ping{.seqNo = 1, .origin = peer.engine.self(), .targetId = host.id};
	ASSERT_TRUE(ping.gossip.push_back(GossipItem{.kind = GossipKind::Left, .node = peer.engine.self()}).isOk());
	auto const answers = receive(host, write(peer, host.address, ping));
	EXPECT_FALSE(holds(host, peer));
	ASSERT_GE(answers.size(), 1U);
	EXPECT_EQ(peer.address, answers[0].to);
}


TEST_F(TestReplay, tombstonesHaveToOutliveRecordings) {
	auto const make = [](uint32 tombstoneMs, uint32 skewMs) {
		return makeTribeEngine(NodeInfo{.id = {1}, .gen = 1}, addressOf(1),
							   MembershipSettings{.tombstoneTtlMs = tombstoneMs, .maxClockSkewMs = skewMs}, 1);
	};
	EXPECT_TRUE(make(30000, 15000).isOk());
	auto const result = make(29999, 15000);
	ASSERT_TRUE(result.isError());
	EXPECT_EQ(static_cast<int>(TribeError::InvalidSettings), result.getError().value());
}


TEST_F(TestReplay, ownAddresses) {
	auto host = makeNode(1);
	EXPECT_TRUE(host.engine.addOwnAddress(Address{}).isError());
	EXPECT_TRUE(host.engine.addOwnAddress(anyAddress(5670)).isError());
	for (std::size_t i = 0; i < TribeEngine::MaxOwnAddresses; ++i) {
		EXPECT_TRUE(host.engine.addOwnAddress(addressOf(static_cast<uint8>(100U + i))).isOk());
	}
	EXPECT_TRUE(host.engine.addOwnAddress(addressOf(100)).isOk()) << "known already";
	EXPECT_TRUE(host.engine.addOwnAddress(addressOf(200)).isError()) << "no room";
}
