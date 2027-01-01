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


using namespace Solace;


namespace tribe {

Result<uint8, Error>
Decoder::readUInt8() noexcept {
	uint8 value = 0;
	if (auto const res = _src.readLE(value); !res) {
		return makeError(TribeError::TruncatedMessage, "Decoder::readUInt8");
	}

	return Ok(value);
}


Result<uint16, Error>
Decoder::readUInt16() noexcept {
	uint16 value = 0;
	if (auto const res = _src.readLE(value); !res) {
		return makeError(TribeError::TruncatedMessage, "Decoder::readUInt16");
	}

	return Ok(value);
}


Result<uint32, Error>
Decoder::readUInt32() noexcept {
	uint32 value = 0;
	if (auto const res = _src.readLE(value); !res) {
		return makeError(TribeError::TruncatedMessage, "Decoder::readUInt32");
	}

	return Ok(value);
}


Result<uint64, Error>
Decoder::readUInt64() noexcept {
	uint64 value = 0;
	if (auto const res = _src.readLE(value); !res) {
		return makeError(TribeError::TruncatedMessage, "Decoder::readUInt64");
	}

	return Ok(value);
}


Result<NodeID, Error>
Decoder::readNodeID() noexcept {
	auto maybeLow = readUInt64();
	if (!maybeLow) {
		return maybeLow.moveError();
	}

	auto maybeHigh = readUInt64();
	if (!maybeHigh) {
		return maybeHigh.moveError();
	}

	return Ok(NodeID{.low = *maybeLow, .high = *maybeHigh});
}


Result<NodeInfo, Error>
Decoder::readNodeInfo() noexcept {
	auto maybeId = readNodeID();
	if (!maybeId) {
		return maybeId.moveError();
	}

	auto maybeGen = readUInt64();
	if (!maybeGen) {
		return maybeGen.moveError();
	}

	return Ok(NodeInfo{.id = *maybeId, .gen = *maybeGen});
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
	auto maybeFamily = readUInt8();
	if (!maybeFamily) {
		return maybeFamily.moveError();
	}

	auto const family = static_cast<AddressFamily>(*maybeFamily);
	switch (family) {
	case AddressFamily::IPv4: {
		auto maybePort = readUInt16();
		if (!maybePort) {
			return maybePort.moveError();
		}

		Address addr{.family = AddressFamily::IPv4, .port = *maybePort};
		if (auto const res = _src.read(wrapMemory(addr.bytes, Address::IPv4Length)); !res) {
			return makeError(TribeError::TruncatedMessage, "Decoder::readAddress");
		}

		return Ok(addr);
	}
	case AddressFamily::IPv6: {
		auto maybePort = readUInt16();
		if (!maybePort) {
			return maybePort.moveError();
		}

		Address addr{.family = AddressFamily::IPv6, .port = *maybePort};
		if (auto const res = _src.read(wrapMemory(addr.bytes, Address::IPv6Length)); !res) {
			return makeError(TribeError::TruncatedMessage, "Decoder::readAddress");
		}

		return Ok(addr);
	}
	case AddressFamily::Unspecified:
		return Ok(Address{});
	}

	return makeError(TribeError::InvalidAddress, "Decoder::readAddress");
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

	auto maybeNode = readNodeInfo();
	if (!maybeNode) {
		return maybeNode.moveError();
	}

	NodeID from{};
	if (isReporterSent(kind)) {
		auto maybeFrom = readNodeID();
		if (!maybeFrom) {
			return maybeFrom.moveError();
		}
		from = *maybeFrom;
	}

	auto maybeAddr = readOptionalAddress();
	if (!maybeAddr) {
		return maybeAddr.moveError();
	}

	return Ok(GossipItem{
			.kind    = kind,
			.node    = *maybeNode,
			.from    = from,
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
