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
 * libtribe: Protocol State Machine
 *	@file		src/tribe.cpp
 *	@brief		Sans-IO gossip message handlers, periodic tick and leave helpers
 ******************************************************************************/
#include "tribe/tribe.hpp"

#include "tribe/errorDomain.hpp"

#include <solace/utils.hpp>


using namespace Solace;


namespace tribe {

namespace /* anonymous */ {

bool
authenticate(NodeInfo const&, MemoryView, MemoryView) noexcept {
	// TODO(abbyssoul): Plug in caller-provided authentication verifier.
	return true;
}


template <typename Vec>
Result<void, Error>
emitReply(Vec& out, Address const& dest, Message&& msg) noexcept {
	auto res = out.emplace_back(UpdateEffect::Reply{.address = dest, .message = mv(msg)});
	if (!res) {
		return makeError(TribeError::CapacityExceeded, "tribe::emitReply");
	}

	return Ok();
}


Result<void, Error>
handleConnectRequest(TribeModel& state,
					 UpdateEffect& effect,
					 ConnectRequest const& request,
					 Address const& srcAddress) noexcept {
	if (request.nodeInfo.id == state.self().id) {
		return Ok();
	}

	auto const maybeMember          = state.findMember(request.nodeInfo.id);
	auto const existingMember       = maybeMember.isSome();
	auto const existingMemberUpdate = existingMember && ((*maybeMember).generation < request.nodeInfo.gen);

	if (existingMemberUpdate || (state.params().allowedToJoin && !state.membersFull())) {
		if (!authenticate(request.nodeInfo, request.token, request.auth)) {
			return emitReply(effect.messages, srcAddress,
							 ConnectResponseRejected{.reason = makeError(TribeError::Unauthorized, "Unauthorized")});
		}

		if (auto res = state.addPeer(srcAddress, request.nodeInfo); !res) {
			return res;
		}
		state.forgetSeed(srcAddress);

		return emitReply(effect.messages, srcAddress,
						 ConnectResponseAck{.token = request.token, .self = state.self()});
	}

	if (existingMember) {
		return Ok();
	}

	auto const reason = state.params().allowedToJoin
			? makeError(TribeError::Overloaded, "Site is overloaded")
			: makeError(TribeError::Forbidden, "Forbidden");

	auto const maybeAltAddress = state.params().allowedRedirect ? state.findRedirectAddress() : Optional<Address>{none};
	if (maybeAltAddress) {
		return emitReply(effect.messages, srcAddress,
						 ConnectResponseRedirect{.altAddress = *maybeAltAddress, .reason = reason});
	}

	return emitReply(effect.messages, srcAddress, ConnectResponseRejected{.reason = reason});
}


Optional<Address>
matchSeedForAck(TribeModel const& state, Address const& srcAddress, MemoryView token) noexcept {
	auto const seedByAddress = state.findSeed(srcAddress);
	if (seedByAddress) {
		if ((*seedByAddress).token.view() == token) {
			return srcAddress;
		}

		return none;
	}

	return state.findSeedByToken(token);
}


Result<void, Error>
handleConnectionAck(TribeModel& state,
					ConnectResponseAck const& message,
					Address const& srcAddress) noexcept {
	auto const maybeSeedAddress = matchSeedForAck(state, srcAddress, message.token);
	if (!maybeSeedAddress) {
		return Ok();
	}

	// Only drop the seed once promoted (or if self/duplicate); keep it if the peer table is currently full.
	if (auto res = state.addPeer(*maybeSeedAddress, message.self); res) {
		state.forgetSeed(*maybeSeedAddress);
	}

	return Ok();
}


Result<void, Error>
handleConnectionRedirect(TribeModel& state,
						 ConnectResponseRedirect const& message,
						 Address const& srcAddress,
						 SeedToken nextSeedToken) noexcept {
	if (state.findSeed(srcAddress).isNone()) {
		return Ok();
	}

	state.markSeedRejected(srcAddress);

	if (state.params().isPromiscuous && !message.altAddress.empty() && message.altAddress != srcAddress) {
		// Best-effort seed discovery; ignore if seed table is full of non-rejected entries.
		static_cast<void>(state.addSeed(message.altAddress, nextSeedToken));
	}

	return Ok();
}


Result<void, Error>
handleConnectionRejected(TribeModel& state, Address const& srcAddress) noexcept {
	if (state.findSeed(srcAddress).isSome()) {
		state.markSeedRejected(srcAddress);
	}

	return Ok();
}


Result<void, Error>
handleLeave(TribeModel& state, LeaveMessage const& message) noexcept {
	if (message.nodeInfo.id == state.self().id) {
		return Ok();
	}

	state.pronouncePeerDead(message.nodeInfo);

	return Ok();
}


Result<void, Error>
handlePing(TribeModel& state,
		   UpdateEffect& effect,
		   PingMessage const& request) noexcept {
	if (request.originId == state.self().id) {
		return Ok();
	}

	if (request.targetId == state.self().id) {
		auto maybeOrigin = state.findMember(request.originId);
		if (!maybeOrigin) {
			return Ok();
		}

		// Direct or relayed probe from a known member: refresh its liveness and reply directly to origin.
		state.updatePeerGeneration(request.originId, (*maybeOrigin).generation, state.params().ttl);

		return emitReply(effect.messages, (*maybeOrigin).address,
						 PongMessage{.originId = request.originId, .targetInfo = state.self(), .ttl = request.ttl});
	}

	// Indirect ping relay: forward to target if ttl > 0 and target is a known non-dead peer.
	if (request.ttl > 0) {
		auto const maybeTarget = state.findMember(request.targetId);
		if (maybeTarget && !TribeModel::isDead(*maybeTarget)) {
			auto const nextTtl = static_cast<uint8>(request.ttl - 1);

			return emitReply(effect.messages, (*maybeTarget).address,
							 PingMessage{.originId = request.originId, .targetId = request.targetId, .ttl = nextTtl});
		}
	}

	return Ok();
}


Result<void, Error>
handlePong(TribeModel& state, PongMessage const& response) noexcept {
	if (response.originId != state.self().id) {
		return Ok();
	}

	state.updatePeerGeneration(response.targetInfo.id, response.targetInfo.gen, state.params().ttl);

	return Ok();
}


Result<void, Error>
handleBroadcast(TribeModel& state,
				BroadcastMessage const& message,
				Address const& srcAddress,
				SeedToken nextSeedToken) noexcept {
	if (!state.params().isPromiscuous || message.nodeInfo.id == state.self().id) {
		return Ok();
	}

	auto const maybePeer = state.findMember(message.nodeInfo.id);
	if (maybePeer) {
		auto const currentTtl = (*maybePeer).liveness.ttl;
		auto const bumpedTtl  = (currentTtl < state.params().ttl)
				? static_cast<uint16>(currentTtl + 1)
				: state.params().ttl;
		state.updatePeerGeneration(message.nodeInfo.id, message.nodeInfo.gen, bumpedTtl);

		return Ok();
	}

	// Best-effort discovery: ignore capacity exhaustion if the seed table is already full.
	static_cast<void>(state.addSeed(srcAddress, nextSeedToken));

	return Ok();
}


Optional<Address>
findRelayHelper(TribeModel const& state, NodeID excludeId, uint64 tickIndex) noexcept {
	auto const members = state.members();
	auto const count   = members.size();
	if (count < 2) {
		return none;
	}

	auto const start = static_cast<ArrayView<MemberEntry const>::size_type>(tickIndex % count);
	for (ArrayView<MemberEntry const>::size_type offset = 0; offset < count; ++offset) {
		auto const& entry = members[(start + offset) % count];
		if (entry.id != excludeId && TribeModel::isHealthy(entry.peer)) {
			return entry.peer.address;
		}
	}

	return none;
}

}  // anonymous namespace


Result<UpdateEffect, Error>
handleMessage(TribeModel& state,
			  Message const& message,
			  Address const& srcAddress,
			  SeedToken nextSeedToken) noexcept {
	UpdateEffect effect{};

	struct MessageVisitor {
		TribeModel&    model;
		UpdateEffect&  out;
		Address const& address;
		SeedToken      seedToken;

		Result<void, Error> operator() (ConnectRequest const& msg) const noexcept {
			return handleConnectRequest(model, out, msg, address);
		}
		Result<void, Error> operator() (ConnectResponseAck const& msg) const noexcept {
			return handleConnectionAck(model, msg, address);
		}
		Result<void, Error> operator() (ConnectResponseRedirect const& msg) const noexcept {
			return handleConnectionRedirect(model, msg, address, seedToken);
		}
		Result<void, Error> operator() (ConnectResponseRejected const&) const noexcept {
			return handleConnectionRejected(model, address);
		}
		Result<void, Error> operator() (LeaveMessage const& msg) const noexcept {
			return handleLeave(model, msg);
		}
		Result<void, Error> operator() (PingMessage const& msg) const noexcept {
			return handlePing(model, out, msg);
		}
		Result<void, Error> operator() (PongMessage const& msg) const noexcept {
			return handlePong(model, msg);
		}
		Result<void, Error> operator() (BroadcastMessage const& msg) const noexcept {
			return handleBroadcast(model, msg, address, seedToken);
		}
	};

	if (auto res = std::visit(MessageVisitor{state, effect, srcAddress, nextSeedToken}, message); !res) {
		return res.moveError();
	}

	return Ok(mv(effect));
}


Result<TickEffect, Error>
tick(TribeModel& state, uint32 elapsedMs, uint64 tickIndex) noexcept {
	TickEffect effect{};

	// Decay liveness and prune expired dead peers and seeds first so emitted views remain valid.
	state.decayPeerInfo(1, elapsedMs, state.params().peerInfoDecayRate);

	auto const sampleLimit = (state.params().samplingRate > 0) ? state.params().samplingRate : 1U;

	// Attempt to join active (non-rejected) seeds when partial view still has room.
	if (!state.membersFull()) {
		auto const seeds     = state.seeds();
		auto const seedCount = seeds.size();
		if (seedCount > 0) {
			auto const start   = static_cast<ArrayView<SeedEntry const>::size_type>(tickIndex % seedCount);
			uint32     emitted = 0;

			for (ArrayView<SeedEntry const>::size_type offset = 0;
				 offset < seedCount && emitted < sampleLimit && !effect.messages.full();
				 ++offset) {
				auto const& entry = seeds[(start + offset) % seedCount];
				if (entry.seed.rejected) {
					continue;
				}

				if (auto res = emitReply(effect.messages, entry.address,
										 ConnectRequest{.nodeInfo = state.self(), .token = entry.seed.token.view()});
					!res) {
					return res.moveError();
				}
				++emitted;
			}
		}
	}

	// Sample up to samplingRate non-dead members for liveness probes.
	auto const members     = state.members();
	auto const memberCount = members.size();
	if (memberCount > 0) {
		auto const start   = static_cast<ArrayView<MemberEntry const>::size_type>(tickIndex % memberCount);
		uint32     sampled = 0;

		for (ArrayView<MemberEntry const>::size_type offset = 0;
			 offset < memberCount && sampled < sampleLimit && !effect.messages.full();
			 ++offset) {
			auto const& entry = members[(start + offset) % memberCount];
			if (TribeModel::isDead(entry.peer)) {
				continue;
			}

			if (auto res = emitReply(effect.messages, entry.peer.address,
									 PingMessage{.originId = state.self().id, .targetId = entry.id, .ttl = 0});
				!res) {
				return res.moveError();
			}
			++sampled;

			// For a suspected peer, also issue an indirect probe via a healthy relay peer if available.
			if (TribeModel::isSuspected(entry.peer) && !effect.messages.full()) {
				auto const maybeHelper = findRelayHelper(state, entry.id, tickIndex + offset);
				if (maybeHelper) {
					if (auto res = emitReply(effect.messages, *maybeHelper,
											 PingMessage{.originId = state.self().id, .targetId = entry.id, .ttl = 1});
						!res) {
						return res.moveError();
					}
				}
			}
		}
	}

	return Ok(mv(effect));
}


std::size_t
buildLeaveMessages(TribeModel const& state, ArrayView<UpdateEffect::Reply> dest) noexcept {
	std::size_t written = 0;

	for (auto const& entry : state.members()) {
		if (written >= dest.size()) {
			break;
		}
		if (TribeModel::isDead(entry.peer)) {
			continue;
		}

		dest[written++] = UpdateEffect::Reply{
				.address = entry.peer.address,
				.message = LeaveMessage{.nodeInfo = state.self()},
		};
	}

	return written;
}

}  // End of namespace tribe
