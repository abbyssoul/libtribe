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

#include <limits>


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
Encoder::write(StringView data) noexcept {
	auto const len = narrow_cast<Gossip::size_type>(data.size());
	if (auto res = write(len); !res) {
		return res;
	}

	if (!data.empty()) {
		if (auto res = _dest.write(data.view()); !res) {
			return makeError(TribeError::BufferOverflow, "Encoder::write(StringView)");
		}
	}

	return Ok();
}


Result<void, Error>
Encoder::write(MemoryView data) noexcept {
	if (data.size() > std::numeric_limits<Gossip::size_type>::max()) {
		return makeError(TribeError::BufferOverflow, "Encoder::write(MemoryView)");
	}

	auto const len = narrow_cast<Gossip::size_type>(data.size());
	if (auto res = write(len); !res) {
		return res;
	}

	if (!data.empty()) {
		if (auto res = _dest.write(data); !res) {
			return makeError(TribeError::BufferOverflow, "Encoder::write(MemoryView)");
		}
	}

	return Ok();
}


Result<void, Error>
Encoder::write(NodeID id) noexcept {
	return write(id.value);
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
Encoder::write(Error error) noexcept {
	if (auto res = write(static_cast<uint64>(error.domain())); !res) {
		return res;
	}
	if (auto res = write(static_cast<uint64>(static_cast<int64>(error.value()))); !res) {
		return res;
	}

	return write(error.tag());
}

}  // End of namespace tribe
