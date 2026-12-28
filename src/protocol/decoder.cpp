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
#include "tribe/protocol/gossip.hpp"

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


Result<StringView, Error>
Decoder::readStringView() noexcept {
	auto maybeLen = readUInt16();
	if (!maybeLen) {
		return maybeLen.moveError();
	}

	auto const dataSize = *maybeLen;
	if (dataSize > _src.remaining()) {
		return makeError(TribeError::TruncatedMessage, "Decoder::readStringView");
	}

	auto const bytes = _src.viewRemaining().slice(0, dataSize);
	if (auto const res = _src.advance(dataSize); !res) {
		return makeError(TribeError::TruncatedMessage, "Decoder::readStringView");
	}

	return Ok(StringView{reinterpret_cast<char const*>(bytes.dataAddress()), dataSize});
}


Result<MemoryView, Error>
Decoder::readMemoryView() noexcept {
	auto maybeLen = readUInt16();
	if (!maybeLen) {
		return maybeLen.moveError();
	}

	auto const dataSize = *maybeLen;
	if (dataSize > _src.remaining()) {
		return makeError(TribeError::TruncatedMessage, "Decoder::readMemoryView");
	}

	auto const data = _src.viewRemaining().slice(0, dataSize);
	if (auto const res = _src.advance(dataSize); !res) {
		return makeError(TribeError::TruncatedMessage, "Decoder::readMemoryView");
	}

	return Ok(data);
}


Result<NodeID, Error>
Decoder::readNodeID() noexcept {
	auto maybeId = readUInt32();
	if (!maybeId) {
		return maybeId.moveError();
	}

	return Ok(NodeID{*maybeId});
}


Result<NodeInfo, Error>
Decoder::readNodeInfo() noexcept {
	auto maybeId = readNodeID();
	if (!maybeId) {
		return maybeId.moveError();
	}

	auto maybeGen = readUInt32();
	if (!maybeGen) {
		return maybeGen.moveError();
	}

	return Ok(NodeInfo{*maybeId, *maybeGen});
}


Result<Address, Error>
Decoder::readAddress() noexcept {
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
		break;
	}

	return makeError(TribeError::InvalidAddress, "Decoder::readAddress");
}


Result<WireError, Error>
Decoder::readError() noexcept {
	auto maybeDomain = readUInt64();
	if (!maybeDomain) {
		return maybeDomain.moveError();
	}

	auto maybeCode = readUInt64();
	if (!maybeCode) {
		return maybeCode.moveError();
	}

	auto maybeTag = readStringView();
	if (!maybeTag) {
		return maybeTag.moveError();
	}

	return Ok(WireError{Error{static_cast<AtomValue>(*maybeDomain), static_cast<int>(*maybeCode), *maybeTag}});
}

}  // End of namespace tribe
