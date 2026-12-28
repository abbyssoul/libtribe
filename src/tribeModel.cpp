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
	// Exponential decay of aliveness certainty: dP / dt = -kP => p1 = p0 * (1 - k * dt), clamped at 0.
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

	// Saturating decrement of TTL.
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

}  // anonymous namespace


SeedToken
makeSeedToken(UUID const& uuid) noexcept {
	SeedToken token{};
	auto const src = uuid.view();
	auto const len = (src.size() < SeedToken::Size) ? src.size() : SeedToken::Size;
	for (size_t i = 0; i < len; ++i) {
		token.bytes[i] = src[i];
	}

	return token;
}


Optional<Peer>
TribeModel::findMember(NodeID id) const noexcept {
	for (auto const& entry : _members) {
		if (entry.id == id) {
			return entry.peer;
		}
	}

	return none;
}


Optional<Peer&>
TribeModel::findMember(NodeID id) noexcept {
	for (auto& entry : _members) {
		if (entry.id == id) {
			return entry.peer;
		}
	}

	return none;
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

	for (auto const& entry : _members) {
		if (!isHealthy(entry.peer)) {
			continue;
		}

		if (bestAddress.isNone() || entry.peer.peerCount < bestPeerCount) {
			bestAddress   = entry.peer.address;
			bestPeerCount = entry.peer.peerCount;
		}
	}

	return bestAddress;
}


Result<void, Error>
TribeModel::addSeed(Address const& address, SeedToken token) noexcept {
	if (address.empty()) {
		return makeError(TribeError::InvalidAddress, "TribeModel::addSeed");
	}

	// Do not duplicate an already tracked seed.
	if (findSeed(address).isSome()) {
		return Ok();
	}

	if (!_seeds.full()) {
		auto res = _seeds.emplace_back(SeedEntry{
				.address = address,
				.seed    = SeedPeer{.ttl = _params.seedTtl, .token = token, .rejected = false},
		});
		if (!res) {
			return makeError(TribeError::CapacityExceeded, "TribeModel::addSeed");
		}

		return Ok();
	}

	// Table is full: evict a previously rejected seed if one exists.
	for (auto& entry : _seeds) {
		if (entry.seed.rejected) {
			entry.address = address;
			entry.seed    = SeedPeer{.ttl = _params.seedTtl, .token = token, .rejected = false};

			return Ok();
		}
	}

	return makeError(TribeError::CapacityExceeded, "TribeModel::addSeed");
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
TribeModel::markSeedRejected(Address const& address) noexcept {
	auto maybeSeed = findSeed(address);
	if (maybeSeed) {
		(*maybeSeed).rejected = true;
	}
}


Result<void, Error>
TribeModel::addPeer(Address const& address, NodeInfo nodeInfo) noexcept {
	if (_self.id == nodeInfo.id) {
		// Never add self to the routing table.
		return Ok();
	}

	auto maybePeer = findMember(nodeInfo.id);
	if (maybePeer) {
		auto& peer = *maybePeer;
		if (peer.generation < nodeInfo.gen) {
			peer.generation           = nodeInfo.gen;
			peer.address              = address;
			peer.liveness.ttl         = _params.ttl;
			peer.liveness.probability = Peer::CertainlyAlive;
			peer.liveness.state       = Peer::State::Alive;
		}

		return Ok();
	}

	if (_members.full()) {
		return makeError(TribeError::CapacityExceeded, "TribeModel::addPeer");
	}

	auto res = _members.emplace_back(MemberEntry{
			.id   = nodeInfo.id,
			.peer = Peer{
					.generation = nodeInfo.gen,
					.address    = address,
					.liveness   = Peer::Liveness{
							.ttl         = _params.ttl,
							.probability = Peer::CertainlyAlive,
							.state       = Peer::State::Alive,
					},
			},
	});
	if (!res) {
		return makeError(TribeError::CapacityExceeded, "TribeModel::addPeer");
	}

	return Ok();
}


void
TribeModel::forgetPeer(NodeID peerId) noexcept {
	auto const count = _members.size();
	for (Vector<MemberEntry>::size_type i = 0; i < count; ++i) {
		if (_members[i].id == peerId) {
			swapPopAt(_members, i);

			return;
		}
	}
}


void
TribeModel::updatePeerAddress(NodeInfo nodeInfo, Address const& newAddress) noexcept {
	auto maybePeer = findMember(nodeInfo.id);
	if (!maybePeer) {
		return;
	}

	auto& peer = *maybePeer;
	if (peer.generation <= nodeInfo.gen) {
		peer.generation = nodeInfo.gen;
		peer.address    = newAddress;
	}
}


void
TribeModel::updatePeerGeneration(NodeID peerId, uint32 gen, uint16 ttl) noexcept {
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
	}
}


void
TribeModel::pronouncePeerDead(NodeInfo nodeInfo) noexcept {
	auto maybePeer = findMember(nodeInfo.id);
	if (!maybePeer) {
		return;
	}

	auto& peer = *maybePeer;
	if (peer.generation <= nodeInfo.gen) {
		peer.liveness.state = Peer::State::Dead;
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

	// Remove expired members in place using swap-and-pop.
	Vector<MemberEntry>::size_type memberIdx = 0;
	while (memberIdx < _members.size()) {
		if (isExpired(_members[memberIdx].peer)) {
			swapPopAt(_members, memberIdx);
		} else {
			++memberIdx;
		}
	}

	// Remove expired seeds in place using swap-and-pop.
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

	return Ok(TribeModel{self, settings, maybeMembers.moveResult(), maybeSeeds.moveResult()});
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
