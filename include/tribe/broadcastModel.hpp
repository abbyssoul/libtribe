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
 * libtribe: UDP Broadcast Group Model
 *	@file		tribe/broadcastModel.hpp
 *	@brief		Fixed-capacity tracking of UDP discovery broadcast groups
 ******************************************************************************/
#pragma once
#ifndef TRIBE_BROADCASTMODEL_HPP
#define TRIBE_BROADCASTMODEL_HPP

#include "tribe/errorDomain.hpp"
#include "tribe/networkAddress.hpp"

#include <solace/arrayView.hpp>
#include <solace/memoryManager.hpp>
#include <solace/optional.hpp>
#include <solace/result.hpp>
#include <solace/types.hpp>
#include <solace/vector.hpp>

#include <variant>


namespace tribe {

/// Per-group broadcast schedule parameters.
struct BroadcastGroup {
	Solace::uint16 hops{1};        ///< Network hop limit.
	Solace::int32  ttl{3};         ///< Remaining broadcast rounds; broadcasting stops at 0.
	Solace::uint32 timeMs{2000};   ///< Interval in milliseconds between broadcast rounds.

	constexpr bool operator== (BroadcastGroup const&) const noexcept = default;
};

/// Entry pairing a broadcast group address with its schedule state.
struct BroadcastGroupEntry {
	Address        address{};
	BroadcastGroup group{};
};


/**
 * Fixed-capacity, move-only tracker of active UDP discovery broadcast groups.
 */
class BroadcastModel {
public:
	static constexpr Solace::uint32 DefaultMaxGroups = 16;

	constexpr BroadcastModel() noexcept = default;

	BroadcastModel(BroadcastModel const&) = delete;
	BroadcastModel& operator= (BroadcastModel const&) = delete;

	BroadcastModel(BroadcastModel&& rhs) noexcept
		: _groups{Solace::mv(rhs._groups)}
	{}

	BroadcastModel& operator= (BroadcastModel&& rhs) noexcept { return swap(rhs); }

	explicit BroadcastModel(Solace::Vector<BroadcastGroupEntry>&& groupsStorage) noexcept
		: _groups{Solace::mv(groupsStorage)}
	{}

	BroadcastModel& swap(BroadcastModel& rhs) noexcept {
		using std::swap;
		swap(_groups, rhs._groups);

		return *this;
	}

	[[nodiscard]] Solace::ArrayView<BroadcastGroupEntry const> groups() const noexcept { return _groups.view(); }
	[[nodiscard]] Solace::ArrayView<BroadcastGroupEntry>       groups() noexcept { return _groups.view(); }

	[[nodiscard]] constexpr Solace::Vector<BroadcastGroupEntry>::size_type capacity() const noexcept {
		return _groups.capacity();
	}

	[[nodiscard]] Solace::Optional<BroadcastGroup>  findGroup(Address const& address) const noexcept;
	[[nodiscard]] Solace::Optional<BroadcastGroup&> findGroup(Address const& address) noexcept;

	[[nodiscard]] Solace::Result<void, Solace::Error> joinGroup(Address const& address) noexcept;
	void leaveGroup(Address const& address) noexcept;
	void consumeRounds(Address const& address, Solace::uint32 rounds) noexcept;
	void setRounds(Address const& address, Solace::int32 rounds) noexcept;

private:
	Solace::Vector<BroadcastGroupEntry> _groups;
};


inline void
swap(BroadcastModel& lhs, BroadcastModel& rhs) noexcept {
	lhs.swap(rhs);
}


/// Allocate a fixed-capacity BroadcastModel using @p memManager.
[[nodiscard]]
Solace::Result<BroadcastModel, Solace::Error>
makeBroadcastModel(Solace::MemoryManager& memManager,
				   Solace::uint32 maxGroups = BroadcastModel::DefaultMaxGroups) noexcept;

/// Convenience factory using Solace::getSystemHeapMemoryManager().
[[nodiscard]]
Solace::Result<BroadcastModel, Solace::Error>
makeBroadcastModel(Solace::uint32 maxGroups = BroadcastModel::DefaultMaxGroups) noexcept;


//---------------------------------------------------------------------------
// UDP Broadcast management actions
//---------------------------------------------------------------------------

/// Join a UDP broadcast group address.
struct JoinBroadcastGroup {
	Address groupAddress{};
};

/// Leave a UDP broadcast group address.
struct LeaveBroadcastGroup {
	Address groupAddress{};
};

/// Consume a number of broadcast rounds (saturating at zero).
struct Broadcast {
	Address        groupAddress{};
	Solace::uint32 rounds{1};
};

/// Set the remaining broadcast round count for a group.
struct UpdateBroadcastRounds {
	Address       groupAddress{};
	Solace::int32 rounds{1};
};

/// Action applied to a BroadcastModel.
using BroadcastAction = std::variant<JoinBroadcastGroup,
									 LeaveBroadcastGroup,
									 Broadcast,
									 UpdateBroadcastRounds>;

/// Apply @p action to @p state in place without allocating memory.
[[nodiscard]]
Solace::Result<void, Solace::Error>
update(BroadcastModel& state, BroadcastAction const& action) noexcept;

}  // End of namespace tribe
#endif  // TRIBE_BROADCASTMODEL_HPP
