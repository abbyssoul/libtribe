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
 * libtribe: Wire Decoder
 *	@file		src/protocol/decoder.cpp
 *	@brief		Safe binary deserialization helpers
 ******************************************************************************/
#include "decoder.hpp"

#include "tribe/errorDomain.hpp"

#include <solace/utils.hpp>

#include <algorithm>
#include <cstddef>


using namespace Solace;


namespace tribe {

namespace /* anonymous */ {

/// The compiler makes one load of this.
template <typename T>
T
loadLE(byte const* bytes) noexcept {
	T value = 0;
	for (std::size_t i = 0; i < sizeof(T); ++i) {
		value = static_cast<T>(value | static_cast<T>(static_cast<T>(bytes[i]) << (8U * i)));
	}

	return value;
}

NodeID
loadNodeID(byte const* bytes) noexcept {
	return {.low = loadLE<uint64>(bytes), .high = loadLE<uint64>(bytes + sizeof(uint64))};
}

constexpr ByteReader::size_type NodeIDSize   = 2U * sizeof(uint64);
constexpr ByteReader::size_type NodeInfoSize = NodeIDSize + sizeof(uint64);

NodeInfo
loadNodeInfo(byte const* bytes) noexcept {
	return {.id = loadNodeID(bytes), .gen = loadLE<uint64>(bytes + NodeIDSize)};
}

}  // anonymous namespace


byte const*
Decoder::take(ByteReader::size_type size) noexcept {
	auto const rest = _src.viewRemaining();
	if (rest.size() < size || !_src.advance(size)) {
		return nullptr;
	}

	return static_cast<byte const*>(rest.dataAddress());
}


Result<uint8, Error>
Decoder::readUInt8() noexcept {
	auto const* bytes = take(sizeof(uint8));
	if (!bytes) {
		return makeError(TribeError::TruncatedMessage, "Decoder::readUInt8");
	}

	return Ok(loadLE<uint8>(bytes));
}


Result<uint16, Error>
Decoder::readUInt16() noexcept {
	auto const* bytes = take(sizeof(uint16));
	if (!bytes) {
		return makeError(TribeError::TruncatedMessage, "Decoder::readUInt16");
	}

	return Ok(loadLE<uint16>(bytes));
}


Result<uint32, Error>
Decoder::readUInt32() noexcept {
	auto const* bytes = take(sizeof(uint32));
	if (!bytes) {
		return makeError(TribeError::TruncatedMessage, "Decoder::readUInt32");
	}

	return Ok(loadLE<uint32>(bytes));
}


Result<uint64, Error>
Decoder::readUInt64() noexcept {
	auto const* bytes = take(sizeof(uint64));
	if (!bytes) {
		return makeError(TribeError::TruncatedMessage, "Decoder::readUInt64");
	}

	return Ok(loadLE<uint64>(bytes));
}


Result<NodeID, Error>
Decoder::readNodeID() noexcept {
	auto const* bytes = take(NodeIDSize);
	if (!bytes) {
		return makeError(TribeError::TruncatedMessage, "Decoder::readNodeID");
	}

	return Ok(loadNodeID(bytes));
}


Result<NodeInfo, Error>
Decoder::readNodeInfo() noexcept {
	auto const* bytes = take(NodeInfoSize);
	if (!bytes) {
		return makeError(TribeError::TruncatedMessage, "Decoder::readNodeInfo");
	}

	return Ok(loadNodeInfo(bytes));
}


Result<Address, Error>
Decoder::readAddress() noexcept {
	auto maybeAddress = readOptionalAddress();
	if (maybeAddress && (*maybeAddress).empty()) {
		return makeError(TribeError::InvalidAddress, "Decoder::readAddress");
	}

	return maybeAddress;
}


Result<Address, Error>
Decoder::readOptionalAddress() noexcept {
	auto const* family = take(sizeof(uint8));
	if (!family) {
		return makeError(TribeError::TruncatedMessage, "Decoder::readAddress");
	}

	Address address{.family = static_cast<AddressFamily>(*family)};
	switch (address.family) {
	case AddressFamily::IPv4:
	case AddressFamily::IPv6:
		break;
	case AddressFamily::Unspecified:
		return Ok(Address{});
	default:
		return makeError(TribeError::InvalidAddress, "Decoder::readAddress");
	}

	auto const  length = (address.family == AddressFamily::IPv4) ? Address::IPv4Length : Address::IPv6Length;
	auto const* bytes  = take(sizeof(uint16) + length);
	if (!bytes) {
		return makeError(TribeError::TruncatedMessage, "Decoder::readAddress");
	}
	address.port = loadLE<uint16>(bytes);
	std::copy_n(bytes + sizeof(uint16), length, address.bytes);

	return Ok(address);
}


Result<GossipItem, Error>
Decoder::readGossipItem() noexcept {
	auto maybeKind = readUInt8();
	if (!maybeKind) {
		return maybeKind.moveError();
	}

	auto const kind = static_cast<GossipKind>(*maybeKind);
	switch (kind) {
	case GossipKind::Alive:
	case GossipKind::Suspect:
	case GossipKind::Dead:
	case GossipKind::Left:
		break;
	default:
		return makeError(TribeError::InvalidMessage, "Decoder::readGossipItem");
	}

	bool const  hasReporter = isReporterSent(kind);
	auto const* bytes       = take(NodeInfoSize + (hasReporter ? NodeIDSize : 0U));
	if (!bytes) {
		return makeError(TribeError::TruncatedMessage, "Decoder::readGossipItem");
	}

	auto maybeAddr = readOptionalAddress();
	if (!maybeAddr) {
		return maybeAddr.moveError();
	}

	return Ok(GossipItem{
			.kind    = kind,
			.node    = loadNodeInfo(bytes),
			.from    = hasReporter ? loadNodeID(bytes + NodeInfoSize) : NodeID{},
			.address = *maybeAddr,
	});
}


Result<GossipList, Error>
Decoder::readGossipList() noexcept {
	auto maybeCount = readUInt8();
	if (!maybeCount) {
		return maybeCount.moveError();
	}

	auto const count = *maybeCount;
	if (count > Gossip::MaxGossipPerPacket) {
		return makeError(TribeError::InvalidMessage, "Decoder::readGossipList");
	}

	GossipList list{};
	for (uint8 i = 0; i < count; ++i) {
		auto maybeItem = readGossipItem();
		if (!maybeItem) {
			return maybeItem.moveError();
		}
		if (auto res = list.push_back(*maybeItem); !res) {
			return makeError(TribeError::CapacityExceeded, "Decoder::readGossipList");
		}
	}

	return Ok(mv(list));
}


Result<PeerSample, Error>
Decoder::readPeerSample() noexcept {
	auto maybeNode = readNodeInfo();
	if (!maybeNode) {
		return maybeNode.moveError();
	}

	auto maybeAge = readUInt16();
	if (!maybeAge) {
		return maybeAge.moveError();
	}

	auto maybeAddr = readAddress();
	if (!maybeAddr) {
		return maybeAddr.moveError();
	}

	return Ok(PeerSample{
			.node    = *maybeNode,
			.address = *maybeAddr,
			.age     = *maybeAge,
	});
}


Result<SampleList, Error>
Decoder::readSampleList() noexcept {
	auto maybeCount = readUInt8();
	if (!maybeCount) {
		return maybeCount.moveError();
	}

	auto const count = *maybeCount;
	if (count > Gossip::MaxSamplesPerPacket) {
		return makeError(TribeError::InvalidMessage, "Decoder::readSampleList");
	}

	SampleList list{};
	for (uint8 i = 0; i < count; ++i) {
		auto maybeSample = readPeerSample();
		if (!maybeSample) {
			return maybeSample.moveError();
		}
		if (auto res = list.push_back(*maybeSample); !res) {
			return makeError(TribeError::CapacityExceeded, "Decoder::readSampleList");
		}
	}

	return Ok(mv(list));
}

}  // End of namespace tribe
