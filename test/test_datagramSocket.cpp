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
 *	@file		test/test_datagramSocket.cpp
 *	@brief		Batched UDP socket of the example driver, with and without batched system calls
 ******************************************************************************/
#include "datagramSocket.hpp"  // Class being tested

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <thread>
#include <vector>


using namespace Solace;
using namespace tribe;
using namespace tribe::example;


namespace /* anonymous */ {

Address const Loopback = makeIPv4Address(127, 0, 0, 1, 0);

/// Room for all that a test sends, on systems with small limits as well.
constexpr std::size_t FewDatagrams = 100;


class TestDatagramSocket : public ::testing::TestWithParam<bool> {
protected:
	SocketSettings settings() const { return {.useBatchCalls = GetParam()}; }

	/// Queue a datagram of @p size bytes that starts with @p number.
	static void enqueue(DatagramSocket& socket, Address const& to, uint32 number, std::size_t size = 8) {
		auto buffer = socket.nextDatagram();
		ASSERT_LE(size, buffer.size());
		for (std::size_t i = 0; i < size; ++i) {
			buffer[i] = static_cast<byte>((i < 4) ? (number >> (8 * i)) : i);
		}
		socket.enqueue(to, size);
	}

	static uint32 numberOf(MemoryView data) {
		uint32 number = 0;
		for (std::size_t i = 0; i < 4 && i < data.size(); ++i) {
			number |= static_cast<uint32>(data[i]) << (8 * i);
		}

		return number;
	}

	/// Receive until @p count datagrams arrived or two seconds passed.
	template <typename Handler>
	static std::size_t receive(DatagramSocket& socket, std::size_t count, Handler&& handler) {
		auto const  end   = std::chrono::steady_clock::now() + std::chrono::seconds{2};
		std::size_t total = 0;
		while (total < count && std::chrono::steady_clock::now() < end) {
			auto const received = socket.receive(handler);
			if (received == 0) {
				std::this_thread::sleep_for(std::chrono::milliseconds{1});
			}
			total += received;
		}

		return total;
	}

	asio::io_context io{};
};

}  // anonymous namespace


TEST_P(TestDatagramSocket, moreThanOneBatchArrivesInOrderWithItsSource) {
	DatagramSocket sender{io, Loopback, settings()};
	DatagramSocket receiver{io, Loopback, settings()};

	for (uint32 i = 0; i < FewDatagrams; ++i) {
		enqueue(sender, receiver.localAddress(), i, 8 + i);
	}
	sender.flush();
	EXPECT_EQ(FewDatagrams, sender.counters().sent);

	std::vector<uint32> numbers;
	receive(receiver, FewDatagrams, [&](Address const& source, MemoryView data) {
		EXPECT_EQ(sender.localAddress(), source);
		EXPECT_EQ(8 + numberOf(data), data.size());
		numbers.push_back(numberOf(data));
	});
	ASSERT_EQ(FewDatagrams, numbers.size());
	EXPECT_TRUE(std::is_sorted(numbers.begin(), numbers.end()));
	EXPECT_EQ(FewDatagrams, receiver.counters().received);
}


TEST_P(TestDatagramSocket, emptySocketReturnsAtOnce) {
	DatagramSocket socket{io, Loopback, settings()};

	EXPECT_EQ(0U, socket.receive([](Address const&, MemoryView) { FAIL(); }));
	EXPECT_EQ(0U, socket.counters().receiveErrors);
	socket.flush();
	EXPECT_EQ(0U, socket.counters().sendCalls);
}


TEST_P(TestDatagramSocket, destinationThatFailsDoesNotStopTheOthers) {
	DatagramSocket sender{io, Loopback, settings()};
	DatagramSocket receiver{io, Loopback, settings()};

	// An IPv4 socket can not send to IPv6 addresses.
	auto const unusable = *tryParseAddress("[::1]:9");
	enqueue(sender, unusable, 100);
	enqueue(sender, receiver.localAddress(), 1);
	enqueue(sender, unusable, 101);
	enqueue(sender, unusable, 102);
	enqueue(sender, receiver.localAddress(), 2);
	sender.flush();

	EXPECT_EQ(2U, sender.counters().sent);
	EXPECT_EQ(3U, sender.counters().sendErrors);
	EXPECT_TRUE(sender.counters().lastSendError);

	std::vector<uint32> numbers;
	receive(receiver, 2, [&](Address const&, MemoryView data) { numbers.push_back(numberOf(data)); });
	EXPECT_EQ((std::vector<uint32>{1, 2}), numbers);
}


TEST_P(TestDatagramSocket, bufferNotEnqueuedIsUsedAgain) {
	DatagramSocket sender{io, Loopback, settings()};
	DatagramSocket receiver{io, Loopback, settings()};

	// As when a message can not be encoded.
	auto const* const abandoned = sender.nextDatagram().dataAddress();
	EXPECT_EQ(abandoned, sender.nextDatagram().dataAddress());

	enqueue(sender, receiver.localAddress(), 7);
	sender.flush();
	EXPECT_EQ(1U, sender.counters().sent);
}


TEST_P(TestDatagramSocket, longestDatagramArrivesAndLongerOnesAreDropped) {
	DatagramSocket          receiver{io, Loopback, settings()};
	DatagramSocket          sender{io, Loopback, settings()};
	asio::ip::udp::socket   stranger{io, toAsioEndpoint(Loopback)};
	std::vector<byte> const tooLong(DatagramSocket::MaxDatagramSize + 100);

	stranger.send_to(asio::buffer(tooLong), toAsioEndpoint(receiver.localAddress()));
	enqueue(sender, receiver.localAddress(), 5, DatagramSocket::MaxDatagramSize);
	sender.flush();

	std::vector<std::size_t> sizes;
	auto const               end = std::chrono::steady_clock::now() + std::chrono::seconds{2};
	while (sizes.empty() && std::chrono::steady_clock::now() < end) {
		receiver.receive([&](Address const&, MemoryView data) { sizes.push_back(data.size()); });
	}
	EXPECT_EQ((std::vector<std::size_t>{DatagramSocket::MaxDatagramSize}), sizes);
	EXPECT_EQ(1U, receiver.counters().oversized);
}


TEST_P(TestDatagramSocket, waitReportsDatagramsThatWereLeftInTheSocket) {
	DatagramSocket sender{io, Loopback, settings()};
	DatagramSocket receiver{io, Loopback, settings()};
	for (uint32 i = 0; i < FewDatagrams; ++i) {
		enqueue(sender, receiver.localAddress(), i);
	}
	sender.flush();

	// Take only one batch for each time that the socket is reported readable.
	std::size_t received = 0;
	for (std::size_t wait = 0; wait < FewDatagrams && received < FewDatagrams; ++wait) {
		bool readable = false;
		receiver.asyncWaitReadable([&](asio::error_code const& ec) { readable = !ec; });
		io.restart();
		io.run_for(std::chrono::seconds{2});
		ASSERT_TRUE(readable);
		received += receiver.receive([](Address const&, MemoryView) {});
	}
	EXPECT_EQ(FewDatagrams, received);
}


TEST_P(TestDatagramSocket, grantedBufferIsReported) {
	constexpr uint32 Small = 128U << 10U;
	DatagramSocket   socket{io, Loopback, {Small, Small, GetParam()}};
	EXPECT_EQ(Small, socket.receiveBufferBytes());
	EXPECT_EQ(Small, socket.sendBufferBytes());

	// More than any system grants: the largest possible buffer is used, and reported as what it is.
	constexpr uint32 Huge = 1U << 30U;
	DatagramSocket   greedy{io, Loopback, {Huge, 0, GetParam()}};
	EXPECT_LE(Small, greedy.receiveBufferBytes());
	EXPECT_GE(Huge, greedy.receiveBufferBytes());
}


#if defined(__linux__)
TEST_P(TestDatagramSocket, dropsOfTheKernelAreCounted) {
	constexpr uint32 Sent = 2000;
	DatagramSocket   sender{io, Loopback, settings()};
	DatagramSocket   receiver{io, Loopback, {.receiveBufferBytes = 64U << 10U, .useBatchCalls = GetParam()}};
	ASSERT_TRUE(receiver.kernelDrops().isSome());
	EXPECT_EQ(0U, *receiver.kernelDrops());

	for (uint32 i = 0; i < Sent; ++i) {
		enqueue(sender, receiver.localAddress(), i);
	}
	sender.flush();
	ASSERT_EQ(Sent, sender.counters().sent);

	std::size_t received = 0;
	while (receiver.receive([&](Address const&, MemoryView) { ++received; }) > 0) {
	}
	EXPECT_LT(0U, received);
	EXPECT_LT(0U, *receiver.kernelDrops());
	EXPECT_EQ(Sent, received + *receiver.kernelDrops());
}


TEST(TestDatagramSocketBatches, oneCallTakesAndSendsManyDatagrams) {
	asio::io_context io{};
	DatagramSocket   sender{io, Loopback, {}};
	DatagramSocket   receiver{io, Loopback, {}};
	for (uint32 i = 0; i < DatagramSocket::BatchSize; ++i) {
		static_cast<void>(sender.nextDatagram());
		sender.enqueue(receiver.localAddress(), 8);
	}
	sender.flush();
	EXPECT_EQ(1U, sender.counters().sendCalls);

	EXPECT_EQ(DatagramSocket::BatchSize, receiver.receive([](Address const&, MemoryView) {}));
	EXPECT_EQ(1U, receiver.counters().receiveCalls);
}
#endif


INSTANTIATE_TEST_SUITE_P(Calls, TestDatagramSocket, ::testing::Bool(),
						 [](auto const& tested) { return tested.param ? "Batched" : "Single"; });
