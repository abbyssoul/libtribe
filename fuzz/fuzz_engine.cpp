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
 * libtribe Fuzz Target: Stateful SWIM + Lifeguard Engine
 *	@file		fuzz/fuzz_engine.cpp
 *	@brief		Fuzz TribeEngine against hostile UDP packet sequences & ticks
 ******************************************************************************/
#include "fuzz_common.hpp"

#include "tribe/protocol/messageParser.hpp"
#include "tribe/protocol/messageWriter.hpp"
#include "tribe/tribe.hpp"

#include <solace/byteBuffer.hpp>
#include <solace/byteReader.hpp>
#include <solace/byteWriter.hpp>
#include <solace/memoryManager.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <variant>


using namespace Solace;
using namespace tribe;
using namespace tribe::fuzz;


namespace /* anonymous */ {

/// Snapshot of security-critical engine state used to verify Untrusted packets never mutate state.
struct EngineSnapshot {
	std::size_t memberCount{0};
	std::size_t seedCount{0};
	std::size_t tombstoneCount{0};
	std::size_t gossipCount{0};
	uint64      selfGen{0};
	uint8       lhm{0};
	bool        leaving{false};

	static EngineSnapshot capture(TribeEngine const& engine) noexcept {
		return EngineSnapshot{
				.memberCount    = engine.model().members().size(),
				.seedCount      = engine.model().seeds().size(),
				.tombstoneCount = engine.tombstones().size(),
				.gossipCount    = engine.gossipQueue().size(),
				.selfGen        = engine.self().gen,
				.lhm            = engine.localHealthMultiplier(),
				.leaving        = engine.isLeaving(),
		};
	}

	bool operator== (EngineSnapshot const&) const noexcept = default;
};

void
verifyEngineInvariants(TribeEngine const& engine, StepOutput const& out, GroupID clusterId, uint64 latestGen) noexcept {
	auto const& model  = engine.model();
	auto const& params = model.params();

	check(model.members().size() <= params.maxPeers);
	check(model.seeds().size() <= params.maxSeeds);
	check(model.findMember(model.self().id).isNone());
	check(engine.localHealthMultiplier() <= params.maxLocalHealthMultiplier);

	// No claim may raise a generation beyond what the clock allows, not even that of this node by more than one.
	check(model.self().gen <= latestGen || model.self().gen - latestGen == 1U);
	for (auto const& member : model.members()) {
		check(member.peer.generation <= latestGen);
	}

	// What does not fit into a step has to wait for the next one.
	check(out.lost == 0U);
	auto const stats = engine.stats();
	check(stats.counters.outputLost == 0U);
	check(stats.suspects <= stats.members);
	check(stats.counters.joined
		  == stats.members + stats.counters.died + stats.counters.left + stats.counters.released);

	// Every outbound directive must encode cleanly into a single UDP datagram within MTU.
	for (auto const& directive : out.directives) {
		auto const& send = std::get<SendDatagram>(directive);
		check(!send.destination.empty());

		ByteBuffer<Gossip::MaxMessageSize> wireBuf{};
		ByteWriter                         writer{wireBuf};
		MessageWriter                      msgWriter{writer, clusterId};
		check(msgWriter.write(send.message).isOk());
	}
}

Address
pickSenderAddress(uint8 selector) noexcept {
	if ((selector & 0x80U) != 0U) {
		// IPv6 peer address.
		Address addr{.family = AddressFamily::IPv6, .port = static_cast<uint16>(5670U + (selector & 0x0FU))};
		addr.bytes[0]  = 0xFDU;
		addr.bytes[15] = static_cast<byte>(1U + (selector & 0x1FU));

		return addr;
	}

	// Mix of known active peer addresses (10.0.0.2..5) and unknown/random addresses.
	auto const host = static_cast<uint8>(1U + (selector & 0x1FU));
	auto const port = static_cast<uint16>(5670U + ((selector >> 5U) & 0x03U));

	return makeIPv4Address(10, 0, 0, host, port);
}

}  // anonymous namespace


extern "C" int
LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size) {
	constexpr std::size_t MaxFuzzScript = 4096;
	if (size < 4 || size > MaxFuzzScript) {
		return 0;
	}

	GroupID const clusterId{.value = 42};
	auto const    selfAddr = makeIPv4Address(10, 0, 0, 1, 5670);

	// Derive small bounded capacities from the first two bytes so edge-splitting, redirects,
	// full relay tables, full seed tables, and tombstone evictions all get hit frequently.
	uint32 const maxPeers    = 2U + (data[0] % 7U);                     // 2..8
	uint32 const targetPeers = 1U + (data[1] % maxPeers);               // 1..maxPeers
	bool const   promiscuous = (data[2] & 0x01U) != 0U;
	bool const   allowJoin   = (data[2] & 0x02U) != 0U;
	bool const   allowRedir  = (data[2] & 0x04U) != 0U;

	MembershipSettings const settings{
			.clusterId             = clusterId,
			.maxPeers              = maxPeers,
			.targetPeers           = targetPeers,
			.maxSeeds              = 4U + (data[0] % 5U),
			.maxBootstraps         = 1U + (data[1] % 3U),
			.maxTombstones         = 4U + (data[1] % 5U),
			.maxGossipEntries      = 4U + (data[2] % 5U),
			.probeIntervalMs       = 500,
			.ackTimeoutMs          = 200,
			.suspicionMult         = 2,
			.suspicionMaxMult      = 3,
			.indirectProbeCount    = 2,
			.tombstoneTtlMs        = 5000,
			.seedRetryMs           = 300,
			.bootstrapCheckMs      = 2000,
			.maxSplitsPerSecond    = data[3] % 3U,
			.maxBootstrapBackoffMs = 1200,
			.maxClockSkewMs        = 2500,
			.seedTtl               = 3,
			.isPromiscuous         = promiscuous,
			.allowedToJoin         = allowJoin,
			.allowedRedirect       = allowRedir,
	};

	MemoryManager memManager{1024U * 1024U};
	auto          maybeEngine = makeTribeEngine(memManager,
												NodeInfo{.id = {1}, .gen = 1},
												selfAddr,
												settings,
												static_cast<uint64>(data[3]) + 1ULL);
	check(maybeEngine.isOk());
	auto engine = maybeEngine.moveResult();

	// Pre-populate 1–2 initial peers/bootstraps so stateful handlers (Ping, Ack, Leave, Disconnect,
	// PingReq, splitEdgeFor, Buddy refutation) are reachable on the very first fuzzed packet.
	TimestampMs nowMs = 0;

	// Half of the inputs have a clock. It is close to the generations of the corpus, so both sides of the limit are found.
	constexpr uint64 StartedAtMs = 1000;
	bool const       hasClock    = (data[2] & 0x20U) != 0U;
	if (hasClock) {
		engine.setClock(nowMs, StartedAtMs);
	}
	auto const latestGen = [&]() noexcept {
		return hasClock ? StartedAtMs + nowMs + settings.maxClockSkewMs : std::numeric_limits<uint64>::max() - 1U;
	};
	if ((data[2] & 0x08U) != 0U) {
		auto const res1 = engine.onMessage(nowMs,
										   makeIPv4Address(10, 0, 0, 2, 5670),
										   ConnectRequest{.nodeInfo = NodeInfo{.id = {2}, .gen = 1}},
										   SenderTrust::ClusterMember);
		check(res1.isOk());
		verifyEngineInvariants(engine, *res1, clusterId, latestGen());
	}
	if ((data[2] & 0x10U) != 0U) {
		static_cast<void>(engine.addBootstrap(makeIPv4Address(10, 0, 0, 3, 5670), nowMs));
	}

	MessageParser parser{};
	std::size_t   pos = 4;

	// Interpret the remainder of the fuzz input as a sequence of hostile network events:
	//   op 0: feed a raw UDP datagram with SenderTrust::Untrusted
	//   op 1: feed a raw UDP datagram with SenderTrust::ClusterMember
	//   op 2: advance time and invoke onTick() (also checks nextDeadlineMs() anti-spin invariant)
	//   op 3: invoke addSeed / addBootstrap / leave
	while (pos + 2 <= size) {
		uint8 const op  = data[pos++] & 0x03U;
		uint8 const arg = data[pos++];

		if (op == 0U || op == 1U) {
			if (pos + 2 > size) {
				break;
			}
			uint16 const pktLen = static_cast<uint16>(data[pos]) | static_cast<uint16>(data[pos + 1] << 8U);
			pos += 2;
			std::size_t const avail = size - pos;
			std::size_t const len   = (pktLen < avail) ? pktLen : avail;
			auto const        raw   = asBytes(data + pos, len);
			pos += len;

			nowMs += static_cast<TimestampMs>(arg & 0x1FU);

			ByteReader reader{raw};
			auto const maybeEnvelope = parser.parseEnvelope(reader);
			if (!maybeEnvelope || (*maybeEnvelope).header.clusterId != clusterId) {
				continue;
			}
			auto const* maybeMsg = &(*maybeEnvelope).message;

			auto const srcAddr = pickSenderAddress(arg);
			auto const trust   = (op == 0U) ? SenderTrust::Untrusted : SenderTrust::ClusterMember;
			auto const before  = EngineSnapshot::capture(engine);

			bool const pingFromNonMember = std::holds_alternative<PingMessage>(*maybeMsg)
					&& engine.model().findMember(std::get<PingMessage>(*maybeMsg).origin.id).isNone();

			// With a clock, members send through a seal. Their time decides then, and is another one than that of the input.
			bool const isSealed = hasClock && trust == SenderTrust::ClusterMember;
			auto const maybeOut = isSealed
					? engine.onMessage(nowMs, srcAddr, Opened{
							.header  = (*maybeEnvelope).header,
							.message = *maybeMsg,
							.trust   = ((arg & 0x20U) != 0U) ? SenderTrust::WrongTime : trust,
					})
					: engine.onMessage(nowMs, srcAddr, *maybeMsg, trust);
			check(maybeOut.isOk());
			verifyEngineInvariants(engine, *maybeOut, clusterId, latestGen());

			if (trust == SenderTrust::Untrusted) {
				// Security invariant: untrusted packets NEVER mutate state, and only ConnectRequest gets a rejection.
				check(EngineSnapshot::capture(engine) == before);
				check((*maybeOut).events.empty());
				if (std::holds_alternative<ConnectRequest>(*maybeMsg)) {
					for (auto const& d : (*maybeOut).directives) {
						check(std::holds_alternative<ConnectResponseRejected>(std::get<SendDatagram>(d).message));
					}
				} else {
					check((*maybeOut).directives.empty());
				}
			} else if (isSealed && (arg & 0x20U) != 0U) {
				// Nothing that comes at the wrong time changes the view.
				check(engine.model().members().size() == before.memberCount);
				check(engine.self().gen == before.selfGen);
				check(engine.tombstones().size() == before.tombstoneCount);
			} else if (pingFromNonMember) {
				// Worldview invariant: Ping from an authenticated non-member never adds it to our active view.
				auto const originId = std::get<PingMessage>(*maybeMsg).origin.id;
				check(engine.model().findMember(originId).isNone());
			}
		} else if (op == 2U) {
			// Either jump to nextDeadlineMs() (if any) or advance by a fuzz-chosen delta.
			if ((arg & 0x80U) != 0U) {
				auto const dl = engine.nextDeadlineMs();
				if (dl && *dl > nowMs) {
					nowMs = *dl;
				} else {
					nowMs += static_cast<TimestampMs>(1U + (arg & 0x7FU));
				}
			} else {
				nowMs += static_cast<TimestampMs>(1U + (arg & 0x7FU)) * 20U;
			}

			// Anti-spin invariant: nextDeadlineMs() may only point to <= nowMs after a step that was full. With views this
			// small, a few more are enough for the rest.
			for (uint32 steps = 0; ; ++steps) {
				check(steps < 8U);
				auto const maybeOut = engine.onTick(nowMs);
				check(maybeOut.isOk());
				verifyEngineInvariants(engine, *maybeOut, clusterId, latestGen());

				auto const nextDl = engine.nextDeadlineMs();
				if (!nextDl || *nextDl > nowMs) {
					break;
				}
				check((*maybeOut).directives.full() || (*maybeOut).events.size() + 2U > StepOutput::MaxEvents);
			}
		} else {
			nowMs += static_cast<TimestampMs>(1U + (arg & 0x0FU));
			if ((arg & 0xC0U) == 0x00U) {
				static_cast<void>(engine.addSeed(pickSenderAddress(arg), nowMs));
			} else if ((arg & 0xC0U) == 0x40U) {
				static_cast<void>(engine.addBootstrap(pickSenderAddress(arg), nowMs));
			} else if ((arg & 0xC0U) == 0x80U) {
				auto const maybeOut = engine.leave(nowMs);
				check(maybeOut.isOk());
				verifyEngineInvariants(engine, *maybeOut, clusterId, latestGen());
			}
		}
	}

	return 0;
}
