/*
*  Copyright 2026 Ivan Ryabov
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
 * libtribe Scale Simulation
 *	@file		test/scale/scaleSimulation.cpp
 *	@brief		Many TribeEngines in one process, on all cores, with real datagrams
 ******************************************************************************/
#include "scaleSimulation.hpp"

#include "tribe/protocol/messageParser.hpp"
#include "tribe/protocol/messageWriter.hpp"

#include <solace/assert.hpp>
#include <solace/byteBuffer.hpp>
#include <solace/utils.hpp>

#include <algorithm>
#include <barrier>
#include <cstring>
#include <limits>
#include <numeric>
#include <thread>
#include <variant>


using namespace Solace;


namespace tribe::scale {

namespace /* anonymous */ {

constexpr GroupID     Cluster{.value = 1};
constexpr uint32      HeadersOnTheWire = 14 + 20 + 8;  // Ethernet, IPv4 and UDP.
constexpr TimestampMs OldNewsMs        = 60000;
constexpr TimestampMs MinDownMs        = 5000;  // A node that died stays away for at least this time.
constexpr TimestampMs Never            = std::numeric_limits<TimestampMs>::max();

constexpr uint64
mix(uint64 value) noexcept {
	value += 0x9e3779b97f4a7c15ULL;
	value = (value ^ (value >> 30U)) * 0xbf58476d1ce4e5b9ULL;
	value = (value ^ (value >> 27U)) * 0x94d049bb133111ebULL;

	return value ^ (value >> 31U);
}

/// SplitMix64
uint64
nextRandom(uint64& state) noexcept {
	auto const value = mix(state);
	state += 0x9e3779b97f4a7c15ULL;

	return value;
}

/// True for the given share of all random numbers.
bool
happens(uint64 random, float64 share) noexcept {
	return static_cast<float64>(random >> 11U) * 0x1.0p-53 < share;
}

Address
addressOf(uint32 index) noexcept {
	return makeIPv4Address(10, static_cast<uint8>(index >> 16U), static_cast<uint8>(index >> 8U),
						   static_cast<uint8>(index), 5670);
}

uint32
indexOf(Address const& address) noexcept {
	return (static_cast<uint32>(address.bytes[1]) << 16U) | (static_cast<uint32>(address.bytes[2]) << 8U)
			| static_cast<uint32>(address.bytes[3]);
}

NodeID
idOf(uint32 index) noexcept {
	return NodeID{.low = index + 1U};
}

uint32
indexOf(NodeID id) noexcept {
	return static_cast<uint32>(id.low - 1U);
}

GossipList const*
gossipOf(Message const& message) noexcept {
	if (auto const* ping = std::get_if<PingMessage>(&message)) {
		return &ping->gossip;
	}
	if (auto const* request = std::get_if<PingRequestMessage>(&message)) {
		return &request->gossip;
	}
	if (auto const* ack = std::get_if<AckMessage>(&message)) {
		return &ack->gossip;
	}

	return nullptr;
}

bool
isAboutJoining(Message const& message) noexcept {
	return std::holds_alternative<ConnectRequest>(message) || std::holds_alternative<ConnectResponseAck>(message)
			|| std::holds_alternative<ConnectResponseRedirect>(message)
			|| std::holds_alternative<ConnectResponseRejected>(message);
}

template <typename Header>
void
append(std::vector<byte>& bytes, Header const& header, void const* payload) {
	auto const at = bytes.size();
	bytes.resize(at + sizeof(Header) + header.size);
	std::memcpy(bytes.data() + at, &header, sizeof(Header));
	std::memcpy(bytes.data() + at + sizeof(Header), payload, header.size);
}

/// Enough for the tables of all engines, with room for a restarted engine next to the old one.
std::size_t
engineMemory(SimulationSettings const& settings) noexcept {
	auto const& membership = settings.membership;
	auto const  engine     = (membership.maxPeers * (sizeof(MemberEntry) + sizeof(NodeID)))
			+ (2U * SlotIndex::cellsFor(membership.maxPeers) * sizeof(SlotIndex::Cell))
			+ (membership.maxSeeds * sizeof(SeedEntry)) + (membership.maxTombstones * sizeof(TombstoneEntry))
			+ (membership.maxGossipEntries * sizeof(GossipQueueEntry))
			+ (std::max(membership.maxBootstraps, settings.bootstraps) * sizeof(Address));

	return (static_cast<std::size_t>(settings.nodes) + 1U) * engine;
}

}  // anonymous namespace


ScaleSimulation::ScaleSimulation(SimulationSettings const& settings)
	: _settings{settings}
	, _memory{engineMemory(settings)}
	, _nodes(settings.nodes)
	, _due(settings.nodes, Never)
	, _arrivals(settings.nodes, 0U)
	, _joinOrder(settings.nodes)
	, _joinAt(settings.nodes, 0U)
	, _random{settings.seed} {
	assertTrue(settings.bootstraps > 0 && settings.bootstraps < settings.nodes && settings.nodes <= MaxNodes,
			   "nodes and bootstraps");
	assertTrue(settings.minDelayMs >= StepMs && settings.minDelayMs <= settings.maxDelayMs, "delays");

	_settings.membership.clusterId     = Cluster;
	_settings.membership.maxBootstraps = std::max(_settings.membership.maxBootstraps, settings.bootstraps);
	// A datagram between two nodes of the shared computer waits there twice.
	auto const longestMs = settings.maxDelayMs + settings.replayMs + (2U * settings.sharedWaitMs);
	_slots = static_cast<std::size_t>(longestMs / StepMs) + 3U;

	auto const cores   = std::max(1U, std::thread::hardware_concurrency());
	auto const threads = std::min((settings.threads > 0U) ? settings.threads : cores, settings.nodes);
	_nodesPerWorker    = (settings.nodes + threads - 1U) / threads;
	_workers.resize(threads);
	for (uint32 i = 0; i < threads; ++i) {
		_workers[i].first = std::min(i * _nodesPerWorker, settings.nodes);
		_workers[i].last  = std::min((i + 1U) * _nodesPerWorker, settings.nodes);
	}
	_mail.resize(_workers.size() * _workers.size() * _slots);

	for (uint32 i = 0; i < settings.nodes; ++i) {
		_nodes[i].random = mix(settings.seed ^ (static_cast<uint64>(i) << 32U));
		_nodes[i].cutOff = happens(nextRandom(_nodes[i].random), settings.partition);
		if (i >= settings.bootstraps && settings.shared > 0) {
			_nodes[i].shares = happens(nextRandom(_nodes[i].random), settings.shared);
			_sharing += _nodes[i].shares ? 1U : 0U;
		}
		if (i >= settings.bootstraps && settings.joinMs > 0) {
			_joinAt[i] = random() % settings.joinMs;
		}
	}
	std::iota(_joinOrder.begin(), _joinOrder.end(), 0U);
	std::stable_sort(_joinOrder.begin(), _joinOrder.end(),
					 [this](uint32 lhs, uint32 rhs) { return _joinAt[lhs] < _joinAt[rhs]; });

	beginStep();
}


uint64
ScaleSimulation::random() noexcept {
	return nextRandom(_random);
}


bool
ScaleSimulation::partitioned() const noexcept {
	auto const now = _step * StepMs;

	return now >= _settings.partitionFromMs && now - _settings.partitionFromMs < _settings.partitionMs;
}


uint64
ScaleSimulation::clockOf(uint32 index) const noexcept {
	constexpr uint64 StartedAtMs = 1'800'000'000'000U;

	auto const range = 2U * uint64{_settings.maxClockErrorMs} + 1U;
	auto const error = mix(_settings.seed ^ (uint64{index} << 32U)) % range;  // No effect on what else is random

	return StartedAtMs + (_step * StepMs) + error - _settings.maxClockErrorMs;
}


void
ScaleSimulation::startNode(uint32 index) {
	auto const now    = _step * StepMs;
	auto const wallMs = clockOf(index);
	auto&      node   = _nodes[index];

	// A later process of a node has to start with a higher generation, also within the same millisecond.
	auto const generation = (node.firstGeneration > 0) ? std::max(node.engine.self().gen + 1U, wallMs) : wallMs;
	node.engine = makeTribeEngine(_memory, NodeInfo{.id = idOf(index), .gen = generation}, addressOf(index),
								  _settings.membership, random()).unwrap();
	node.engine.setClock(now, wallMs);
	node.firstGeneration = generation;
	node.up              = true;
	for (uint32 i = 0; i < _settings.bootstraps; ++i) {
		assertTrue(node.engine.addBootstrap(addressOf(i), now).isOk(), "addBootstrap");
	}
	_due[index] = now;
}


void
ScaleSimulation::stopNode(uint32 index) noexcept {
	_nodes[index].up          = false;
	_nodes[index].downSinceMs = _step * StepMs;
	_due[index]               = Never;
}


void
ScaleSimulation::updateSharedComputer() noexcept {
	auto const now     = _step * StepMs;
	bool const slow    = now >= _settings.slowFromMs && now - _settings.slowFromMs < _settings.slowMs;
	auto const rate    = slow ? _settings.slowRate : _settings.sharedRate;
	uint64     offered = 0;
	for (auto& worker : _workers) {
		offered += worker.counters.sharedWork;
		worker.counters.sharedWork = 0;
	}
	if (!(rate > 0)) {
		_sharedBacklog   = 0;
		_sharedLoss      = 0;
		_sharedWaitSteps = 0;

		return;
	}

	auto const perStep = rate * _sharing * static_cast<float64>(StepMs) / 1000.0;
	auto const most    = perStep * static_cast<float64>(_settings.sharedWaitMs) / static_cast<float64>(StepMs);
	auto const arrived = static_cast<float64>(offered);
	_sharedBacklog     = std::max(0.0, std::min(_sharedBacklog, most) + (arrived * (1.0 - _sharedLoss)) - perStep);
	// As many as just now will arrive in this step.
	auto const room  = std::max(0.0, most + perStep - _sharedBacklog);
	_sharedLoss      = (arrived > room) ? 1.0 - (room / arrived) : 0.0;
	_sharedWaitSteps = static_cast<uint64>(std::min(_sharedBacklog, most) / perStep);
}


Optional<uint64>
ScaleSimulation::passSharedComputer(std::size_t workerIndex, Node& node) noexcept {
	_workers[workerIndex].counters.sharedWork += 1U;
	if (_sharedLoss > 0 && happens(nextRandom(node.random), _sharedLoss)) {
		return none;
	}

	return _sharedWaitSteps;
}


void
ScaleSimulation::beginStep() {
	auto const now = _step * StepMs;

	if (_sharing > 0) {
		updateSharedComputer();
	}

	while (_started < _joinOrder.size() && _joinAt[_joinOrder[_started]] <= now) {
		startNode(_joinOrder[_started]);
		++_started;
	}

	// Entry points stay: what happens without them is another question.
	auto const others = _settings.nodes - _settings.bootstraps;
	auto const pick   = [this, others]() noexcept {
		return _settings.bootstraps + static_cast<uint32>(random() % others);
	};

	if (!_killed && _settings.kill > 0 && now >= _settings.killAtMs) {
		_killed = true;
		auto const running = std::count_if(_nodes.begin() + _settings.bootstraps, _nodes.end(),
										   [](Node const& node) { return node.up; });
		auto left = std::min(static_cast<uint32>(_settings.kill * _settings.nodes), static_cast<uint32>(running));
		while (left > 0) {
			auto const index = pick();
			if (_nodes[index].up) {
				stopNode(index);
				--left;
			}
		}
	}

	if (_settings.churn > 0 && now >= _settings.churnFromMs) {
		_churnDue += _settings.churn * _settings.nodes * (static_cast<float64>(StepMs) / 1000.0);
		for (; _churnDue >= 1.0; _churnDue -= 1.0) {
			auto const  index = pick();
			auto const& node  = _nodes[index];
			if (node.up) {
				stopNode(index);
			} else if (node.firstGeneration > 0 && now - node.downSinceMs >= MinDownMs) {
				startNode(index);
			}
		}
	}
}


void
ScaleSimulation::runUntil(TimestampMs endMs) {
	if (_step * StepMs >= endMs) {
		return;
	}

	bool finished = false;
	auto endStep  = [this, endMs, &finished]() noexcept {
		++_step;
		beginStep();
		finished = _step * StepMs >= endMs;
	};
	std::barrier barrier{static_cast<std::ptrdiff_t>(_workers.size()), endStep};

	auto const loop = [this, &finished, &barrier](std::size_t workerIndex) {
		while (!finished) {
			work(workerIndex);
			barrier.arrive_and_wait();
		}
	};

	std::vector<std::thread> threads;
	threads.reserve(_workers.size() - 1U);
	for (std::size_t i = 1; i < _workers.size(); ++i) {
		threads.emplace_back(loop, i);
	}
	loop(0);
	for (auto& thread : threads) {
		thread.join();
	}
}


void
ScaleSimulation::collectMail(std::size_t workerIndex) {
	auto&      worker = _workers[workerIndex];
	auto const slot   = static_cast<std::size_t>(_step % _slots);

	worker.arrived.clear();
	for (std::size_t sender = 0; sender < _workers.size(); ++sender) {
		auto const& box = mailbox(sender, workerIndex, slot);
		for (std::size_t at = 0; at < box.size();) {
			Mail mail{};
			std::memcpy(&mail.header, box.data() + at, sizeof(Header));
			mail.turn    = static_cast<uint32>(mix((_step << 32U) ^ mail.header.from));
			mail.payload = box.data() + at + sizeof(Header);
			worker.arrived.push_back(mail);
			_arrivals[mail.header.to] += 1U;
			at += sizeof(Header) + mail.header.size;
		}
	}

	// The order in the mailboxes depends on the number of threads. This one does not.
	std::sort(worker.arrived.begin(), worker.arrived.end(), [](Mail const& lhs, Mail const& rhs) {
		if (lhs.header.to != rhs.header.to) {
			return lhs.header.to < rhs.header.to;
		}
		if (lhs.turn != rhs.turn) {
			return lhs.turn < rhs.turn;
		}
		if (lhs.header.from != rhs.header.from) {
			return lhs.header.from < rhs.header.from;
		}

		return lhs.header.number < rhs.header.number;
	});
}


void
ScaleSimulation::work(std::size_t workerIndex) {
	auto&      worker = _workers[workerIndex];
	auto const now    = _step * StepMs;

	collectMail(workerIndex);

	// What waits in sockets comes before what just arrived.
	if (!worker.waiting.empty()) {
		std::vector<Mail> waiting;
		for (std::size_t at = 0; at < worker.waiting.size();) {
			Mail mail{};
			std::memcpy(&mail.header, worker.waiting.data() + at, sizeof(Header));
			mail.payload = worker.waiting.data() + at + sizeof(Header);
			waiting.push_back(mail);
			at += sizeof(Header) + mail.header.size;
		}
		std::vector<Mail> all(waiting.size() + worker.arrived.size());
		std::merge(waiting.begin(), waiting.end(), worker.arrived.begin(), worker.arrived.end(), all.begin(),
				   [](Mail const& lhs, Mail const& rhs) { return lhs.header.to < rhs.header.to; });
		worker.arrived.swap(all);
	}

	std::size_t position = 0;
	for (auto index = worker.first; index < worker.last; ++index) {
		if (position < worker.arrived.size() && worker.arrived[position].header.to == index) {
			position = handleMail(workerIndex, index, position);
		}
		if (_due[index] <= now) {
			auto&      engine = _nodes[index].engine;
			auto const output = engine.onTick(now);
			execute(workerIndex, index, *output);
			_due[index] = engine.nextDeadlineMs().orElse(Never);
		}
	}

	auto const slot = static_cast<std::size_t>(_step % _slots);
	for (std::size_t sender = 0; sender < _workers.size(); ++sender) {
		mailbox(sender, workerIndex, slot).clear();
	}
	worker.waiting.swap(worker.nextWaiting);
	worker.nextWaiting.clear();
}


std::size_t
ScaleSimulation::handleMail(std::size_t workerIndex, uint32 index, std::size_t position) {
	auto&      worker = _workers[workerIndex];
	auto&      node   = _nodes[index];
	auto const now    = _step * StepMs;

	auto end = position;
	while (end < worker.arrived.size() && worker.arrived[end].header.to == index) {
		++end;
	}
	if (!node.up) {
		return end;
	}

	auto handled = end;
	if (_settings.receiveRate > 0) {
		auto const perStep = [this](uint64 step) { return step * StepMs * _settings.receiveRate / 1000U; };
		handled = std::min(end, position + static_cast<std::size_t>(perStep(_step + 1U) - perStep(_step)));
	}

	for (; position < handled; ++position) {
		auto const& mail = worker.arrived[position];
		ByteReader  reader{wrapMemory(mail.payload, mail.header.size)};
		auto        envelope = MessageParser{}.parseEnvelope(reader);
		assertTrue(envelope.isOk(), "a datagram of an engine can be parsed");

		// As Seal does it, but without signatures, which take most of the time.
		bool const timely = Seal::isTimely((*envelope).header.stamp, clockOf(index) * 1000U,
										   uint64{_settings.membership.maxClockSkewMs} * 1000U);
		auto const output = node.engine.onMessage(now, addressOf(mail.header.from), Opened{
				.header  = (*envelope).header,
				.message = mv((*envelope).message),
				.trust   = timely ? SenderTrust::ClusterMember : SenderTrust::WrongTime,
		});
		execute(workerIndex, index, *output);
	}

	auto const kept = std::min(end, handled + _settings.receiveQueue);
	for (; position < kept; ++position) {
		append(worker.nextWaiting, worker.arrived[position].header, worker.arrived[position].payload);
	}
	worker.counters.sums.dropped += end - kept;

	_due[index] = node.engine.nextDeadlineMs().orElse(Never);

	return end;
}


void
ScaleSimulation::execute(std::size_t workerIndex, uint32 index, StepOutput const& output) {
	auto&      counters = _workers[workerIndex].counters;
	auto const now      = _step * StepMs;

	for (auto const& event : output.events) {
		auto const* death = std::get_if<PeerDead>(&event);
		if (!death) {
			continue;
		}
		// Nodes only start and stop between steps, so all threads can read this.
		auto const& peer = _nodes[indexOf(death->node.id)];
		if (peer.up && death->node.gen >= peer.firstGeneration) {
			counters.sums.falseDeaths += 1U;
		} else {
			counters.sums.deathsFound += 1U;
			counters.deathTimes.push_back(now - peer.downSinceMs);
		}
	}

	for (auto const& directive : output.directives) {
		send(workerIndex, index, std::get<SendDatagram>(directive));
	}
}


void
ScaleSimulation::send(std::size_t workerIndex, uint32 index, SendDatagram const& datagram) {
	auto&      sums = _workers[workerIndex].counters.sums;
	auto&      node = _nodes[index];
	auto const now  = _step * StepMs;

	ByteBuffer<Gossip::MaxMessageSize> buffer{};
	ByteWriter                         writer{buffer};
	node.lastStamp = std::max(node.lastStamp + 1U, clockOf(index) * 1000U);
	MessageWriter                      messageWriter{writer, Cluster, node.lastStamp};
	assertTrue(messageWriter.write(datagram.message).isOk(), "a message of an engine fits into a datagram");
	auto const payload = buffer.data();

	sums.messages     += 1U;
	sums.bytes        += payload.size() + HeadersOnTheWire;
	sums.joinMessages += isAboutJoining(datagram.message) ? 1U : 0U;
	if (auto const* gossip = gossipOf(datagram.message)) {
		for (auto const& item : *gossip) {
			auto const& subject = _nodes[indexOf(item.node.id)];
			sums.rumors  += 1U;
			sums.oldNews += (!subject.up && now - subject.downSinceMs > OldNewsMs) ? 1U : 0U;
		}
	}

	auto const to     = indexOf(datagram.destination);
	auto const number = node.sent++;
	auto const steps  = [this, &node]() noexcept {
		auto const shortest = _settings.minDelayMs / StepMs;
		auto const choices  = (_settings.maxDelayMs / StepMs) - shortest + 1U;

		return shortest + ((choices > 1U) ? nextRandom(node.random) % choices : 0U);
	}();
	bool const lost = (_settings.loss > 0 && happens(nextRandom(node.random), _settings.loss))
			|| (partitioned() && node.cutOff != _nodes[to].cutOff);
	if (lost) {
		sums.lost += 1U;

		return;
	}

	// It waits where it is sent, and where it arrives.
	uint64 waits = 0;
	for (auto const host : {index, to}) {
		if (!_nodes[host].shares) {
			continue;
		}
		auto const wait = passSharedComputer(workerIndex, node);
		if (!wait) {
			sums.dropped += 1U;

			return;
		}
		waits += *wait;
	}

	auto const deliver = [&](uint64 after, uint32 from) {
		append(mailbox(workerIndex, workerOf(to), static_cast<std::size_t>((_step + after) % _slots)),
			   Header{.to = to, .from = from, .number = number, .size = static_cast<uint32>(payload.size())},
			   payload.dataAddress());
	};
	deliver(steps + waits, index);

	// Its chance does not come from the node, so that all else stays as it is without a recorder.
	auto chance = mix((uint64{index} << 32U) ^ number ^ _settings.seed);
	if (_settings.replay > 0 && happens(chance, _settings.replay)) {
		// It comes from the address of the recorder. Here that is the one of another node, as all addresses are.
		auto const again = nextRandom(chance) % (_settings.replayMs / StepMs + 1U);
		deliver(steps + waits + again, static_cast<uint32>(nextRandom(chance) % _settings.nodes));
	}
}


Report
ScaleSimulation::report() {
	Report result{};
	result.nowMs    = _step * StepMs;
	result.windowMs = result.nowMs - _reportedAtMs;
	_reportedAtMs   = result.nowMs;

	std::vector<TimestampMs> deathTimes;
	for (auto& worker : _workers) {
		auto const& sums = worker.counters.sums;
		result.messages     += sums.messages;
		result.joinMessages += sums.joinMessages;
		result.bytes        += sums.bytes;
		result.lost         += sums.lost;
		result.dropped      += sums.dropped;
		result.rumors       += sums.rumors;
		result.oldNews      += sums.oldNews;
		result.deathsFound  += sums.deathsFound;
		result.falseDeaths  += sums.falseDeaths;
		deathTimes.insert(deathTimes.end(), worker.counters.deathTimes.begin(), worker.counters.deathTimes.end());
		worker.counters = Counters{};
	}
	if (!deathTimes.empty()) {
		std::sort(deathTimes.begin(), deathTimes.end());
		result.medianDeathMs   = deathTimes[(deathTimes.size() - 1U) / 2U];
		result.slowestDeathsMs = deathTimes[(deathTimes.size() - 1U) * 99U / 100U];
	}

	result.busiest = *std::max_element(_arrivals.begin(), _arrivals.end());
	std::fill(_arrivals.begin(), _arrivals.end(), 0U);

	// Union-find over the links between running nodes.
	std::vector<uint32> parent(_nodes.size());
	std::iota(parent.begin(), parent.end(), 0U);
	auto const root = [&parent](uint32 index) {
		while (parent[index] != index) {
			parent[index] = parent[parent[index]];
			index         = parent[index];
		}

		return index;
	};
	for (uint32 i = 0; i < _settings.nodes; ++i) {
		if (!_nodes[i].up) {
			continue;
		}
		auto const& engine  = _nodes[i].engine;
		auto const  members = engine.model().members();
		result.up         += 1U;
		result.joined     += members.empty() ? 0U : 1U;
		result.links      += members.size();
		result.tombstones += engine.tombstones().size();
		for (auto const& member : members) {
			auto const  other = indexOf(member.id);
			auto const& peer  = _nodes[other];
			if (!peer.up) {
				result.deadLinks += 1U;
				continue;
			}
			result.oneSidedLinks += peer.engine.model().findMember(idOf(i)).isNone() ? 1U : 0U;
			parent[root(i)] = root(other);
		}
	}
	std::vector<uint32> sizes(_nodes.size());
	for (uint32 i = 0; i < _settings.nodes; ++i) {
		if (_nodes[i].up) {
			result.largestComponent = std::max<uint64>(result.largestComponent, ++sizes[root(i)]);
		}
	}

	return result;
}

}  // End of namespace tribe::scale
