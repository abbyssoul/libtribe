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
	static constexpr Solace::uint8 ProtocolVersion = 2;

	/// Safe UDP datagram payload budget (IPv6 minimum MTU without fragmentation).
	static constexpr size_type MaxMessageSize = 1200;

	/// Maximum number of piggybacked gossip state rumors per datagram.
	static constexpr std::size_t MaxGossipPerPacket = 8;

	/// Maximum number of Cyclon-style partial-view peer samples per datagram.
	static constexpr std::size_t MaxSamplesPerPacket = 4;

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
		RelayedAck   = 11,
		Broadcast    = 250,
	};

	/// Fixed-size header of each message. Its flags are 0, and are not kept here.
	struct MessageHeader {
		Solace::uint8  version{ProtocolVersion};
		MessageType    type{MessageType::Ping};
		Solace::uint8  key{0};       ///< Number of the secret that signed the message. 0: not signed.
		GroupID        clusterId{};
		NodeID         from{};       ///< The sender.
		NodeID         to{};         ///< The receiver. 0 if the sender does not know its id.
		Solace::uint64 stamp{0};     ///< When it was sent: microseconds since 1970, or 0 if the sender does not tell.

		constexpr bool operator== (MessageHeader const&) const noexcept = default;
	};

	/// Size in bytes of the wire message header.
	[[nodiscard]]
	static constexpr size_type headerSize() noexcept {
		return 48;  // version, type, key, flags: 1 each. clusterId: 4. from, to: 16 each. stamp: 8.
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
	NodeID     from{};     ///< Who reports it (used by Lifeguard Dogpile). Only sent for Suspect and Dead.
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

/// True if a datagram tells who reports a rumor of this kind. Nobody needs it for the others.
[[nodiscard]]
constexpr bool
isReporterSent(GossipKind kind) noexcept {
	return kind == GossipKind::Suspect || kind == GossipKind::Dead;
}

/// Fixed inline list of piggybacked gossip items carried by a single datagram.
using GossipList = Solace::InplaceVector<GossipItem, Gossip::MaxGossipPerPacket>;

/// Fixed inline list of peer samples carried by a single datagram.
using SampleList = Solace::InplaceVector<PeerSample, Gossip::MaxSamplesPerPacket>;


/// Why a request to join was not accepted.
enum class JoinRefusal : Solace::uint8 {
	Unauthorized = 1,  ///< The request did not prove that the sender belongs to the cluster.
	Overloaded   = 2,  ///< No room for another peer.
	Forbidden    = 3,  ///< This node does not accept anybody.
	ClockSkew    = 4,  ///< The generation of the sender lies in the future. One of the two clocks is wrong.
};

/// Request to connect to a recipient and join its active partial view.
struct ConnectRequest {
	NodeInfo       nodeInfo{};
	NodeID         to{};
	Solace::uint64 token{0};     ///< Repeated by the answer.
	Address        address{};    ///< Where others reach the sender, if it knows.
	Address        toAddress{};  ///< Where the request was sent to.
};

/// Response acknowledging a node joining the sender's partial view, with load metrics and peer samples.
struct ConnectResponseAck {
	Solace::uint64     token{0};
	NodeInfo           self{};          ///< Identity of the peer that accepted the join.
	NodeID             to{};
	Solace::uint32     peerCount{0};    ///< Sender's current active peer count (for redirect load hints).
	Solace::uint32     capacity{0};     ///< Sender's configured maxPeers capacity.
	SampleList         sample{};        ///< Random sample of fellow cluster peers for passive seed discovery.
};

/// Response when a peer cannot accept the requester directly but redirects it to another peer.
struct ConnectResponseRedirect {
	NodeID         from{};
	NodeID         to{};
	Solace::uint64 token{0};
	Address        altAddress{};
	JoinRefusal    reason{JoinRefusal::Overloaded};
};

/// Response when a peer rejects a join request without redirection.
struct ConnectResponseRejected {
	NodeID         from{};
	NodeID         to{};
	Solace::uint64 token{0};
	JoinRefusal    reason{JoinRefusal::Overloaded};
	Solace::uint32 retryAfterMs{0};  ///< When to ask again. 0: the sender does not say.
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
	NodeID         to{};             ///< The helper that is asked.
	NodeID         targetId{};
	Address        targetAddress{};
	GossipList     gossip{};
};

/// Positive liveness acknowledgement for a probe, from the node that was probed.
struct AckMessage {
	Solace::uint32 seqNo{0};
	NodeInfo       responder{};
	NodeID         to{};
	GossipList     gossip{};
	SampleList     sample{};
};

/// A helper tells that the node it was asked to probe has answered.
struct RelayedAckMessage {
	Solace::uint32 seqNo{0};
	NodeID         from{};       ///< The helper.
	NodeID         to{};
	NodeInfo       responder{};  ///< The node that was probed.
	GossipList     gossip{};
};

/// Lifeguard negative acknowledgement from an indirect probe helper whose probe to @c targetId timed out.
struct NackMessage {
	Solace::uint32 seqNo{0};
	NodeID         from{};       ///< The helper.
	NodeID         to{};
	NodeID         targetId{};
};

/// Voluntary leave notification informing peers that this node is departing the group.
struct LeaveMessage {
	NodeInfo nodeInfo{};
	NodeID   to{};
};

/// Tells a peer that the sender no longer tracks it, because it made room for @c altAddress.
/// The sender is alive and stays in the cluster: this is neither a Leave nor a rumor.
struct DisconnectMessage {
	NodeInfo nodeInfo{};    ///< Identity of the sender.
	NodeID   to{};
	Address  altAddress{};  ///< The node that took the place, offered as a replacement.
};

/// Variant holding any supported gossip protocol message.
using Message = std::variant<ConnectRequest,
							 ConnectResponseAck,
							 ConnectResponseRedirect,
							 ConnectResponseRejected,
							 PingMessage,
							 PingRequestMessage,
							 AckMessage,
							 RelayedAckMessage,
							 NackMessage,
							 LeaveMessage,
							 DisconnectMessage,
							 BroadcastMessage>;

/**
 * What is known about the sender of a message, before the message itself is looked at.
 *
 * Seal finds this out. A driver with other protection, such as DTLS, tells it itself.
 */
enum class SenderTrust : Solace::uint8 {
	Untrusted     = 0,  ///< Sender has not cryptographically proved cluster membership.
	ClusterMember = 1,  ///< Sender belongs to this cluster, and has sent the message just now.
	WrongTime     = 2,  ///< Sender belongs to this cluster, but the message is old, or one of the two clocks is wrong.
};

/// Decoded datagram: the header and the message. The ids of the header are those in the message.
struct Envelope {
	Gossip::MessageHeader header{};
	Message               message{};
};

}  // End of namespace tribe
#endif  // TRIBE_PROTOCOL_GOSSIP_HPP
