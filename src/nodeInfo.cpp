/*
*  Copyright 2027 Ivan Ryabov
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
 * libtribe: Node identity
 *	@file		src/nodeInfo.cpp
 *	@brief		Reading of node ids
 ******************************************************************************/
#include "tribe/nodeInfo.hpp"

#include "tribe/errorDomain.hpp"


using namespace Solace;


namespace tribe {

Result<NodeID, Error>
tryParseNodeID(StringView value) noexcept {
	constexpr StringView::size_type MaxDigits = 2U * sizeof(NodeID);
	if (value.empty() || value.size() > MaxDigits) {
		return makeError(TribeError::InvalidNodeID, "tryParseNodeID");
	}

	NodeID id{};
	for (auto const c : value) {
		uint8 digit = 0;
		if (c >= '0' && c <= '9') {
			digit = static_cast<uint8>(c - '0');
		} else if (c >= 'a' && c <= 'f') {
			digit = static_cast<uint8>(c - 'a' + 10);
		} else if (c >= 'A' && c <= 'F') {
			digit = static_cast<uint8>(c - 'A' + 10);
		} else {
			return makeError(TribeError::InvalidNodeID, "tryParseNodeID");
		}
		id.high = (id.high << 4U) | (id.low >> 60U);
		id.low  = (id.low << 4U) | digit;
	}
	if (id == NodeID{}) {
		return makeError(TribeError::InvalidNodeID, "tryParseNodeID");
	}

	return Ok(id);
}

}  // End of namespace tribe
