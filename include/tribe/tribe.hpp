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
 * libtribe: Protocol State Machine Entry Point
 *	@file		tribe/tribe.hpp
 *	@brief		Sans-IO gossip message handler, periodic tick and leave helpers
 ******************************************************************************/
#pragma once
#ifndef TRIBE_TRIBE_HPP
#define TRIBE_TRIBE_HPP

#include "tribe/protocol/gossip.hpp"
#include "tribe/tribeModel.hpp"

#include <solace/arrayView.hpp>
#include <solace/inplaceVector.hpp>
#include <solace/result.hpp>

#include <cstddef>  // std::size_t


namespace tribe {

/// Outbound datagrams produced by handling a single incoming gossip message.
struct UpdateEffect {
	static constexpr std::size_t MaxReplies = 8;

	struct Reply {
		Address address{};
		Message message{};
	};

	/// Inline fixed-capacity outbound message queue (never allocates).
	Solace::InplaceVector<Reply, MaxReplies> messages{};
};

/// Outbound datagrams produced by a single periodic protocol tick.
struct TickEffect {
	static constexpr std::size_t MaxMessages = 32;

	/// Inline fixed-capacity outbound message queue (never allocates).
	/// @note ConnectRequest tokens inside messages borrow from TribeModel::seeds() and must be
	///       serialized before mutating the model again.
	Solace::InplaceVector<UpdateEffect::Reply, MaxMessages> messages{};
};

/**
 * Process an incoming gossip @p message from @p srcAddress, updating @p state in place without allocating.
 *
 * @param state Local partial-view TribeModel updated in place.
 * @param message Decoded incoming gossip message. Any views inside replies borrow from @p message.
 * @param srcAddress Network endpoint that sent the datagram.
 * @param nextSeedToken Caller-supplied token used if handling this message inserts a new seed entry.
 * @return Outbound replies to transmit, or an error if the reply queue overflows.
 */
[[nodiscard]]
Solace::Result<UpdateEffect, Error>
handleMessage(TribeModel& state,
			  Message const& message,
			  Address const& srcAddress,
			  SeedToken nextSeedToken = {}) noexcept;

/**
 * Advance the partial-view membership state by one protocol tick without allocating.
 *
 * Decays peer liveness and seed TTLs (pruning expired dead peers and expired seeds),
 * then samples up to `samplingRate` active seeds for join attempts (when below `maxPeers`)
 * and up to `samplingRate` non-dead peers for liveness probes (adding an indirect ping relay
 * via a healthy peer whenever a sampled peer is Suspected).
 *
 * @param state Local partial-view TribeModel updated in place.
 * @param elapsedMs Elapsed milliseconds since the previous tick.
 * @param tickIndex Monotonically increasing tick counter used for deterministic round-robin sampling.
 * @return Outbound join requests and pings to transmit.
 */
[[nodiscard]]
Solace::Result<TickEffect, Error>
tick(TribeModel& state, Solace::uint32 elapsedMs, Solace::uint64 tickIndex) noexcept;

/**
 * Populate caller-owned storage with voluntary LeaveMessage datagrams for all non-dead members.
 *
 * @param state Local TribeModel whose members should be notified.
 * @param dest Caller-owned buffer receiving outbound LeaveMessage replies.
 * @return Number of messages written into @p dest (at most dest.size()).
 */
[[nodiscard]]
std::size_t
buildLeaveMessages(TribeModel const& state, Solace::ArrayView<UpdateEffect::Reply> dest) noexcept;

}  // End of namespace tribe
#endif  // TRIBE_TRIBE_HPP
