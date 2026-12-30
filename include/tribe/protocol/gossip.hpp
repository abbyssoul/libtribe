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
 *	@brief		Versioned SWIM + Lifeguard + partial-view wire message types
 ******************************************************************************/
#pragma once
#ifndef TRIBE_PROTOCOL_GOSSIP_HPP
#define TRIBE_PROTOCOL_GOSSIP_HPP

#include "tribe/errorDomain.hpp"
#include "tribe/networkAddress.hpp"
#include "tribe/nodeInfo.hpp"
#include "tribe/protocol/broadcast.hpp"

#include <solace/error.hpp>
#include <solace/inplaceVector.hpp>
#include <solace/memoryView.hpp>
#include <solace/types.hpp>

#include <cstddef>  // std::size_t
#include <variant>


namespace tribe {

using Error = Solace::Error;

/**
 * Gossip wire protocol constants and header metadata.
 */
struct Gossip {
	/// Wire length fields use fixed-width unsigned 16-bit integers.
	using size_type = Solace::uint16;

	/// Current binary wire protocol version.
	static constexpr Solace::uint8 ProtocolVersion = 1;

	/// Safe UDP datagram payload budget (IPv6 minimum MTU without fragmentation).
	static constexpr size_type MaxMessageSize = 1200;

	/// Maximum number of piggybacked gossip state rumors per datagram.
	static constexpr std::size_t MaxGossipPerPacket = 8;

	/// Maximum number of Cyclon-style partial-view peer samples per datagram.
	static constexpr std::size_t MaxSamplesPerPacket = 4;

	/// Longest token of a ConnectRequest. The answer repeats it, and has to fit into a datagram with its samples.
	static constexpr std::size_t MaxTokenSize = 256;

	/// Wire message type codes.
	enum class MessageType : Solace::byte {
		JoinReq      = 1,
		JoinAck      = 2,
		JoinRedirect = 3,
		JoinNak      = 4,
		Ping         = 5,
		PingReq      = 6,
		Ack          = 7,
		Nack         = 8,
		Leave        = 9,
		Disconnect   = 10,
		Broadcast    = 250,
	};

	/// Mandatory fixed-size message header: version (1B) + type (1B) + clusterId (4B).
	struct MessageHeader {
		Solace::uint8 version{ProtocolVersion};
		MessageType   type{MessageType::Ping};
		GroupID       clusterId{};

		constexpr bool operator== (MessageHeader const&) const noexcept = default;
	};

	/// Size in bytes of the wire message header.
	[[nodiscard]]
	static constexpr size_type headerSize() noexcept {
		return sizeof(Solace::uint8) + sizeof(MessageType) + sizeof(Solace::uint32);
	}

	Gossip() = delete;
	Gossip(Gossip const&) = delete;
	Gossip& operator= (Gossip const&) = delete;
};


/// Kind of piggybacked SWIM membership rumor.
enum class GossipKind : Solace::uint8 {
	Alive   = 1,
	Suspect = 2,
	Dead    = 3,
	Left    = 4,
};

/// Piggybacked SWIM membership state update disseminated infection-style.
struct GossipItem {
	GossipKind kind{GossipKind::Alive};
	NodeInfo   node{};     ///< Subject node identity and incarnation.
	NodeID     from{};     ///< Reporting/accusing node identifier (used by Lifeguard Dogpile).
	Address    address{};  ///< Endpoint of the subject (populated for Alive; optional otherwise).

	constexpr bool operator== (GossipItem const&) const noexcept = default;
};

/// Partial-view peer sample entry exchanged for Cyclon-style overlay mixing and self-healing.
struct PeerSample {
	NodeInfo       node{};
	Address        address{};
	Solace::uint16 age{0};  ///< Sample age in rounds; fresher entries are preferred when evicting passive seeds.

	constexpr bool operator== (PeerSample const&) const noexcept = default;
};

/// Fixed inline list of piggybacked gossip items carried by a single datagram.
using GossipList = Solace::InplaceVector<GossipItem, Gossip::MaxGossipPerPacket>;

/// Fixed inline list of peer samples carried by a single datagram.
using SampleList = Solace::InplaceVector<PeerSample, Gossip::MaxSamplesPerPacket>;


/// Request to connect to a recipient and join its active partial view.
struct ConnectRequest {
	NodeInfo           nodeInfo{};
	Solace::MemoryView token{};
	Solace::MemoryView auth{};
};

/// Response acknowledging a node joining the sender's partial view, with load metrics and peer samples.
struct ConnectResponseAck {
	Solace::MemoryView token{};
	NodeInfo           self{};          ///< Identity of the peer that accepted the join.
	Solace::uint32     peerCount{0};    ///< Sender's current active peer count (for redirect load hints).
	Solace::uint32     capacity{0};     ///< Sender's configured maxPeers capacity.
	SampleList         sample{};        ///< Random sample of fellow cluster peers for passive seed discovery.
};

/// Response when a peer cannot accept the requester directly but redirects it to another peer.
struct ConnectResponseRedirect {
	Address altAddress{};
	Error   reason{ErrorCategory, 0};
};

/// Response when a peer rejects a join request without redirection.
struct ConnectResponseRejected {
	Error reason{ErrorCategory, 0};
};

/// Direct liveness probe carrying piggybacked gossip and optional peer samples.
struct PingMessage {
	Solace::uint32 seqNo{0};
	NodeInfo       origin{};
	NodeID         targetId{};
	GossipList     gossip{};
	SampleList     sample{};
};

/// Indirect probe request asking a healthy relay peer to probe @c targetId at @c targetAddress.
/// Carrying @c targetAddress enables indirect probing even in sparse partial-view overlays.
struct PingRequestMessage {
	Solace::uint32 seqNo{0};
	NodeInfo       origin{};
	NodeID         targetId{};
	Address        targetAddress{};
	GossipList     gossip{};
};

/// Positive liveness acknowledgement for a direct or indirect probe.
struct AckMessage {
	Solace::uint32 seqNo{0};
	NodeInfo       responder{};
	GossipList     gossip{};
	SampleList     sample{};
};

/// Lifeguard negative acknowledgement from an indirect probe helper whose probe to @c targetId timed out.
struct NackMessage {
	Solace::uint32 seqNo{0};
	NodeID         targetId{};
};

/// Voluntary leave notification informing peers that this node is departing the group.
struct LeaveMessage {
	NodeInfo           nodeInfo{};
	Solace::MemoryView token{};
};

/// Tells a peer that the sender no longer tracks it, because it made room for @c altAddress.
/// The sender is alive and stays in the cluster: this is neither a Leave nor a rumor.
struct DisconnectMessage {
	NodeInfo nodeInfo{};    ///< Identity of the sender.
	Address  altAddress{};  ///< The node that took the place, offered as a replacement.
};

/// Variant holding any supported gossip protocol message.
/// @note Views inside decoded messages borrow from the input ByteReader buffer and must not outlive it.
using Message = std::variant<ConnectRequest,
							 ConnectResponseAck,
							 ConnectResponseRedirect,
							 ConnectResponseRejected,
							 PingMessage,
							 PingRequestMessage,
							 AckMessage,
							 NackMessage,
							 LeaveMessage,
							 DisconnectMessage,
							 BroadcastMessage>;

/// Decoded datagram pairing the wire header's clusterId with the message payload.
struct Envelope {
	GroupID clusterId{};
	Message message{};
};

}  // End of namespace tribe
#endif  // TRIBE_PROTOCOL_GOSSIP_HPP
