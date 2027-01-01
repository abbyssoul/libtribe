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
 * libtribe: Error Domain
 *	@file		src/errorDomain.cpp
 *	@brief		Registration and formatting for tribe::ErrorCategory
 ******************************************************************************/
#include "tribe/errorDomain.hpp"

#include <solace/errorDomain.hpp>
#include <solace/string.hpp>


using namespace Solace;


namespace tribe {

namespace /* anonymous */ {

constexpr StringView
errorDescription(int code) noexcept {
	switch (static_cast<TribeError>(code)) {
	case TribeError::InvalidMessage:     return "Invalid gossip message";
	case TribeError::TruncatedMessage:   return "Truncated gossip message";
	case TribeError::InvalidAddress:     return "Invalid network address";
	case TribeError::BufferOverflow:     return "Output buffer overflow";
	case TribeError::CapacityExceeded:   return "Fixed table capacity exceeded";
	case TribeError::UnsupportedVersion: return "Unsupported wire protocol version";
	case TribeError::ClusterMismatch:    return "Cluster identifier mismatch";
	case TribeError::NotSigned:          return "Datagram is not signed";
	case TribeError::UnknownKey:         return "No secret with this number";
	case TribeError::WrongSignature:     return "Wrong signature";
	case TribeError::InvalidKey:         return "Secret can not be used or removed";
	case TribeError::InvalidSettings:    return "Settings do not fit together";
	case TribeError::InvalidNodeID:      return "Invalid node id";
	case TribeError::Unauthorized:       return "Unauthorized join request";
	case TribeError::Forbidden:          return "Joining is forbidden";
	case TribeError::Overloaded:         return "Node peer capacity is full";
	}

	return "Unknown tribe error";
}

struct TribeErrorDomain final : ErrorDomain {
	StringView name() const noexcept override { return "tribe"; }

	String message(int code) const noexcept override {
		auto maybeStr = makeString(errorDescription(code));
		if (maybeStr) {
			return maybeStr.moveResult();
		}

		return {};
	}
};

TribeErrorDomain tribeErrorDomain;
auto const       tribeErrorDomainId = registerErrorDomain(ErrorCategory, tribeErrorDomain);

}  // anonymous namespace


Error
makeError(TribeError code, StringView tag) noexcept {
	SOLACE_UNUSED(tribeErrorDomainId);

	return Error{ErrorCategory, static_cast<int>(code), tag};
}

}  // End of namespace tribe
