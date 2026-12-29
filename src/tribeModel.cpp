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
 *	@file		src/tribeModel.cpp
 *	@brief		Fixed-capacity partial-view peer and seed table operations
 ******************************************************************************/
#include "tribe/tribeModel.hpp"

#include <solace/utils.hpp>


using namespace Solace;


namespace tribe {

namespace /* anonymous */ {

constexpr float32
expDecay(float32 value, float32 k, float32 dt) noexcept {
	auto const factor = 1.0f - (k * dt);
	if (factor <= 0.0f) {
		return 0.0f;
	}

	return value * factor;
}

constexpr Peer::Liveness
decayLiveness(Peer::Liveness value, uint16 dt, float32 decayRate, uint32 decayTimeMs) noexcept {
	auto const elapsedSec = static_cast<float32>(dt) * (static_cast<float32>(decayTimeMs) / 1000.0f);
	value.probability     = expDecay(value.probability, decayRate, elapsedSec);

	value.ttl = (value.ttl > dt) ? static_cast<uint16>(value.ttl - dt) : static_cast<uint16>(0);

	switch (value.state) {
	case Peer::State::Alive:
		if (value.probability < Peer::MaybeNotAlive) {
			value.state = Peer::State::Suspected;
		}
		break;
	case Peer::State::Suspected:
		if (value.ttl == 0) {
			value.state = Peer::State::Dead;
		}
		break;
	case Peer::State::Dead:
	case Peer::State::Left:
		break;
	}

	return value;
}

template <typename T>
void
swapPopAt(Vector<T>& vec, typename Vector<T>::size_type index) noexcept {
	auto const lastIndex = vec.size() - 1;
	if (index != lastIndex) {
		using std::swap;
		swap(vec.view()[index], vec.view()[lastIndex]);
	}
	vec.pop_back();
}

/// Spread the bits: ids are often consecutive, and only the lowest bits of a hash choose its place in the index.
constexpr uint32
spreadBits(uint32 value) noexcept {
	value ^= value >> 16U;
	value *= 0x85EBCA6BU;
	value ^= value >> 13U;
	value *= 0xC2B2AE35U;
	value ^= value >> 16U;

	return value;
}

constexpr uint32
hashOf(NodeID id) noexcept {
	return spreadBits(id.value);
}

uint32
hashOf(Address const& address) noexcept {
	auto const hash = static_cast<uint64>(hashAddress(address));

	return spreadBits(static_cast<uint32>(hash ^ (hash >> 32U)));
}

}  // anonymous namespace


SeedToken
makeSeedToken(UUID const& uuid) noexcept {
	SeedToken token{};
	auto const src = uuid.view();
	auto const len = (src.size() < SeedToken::Size) ? src.size() : SeedToken::Size;
	for (std::size_t i = 0; i < len; ++i) {
		token.bytes[i] = src[i];
	}

	return token;
}


Optional<uint32>
TribeModel::findMemberSlot(NodeID id) const noexcept {
	Optional<uint32> found{none};
	auto const       members = _members.view();
	_membersById.visit(hashOf(id), [&](uint32 slot) noexcept {
		if (members[slot].id != id) {
			return false;
		}
		found = slot;

		return true;
	});

	return found;
}


Optional<Peer>
TribeModel::findMember(NodeID id) const noexcept {
	auto const slot = findMemberSlot(id);
	if (!slot) {
		return none;
	}

	return _members.view()[*slot].peer;
}


Optional<Peer&>
TribeModel::findMember(NodeID id) noexcept {
	auto const slot = findMemberSlot(id);
	if (!slot) {
		return none;
	}

	return _members.view()[*slot].peer;
}


bool
TribeModel::isActiveMemberAddress(Address const& address) const noexcept {
	auto const members = _members.view();

	return _membersByAddress.visit(hashOf(address), [&](uint32 slot) noexcept {
		return !isDead(members[slot].peer) && members[slot].peer.address == address;
	});
}


void
TribeModel::setMemberAddress(uint32 slot, Address const& address) noexcept {
	auto& peer = _members.view()[slot].peer;
	if (peer.address == address) {
		return;
	}

	_membersByAddress.remove(hashOf(peer.address), slot);
	peer.address = address;
	_membersByAddress.insert(hashOf(address), slot);
}


void
TribeModel::removeMemberAt(uint32 slot) noexcept {
	auto const& leaving = _members[slot];
	_membersById.remove(hashOf(leaving.id), slot);
	_membersByAddress.remove(hashOf(leaving.peer.address), slot);

	// The last member takes the free place.
	auto const last = static_cast<uint32>(_members.size() - 1);
	if (slot != last) {
		auto const& moving = _members[last];
		_membersById.move(hashOf(moving.id), last, slot);
		_membersByAddress.move(hashOf(moving.peer.address), last, slot);
	}
	swapPopAt(_members, slot);
}


Optional<SeedPeer>
TribeModel::findSeed(Address const& address) const noexcept {
	for (auto const& entry : _seeds) {
		if (entry.address == address) {
			return entry.seed;
		}
	}

	return none;
}


Optional<SeedPeer&>
TribeModel::findSeed(Address const& address) noexcept {
	for (auto& entry : _seeds) {
		if (entry.address == address) {
			return entry.seed;
		}
	}

	return none;
}


Optional<Address>
TribeModel::findSeedByToken(MemoryView token) const noexcept {
	for (auto const& entry : _seeds) {
		if (entry.seed.token.view() == token) {
			return entry.address;
		}
	}

	return none;
}


Optional<Address>
TribeModel::findRedirectAddress() const noexcept {
	Optional<Address> bestAddress{none};
	uint32            bestPeerCount = 0;
	uint16            bestFlapScore = 0;

	for (auto const& entry : _members) {
		if (!isHealthy(entry.peer)) {
			continue;
		}

		bool const better = bestAddress.isNone()
				|| (entry.peer.flapScore < bestFlapScore)
				|| (entry.peer.flapScore == bestFlapScore && entry.peer.peerCount < bestPeerCount);
		if (better) {
			bestAddress   = entry.peer.address;
			bestPeerCount = entry.peer.peerCount;
			bestFlapScore = entry.peer.flapScore;
		}
	}

	return bestAddress;
}


Result<void, Error>
TribeModel::addSeed(Address const& address,
					SeedToken token,
					Optional<NodeID> knownId,
					uint16 age,
					TimestampMs nowMs) noexcept {
	if (address.empty()) {
		return makeError(TribeError::InvalidAddress, "TribeModel::addSeed");
	}

	// Do not duplicate an already tracked seed; refresh its age if fresher.
	if (auto existing = findSeed(address); existing) {
		if (age < (*existing).age) {
			(*existing).age = age;
		}
		if (knownId && (*existing).knownId.isNone()) {
			(*existing).knownId = knownId;
		}

		return Ok();
	}

	SeedPeer const newSeed{
			.ttl          = _params.seedTtl,
			.token        = token,
			.knownId      = knownId,
			.age          = age,
			.retryAfterMs = nowMs,
			.rejected     = false,
	};

	if (!_seeds.full()) {
		auto res = _seeds.emplace_back(SeedEntry{.address = address, .seed = newSeed});
		if (!res) {
			return makeError(TribeError::CapacityExceeded, "TribeModel::addSeed");
		}

		return Ok();
	}

	// Full table eviction policy: prefer evicting a rejected seed first.
	for (auto& entry : _seeds) {
		if (entry.seed.rejected) {
			entry.address = address;
			entry.seed    = newSeed;

			return Ok();
		}
	}

	// Cyclon freshness fallback: evict the oldest seed if the incoming sample is strictly fresher. Without a seed whose
	// answer is due, that answer would be ignored, and the other side would hold a link that nobody knows here.
	SeedEntry* oldest = nullptr;
	for (auto& entry : _seeds) {
		if (!entry.seed.isAwaited(nowMs) && entry.seed.age > age && (!oldest || entry.seed.age > oldest->seed.age)) {
			oldest = &entry;
		}
	}
	if (oldest) {
		oldest->address = address;
		oldest->seed    = newSeed;

		return Ok();
	}

	return makeError(TribeError::CapacityExceeded, "TribeModel::addSeed");
}


bool
TribeModel::replaceSeed(Address const& victim,
						Address const& address,
						SeedToken token,
						Optional<NodeID> knownId,
						uint16 age,
						TimestampMs nowMs) noexcept {
	if (address.empty()) {
		return false;
	}

	// Refresh existing entry if already tracked.
	if (auto existing = findSeed(address); existing) {
		if (age < (*existing).age) {
			(*existing).age = age;
		}
		if (knownId && (*existing).knownId.isNone()) {
			(*existing).knownId = knownId;
		}

		return true;
	}

	SeedPeer const newSeed{
			.ttl          = _params.seedTtl,
			.token        = token,
			.knownId      = knownId,
			.age          = age,
			.retryAfterMs = nowMs,
			.rejected     = false,
	};

	if (!_seeds.full()) {
		return _seeds.emplace_back(SeedEntry{.address = address, .seed = newSeed}).isOk();
	}

	// 1. Prefer evicting a rejected seed.
	for (auto& entry : _seeds) {
		if (entry.seed.rejected) {
			entry.address = address;
			entry.seed    = newSeed;

			return true;
		}
	}

	// 2. Cyclon swap: replace the entry we just handed off to the peer.
	if (!victim.empty()) {
		for (auto& entry : _seeds) {
			if (entry.address == victim && !entry.seed.isAwaited(nowMs)) {
				entry.address = address;
				entry.seed    = newSeed;

				return true;
			}
		}
	}

	// 3. Evict the oldest seed if its age is at least as old as the incoming sample, except where an answer is due.
	SeedEntry* oldest = nullptr;
	for (auto& entry : _seeds) {
		if (!entry.seed.isAwaited(nowMs) && entry.seed.age >= age && (!oldest || entry.seed.age > oldest->seed.age)) {
			oldest = &entry;
		}
	}
	if (oldest) {
		oldest->address = address;
		oldest->seed    = newSeed;

		return true;
	}

	return false;
}


void
TribeModel::ageSeeds() noexcept {
	for (auto& entry : _seeds) {
		if (entry.seed.age < 0xFFFFU) {
			entry.seed.age += 1U;
		}
	}
}


void
TribeModel::forgetSeed(Address const& address) noexcept {
	auto const count = _seeds.size();
	for (Vector<SeedEntry>::size_type i = 0; i < count; ++i) {
		if (_seeds[i].address == address) {
			swapPopAt(_seeds, i);

			return;
		}
	}
}


void
TribeModel::forgetSeedById(NodeID id) noexcept {
	Vector<SeedEntry>::size_type i = 0;
	while (i < _seeds.size()) {
		if (_seeds[i].seed.knownId && *_seeds[i].seed.knownId == id) {
			swapPopAt(_seeds, i);
		} else {
			++i;
		}
	}
}


void
TribeModel::markSeedRejected(Address const& address) noexcept {
	auto maybeSeed = findSeed(address);
	if (maybeSeed) {
		(*maybeSeed).rejected = true;
	}
}


Result<void, Error>
TribeModel::addPeer(Address const& address, NodeInfo nodeInfo, TimestampMs nowMs) noexcept {
	if (_self.id == nodeInfo.id) {
		return Ok();
	}

	if (auto const slot = findMemberSlot(nodeInfo.id); slot) {
		auto& peer = _members.view()[*slot].peer;
		if (peer.generation < nodeInfo.gen) {
			setMemberAddress(*slot, address);
			peer.generation           = nodeInfo.gen;
			peer.liveness.ttl         = _params.ttl;
			peer.liveness.probability = Peer::CertainlyAlive;
			peer.liveness.state       = Peer::State::Alive;
			peer.suspicion.reset();
			peer.lastHeardMs          = nowMs;
			peer.lastStateChangeMs    = nowMs;
		}

		return Ok();
	}

	if (_members.full()) {
		return makeError(TribeError::CapacityExceeded, "TribeModel::addPeer");
	}

	auto res = _members.emplace_back(MemberEntry{
			.id   = nodeInfo.id,
			.peer = Peer{
					.generation        = nodeInfo.gen,
					.address           = address,
					.liveness          = Peer::Liveness{
							.ttl         = _params.ttl,
							.probability = Peer::CertainlyAlive,
							.state       = Peer::State::Alive,
					},
					.lastHeardMs       = nowMs,
					.lastStateChangeMs = nowMs,
			},
	});
	if (!res) {
		return makeError(TribeError::CapacityExceeded, "TribeModel::addPeer");
	}

	auto const slot = static_cast<uint32>(_members.size() - 1);
	_membersById.insert(hashOf(nodeInfo.id), slot);
	_membersByAddress.insert(hashOf(address), slot);

	return Ok();
}


void
TribeModel::forgetPeer(NodeID peerId) noexcept {
	if (auto const slot = findMemberSlot(peerId); slot) {
		removeMemberAt(*slot);
	}
}


void
TribeModel::updatePeerAddress(NodeInfo nodeInfo, Address const& newAddress) noexcept {
	auto const slot = findMemberSlot(nodeInfo.id);
	if (!slot) {
		return;
	}

	auto& peer = _members.view()[*slot].peer;
	if (peer.generation <= nodeInfo.gen) {
		peer.generation = nodeInfo.gen;
		setMemberAddress(*slot, newAddress);
	}
}


void
TribeModel::updatePeerGeneration(NodeID peerId, uint32 gen, uint16 ttl, TimestampMs nowMs) noexcept {
	auto maybePeer = findMember(peerId);
	if (!maybePeer) {
		return;
	}

	auto& peer = *maybePeer;
	if (peer.generation <= gen) {
		peer.generation           = gen;
		peer.liveness.ttl         = ttl;
		peer.liveness.probability = Peer::CertainlyAlive;
		peer.liveness.state       = Peer::State::Alive;
		peer.suspicion.reset();
		peer.lastHeardMs          = nowMs;
	}
}


void
TribeModel::pronouncePeerDead(NodeInfo nodeInfo, TimestampMs nowMs) noexcept {
	auto maybePeer = findMember(nodeInfo.id);
	if (!maybePeer) {
		return;
	}

	auto& peer = *maybePeer;
	if (peer.generation <= nodeInfo.gen) {
		peer.liveness.state    = Peer::State::Dead;
		peer.suspicion.reset();
		peer.lastStateChangeMs = nowMs;
	}
}


void
TribeModel::decayPeerInfo(uint16 ttlDelta, uint32 decayTimeMs, float32 decayRate) noexcept {
	for (auto& entry : _members) {
		entry.peer.liveness = decayLiveness(entry.peer.liveness, ttlDelta, decayRate, decayTimeMs);
	}

	for (auto& entry : _seeds) {
		entry.seed.ttl = (entry.seed.ttl > ttlDelta) ? static_cast<uint16>(entry.seed.ttl - ttlDelta)
													 : static_cast<uint16>(0);
	}

	uint32 memberIdx = 0;
	while (memberIdx < _members.size()) {
		if (isExpired(_members[memberIdx].peer)) {
			removeMemberAt(memberIdx);
		} else {
			++memberIdx;
		}
	}

	Vector<SeedEntry>::size_type seedIdx = 0;
	while (seedIdx < _seeds.size()) {
		if (_seeds[seedIdx].seed.ttl == 0) {
			swapPopAt(_seeds, seedIdx);
		} else {
			++seedIdx;
		}
	}
}


Result<TribeModel, Error>
makeTribeModel(MemoryManager& memManager, NodeInfo self, MembershipSettings const& settings) noexcept {
	auto maybeMembers = makeVector<MemberEntry>(memManager, settings.maxPeers);
	if (!maybeMembers) {
		return maybeMembers.moveError();
	}

	auto maybeSeeds = makeVector<SeedEntry>(memManager, settings.maxSeeds);
	if (!maybeSeeds) {
		return maybeSeeds.moveError();
	}

	auto maybeById = makeSlotIndex(memManager, settings.maxPeers);
	if (!maybeById) {
		return maybeById.moveError();
	}

	auto maybeByAddress = makeSlotIndex(memManager, settings.maxPeers);
	if (!maybeByAddress) {
		return maybeByAddress.moveError();
	}

	return Ok(TribeModel{
			self,
			settings,
			maybeMembers.moveResult(),
			maybeSeeds.moveResult(),
			maybeById.moveResult(),
			maybeByAddress.moveResult(),
	});
}


Result<TribeModel, Error>
makeTribeModel(NodeInfo self, MembershipSettings const& settings) noexcept {
	return makeTribeModel(getSystemHeapMemoryManager(), self, settings);
}


Result<void, Error>
update(TribeModel& state, Action const& action) noexcept {
	struct ActionVisitor {
		TribeModel& model;

		Result<void, Error> operator() (AddSeed const& a) const noexcept {
			return model.addSeed(a.address, a.token);
		}
		Result<void, Error> operator() (ForgetSeed const& a) const noexcept {
			model.forgetSeed(a.address);

			return Ok();
		}
		Result<void, Error> operator() (MarkSeedRejected const& a) const noexcept {
			model.markSeedRejected(a.address);

			return Ok();
		}
		Result<void, Error> operator() (AddPeer const& a) const noexcept {
			return model.addPeer(a.address, a.nodeInfo);
		}
		Result<void, Error> operator() (ForgetPeer const& a) const noexcept {
			model.forgetPeer(a.peerId);

			return Ok();
		}
		Result<void, Error> operator() (UpdatePeerAddress const& a) const noexcept {
			model.updatePeerAddress(a.nodeInfo, a.newAddress);

			return Ok();
		}
		Result<void, Error> operator() (UpdatePeerGeneration const& a) const noexcept {
			model.updatePeerGeneration(a.peerId, a.gen, a.ttl);

			return Ok();
		}
		Result<void, Error> operator() (PronouncePeerDead const& a) const noexcept {
			model.pronouncePeerDead(a.nodeInfo);

			return Ok();
		}
		Result<void, Error> operator() (DecayPeerInfo const& a) const noexcept {
			model.decayPeerInfo(a.ttlDelta, a.decayTimeMs, a.decayRate);

			return Ok();
		}
	};

	return std::visit(ActionVisitor{state}, action);
}

}  // End of namespace tribe
