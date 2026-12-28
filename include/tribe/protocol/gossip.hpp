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
 * libtribe: Gossip Protocol Messages
 *	@file		tribe/protocol/gossip.hpp
 *	@brief		Wire message types and protocol framing constants
 ******************************************************************************/
#pragma once
#ifndef TRIBE_PROTOCOL_GOSSIP_HPP
#define TRIBE_PROTOCOL_GOSSIP_HPP

#include "tribe/errorDomain.hpp"
#include "tribe/networkAddress.hpp"
#include "tribe/nodeInfo.hpp"
#include "tribe/protocol/broadcast.hpp"

#include <solace/error.hpp>
#include <solace/memoryView.hpp>
#include <solace/types.hpp>

#include <variant>


namespace tribe {

using Error = Solace::Error;

/// Request to connect to a recipient and join its partial view.
struct ConnectRequest {
	NodeInfo		   nodeInfo{};
	Solace::MemoryView token{};
	Solace::MemoryView auth{};
};

/// Response acknowledging a node joining the sender's group.
struct ConnectResponseAck {
	Solace::MemoryView token{};
	NodeInfo		   self{};  ///< Identity of the peer that accepted the join.
};

/// Response when a peer cannot accept the requester directly but redirects it to another peer.
struct ConnectResponseRedirect {
	Address altAddress{};
	Error	reason{ErrorCategory, 0};
};

/// Response when a peer rejects a join request without redirection.
struct ConnectResponseRejected {
	Error reason{ErrorCategory, 0};
};

/// Voluntary leave notification informing peers that this node is departing the group.
struct LeaveMessage {
	NodeInfo		   nodeInfo{};
	Solace::MemoryView token{};
};

/// Liveness probe ("Are you there?"), direct when ttl == 0 or relayed when ttl > 0.
struct PingMessage {
	NodeID		  originId{};
	NodeID		  targetId{};
	Solace::uint8 ttl{0};
};

/// Liveness probe acknowledgement ("I am alive").
struct PongMessage {
	NodeID		  originId{};
	NodeInfo	  targetInfo{};
	Solace::uint8 ttl{0};
};

/// Variant holding any supported gossip protocol message.
/// @note Views inside decoded messages borrow from the input ByteReader buffer and must not outlive it.
using Message = std::variant<ConnectRequest,
							 ConnectResponseAck,
							 ConnectResponseRedirect,
							 ConnectResponseRejected,
							 LeaveMessage,
							 PingMessage,
							 PongMessage,
							 BroadcastMessage>;

/**
 * Gossip wire protocol constants and header metadata.
 */
struct Gossip {
	/// Wire length fields use fixed-width unsigned 16-bit integers.
	using size_type = Solace::uint16;

	/// Default maximum UDP datagram size for a single gossip message in bytes.
	static constexpr size_type MaxMessageSize = 1024;

	/// Wire message type codes.
	enum class MessageType : Solace::byte {
		JoinReq      = 63,
		JoinAck      = 64,
		JoinRedirect = 65,
		JoinNak      = 66,
		Leave        = 67,
		PingDirect   = 68,
		PongDirect   = 69,
		Broadcast    = 250,
	};

	/// Mandatory fixed-size message header.
	struct MessageHeader {
		MessageType type;
	};

	/// Size in bytes of the wire message header.
	[[nodiscard]]
	static constexpr size_type headerSize() noexcept {
		return sizeof(MessageHeader::type);
	}

	Gossip() = delete;
	Gossip(Gossip const&) = delete;
	Gossip& operator= (Gossip const&) = delete;
};

}  // End of namespace tribe
#endif  // TRIBE_PROTOCOL_GOSSIP_HPP
