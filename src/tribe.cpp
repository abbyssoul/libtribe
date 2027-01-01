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
#include <limits>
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
	if (dest.empty()) {
		return;
	}
	if (out.directives.full()) {
		out.lost += 1U;
		return;
	}
	static_cast<void>(out.directives.emplace_back(SendDatagram{.destination = dest, .message = mv(msg)}));
}

void
emitEvent(StepOutput& out, MembershipEvent&& ev) noexcept {
	if (out.events.full()) {
		out.lost += 1U;
		return;
	}
	static_cast<void>(out.events.emplace_back(mv(ev)));
}

/// True if the message was sent after @p stamp, or if nobody has checked when it was sent.
bool
isLaterThan(Optional<uint64> sentAt, uint64 stamp) noexcept {
	return !sentAt || *sentAt > stamp;
}

/// An address that says "any of mine", which no other node can use.
bool
isReachable(Address const& address) noexcept {
	auto const bytes = address.addressBytes();

	return !address.empty() && std::any_of(bytes.begin(), bytes.end(), [](byte value) noexcept { return value != 0; });
}

/// The generation that the sender of a message claims for itself, if the message has one.
Optional<uint64>
generationOfSender(Message const& message) noexcept {
	struct Visitor {
		Optional<uint64> operator() (ConnectRequest const& m) const noexcept { return m.nodeInfo.gen; }
		Optional<uint64> operator() (ConnectResponseAck const& m) const noexcept { return m.self.gen; }
		Optional<uint64> operator() (ConnectResponseRedirect const&) const noexcept { return none; }
		Optional<uint64> operator() (ConnectResponseRejected const&) const noexcept { return none; }
		Optional<uint64> operator() (PingMessage const& m) const noexcept { return m.origin.gen; }
		Optional<uint64> operator() (PingRequestMessage const& m) const noexcept { return m.origin.gen; }
		Optional<uint64> operator() (AckMessage const& m) const noexcept { return m.responder.gen; }
		Optional<uint64> operator() (RelayedAckMessage const& m) const noexcept { return m.responder.gen; }
		Optional<uint64> operator() (NackMessage const&) const noexcept { return none; }
		Optional<uint64> operator() (LeaveMessage const& m) const noexcept { return m.nodeInfo.gen; }
		Optional<uint64> operator() (DisconnectMessage const& m) const noexcept { return m.nodeInfo.gen; }
		Optional<uint64> operator() (BroadcastMessage const& m) const noexcept { return m.nodeInfo.gen; }
	};

	return std::visit(Visitor{}, message);
}

/// Helpers to ask for each probe.
uint32
helpersPerProbe(MembershipSettings const& params) noexcept {
	return std::min(params.indirectProbeCount, static_cast<uint32>(PendingProbe::MaxHelpers));
}

/// Enough for one probe, in tenths of an ask.
uint32
mostAsks(MembershipSettings const& params) noexcept {
	return 10U * helpersPerProbe(params);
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
						 Vector<Address>&& bootstraps,
						 uint64 rngSeed) noexcept
	: _model{mv(model)}
	, _tombstones{mv(tombstones)}
	, _gossipQueue{mv(gossipQueue)}
	, _probeRing{mv(probeRing)}
	, _bootstraps{mv(bootstraps)}
	, _selfAddress{selfAddress}
	, _rngState{(rngSeed == 0) ? 0x9e3779b97f4a7c15ULL : rngSeed}
	, _asksLeft{mostAsks(_model.params())}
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
	swap(_asking, rhs._asking);
	swap(_splits, rhs._splits);
	swap(_pendingProbe, rhs._pendingProbe);
	swap(_selfAddress, rhs._selfAddress);
	swap(_rngState, rhs._rngState);
	swap(_nextProbeAtMs, rhs._nextProbeAtMs);
	swap(_probeCursor, rhs._probeCursor);
	swap(_seqCounter, rhs._seqCounter);
	swap(_nextSuspicion, rhs._nextSuspicion);
	swap(_localHealthMultiplier, rhs._localHealthMultiplier);
	swap(_asksLeft, rhs._asksLeft);
	swap(_leaving, rhs._leaving);
	swap(_hasFilled, rhs._hasFilled);
	swap(_farewell, rhs._farewell);
	swap(_ownAddresses, rhs._ownAddresses);
	swap(_clock, rhs._clock);
	swap(_counters, rhs._counters);

	return *this;
}


void
TribeEngine::setClock(TimestampMs nowMs, uint64 wallMs) noexcept {
	_clock = wallMs - nowMs;  // May wrap if the clock says 1970: isFromFuture() adds the same again.

	if (_model.members().empty() && isFromFuture(_model.self().gen, nowMs)) {
		_model.restartSelfGeneration(wallMs);
	}
}


bool
TribeEngine::isFromFuture(uint64 gen, TimestampMs nowMs) const noexcept {
	if (!_clock) {
		// Nothing can follow the highest one, so its owner could never refute a claim with it.
		return gen == std::numeric_limits<uint64>::max();
	}
	auto const wallMs = *_clock + nowMs;

	return gen > wallMs && gen - wallMs > _model.params().maxClockSkewMs;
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
	return nextRandom();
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


Optional<uint64>
TribeEngine::findTombstoneGeneration(NodeID id) const noexcept {
	for (auto const& entry : _tombstones) {
		if (entry.id == id) {
			return entry.incarnation;
		}
	}

	return none;
}


bool
TribeEngine::isTombstoned(NodeID id, uint64 gen) const noexcept {
	auto const tombGen = findTombstoneGeneration(id);

	return tombGen.isSome() && (*tombGen >= gen);
}


void
TribeEngine::recordTombstone(NodeID id, uint64 gen, TimestampMs nowMs) noexcept {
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
TribeEngine::eraseTombstone(NodeID id, uint64 gen) noexcept {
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
								  uint64 tombGen,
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


bool
TribeEngine::isBootstrap(Address const& address) const noexcept {
	return _bootstraps.view().contains(address);
}


void
TribeEngine::askBootstrapSoon(TimestampMs nowMs) noexcept {
	_asking.backoffMs = 0;
	auto const soon   = nowMs + jitterDelayMs(_model.params().seedRetryMs);
	if (soon < _asking.nextAtMs) {
		_asking.nextAtMs = soon;
	}
}


void
TribeEngine::noteNewPeer(bool wasEmpty, TimestampMs nowMs) noexcept {
	if (wasEmpty) {
		_hasFilled     = false;
		_nextProbeAtMs = nowMs + jitterDelayMs(effectiveProbeIntervalMs());
		// The first peer tells of others. Entry points are for those who know nobody.
		_asking.backoffMs = 0;
		_asking.nextAtMs  = nowMs + jitterDelayMs(longestBootstrapBackoffMs());
		scheduleCheck(nowMs);
	}
	_hasFilled = _hasFilled || _model.members().size() >= _model.params().effectiveTargetPeers();
}


uint32
TribeEngine::longestBootstrapBackoffMs() const noexcept {
	return std::max({_model.params().maxBootstrapBackoffMs, _model.params().seedRetryMs, 1U});
}


void
TribeEngine::askBootstraps(uint32 wanted, TimestampMs nowMs, StepOutput& out) noexcept {
	auto const count = _bootstraps.size();
	InplaceVector<Address, StepOutput::MaxDirectives> chosen{};
	for (Vector<Address>::size_type tried = 0; tried < count && chosen.size() < wanted && !chosen.full(); ++tried) {
		_asking.cursor      = (_asking.cursor + 1U) % count;
		auto const& address = _bootstraps[_asking.cursor];
		if (_model.isActiveMemberAddress(address)) {
			continue;
		}
		if (auto const seed = _model.findSeed(address); seed) {
			if ((*seed).isAwaited(nowMs)) {
				continue;
			}
			_model.forgetSeed(address);
		}
		if (_model.addSeed(address, generateToken(), none, 0, nowMs).isOk()) {
			(*_model.findSeed(address)).ttl = 1U;  // Then it is the turn of another one.
			static_cast<void>(chosen.push_back(address));
		}
	}

	for (auto& entry : _model.seeds()) {
		if (chosen.contains(entry.address)) {
			sendConnectRequest(entry, nowMs, out);
		}
	}
}


void
TribeEngine::advanceBootstraps(TimestampMs nowMs, StepOutput& out) noexcept {
	if (_bootstraps.empty() || nowMs < _asking.nextAtMs) {
		return;
	}

	// One at a time: if all newcomers asked all entry points, each would have to handle every join of the cluster.
	// A young cluster is different: there, those who know one entry point only would become a cluster of their own.
	askBootstraps(_asking.all ? static_cast<uint32>(_bootstraps.size()) : 1U, nowMs, out);
	_asking.all = false;

	auto const longest = longestBootstrapBackoffMs();
	if (_model.members().empty()) {
		auto const doubled = static_cast<uint64>(_asking.backoffMs) * 2U;
		auto const next    = std::max<uint64>({doubled, _model.params().seedRetryMs, 1U});
		_asking.backoffMs  = static_cast<uint32>(std::min<uint64>(next, longest));
	} else {
		_asking.backoffMs = longest;
	}
	_asking.nextAtMs = nowMs + jitterDelayMs(_asking.backoffMs);
}


void
TribeEngine::scheduleCheck(TimestampMs nowMs) noexcept {
	// At any time within the interval: nodes that started together should not come back together.
	_asking.nextCheckAtMs = nowMs + 1U + (nextRandom() % std::max(_model.params().bootstrapCheckMs, 1U));
}


bool
TribeEngine::isCheckWanted() const noexcept {
	return _model.params().bootstrapCheckMs > 0U && !_bootstraps.empty() && !_model.members().empty();
}


void
TribeEngine::advanceCheck(TimestampMs nowMs, StepOutput& out) noexcept {
	if (!isCheckWanted()) {
		return;
	}

	if (nowMs >= _asking.nextCheckAtMs && !out.directives.full()) {
		scheduleCheck(nowMs);
		// Its answer names some peers, and costs the entry point no place in its view: a link to it would soon be gone.
		for (Vector<Address>::size_type tried = 0; tried < _bootstraps.size(); ++tried) {
			_asking.cursor      = (_asking.cursor + 1U) % _bootstraps.size();
			auto const& address = _bootstraps[_asking.cursor];
			if (_model.isActiveMemberAddress(address)) {
				continue;
			}
			_asking.checkSeqNo = ++_seqCounter;
			emitSend(out, address, PingMessage{
					.seqNo    = _asking.checkSeqNo,
					.origin   = _model.self(),
					.targetId = NodeID{0},
					.gossip   = {},
					.sample   = {},
			});
			break;
		}
	}

	for (auto& entry : _model.seeds()) {
		if (entry.seed.isCheck && !entry.seed.rejected && entry.seed.ttl > 0 && nowMs >= entry.seed.retryAfterMs) {
			sendConnectRequest(entry, nowMs, out);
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
		_counters.rumorsDisplaced += 1U;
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
		if (isFromFuture(sample.node.gen, nowMs)) {
			_counters.fromFuture += 1U;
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
	for (uint32 i = 0; i < MaxRemindersPerProbe && !out.directives.full(); ++i) {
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

		_counters.suspected += 1U;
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
TribeEngine::noteOtherHolders(NodeID id, SampleList const& sample, TimestampMs nowMs) noexcept {
	auto const peer = _model.findMember(id);
	if (!peer || !_model.params().isPromiscuous) {
		return;
	}

	auto& holders = (*peer).otherHolders;
	for (auto const& named : sample) {
		// Links have two sides, so its peers hold it. Without an incarnation, it is only a candidate that it heard of.
		if (named.node.gen == 0U || named.node.id == _model.self().id || named.address.empty()
			|| isFromFuture(named.node.gen, nowMs) || holders.contains(named.address)) {
			continue;
		}
		if (holders.full()) {
			// Links change, so the newest is worth more than any of the others.
			holders.view()[nextRandom() % holders.size()] = named.address;
		} else {
			static_cast<void>(holders.push_back(named.address));
		}
	}
}


void
TribeEngine::tellOtherHolders(Peer const& peer, GossipItem const& news, StepOutput& out) noexcept {
	if (_leaving || !_hasFilled || _localHealthMultiplier > 0U) {
		return;
	}

	GossipList gossip{};
	static_cast<void>(gossip.push_back(news));
	for (auto const& address : peer.otherHolders) {
		if (out.directives.size() >= MaxDirectivesWithNews) {
			return;
		}
		emitSend(out, address, PingMessage{
				.seqNo    = ++_seqCounter,
				.origin   = _model.self(),
				.targetId = NodeID{0},
				.gossip   = gossip,
				.sample   = {},
		});
	}
}


void
TribeEngine::suspectAfterProbe(NodeID id, TimestampMs nowMs, StepOutput& out) noexcept {
	auto const before = _model.findMember(id);
	bool const isNews = before && TribeModel::isAlive(*before);
	_counters.probesFailed += 1U;
	markPeerSuspected(id, _model.self().id, nowMs, out);

	auto const peer = _model.findMember(id);
	if (!peer || !TribeModel::isSuspected(*peer)) {
		return;
	}
	// Only who found it tells others. If all who hear of it did, a suspicion that was refuted would start anew at each
	// peer that missed the refutation, and hardly end in a large view.
	GossipItem const suspicion{
			.kind = GossipKind::Suspect,
			.node = NodeInfo{.id = id, .gen = (*peer).generation},
			.from = _model.self().id,
	};
	enqueueGossip(suspicion);
	if (isNews) {
		tellOtherHolders(*peer, suspicion, out);
	}
}


void
TribeEngine::answerFor(GossipItem const& rumor, Peer const& peer) noexcept {
	if (!TribeModel::isAlive(peer) || peer.generation <= rumor.node.gen) {
		return;
	}
	// The peer itself chose this incarnation. A higher one would make its own next refutation look old.
	enqueueGossip(GossipItem{
			.kind    = GossipKind::Alive,
			.node    = NodeInfo{.id = rumor.node.id, .gen = peer.generation},
			.from    = _model.self().id,
			.address = peer.address,
	});
}


void
TribeEngine::markPeerDeadOrLeft(NodeID id,
								uint64 gen,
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

	GossipItem const news{
			.kind = voluntaryLeave ? GossipKind::Left : GossipKind::Dead,
			.node = NodeInfo{.id = id, .gen = gen},
			.from = _model.self().id,
	};
	enqueueGossip(news);
	// This ends as well: each holder forgets the peer, so it tells others only once.
	tellOtherHolders(*maybePeer, news, out);

	auto const peerAddress = (*maybePeer).address;
	_model.forgetSeed(peerAddress);

	if (_pendingProbe.active && _pendingProbe.targetId == id) {
		_pendingProbe.active = false;
	}

	if (voluntaryLeave) {
		_counters.left += 1U;
		emitEvent(out, PeerLeft{.node = NodeInfo{.id = id, .gen = gen}});
	} else {
		_counters.died += 1U;
		emitEvent(out, PeerDead{.node = NodeInfo{.id = id, .gen = gen}});
	}

	_model.forgetPeer(id);
	if (_model.members().empty() || isBootstrap(peerAddress)) {
		askBootstrapSoon(nowMs);
	}
	emitEvent(out, PeerRemoved{.id = id});
}


bool
TribeEngine::isDeathDoubtful(Peer const& peer, TimestampMs nowMs) const noexcept {
	// With a view like ours, nobody is declared dead sooner than this after its last answer. So a peer that was heard
	// since is no old death. In large views peers are heard rarely, but there this is longer as well.
	auto const shortest = computeSuspicionTimeoutMs(_model.params().suspicionConfirmations);

	// Who is slow may have missed the refutation, and so may those who told it.
	return _localHealthMultiplier > 0U || nowMs < peer.lastHeardMs + shortest;
}


void
TribeEngine::hearOfDeath(GossipItem const& rumor, TimestampMs nowMs, StepOutput& out) noexcept {
	auto maybePeer = _model.findMember(rumor.node.id);
	if (!maybePeer || rumor.node.gen < (*maybePeer).generation || !isDeathDoubtful(*maybePeer, nowMs)) {
		markPeerDeadOrLeft(rumor.node.id, rumor.node.gen, false, nowMs, out);
		return;
	}

	// Suspects are asked first, and a healthy one refutes. This one gets less time than others.
	auto& peer      = *maybePeer;
	peer.generation = rumor.node.gen;
	markPeerSuspected(rumor.node.id, (rumor.from != NodeID{0}) ? rumor.from : _model.self().id, nowMs, out);
	auto const deadline = nowMs + (RoundsToCheckADeath * effectiveProbeIntervalMs());
	if (deadline < peer.suspicion.deadlineMs) {
		peer.suspicion.deadlineMs = deadline;
		noteSuspicion(rumor.node.id, deadline);
	}
}


void
TribeEngine::applyGossip(GossipList const& gossip,
						 TimestampMs nowMs,
						 StepOutput& out) noexcept {
	for (auto const& item : gossip) {
		if (isFromFuture(item.node.gen, nowMs)) {
			_counters.fromFuture += 1U;
			continue;
		}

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
					_counters.selfRefuted += 1U;
					emitEvent(out, SelfRefuted{.newIncarnation = _model.self().gen});
				}
			}
			continue;
		}

		if (item.kind == GossipKind::Suspect || item.kind == GossipKind::Dead) {
			if (auto const peer = _model.findMember(item.node.id); peer) {
				answerFor(item, *peer);
			} else if (item.kind == GossipKind::Suspect) {
				continue;  // Most rumors are about peers of others
			}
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
						_counters.refuted += 1U;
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
			hearOfDeath(item, nowMs, out);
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
	_counters.released += 1U;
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


bool
TribeEngine::mayEdgeBeSplit(TimestampMs nowMs) noexcept {
	auto const perSecond = static_cast<uint64>(_model.params().maxSplitsPerSecond);
	if (perSecond == 0U) {
		return true;
	}

	// In thousandths, so that nothing is lost between requests that come fast.
	auto const elapsed = std::min<uint64>(nowMs - std::min(nowMs, _splits.atMs), 1000U);
	_splits.left       = std::min(_splits.left + (elapsed * perSecond), perSecond * 1000U);
	_splits.atMs       = nowMs;
	if (_splits.left < 1000U) {
		return false;
	}
	_splits.left -= 1000U;

	return true;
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
			emitSend(out, released.address, DisconnectMessage{
					.nodeInfo   = _model.self(),
					.to         = released.node.id,
					.altAddress = newcomer,
			});
			releasePeer(released.node.id, out);

			return released;
		}
	}

	return none;
}


void
TribeEngine::handleConnectRequest(ConnectRequest const& req,
								  Address const& srcAddress,
								  TimestampMs nowMs,
								  Stamp stamp,
								  StepOutput& out) noexcept {
	if (_leaving || req.nodeInfo.id == _model.self().id) {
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
	if (existingMember && !isLaterThan(stamp, (*maybeMember).linkedStamp)) {
		return;  // The request that made this link, or an older one
	}

	Optional<PeerSample> released{none};
	if (!existingMember && _model.params().allowedToJoin && _model.membersFull()
		&& mayEdgeBeSplit(nowMs)) {
		released = splitEdgeFor(srcAddress, nowMs, out);
	}

	// A member that asks again has missed our answer.
	if (existingMember || (_model.params().allowedToJoin && !_model.membersFull())) {
		bool const wasEmpty = _model.members().empty();
		if (auto res = _model.addPeer(srcAddress, req.nodeInfo, nowMs); !res) {
			return;
		}
		noteLink(req.nodeInfo.id, stamp);
		eraseTombstone(req.nodeInfo.id, req.nodeInfo.gen);
		_model.forgetSeed(srcAddress);
		noteNewPeer(wasEmpty, nowMs);

		if (!existingMember) {
			_counters.joined += 1U;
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
				.to        = req.nodeInfo.id,
				.peerCount = static_cast<uint32>(_model.members().size()),
				.capacity  = _model.params().maxPeers,
				.sample    = sample,
		});

		return;
	}

	_counters.joinsSentOn += 1U;
	auto const reason = _model.params().allowedToJoin ? JoinRefusal::Overloaded : JoinRefusal::Forbidden;

	auto maybeAlt = _model.params().allowedRedirect ? _model.findRedirectAddress() : Optional<Address>{none};
	if (maybeAlt && _model.params().maxSplitsPerSecond > 0U) {
		// Always the best one would have to take all of them.
		if (auto const other = pickRandomAliveMemberAddress(req.nodeInfo.id); !other.empty()) {
			maybeAlt = other;
		}
	}
	if (maybeAlt) {
		emitSend(out, srcAddress, ConnectResponseRedirect{
				.from       = _model.self().id,
				.to         = req.nodeInfo.id,
				.token      = req.token,
				.altAddress = *maybeAlt,
				.reason     = reason,
		});
	} else {
		emitSend(out, srcAddress, ConnectResponseRejected{
				.from   = _model.self().id,
				.to     = req.nodeInfo.id,
				.token  = req.token,
				.reason = reason,
		});
	}
}


void
TribeEngine::handleConnectAck(ConnectResponseAck const& ack,
							  Address const& srcAddress,
							  TimestampMs nowMs,
							  Stamp stamp,
							  StepOutput& out) noexcept {
	if (_leaving || ack.self.id == _model.self().id) {
		return;
	}

	Optional<Address> matchedSeed{none};
	if (auto const byAddr = _model.findSeed(srcAddress); byAddr) {
		if ((*byAddr).token == ack.token) {
			matchedSeed = srcAddress;
		}
	} else {
		matchedSeed = _model.findSeedByToken(ack.token);
	}

	if (!matchedSeed) {
		_counters.notAsked += 1U;
		return;
	}

	if (auto const tombGen = findTombstoneGeneration(ack.self.id); tombGen && *tombGen >= ack.self.gen) {
		// Remote peer restarted with a generation <= our active tombstone: notify it so it bumps
		// its incarnation and converges cluster-wide on the next retry.
		emitTombstoneCatchup(srcAddress, ack.self.id, *tombGen, out);

		return;
	}

	bool const isCheck       = (*_model.findSeed(*matchedSeed)).isCheck;
	auto const alreadyMember = _model.findMember(ack.self.id).isSome();
	bool const wasEmpty      = _model.members().empty();
	if (isCheck && !alreadyMember && _model.membersFull()) {
		// Both sides make room: this may be the only link to them.
		static_cast<void>(splitEdgeFor(*matchedSeed, nowMs, out));
	}
	if (auto res = _model.addPeer(*matchedSeed, ack.self, nowMs); res) {
		noteLink(ack.self.id, stamp);
		eraseTombstone(ack.self.id, ack.self.gen);
		_model.forgetSeed(*matchedSeed);
		if (auto peer = _model.findMember(ack.self.id); peer) {
			(*peer).peerCount = ack.peerCount;
			(*peer).capacity  = ack.capacity;
		}
		noteNewPeer(wasEmpty, nowMs);
		if (ack.peerCount < ack.capacity && isBootstrap(*matchedSeed)) {
			_asking.all      = true;
			_asking.nextAtMs = nowMs;
		}
		if (!alreadyMember) {
			_counters.joined += 1U;
			emitEvent(out, PeerJoined{.node = ack.self, .address = *matchedSeed});
		}
	} else if (!alreadyMember && _model.membersFull()) {
		// Our active view filled up while ConnectRequest was in flight: tell the remote peer so it
		// does not keep a one-sided link to us.
		_model.forgetSeed(*matchedSeed);
		auto alt = pickRandomAliveMemberAddress(ack.self.id);
		if (alt.empty()) {
			alt = !_selfAddress.empty() ? _selfAddress : srcAddress;
		}
		emitSend(out, srcAddress, DisconnectMessage{
				.nodeInfo   = _model.self(),
				.to         = ack.self.id,
				.altAddress = alt,
		});
	}

	// At once, as it takes a whole round of probes to learn them from Acks: 17 minutes with 1,024 peers.
	noteOtherHolders(ack.self.id, ack.sample, nowMs);
	mergeSamples(ack.sample, nowMs);
}


void
TribeEngine::handleConnectRedirect(ConnectResponseRedirect const& redir,
								   Address const& srcAddress,
								   TimestampMs nowMs) noexcept {
	auto const askedAddress = _model.findSeedByToken(redir.token);
	auto const asked        = askedAddress ? _model.findSeed(*askedAddress) : none;
	if (!asked || !(*asked).asked || (*asked).rejected) {
		_counters.notAsked += 1U;
		return;
	}

	bool const isCheck = (*asked).isCheck;
	auto const ttl     = (*asked).ttl;
	_model.markSeedRejected(*askedAddress);

	if (_model.params().isPromiscuous && !redir.altAddress.empty() && redir.altAddress != srcAddress
		&& (_selfAddress.empty() || redir.altAddress != _selfAddress)) {
		if (_model.addSeed(redir.altAddress, generateToken(), none, 0, nowMs).isOk() && isCheck && ttl > 0U) {
			// With what is left of the requests: where no node has room, each one would name another for ever.
			auto& next   = *_model.findSeed(redir.altAddress);
			next.isCheck = true;
			next.ttl     = std::min(next.ttl, ttl);
		}
	}
}


void
TribeEngine::handleConnectRejected(ConnectResponseRejected const& rejected,
								   TimestampMs nowMs,
								   Stamp stamp,
								   StepOutput& out) noexcept {
	auto const askedAddress = _model.findSeedByToken(rejected.token);
	auto const asked        = askedAddress ? _model.findSeed(*askedAddress) : none;
	if (!asked || !(*asked).asked || (*asked).rejected) {
		_counters.notAsked += 1U;
		return;
	}

	if (rejected.reason == JoinRefusal::ClockSkew) {
		// The token tells that this answer is new, whatever its time says. So the difference is the one of the clocks.
		auto const aheadMs = (stamp && _clock)
				? static_cast<int64>(*_clock + nowMs) - static_cast<int64>(*stamp / 1000U)
				: int64{0};
		emitEvent(out, ClockRefused{.by = *askedAddress, .aheadMs = aheadMs});
	}
	_model.markSeedRejected(*askedAddress);
}


void
TribeEngine::noteLink(NodeID id, Stamp stamp) noexcept {
	if (auto peer = _model.findMember(id); peer && stamp) {
		(*peer).linkedStamp = std::max((*peer).linkedStamp, *stamp);
		(*peer).latestStamp = std::max((*peer).latestStamp, *stamp);
	}
}


void
TribeEngine::noteSignOfLife(Peer& peer, bool isAnswer, TimestampMs nowMs, Stamp stamp) noexcept {
	if (isAnswer || isLaterThan(stamp, peer.latestStamp)) {
		peer.lastHeardMs = nowMs;
	}
	static_cast<void>(noteLag(peer, nowMs, stamp));
}


TimestampMs
TribeEngine::noteLag(Peer& peer, TimestampMs nowMs, Stamp stamp) noexcept {
	constexpr int64 StepsToForget = 16;
	if (!stamp) {
		return 0;
	}

	bool const isNew = *stamp > peer.latestStamp;
	peer.latestStamp = std::max(peer.latestStamp, *stamp);
	auto const lag   = static_cast<int64>(nowMs) - static_cast<int64>(*stamp / 1000U);
	if (!peer.leastLagMs || lag <= *peer.leastLagMs) {
		peer.leastLagMs = lag;

		return 0;
	}
	auto const waited = lag - *peer.leastLagMs;
	// A recording says nothing about now. All else raises it slowly: the clock of the peer may have been corrected.
	if (isNew) {
		peer.leastLagMs = *peer.leastLagMs + (waited / StepsToForget);
	}

	return static_cast<TimestampMs>(waited);
}


void
TribeEngine::noteAnswer(bool isDirect) noexcept {
	// It came while helpers were at work, or would have been: they are not needed for a peer that is only slow. An answer
	// that got lost never comes, so a bad network costs nothing.
	if (_pendingProbe.indirectPhase && isDirect) {
		_counters.probesLate += 1U;
		_asksLeft = 0;

		return;
	}
	_asksLeft = std::min(_asksLeft + AsksPerAnswer, mostAsks(_model.params()));
}


void
TribeEngine::handlePing(PingMessage const& ping,
						Address const& srcAddress,
						TimestampMs nowMs,
						Stamp stamp,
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
		noteSignOfLife(peer, false, nowMs, stamp);
		if (ping.origin.gen > peer.generation) {
			bool const wasSuspected = TribeModel::isSuspected(peer);
			peer.generation         = ping.origin.gen;
			peer.liveness.state     = Peer::State::Alive;
			peer.liveness.ttl       = _model.params().ttl;
			peer.liveness.probability = Peer::CertainlyAlive;
			peer.suspicion.reset();
			peer.lastStateChangeMs  = nowMs;
			if (wasSuspected) {
				_counters.refuted += 1U;
				emitEvent(out, PeerRefuted{.node = ping.origin});
			}
		}
	}

	applyGossip(ping.gossip, nowMs, out);
	noteOtherHolders(ping.origin.id, ping.sample, nowMs);
	mergeSamples(ping.sample, nowMs);

	auto const buddyHint = isKnownMember ? Optional<NodeID>{ping.origin.id} : Optional<NodeID>{none};
	// A member gets the answer at its own address, so that whoever sends a recording of its Ping gets nothing. The
	// rumors may just have removed it.
	auto const  sender  = _model.findMember(ping.origin.id);
	auto const& replyTo = (sender && stamp) ? (*sender).address : srcAddress;
	emitSend(out, replyTo, AckMessage{
			.seqNo     = ping.seqNo,
			.responder = _model.self(),
			.to        = ping.origin.id,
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
				.to         = ping.origin.id,
				.altAddress = alt,
		});
	}
}


void
TribeEngine::handlePingRequest(PingRequestMessage const& req,
							   Address const& srcAddress,
							   TimestampMs nowMs,
							   Stamp stamp,
							   StepOutput& out) noexcept {
	if (_leaving || req.origin.id == _model.self().id || req.targetId == _model.self().id) {
		return;
	}
	if (req.targetAddress.empty()) {
		return;
	}

	auto const sender = _model.findMember(req.origin.id);
	auto const waited = sender ? noteLag(*sender, nowMs, stamp) : TimestampMs{0};
	applyGossip(req.gossip, nowMs, out);

	// To help is a favour. After this time, the answer would hardly come in time, and who is overloaded has better things
	// to do. That includes to say so: a Nack for each request was enough to keep an overload going.
	if (waited > _model.params().ackTimeoutMs / 2U) {
		_counters.requestsIgnored += 1U;

		return;
	}

	if (_relays.full()) {
		// Tell the originator we could not relay so it does not blame its own network and raise LHM.
		emitSend(out, srcAddress, NackMessage{
				.seqNo    = req.seqNo,
				.from     = _model.self().id,
				.to       = req.origin.id,
				.targetId = req.targetId,
		});

		return;
	}

	auto const localSeq = ++_seqCounter;
	static_cast<void>(_relays.emplace_back(PendingRelay{
			.originSeqNo   = req.seqNo,
			.localSeqNo    = localSeq,
			.originId      = req.origin.id,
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
					   bool isDirect,
					   TimestampMs nowMs,
					   Stamp stamp,
					   StepOutput& out) noexcept {
	if (_leaving || ack.responder.id == _model.self().id) {
		return;
	}

	// 1. Check if this Ack satisfies an in-flight relay PingReq we forwarded for another node.
	for (InplaceVector<PendingRelay, MaxPendingRelays>::size_type i = 0; i < _relays.size(); ++i) {
		auto const& relay = _relays[i];
		if (relay.localSeqNo == ack.seqNo && relay.targetId == ack.responder.id) {
			emitSend(out, relay.originAddress, RelayedAckMessage{
					.seqNo     = relay.originSeqNo,
					.from      = _model.self().id,
					.to        = relay.originId,
					.responder = ack.responder,
					.gossip    = packGossip(),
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
		noteAnswer(isDirect);
		sentSamples          = _pendingProbe.sentSamples;
		_pendingProbe.active = false;
		_pendingProbe.sentSamples.clear();
		adjustLhm(-1);  // Lifeguard: successful probe improves local health.
	}

	auto maybePeer = _model.findMember(ack.responder.id);
	if (maybePeer) {
		auto& peer = *maybePeer;
		noteSignOfLife(peer, matchedLocalProbe, nowMs, stamp);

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
				_counters.refuted += 1U;
				emitEvent(out, PeerRefuted{.node = NodeInfo{.id = ack.responder.id, .gen = peer.generation}});
			}
		}
	}

	applyGossip(ack.gossip, nowMs, out);
	noteOtherHolders(ack.responder.id, ack.sample, nowMs);
	mergeSamples(ack.sample, nowMs, matchedLocalProbe ? &sentSamples : nullptr);

	if (_asking.checkSeqNo != 0U && ack.seqNo == _asking.checkSeqNo) {
		_asking.checkSeqNo = 0;
		for (auto const& sample : ack.sample) {
			if (_model.findMember(sample.node.id).isSome()) {
				continue;
			}
			if (auto seed = _model.findSeed(sample.address); seed && !(*seed).rejected) {
				(*seed).isCheck = true;
				break;
			}
		}
	}
}


bool
TribeEngine::takeHelper(uint32 seqNo, NodeID targetId, NodeID helper) noexcept {
	auto& waiting = _pendingProbe.helpers;
	if (!_pendingProbe.active || !_pendingProbe.indirectPhase || _pendingProbe.seqNo != seqNo
		|| _pendingProbe.targetId != targetId) {
		return false;
	}
	for (auto& id : waiting) {
		if (id == helper) {
			id = waiting[waiting.size() - 1U];
			waiting.pop_back();

			return true;
		}
	}

	return false;
}


void
TribeEngine::handleRelayedAck(RelayedAckMessage const& ack, TimestampMs nowMs, StepOutput& out) noexcept {
	if (_leaving) {
		return;
	}

	if (takeHelper(ack.seqNo, ack.responder.id, ack.from)) {
		// It has no time of the responder, only of the helper.
		handleAck(AckMessage{.seqNo = ack.seqNo, .responder = ack.responder, .gossip = ack.gossip}, false, nowMs, none, out);
	} else {
		// Late, or from somebody who was not asked. The rumors are as good as those of any other member.
		_counters.notAsked += 1U;
		applyGossip(ack.gossip, nowMs, out);
	}
}


void
TribeEngine::handleNack(NackMessage const& nack) noexcept {
	if (!takeHelper(nack.seqNo, nack.targetId, nack.from)) {
		_counters.notAsked += 1U;
	}
}


void
TribeEngine::handleLeave(LeaveMessage const& leaveMsg, TimestampMs nowMs, Stamp stamp, StepOutput& out) noexcept {
	if (leaveMsg.nodeInfo.id == _model.self().id) {
		return;
	}
	if (auto const peer = _model.findMember(leaveMsg.nodeInfo.id); peer && !isLaterThan(stamp, (*peer).linkedStamp)) {
		return;  // From before the peer came back
	}

	markPeerDeadOrLeft(leaveMsg.nodeInfo.id, leaveMsg.nodeInfo.gen, true, nowMs, out);
}


void
TribeEngine::handleDisconnect(DisconnectMessage const& msg,
							  Address const& srcAddress,
							  TimestampMs nowMs,
							  Stamp stamp,
							  StepOutput& out) noexcept {
	auto const maybePeer = _model.findMember(msg.nodeInfo.id);
	if (_leaving || !maybePeer || (*maybePeer).generation > msg.nodeInfo.gen) {
		return;
	}
	if (!isLaterThan(stamp, (*maybePeer).linkedStamp)) {
		return;  // It is about an earlier link
	}

	releasePeer(msg.nodeInfo.id, out);
	if (_model.members().empty()) {
		askBootstrapSoon(nowMs);
	}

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
		_counters.probesUnanswered += 1U;
		// Direct probe timed out: select up to indirectProbeCount healthy helpers for PingReq, if they are of use.
		auto const allowed = _asksLeft / 10U;
		auto const k       = std::min(helpersPerProbe(_model.params()), allowed);
		bool const isAlone = k == 0 && _model.params().indirectProbeCount > 0;
		auto const members = _model.members();
		auto const count   = members.size();

		_pendingProbe.helpers.clear();
		if (k > 0 && count > 1) {
			auto const start = static_cast<ArrayView<MemberEntry const>::size_type>(nextRandom() % count);
			for (ArrayView<MemberEntry const>::size_type offset = 0;
				 offset < count && _pendingProbe.helpers.size() < k && !out.directives.full(); ++offset) {
				auto const& helper = members[(start + offset) % count];
				if (helper.id == _pendingProbe.targetId || !TribeModel::isHealthy(helper.peer)) {
					continue;
				}

				emitSend(out, helper.peer.address, PingRequestMessage{
						.seqNo         = _pendingProbe.seqNo,
						.origin        = _model.self(),
						.to            = helper.id,
						.targetId      = _pendingProbe.targetId,
						.targetAddress = _pendingProbe.targetAddress,
						.gossip        = packGossip(),
				});
				static_cast<void>(_pendingProbe.helpers.push_back(helper.id));
			}
		}

		// The answer may just be late. It gets the time that helpers would have had.
		if (!_pendingProbe.helpers.empty() || isAlone) {
			_pendingProbe.indirectPhase = true;
			_pendingProbe.isAlone       = isAlone;
			_pendingProbe.deadlineMs    = nowMs + (effectiveAckTimeoutMs() * 2U);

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
	bool const missedNacks  = !_pendingProbe.helpers.empty() || _pendingProbe.isAlone;
	_pendingProbe.active    = false;

	if (missedNacks) {
		// Lifeguard: missing expected NACKs implies local health degradation. Without helpers, nobody can rule that out.
		adjustLhm(1);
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
					.from     = _model.self().id,
					.to       = _relays[i].originId,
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

	// Each death makes two events. Those that do not fit stay due, and end in the next step: a driver has to hear of all.
	auto const room = (StepOutput::MaxEvents - out.events.size()) / 2U;

	// Collect expired suspected peers first so forgetting peers does not invalidate iteration.
	InplaceVector<NodeInfo, StepOutput::MaxEvents / 2> expired{};
	for (auto const& entry : _model.members()) {
		if (expired.size() >= room) {
			break;
		}
		if (TribeModel::isSuspected(entry.peer) && nowMs >= entry.peer.suspicion.deadlineMs) {
			static_cast<void>(expired.push_back(NodeInfo{.id = entry.id, .gen = entry.peer.generation}));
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
TribeEngine::sendConnectRequest(SeedEntry& entry, TimestampMs nowMs, StepOutput& out) noexcept {
	if (out.directives.full()) {
		return;  // It is not sent, so it does not count as asked, and is due in the next step.
	}
	emitSend(out, entry.address, ConnectRequest{
			.nodeInfo  = _model.self(),
			.token     = entry.seed.token,
			.address   = _selfAddress,
			.toAddress = entry.address,
	});

	entry.seed.asked        = true;
	entry.seed.ttl         -= 1U;
	entry.seed.retryAfterMs = nowMs + jitterDelayMs(_model.params().seedRetryMs);
}


void
TribeEngine::advanceSeedJoins(TimestampMs nowMs, StepOutput& out) noexcept {
	// Proactively connect from passive seeds only up to targetPeers (preserving headroom up to maxPeers).
	if (_model.members().size() >= _model.params().effectiveTargetPeers()) {
		_asking.all = false;  // The cluster will not be young any more when peers are wanted again.
		return;
	}

	// Prune exhausted seeds BEFORE emitting ConnectRequests so that none is sent for a seed that is gone.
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
	}

	advanceBootstraps(nowMs, out);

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

		sendConnectRequest(entry, nowMs, out);
		++sent;
	}
}


void
TribeEngine::startNextProbe(TimestampMs nowMs, StepOutput& out) noexcept {
	if (_pendingProbe.active || nowMs < _nextProbeAtMs || _model.members().empty()) {
		return;
	}
	if (out.directives.full()) {
		return;  // It is due in the next step. Without its Ping, a healthy peer would become a suspect.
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

	_counters.probes += 1U;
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

	if (isBootstrap(address)) {
		return Ok();
	}
	if (_bootstraps.full()) {
		return makeError(TribeError::CapacityExceeded, "TribeEngine::addBootstrap");
	}
	static_cast<void>(_bootstraps.push_back(address));
	// All nodes may have the same list, but should not all begin with the same entry point.
	auto       entries = _bootstraps.view();
	auto const last    = entries.size() - 1U;
	auto const place   = static_cast<Vector<Address>::size_type>(nextRandom() % entries.size());
	std::swap(entries[last], entries[place]);

	if (_model.members().empty() && _asking.backoffMs == 0U) {
		_asking.nextAtMs = nowMs;
	}

	return Ok();
}


Optional<TimestampMs>
TribeEngine::nextDeadlineMs() const noexcept {
	if (_leaving) {
		return (_farewell.waiting > 0U) ? Optional<TimestampMs>{_farewell.sinceMs} : none;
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

		for (auto const& address : _bootstraps) {
			if (!_model.isActiveMemberAddress(address)) {
				updateMinDeadline(next, _asking.nextAtMs);
				break;
			}
		}
	}

	if (isCheckWanted()) {
		updateMinDeadline(next, _asking.nextCheckAtMs);
		for (auto const& entry : _model.seeds()) {
			if (entry.seed.isCheck && !entry.seed.rejected && entry.seed.ttl > 0) {
				updateMinDeadline(next, entry.seed.retryAfterMs);
			}
		}
	}

	return next;
}


Result<void, Error>
TribeEngine::addOwnAddress(Address const& address) noexcept {
	if (!isReachable(address)) {
		return makeError(TribeError::InvalidAddress, "TribeEngine::addOwnAddress");
	}
	if (_ownAddresses.contains(address)) {
		return Ok();
	}
	if (!_ownAddresses.push_back(address)) {
		return makeError(TribeError::CapacityExceeded, "TribeEngine::addOwnAddress");
	}

	return Ok();
}


bool
TribeEngine::isOwnAddress(Address const& address) const noexcept {
	// A node that does not know its address can not tell.
	return !isReachable(_selfAddress) || address == _selfAddress || _ownAddresses.contains(address);
}


bool
TribeEngine::isMeantForUs(Message const& message, bool isSealed) const noexcept {
	auto const self    = _model.self().id;
	auto const isNamed = [self, isSealed](NodeID to) noexcept { return to == self || (to == NodeID{} && !isSealed); };

	struct Visitor {
		decltype(isNamed) const& named;
		NodeID                   self;
		TribeEngine const&       engine;
		bool                     sealed;

		// These two can go to somebody whose id is not known.
		bool operator() (ConnectRequest const& m) const noexcept {
			return (m.to == NodeID{} || m.to == self) && (!sealed || engine.isOwnAddress(m.toAddress));
		}
		bool operator() (PingMessage const& m) const noexcept { return m.targetId == NodeID{} || m.targetId == self; }
		bool operator() (BroadcastMessage const&) const noexcept { return true; }
		bool operator() (ConnectResponseAck const& m) const noexcept { return named(m.to); }
		bool operator() (ConnectResponseRedirect const& m) const noexcept { return named(m.to); }
		bool operator() (ConnectResponseRejected const& m) const noexcept { return named(m.to); }
		bool operator() (PingRequestMessage const& m) const noexcept { return named(m.to); }
		bool operator() (AckMessage const& m) const noexcept { return named(m.to); }
		bool operator() (RelayedAckMessage const& m) const noexcept { return named(m.to); }
		bool operator() (NackMessage const& m) const noexcept { return named(m.to); }
		bool operator() (LeaveMessage const& m) const noexcept { return named(m.to); }
		bool operator() (DisconnectMessage const& m) const noexcept { return named(m.to); }
	};

	return std::visit(Visitor{isNamed, self, *this, isSealed}, message);
}


void
TribeEngine::refuseNewcomer(ConnectRequest const& req,
							Address const& address,
							JoinRefusal reason,
							StepOutput& out) const noexcept {
	if (_leaving || req.nodeInfo.id == _model.self().id) {
		return;
	}
	emitSend(out, address, ConnectResponseRejected{
			.from   = _model.self().id,
			.to     = req.nodeInfo.id,
			.token  = req.token,
			.reason = reason,
	});
}


Result<StepOutput, Error>
TribeEngine::onMessage(TimestampMs nowMs, Address const& srcAddress, Opened const& opened) noexcept {
	// Who sent the datagram is not signed, but a newcomer signs where it can be reached.
	auto const* req     = std::get_if<ConnectRequest>(&opened.message);
	auto const& address = (req && isReachable(req->address)) ? req->address : srcAddress;

	return process(nowMs, address, opened.message, opened.trust, opened.header.stamp);
}


Result<StepOutput, Error>
TribeEngine::onMessage(TimestampMs nowMs,
					   Address const& srcAddress,
					   Message const& message,
					   SenderTrust trust) noexcept {
	return process(nowMs, srcAddress, message, trust, none);
}


Result<StepOutput, Error>
TribeEngine::process(TimestampMs nowMs,
					 Address const& srcAddress,
					 Message const& message,
					 SenderTrust trust,
					 Stamp stamp) noexcept {
	StepOutput  out{};
	auto const* req = std::get_if<ConnectRequest>(&message);

	// An id or an address proves nothing: anybody can write those of a member into a datagram.
	// Handle all untrusted traffic before touching any engine state (including tombstone pruning).
	if (trust == SenderTrust::Untrusted) {
		_counters.untrusted += 1U;
		if (req) {
			refuseNewcomer(*req, srcAddress, JoinRefusal::Unauthorized, out);
		}

		return Ok(mv(out));
	}

	if (!isMeantForUs(message, stamp.isSome())) {
		_counters.misdirected += 1U;

		return Ok(mv(out));
	}

	if (trust == SenderTrust::WrongTime) {
		// Recorded, or one of the clocks is wrong. Only that is said, to a newcomer who would wait for ever otherwise.
		auto const* rejected = std::get_if<ConnectResponseRejected>(&message);
		if (req) {
			refuseNewcomer(*req, srcAddress, JoinRefusal::ClockSkew, out);
		} else if (rejected && rejected->reason == JoinRefusal::ClockSkew) {
			handleConnectRejected(*rejected, nowMs, stamp, out);
		}

		return Ok(mv(out));
	}

	// Whoever claims a generation from the future is either lying or has a wrong clock. Its whole message is ignored,
	// before any handler can believe a part of it.
	if (auto const gen = generationOfSender(message); gen && isFromFuture(*gen, nowMs)) {
		_counters.fromFuture += 1U;
		if (req) {
			refuseNewcomer(*req, srcAddress, JoinRefusal::ClockSkew, out);
		}

		return Ok(mv(out));
	}

	pruneTombstones(nowMs);

	struct Visitor {
		TribeEngine&   engine;
		Address const& src;
		TimestampMs    now;
		Stamp          stamp;
		StepOutput&    output;

		void operator() (ConnectRequest const& m) const noexcept {
			engine.handleConnectRequest(m, src, now, stamp, output);
		}
		void operator() (ConnectResponseAck const& m) const noexcept {
			engine.handleConnectAck(m, src, now, stamp, output);
		}
		void operator() (ConnectResponseRedirect const& m) const noexcept {
			engine.handleConnectRedirect(m, src, now);
		}
		void operator() (ConnectResponseRejected const& m) const noexcept {
			engine.handleConnectRejected(m, now, stamp, output);
		}
		void operator() (PingMessage const& m) const noexcept {
			engine.handlePing(m, src, now, stamp, output);
		}
		void operator() (PingRequestMessage const& m) const noexcept {
			engine.handlePingRequest(m, src, now, stamp, output);
		}
		void operator() (AckMessage const& m) const noexcept {
			engine.handleAck(m, true, now, stamp, output);
		}
		void operator() (RelayedAckMessage const& m) const noexcept {
			engine.handleRelayedAck(m, now, output);
		}
		void operator() (NackMessage const& m) const noexcept {
			engine.handleNack(m);
		}
		void operator() (LeaveMessage const& m) const noexcept {
			engine.handleLeave(m, now, stamp, output);
		}
		void operator() (DisconnectMessage const& m) const noexcept {
			engine.handleDisconnect(m, src, now, stamp, output);
		}
		void operator() (BroadcastMessage const& m) const noexcept {
			engine.handleBroadcast(m, src, now);
		}
	};

	std::visit(Visitor{*this, srcAddress, nowMs, stamp, out}, message);
	refreshNextSuspicion();
	_counters.outputLost += out.lost;

	return Ok(mv(out));
}


Result<StepOutput, Error>
TribeEngine::onTick(TimestampMs nowMs) noexcept {
	StepOutput out{};
	if (_leaving) {
		advanceFarewell(out);

		return Ok(mv(out));
	}

	pruneTombstones(nowMs);
	advancePendingRelays(nowMs, out);
	advancePendingProbe(nowMs, out);
	advanceSuspicions(nowMs, out);
	advanceSeedJoins(nowMs, out);
	advanceCheck(nowMs, out);
	startNextProbe(nowMs, out);
	refreshNextSuspicion();
	_counters.outputLost += out.lost;

	return Ok(mv(out));
}


Result<StepOutput, Error>
TribeEngine::leave(TimestampMs nowMs) noexcept {
	StepOutput out{};
	_leaving             = true;
	_pendingProbe.active = false;
	_relays.clear();

	enqueueGossip(GossipItem{
			.kind = GossipKind::Left,
			.node = _model.self(),
			.from = _model.self().id,
	});

	_farewell = Farewell{.waiting = static_cast<uint32>(_model.members().size()), .sinceMs = nowMs};
	advanceFarewell(out);

	return Ok(mv(out));
}


void
TribeEngine::advanceFarewell(StepOutput& out) noexcept {
	// From the last one to the first: if a peer is removed meanwhile, one from the end takes its place, who knows already.
	auto const members = _model.members();
	_farewell.waiting  = std::min(_farewell.waiting, static_cast<uint32>(members.size()));
	while (_farewell.waiting > 0U && !out.directives.full()) {
		_farewell.waiting -= 1U;
		auto const& [id, peer] = members[_farewell.waiting];
		if (!TribeModel::isDead(peer)) {
			emitSend(out, peer.address, LeaveMessage{.nodeInfo = _model.self(), .to = id});
		}
	}
}


EngineStats
TribeEngine::stats() const noexcept {
	auto const members  = _model.members();
	auto const suspects = std::ranges::count_if(members, [](MemberEntry const& entry) noexcept {
		return TribeModel::isSuspected(entry.peer);
	});

	return EngineStats{
			.counters              = _counters,
			.members               = static_cast<uint32>(members.size()),
			.suspects              = static_cast<uint32>(suspects),
			.seeds                 = static_cast<uint32>(_model.seeds().size()),
			.rumorsWaiting         = static_cast<uint32>(_gossipQueue.size()),
			.tombstones            = static_cast<uint32>(_tombstones.size()),
			.localHealthMultiplier = _localHealthMultiplier,
	};
}


Result<TribeEngine, Error>
makeTribeEngine(MemoryManager& memManager,
				NodeInfo self,
				Address selfAddress,
				MembershipSettings const& settings,
				uint64 rngSeed) noexcept {
	// A recording is good for twice the difference of the clocks: its sender may have been ahead, and the receiver behind.
	if (settings.tombstoneTtlMs < 2U * uint64{settings.maxClockSkewMs}) {
		return makeError(TribeError::InvalidSettings, "tombstoneTtlMs is less than twice maxClockSkewMs");
	}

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

	auto maybeBootstraps = makeVector<Address>(memManager, settings.maxBootstraps);
	if (!maybeBootstraps) {
		return maybeBootstraps.moveError();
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
			maybeBootstraps.moveResult(),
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
