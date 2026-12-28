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
 * libtribe: Network Address
 *	@file		tribe/networkAddress.hpp
 *	@brief		Platform-independent IPv4/IPv6 endpoint value type
 ******************************************************************************/
#pragma once
#ifndef TRIBE_NETWORKADDRESS_HPP
#define TRIBE_NETWORKADDRESS_HPP

#include <solace/error.hpp>
#include <solace/memoryView.hpp>
#include <solace/result.hpp>
#include <solace/stringView.hpp>
#include <solace/types.hpp>

#include <cstddef>     // std::size_t
#include <functional>  // std::hash


namespace tribe {

/// Explicit, portable address family values used both in memory and on the wire.
enum class AddressFamily : Solace::uint8 {
	Unspecified = 0,
	IPv4        = 4,
	IPv6        = 6,
};

/**
 * Platform-independent network endpoint (IPv4 or IPv6 address plus UDP/TCP port).
 *
 * Invariants:
 *  - bytes holds address octets in network byte order (big-endian).
 *  - For IPv4, bytes[0..3] are used and bytes[4..15] are always zero.
 *  - For Unspecified, port is zero and all 16 bytes are zero.
 *  - Port is stored in host byte order.
 */
struct Address {
	static constexpr std::size_t IPv4Length = 4;
	static constexpr std::size_t IPv6Length = 16;

	AddressFamily  family{AddressFamily::Unspecified};
	Solace::uint16 port{0};
	Solace::byte   bytes[IPv6Length]{};

	constexpr Address() noexcept = default;

	constexpr Address(AddressFamily addrFamily, Solace::uint16 addrPort) noexcept
		: family{addrFamily}
		, port{addrPort}
	{}

	[[nodiscard]] constexpr bool empty() const noexcept { return family == AddressFamily::Unspecified; }
	[[nodiscard]] constexpr bool isIPv4() const noexcept { return family == AddressFamily::IPv4; }
	[[nodiscard]] constexpr bool isIPv6() const noexcept { return family == AddressFamily::IPv6; }

	/// Number of meaningful address bytes for this family (0, 4 or 16).
	[[nodiscard]] constexpr std::size_t byteCount() const noexcept {
		switch (family) {
		case AddressFamily::IPv4: return IPv4Length;
		case AddressFamily::IPv6: return IPv6Length;
		case AddressFamily::Unspecified: return 0;
		}

		return 0;
	}

	/// Borrowed view of the active address octets in network byte order.
	[[nodiscard]] Solace::MemoryView addressBytes() const noexcept {
		auto const count = byteCount();
		if (count == 0) {
			return {};
		}

		return Solace::wrapMemory(bytes, count);
	}

	constexpr bool operator== (Address const& rhs) const noexcept {
		if (family != rhs.family || port != rhs.port) {
			return false;
		}

		auto const count = byteCount();
		for (std::size_t i = 0; i < count; ++i) {
			if (bytes[i] != rhs.bytes[i]) {
				return false;
			}
		}

		return true;
	}
};

/// Construct an IPv4 endpoint from its four octets and port.
[[nodiscard]]
constexpr Address
makeIPv4Address(Solace::uint8 a, Solace::uint8 b, Solace::uint8 c, Solace::uint8 d, Solace::uint16 port) noexcept {
	Address addr{AddressFamily::IPv4, port};
	addr.bytes[0] = a;
	addr.bytes[1] = b;
	addr.bytes[2] = c;
	addr.bytes[3] = d;

	return addr;
}

/// Construct an IPv6 endpoint from 16 octets in network byte order and port.
[[nodiscard]]
constexpr Address
makeIPv6Address(Solace::byte const (&octets)[Address::IPv6Length], Solace::uint16 port) noexcept {
	Address addr{AddressFamily::IPv6, port};
	for (std::size_t i = 0; i < Address::IPv6Length; ++i) {
		addr.bytes[i] = octets[i];
	}

	return addr;
}

/// Construct the wildcard IPv4 address 0.0.0.0 with the given port.
[[nodiscard]]
constexpr Address
anyAddress(Solace::uint16 port) noexcept {
	return makeIPv4Address(0, 0, 0, 0, port);
}

/// Compute a hash covering address family, port and active address octets.
[[nodiscard]]
std::size_t hashAddress(Address const& addr) noexcept;

/**
 * Parse an IPv4 (`a.b.c.d:port`) or bracketed IPv6 (`[addr]:port`) endpoint without allocating.
 * Leading and trailing ASCII whitespace are trimmed before parsing.
 * @param value Text representation of the endpoint.
 * @return Parsed Address or a TribeError::InvalidAddress error.
 */
[[nodiscard]]
Solace::Result<Address, Solace::Error> tryParseAddress(Solace::StringView value) noexcept;

}  // End of namespace tribe


namespace std {

template <>
struct hash<tribe::Address> {
	size_t operator() (tribe::Address const& value) const noexcept {
		return tribe::hashAddress(value);
	}
};

}  // End of namespace std
#endif  // TRIBE_NETWORKADDRESS_HPP
