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
 * libtribe: Wire Encoder
 *	@file		src/protocol/encoder.cpp
 *	@brief		Safe fallible binary serialization helpers
 ******************************************************************************/
#include "encoder.hpp"

#include "tribe/errorDomain.hpp"

#include <solace/utils.hpp>

using namespace Solace;


namespace tribe {

Result<void, Error>
Encoder::write(uint8 value) noexcept {
	if (auto res = _dest.writeLE(value); !res) {
		return makeError(TribeError::BufferOverflow, "Encoder::write(uint8)");
	}

	return Ok();
}


Result<void, Error>
Encoder::write(uint16 value) noexcept {
	if (auto res = _dest.writeLE(value); !res) {
		return makeError(TribeError::BufferOverflow, "Encoder::write(uint16)");
	}

	return Ok();
}


Result<void, Error>
Encoder::write(uint32 value) noexcept {
	if (auto res = _dest.writeLE(value); !res) {
		return makeError(TribeError::BufferOverflow, "Encoder::write(uint32)");
	}

	return Ok();
}


Result<void, Error>
Encoder::write(uint64 value) noexcept {
	if (auto res = _dest.writeLE(value); !res) {
		return makeError(TribeError::BufferOverflow, "Encoder::write(uint64)");
	}

	return Ok();
}


Result<void, Error>
Encoder::write(NodeID id) noexcept {
	if (auto res = write(id.low); !res) {
		return res;
	}

	return write(id.high);
}


Result<void, Error>
Encoder::write(NodeInfo node) noexcept {
	if (auto res = write(node.id); !res) {
		return res;
	}

	return write(node.gen);
}


Result<void, Error>
Encoder::write(Address const& address) noexcept {
	switch (address.family) {
	case AddressFamily::IPv4:
	case AddressFamily::IPv6: {
		if (auto res = write(static_cast<uint8>(address.family)); !res) {
			return res;
		}
		if (auto res = write(address.port); !res) {
			return res;
		}
		if (auto res = _dest.write(address.addressBytes()); !res) {
			return makeError(TribeError::BufferOverflow, "Encoder::write(Address)");
		}

		return Ok();
	}
	case AddressFamily::Unspecified:
		break;
	}

	return makeError(TribeError::InvalidAddress, "Encoder::write(Address)");
}


Result<void, Error>
Encoder::writeOptional(Address const& address) noexcept {
	return address.empty() ? write(static_cast<uint8>(AddressFamily::Unspecified)) : write(address);
}


Result<void, Error>
Encoder::write(GossipItem const& item) noexcept {
	if (auto res = write(static_cast<uint8>(item.kind)); !res) {
		return res;
	}
	if (auto res = write(item.node); !res) {
		return res;
	}
	if (isReporterSent(item.kind)) {
		if (auto res = write(item.from); !res) {
			return res;
		}
	}

	return writeOptional(item.address);
}


Result<void, Error>
Encoder::write(GossipList const& list) noexcept {
	auto const count = narrow_cast<uint8>(list.size());
	if (auto res = write(count); !res) {
		return res;
	}

	for (auto const& item : list) {
		if (auto res = write(item); !res) {
			return res;
		}
	}

	return Ok();
}


Result<void, Error>
Encoder::write(PeerSample const& sample) noexcept {
	if (auto res = write(sample.node); !res) {
		return res;
	}
	if (auto res = write(sample.age); !res) {
		return res;
	}

	return write(sample.address);
}


Result<void, Error>
Encoder::write(SampleList const& list) noexcept {
	auto const count = narrow_cast<uint8>(list.size());
	if (auto res = write(count); !res) {
		return res;
	}

	for (auto const& sample : list) {
		if (auto res = write(sample); !res) {
			return res;
		}
	}

	return Ok();
}

}  // End of namespace tribe
