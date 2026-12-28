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
 *	@file		src/networkAddress.cpp
 *	@brief		Parsing and hashing for tribe::Address
 ******************************************************************************/
#include "tribe/networkAddress.hpp"

#include "tribe/errorDomain.hpp"

#include <textparse/parse.hpp>


using namespace Solace;


namespace tribe {

namespace /* anonymous */ {

constexpr bool
isAsciiDigit(char ch) noexcept {
	return ch >= '0' && ch <= '9';
}

constexpr bool
isAllDigits(StringView text) noexcept {
	if (text.empty()) {
		return false;
	}

	for (auto const ch : text) {
		if (!isAsciiDigit(ch)) {
			return false;
		}
	}

	return true;
}

constexpr int
hexDigitValue(char ch) noexcept {
	if (ch >= '0' && ch <= '9') {
		return ch - '0';
	}
	if (ch >= 'a' && ch <= 'f') {
		return 10 + (ch - 'a');
	}
	if (ch >= 'A' && ch <= 'F') {
		return 10 + (ch - 'A');
	}

	return -1;
}

Result<uint16, Error>
parsePort(StringView text) noexcept {
	// Reject signs and 0x hex prefixes that textparse::parseUInt16 accepts for general integers.
	if (!isAllDigits(text)) {
		return makeError(TribeError::InvalidAddress, "tryParseAddress:port");
	}

	auto maybePort = textparse::parseUInt16(text);
	if (!maybePort) {
		return makeError(TribeError::InvalidAddress, "tryParseAddress:port");
	}

	return Ok(*maybePort);
}

bool
parseIPv4Octets(StringView text, byte (&out)[Address::IPv4Length]) noexcept {
	auto rest = text;
	for (size_t i = 0; i < Address::IPv4Length; ++i) {
		StringView part;
		if (i + 1 < Address::IPv4Length) {
			auto const maybeSplit = textparse::splitFirst(rest, ".");
			if (!maybeSplit) {
				return false;
			}
			part = (*maybeSplit).head;
			rest = (*maybeSplit).tail;
		} else {
			part = rest;
		}

		// Reject empty octets, signs, hex, or redundant leading zeros like "01".
		if (!isAllDigits(part) || (part.size() > 1 && part[0] == '0')) {
			return false;
		}

		auto const maybeOctet = textparse::parseUInt8(part);
		if (!maybeOctet) {
			return false;
		}

		out[i] = *maybeOctet;
	}

	return true;
}

bool
parseHexGroup(StringView text, uint16& dest) noexcept {
	if (text.empty() || text.size() > 4) {
		return false;
	}

	uint16 value = 0;
	for (auto const ch : text) {
		auto const digit = hexDigitValue(ch);
		if (digit < 0) {
			return false;
		}
		value = static_cast<uint16>((value << 4U) | static_cast<uint16>(digit));
	}

	dest = value;

	return true;
}

/// Parse a sequence of colon-separated 16-bit hex groups (and optional trailing IPv4 dotted-quad).
bool
parseIPv6Segment(StringView text, uint16 (&groups)[8], size_t& count, size_t maxGroups, bool allowIPv4Tail) noexcept {
	count = 0;
	if (text.empty()) {
		return true;
	}

	auto rest = text;
	while (true) {
		auto const maybeSplit = textparse::splitFirst(rest, ":");
		auto const token      = maybeSplit ? (*maybeSplit).head : rest;

		if (!maybeSplit && allowIPv4Tail && token.indexOf('.').isSome()) {
			if (count + 2 > maxGroups) {
				return false;
			}

			byte ipv4[Address::IPv4Length]{};
			if (!parseIPv4Octets(token, ipv4)) {
				return false;
			}

			groups[count++] = static_cast<uint16>((static_cast<uint16>(ipv4[0]) << 8U) | ipv4[1]);
			groups[count++] = static_cast<uint16>((static_cast<uint16>(ipv4[2]) << 8U) | ipv4[3]);

			return true;
		}

		if (count >= maxGroups) {
			return false;
		}

		uint16 groupValue = 0;
		if (!parseHexGroup(token, groupValue)) {
			return false;
		}
		groups[count++] = groupValue;

		if (!maybeSplit) {
			return true;
		}
		rest = (*maybeSplit).tail;
		if (rest.empty()) {
			// Trailing single ':' is invalid.
			return false;
		}
	}
}

bool
parseIPv6Bytes(StringView text, byte (&out)[Address::IPv6Length]) noexcept {
	if (text.empty()) {
		return false;
	}

	uint16 headGroups[8]{};
	uint16 tailGroups[8]{};
	size_t headCount = 0;
	size_t tailCount = 0;

	auto const maybeDoubleColon = textparse::splitFirst(text, "::");
	if (maybeDoubleColon) {
		auto const head = (*maybeDoubleColon).head;
		auto const tail = (*maybeDoubleColon).tail;

		// At most one "::" compression is valid in IPv6.
		if (textparse::splitFirst(tail, "::").isSome()) {
			return false;
		}
		// Reject triple colons like ":::1" or "1:::".
		if ((!head.empty() && head[head.size() - 1] == ':') || (!tail.empty() && tail[0] == ':')) {
			return false;
		}

		if (!parseIPv6Segment(head, headGroups, headCount, 7, false)) {
			return false;
		}
		if (!parseIPv6Segment(tail, tailGroups, tailCount, 7, true)) {
			return false;
		}
		if (headCount + tailCount >= 8) {
			return false;
		}

		uint16 combined[8]{};
		for (size_t i = 0; i < headCount; ++i) {
			combined[i] = headGroups[i];
		}
		auto const zeroCount = 8 - headCount - tailCount;
		for (size_t i = 0; i < tailCount; ++i) {
			combined[headCount + zeroCount + i] = tailGroups[i];
		}

		for (size_t i = 0; i < 8; ++i) {
			out[2 * i]     = static_cast<byte>((combined[i] >> 8U) & 0xFFU);
			out[2 * i + 1] = static_cast<byte>(combined[i] & 0xFFU);
		}

		return true;
	}

	if (!parseIPv6Segment(text, headGroups, headCount, 8, true) || headCount != 8) {
		return false;
	}

	for (size_t i = 0; i < 8; ++i) {
		out[2 * i]     = static_cast<byte>((headGroups[i] >> 8U) & 0xFFU);
		out[2 * i + 1] = static_cast<byte>(headGroups[i] & 0xFFU);
	}

	return true;
}

}  // anonymous namespace


std::size_t
hashAddress(Address const& address) noexcept {
	// 64-bit / 32-bit FNV-1a over family, port and active address bytes.
	constexpr std::size_t FnvOffset = (sizeof(std::size_t) >= 8) ? static_cast<std::size_t>(14695981039346656037ULL)
																 : static_cast<std::size_t>(2166136261UL);
	constexpr std::size_t FnvPrime  = (sizeof(std::size_t) >= 8) ? static_cast<std::size_t>(1099511628211ULL)
																 : static_cast<std::size_t>(16777619UL);

	auto hash = FnvOffset;
	auto mix  = [&hash](byte value) noexcept {
		hash ^= static_cast<std::size_t>(value);
		hash *= FnvPrime;
	};

	mix(static_cast<byte>(address.family));
	mix(static_cast<byte>((address.port >> 8U) & 0xFFU));
	mix(static_cast<byte>(address.port & 0xFFU));

	auto const count = address.byteCount();
	for (size_t i = 0; i < count; ++i) {
		mix(address.bytes[i]);
	}

	return hash;
}


Result<Address, Error>
tryParseAddress(StringView src) noexcept {
	auto const input = src.trim();
	if (input.empty()) {
		return makeError(TribeError::InvalidAddress, "tryParseAddress");
	}

	if (input.startsWith('[')) {
		auto const maybeSplit = textparse::splitFirst(input.substring(1), "]:");
		if (!maybeSplit) {
			return makeError(TribeError::InvalidAddress, "tryParseAddress:ipv6");
		}

		auto maybePort = parsePort((*maybeSplit).tail);
		if (!maybePort) {
			return maybePort.moveError();
		}

		byte octets[Address::IPv6Length]{};
		if (!parseIPv6Bytes((*maybeSplit).head, octets)) {
			return makeError(TribeError::InvalidAddress, "tryParseAddress:ipv6");
		}

		return Ok(makeIPv6Address(octets, *maybePort));
	}

	auto const maybeSplit = textparse::splitFirst(input, ":");
	if (!maybeSplit) {
		return makeError(TribeError::InvalidAddress, "tryParseAddress:ipv4");
	}

	auto maybePort = parsePort((*maybeSplit).tail);
	if (!maybePort) {
		return maybePort.moveError();
	}

	byte octets[Address::IPv4Length]{};
	if (!parseIPv4Octets((*maybeSplit).head, octets)) {
		return makeError(TribeError::InvalidAddress, "tryParseAddress:ipv4");
	}

	return Ok(makeIPv4Address(octets[0], octets[1], octets[2], octets[3], *maybePort));
}

}  // End of namespace tribe
