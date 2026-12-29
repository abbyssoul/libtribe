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
 * libtribe: Partial-View SWIM + Lifeguard Sans-IO Engine
 *	@file		src/tribe.cpp
 *	@brief		Partial-view SWIM + Lifeguard state machine implementation
 ******************************************************************************/
#include "tribe/tribe.hpp"

#include "tribe/errorDomain.hpp"

#include <solace/utils.hpp>

#include <algorithm>
#include <cmath>


using namespace Solace;


namespace tribe {

namespace /* anonymous */ {

constexpr int
gossipPrecedence(GossipKind kind) noexcept {
	switch (kind) {
	case GossipKind::Alive:   return 1;
	case GossipKind::Suspect: return 2;
	case GossipKind::Dead:    return 3;
	case GossipKind::Left:    return 4;
	}

	return 0;
}

template <typename Vec>
void
swapPopVectorAt(Vec& vec, typename Vec::size_type index) noexcept {
	auto const lastIndex = vec.size() - 1;
	if (index != lastIndex) {
		using std::swap;
		swap(vec.view()[index], vec.view()[lastIndex]);
	}
	vec.pop_back();
}

void
emitSend(StepOutput& out, Address const& dest, Message&& msg) noexcept {
	if (dest.empty() || out.directives.full()) {
		return;
	}
	static_cast<void>(out.directives.emplace_back(SendDatagram{.destination = dest, .message = mv(msg)}));
}

void
emitEvent(StepOutput& out, MembershipEvent&& ev) noexcept {
	if (out.events.full()) {
		return;
	}
	static_cast<void>(out.events.emplace_back(mv(ev)));
}

void
updateMinDeadline(Optional<TimestampMs>& current, TimestampMs candidate) noexcept {
	if (current.isNone() || candidate < *current) {
		current = candidate;
	}
}

}  // anonymous namespace


TribeEngine::TribeEngine(TribeModel&& model,
						 Address selfAddress,
						 Vector<TombstoneEntry>&& tombstones,
						 Vector<GossipQueueEntry>&& gossipQueue,
						 Vector<NodeID>&& probeRing,
						 uint64 rngSeed) noexcept
	: _model{mv(model)}
	, _tombstones{mv(tombstones)}
	, _gossipQueue{mv(gossipQueue)}
	, _probeRing{mv(probeRing)}
	, _selfAddress{selfAddress}
	, _rngState{(rngSeed == 0) ? 0x9e3779b97f4a7c15ULL : rngSeed}
{}


TribeEngine&
TribeEngine::swap(TribeEngine& rhs) noexcept {
	using std::swap;
	swap(_model, rhs._model);
	swap(_tombstones, rhs._tombstones);
	swap(_gossipQueue, rhs._gossipQueue);
	swap(_probeRing, rhs._probeRing);
	swap(_relays, rhs._relays);
	swap(_bootstraps, rhs._bootstraps);
	swap(_pendingProbe, rhs._pendingProbe);
	swap(_selfAddress, rhs._selfAddress);
	swap(_rngState, rhs._rngState);
	swap(_nextProbeAtMs, rhs._nextProbeAtMs);
	swap(_probeCursor, rhs._probeCursor);
	swap(_seqCounter, rhs._seqCounter);
	swap(_nextSuspicion, rhs._nextSuspicion);
	swap(_localHealthMultiplier, rhs._localHealthMultiplier);
	swap(_leaving, rhs._leaving);

	return *this;
}


uint64
TribeEngine::nextRandom() noexcept {
	_rngState += 0x9e3779b97f4a7c15ULL;
	auto z = _rngState;
	z      = (z ^ (z >> 30U)) * 0xbf58476d1ce4e5b9ULL;
	z      = (z ^ (z >> 27U)) * 0x94d049bb133111ebULL;

	return z ^ (z >> 31U);
}


uint64
TribeEngine::jitterDelayMs(uint64 baseMs) noexcept {
	if (baseMs <= 1U) {
		return baseMs;
	}
	// Equal jitter in [base/2, base] breaks synchronized retry storms while respecting configured ceilings.
	auto const half = baseMs / 2U;
	auto const span = (baseMs - half) + 1U;

	return half + (nextRandom() % span);
}


SeedToken
TribeEngine::generateToken() noexcept {
	SeedToken  token{};
	auto const lo = nextRandom();
	auto const hi = nextRandom();
	for (std::size_t i = 0; i < 8; ++i) {
		token.bytes[i]     = static_cast<byte>((lo >> (8U * i)) & 0xFFU);
		token.bytes[i + 8] = static_cast<byte>((hi >> (8U * i)) & 0xFFU);
	}

	return token;
}


uint64
TribeEngine::effectiveProbeIntervalMs() const noexcept {
	return static_cast<uint64>(_model.params().probeIntervalMs) * (1ULL + _localHealthMultiplier);
}


uint64
TribeEngine::effectiveAckTimeoutMs() const noexcept {
	return static_cast<uint64>(_model.params().ackTimeoutMs) * (1ULL + _localHealthMultiplier);
}


uint16
TribeEngine::gossipRetransmitLimit() const noexcept {
	auto const basis  = static_cast<double>(_model.params().maxPeers + 2U);
	auto const rounds = static_cast<uint32>(std::ceil(std::log2(basis)));
	auto const total  = _model.params().retransmitMult * ((rounds > 0U) ? rounds : 1U);

	return (total > 0U) ? static_cast<uint16>(total) : static_cast<uint16>(1);
}


TimestampMs
TribeEngine::computeSuspicionTimeoutMs(uint32 confirmations) const noexcept {
	auto const activeEst = static_cast<double>(_model.members().size() + 1U);
	auto const logN      = std::log10(activeEst);
	auto const scaleN    = (logN > 1.0) ? logN : 1.0;
	// Scale suspicion window with local health so stretched probe rounds do not expire healthy suspects.
	auto const lhmScale  = 1.0 + (0.5 * static_cast<double>(_localHealthMultiplier));
	auto const tMin      = static_cast<double>(_model.params().suspicionMult)
			* scaleN
			* static_cast<double>(_model.params().probeIntervalMs)
			* lhmScale;
	auto const tMax = static_cast<double>(_model.params().suspicionMaxMult) * tMin;

	auto const k = _model.params().suspicionConfirmations;
	if (confirmations == 0 || k == 0) {
		return static_cast<TimestampMs>(tMax);
	}

	auto const c       = (confirmations > k) ? k : confirmations;
	auto const ratio   = std::log(static_cast<double>(c + 1U)) / std::log(static_cast<double>(k + 1U));
	auto const reduced = tMax - ((tMax - tMin) * ratio);
	auto const clamped = (reduced > tMin) ? reduced : tMin;

	return static_cast<TimestampMs>(clamped);
}


void
TribeEngine::adjustLhm(int delta) noexcept {
	auto const cap = static_cast<int>(_model.params().maxLocalHealthMultiplier);
	auto       val = static_cast<int>(_localHealthMultiplier) + delta;
	if (val < 0) {
		val = 0;
	} else if (val > cap) {
		val = cap;
	}
	_localHealthMultiplier = static_cast<uint8>(val);
}


Optional<uint32>
TribeEngine::findTombstoneGeneration(NodeID id) const noexcept {
	for (auto const& entry : _tombstones) {
		if (entry.id == id) {
			return entry.incarnation;
		}
	}

	return none;
}


bool
TribeEngine::isTombstoned(NodeID id, uint32 gen) const noexcept {
	auto const tombGen = findTombstoneGeneration(id);

	return tombGen.isSome() && (*tombGen >= gen);
}


void
TribeEngine::recordTombstone(NodeID id, uint32 gen, TimestampMs nowMs) noexcept {
	auto const expiry = nowMs + _model.params().tombstoneTtlMs;

	for (auto& entry : _tombstones) {
		if (entry.id == id) {
			if (gen >= entry.incarnation) {
				entry.incarnation = gen;
				entry.expiresAtMs = expiry;
			}

			return;
		}
	}

	TombstoneEntry const record{.id = id, .incarnation = gen, .expiresAtMs = expiry};
	if (!_tombstones.full()) {
		static_cast<void>(_tombstones.emplace_back(record));

		return;
	}

	// Evict the tombstone closest to expiring.
	if (!_tombstones.empty()) {
		Vector<TombstoneEntry>::size_type oldestIdx = 0;
		for (Vector<TombstoneEntry>::size_type i = 1; i < _tombstones.size(); ++i) {
			if (_tombstones[i].expiresAtMs < _tombstones[oldestIdx].expiresAtMs) {
				oldestIdx = i;
			}
		}
		_tombstones.view()[oldestIdx] = record;
	}
}


void
TribeEngine::eraseTombstone(NodeID id, uint32 gen) noexcept {
	Vector<TombstoneEntry>::size_type idx = 0;
	while (idx < _tombstones.size()) {
		if (_tombstones[idx].id == id && _tombstones[idx].incarnation < gen) {
			swapPopVectorAt(_tombstones, idx);
		} else {
			++idx;
		}
	}
}


void
TribeEngine::pruneTombstones(TimestampMs nowMs) noexcept {
	Vector<TombstoneEntry>::size_type idx = 0;
	while (idx < _tombstones.size()) {
		if (nowMs >= _tombstones[idx].expiresAtMs) {
			swapPopVectorAt(_tombstones, idx);
		} else {
			++idx;
		}
	}
}


void
TribeEngine::emitTombstoneCatchup(Address const& dest,
								  NodeID targetId,
								  uint32 tombGen,
								  StepOutput& out) noexcept {
	GossipList catchup{};
	static_cast<void>(catchup.push_back(GossipItem{
			.kind = GossipKind::Dead,
			.node = NodeInfo{.id = targetId, .gen = tombGen},
			.from = _model.self().id,
	}));
	emitSend(out, dest, PingMessage{
			.seqNo    = 0,
			.origin   = _model.self(),
			.targetId = targetId,
			.gossip   = catchup,
			.sample   = {},
	});
}


void
TribeEngine::resetBootstrapBackoff(Address const& address, TimestampMs nowMs) noexcept {
	for (auto& entry : _bootstraps) {
		if (entry.address == address) {
			entry.backoffMs    = 0;
			entry.retryAfterMs = nowMs;
			break;
		}
	}
}


void
TribeEngine::scheduleBootstrapRetry(Address const& address, TimestampMs nowMs, bool resetDelay) noexcept {
	auto const baseDelay = (_model.params().seedRetryMs > 0U) ? _model.params().seedRetryMs : 500U;
	auto const capDelay  = (_model.params().maxBootstrapBackoffMs >= baseDelay)
			? _model.params().maxBootstrapBackoffMs
			: baseDelay;

	for (auto& entry : _bootstraps) {
		if (entry.address == address) {
			if (resetDelay || entry.backoffMs == 0U) {
				entry.backoffMs = baseDelay;
			} else {
				auto const doubled = static_cast<uint64>(entry.backoffMs) * 2ULL;
				entry.backoffMs    = (doubled > capDelay) ? capDelay : static_cast<uint32>(doubled);
			}
			entry.retryAfterMs = nowMs + jitterDelayMs(entry.backoffMs);
			break;
		}
	}
}


void
TribeEngine::enqueueGossip(GossipItem const& item) noexcept {
	auto const limit = gossipRetransmitLimit();

	for (auto& entry : _gossipQueue) {
		if (entry.item.node.id == item.node.id) {
			bool const supersedes = (item.node.gen > entry.item.node.gen)
					|| (item.node.gen == entry.item.node.gen
						&& gossipPrecedence(item.kind) > gossipPrecedence(entry.item.kind));
			if (supersedes) {
				entry.item    = item;
				entry.txCount = 0;
				entry.maxTx   = limit;
			}

			return;
		}
	}

	GossipQueueEntry const record{.item = item, .txCount = 0, .maxTx = limit};
	if (!_gossipQueue.full()) {
		static_cast<void>(_gossipQueue.emplace_back(record));

		return;
	}

	// Evict the entry that has already been transmitted the most times.
	if (!_gossipQueue.empty()) {
		Vector<GossipQueueEntry>::size_type mostTxIdx = 0;
		for (Vector<GossipQueueEntry>::size_type i = 1; i < _gossipQueue.size(); ++i) {
			if (_gossipQueue[i].txCount > _gossipQueue[mostTxIdx].txCount) {
				mostTxIdx = i;
			}
		}
		_gossipQueue.view()[mostTxIdx] = record;
	}
}


GossipList
TribeEngine::packGossip(Optional<NodeID> buddyTarget) noexcept {
	GossipList packed{};

	// Track which queue indices have been selected for this datagram.
	InplaceVector<Vector<GossipQueueEntry>::size_type, Gossip::MaxGossipPerPacket> chosen{};

	// Lifeguard Buddy System: if buddyTarget is currently Suspected, always piggyback a
	// Suspect rumor directly to it (even after the rumor has aged out of _gossipQueue)
	// so the suspected peer can immediately refute with a higher incarnation.
	if (buddyTarget) {
		bool foundInQueue = false;
		for (Vector<GossipQueueEntry>::size_type i = 0; i < _gossipQueue.size(); ++i) {
			auto const& e = _gossipQueue[i];
			if (e.item.node.id == *buddyTarget && e.item.kind == GossipKind::Suspect) {
				static_cast<void>(chosen.push_back(i));
				static_cast<void>(packed.push_back(e.item));
				foundInQueue = true;
				break;
			}
		}

		if (!foundInQueue) {
			if (auto const peer = _model.findMember(*buddyTarget); peer && TribeModel::isSuspected(*peer)) {
				static_cast<void>(packed.push_back(GossipItem{
						.kind = GossipKind::Suspect,
						.node = NodeInfo{.id = *buddyTarget, .gen = (*peer).generation},
						.from = _model.self().id,
				}));
			}
		}
	}

	if (_gossipQueue.empty()) {
		return packed;
	}

	// Fill remaining slots in ascending txCount order (fewest-transmissions-first).
	while (!packed.full()) {
		Optional<Vector<GossipQueueEntry>::size_type> bestIdx{none};
		for (Vector<GossipQueueEntry>::size_type i = 0; i < _gossipQueue.size(); ++i) {
			if (chosen.contains(i)) {
				continue;
			}
			if (bestIdx.isNone() || _gossipQueue[i].txCount < _gossipQueue[*bestIdx].txCount) {
				bestIdx = i;
			}
		}
		if (!bestIdx) {
			break;
		}
		static_cast<void>(chosen.push_back(*bestIdx));
		static_cast<void>(packed.push_back(_gossipQueue[*bestIdx].item));
	}

	// Increment txCount for selected entries, then prune exhausted entries.
	for (auto const idx : chosen) {
		_gossipQueue.view()[idx].txCount += 1U;
	}

	Vector<GossipQueueEntry>::size_type i = 0;
	while (i < _gossipQueue.size()) {
		if (_gossipQueue[i].txCount >= _gossipQueue[i].maxTx) {
			swapPopVectorAt(_gossipQueue, i);
		} else {
			++i;
		}
	}

	return packed;
}


SampleList
TribeEngine::packSample(Optional<NodeID> excludeId,
						bool preferActive,
						InplaceVector<Address, Gossip::MaxSamplesPerPacket>* outSentSeeds) noexcept {
	SampleList out{};
	auto const rate = _model.params().samplingRate;
	if (rate == 0) {
		return out;
	}

	auto const maxCount = (rate < Gossip::MaxSamplesPerPacket)
			? static_cast<std::size_t>(rate)
			: Gossip::MaxSamplesPerPacket;

	auto const containsAddress = [&out](Address const& addr) noexcept {
		for (auto const& s : out) {
			if (s.address == addr) {
				return true;
			}
		}

		return false;
	};

	auto const appendActive = [&](std::size_t limit) noexcept {
		auto const members = _model.members();
		auto const count   = members.size();
		if (count == 0 || out.size() >= limit) {
			return;
		}
		auto const start = static_cast<ArrayView<MemberEntry const>::size_type>(nextRandom() % count);
		for (ArrayView<MemberEntry const>::size_type offset = 0;
			 offset < count && out.size() < limit;
			 ++offset) {
			auto const& entry = members[(start + offset) % count];
			if (!TribeModel::isAlive(entry.peer) || entry.peer.address.empty()) {
				continue;
			}
			if (excludeId && entry.id == *excludeId) {
				continue;
			}
			if (containsAddress(entry.peer.address)) {
				continue;
			}
			static_cast<void>(out.push_back(PeerSample{
					.node    = NodeInfo{.id = entry.id, .gen = entry.peer.generation},
					.address = entry.peer.address,
					.age     = 0,
			}));
		}
	};

	auto const appendPassive = [&](std::size_t limit) noexcept {
		auto const seeds     = _model.seeds();
		auto const seedCount = seeds.size();
		if (seedCount == 0 || out.size() >= limit) {
			return;
		}
		auto const start = static_cast<ArrayView<SeedEntry const>::size_type>(nextRandom() % seedCount);
		for (ArrayView<SeedEntry const>::size_type offset = 0;
			 offset < seedCount && out.size() < limit;
			 ++offset) {
			auto const& entry = seeds[(start + offset) % seedCount];
			if (entry.seed.rejected || entry.seed.knownId.isNone() || entry.address.empty()) {
				continue;
			}
			if (excludeId && *entry.seed.knownId == *excludeId) {
				continue;
			}
			if (containsAddress(entry.address)) {
				continue;
			}

			auto const nextAge = (entry.seed.age < 0xFFFFU)
					? static_cast<uint16>(entry.seed.age + 1U)
					: static_cast<uint16>(0xFFFFU);
			if (out.push_back(PeerSample{
					.node    = NodeInfo{.id = *entry.seed.knownId, .gen = 0},
					.address = entry.address,
					.age     = nextAge,
			}).isOk() && outSentSeeds && !outSentSeeds->full()) {
				static_cast<void>(outSentSeeds->push_back(entry.address));
			}
		}
	};

	if (preferActive) {
		appendActive(maxCount);
		appendPassive(maxCount);
	} else {
		// Cyclon-style mix: 1 fresh active peer + up to (maxCount - 1) passive seeds for cluster-wide mixing.
		auto const activeBudget = (maxCount > 1U) ? 1U : maxCount;
		appendActive(activeBudget);
		appendPassive(maxCount);
		appendActive(maxCount);
	}

	return out;
}


void
TribeEngine::mergeSamples(SampleList const& samples,
						  TimestampMs nowMs,
						  InplaceVector<Address, Gossip::MaxSamplesPerPacket> const* swapVictims) noexcept {
	if (!_model.params().isPromiscuous) {
		return;
	}

	InplaceVector<Address, Gossip::MaxSamplesPerPacket>::size_type victimIdx = 0;

	for (auto const& sample : samples) {
		if (sample.node.id == _model.self().id || sample.address.empty()) {
			continue;
		}
		if (!_selfAddress.empty() && sample.address == _selfAddress) {
			continue;
		}
		if (_model.findMember(sample.node.id).isSome()) {
			continue;
		}
		if (isTombstoned(sample.node.id, sample.node.gen)) {
			continue;
		}

		auto const nextAge = (sample.age < 0xFFFFU) ? static_cast<uint16>(sample.age + 1U) : sample.age;
		Address    victim{};
		if (swapVictims && victimIdx < swapVictims->size()) {
			victim = (*swapVictims)[victimIdx++];
		}
		static_cast<void>(_model.replaceSeed(victim, sample.address, generateToken(), sample.node.id, nextAge, nowMs));
	}
}


void
TribeEngine::rebuildProbeRing() noexcept {
	_probeRing.clear();
	_probeCursor = 0;

	for (auto const& entry : _model.members()) {
		if (TribeModel::isDead(entry.peer)) {
			continue;
		}
		if (!_probeRing.full()) {
			static_cast<void>(_probeRing.push_back(entry.id));
		}
	}

	// Fisher-Yates shuffle with deterministic PRNG (SWIM Section 4.3).
	auto const count = _probeRing.size();
	if (count > 1) {
		for (auto i = count - 1; i > 0; --i) {
			auto const j = static_cast<Vector<NodeID>::size_type>(nextRandom() % (i + 1));
			using std::swap;
			swap(_probeRing.view()[i], _probeRing.view()[j]);
		}
	}
}


Optional<MemberEntry&>
TribeEngine::leastAskedSuspect() noexcept {
	Optional<MemberEntry&> chosen{none};
	if (_nextSuspicion.isNone()) {
		return chosen;
	}

	for (auto& entry : _model.members()) {
		if (!TribeModel::isSuspected(entry.peer)) {
			continue;
		}
		if (!chosen) {
			chosen = Optional<MemberEntry&>{entry};
			continue;
		}
		auto const& suspicion = entry.peer.suspicion;
		auto const& best      = (*chosen).peer.suspicion;
		if (suspicion.timesAsked < best.timesAsked
			|| (suspicion.timesAsked == best.timesAsked && suspicion.deadlineMs < best.deadlineMs)) {
			chosen = Optional<MemberEntry&>{entry};
		}
	}

	return chosen;
}


void
TribeEngine::remindSuspects(StepOutput& out) noexcept {
	for (uint32 i = 0; i < MaxRemindersPerProbe; ++i) {
		auto suspect = leastAskedSuspect();
		if (!suspect || (_pendingProbe.active && _pendingProbe.targetId == (*suspect).id)) {
			return;
		}

		// No need to wait for the Ack: this tells of the suspicion, so the answer has a higher incarnation. Other rumors
		// would be wasted on a peer that may be dead.
		(*suspect).peer.suspicion.timesAsked += 1U;
		GossipList accusation{};
		static_cast<void>(accusation.push_back(GossipItem{
				.kind = GossipKind::Suspect,
				.node = NodeInfo{.id = (*suspect).id, .gen = (*suspect).peer.generation},
				.from = _model.self().id,
		}));
		emitSend(out, (*suspect).peer.address, PingMessage{
				.seqNo    = ++_seqCounter,
				.origin   = _model.self(),
				.targetId = (*suspect).id,
				.gossip   = accusation,
				.sample   = {},
		});
	}
}


Optional<NodeID>
TribeEngine::nextProbeTarget() noexcept {
	if (_model.members().empty()) {
		return none;
	}

	// A healthy suspect refutes when it is asked. With a large view, its turn in the ring comes too late.
	if (auto suspect = leastAskedSuspect(); suspect && (*suspect).peer.suspicion.timesAsked == 0) {
		(*suspect).peer.suspicion.timesAsked += 1U;

		return (*suspect).id;
	}

	for (int attempt = 0; attempt < 2; ++attempt) {
		if (_probeCursor >= _probeRing.size()) {
			rebuildProbeRing();
		}

		while (_probeCursor < _probeRing.size()) {
			auto const candidate = _probeRing[_probeCursor++];
			auto const maybePeer = _model.findMember(candidate);
			if (maybePeer && !TribeModel::isDead(*maybePeer)) {
				return candidate;
			}
		}
	}

	return none;
}


void
TribeEngine::markPeerSuspected(NodeID id, NodeID accuserId, TimestampMs nowMs, StepOutput& out) noexcept {
	auto maybePeer = _model.findMember(id);
	if (!maybePeer) {
		return;
	}

	auto& peer = *maybePeer;
	if (TribeModel::isDead(peer)) {
		return;
	}

	if (TribeModel::isAlive(peer)) {
		// Ringpop flap dampening: bump score if transitioning again within flapDecayMs.
		if (peer.lastStateChangeMs > 0 && nowMs >= peer.lastStateChangeMs
			&& (nowMs - peer.lastStateChangeMs) < _model.params().flapDecayMs
			&& peer.flapScore < 0xFFFFU) {
			peer.flapScore += 1U;
		}

		peer.liveness.state = Peer::State::Suspected;
		peer.lastStateChangeMs = nowMs;
		peer.suspicion.reset();
		peer.suspicion.startedAtMs = nowMs;
		if (accuserId != _model.self().id && accuserId != NodeID{0}) {
			static_cast<void>(peer.suspicion.addConfirmer(accuserId));
		}

		auto const confirmations = static_cast<uint32>(peer.suspicion.confirmers.size());
		peer.suspicion.deadlineMs = nowMs + computeSuspicionTimeoutMs(confirmations);
		noteSuspicion(id, peer.suspicion.deadlineMs);

		emitEvent(out, PeerSuspected{
				.node          = NodeInfo{.id = id, .gen = peer.generation},
				.confirmations = confirmations,
		});

		return;
	}

	// Already Suspected: either our own probe also failed, or an independent confirmer corroborated it.
	if (accuserId != NodeID{0} && peer.suspicion.addConfirmer(accuserId)) {
		auto const confirmations = static_cast<uint32>(peer.suspicion.confirmers.size());
		auto const newDeadline   = peer.suspicion.startedAtMs + computeSuspicionTimeoutMs(confirmations);
		if (newDeadline < peer.suspicion.deadlineMs) {
			peer.suspicion.deadlineMs = newDeadline;
			noteSuspicion(id, newDeadline);
		}
		emitEvent(out, PeerSuspected{
				.node          = NodeInfo{.id = id, .gen = peer.generation},
				.confirmations = confirmations,
		});
	}
}


void
TribeEngine::suspectAfterProbe(NodeID id, TimestampMs nowMs, StepOutput& out) noexcept {
	markPeerSuspected(id, _model.self().id, nowMs, out);

	auto const peer = _model.findMember(id);
	if (!peer || !TribeModel::isSuspected(*peer)) {
		return;
	}
	// Only who found it tells others. If all who hear of it did, a suspicion that was refuted would start anew at each
	// peer that missed the refutation, and hardly end in a large view.
	enqueueGossip(GossipItem{
			.kind = GossipKind::Suspect,
			.node = NodeInfo{.id = id, .gen = (*peer).generation},
			.from = _model.self().id,
	});
}


void
TribeEngine::answerFor(GossipItem const& rumor) noexcept {
	auto const peer = _model.findMember(rumor.node.id);
	if (!peer || !TribeModel::isAlive(*peer) || (*peer).generation <= rumor.node.gen) {
		return;
	}
	// The peer itself chose this incarnation. A higher one would make its own next refutation look old.
	enqueueGossip(GossipItem{
			.kind    = GossipKind::Alive,
			.node    = NodeInfo{.id = rumor.node.id, .gen = (*peer).generation},
			.from    = _model.self().id,
			.address = (*peer).address,
	});
}


void
TribeEngine::markPeerDeadOrLeft(NodeID id,
								uint32 gen,
								bool voluntaryLeave,
								TimestampMs nowMs,
								StepOutput& out) noexcept {
	if (id == _model.self().id) {
		return;
	}

	auto const maybePeer = _model.findMember(id);
	if (maybePeer && (*maybePeer).generation > gen) {
		return;
	}

	recordTombstone(id, gen, nowMs);
	_model.forgetSeedById(id);
	if (!maybePeer) {
		// Only those who hold a peer pass on that it is gone. If everybody did, the news would start anew
		// each time it is heard, and never end.
		return;
	}

	enqueueGossip(GossipItem{
			.kind = voluntaryLeave ? GossipKind::Left : GossipKind::Dead,
			.node = NodeInfo{.id = id, .gen = gen},
			.from = _model.self().id,
	});

	auto const peerAddress = (*maybePeer).address;
	_model.forgetSeed(peerAddress);

	if (_pendingProbe.active && _pendingProbe.targetId == id) {
		_pendingProbe.active = false;
	}

	if (voluntaryLeave) {
		emitEvent(out, PeerLeft{.node = NodeInfo{.id = id, .gen = gen}});
	} else {
		emitEvent(out, PeerDead{.node = NodeInfo{.id = id, .gen = gen}});
	}

	_model.forgetPeer(id);
	scheduleBootstrapRetry(peerAddress, nowMs, true);
	emitEvent(out, PeerRemoved{.id = id});
}


void
TribeEngine::applyGossip(GossipList const& gossip,
						 TimestampMs nowMs,
						 StepOutput& out) noexcept {
	for (auto const& item : gossip) {
		// Buddy / Self-Refutation: if someone suspects or declares us dead at >= our incarnation, refute!
		if (item.node.id == _model.self().id) {
			if (item.kind == GossipKind::Suspect || item.kind == GossipKind::Dead) {
				bool const isNews = item.node.gen >= _model.self().gen;
				if (isNews) {
					_model.bumpSelfGeneration(item.node.gen);
					adjustLhm(1);  // Lifeguard: being suspected signals local slowness.
				}
				// Who still talks about an earlier incarnation has missed the refutation: tell them again. This starts
				// nothing anew while the news is still in the queue.
				enqueueGossip(GossipItem{
						.kind    = GossipKind::Alive,
						.node    = _model.self(),
						.from    = _model.self().id,
						.address = _selfAddress,
				});
				if (isNews) {
					emitEvent(out, SelfRefuted{.newIncarnation = _model.self().gen});
				}
			}
			continue;
		}

		if (item.kind == GossipKind::Suspect || item.kind == GossipKind::Dead) {
			answerFor(item);
		}

		switch (item.kind) {
		case GossipKind::Alive: {
			if (isTombstoned(item.node.id, item.node.gen)) {
				break;
			}

			auto maybePeer = _model.findMember(item.node.id);
			if (maybePeer) {
				auto& peer = *maybePeer;
				if (item.node.gen > peer.generation) {
					bool const wasSuspected = TribeModel::isSuspected(peer);
					peer.generation         = item.node.gen;
					if (!item.address.empty()) {
						_model.updatePeerAddress(item.node, item.address);
					}
					peer.liveness.state       = Peer::State::Alive;
					peer.liveness.ttl         = _model.params().ttl;
					peer.liveness.probability = Peer::CertainlyAlive;
					peer.suspicion.reset();
					peer.lastHeardMs          = nowMs;
					peer.lastStateChangeMs    = nowMs;

					enqueueGossip(item);
					if (wasSuspected) {
						emitEvent(out, PeerRefuted{.node = item.node});
					}
				}
			} else if (_model.params().isPromiscuous && !item.address.empty()
					   && (_selfAddress.empty() || item.address != _selfAddress)) {
				// Partial-view discovery: record newly learned live cluster peers in passive seeds.
				static_cast<void>(_model.addSeed(item.address, generateToken(), item.node.id, 1, nowMs));
			}
		} break;

		case GossipKind::Suspect: {
			if (isTombstoned(item.node.id, item.node.gen)) {
				break;
			}

			auto maybePeer = _model.findMember(item.node.id);
			if (!maybePeer) {
				break;
			}

			if (item.node.gen >= (*maybePeer).generation) {
				if (item.node.gen > (*maybePeer).generation) {
					(*maybePeer).generation = item.node.gen;
				}
				auto const accuser = (item.from != NodeID{0}) ? item.from : _model.self().id;
				markPeerSuspected(item.node.id, accuser, nowMs, out);
			}
		} break;

		case GossipKind::Dead:
			markPeerDeadOrLeft(item.node.id, item.node.gen, false, nowMs, out);
			break;

		case GossipKind::Left:
			markPeerDeadOrLeft(item.node.id, item.node.gen, true, nowMs, out);
			break;
		}
	}
}


void
TribeEngine::releasePeer(NodeID id, StepOutput& out) noexcept {
	if (_pendingProbe.active && _pendingProbe.targetId == id) {
		_pendingProbe.active = false;
	}
	_model.forgetPeer(id);
	emitEvent(out, PeerRemoved{.id = id});
}


Address
TribeEngine::pickRandomAliveMemberAddress(Optional<NodeID> excludeId) noexcept {
	auto const members = _model.members();
	auto const count   = members.size();
	if (count == 0) {
		return {};
	}

	auto const start = static_cast<ArrayView<MemberEntry const>::size_type>(nextRandom() % count);
	for (ArrayView<MemberEntry const>::size_type offset = 0; offset < count; ++offset) {
		auto const& entry = members[(start + offset) % count];
		if (!TribeModel::isAlive(entry.peer) || entry.peer.address.empty()) {
			continue;
		}
		if (excludeId && entry.id == *excludeId) {
			continue;
		}

		return entry.peer.address;
	}

	return {};
}


Optional<PeerSample>
TribeEngine::splitEdgeFor(Address const& newcomer, TimestampMs nowMs, StepOutput& out) noexcept {
	auto const& params = _model.params();
	if (params.effectiveTargetPeers() >= params.maxPeers) {
		// The released peer would drop below its target, and take a place from somebody else in turn.
		return none;
	}

	auto const members = _model.members();
	auto const count   = members.size();
	auto const start   = static_cast<ArrayView<MemberEntry const>::size_type>(nextRandom() % count);

	// Prefer releasing an established peer (lastHeardMs < nowMs) so a freshly accepted peer's
	// ConnectResponseAck does not race with its Disconnect on the wire.
	for (int pass = 0; pass < 2; ++pass) {
		for (ArrayView<MemberEntry const>::size_type offset = 0; offset < count; ++offset) {
			auto const& entry = members[(start + offset) % count];
			if (!TribeModel::isAlive(entry.peer)) {
				continue;  // Keep watching suspects, and offer the newcomer only good peers.
			}
			if (pass == 0 && entry.peer.lastHeardMs >= nowMs) {
				continue;
			}

			PeerSample const released{
					.node    = NodeInfo{.id = entry.id, .gen = entry.peer.generation},
					.address = entry.peer.address,
					.age     = 0,
			};
			emitSend(out, released.address, DisconnectMessage{.nodeInfo = _model.self(), .altAddress = newcomer});
			releasePeer(released.node.id, out);

			return released;
		}
	}

	return none;
}


void
TribeEngine::handleConnectRequest(ConnectRequest const& req,
								  Address const& srcAddress,
								  SenderTrust trust,
								  TimestampMs nowMs,
								  StepOutput& out) noexcept {
	if (_leaving || req.nodeInfo.id == _model.self().id) {
		return;
	}

	if (trust != SenderTrust::ClusterMember) {
		emitSend(out, srcAddress,
				 ConnectResponseRejected{.reason = makeError(TribeError::Unauthorized, "Unauthorized")});

		return;
	}

	if (auto const tombGen = findTombstoneGeneration(req.nodeInfo.id); tombGen && *tombGen >= req.nodeInfo.gen) {
		// Authenticated direct rejoin colliding with an active tombstone: send back the tombstone
		// incarnation as a Dead rumor so the restarting peer bumps self.gen = *tombGen + 1.
		emitTombstoneCatchup(srcAddress, req.nodeInfo.id, *tombGen, out);

		return;
	}

	auto const maybeMember          = _model.findMember(req.nodeInfo.id);
	auto const existingMember       = maybeMember.isSome();

	Optional<PeerSample> released{none};
	if (!existingMember && _model.params().allowedToJoin && _model.membersFull()) {
		released = splitEdgeFor(srcAddress, nowMs, out);
	}

	// A member that asks again has missed our answer.
	if (existingMember || (_model.params().allowedToJoin && !_model.membersFull())) {
		bool const wasEmpty = _model.members().empty();
		if (auto res = _model.addPeer(srcAddress, req.nodeInfo, nowMs); !res) {
			return;
		}
		eraseTombstone(req.nodeInfo.id, req.nodeInfo.gen);
		_model.forgetSeed(srcAddress);
		resetBootstrapBackoff(srcAddress, nowMs);
		if (wasEmpty) {
			_nextProbeAtMs = nowMs + jitterDelayMs(effectiveProbeIntervalMs());
		}

		if (!existingMember) {
			emitEvent(out, PeerJoined{.node = req.nodeInfo, .address = srcAddress});
			enqueueGossip(GossipItem{
					.kind    = GossipKind::Alive,
					.node    = req.nodeInfo,
					.from    = _model.self().id,
					.address = srcAddress,
			});
		}

		auto sample = packSample(req.nodeInfo.id, true);
		if (released) {
			// The newcomer takes the other half of the split edge as well.
			if (sample.full()) {
				sample.pop_back();
			}
			static_cast<void>(sample.push_back(*released));
		}
		emitSend(out, srcAddress, ConnectResponseAck{
				.token     = req.token,
				.self      = _model.self(),
				.peerCount = static_cast<uint32>(_model.members().size()),
				.capacity  = _model.params().maxPeers,
				.sample    = sample,
		});

		return;
	}

	auto const reason = _model.params().allowedToJoin
			? makeError(TribeError::Overloaded, "Site is overloaded")
			: makeError(TribeError::Forbidden, "Forbidden");

	auto const maybeAlt = _model.params().allowedRedirect ? _model.findRedirectAddress() : Optional<Address>{none};
	if (maybeAlt) {
		emitSend(out, srcAddress, ConnectResponseRedirect{.altAddress = *maybeAlt, .reason = reason});
	} else {
		emitSend(out, srcAddress, ConnectResponseRejected{.reason = reason});
	}
}


void
TribeEngine::handleConnectAck(ConnectResponseAck const& ack,
							  Address const& srcAddress,
							  TimestampMs nowMs,
							  StepOutput& out) noexcept {
	if (_leaving || ack.self.id == _model.self().id) {
		return;
	}

	Optional<Address> matchedSeed{none};
	if (auto const byAddr = _model.findSeed(srcAddress); byAddr) {
		if ((*byAddr).token.view() == ack.token) {
			matchedSeed = srcAddress;
		}
	} else {
		matchedSeed = _model.findSeedByToken(ack.token);
	}

	if (!matchedSeed) {
		return;
	}

	if (auto const tombGen = findTombstoneGeneration(ack.self.id); tombGen && *tombGen >= ack.self.gen) {
		// Remote peer restarted with a generation <= our active tombstone: notify it so it bumps
		// its incarnation and converges cluster-wide on the next retry.
		emitTombstoneCatchup(srcAddress, ack.self.id, *tombGen, out);

		return;
	}

	auto const alreadyMember = _model.findMember(ack.self.id).isSome();
	bool const wasEmpty      = _model.members().empty();
	if (auto res = _model.addPeer(*matchedSeed, ack.self, nowMs); res) {
		eraseTombstone(ack.self.id, ack.self.gen);
		_model.forgetSeed(*matchedSeed);
		resetBootstrapBackoff(*matchedSeed, nowMs);
		if (auto peer = _model.findMember(ack.self.id); peer) {
			(*peer).peerCount = ack.peerCount;
			(*peer).capacity  = ack.capacity;
		}
		if (wasEmpty) {
			_nextProbeAtMs = nowMs + jitterDelayMs(effectiveProbeIntervalMs());
		}
		if (!alreadyMember) {
			emitEvent(out, PeerJoined{.node = ack.self, .address = *matchedSeed});
		}
	} else if (!alreadyMember && _model.membersFull()) {
		// Our active view filled up while ConnectRequest was in flight: tell the remote peer so it
		// does not keep a one-sided link to us.
		_model.forgetSeed(*matchedSeed);
		scheduleBootstrapRetry(*matchedSeed, nowMs);
		auto alt = pickRandomAliveMemberAddress(ack.self.id);
		if (alt.empty()) {
			alt = !_selfAddress.empty() ? _selfAddress : srcAddress;
		}
		emitSend(out, srcAddress, DisconnectMessage{
				.nodeInfo   = _model.self(),
				.altAddress = alt,
		});
	}

	mergeSamples(ack.sample, nowMs);
}


void
TribeEngine::handleConnectRedirect(ConnectResponseRedirect const& redir,
								   Address const& srcAddress,
								   TimestampMs nowMs) noexcept {
	if (_model.findSeed(srcAddress).isNone()) {
		return;
	}

	_model.markSeedRejected(srcAddress);
	scheduleBootstrapRetry(srcAddress, nowMs);

	if (_model.params().isPromiscuous && !redir.altAddress.empty() && redir.altAddress != srcAddress
		&& (_selfAddress.empty() || redir.altAddress != _selfAddress)) {
		static_cast<void>(_model.addSeed(redir.altAddress, generateToken(), none, 0, nowMs));
	}
}


void
TribeEngine::handleConnectRejected(Address const& srcAddress, TimestampMs nowMs) noexcept {
	if (_model.findSeed(srcAddress).isSome()) {
		_model.markSeedRejected(srcAddress);
		scheduleBootstrapRetry(srcAddress, nowMs);
	}
}


void
TribeEngine::handlePing(PingMessage const& ping,
						Address const& srcAddress,
						TimestampMs nowMs,
						StepOutput& out) noexcept {
	if (_leaving || ping.origin.id == _model.self().id) {
		return;
	}

	if (ping.targetId != _model.self().id && ping.targetId != NodeID{0}) {
		return;
	}

	auto maybeMember = _model.findMember(ping.origin.id);
	bool const isKnownMember = maybeMember.isSome();

	// Fellow cluster members outside of our active view receive an Ack WITHOUT modifying that view.
	if (isKnownMember) {
		auto& peer = *maybeMember;
		peer.lastHeardMs = nowMs;
		if (ping.origin.gen > peer.generation) {
			bool const wasSuspected = TribeModel::isSuspected(peer);
			peer.generation         = ping.origin.gen;
			peer.liveness.state     = Peer::State::Alive;
			peer.liveness.ttl       = _model.params().ttl;
			peer.liveness.probability = Peer::CertainlyAlive;
			peer.suspicion.reset();
			peer.lastStateChangeMs  = nowMs;
			if (wasSuspected) {
				emitEvent(out, PeerRefuted{.node = ping.origin});
			}
		}
	}

	applyGossip(ping.gossip, nowMs, out);
	mergeSamples(ping.sample, nowMs);

	auto const buddyHint = isKnownMember ? Optional<NodeID>{ping.origin.id} : Optional<NodeID>{none};
	emitSend(out, srcAddress, AckMessage{
			.seqNo     = ping.seqNo,
			.responder = _model.self(),
			.gossip    = packGossip(buddyHint),
			.sample    = packSample(ping.origin.id),
	});

	// Repair one-sided links without mutating our own active view: direct member probes carry
	// piggybacked samples (whereas indirect relay pings and tombstone catch-ups send empty samples).
	// Telling a non-member direct prober to Disconnect heals asymmetry left by lost Disconnects or partitions.
	if (!isKnownMember && ping.seqNo != 0U && !ping.sample.empty()) {
		auto alt = pickRandomAliveMemberAddress(ping.origin.id);
		if (alt.empty()) {
			alt = !_selfAddress.empty() ? _selfAddress : srcAddress;
		}
		emitSend(out, srcAddress, DisconnectMessage{
				.nodeInfo   = _model.self(),
				.altAddress = alt,
		});
	}
}


void
TribeEngine::handlePingRequest(PingRequestMessage const& req,
							   Address const& srcAddress,
							   TimestampMs nowMs,
							   StepOutput& out) noexcept {
	if (_leaving || req.origin.id == _model.self().id || req.targetId == _model.self().id) {
		return;
	}
	if (req.targetAddress.empty()) {
		return;
	}

	applyGossip(req.gossip, nowMs, out);

	if (_relays.full()) {
		// Tell the originator we could not relay so it does not blame its own network and raise LHM.
		emitSend(out, srcAddress, NackMessage{.seqNo = req.seqNo, .targetId = req.targetId});

		return;
	}

	auto const localSeq = ++_seqCounter;
	static_cast<void>(_relays.emplace_back(PendingRelay{
			.originSeqNo   = req.seqNo,
			.localSeqNo    = localSeq,
			.originAddress = srcAddress,
			.targetId      = req.targetId,
			.deadlineMs    = nowMs + effectiveAckTimeoutMs(),
	}));

	emitSend(out, req.targetAddress, PingMessage{
			.seqNo    = localSeq,
			.origin   = _model.self(),
			.targetId = req.targetId,
			.gossip   = packGossip(req.targetId),
			.sample   = {},
	});
}


void
TribeEngine::handleAck(AckMessage const& ack,
					   TimestampMs nowMs,
					   StepOutput& out) noexcept {
	if (_leaving || ack.responder.id == _model.self().id) {
		return;
	}

	// 1. Check if this Ack satisfies an in-flight relay PingReq we forwarded for another node.
	for (InplaceVector<PendingRelay, MaxPendingRelays>::size_type i = 0; i < _relays.size(); ++i) {
		auto const& relay = _relays[i];
		if (relay.localSeqNo == ack.seqNo && relay.targetId == ack.responder.id) {
			emitSend(out, relay.originAddress, AckMessage{
					.seqNo     = relay.originSeqNo,
					.responder = ack.responder,
					.gossip    = packGossip(),
					.sample    = {},
			});

			auto const lastIdx = _relays.size() - 1;
			if (i != lastIdx) {
				using std::swap;
				swap(_relays.view()[i], _relays.view()[lastIdx]);
			}
			_relays.pop_back();
			break;
		}
	}

	// 2. Check if this Ack satisfies our own in-flight direct or indirect probe.
	bool                                                   matchedLocalProbe = false;
	InplaceVector<Address, Gossip::MaxSamplesPerPacket>    sentSamples{};
	if (_pendingProbe.active && _pendingProbe.seqNo == ack.seqNo && _pendingProbe.targetId == ack.responder.id) {
		matchedLocalProbe    = true;
		sentSamples          = _pendingProbe.sentSamples;
		_pendingProbe.active = false;
		_pendingProbe.sentSamples.clear();
		adjustLhm(-1);  // Lifeguard: successful probe improves local health.
	}

	auto maybePeer = _model.findMember(ack.responder.id);
	if (maybePeer) {
		auto& peer = *maybePeer;
		peer.lastHeardMs = nowMs;

		if (matchedLocalProbe || ack.responder.gen > peer.generation) {
			bool const wasSuspected = TribeModel::isSuspected(peer);
			if (ack.responder.gen > peer.generation) {
				peer.generation = ack.responder.gen;
			}
			peer.liveness.state       = Peer::State::Alive;
			peer.liveness.ttl         = _model.params().ttl;
			peer.liveness.probability = Peer::CertainlyAlive;
			peer.suspicion.reset();
			peer.lastStateChangeMs    = nowMs;

			if (wasSuspected) {
				emitEvent(out, PeerRefuted{.node = NodeInfo{.id = ack.responder.id, .gen = peer.generation}});
			}
		}
	}

	applyGossip(ack.gossip, nowMs, out);
	mergeSamples(ack.sample, nowMs, matchedLocalProbe ? &sentSamples : nullptr);
}


void
TribeEngine::handleNack(NackMessage const& nack) noexcept {
	if (_pendingProbe.active && _pendingProbe.indirectPhase
		&& _pendingProbe.seqNo == nack.seqNo && _pendingProbe.targetId == nack.targetId) {
		_pendingProbe.nacksReceived += 1U;
	}
}


void
TribeEngine::handleLeave(LeaveMessage const& leaveMsg, TimestampMs nowMs, StepOutput& out) noexcept {
	if (leaveMsg.nodeInfo.id == _model.self().id) {
		return;
	}

	markPeerDeadOrLeft(leaveMsg.nodeInfo.id, leaveMsg.nodeInfo.gen, true, nowMs, out);
}


void
TribeEngine::handleDisconnect(DisconnectMessage const& msg,
							  Address const& srcAddress,
							  TimestampMs nowMs,
							  StepOutput& out) noexcept {
	auto const maybePeer = _model.findMember(msg.nodeInfo.id);
	if (_leaving || !maybePeer || (*maybePeer).generation > msg.nodeInfo.gen) {
		return;
	}

	releasePeer(msg.nodeInfo.id, out);
	scheduleBootstrapRetry(srcAddress, nowMs, true);

	if (_model.params().isPromiscuous && !msg.altAddress.empty() && msg.altAddress != srcAddress
		&& (_selfAddress.empty() || msg.altAddress != _selfAddress)) {
		static_cast<void>(_model.addSeed(msg.altAddress, generateToken(), none, 0, nowMs));
	}
}


void
TribeEngine::handleBroadcast(BroadcastMessage const& bcast,
							 Address const& srcAddress,
							 TimestampMs nowMs) noexcept {
	if (!_model.params().isPromiscuous || bcast.nodeInfo.id == _model.self().id) {
		return;
	}
	if (isTombstoned(bcast.nodeInfo.id, bcast.nodeInfo.gen)) {
		return;
	}

	if (auto maybePeer = _model.findMember(bcast.nodeInfo.id); maybePeer) {
		if (bcast.nodeInfo.gen >= (*maybePeer).generation) {
			_model.updatePeerGeneration(bcast.nodeInfo.id, bcast.nodeInfo.gen, _model.params().ttl, nowMs);
		}

		return;
	}

	if (!srcAddress.empty() && (_selfAddress.empty() || srcAddress != _selfAddress)) {
		static_cast<void>(_model.addSeed(srcAddress, generateToken(), bcast.nodeInfo.id, 0, nowMs));
	}
}


void
TribeEngine::advancePendingProbe(TimestampMs nowMs, StepOutput& out) noexcept {
	if (!_pendingProbe.active || nowMs < _pendingProbe.deadlineMs) {
		return;
	}

	if (!_pendingProbe.indirectPhase) {
		// Direct probe timed out: select up to indirectProbeCount healthy helpers for PingReq.
		auto const k       = _model.params().indirectProbeCount;
		auto const members = _model.members();
		auto const count   = members.size();
		uint32     sent    = 0;

		if (k > 0 && count > 1) {
			auto const start = static_cast<ArrayView<MemberEntry const>::size_type>(nextRandom() % count);
			for (ArrayView<MemberEntry const>::size_type offset = 0; offset < count && sent < k; ++offset) {
				auto const& helper = members[(start + offset) % count];
				if (helper.id == _pendingProbe.targetId || !TribeModel::isHealthy(helper.peer)) {
					continue;
				}

				emitSend(out, helper.peer.address, PingRequestMessage{
						.seqNo         = _pendingProbe.seqNo,
						.origin        = _model.self(),
						.targetId      = _pendingProbe.targetId,
						.targetAddress = _pendingProbe.targetAddress,
						.gossip        = packGossip(),
				});
				++sent;
			}
		}

		if (sent > 0) {
			_pendingProbe.indirectPhase    = true;
			_pendingProbe.helpersContacted = sent;
			_pendingProbe.nacksReceived    = 0;
			_pendingProbe.deadlineMs       = nowMs + (effectiveAckTimeoutMs() * 2U);

			return;
		}

		// No helpers available: direct timeout directly triggers suspicion and LHM bump.
		auto const failedTarget = _pendingProbe.targetId;
		_pendingProbe.active    = false;
		adjustLhm(1);
		suspectAfterProbe(failedTarget, nowMs, out);

		return;
	}

	// Indirect probe window expired with no Ack.
	auto const failedTarget = _pendingProbe.targetId;
	bool const missedNacks  = _pendingProbe.nacksReceived < _pendingProbe.helpersContacted;
	_pendingProbe.active    = false;

	if (missedNacks) {
		adjustLhm(1);  // Lifeguard: missing expected NACKs implies local health degradation.
	}
	suspectAfterProbe(failedTarget, nowMs, out);
}


void
TribeEngine::advancePendingRelays(TimestampMs nowMs, StepOutput& out) noexcept {
	InplaceVector<PendingRelay, MaxPendingRelays>::size_type i = 0;
	while (i < _relays.size()) {
		if (nowMs >= _relays[i].deadlineMs) {
			emitSend(out, _relays[i].originAddress, NackMessage{
					.seqNo    = _relays[i].originSeqNo,
					.targetId = _relays[i].targetId,
			});

			auto const lastIdx = _relays.size() - 1;
			if (i != lastIdx) {
				using std::swap;
				swap(_relays.view()[i], _relays.view()[lastIdx]);
			}
			_relays.pop_back();
		} else {
			++i;
		}
	}
}


void
TribeEngine::noteSuspicion(NodeID id, TimestampMs deadlineMs) noexcept {
	if (_nextSuspicion.isNone() || deadlineMs < (*_nextSuspicion).deadlineMs) {
		_nextSuspicion = SuspicionDeadline{.id = id, .deadlineMs = deadlineMs};
	}
}


void
TribeEngine::refreshNextSuspicion() noexcept {
	if (_nextSuspicion.isNone()) {
		return;
	}

	auto const& known = *_nextSuspicion;
	if (auto const peer = _model.findMember(known.id);
		peer && TribeModel::isSuspected(*peer) && (*peer).suspicion.deadlineMs == known.deadlineMs) {
		return;
	}

	// That suspect was refuted or is gone. Only now is it necessary to look at all members.
	_nextSuspicion = none;
	for (auto const& entry : _model.members()) {
		if (TribeModel::isSuspected(entry.peer)) {
			noteSuspicion(entry.id, entry.peer.suspicion.deadlineMs);
		}
	}
}


void
TribeEngine::advanceSuspicions(TimestampMs nowMs, StepOutput& out) noexcept {
	if (_nextSuspicion.isNone() || nowMs < (*_nextSuspicion).deadlineMs) {
		return;
	}

	// Collect expired suspected peers first so forgetting peers does not invalidate iteration.
	InplaceVector<NodeInfo, StepOutput::MaxEvents> expired{};
	for (auto const& entry : _model.members()) {
		if (TribeModel::isSuspected(entry.peer) && nowMs >= entry.peer.suspicion.deadlineMs) {
			if (!expired.full()) {
				static_cast<void>(expired.push_back(NodeInfo{.id = entry.id, .gen = entry.peer.generation}));
			}
		}
	}

	for (auto const& deadNode : expired) {
		markPeerDeadOrLeft(deadNode.id, deadNode.gen, false, nowMs, out);
	}
}


uint32
TribeEngine::countRequestsUnderWay(TimestampMs nowMs) const noexcept {
	uint32 count = 0;
	for (auto const& entry : _model.seeds()) {
		if (entry.seed.isAwaited(nowMs)) {
			++count;
		}
	}

	return count;
}


void
TribeEngine::advanceSeedJoins(TimestampMs nowMs, StepOutput& out) noexcept {
	// Proactively connect from passive seeds only up to targetPeers (preserving headroom up to maxPeers).
	if (_model.members().size() >= _model.params().effectiveTargetPeers()) {
		return;
	}

	// Prune exhausted seeds BEFORE emitting ConnectRequests so borrowed SeedToken views stay stable.
	InplaceVector<Address, 16> exhaustedSeeds{};
	for (auto const& entry : _model.seeds()) {
		if (!entry.seed.rejected && entry.seed.ttl == 0 && nowMs >= entry.seed.retryAfterMs) {
			if (!exhaustedSeeds.full()) {
				static_cast<void>(exhaustedSeeds.push_back(entry.address));
			}
		}
	}
	for (auto const& addr : exhaustedSeeds) {
		_model.forgetSeed(addr);
		scheduleBootstrapRetry(addr, nowMs);
	}

	// Re-queue persistent bootstrap endpoints whose backoff elapsed (zero work when >= targetPeers).
	for (auto const& boot : _bootstraps) {
		if (nowMs < boot.retryAfterMs || _model.isActiveMemberAddress(boot.address)) {
			continue;
		}
		if (auto existing = _model.findSeed(boot.address); existing) {
			if (!(*existing).rejected) {
				continue;
			}
			_model.forgetSeed(boot.address);
		}
		if (_model.addSeed(boot.address, generateToken(), none, 0, nowMs).isOk()) {
			if (boot.backoffMs > 0U) {
				if (auto inserted = _model.findSeed(boot.address); inserted) {
					(*inserted).ttl = 1U;
				}
			}
		} else {
			// No place in the seed table now. Without a new time, the deadline would stay in the past.
			scheduleBootstrapRetry(boot.address, nowMs);
		}
	}

	// Ensure no unqueued bootstrap leaves a stale deadline <= nowMs (e.g., if evicted from _seeds).
	for (auto const& boot : _bootstraps) {
		if (nowMs < boot.retryAfterMs || _model.isActiveMemberAddress(boot.address)) {
			continue;
		}
		auto const existing = _model.findSeed(boot.address);
		if (existing.isNone() || (*existing).rejected) {
			scheduleBootstrapRetry(boot.address, nowMs);
		}
	}

	auto const sampleLimit = (_model.params().samplingRate > 0U) ? _model.params().samplingRate : 1U;
	uint32     sent        = 0;

	// Each request can add a peer. Without counting those under way, a node asks for more in every tick until the first
	// answers arrive, and then has to refuse most of them.
	auto const members  = static_cast<uint32>(_model.members().size());
	auto const underWay = countRequestsUnderWay(nowMs);
	auto const target   = _model.params().effectiveTargetPeers();
	auto const wanted   = (members + underWay < target) ? target - members - underWay : 0U;
	// Who does not keep up gets no more until it answers. Otherwise answers come so late that all is asked twice.
	auto const most     = std::max(_model.params().maxJoinsUnderWay, 1U);
	auto const room     = (underWay < most) ? most - underWay : 0U;
	auto const limit    = std::min({wanted, room, sampleLimit});

	for (auto& entry : _model.seeds()) {
		if (entry.seed.rejected || entry.seed.ttl == 0 || nowMs < entry.seed.retryAfterMs) {
			continue;
		}
		if (sent >= limit || out.directives.full()) {
			entry.seed.asked        = false;
			entry.seed.retryAfterMs = nowMs + jitterDelayMs(_model.params().seedRetryMs);
			continue;
		}

		emitSend(out, entry.address, ConnectRequest{
				.nodeInfo = _model.self(),
				.token    = entry.seed.token.view(),
				.auth     = {},
		});

		entry.seed.asked        = true;
		entry.seed.ttl         -= 1U;
		entry.seed.retryAfterMs = nowMs + jitterDelayMs(_model.params().seedRetryMs);
		++sent;
	}
}


void
TribeEngine::startNextProbe(TimestampMs nowMs, StepOutput& out) noexcept {
	if (_pendingProbe.active || nowMs < _nextProbeAtMs || _model.members().empty()) {
		return;
	}

	// Cyclon aging round: every probe cycle ages passive seeds so fresh samples displace stale entries.
	_model.ageSeeds();

	auto const maybeTargetId = nextProbeTarget();
	if (!maybeTargetId) {
		return;
	}

	auto const maybePeer = _model.findMember(*maybeTargetId);
	if (!maybePeer) {
		return;
	}

	auto const seq = ++_seqCounter;
	_pendingProbe  = PendingProbe{
			.active        = true,
			.indirectPhase = false,
			.seqNo         = seq,
			.targetId      = *maybeTargetId,
			.targetAddress = (*maybePeer).address,
			.deadlineMs    = nowMs + effectiveAckTimeoutMs(),
	};
	_nextProbeAtMs = nowMs + effectiveProbeIntervalMs();

	auto const sample = packSample(*maybeTargetId, false, &_pendingProbe.sentSamples);
	emitSend(out, (*maybePeer).address, PingMessage{
			.seqNo    = seq,
			.origin   = _model.self(),
			.targetId = *maybeTargetId,
			.gossip   = packGossip(*maybeTargetId),
			.sample   = sample,
	});
	// What made a healthy peer a suspect, such as an overload, may have lost the probe of it as well.
	remindSuspects(out);
}


Result<void, Error>
TribeEngine::addSeed(Address const& address, TimestampMs nowMs) noexcept {
	return _model.addSeed(address, generateToken(), none, 0, nowMs);
}


Result<void, Error>
TribeEngine::addBootstrap(Address const& address, TimestampMs nowMs) noexcept {
	if (address.empty()) {
		return makeError(TribeError::InvalidAddress, "TribeEngine::addBootstrap");
	}
	if (!_selfAddress.empty() && address == _selfAddress) {
		return Ok();
	}

	bool found = false;
	for (auto const& entry : _bootstraps) {
		if (entry.address == address) {
			found = true;
			break;
		}
	}

	if (!found) {
		if (_bootstraps.full()) {
			return makeError(TribeError::CapacityExceeded, "TribeEngine::addBootstrap");
		}
		static_cast<void>(_bootstraps.emplace_back(BootstrapEntry{
				.address      = address,
				.retryAfterMs = nowMs,
				.backoffMs    = 0,
		}));
	}

	if (!_model.isActiveMemberAddress(address)) {
		static_cast<void>(_model.addSeed(address, generateToken(), none, 0, nowMs));
	}

	return Ok();
}


Optional<TimestampMs>
TribeEngine::nextDeadlineMs() const noexcept {
	if (_leaving) {
		return none;
	}

	Optional<TimestampMs> next{none};

	if (_pendingProbe.active) {
		updateMinDeadline(next, _pendingProbe.deadlineMs);
	}

	for (auto const& relay : _relays) {
		updateMinDeadline(next, relay.deadlineMs);
	}

	if (_nextSuspicion.isSome()) {
		updateMinDeadline(next, (*_nextSuspicion).deadlineMs);
	}

	// The next probe can not start before the current one ends, even if its time has come.
	if (!_pendingProbe.active && !_model.members().empty()) {
		updateMinDeadline(next, _nextProbeAtMs);
	}

	if (_model.members().size() < _model.params().effectiveTargetPeers()) {
		for (auto const& entry : _model.seeds()) {
			if (!entry.seed.rejected) {
				updateMinDeadline(next, entry.seed.retryAfterMs);
			}
		}

		for (auto const& boot : _bootstraps) {
			if (_model.isActiveMemberAddress(boot.address)) {
				continue;
			}
			auto const existing = _model.findSeed(boot.address);
			if (existing.isNone() || (*existing).rejected) {
				updateMinDeadline(next, boot.retryAfterMs);
			}
		}
	}

	return next;
}


Result<StepOutput, Error>
TribeEngine::onMessage(TimestampMs nowMs,
					   Address const& srcAddress,
					   Message const& message,
					   SenderTrust trust) noexcept {
	StepOutput out{};

	// An id or an address proves nothing: anybody can write those of a member into a datagram.
	// Handle all untrusted traffic before touching any engine state (including tombstone pruning).
	if (trust != SenderTrust::ClusterMember) {
		if (auto const* req = std::get_if<ConnectRequest>(&message);
			req && !_leaving && req->nodeInfo.id != _model.self().id) {
			emitSend(out, srcAddress,
					 ConnectResponseRejected{.reason = makeError(TribeError::Unauthorized, "Unauthorized")});
		}

		return Ok(mv(out));
	}

	pruneTombstones(nowMs);

	struct Visitor {
		TribeEngine&   engine;
		Address const& src;
		SenderTrust    senderTrust;
		TimestampMs    now;
		StepOutput&    output;

		void operator() (ConnectRequest const& m) const noexcept {
			engine.handleConnectRequest(m, src, senderTrust, now, output);
		}
		void operator() (ConnectResponseAck const& m) const noexcept {
			engine.handleConnectAck(m, src, now, output);
		}
		void operator() (ConnectResponseRedirect const& m) const noexcept {
			engine.handleConnectRedirect(m, src, now);
		}
		void operator() (ConnectResponseRejected const&) const noexcept {
			engine.handleConnectRejected(src, now);
		}
		void operator() (PingMessage const& m) const noexcept {
			engine.handlePing(m, src, now, output);
		}
		void operator() (PingRequestMessage const& m) const noexcept {
			engine.handlePingRequest(m, src, now, output);
		}
		void operator() (AckMessage const& m) const noexcept {
			engine.handleAck(m, now, output);
		}
		void operator() (NackMessage const& m) const noexcept {
			engine.handleNack(m);
		}
		void operator() (LeaveMessage const& m) const noexcept {
			engine.handleLeave(m, now, output);
		}
		void operator() (DisconnectMessage const& m) const noexcept {
			engine.handleDisconnect(m, src, now, output);
		}
		void operator() (BroadcastMessage const& m) const noexcept {
			engine.handleBroadcast(m, src, now);
		}
	};

	std::visit(Visitor{*this, srcAddress, trust, nowMs, out}, message);
	refreshNextSuspicion();

	return Ok(mv(out));
}


Result<StepOutput, Error>
TribeEngine::onTick(TimestampMs nowMs) noexcept {
	StepOutput out{};
	if (_leaving) {
		return Ok(mv(out));
	}

	pruneTombstones(nowMs);
	advancePendingRelays(nowMs, out);
	advancePendingProbe(nowMs, out);
	advanceSuspicions(nowMs, out);
	advanceSeedJoins(nowMs, out);
	startNextProbe(nowMs, out);
	refreshNextSuspicion();

	return Ok(mv(out));
}


Result<StepOutput, Error>
TribeEngine::leave(TimestampMs /*nowMs*/) noexcept {
	StepOutput out{};
	_leaving             = true;
	_pendingProbe.active = false;
	_relays.clear();

	enqueueGossip(GossipItem{
			.kind = GossipKind::Left,
			.node = _model.self(),
			.from = _model.self().id,
	});

	for (auto const& entry : _model.members()) {
		if (TribeModel::isDead(entry.peer)) {
			continue;
		}
		emitSend(out, entry.peer.address, LeaveMessage{.nodeInfo = _model.self()});
	}

	return Ok(mv(out));
}


Result<TribeEngine, Error>
makeTribeEngine(MemoryManager& memManager,
				NodeInfo self,
				Address selfAddress,
				MembershipSettings const& settings,
				uint64 rngSeed) noexcept {
	auto maybeModel = makeTribeModel(memManager, self, settings);
	if (!maybeModel) {
		return maybeModel.moveError();
	}

	auto maybeTombstones = makeVector<TombstoneEntry>(memManager, settings.maxTombstones);
	if (!maybeTombstones) {
		return maybeTombstones.moveError();
	}

	auto maybeGossip = makeVector<GossipQueueEntry>(memManager, settings.maxGossipEntries);
	if (!maybeGossip) {
		return maybeGossip.moveError();
	}

	auto maybeRing = makeVector<NodeID>(memManager, settings.maxPeers);
	if (!maybeRing) {
		return maybeRing.moveError();
	}

	return Ok(TribeEngine{
			maybeModel.moveResult(),
			selfAddress,
			maybeTombstones.moveResult(),
			maybeGossip.moveResult(),
			maybeRing.moveResult(),
			rngSeed,
	});
}


Result<TribeEngine, Error>
makeTribeEngine(NodeInfo self,
				Address selfAddress,
				MembershipSettings const& settings,
				uint64 rngSeed) noexcept {
	return makeTribeEngine(getSystemHeapMemoryManager(), self, selfAddress, settings, rngSeed);
}

}  // End of namespace tribe
