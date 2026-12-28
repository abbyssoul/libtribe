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
 * libtribe: Partial-View Tribe Membership Model
 *	@file		tribe/tribeModel.hpp
 *	@brief		Fixed-capacity partial-view peer and seed tables
 ******************************************************************************/
#pragma once
#ifndef TRIBE_TRIBEMODEL_HPP
#define TRIBE_TRIBEMODEL_HPP

#include "tribe/errorDomain.hpp"
#include "tribe/networkAddress.hpp"
#include "tribe/nodeInfo.hpp"

#include <solace/arrayView.hpp>
#include <solace/memoryManager.hpp>
#include <solace/memoryView.hpp>
#include <solace/optional.hpp>
#include <solace/result.hpp>
#include <solace/types.hpp>
#include <solace/uuid.hpp>
#include <solace/vector.hpp>

#include <cstddef>  // std::size_t
#include <variant>


namespace tribe {

/// Fixed-size 16-byte token used to correlate join handshakes with a seed peer.
struct SeedToken {
	static constexpr std::size_t Size = 16;

	Solace::byte bytes[Size]{};

	[[nodiscard]] Solace::MemoryView view() const noexcept { return Solace::wrapMemory(bytes, Size); }

	constexpr bool operator== (SeedToken const&) const noexcept = default;
};

/// Construct a SeedToken from a Solace::UUID without allocating.
[[nodiscard]]
SeedToken makeSeedToken(Solace::UUID const& uuid) noexcept;


/**
 * Potential peer that has been discovered or configured, but not yet joined.
 */
struct SeedPeer {
	Solace::uint16 ttl{0};        ///< Remaining connection attempts before expiry.
	SeedToken	   token{};       ///< Token associated with this seed handshake.
	bool		   rejected{false};  ///< True if a join attempt was rejected and this slot may be evicted.
};


/**
 * Local partial-view record for a connected cluster peer.
 * Each node tracks at most maxPeers peers and estimates each peer's liveness.
 */
struct Peer {
	static constexpr Solace::float32 CertainlyAlive    = 0.97f;
	static constexpr Solace::float32 MaybeNotAlive     = 0.65f;
	static constexpr Solace::float32 CertainlyNotAlive = 0.20f;

	enum class State : Solace::uint8 {
		Alive,
		Suspected,
		Dead,
	};

	struct Liveness {
		Solace::uint16  ttl{0};                ///< Remaining ticks before suspicion/expiry transitions.
		Solace::float32 probability{CertainlyAlive};  ///< Estimated probability that the peer is alive.
		State           state{State::Alive};
	};

	Solace::uint32 generation{0};   ///< Latest observed generation / incarnation of this peer.
	Address        address{};       ///< Network address to reach this peer.
	Liveness       liveness{};      ///< Estimated liveness state of the peer.
	Solace::uint64 comSequence{0};  ///< Highest observed communication sequence number.
	Solace::uint32 capacity{0};     ///< Peer's advertised maxPeers capacity, if known.
	Solace::uint32 peerCount{0};    ///< Peer's estimated current member count.

	constexpr Peer() noexcept = default;

	constexpr Peer(Solace::uint32 gen,
				   Address rsvpAddress,
				   Solace::uint16 baseTtl,
				   Solace::float32 aliveness) noexcept
		: generation{gen}
		, address{rsvpAddress}
		, liveness{baseTtl, aliveness, State::Alive}
	{}
};


/// Entry pairing a member's NodeID with its Peer state inside TribeModel's fixed table.
struct MemberEntry {
	NodeID id{};
	Peer   peer{};
};

/// Entry pairing a seed's Address with its SeedPeer state inside TribeModel's fixed table.
struct SeedEntry {
	Address  address{};
	SeedPeer seed{};
};


/// Configuration parameters governing partial-view capacity, discovery and liveness decay.
struct MembershipSettings {
	Solace::uint32  peerInfoDecayTimeMs{1300};
	Solace::float32 peerInfoDecayRate{0.3f};
	Solace::uint16  seedTtl{5};
	Solace::uint16  ttl{7};

	bool isPromiscuous{false};    ///< Accept newly discovered peers from broadcasts and redirects.
	bool allowedToJoin{true};     ///< Accept incoming join requests when below maxPeers.
	bool allowedRedirect{false};  ///< Redirect join requests to a healthy peer when full or closed.

	Solace::uint32 maxPeers{128};    ///< Fixed maximum number of connected peers in the partial view.
	Solace::uint32 maxSeeds{128};    ///< Fixed maximum number of tracked seed endpoints.
	Solace::uint32 samplingRate{3};  ///< Maximum sample size exchanged per gossip round.
};


/**
 * Fixed-capacity, move-only partial-view membership model for a single node.
 *
 * All storage is allocated once through makeTribeModel(); runtime operations never allocate.
 *
 * Invariants:
 *  - self.id is never present in members().
 *  - members().size() <= params().maxPeers == membersCapacity().
 *  - seeds().size() <= params().maxSeeds == seedsCapacity().
 *  - NodeIDs in members() are unique; Addresses in seeds() are unique.
 */
class TribeModel {
public:
	static constexpr bool isAlive(Peer const& p) noexcept { return p.liveness.state == Peer::State::Alive; }
	static constexpr bool isSuspected(Peer const& p) noexcept { return p.liveness.state == Peer::State::Suspected; }
	static constexpr bool isDead(Peer const& p) noexcept { return p.liveness.state == Peer::State::Dead; }
	static constexpr bool isExpired(Peer const& p) noexcept { return isDead(p) && (p.liveness.ttl == 0); }

	static constexpr bool isHealthy(Peer const& p) noexcept {
		return isAlive(p) && (p.liveness.ttl > 0) && (p.liveness.probability > Peer::MaybeNotAlive);
	}

	constexpr TribeModel() noexcept = default;

	TribeModel(TribeModel const&) = delete;
	TribeModel& operator= (TribeModel const&) = delete;

	TribeModel(TribeModel&& rhs) noexcept
		: _params{rhs._params}
		, _self{rhs._self}
		, _members{Solace::mv(rhs._members)}
		, _seeds{Solace::mv(rhs._seeds)}
	{}

	TribeModel& operator= (TribeModel&& rhs) noexcept { return swap(rhs); }

	/// Adopt pre-allocated member and seed vectors. Prefer makeTribeModel().
	TribeModel(NodeInfo selfInfo,
			   MembershipSettings const& settings,
			   Solace::Vector<MemberEntry>&& membersStorage,
			   Solace::Vector<SeedEntry>&& seedsStorage) noexcept
		: _params{settings}
		, _self{selfInfo}
		, _members{Solace::mv(membersStorage)}
		, _seeds{Solace::mv(seedsStorage)}
	{}

	TribeModel& swap(TribeModel& rhs) noexcept {
		using std::swap;
		swap(_params, rhs._params);
		swap(_self, rhs._self);
		swap(_members, rhs._members);
		swap(_seeds, rhs._seeds);

		return *this;
	}

	[[nodiscard]] constexpr NodeInfo self() const noexcept { return _self; }
	[[nodiscard]] constexpr MembershipSettings const& params() const noexcept { return _params; }

	[[nodiscard]] Solace::ArrayView<MemberEntry const> members() const noexcept { return _members.view(); }
	[[nodiscard]] Solace::ArrayView<MemberEntry>       members() noexcept { return _members.view(); }

	[[nodiscard]] Solace::ArrayView<SeedEntry const> seeds() const noexcept { return _seeds.view(); }
	[[nodiscard]] Solace::ArrayView<SeedEntry>       seeds() noexcept { return _seeds.view(); }

	[[nodiscard]] constexpr Solace::Vector<MemberEntry>::size_type membersCapacity() const noexcept {
		return _members.capacity();
	}

	[[nodiscard]] constexpr Solace::Vector<SeedEntry>::size_type seedsCapacity() const noexcept {
		return _seeds.capacity();
	}

	[[nodiscard]] constexpr bool membersFull() const noexcept { return _members.full(); }
	[[nodiscard]] constexpr bool seedsFull() const noexcept { return _seeds.full(); }

	[[nodiscard]] Solace::Optional<Peer>  findMember(NodeID id) const noexcept;
	[[nodiscard]] Solace::Optional<Peer&> findMember(NodeID id) noexcept;

	[[nodiscard]] Solace::Optional<SeedPeer>  findSeed(Address const& address) const noexcept;
	[[nodiscard]] Solace::Optional<SeedPeer&> findSeed(Address const& address) noexcept;
	[[nodiscard]] Solace::Optional<Address>         findSeedByToken(Solace::MemoryView token) const noexcept;

	/// Choose a healthy peer address to redirect an incoming join request to, preferring lower peerCount.
	[[nodiscard]] Solace::Optional<Address> findRedirectAddress() const noexcept;

	[[nodiscard]] Solace::Result<void, Solace::Error> addSeed(Address const& address, SeedToken token) noexcept;
	void forgetSeed(Address const& address) noexcept;
	void markSeedRejected(Address const& address) noexcept;

	[[nodiscard]] Solace::Result<void, Solace::Error> addPeer(Address const& address, NodeInfo nodeInfo) noexcept;
	void forgetPeer(NodeID peerId) noexcept;
	void updatePeerAddress(NodeInfo nodeInfo, Address const& newAddress) noexcept;
	void updatePeerGeneration(NodeID peerId, Solace::uint32 gen, Solace::uint16 ttl) noexcept;
	void pronouncePeerDead(NodeInfo nodeInfo) noexcept;
	void decayPeerInfo(Solace::uint16 ttlDelta, Solace::uint32 decayTimeMs, Solace::float32 decayRate) noexcept;

private:
	MembershipSettings          _params{};
	NodeInfo                    _self{};
	Solace::Vector<MemberEntry> _members;
	Solace::Vector<SeedEntry>   _seeds;
};


inline void
swap(TribeModel& lhs, TribeModel& rhs) noexcept {
	lhs.swap(rhs);
}


/**
 * Allocate and construct a fixed-capacity TribeModel using @p memManager.
 * @param memManager Memory manager used to allocate member and seed tables once upfront.
 * @param self Local node identity and generation.
 * @param settings Partial-view limits and liveness parameters.
 * @return Constructed TribeModel or an allocation error.
 */
[[nodiscard]]
Solace::Result<TribeModel, Solace::Error>
makeTribeModel(Solace::MemoryManager& memManager,
			   NodeInfo self,
			   MembershipSettings const& settings = {}) noexcept;

/// Convenience factory using Solace::getSystemHeapMemoryManager().
[[nodiscard]]
Solace::Result<TribeModel, Solace::Error>
makeTribeModel(NodeInfo self, MembershipSettings const& settings = {}) noexcept;


//---------------------------------------------------------------------------
// Peer management actions
//---------------------------------------------------------------------------

/// Add a single seed endpoint with an explicit handshake token.
struct AddSeed {
	Address   address{};
	SeedToken token{};
};

/// Remove a seed endpoint.
struct ForgetSeed {
	Address address{};
};

/// Mark a seed endpoint as rejected so it can be evicted if the seed table fills.
struct MarkSeedRejected {
	Address address{};
};

/// Add or refresh a peer in the partial view.
struct AddPeer {
	Address  address{};
	NodeInfo nodeInfo{};
};

/// Drop a peer from the partial view.
struct ForgetPeer {
	NodeID peerId{};
};

/// Update the network address for a known peer if generation is >= current.
struct UpdatePeerAddress {
	NodeInfo nodeInfo{};
	Address  newAddress{};
};

/// Update generation and liveness TTL for a known peer if generation is >= current.
struct UpdatePeerGeneration {
	NodeID         peerId{};
	Solace::uint32 gen{0};
	Solace::uint16 ttl{0};
};

/// Transition a known peer to Dead if generation is >= current.
struct PronouncePeerDead {
	NodeInfo nodeInfo{};
};

/// Decay peer liveness estimates and expire stale dead peers and seeds.
struct DecayPeerInfo {
	Solace::uint16  ttlDelta{0};
	Solace::uint32  decayTimeMs{0};
	Solace::float32 decayRate{0.0f};
};

/// Action applied to a TribeModel.
using Action = std::variant<AddSeed,
							ForgetSeed,
							MarkSeedRejected,
							AddPeer,
							ForgetPeer,
							UpdatePeerAddress,
							UpdatePeerGeneration,
							PronouncePeerDead,
							DecayPeerInfo>;

/// Apply @p action to @p state in place without allocating memory.
[[nodiscard]]
Solace::Result<void, Solace::Error>
update(TribeModel& state, Action const& action) noexcept;

}  // End of namespace tribe
#endif  // TRIBE_TRIBEMODEL_HPP
