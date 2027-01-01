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
 *	@brief		Fixed-capacity partial-view active/passive tables and Lifeguard state
 ******************************************************************************/
#pragma once
#ifndef TRIBE_TRIBEMODEL_HPP
#define TRIBE_TRIBEMODEL_HPP

#include "tribe/errorDomain.hpp"
#include "tribe/networkAddress.hpp"
#include "tribe/nodeInfo.hpp"
#include "tribe/slotIndex.hpp"

#include <solace/arrayView.hpp>
#include <solace/inplaceVector.hpp>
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

/// Driver-supplied monotonic timestamp in milliseconds.
using TimestampMs = Solace::uint64;

/// Tells which ConnectRequest an answer belongs to.
using SeedToken = Solace::uint64;


/**
 * Passive-view candidate endpoint discovered via config, redirect, broadcast or peer sampling.
 */
struct SeedPeer {
	// The largest first: there is one for each place of the passive view.
	SeedToken              token{};          ///< Handshake token associated with this seed.
	Solace::Optional<NodeID> knownId{};      ///< Known NodeID if discovered from a PeerSample.
	TimestampMs            retryAfterMs{0};  ///< Earliest timestamp for the next JoinReq attempt.
	Solace::uint16         ttl{0};           ///< Remaining join attempts before expiry.
	Solace::uint16         age{0};           ///< Cyclon-style sample age (fresher entries preferred).
	bool                   rejected{false};  ///< True if rejected and eligible for immediate eviction.
	bool                   asked{false};     ///< True while the answer to a ConnectRequest is due, until retryAfterMs.
	bool                   isCheck{false};   ///< Named by an entry point: asked even if the view needs nobody.

	/// True if a ConnectRequest was sent and its answer may still arrive.
	[[nodiscard]] constexpr bool isAwaited(TimestampMs nowMs) const noexcept {
		return asked && !rejected && nowMs < retryAfterMs;
	}
};


/**
 * Lifeguard Dogpile suspicion tracking state for an active peer.
 */
struct SuspicionState {
	static constexpr std::size_t MaxConfirmers = 4;

	TimestampMs                                   startedAtMs{0};
	TimestampMs                                   deadlineMs{0};
	/// Short forms of their ids, as each peer has room for this. If two are the same, one confirmation is missing.
	Solace::InplaceVector<Solace::uint32, MaxConfirmers>  confirmers{};
	Solace::uint32                                timesAsked{0};  ///< Pings to it since the suspicion began.

	[[nodiscard]] bool addConfirmer(NodeID confirmer) noexcept {
		auto const mixed = confirmer.low ^ confirmer.high;
		auto const brief = static_cast<Solace::uint32>(mixed ^ (mixed >> 32U));
		if (confirmers.contains(brief)) {
			return false;
		}

		return confirmers.push_back(brief).isOk();
	}

	void reset() noexcept {
		startedAtMs = 0;
		deadlineMs  = 0;
		confirmers.clear();
		timesAsked  = 0;
	}
};


/**
 * Active partial-view record for a connected cluster peer.
 * Each node tracks at most maxPeers active peers.
 */
struct Peer {
	static constexpr Solace::float32 CertainlyAlive    = 0.97f;
	static constexpr Solace::float32 MaybeNotAlive     = 0.65f;
	static constexpr Solace::float32 CertainlyNotAlive = 0.20f;
	static constexpr std::size_t     MaxOtherHolders   = 4;

	enum class State : Solace::uint8 {
		Alive,
		Suspected,
		Dead,
		Left,
	};

	struct Liveness {
		Solace::uint16  ttl{0};
		Solace::float32 probability{CertainlyAlive};
		State           state{State::Alive};
	};

	Solace::uint64 generation{0};         ///< Latest observed incarnation of this peer.
	Address        address{};             ///< Network endpoint to reach this peer.
	Liveness       liveness{};            ///< Current SWIM liveness state.
	SuspicionState suspicion{};           ///< Active Lifeguard Dogpile suspicion state (when Suspected).
	Solace::uint32 capacity{0};           ///< Peer's advertised maxPeers capacity, if known.
	Solace::uint32 peerCount{0};          ///< Peer's advertised active peer count (load hint for redirects).
	Solace::uint16 flapScore{0};          ///< Ringpop-style flap dampening penalty score.
	TimestampMs    lastHeardMs{0};        ///< Monotonic timestamp when we last heard directly/indirectly from peer.
	TimestampMs    lastStateChangeMs{0};  ///< Monotonic timestamp of the previous state transition.
	/// When the peer has sent the message that made this link, and the latest one that we got. A recording is never later.
	Solace::uint64 linkedStamp{0};
	Solace::uint64 latestStamp{0};
	/// Least time seen from a stamp of the peer to our monotonic clock, in milliseconds. The clocks start at different
	/// times, so only the difference to this one means something: for how long a message was on its way or waited.
	Solace::Optional<Solace::int64> leastLagMs{};
	/// Some that have this peer in their view as well. They are told directly when something happens to it.
	Solace::InplaceVector<Address, MaxOtherHolders> otherHolders{};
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


/**
 * Configuration parameters governing partial-view sizing, SWIM probing and Lifeguard tuning.
 * All settings are supplied by the calling driver; library code never reads config files.
 */
struct MembershipSettings {
	GroupID        clusterId{};              ///< Cluster / group identifier carried in every wire header.
	Solace::uint32 maxPeers{16};             ///< Hard capacity of the active partial-view table.
	Solace::uint32 targetPeers{12};          ///< Proactive join target. Keep it < maxPeers, or growth may stop.
	Solace::uint32 maxSeeds{32};             ///< Hard capacity of the passive seed / candidate table.
	Solace::uint32 maxBootstraps{16};        ///< Hard capacity of the table of entry points.
	Solace::uint32 maxTombstones{32};        ///< Hard capacity of the anti-zombie tombstone cache.
	Solace::uint32 maxGossipEntries{32};     ///< Hard capacity of the piggybacked dissemination buffer.

	Solace::uint32 probeIntervalMs{1000};    ///< Base SWIM probe period T_probe (ms).
	Solace::uint32 ackTimeoutMs{500};        ///< Base direct/indirect probe ACK timeout T_ack (ms).
	Solace::uint32 suspicionMult{4};         ///< Lifeguard alpha multiplier for T_min.
	Solace::uint32 suspicionMaxMult{6};      ///< Lifeguard beta multiplier for T_max = beta * T_min.
	Solace::uint32 suspicionConfirmations{3};  ///< Lifeguard Dogpile confirmation cap K.
	Solace::uint32 indirectProbeCount{3};    ///< Number of relay peers k for PingReq.
	Solace::uint32 retransmitMult{3};        ///< Gossip retransmit multiplier lambda.
	/// Duration (ms) dead/left tombstones reject stale rumors. At least twice maxClockSkewMs, as recordings are good for
	/// that long.
	Solace::uint32 tombstoneTtlMs{30000};
	Solace::uint32 seedRetryMs{2000};        ///< Delay (ms) between outbound JoinReq retries to a seed.
	Solace::uint32 maxJoinsUnderWay{4};      ///< ConnectRequests that wait for an answer at a time.
	Solace::uint32 bootstrapCheckMs{900000};  ///< An entry point is pinged about twice in this time. 0: never.
	Solace::uint32 maxSplitsPerSecond{50};   ///< Newcomers a full node takes in. It sends others on. 0: no limit.
	Solace::uint32 maxBootstrapBackoffMs{10000};  ///< Exponential backoff cap for re-probing bootstrap peers (ms).
	Solace::uint32 samplingRate{3};          ///< Max PeerSample entries piggybacked per message.
	Solace::uint32 flapDecayMs{10000};       ///< Quiet interval (ms) per flapScore decay unit.

	Solace::uint32 maxClockSkewMs{15000};    ///< How far the clocks of two nodes may differ, see TribeEngine::setClock().

	Solace::uint16 seedTtl{8};               ///< Max join attempts before pruning an unresponsive seed.
	Solace::uint16 ttl{7};                   ///< Base peer liveness TTL ticks.
	Solace::uint8  maxLocalHealthMultiplier{8};  ///< Lifeguard S_max cap.

	bool isPromiscuous{true};                ///< Accept discovered seeds from redirects, broadcasts and samples.
	bool allowedToJoin{true};                ///< Accept incoming JoinReq when below maxPeers.
	bool allowedRedirect{true};              ///< Redirect incoming JoinReq when full without headroom, or closed.

	/// Effective proactive join target, always clamped to maxPeers.
	[[nodiscard]] constexpr Solace::uint32 effectiveTargetPeers() const noexcept {
		return (targetPeers <= maxPeers) ? targetPeers : maxPeers;
	}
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
 *  - Members are found by id and by address without a walk through members(): this is done for each datagram, and a
 *    walk made a node with a large view too slow to keep up while its view was filled.
 */
class TribeModel {
public:
	static constexpr bool isAlive(Peer const& p) noexcept { return p.liveness.state == Peer::State::Alive; }
	static constexpr bool isSuspected(Peer const& p) noexcept { return p.liveness.state == Peer::State::Suspected; }
	static constexpr bool isDead(Peer const& p) noexcept {
		return p.liveness.state == Peer::State::Dead || p.liveness.state == Peer::State::Left;
	}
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
		, _membersById{Solace::mv(rhs._membersById)}
		, _membersByAddress{Solace::mv(rhs._membersByAddress)}
	{}

	TribeModel& operator= (TribeModel&& rhs) noexcept { return swap(rhs); }

	/// Adopt pre-allocated and empty tables. Prefer makeTribeModel().
	TribeModel(NodeInfo selfInfo,
			   MembershipSettings const& settings,
			   Solace::Vector<MemberEntry>&& membersStorage,
			   Solace::Vector<SeedEntry>&& seedsStorage,
			   SlotIndex&& membersById,
			   SlotIndex&& membersByAddress) noexcept
		: _params{settings}
		, _self{selfInfo}
		, _members{Solace::mv(membersStorage)}
		, _seeds{Solace::mv(seedsStorage)}
		, _membersById{Solace::mv(membersById)}
		, _membersByAddress{Solace::mv(membersByAddress)}
	{}

	TribeModel& swap(TribeModel& rhs) noexcept {
		using std::swap;
		swap(_params, rhs._params);
		swap(_self, rhs._self);
		swap(_members, rhs._members);
		swap(_seeds, rhs._seeds);
		swap(_membersById, rhs._membersById);
		swap(_membersByAddress, rhs._membersByAddress);

		return *this;
	}

	[[nodiscard]] constexpr NodeInfo                  self() const noexcept { return _self; }
	[[nodiscard]] constexpr MembershipSettings const& params() const noexcept { return _params; }

	/// Bump local incarnation counter (used to refute false suspicions).
	Solace::uint64 bumpSelfGeneration(Solace::uint64 minTargetGen) noexcept {
		if (minTargetGen >= _self.gen) {
			_self.gen = minTargetGen + 1U;
		} else {
			_self.gen += 1U;
		}

		return _self.gen;
	}

	/// Begin anew with @p gen. Only for a node that nobody has accepted yet: others ignore a lower one.
	void restartSelfGeneration(Solace::uint64 gen) noexcept { _self.gen = gen; }

	[[nodiscard]] Solace::ArrayView<MemberEntry const> members() const noexcept { return _members.view(); }
	/// Writable entries. Never change an id here, and an address only with updatePeerAddress(): both are indexed.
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
	/// Writable state of a peer. Change its address only with updatePeerAddress(): it is indexed.
	[[nodiscard]] Solace::Optional<Peer&> findMember(NodeID id) noexcept;

	/// True if a member that is not dead has this address.
	[[nodiscard]] bool isActiveMemberAddress(Address const& address) const noexcept;

	[[nodiscard]] Solace::Optional<SeedPeer>  findSeed(Address const& address) const noexcept;
	[[nodiscard]] Solace::Optional<SeedPeer&> findSeed(Address const& address) noexcept;
	[[nodiscard]] Solace::Optional<Address>   findSeedByToken(SeedToken token) const noexcept;

	/// Choose a healthy peer address to redirect an incoming join request to,
	/// preferring lower peerCount and lower flapScore.
	[[nodiscard]] Solace::Optional<Address> findRedirectAddress() const noexcept;

	[[nodiscard]] Solace::Result<void, Solace::Error>
	addSeed(Address const& address,
			SeedToken token,
			Solace::Optional<NodeID> knownId = Solace::none,
			Solace::uint16 age = 0,
			TimestampMs nowMs = 0) noexcept;

	/// Insert or Cyclon-swap a candidate seed, replacing @p victim (or the oldest/rejected entry) when full.
	bool replaceSeed(Address const& victim,
					 Address const& address,
					 SeedToken token,
					 Solace::Optional<NodeID> knownId,
					 Solace::uint16 age,
					 TimestampMs nowMs) noexcept;

	/// Increment the age of every passive seed by 1 (saturating at 0xFFFF).
	void ageSeeds() noexcept;

	void forgetSeed(Address const& address) noexcept;
	void forgetSeedById(NodeID id) noexcept;
	void markSeedRejected(Address const& address) noexcept;

	[[nodiscard]] Solace::Result<void, Solace::Error>
	addPeer(Address const& address, NodeInfo nodeInfo, TimestampMs nowMs = 0) noexcept;

	void forgetPeer(NodeID peerId) noexcept;
	void updatePeerAddress(NodeInfo nodeInfo, Address const& newAddress) noexcept;
	void updatePeerGeneration(NodeID peerId, Solace::uint64 gen, Solace::uint16 ttl, TimestampMs nowMs = 0) noexcept;
	void pronouncePeerDead(NodeInfo nodeInfo, TimestampMs nowMs = 0) noexcept;
	void decayPeerInfo(Solace::uint16 ttlDelta, Solace::uint32 decayTimeMs, Solace::float32 decayRate) noexcept;

private:
	/// Slot of the member with this id in members(), if there is one.
	[[nodiscard]] Solace::Optional<Solace::uint32> findMemberSlot(NodeID id) const noexcept;
	void setMemberAddress(Solace::uint32 slot, Address const& address) noexcept;
	void removeMemberAt(Solace::uint32 slot) noexcept;

	MembershipSettings          _params{};
	NodeInfo                    _self{};
	Solace::Vector<MemberEntry> _members;
	Solace::Vector<SeedEntry>   _seeds;
	SlotIndex                   _membersById;
	SlotIndex                   _membersByAddress;
};


inline void
swap(TribeModel& lhs, TribeModel& rhs) noexcept {
	lhs.swap(rhs);
}


/**
 * Allocate and construct a fixed-capacity TribeModel using @p memManager.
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

struct AddSeed {
	Address   address{};
	SeedToken token{};
};

struct ForgetSeed {
	Address address{};
};

struct MarkSeedRejected {
	Address address{};
};

struct AddPeer {
	Address  address{};
	NodeInfo nodeInfo{};
};

struct ForgetPeer {
	NodeID peerId{};
};

struct UpdatePeerAddress {
	NodeInfo nodeInfo{};
	Address  newAddress{};
};

struct UpdatePeerGeneration {
	NodeID         peerId{};
	Solace::uint64 gen{0};
	Solace::uint16 ttl{0};
};

struct PronouncePeerDead {
	NodeInfo nodeInfo{};
};

struct DecayPeerInfo {
	Solace::uint16  ttlDelta{0};
	Solace::uint32  decayTimeMs{0};
	Solace::float32 decayRate{0.0f};
};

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
