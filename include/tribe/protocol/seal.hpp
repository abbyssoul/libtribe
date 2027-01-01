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
 * libtribe: Signed datagrams
 *	@file		tribe/protocol/seal.hpp
 *	@brief		Writes and signs datagrams, and only reads those that a member of the cluster has signed
 ******************************************************************************/
#pragma once
#ifndef TRIBE_PROTOCOL_SEAL_HPP
#define TRIBE_PROTOCOL_SEAL_HPP

#include "tribe/protocol/gossip.hpp"

#include <solace/hashing/hmac.hpp>
#include <solace/inplaceVector.hpp>
#include <solace/memoryView.hpp>
#include <solace/mutableMemoryView.hpp>
#include <solace/optional.hpp>
#include <solace/result.hpp>

#include <cstddef>  // std::size_t


namespace tribe {

/// A datagram that Seal has checked. Pass it to TribeEngine::onMessage().
struct Opened {
	Gossip::MessageHeader header{};
	Message               message{};
	SenderTrust           trust{SenderTrust::Untrusted};  ///< ClusterMember, or WrongTime.
};

/**
 * Turns messages into datagrams and back. With a secret, it signs them, and refuses what is not signed with one it knows.
 *
 * All members of a cluster have the same secret. So a signature tells that the sender is a member, but not which one.
 * Messages are not encrypted.
 *
 * It holds up to two secrets, each with a number that the datagram names. So a secret can be changed while the cluster runs:
 *  1. Give the new one to all nodes with addKey(). They go on to sign with the old one, and accept both.
 *  2. Let all nodes sign with the new one: signWith().
 *  3. Take the old one away: removeKey().
 * A driver that reads its secrets from a file can replace all of them in each of these steps: setKeys().
 *
 * It never allocates, and has no clock. Use one for each thread: copies have the same secrets.
 * @note The object can stand for the secrets: whoever reads its memory can sign.
 */
class Seal {
public:
	static constexpr std::size_t TagSize = 16;  ///< Bytes of a signature, at the end of a datagram.
	static constexpr std::size_t MaxKeys = 2;

	/// Datagrams that open() did not accept. The numbers only grow.
	struct Counters {
		Solace::uint64 notSigned{0};       ///< Somebody has no secret, but this node has one.
		Solace::uint64 unknownKey{0};      ///< Signed with a secret that this node does not have.
		Solace::uint64 wrongSignature{0};  ///< Changed on the way, or from somebody with another secret of the same number.
		Solace::uint64 wrongTime{0};       ///< Recorded and sent again, or one of the two clocks is wrong. Not refused.
		Solace::uint64 undecodable{0};     ///< Not a message, or one of another version or cluster.
	};

	/// @param maxClockSkewMs See MembershipSettings::maxClockSkewMs.
	explicit Seal(GroupID clusterId, Solace::uint32 maxClockSkewMs = 15000) noexcept
		: _clusterId{clusterId}
		, _maxClockSkewUs{Solace::uint64{maxClockSkewMs} * 1000U}
	{}

	/**
	 * Accept datagrams that are signed with @p secret. The first one is also used to sign.
	 * @param number From 1 to 255, and the same on all nodes.
	 * @param secret Any length, but not empty. Not needed after this call. Take 32 random bytes: a word can be guessed by
	 * 				 anybody who has recorded a datagram.
	 * @return An error if there is a secret with this number already, or no room for another one.
	 */
	[[nodiscard]] Solace::Result<void, Error> addKey(Solace::uint8 number, Solace::MemoryView secret) noexcept;

	/// A secret and its number.
	struct Secret {
		Solace::uint8      number{0};
		Solace::MemoryView bytes{};
	};

	/**
	 * Use these secrets from now on, in place of all others.
	 * @param signing Signs, and is accepted.
	 * @param accepted Is only accepted.
	 * @return An error if one of them can not be used, as for addKey(). Nothing has changed then.
	 */
	[[nodiscard]] Solace::Result<void, Error>
	setKeys(Secret const& signing, Solace::Optional<Secret> const& accepted = Solace::none) noexcept;

	/// Sign with the secret @p number from now on.
	[[nodiscard]] Solace::Result<void, Error> signWith(Solace::uint8 number) noexcept;

	/// Forget a secret. Not the one that is used to sign, as nobody would accept datagrams without a signature.
	[[nodiscard]] Solace::Result<void, Error> removeKey(Solace::uint8 number) noexcept;

	/// True if datagrams that are signed with secret @p number are accepted.
	[[nodiscard]] bool hasKey(Solace::uint8 number) const noexcept { return findKey(number) != nullptr; }

	/// Number of the secret that signs, or 0 if there is none.
	[[nodiscard]] Solace::uint8 signingKey() const noexcept { return _signingKey; }

	/**
	 * Write a message as a datagram, and sign it if there is a secret.
	 * @param wallTimeUs Microseconds since 1970. Each datagram gets a later time than the one before.
	 * @param dest Buffer for it. Gossip::MaxMessageSize bytes are always enough.
	 * @return The part of @p dest that has to be sent.
	 */
	[[nodiscard]] Solace::Result<Solace::MemoryView, Error>
	close(Message const& message, Solace::uint64 wallTimeUs, Solace::MutableMemoryView dest) noexcept;

	/**
	 * Check and read a datagram. Nothing but its header is looked at before the signature is found to be right.
	 * @param wallTimeUs Microseconds since 1970. A datagram that was sent at a time more than maxClockSkewMs away is marked as
	 * 				 @c SenderTrust::WrongTime. The engine believes nothing of it, but answers a newcomer whose clock is wrong.
	 * @return The message and its header, or why it is refused: @c TribeError::NotSigned, @c UnknownKey, @c WrongSignature,
	 * 		   or an error of MessageParser.
	 */
	[[nodiscard]] Solace::Result<Opened, Error> open(Solace::MemoryView datagram, Solace::uint64 wallTimeUs) noexcept;

	/// True if @p stamp is at most @p maxClockSkewUs away from @p wallTimeUs.
	[[nodiscard]] static constexpr bool
	isTimely(Solace::uint64 stamp, Solace::uint64 wallTimeUs, Solace::uint64 maxClockSkewUs) noexcept {
		return ((stamp > wallTimeUs) ? stamp - wallTimeUs : wallTimeUs - stamp) <= maxClockSkewUs;
	}

	[[nodiscard]] Counters const& counters() const noexcept { return _counters; }

private:
	struct Key {
		Solace::uint8               number;
		Solace::hashing::HmacSha256 signature;
	};

	[[nodiscard]] Key const* findKey(Solace::uint8 number) const noexcept;
	[[nodiscard]] Solace::uint64 nextStamp(Solace::uint64 wallTimeUs) noexcept;

	GroupID                                 _clusterId{};
	Solace::uint64                          _maxClockSkewUs{0};
	Solace::uint64                          _lastStamp{0};
	Solace::uint8                           _signingKey{0};
	Solace::InplaceVector<Key, MaxKeys>     _keys{};
	Counters                                _counters{};
};

}  // End of namespace tribe
#endif  // TRIBE_PROTOCOL_SEAL_HPP
