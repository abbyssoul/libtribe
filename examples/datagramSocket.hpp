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
 * libtribe Example: Batched UDP socket
 *	@file		examples/datagramSocket.hpp
 *	@brief		UDP socket that receives and sends many datagrams with one system call
 ******************************************************************************/
#pragma once
#ifndef TRIBE_EXAMPLES_DATAGRAMSOCKET_HPP
#define TRIBE_EXAMPLES_DATAGRAMSOCKET_HPP

#include "tribe/networkAddress.hpp"
#include "tribe/protocol/gossip.hpp"

#include <solace/hashing/hmac.hpp>
#include <solace/memoryView.hpp>
#include <solace/mutableMemoryView.hpp>
#include <solace/optional.hpp>
#include <solace/types.hpp>

#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>

#include <array>
#include <cstddef>  // std::size_t

#if defined(__linux__)
#	include <sys/socket.h>  // mmsghdr
#endif


namespace tribe::example {

struct SocketSettings {
	/// Bytes of socket buffers to ask for, 0 to keep the default of the system. The kernel can grant less.
	Solace::uint32 receiveBufferBytes{4U << 20U};
	Solace::uint32 sendBufferBytes{1U << 20U};

	/// Use recvmmsg and sendmmsg where the system has them.
	bool useBatchCalls{true};
};


struct SocketCounters {
	Solace::uint64 received{0};
	Solace::uint64 receiveCalls{0};
	Solace::uint64 receiveErrors{0};
	Solace::uint64 oversized{0};       ///< Received, but longer than any valid datagram.
	Solace::uint64 sent{0};
	Solace::uint64 sendCalls{0};
	Solace::uint64 sendBufferFull{0};  ///< Not sent, as the socket had no room.
	Solace::uint64 sendErrors{0};      ///< Not sent for another reason, see lastSendError.
	asio::error_code lastSendError{};
};


asio::ip::udp::endpoint
toAsioEndpoint(Address const& addr);

Address
fromAsioEndpoint(asio::ip::udp::endpoint const& endpoint) noexcept;


/**
 * Non-blocking UDP socket with room for one batch in each direction.
 *
 * Neither receiving nor sending ever waits: datagrams that do not fit into the socket are dropped and counted. SWIM
 * survives lost datagrams, but a node that waits is soon declared dead.
 *
 * The object takes about 160 KiB and never allocates after its construction.
 */
class DatagramSocket {
public:
	static constexpr std::size_t BatchSize       = 64;
	static constexpr std::size_t MaxDatagramSize = Gossip::MaxMessageSize + Solace::hashing::HmacSha256::TagSize;

	/// Open and bind a socket. Throws std::system_error, as Asio does.
	DatagramSocket(asio::io_context& io, Address const& bindAddress, SocketSettings const& settings);

	// Message headers point into the object.
	DatagramSocket(DatagramSocket const&) = delete;
	DatagramSocket& operator= (DatagramSocket const&) = delete;

	[[nodiscard]] Address               localAddress() const;
	[[nodiscard]] SocketCounters const& counters() const noexcept { return _counters; }

	/// Buffer sizes that the kernel granted, comparable with those in SocketSettings.
	[[nodiscard]] Solace::uint32 receiveBufferBytes() const;
	[[nodiscard]] Solace::uint32 sendBufferBytes() const;

	/// Datagrams that the kernel dropped since the socket was opened, mostly as its buffer was full. None if unknown.
	[[nodiscard]] Solace::Optional<Solace::uint32> kernelDrops() const noexcept;

	/// Call @p handler with an error_code once there is something to receive.
	template <typename Handler>
	void asyncWaitReadable(Handler&& handler) {
		_socket.async_wait(asio::ip::udp::socket::wait_read, Solace::fwd<Handler>(handler));
	}

	/**
	 * Take up to BatchSize datagrams that have arrived, and call @p handler for each with its source and content.
	 * The content is only valid during the call.
	 * @return Number of datagrams taken. With fewer than BatchSize, the socket is empty.
	 */
	template <typename Handler>
	std::size_t receive(Handler&& handler) {
		auto const count = fillReceiveBatch();
		for (std::size_t i = 0; i < count; ++i) {
			if (_rxSizes[i] > MaxDatagramSize) {
				++_counters.oversized;
				continue;
			}
			handler(fromAsioEndpoint(_rxEndpoints[i]), Solace::wrapMemory(_rxData[i].data(), _rxSizes[i]));
		}

		return count;
	}

	/// Buffer to write the next datagram to. Sends the batch first if it is full.
	[[nodiscard]] Solace::MutableMemoryView nextDatagram();

	/// Add the first @p size bytes of nextDatagram() to the batch. Without this call, the buffer is used again.
	void enqueue(Address const& destination, std::size_t size);

	/// Send all datagrams of the batch, in order. Those that can not be sent are dropped and counted.
	void flush();

	void close() noexcept;

private:
	/// One byte more than allowed, so that too long datagrams are noticed instead of cut.
	using ReceiveBuffer = std::array<Solace::byte, MaxDatagramSize + 1>;
	using SendBuffer    = std::array<Solace::byte, MaxDatagramSize>;

	std::size_t fillReceiveBatch();
	void        countUnsent(asio::error_code const& error) noexcept;

	asio::ip::udp::socket _socket;
	bool                  _useBatchCalls;
	std::size_t           _txCount{0};
	SocketCounters        _counters{};

	std::array<asio::ip::udp::endpoint, BatchSize> _rxEndpoints{};
	std::array<asio::ip::udp::endpoint, BatchSize> _txEndpoints{};
	std::array<std::size_t, BatchSize>             _rxSizes{};
	std::array<std::size_t, BatchSize>             _txSizes{};
	std::array<ReceiveBuffer, BatchSize>           _rxData{};
	std::array<SendBuffer, BatchSize>              _txData{};

#if defined(__linux__)
	std::array<iovec, BatchSize>   _rxVectors{};
	std::array<iovec, BatchSize>   _txVectors{};
	std::array<mmsghdr, BatchSize> _rxHeaders{};
	std::array<mmsghdr, BatchSize> _txHeaders{};
#endif
};

}  // End of namespace tribe::example
#endif  // TRIBE_EXAMPLES_DATAGRAMSOCKET_HPP
