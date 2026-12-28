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
 *	@file		examples/datagramSocket.cpp
 *	@brief		recvmmsg and sendmmsg on Linux, and one call for each datagram elsewhere
 ******************************************************************************/
#include "datagramSocket.hpp"

#include <asio/buffer.hpp>
#include <asio/error.hpp>

#include <cerrno>

#if defined(__linux__)
#	include <linux/sock_diag.h>  // SK_MEMINFO_DROPS
#endif


using namespace Solace;


namespace tribe::example {

namespace /* anonymous */ {

using udp = asio::ip::udp;

#if defined(__linux__)
constexpr bool HasBatchCalls = true;
#else
constexpr bool HasBatchCalls = false;
#endif

/// Do not ask for less than this when the system refuses larger buffers.
constexpr uint32 MinBufferBytes = 64U << 10U;


/// Linux silently grants what its limit allows. Others refuse too large sizes, so ask for less until one is accepted.
template <typename Option>
void
requestBuffer(udp::socket& socket, uint32 bytes) {
	asio::error_code ec;
	for (auto size = bytes; size > 0; size /= 2) {
		socket.set_option(Option{static_cast<int>(size)}, ec);
		if (!ec || size <= MinBufferBytes) {
			return;
		}
	}
}


/// Linux doubles the size that is asked for, to make up for its own bookkeeping. Asio takes that back.
template <typename Option>
uint32
grantedBuffer(udp::socket const& socket) {
	Option option;
	socket.get_option(option);

	return static_cast<uint32>(option.value());
}


bool
isSocketFull(asio::error_code const& error) noexcept {
	return error == asio::error::would_block || error == asio::error::try_again
			|| error == asio::error::no_buffer_space;
}

}  // anonymous namespace


udp::endpoint
toAsioEndpoint(Address const& addr) {
	if (addr.isIPv6()) {
		asio::ip::address_v6::bytes_type raw{};
		for (std::size_t i = 0; i < Address::IPv6Length; ++i) {
			raw[i] = addr.bytes[i];
		}

		return {asio::ip::address_v6{raw}, addr.port};
	}

	asio::ip::address_v4::bytes_type raw{};
	for (std::size_t i = 0; i < Address::IPv4Length; ++i) {
		raw[i] = addr.bytes[i];
	}

	return {asio::ip::address_v4{raw}, addr.port};
}


Address
fromAsioEndpoint(udp::endpoint const& endpoint) noexcept {
	auto const ip = endpoint.address();
	if (ip.is_v6()) {
		auto const raw = ip.to_v6().to_bytes();
		byte       octets[Address::IPv6Length]{};
		for (std::size_t i = 0; i < Address::IPv6Length; ++i) {
			octets[i] = raw[i];
		}

		return makeIPv6Address(octets, endpoint.port());
	}

	auto const raw = ip.to_v4().to_bytes();

	return makeIPv4Address(raw[0], raw[1], raw[2], raw[3], endpoint.port());
}


DatagramSocket::DatagramSocket(asio::io_context& io, Address const& bindAddress, SocketSettings const& settings)
	: _socket{io}
	, _useBatchCalls{HasBatchCalls && settings.useBatchCalls} {
	auto const endpoint = toAsioEndpoint(bindAddress);
	_socket.open(endpoint.protocol());
	_socket.set_option(udp::socket::reuse_address(true));
	requestBuffer<udp::socket::receive_buffer_size>(_socket, settings.receiveBufferBytes);
	requestBuffer<udp::socket::send_buffer_size>(_socket, settings.sendBufferBytes);
	_socket.non_blocking(true);
	_socket.bind(endpoint);

#if defined(__linux__)
	for (std::size_t i = 0; i < BatchSize; ++i) {
		_rxVectors[i]                    = {.iov_base = _rxData[i].data(), .iov_len = _rxData[i].size()};
		_rxHeaders[i].msg_hdr.msg_name   = _rxEndpoints[i].data();
		_rxHeaders[i].msg_hdr.msg_iov    = &_rxVectors[i];
		_rxHeaders[i].msg_hdr.msg_iovlen = 1;

		_txVectors[i]                    = {.iov_base = _txData[i].data(), .iov_len = 0};
		_txHeaders[i].msg_hdr.msg_name   = _txEndpoints[i].data();
		_txHeaders[i].msg_hdr.msg_iov    = &_txVectors[i];
		_txHeaders[i].msg_hdr.msg_iovlen = 1;
	}
#endif
}


Address
DatagramSocket::localAddress() const {
	return fromAsioEndpoint(_socket.local_endpoint());
}


uint32
DatagramSocket::receiveBufferBytes() const {
	return grantedBuffer<udp::socket::receive_buffer_size>(_socket);
}


uint32
DatagramSocket::sendBufferBytes() const {
	return grantedBuffer<udp::socket::send_buffer_size>(_socket);
}


Optional<uint32>
DatagramSocket::kernelDrops() const noexcept {
#if defined(__linux__)
	uint32    info[SK_MEMINFO_VARS]{};
	socklen_t size = sizeof(info);
	// native_handle() is not const, though it changes nothing.
	auto const fd = const_cast<udp::socket&>(_socket).native_handle();
	if (::getsockopt(fd, SOL_SOCKET, SO_MEMINFO, info, &size) != 0 || size <= SK_MEMINFO_DROPS * sizeof(uint32)) {
		return none;
	}

	return Optional<uint32>{info[SK_MEMINFO_DROPS]};
#else
	return none;
#endif
}


std::size_t
DatagramSocket::fillReceiveBatch() {
#if defined(__linux__)
	if (_useBatchCalls) {
		for (std::size_t i = 0; i < BatchSize; ++i) {
			_rxHeaders[i].msg_hdr.msg_namelen = static_cast<socklen_t>(_rxEndpoints[i].capacity());
		}

		int count = 0;
		do {
			count = ::recvmmsg(_socket.native_handle(), _rxHeaders.data(), BatchSize, MSG_DONTWAIT, nullptr);
			++_counters.receiveCalls;
		} while (count < 0 && errno == EINTR);
		if (count < 0) {
			if (errno != EAGAIN) {
				++_counters.receiveErrors;
			}

			return 0;
		}

		auto const received = static_cast<std::size_t>(count);
		for (std::size_t i = 0; i < received; ++i) {
			_rxEndpoints[i].resize(_rxHeaders[i].msg_hdr.msg_namelen);
			_rxSizes[i] = _rxHeaders[i].msg_len;
		}
		_counters.received += received;

		return received;
	}
#endif

	std::size_t received = 0;
	// Windows reports a datagram that an earlier destination refused as an error of the next receive.
	for (std::size_t attempt = 0; attempt < BatchSize; ++attempt) {
		asio::error_code ec;
		_rxSizes[received] = _socket.receive_from(asio::buffer(_rxData[received]), _rxEndpoints[received], 0, ec);
		++_counters.receiveCalls;
		if (ec == asio::error::would_block || ec == asio::error::try_again) {
			break;
		}
		if (ec == asio::error::message_size) {
			++_counters.oversized;
		} else if (ec) {
			++_counters.receiveErrors;
		} else {
			++received;
		}
	}
	_counters.received += received;

	return received;
}


MutableMemoryView
DatagramSocket::nextDatagram() {
	if (_txCount == BatchSize) {
		flush();
	}

	return wrapMemory(_txData[_txCount].data(), _txData[_txCount].size());
}


void
DatagramSocket::enqueue(Address const& destination, std::size_t size) {
	_txEndpoints[_txCount] = toAsioEndpoint(destination);
	_txSizes[_txCount]     = size;
	++_txCount;
}


void
DatagramSocket::countUnsent(asio::error_code const& error) noexcept {
	if (isSocketFull(error)) {
		++_counters.sendBufferFull;
	} else {
		++_counters.sendErrors;
		_counters.lastSendError = error;
	}
}


void
DatagramSocket::flush() {
	std::size_t next = 0;
#if defined(__linux__)
	if (_useBatchCalls) {
		for (std::size_t i = 0; i < _txCount; ++i) {
			_txVectors[i].iov_len             = _txSizes[i];
			_txHeaders[i].msg_hdr.msg_namelen = static_cast<socklen_t>(_txEndpoints[i].size());
		}

		while (next < _txCount) {
			auto const count = ::sendmmsg(_socket.native_handle(), &_txHeaders[next],
										  static_cast<unsigned int>(_txCount - next), MSG_DONTWAIT);
			++_counters.sendCalls;
			if (count >= 0) {
				_counters.sent += static_cast<uint64>(count);
				next += static_cast<std::size_t>(count);
			} else if (errno != EINTR) {
				// It is the first datagram that failed. Others can have a destination that works.
				countUnsent(asio::error_code{errno, asio::error::get_system_category()});
				++next;
			}
		}
	}
#endif

	for (; next < _txCount; ++next) {
		asio::error_code ec;
		_socket.send_to(asio::buffer(_txData[next].data(), _txSizes[next]), _txEndpoints[next], 0, ec);
		++_counters.sendCalls;
		if (ec) {
			countUnsent(ec);
		} else {
			++_counters.sent;
		}
	}
	_txCount = 0;
}


void
DatagramSocket::close() noexcept {
	asio::error_code ec;
	_socket.close(ec);
}

}  // End of namespace tribe::example
