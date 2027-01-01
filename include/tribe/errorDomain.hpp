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
 *	@file		tribe/errorDomain.hpp
 *	@brief		Tribe error category and error codes
 ******************************************************************************/
#pragma once
#ifndef TRIBE_ERRORDOMAIN_HPP
#define TRIBE_ERRORDOMAIN_HPP

#include <solace/atom.hpp>
#include <solace/error.hpp>
#include <solace/stringView.hpp>


namespace tribe {

/// Error category identifying errors originating from libtribe.
inline constexpr Solace::AtomValue ErrorCategory = Solace::atom("tribe");

/// Error codes for protocol codec, addressing, capacity and join rejections.
enum class TribeError : int {
	InvalidMessage     = 1,    ///< Malformed message header or unknown message type.
	TruncatedMessage   = 2,    ///< Input buffer ended before a complete message could be decoded.
	InvalidAddress     = 3,    ///< Invalid network address representation or unsupported family.
	BufferOverflow     = 4,    ///< Output buffer lacks capacity to encode the message.
	CapacityExceeded   = 5,    ///< Fixed-capacity table or effect queue is full.
	UnsupportedVersion = 6,    ///< Wire protocol version is not supported by this parser.
	ClusterMismatch    = 7,    ///< Datagram carries a different cluster / group identifier.
	NotSigned          = 8,    ///< Datagram has no signature, but the cluster has a secret.
	UnknownKey         = 9,    ///< There is no secret with this number.
	WrongSignature     = 10,   ///< Datagram was changed, or signed with another secret.
	InvalidKey         = 11,   ///< Number or secret can not be used, or the secret is still needed.
	InvalidSettings    = 12,   ///< Settings that do not fit together.
	InvalidNodeID      = 13,   ///< Not an id of a node, which has 1 to 32 hexadecimal digits and is not 0.
	Unauthorized       = 401,  ///< Join request failed authentication.
	Forbidden          = 403,  ///< Node is configured not to accept new peers.
	Overloaded         = 529,  ///< Node is at peer capacity and cannot accept another peer.
};

/**
 * Construct an error in the libtribe error domain.
 * @param code Tribe error code.
 * @param tag Short identifier naming the operation that failed.
 * @return Error value carrying tribe::ErrorCategory.
 */
[[nodiscard]]
Solace::Error makeError(TribeError code, Solace::StringView tag) noexcept;

}  // End of namespace tribe
#endif  // TRIBE_ERRORDOMAIN_HPP
